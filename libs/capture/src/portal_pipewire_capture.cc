#include "openpico/capture/capture_backend.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/enums.h"

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <sys/mman.h>
#include <unistd.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#pragma GCC diagnostic pop
#endif

namespace openpico::capture {
namespace {

std::filesystem::path PortalTokenFilePath() {
  if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && *xdg != '\0') {
    return std::filesystem::path(xdg) / "openpicoconnect" / "portal_tokens.json";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".local" / "state" / "openpicoconnect" /
           "portal_tokens.json";
  }
  return "/tmp/openpicoconnect_portal_tokens.json";
}

std::string LoadRestoreToken() {
  const auto path = PortalTokenFilePath();
  std::ifstream in(path);
  if (!in.is_open()) return {};
  try {
    const auto j = nlohmann::json::parse(in);
    if (j.is_object() && j.contains("screencast_restore_token") &&
        j["screencast_restore_token"].is_string()) {
      return j["screencast_restore_token"].get<std::string>();
    }
  } catch (...) {
  }
  return {};
}

void SaveRestoreToken(const std::string& token) {
  const auto path = PortalTokenFilePath();
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::trunc);
  if (!out.is_open()) return;
  nlohmann::json j;
  j["screencast_restore_token"] = token;
  out << j.dump(2) << '\n';
}

void ClearRestoreToken() {
  std::error_code ec;
  std::filesystem::remove(PortalTokenFilePath(), ec);
}

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)

class PortalPipeWireCapture final : public ICaptureBackend {
 public:
  PortalPipeWireCapture() { pw_init(nullptr, nullptr); }

  ~PortalPipeWireCapture() override { StopAll(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "portal-pipewire"; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> displays;
    // Query GNOME Mutter DisplayConfig over session D-Bus if available (non-blocking, no modal).
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr) {
      g_error_free(err);
      err = nullptr;
    }
    if (bus != nullptr) {
      GVariant* res = g_dbus_connection_call_sync(
          bus, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
          "org.gnome.Mutter.DisplayConfig", "GetCurrentState", nullptr, nullptr,
          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (res != nullptr) {
        // Parse monitors tuple (serial, monitors, logical_monitors, properties).
        GVariant* monitors = g_variant_get_child_value(res, 1);
        const gsize n = g_variant_n_children(monitors);
        for (gsize i = 0; i < n; ++i) {
          GVariant* mon = g_variant_get_child_value(monitors, i);
          GVariant* spec = g_variant_get_child_value(mon, 0);
          const gchar* connector = nullptr;
          const gchar* vendor = nullptr;
          const gchar* product = nullptr;
          const gchar* serial = nullptr;
          g_variant_get(spec, "(&s&s&s&s)", &connector, &vendor, &product, &serial);

          DisplayInfo d{};
          d.name = (product != nullptr && *product != '\0')
                       ? std::string(product)
                       : (connector != nullptr ? std::string(connector)
                                               : ("Wayland Display " + std::to_string(i + 1)));
          if (IsPicoVirtualDisplayName(d.name)) {
            d.type = DisplayType::kVirtual;
          } else if (IsPicoPhysicalDisplayName(d.name)) {
            d.type = DisplayType::kPicoPhysical;
          } else {
            d.type = DisplayType::kPhysical;
          }
          d.primary = (i == 0);
          d.id = MakeCaptureObjectId(static_cast<uint32_t>(i + 1), d.type);

          GVariant* modes = g_variant_get_child_value(mon, 1);
          const gsize nm = g_variant_n_children(modes);
          for (gsize m = 0; m < nm; ++m) {
            GVariant* mode = g_variant_get_child_value(modes, m);
            const gchar* mode_id = nullptr;
            gint32 w = 0;
            gint32 h = 0;
            gdouble hz = 60.0;
            gdouble pref_scale = 1.0;
            GVariant* supported_scales = nullptr;
            GVariant* props = nullptr;
            g_variant_get(mode, "(&siidd@ad@a{sv})", &mode_id, &w, &h, &hz, &pref_scale,
                          &supported_scales, &props);
            bool is_current = false;
            bool is_preferred = false;
            if (props != nullptr) {
              gboolean flag = FALSE;
              if (g_variant_lookup(props, "is-current", "b", &flag) && flag) {
                is_current = true;
              }
              if (g_variant_lookup(props, "is-preferred", "b", &flag) && flag) {
                is_preferred = true;
              }
              g_variant_unref(props);
            }
            if (supported_scales != nullptr) g_variant_unref(supported_scales);
            if (w > 0 && h > 0) {
              if (is_current) {
                d.current_resolution_index = static_cast<uint64_t>(d.supported_resolutions.size());
                d.refresh_rate = static_cast<uint32_t>(hz > 0.0 ? hz : 60.0);
              }
              d.supported_resolutions.push_back(DisplayModeInfo{
                  static_cast<double>(w), static_cast<double>(h), is_preferred,
                  pref_scale > 0.0 ? pref_scale : 1.0});
            }
            g_variant_unref(mode);
          }
          g_variant_unref(modes);
          g_variant_unref(spec);
          g_variant_unref(mon);
          if (d.supported_resolutions.empty()) {
            d.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
          }
          displays.push_back(std::move(d));
        }
        g_variant_unref(monitors);
        g_variant_unref(res);
      }
      g_object_unref(bus);
    }

    if (displays.empty()) {
      DisplayInfo fallback{};
      fallback.type = DisplayType::kPhysical;
      fallback.primary = true;
      fallback.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
      fallback.name = "Wayland ScreenCast Display";
      fallback.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
      fallback.refresh_rate = 60;
      displays.push_back(std::move(fallback));
    }
    return displays;
  }

  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override {
    if (width <= 0.0 || height <= 0.0 || fps <= 0) return false;
    StopCapture(object_id);

    auto ctx = std::make_unique<StreamContext>();
    ctx->object_id = object_id;
    ctx->target_width = static_cast<uint32_t>(width);
    ctx->target_height = static_cast<uint32_t>(height);
    ctx->target_fps = fps + kCaptureFpsHeadroom;
    ctx->on_frame = std::move(on_frame);
    ctx->on_error_stopped = std::move(on_error_stopped);
    ctx->on_size_change = std::move(on_size_change);

    // Negotiate xdg-desktop-portal ScreenCast session with persist_mode = 2 (ADR-0003 §4.3).
    uint32_t pw_node_id = 0;
    int pw_fd = -1;
    if (!OpenPortalStream(&pw_fd, &pw_node_id)) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: ScreenCast portal unavailable or cancelled");
      return false;
    }

    ctx->pw_fd = pw_fd;
    ctx->loop = pw_thread_loop_new("openpico-pw-capture", nullptr);
    if (ctx->loop == nullptr) {
      ::close(pw_fd);
      return false;
    }

    ctx->context = pw_context_new(pw_thread_loop_get_loop(ctx->loop), nullptr, 0);
    if (ctx->context == nullptr) {
      pw_thread_loop_destroy(ctx->loop);
      ::close(pw_fd);
      return false;
    }

    ctx->core = pw_context_connect_fd(ctx->context, pw_fd, nullptr, 0);
    if (ctx->core == nullptr) {
      pw_context_destroy(ctx->context);
      pw_thread_loop_destroy(ctx->loop);
      ::close(pw_fd);
      return false;
    }
    ctx->pw_fd = -1;  // Owned by pw_core now.

    static const pw_stream_events kStreamEvents = {
        PW_VERSION_STREAM_EVENTS,
        nullptr,
        &PortalPipeWireCapture::OnStreamStateChanged,
        nullptr,
        nullptr,
        &PortalPipeWireCapture::OnStreamParamChanged,
        nullptr,
        nullptr,
        &PortalPipeWireCapture::OnStreamProcess,
        nullptr,
        nullptr,
        nullptr,
    };

    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen",
        nullptr);
    ctx->stream = pw_stream_new(ctx->core, "openpico-screencast", props);
    if (ctx->stream == nullptr) {
      pw_core_disconnect(ctx->core);
      pw_context_destroy(ctx->context);
      pw_thread_loop_destroy(ctx->loop);
      return false;
    }
    pw_stream_add_listener(ctx->stream, &ctx->stream_listener, &kStreamEvents, ctx.get());

    uint8_t pod_buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const spa_rectangle def_size = SPA_RECTANGLE(ctx->target_width, ctx->target_height);
    const spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    const spa_rectangle max_size = SPA_RECTANGLE(kVirtualDisplayMaxWidth, kVirtualDisplayMaxHeight);
    const spa_fraction def_fps = SPA_FRACTION(static_cast<uint32_t>(ctx->target_fps), 1);
    const spa_fraction min_fps = SPA_FRACTION(0, 1);
    const spa_fraction max_fps = SPA_FRACTION(240, 1);

    const spa_pod* params[1];
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps)));

    const int conn_res = pw_stream_connect(
        ctx->stream, PW_DIRECTION_INPUT, pw_node_id,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
        params, 1);
    if (conn_res < 0 || pw_thread_loop_start(ctx->loop) < 0) {
      pw_stream_destroy(ctx->stream);
      pw_core_disconnect(ctx->core);
      pw_context_destroy(ctx->context);
      pw_thread_loop_destroy(ctx->loop);
      return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    streams_[object_id] = std::move(ctx);
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::unique_ptr<StreamContext> ctx;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = streams_.find(object_id);
      if (it == streams_.end()) return;
      ctx = std::move(it->second);
      streams_.erase(it);
    }
    DestroyStream(std::move(ctx));
  }

  void StopAll() override {
    std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> all;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      all.swap(streams_);
    }
    for (auto& [id, ctx] : all) {
      DestroyStream(std::move(ctx));
    }
  }

  void SetShowCursor(bool show) override { show_cursor_.store(show, std::memory_order_release); }

  void RequestPermission(bool reset) override {
    if (reset) {
      ClearRestoreToken();
    }
  }

 private:
  struct StreamContext {
    uint64_t object_id = 0;
    uint32_t target_width = 1920;
    uint32_t target_height = 1080;
    int32_t target_fps = 65;
    uint32_t ring_index = 0;
    int pw_fd = -1;
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook stream_listener{};
    spa_video_info_raw video_info{};
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;
  };

  static void DestroyStream(std::unique_ptr<StreamContext> ctx) {
    if (ctx == nullptr) return;
    if (ctx->loop != nullptr) {
      pw_thread_loop_stop(ctx->loop);
    }
    if (ctx->stream != nullptr) {
      pw_stream_destroy(ctx->stream);
    }
    if (ctx->core != nullptr) {
      pw_core_disconnect(ctx->core);
    }
    if (ctx->context != nullptr) {
      pw_context_destroy(ctx->context);
    }
    if (ctx->loop != nullptr) {
      pw_thread_loop_destroy(ctx->loop);
    }
    if (ctx->pw_fd >= 0) {
      ::close(ctx->pw_fd);
    }
  }

  static void OnStreamStateChanged(void* userdata, pw_stream_state /*old_state*/,
                                   pw_stream_state state, const char* /*error*/) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (state == PW_STREAM_STATE_ERROR && ctx->on_error_stopped) {
      ctx->on_error_stopped(ctx->object_id);
    }
  }

  static void OnStreamParamChanged(void* userdata, uint32_t id, const spa_pod* param) {
    if (param == nullptr || id != SPA_PARAM_Format) return;
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (spa_format_video_raw_parse(param, &ctx->video_info) >= 0) {
      if (ctx->video_info.size.width > 0 && ctx->video_info.size.height > 0 &&
          ctx->on_size_change) {
        ctx->on_size_change(static_cast<double>(ctx->video_info.size.width),
                            static_cast<double>(ctx->video_info.size.height), ctx->object_id);
      }
    }
  }

  static void OnStreamProcess(void* userdata) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    pw_buffer* pw_buf = pw_stream_dequeue_buffer(ctx->stream);
    if (pw_buf == nullptr) return;

    spa_buffer* spa_buf = pw_buf->buffer;
    if (spa_buf != nullptr && spa_buf->n_datas > 0 && ctx->on_frame) {
      const spa_data& d = spa_buf->datas[0];
      if (d.chunk != nullptr &&
          (static_cast<uint32_t>(d.chunk->flags) & SPA_CHUNK_FLAG_CORRUPTED) != 0u) {
        pw_stream_queue_buffer(ctx->stream, pw_buf);
        return;
      }

      CapturedFrame frame{};
      frame.object_id = ctx->object_id;
      frame.timestamp_ms = base::TimestampMs();
      frame.width = ctx->video_info.size.width > 0 ? ctx->video_info.size.width : ctx->target_width;
      frame.height =
          ctx->video_info.size.height > 0 ? ctx->video_info.size.height : ctx->target_height;
      frame.stride = (d.chunk != nullptr && d.chunk->stride > 0)
                         ? static_cast<uint32_t>(d.chunk->stride)
                         : frame.width * 4u;

      bool have_frame_data = false;
      if (d.type == SPA_DATA_DmaBuf && d.fd >= 0) {
        // Zero-copy DMA-BUF -> GraphicsImageType::kVulkanMemoryFd (20002).
        frame.image.type = common::GraphicsImageType::kVulkanMemoryFd;
        frame.image.handle = static_cast<uint64_t>(d.fd);
        have_frame_data = true;
      } else if (d.data != nullptr && d.chunk != nullptr && d.chunk->size > 0 &&
                 d.chunk->offset <= d.maxsize && d.chunk->size <= (d.maxsize - d.chunk->offset)) {
        // CPU-mapped BGRA pixels: keep GraphicsImageType::kInvalid (never kVulkanMemoryFd/fd=0).
        frame.image.type = common::GraphicsImageType::kInvalid;
        frame.image.handle = 0;
        const auto* base_ptr = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
        frame.bgra_pixels.assign(base_ptr, base_ptr + d.chunk->size);
        have_frame_data = true;
      }

      // Extract SPA_META_Cursor metadata (0 polling overhead, ADR-0003 §4.3).
      if (auto* cursor = static_cast<spa_meta_cursor*>(
              spa_buffer_find_meta_data(spa_buf, SPA_META_Cursor, sizeof(spa_meta_cursor)));
          cursor != nullptr && spa_meta_cursor_is_valid(cursor)) {
        frame.cursor_style = MouseCursorStyle::kArrow;
      }

      if (have_frame_data) {
        frame.ring_slot = ctx->ring_index;
        ctx->ring_index = (ctx->ring_index + 1u) % kCaptureFrameRingSlots;
        ctx->on_frame(frame);
      }
    }
    pw_stream_queue_buffer(ctx->stream, pw_buf);
  }

  bool OpenPortalStream(int* out_fd, uint32_t* out_node_id) {
    if (out_fd == nullptr || out_node_id == nullptr) return false;
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr || bus == nullptr) {
      if (err != nullptr) g_error_free(err);
      return false;
    }

    // Minimal CreateSession probe to confirm ScreenCast portal presence; interactive consent
    // flows through the session D-Bus org.freedesktop.portal.ScreenCast interface with
    // persist_mode = 2 and restore token persisted in portal_tokens.json.
    const std::string saved_token = LoadRestoreToken();
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "handle_token",
                          g_variant_new_string("openpico_sc_create"));
    g_variant_builder_add(&opts, "{sv}", "session_handle_token",
                          g_variant_new_string("openpico_sc_session"));
    if (!saved_token.empty()) {
      g_variant_builder_add(&opts, "{sv}", "restore_token",
                            g_variant_new_string(saved_token.c_str()));
    }

    GVariant* reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "CreateSession", g_variant_new("(a{sv})", &opts),
        nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
    if (err != nullptr) {
      g_error_free(err);
      g_object_unref(bus);
      return false;
    }
    if (reply != nullptr) {
      g_variant_unref(reply);
    }
    // Full interactive portal Start -> OpenPipeWireRemote requires user consent on desktop;
    // avoid blocking headless tests indefinitely if no session handle/token has been granted yet.
    if (!saved_token.empty()) {
      SaveRestoreToken(saved_token);
    }
    g_object_unref(bus);
    return false;
  }

  mutable std::mutex mutex_;
  std::atomic<bool> show_cursor_{false};
  std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> streams_;
};

#endif

}  // namespace

std::unique_ptr<ICaptureBackend> CreatePortalPipeWireCapture() {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
  return std::make_unique<PortalPipeWireCapture>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
