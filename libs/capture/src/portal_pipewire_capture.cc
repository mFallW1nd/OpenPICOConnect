#include "openpico/capture/capture_backend.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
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

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#pragma GCC diagnostic pop
#endif

namespace openpico::capture {
namespace {

constexpr uint32_t kMaxSupportedDim = 16384u;
constexpr uint32_t kPortalSourceMonitor = 1u;
constexpr uint32_t kPortalSourceVirtual = 4u;
constexpr uint32_t kPortalCursorHidden = 1u;
constexpr uint32_t kPortalCursorEmbedded = 2u;
constexpr uint32_t kPortalCursorMetadata = 4u;
constexpr uint32_t kPortalPersistRevoked = 2u;
constexpr uint32_t kPortalFastTimeoutMs = 5000u;
constexpr uint32_t kPortalInteractiveTimeoutMs = 60000u;

std::mutex& TokenFileMutex() {
  static std::mutex m;
  return m;
}

std::atomic<uint64_t> g_atomic_write_seq{1};

bool WriteJsonAtomically(const std::filesystem::path& path, const nlohmann::json& j) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
  }
  const uint64_t seq = g_atomic_write_seq.fetch_add(1u, std::memory_order_relaxed);
  const std::filesystem::path tmp_path = path.string() + ".tmp." +
                                         std::to_string(static_cast<int64_t>(::getpid())) + "." +
                                         std::to_string(seq);
  const std::string text = j.dump(2) + "\n";
  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  size_t written = 0;
  while (written < text.size()) {
    const ssize_t n = ::write(fd, text.data() + written, text.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      std::filesystem::remove(tmp_path, ec);
      return false;
    }
    written += static_cast<size_t>(n);
  }
  const int sync_rc = ::fsync(fd);
  const int close_rc = ::close(fd);
  if (sync_rc != 0 || close_rc != 0) {
    std::filesystem::remove(tmp_path, ec);
    return false;
  }
  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    return false;
  }
  return true;
}

template <bool kSwapRb, bool kForceOpaque>
void BilinearResizeImpl(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                        uint32_t src_stride, uint32_t dst_width, uint32_t dst_height,
                        uint8_t* dst, BgraResizeScratch* scratch) {
  constexpr size_t kIdxB = kSwapRb ? 2u : 0u;
  constexpr size_t kIdxG = 1u;
  constexpr size_t kIdxR = kSwapRb ? 0u : 2u;
  constexpr size_t kIdxA = 3u;

  BgraResizeScratch local_scratch;
  BgraResizeScratch* s = scratch != nullptr ? scratch : &local_scratch;
  if (s->cached_src_width != src_width || s->cached_dst_width != dst_width ||
      s->x_lut.size() != dst_width) {
    s->x_lut.resize(dst_width);
    const double scale_x = static_cast<double>(src_width) / static_cast<double>(dst_width);
    const double max_x = static_cast<double>(src_width - 1u);
    for (uint32_t dx = 0; dx < dst_width; ++dx) {
      const double pos = (static_cast<double>(dx) + 0.5) * scale_x - 0.5;
      const double clamped = std::clamp(pos, 0.0, max_x);
      const auto i0 = static_cast<uint32_t>(clamped);
      const uint32_t i1 = std::min(i0 + 1u, src_width - 1u);
      const auto frac =
          static_cast<uint32_t>(std::lround((clamped - static_cast<double>(i0)) * 256.0));
      s->x_lut[dx] = BgraResizeScratch::AxisSample{i0 * 4u, i1 * 4u, std::min(frac, 256u)};
    }
    s->cached_src_width = src_width;
    s->cached_dst_width = dst_width;
  }
  const auto& x_lut = s->x_lut;

  const double scale_y = static_cast<double>(src_height) / static_cast<double>(dst_height);
  const double max_y = static_cast<double>(src_height - 1u);
  const size_t dst_stride = static_cast<size_t>(dst_width) * 4u;

  for (uint32_t dy = 0; dy < dst_height; ++dy) {
    const double pos_y = (static_cast<double>(dy) + 0.5) * scale_y - 0.5;
    const double clamped_y = std::clamp(pos_y, 0.0, max_y);
    const auto y0 = static_cast<uint32_t>(clamped_y);
    const uint32_t y1 = std::min(y0 + 1u, src_height - 1u);
    const uint32_t fy = std::min(
        static_cast<uint32_t>(std::lround((clamped_y - static_cast<double>(y0)) * 256.0)), 256u);
    const uint32_t inv_fy = 256u - fy;

    const uint8_t* row0 = src + static_cast<size_t>(y0) * static_cast<size_t>(src_stride);
    const uint8_t* row1 = src + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
    uint8_t* out_row = dst + static_cast<size_t>(dy) * dst_stride;

    for (uint32_t dx = 0; dx < dst_width; ++dx) {
      const auto& sx = x_lut[dx];
      const uint32_t inv_fx = 256u - sx.frac;
      const uint32_t w00 = inv_fx * inv_fy;
      const uint32_t w10 = sx.frac * inv_fy;
      const uint32_t w01 = inv_fx * fy;
      const uint32_t w11 = sx.frac * fy;

      const uint8_t* p00 = row0 + sx.i0;
      const uint8_t* p10 = row0 + sx.i1;
      const uint8_t* p01 = row1 + sx.i0;
      const uint8_t* p11 = row1 + sx.i1;

      uint8_t* out_px = out_row + static_cast<size_t>(dx) * 4u;
      out_px[0] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxB]) * w00 + static_cast<uint32_t>(p10[kIdxB]) * w10 +
           static_cast<uint32_t>(p01[kIdxB]) * w01 + static_cast<uint32_t>(p11[kIdxB]) * w11 +
           32768u) >>
          16u);
      out_px[1] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxG]) * w00 + static_cast<uint32_t>(p10[kIdxG]) * w10 +
           static_cast<uint32_t>(p01[kIdxG]) * w01 + static_cast<uint32_t>(p11[kIdxG]) * w11 +
           32768u) >>
          16u);
      out_px[2] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxR]) * w00 + static_cast<uint32_t>(p10[kIdxR]) * w10 +
           static_cast<uint32_t>(p01[kIdxR]) * w01 + static_cast<uint32_t>(p11[kIdxR]) * w11 +
           32768u) >>
          16u);
      if constexpr (kForceOpaque) {
        out_px[3] = 0xFFu;
      } else {
        out_px[3] = static_cast<uint8_t>(
            (static_cast<uint32_t>(p00[kIdxA]) * w00 + static_cast<uint32_t>(p10[kIdxA]) * w10 +
             static_cast<uint32_t>(p01[kIdxA]) * w01 + static_cast<uint32_t>(p11[kIdxA]) * w11 +
             32768u) >>
            16u);
      }
    }
  }
}

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)

std::atomic<uint64_t> g_portal_token_seq{1};

std::string MakeUniquePortalToken(std::string_view prefix) {
  const uint64_t seq = g_portal_token_seq.fetch_add(1u, std::memory_order_relaxed);
  return std::string(prefix) + "_" + std::to_string(static_cast<int64_t>(::getpid())) + "_" +
         std::to_string(seq);
}

std::string SanitizeSenderForObjectPath(const char* unique_name) {
  if (unique_name == nullptr) return {};
  std::string out(unique_name);
  if (!out.empty() && out.front() == ':') {
    out.erase(out.begin());
  }
  for (char& ch : out) {
    if (ch == '.') ch = '_';
  }
  return out;
}

PixelFormat32 MapSpaVideoFormat(uint32_t spa_fmt) noexcept {
  switch (spa_fmt) {
    case SPA_VIDEO_FORMAT_BGRA:
      return PixelFormat32::kBgra;
    case SPA_VIDEO_FORMAT_BGRx:
      return PixelFormat32::kBgrx;
    case SPA_VIDEO_FORMAT_RGBA:
      return PixelFormat32::kRgba;
    case SPA_VIDEO_FORMAT_RGBx:
      return PixelFormat32::kRgbx;
    default:
      return PixelFormat32::kBgrx;
  }
}

struct PortalWaitCancelHandle {
  std::mutex mutex;
  bool cancelled = false;
  GMainContext* context = nullptr;
  GMainLoop* loop = nullptr;

  void Cancel() {
    std::lock_guard<std::mutex> lock(mutex);
    cancelled = true;
    if (context != nullptr && loop != nullptr) {
      g_main_loop_quit(loop);
      g_main_context_wakeup(context);
    }
  }
};

struct PortalRequestState {
  GMainLoop* loop = nullptr;
  bool got_response = false;
  bool timed_out = false;
  uint32_t response_code = 2u;
  GVariant* results = nullptr;

  ~PortalRequestState() {
    if (results != nullptr) {
      g_variant_unref(results);
      results = nullptr;
    }
  }
};

void OnPortalRequestResponse(GDBusConnection* /*conn*/, const gchar* /*sender_name*/,
                             const gchar* /*object_path*/, const gchar* /*interface_name*/,
                             const gchar* /*signal_name*/, GVariant* parameters,
                             gpointer user_data) {
  auto* st = static_cast<PortalRequestState*>(user_data);
  if (st == nullptr || st->got_response || parameters == nullptr) return;
  guint32 code = 2u;
  GVariant* dict = nullptr;
  g_variant_get(parameters, "(u@a{sv})", &code, &dict);
  st->response_code = static_cast<uint32_t>(code);
  st->results = dict;  // Takes ownership from g_variant_get "@a{sv}"
  st->got_response = true;
  if (st->loop != nullptr) {
    g_main_loop_quit(st->loop);
  }
}

gboolean OnPortalRequestTimeout(gpointer user_data) {
  auto* st = static_cast<PortalRequestState*>(user_data);
  if (st != nullptr) {
    st->timed_out = true;
    if (st->loop != nullptr) {
      g_main_loop_quit(st->loop);
    }
  }
  return G_SOURCE_REMOVE;
}

uint32_t QueryPortalUint32Property(GDBusConnection* bus, const char* prop_name,
                                   uint32_t fallback) {
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", "org.freedesktop.portal.ScreenCast", prop_name),
      G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
    return fallback;
  }
  if (reply == nullptr) return fallback;
  GVariant* inner = nullptr;
  g_variant_get(reply, "(v)", &inner);
  uint32_t value = fallback;
  if (inner != nullptr) {
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
      value = static_cast<uint32_t>(g_variant_get_uint32(inner));
    }
    g_variant_unref(inner);
  }
  g_variant_unref(reply);
  return value;
}

void ClosePortalSession(const std::string& session_handle) {
  if (session_handle.empty()) return;
  GError* err = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
    return;
  }
  if (bus == nullptr) return;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", session_handle.c_str(),
      "org.freedesktop.portal.Session", "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000,
      nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
  }
  if (reply != nullptr) {
    g_variant_unref(reply);
  }
  g_object_unref(bus);
}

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
        // Parse logical_monitors (child 2) for accurate primary, origin, scale, and rotation.
        struct LogicalMonitorGeometry {
          double x = 0.0;
          double y = 0.0;
          double scale = 1.0;
          uint32_t rotate_deg = 0;
          bool primary = false;
        };
        std::unordered_map<std::string, LogicalMonitorGeometry> logical_by_connector;
        if (g_variant_n_children(res) >= 3) {
          GVariant* logicals = g_variant_get_child_value(res, 2);
          const gsize nl = g_variant_n_children(logicals);
          for (gsize li = 0; li < nl; ++li) {
            GVariant* lm = g_variant_get_child_value(logicals, li);
            gint32 lx = 0;
            gint32 ly = 0;
            gdouble lscale = 1.0;
            guint32 transform = 0;
            gboolean is_primary = FALSE;
            GVariant* lm_mons = nullptr;
            GVariant* lm_props = nullptr;
            g_variant_get(lm, "(iidub@a(ssss)@a{sv})", &lx, &ly, &lscale, &transform, &is_primary,
                          &lm_mons, &lm_props);
            uint32_t rot = 0;
            switch (transform & 3u) {
              case 1u:
                rot = 90u;
                break;
              case 2u:
                rot = 180u;
                break;
              case 3u:
                rot = 270u;
                break;
              default:
                rot = 0u;
                break;
            }
            const LogicalMonitorGeometry geom{
                .x = static_cast<double>(lx),
                .y = static_cast<double>(ly),
                .scale = lscale > 0.0 ? static_cast<double>(lscale) : 1.0,
                .rotate_deg = rot,
                .primary = (is_primary != FALSE),
            };
            if (lm_mons != nullptr) {
              const gsize nmons = g_variant_n_children(lm_mons);
              for (gsize mi = 0; mi < nmons; ++mi) {
                GVariant* ms = g_variant_get_child_value(lm_mons, mi);
                const gchar* c_conn = nullptr;
                const gchar* c_vend = nullptr;
                const gchar* c_prod = nullptr;
                const gchar* c_ser = nullptr;
                g_variant_get(ms, "(&s&s&s&s)", &c_conn, &c_vend, &c_prod, &c_ser);
                if (c_conn != nullptr && *c_conn != '\0') {
                  logical_by_connector[std::string(c_conn)] = geom;
                }
                g_variant_unref(ms);
              }
              g_variant_unref(lm_mons);
            }
            if (lm_props != nullptr) g_variant_unref(lm_props);
            g_variant_unref(lm);
          }
          g_variant_unref(logicals);
        }

        // Parse monitors tuple (serial, monitors, logical_monitors, properties).
        GVariant* monitors = g_variant_get_child_value(res, 1);
        const gsize n = g_variant_n_children(monitors);
        bool any_primary = false;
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
          d.primary = false;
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
          if (d.supported_resolutions.empty()) {
            d.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
          }
          if (connector != nullptr) {
            if (const auto lit = logical_by_connector.find(std::string(connector));
                lit != logical_by_connector.end()) {
              d.coord_x = lit->second.x;
              d.coord_y = lit->second.y;
              d.rotate_deg = lit->second.rotate_deg;
              d.primary = lit->second.primary;
              if (d.current_resolution_index < d.supported_resolutions.size()) {
                d.supported_resolutions[d.current_resolution_index].scale = lit->second.scale;
              }
            }
          }
          if (d.primary) any_primary = true;
          g_variant_unref(spec);
          g_variant_unref(mon);
          displays.push_back(std::move(d));
        }
        if (!displays.empty() && !any_primary) {
          displays[0].primary = true;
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
    ctx->target_width = static_cast<uint32_t>(std::lround(width));
    ctx->target_height = static_cast<uint32_t>(std::lround(height));
    ctx->target_fps = fps + kCaptureFpsHeadroom;
    ctx->on_frame = std::move(on_frame);
    ctx->on_error_stopped = std::move(on_error_stopped);
    ctx->on_size_change = std::move(on_size_change);

    // Negotiate xdg-desktop-portal ScreenCast v5 session with persist_mode = 2 (ADR-0003 §4.3).
    uint32_t pw_node_id = 0;
    int pw_fd = -1;
    std::string session_handle;
    uint32_t negotiated_cursor_mode = kPortalCursorEmbedded;
    if (!OpenPortalStream(object_id, &pw_fd, &pw_node_id, &session_handle,
                          &negotiated_cursor_mode)) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: ScreenCast portal unavailable or cancelled");
      return false;
    }

    ctx->portal_session_handle = std::move(session_handle);
    ctx->cursor_mode = negotiated_cursor_mode;
    ctx->show_cursor_ptr = &show_cursor_;
    ctx->pw_fd = pw_fd;
    ctx->loop = pw_thread_loop_new("openpico-pw-capture", nullptr);
    if (ctx->loop == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }

    ctx->context = pw_context_new(pw_thread_loop_get_loop(ctx->loop), nullptr, 0);
    if (ctx->context == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }

    ctx->core = pw_context_connect_fd(ctx->context, pw_fd, nullptr, 0);
    if (ctx->core == nullptr) {
      DestroyStream(std::move(ctx));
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
      DestroyStream(std::move(ctx));
      return false;
    }
    pw_stream_add_listener(ctx->stream, &ctx->stream_listener, &kStreamEvents, ctx.get());

    uint8_t pod_buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const spa_rectangle def_size = SPA_RECTANGLE(ctx->target_width, ctx->target_height);
    const spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    // Allow portrait 4K (2160x3840) and landscape 5K (5760x3240) without height clipping.
    const spa_rectangle max_size = SPA_RECTANGLE(kCaptureMaxDimension, kCaptureMaxDimension);
    const spa_fraction def_fps = SPA_FRACTION(static_cast<uint32_t>(ctx->target_fps), 1);
    const spa_fraction min_fps = SPA_FRACTION(0, 1);
    const spa_fraction max_fps = SPA_FRACTION(240, 1);

    // Omit SPA_FORMAT_VIDEO_modifier so GNOME Mutter negotiates CPU-accessible linear MemFd
    // buffers on NVIDIA/AMD GPUs instead of vendor-tiled DMA-BUF modifiers.
    const spa_pod* params[1];
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                               SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps)));

    const int conn_res = pw_stream_connect(
        ctx->stream, PW_DIRECTION_INPUT, pw_node_id,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
        params, 1);
    if (conn_res < 0 || pw_thread_loop_start(ctx->loop) < 0) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: pw_stream_connect/start failed (rc={})", conn_res);
      DestroyStream(std::move(ctx));
      return false;
    }

    OPENPICO_LOG_INFO(
        "PortalPipeWireCapture: started stream object_id={} node={} target={}x{}@{}fps cursor={}",
        object_id, pw_node_id, ctx->target_width, ctx->target_height, ctx->target_fps,
        ctx->cursor_mode);

    std::lock_guard<std::mutex> lock(mutex_);
    streams_[object_id] = std::move(ctx);
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::shared_ptr<PortalWaitCancelHandle> waiter;
    std::unique_ptr<StreamContext> ctx;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (const auto wit = active_waiters_.find(object_id); wit != active_waiters_.end()) {
        waiter = wit->second;
      }
      if (const auto it = streams_.find(object_id); it != streams_.end()) {
        ctx = std::move(it->second);
        streams_.erase(it);
      }
    }
    if (waiter != nullptr) waiter->Cancel();
    DestroyStream(std::move(ctx));
  }

  void StopAll() override {
    std::vector<std::shared_ptr<PortalWaitCancelHandle>> waiters;
    std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> all;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      waiters.reserve(active_waiters_.size());
      for (const auto& [id, w] : active_waiters_) {
        (void)id;
        if (w != nullptr) waiters.push_back(w);
      }
      all.swap(streams_);
    }
    for (const auto& w : waiters) {
      w->Cancel();
    }
    for (auto& [id, ctx] : all) {
      (void)id;
      DestroyStream(std::move(ctx));
    }
  }

  void SetShowCursor(bool show) override { show_cursor_.store(show, std::memory_order_release); }

  void RequestPermission(bool reset) override {
    if (reset) {
      ClearAllPortalRestoreTokens(DefaultPortalTokenFilePath());
    }
  }

 private:
  struct StreamContext {
    uint64_t object_id = 0;
    uint32_t target_width = 1920;
    uint32_t target_height = 1080;
    int32_t target_fps = 65;
    uint32_t cursor_mode = kPortalCursorEmbedded;
    uint32_t ring_index = 0;
    uint32_t frame_counter = 0;
    int64_t last_emit_us = 0;
    uint64_t unmapped_drop_count = 0;
    bool was_streaming = false;
    bool error_notified = false;
    std::atomic<bool> stopping{false};
    std::atomic<bool>* show_cursor_ptr = nullptr;
    std::string portal_session_handle;
    int pw_fd = -1;
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook stream_listener{};
    spa_video_info_raw video_info{};
    CapturedFrame reusable_frame{};
    BgraResizeScratch resize_scratch{};
    uint32_t cached_cursor_id = 0;
    uint32_t cached_cursor_w = 0;
    uint32_t cached_cursor_h = 0;
    uint32_t cached_cursor_stride = 0;
    PixelFormat32 cached_cursor_fmt = PixelFormat32::kBgra;
    std::vector<uint8_t> cached_cursor_pixels;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;
  };

  static void DestroyStream(std::unique_ptr<StreamContext> ctx) {
    if (ctx == nullptr) return;
    ctx->stopping.store(true, std::memory_order_release);
    if (ctx->loop != nullptr) {
      if (ctx->stream != nullptr) {
        pw_thread_loop_lock(ctx->loop);
        (void)pw_stream_disconnect(ctx->stream);
        pw_thread_loop_unlock(ctx->loop);
      }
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
    if (!ctx->portal_session_handle.empty()) {
      ClosePortalSession(ctx->portal_session_handle);
    }
  }

  static void OnStreamStateChanged(void* userdata, pw_stream_state /*old_state*/,
                                   pw_stream_state state, const char* error) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr || ctx->stopping.load(std::memory_order_acquire)) return;
    if (state == PW_STREAM_STATE_STREAMING) {
      ctx->was_streaming = true;
      return;
    }
    const bool unexpected_disconnect =
        (state == PW_STREAM_STATE_UNCONNECTED && ctx->was_streaming);
    if ((state == PW_STREAM_STATE_ERROR || unexpected_disconnect) && !ctx->error_notified) {
      ctx->error_notified = true;
      OPENPICO_LOG_WARN("PortalPipeWireCapture: stream {} stopped ({}: {})", ctx->object_id,
                        state == PW_STREAM_STATE_ERROR ? "error" : "portal-disconnected",
                        error != nullptr ? error : "none");
      if (ctx->on_error_stopped) {
        ctx->on_error_stopped(ctx->object_id);
      }
    }
  }

  static void OnStreamParamChanged(void* userdata, uint32_t id, const spa_pod* param) {
    if (param == nullptr || id != SPA_PARAM_Format) return;
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr || ctx->stopping.load(std::memory_order_acquire)) return;

    if (spa_format_video_raw_parse(param, &ctx->video_info) < 0) return;

    const uint32_t w = ctx->video_info.size.width;
    const uint32_t h = ctx->video_info.size.height;
    if (w == 0 || h == 0) return;

    OPENPICO_LOG_INFO("PortalPipeWireCapture: negotiated {}x{} fmt={} modifier={:#x}", w, h,
                      static_cast<uint32_t>(ctx->video_info.format), ctx->video_info.modifier);

    // Respond with SPA_PARAM_Buffers preferring CPU-accessible linear MemFd / MemPtr
    // so both NVENC (CPU BGRA upload) and VA-API receive crisp linear BGRA frames without
    // tiled GPU modifier issues.
    const int32_t stride = static_cast<int32_t>(w * 4u);
    const int32_t size = static_cast<int32_t>(static_cast<uint64_t>(w) * h * 4ULL);
    const int32_t data_types = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);

    uint8_t pod_buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const spa_pod* update_params[2];
    update_params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(size), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
        SPA_PARAM_BUFFERS_align, SPA_POD_Int(16), SPA_PARAM_BUFFERS_dataType,
        SPA_POD_Int(data_types)));
    const int32_t cursor_min = static_cast<int32_t>(sizeof(spa_meta_cursor));
    const int32_t cursor_def = static_cast<int32_t>(sizeof(spa_meta_cursor) +
                                                    sizeof(spa_meta_bitmap) + 128u * 128u * 4u);
    const int32_t cursor_max = static_cast<int32_t>(sizeof(spa_meta_cursor) +
                                                    sizeof(spa_meta_bitmap) + 256u * 256u * 4u);
    update_params[1] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
        SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(cursor_def, cursor_min, cursor_max)));
    (void)pw_stream_update_params(ctx->stream, update_params, 2);

    if (ctx->on_size_change) {
      ctx->on_size_change(static_cast<double>(w), static_cast<double>(h), ctx->object_id);
    }
  }

  static void OnStreamProcess(void* userdata) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr) return;

    // Drain any queued older buffers so we always encode the freshest frame (minimal latency).
    pw_buffer* pw_buf = nullptr;
    while (true) {
      pw_buffer* next = pw_stream_dequeue_buffer(ctx->stream);
      if (next == nullptr) break;
      if (pw_buf != nullptr) {
        pw_stream_queue_buffer(ctx->stream, pw_buf);
      }
      pw_buf = next;
    }
    if (pw_buf == nullptr) return;

    if (ctx->stopping.load(std::memory_order_acquire) || !ctx->on_frame) {
      pw_stream_queue_buffer(ctx->stream, pw_buf);
      return;
    }

    // Monotonic frame pacing: avoid burning CPU/IPC above target_fps on 120/160/240 Hz monitors.
    const int64_t now_us = base::TimestampUs();
    const int64_t min_interval_us = static_cast<int64_t>(
        (1000000.0 / static_cast<double>(std::max<int32_t>(1, ctx->target_fps))) * 0.85);
    if (ctx->last_emit_us > 0 && (now_us - ctx->last_emit_us) < min_interval_us) {
      pw_stream_queue_buffer(ctx->stream, pw_buf);
      return;
    }

    spa_buffer* spa_buf = pw_buf->buffer;
    if (spa_buf != nullptr && spa_buf->n_datas > 0) {
      const spa_data& d = spa_buf->datas[0];
      if (d.chunk != nullptr &&
          (static_cast<uint32_t>(d.chunk->flags) & SPA_CHUNK_FLAG_CORRUPTED) != 0u) {
        pw_stream_queue_buffer(ctx->stream, pw_buf);
        return;
      }

      const uint32_t src_w =
          ctx->video_info.size.width > 0 ? ctx->video_info.size.width : ctx->target_width;
      const uint32_t src_h =
          ctx->video_info.size.height > 0 ? ctx->video_info.size.height : ctx->target_height;
      const uint32_t out_w = ctx->target_width > 0 ? ctx->target_width : src_w;
      const uint32_t out_h = ctx->target_height > 0 ? ctx->target_height : src_h;
      const uint32_t src_stride = (d.chunk != nullptr && d.chunk->stride > 0)
                                      ? static_cast<uint32_t>(d.chunk->stride)
                                      : src_w * 4u;
      const PixelFormat32 pix_fmt = MapSpaVideoFormat(ctx->video_info.format);

      // Reuse persistent StreamContext frame & LUT buffers for zero per-frame heap allocation.
      CapturedFrame& frame = ctx->reusable_frame;
      frame.object_id = ctx->object_id;
      frame.timestamp_ms = now_us / 1000;
      frame.drm_fourcc = kDrmFormatArgb8888;
      frame.drm_modifier = 0;
      frame.cursor_style.reset();

      bool have_frame_data = false;
      if (d.data != nullptr && d.chunk != nullptr && d.chunk->size > 0 &&
          d.chunk->offset <= d.maxsize && d.chunk->size <= (d.maxsize - d.chunk->offset)) {
        const uint64_t needed = static_cast<uint64_t>(src_stride) * static_cast<uint64_t>(src_h);
        if (needed <= static_cast<uint64_t>(d.chunk->size)) {
          const auto* base_ptr = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
          if (ConvertAndResizeToBgra(base_ptr, src_w, src_h, src_stride, pix_fmt, out_w, out_h,
                                     &frame.bgra_pixels, &ctx->resize_scratch)) {
            frame.width = out_w;
            frame.height = out_h;
            frame.stride = out_w * 4u;
            frame.image.type = common::GraphicsImageType::kInvalid;
            frame.image.handle = 0;
            have_frame_data = true;
          }
        }
      } else if (d.type == SPA_DATA_DmaBuf && d.fd >= 0 && ctx->video_info.modifier == 0u &&
                 src_w == out_w && src_h == out_h &&
                 (pix_fmt == PixelFormat32::kBgra || pix_fmt == PixelFormat32::kBgrx)) {
        frame.bgra_pixels.clear();
        frame.width = src_w;
        frame.height = src_h;
        frame.stride = src_stride;
        frame.image.type = common::GraphicsImageType::kVulkanMemoryFd;
        frame.image.handle = static_cast<uint64_t>(d.fd);
        have_frame_data = true;
      }

      // Extract SPA_META_Cursor metadata with full meta->size bounds checking (prevents OOB).
      if (spa_meta* cursor_meta = spa_buffer_find_meta(spa_buf, SPA_META_Cursor);
          cursor_meta != nullptr && cursor_meta->data != nullptr &&
          cursor_meta->size >= sizeof(spa_meta_cursor)) {
        const auto* cursor = static_cast<const spa_meta_cursor*>(cursor_meta->data);
        if (spa_meta_cursor_is_valid(cursor)) {
          frame.cursor_style = MouseCursorStyle::kArrow;
          if (cursor->bitmap_offset >= sizeof(spa_meta_cursor) &&
              cursor->bitmap_offset <= cursor_meta->size &&
              (cursor_meta->size - cursor->bitmap_offset) >= sizeof(spa_meta_bitmap)) {
            const auto* bmp = SPA_MEMBER(cursor, cursor->bitmap_offset, const spa_meta_bitmap);
            size_t bbytes = 0;
            if (bmp != nullptr && (bmp->size.width == 0u || bmp->size.height == 0u)) {
              ctx->cached_cursor_pixels.clear();
              ctx->cached_cursor_id = 0u;
            } else if (bmp != nullptr && spa_meta_bitmap_is_valid(bmp) &&
                       ValidateCursorBitmapMetaBounds(cursor_meta->size, sizeof(spa_meta_cursor),
                                                      cursor->bitmap_offset,
                                                      sizeof(spa_meta_bitmap), bmp->offset,
                                                      bmp->size.width, bmp->size.height,
                                                      bmp->stride, &bbytes)) {
              const auto* bdata = SPA_MEMBER(bmp, bmp->offset, const uint8_t);
              ctx->cached_cursor_id = cursor->id;
              ctx->cached_cursor_w = bmp->size.width;
              ctx->cached_cursor_h = bmp->size.height;
              ctx->cached_cursor_stride = static_cast<uint32_t>(bmp->stride);
              ctx->cached_cursor_fmt = MapSpaVideoFormat(bmp->format);
              ctx->cached_cursor_pixels.assign(bdata, bdata + bbytes);
            }
          }
          const bool want_cursor =
              ctx->show_cursor_ptr == nullptr ||
              ctx->show_cursor_ptr->load(std::memory_order_acquire);
          if (have_frame_data && ctx->cursor_mode == kPortalCursorMetadata && want_cursor &&
              !frame.bgra_pixels.empty() && !ctx->cached_cursor_pixels.empty() &&
              cursor->id == ctx->cached_cursor_id) {
            (void)CompositeCursorBitmapToBgra(
                ctx->cached_cursor_pixels.data(), ctx->cached_cursor_w, ctx->cached_cursor_h,
                ctx->cached_cursor_stride, ctx->cached_cursor_fmt, cursor->position.x,
                cursor->position.y, cursor->hotspot.x, cursor->hotspot.y, src_w, src_h, frame.width,
                frame.height, &frame.bgra_pixels);
          }
        }
      }

      if (have_frame_data) {
        ctx->last_emit_us = now_us;
        frame.frame_index = ++ctx->frame_counter;
        frame.ring_slot = ctx->ring_index;
        ctx->ring_index = (ctx->ring_index + 1u) % kCaptureFrameRingSlots;
        ctx->on_frame(frame);
      } else {
        const uint64_t drops = ++ctx->unmapped_drop_count;
        if (drops <= 5u || (drops % 60u) == 0u) {
          OPENPICO_LOG_WARN(
              "PortalPipeWireCapture: dropped unmappable frame #{} (type={} fd={} data={} "
              "modifier={:#x} src={}x{} dst={}x{})",
              drops, static_cast<uint32_t>(d.type), d.fd, d.data != nullptr ? "yes" : "null",
              ctx->video_info.modifier, src_w, src_h, out_w, out_h);
        }
      }
    }
    pw_stream_queue_buffer(ctx->stream, pw_buf);
  }

  bool CallPortalRequest(GDBusConnection* bus, uint64_t object_id, const char* method_name,
                         GVariant* params, const std::string& expected_req_path,
                         uint32_t timeout_ms, uint32_t* out_response_code,
                         GVariant** out_results) {
    GMainContext* main_ctx = g_main_context_new();
    GMainLoop* loop = g_main_loop_new(main_ctx, FALSE);
    g_main_context_push_thread_default(main_ctx);

    auto cancel_handle = std::make_shared<PortalWaitCancelHandle>();
    {
      std::lock_guard<std::mutex> lock(cancel_handle->mutex);
      cancel_handle->context = main_ctx;
      cancel_handle->loop = loop;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_waiters_[object_id] = cancel_handle;
    }

    PortalRequestState state{};
    state.loop = loop;

    // Subscribe BEFORE issuing the D-Bus call to avoid missing fast cached Response signals.
    guint sub_id = g_dbus_connection_signal_subscribe(
        bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
        expected_req_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnPortalRequestResponse,
        &state, nullptr);

    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", method_name, params, G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kPortalFastTimeoutMs), nullptr, &err);

    bool ok = false;
    if (err != nullptr || reply == nullptr) {
      if (err != nullptr) {
        OPENPICO_LOG_WARN("PortalPipeWireCapture: {} failed: {}", method_name, err->message);
        g_error_free(err);
      }
    } else {
      const gchar* actual_path = nullptr;
      g_variant_get(reply, "(&o)", &actual_path);
      if (actual_path != nullptr && expected_req_path != actual_path && !state.got_response) {
        g_dbus_connection_signal_unsubscribe(bus, sub_id);
        sub_id = g_dbus_connection_signal_subscribe(
            bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
            actual_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnPortalRequestResponse, &state,
            nullptr);
      }
      g_variant_unref(reply);

      bool already_cancelled = false;
      {
        std::lock_guard<std::mutex> lock(cancel_handle->mutex);
        already_cancelled = cancel_handle->cancelled;
      }
      if (!state.got_response && !already_cancelled) {
        GSource* timeout_src = g_timeout_source_new(timeout_ms);
        g_source_set_callback(timeout_src, &OnPortalRequestTimeout, &state, nullptr);
        g_source_attach(timeout_src, main_ctx);
        g_main_loop_run(loop);
        g_source_destroy(timeout_src);
        g_source_unref(timeout_src);
      }

      if (state.got_response) {
        if (out_response_code != nullptr) *out_response_code = state.response_code;
        if (out_results != nullptr) {
          *out_results = state.results;
          state.results = nullptr;  // Transfer ownership to caller
        }
        ok = true;
      } else if (state.timed_out) {
        OPENPICO_LOG_WARN("PortalPipeWireCapture: {} timed out after {} ms", method_name,
                          timeout_ms);
      }
    }

    if (sub_id != 0u) {
      g_dbus_connection_signal_unsubscribe(bus, sub_id);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_waiters_.erase(object_id);
    }
    {
      std::lock_guard<std::mutex> lock(cancel_handle->mutex);
      cancel_handle->context = nullptr;
      cancel_handle->loop = nullptr;
    }
    g_main_context_pop_thread_default(main_ctx);
    g_main_loop_unref(loop);
    g_main_context_unref(main_ctx);
    return ok;
  }

  bool OpenPortalStreamAttempt(GDBusConnection* bus, const std::string& sender, uint64_t object_id,
                               uint32_t source_types, uint32_t cursor_mode,
                               const std::filesystem::path& token_path,
                               const std::string& token_key, const std::string& restore_token,
                               int* out_fd, uint32_t* out_node_id, std::string* out_session_handle,
                               bool* out_cancelled) {
    if (out_cancelled != nullptr) *out_cancelled = false;

    // 1. CreateSession
    const std::string create_tok = MakeUniquePortalToken("openpico_create");
    const std::string sess_tok = MakeUniquePortalToken("openpico_sess");
    const std::string create_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + create_tok;

    GVariantBuilder create_opts;
    g_variant_builder_init(&create_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&create_opts, "{sv}", "handle_token",
                          g_variant_new_string(create_tok.c_str()));
    g_variant_builder_add(&create_opts, "{sv}", "session_handle_token",
                          g_variant_new_string(sess_tok.c_str()));

    uint32_t resp_code = 2u;
    GVariant* results = nullptr;
    if (!CallPortalRequest(bus, object_id, "CreateSession", g_variant_new("(a{sv})", &create_opts),
                           create_req_path, kPortalFastTimeoutMs, &resp_code, &results) ||
        resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      return false;
    }

    std::string session_handle;
    if (GVariant* sh = g_variant_lookup_value(results, "session_handle", nullptr); sh != nullptr) {
      if (g_variant_is_of_type(sh, G_VARIANT_TYPE_STRING) ||
          g_variant_is_of_type(sh, G_VARIANT_TYPE_OBJECT_PATH)) {
        session_handle = g_variant_get_string(sh, nullptr);
      }
      g_variant_unref(sh);
    }
    g_variant_unref(results);
    results = nullptr;
    if (session_handle.empty()) return false;

    // 2. SelectSources (passes saved restore_token for silent re-authorization)
    const std::string select_tok = MakeUniquePortalToken("openpico_select");
    const std::string select_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + select_tok;

    GVariantBuilder select_opts;
    g_variant_builder_init(&select_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&select_opts, "{sv}", "handle_token",
                          g_variant_new_string(select_tok.c_str()));
    g_variant_builder_add(&select_opts, "{sv}", "types", g_variant_new_uint32(source_types));
    g_variant_builder_add(&select_opts, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&select_opts, "{sv}", "cursor_mode", g_variant_new_uint32(cursor_mode));
    g_variant_builder_add(&select_opts, "{sv}", "persist_mode",
                          g_variant_new_uint32(kPortalPersistRevoked));
    if (!restore_token.empty()) {
      g_variant_builder_add(&select_opts, "{sv}", "restore_token",
                            g_variant_new_string(restore_token.c_str()));
    }

    resp_code = 2u;
    if (!CallPortalRequest(bus, object_id, "SelectSources",
                           g_variant_new("(oa{sv})", session_handle.c_str(), &select_opts),
                           select_req_path, kPortalFastTimeoutMs, &resp_code, &results) ||
        resp_code != 0u) {
      if (results != nullptr) g_variant_unref(results);
      ClosePortalSession(session_handle);
      return false;
    }
    if (results != nullptr) {
      g_variant_unref(results);
      results = nullptr;
    }

    // 3. Start (silent if valid restore_token; otherwise prompts desktop consent dialog)
    const std::string start_tok = MakeUniquePortalToken("openpico_start");
    const std::string start_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + start_tok;

    GVariantBuilder start_opts;
    g_variant_builder_init(&start_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&start_opts, "{sv}", "handle_token",
                          g_variant_new_string(start_tok.c_str()));

    resp_code = 2u;
    const bool start_replied = CallPortalRequest(
        bus, object_id, "Start",
        g_variant_new("(osa{sv})", session_handle.c_str(), "", &start_opts), start_req_path,
        kPortalInteractiveTimeoutMs, &resp_code, &results);
    if (!start_replied || resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      if (out_cancelled != nullptr && (!start_replied || resp_code == 1u)) {
        *out_cancelled = !start_replied || (restore_token.empty() && resp_code == 1u);
      }
      ClosePortalSession(session_handle);
      return false;
    }

    // Persist updated restore_token atomically per-display for future zero-prompt capture.
    if (const gchar* new_token = nullptr;
        g_variant_lookup(results, "restore_token", "&s", &new_token) && new_token != nullptr &&
        *new_token != '\0') {
      (void)SavePortalRestoreToken(token_path, token_key, new_token);
    }

    uint32_t node_id = 0;
    if (GVariant* streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
        streams != nullptr) {
      if (g_variant_n_children(streams) > 0) {
        GVariant* first = g_variant_get_child_value(streams, 0);
        guint32 nid = 0;
        g_variant_get_child(first, 0, "u", &nid);
        node_id = static_cast<uint32_t>(nid);
        g_variant_unref(first);
      }
      g_variant_unref(streams);
    }
    g_variant_unref(results);
    results = nullptr;

    if (node_id == 0u) {
      ClosePortalSession(session_handle);
      return false;
    }

    // 4. OpenPipeWireRemote -> acquire PipeWire remote FD via GUnixFDList
    GVariantBuilder open_opts;
    g_variant_builder_init(&open_opts, G_VARIANT_TYPE_VARDICT);
    GUnixFDList* fd_list = nullptr;
    GError* err = nullptr;
    GVariant* open_reply = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session_handle.c_str(), &open_opts), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kPortalFastTimeoutMs), nullptr, &fd_list, nullptr,
        &err);
    if (err != nullptr || open_reply == nullptr || fd_list == nullptr) {
      if (err != nullptr) {
        OPENPICO_LOG_WARN("PortalPipeWireCapture: OpenPipeWireRemote failed: {}", err->message);
        g_error_free(err);
      }
      if (open_reply != nullptr) g_variant_unref(open_reply);
      if (fd_list != nullptr) g_object_unref(fd_list);
      ClosePortalSession(session_handle);
      return false;
    }

    gint32 fd_index = -1;
    g_variant_get(open_reply, "(h)", &fd_index);
    const int pw_fd = g_unix_fd_list_get(fd_list, fd_index, &err);
    g_variant_unref(open_reply);
    g_object_unref(fd_list);

    if (err != nullptr || pw_fd < 0) {
      if (err != nullptr) g_error_free(err);
      if (pw_fd >= 0) ::close(pw_fd);
      ClosePortalSession(session_handle);
      return false;
    }

    (void)::fcntl(pw_fd, F_SETFD, FD_CLOEXEC);
    *out_fd = pw_fd;
    *out_node_id = node_id;
    *out_session_handle = std::move(session_handle);
    return true;
  }

  bool OpenPortalStream(uint64_t object_id, int* out_fd, uint32_t* out_node_id,
                        std::string* out_session_handle, uint32_t* out_cursor_mode) {
    if (out_fd == nullptr || out_node_id == nullptr || out_session_handle == nullptr) return false;

    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr || bus == nullptr) {
      if (err != nullptr) g_error_free(err);
      return false;
    }

    const std::string sender = SanitizeSenderForObjectPath(g_dbus_connection_get_unique_name(bus));
    if (sender.empty()) {
      g_object_unref(bus);
      return false;
    }

    const uint32_t avail_sources =
        QueryPortalUint32Property(bus, "AvailableSourceTypes", kPortalSourceMonitor);
    const uint32_t avail_cursors =
        QueryPortalUint32Property(bus, "AvailableCursorModes", kPortalCursorEmbedded);

    const bool is_virtual = (ExtractDisplayType(object_id) == DisplayType::kVirtual);
    const std::string token_key = MakePortalTokenKey(is_virtual, object_id);
    const std::string legacy_key = is_virtual ? "virtual" : "monitor";
    const uint32_t source_types =
        (is_virtual && (avail_sources & kPortalSourceVirtual) != 0u) ? kPortalSourceVirtual
                                                                     : kPortalSourceMonitor;
    const uint32_t cursor_mode = SelectPortalCursorMode(avail_cursors);
    if (out_cursor_mode != nullptr) *out_cursor_mode = cursor_mode;

    const std::filesystem::path token_path = DefaultPortalTokenFilePath();
    const std::string saved_token =
        LoadPortalRestoreTokenForDisplay(token_path, is_virtual, object_id);

    bool cancelled = false;
    bool ok = OpenPortalStreamAttempt(bus, sender, object_id, source_types, cursor_mode, token_path,
                                      token_key, saved_token, out_fd, out_node_id,
                                      out_session_handle, &cancelled);
    if (!ok && !saved_token.empty() && !cancelled) {
      OPENPICO_LOG_WARN(
          "PortalPipeWireCapture: saved restore_token for '{}' failed; clearing and retrying "
          "interactively",
          token_key);
      ClearPortalRestoreToken(token_path, token_key);
      ClearPortalRestoreToken(token_path, legacy_key);
      ok = OpenPortalStreamAttempt(bus, sender, object_id, source_types, cursor_mode, token_path,
                                   token_key, "", out_fd, out_node_id, out_session_handle,
                                   &cancelled);
    }

    g_object_unref(bus);
    return ok;
  }

  mutable std::mutex mutex_;
  std::atomic<bool> show_cursor_{true};
  std::unordered_map<uint64_t, std::shared_ptr<PortalWaitCancelHandle>> active_waiters_;
  std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> streams_;
};

#endif

}  // namespace

bool NormalizeRowMajorToBgra(const uint8_t* src, uint32_t width, uint32_t height,
                             uint32_t src_stride, PixelFormat32 src_format,
                             std::vector<uint8_t>* out_bgra) {
  if (src == nullptr || out_bgra == nullptr || width == 0 || height == 0 ||
      width > kMaxSupportedDim || height > kMaxSupportedDim) {
    return false;
  }
  const uint64_t row_bytes64 = static_cast<uint64_t>(width) * 4ULL;
  if (static_cast<uint64_t>(src_stride) < row_bytes64) {
    return false;
  }
  const size_t row_bytes = static_cast<size_t>(row_bytes64);
  const size_t total_bytes = row_bytes * static_cast<size_t>(height);
  out_bgra->resize(total_bytes);
  uint8_t* dst = out_bgra->data();

  if (src_format == PixelFormat32::kBgra) {
    if (src_stride == row_bytes) {
      std::memcpy(dst, src, total_bytes);
    } else {
      for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                    src + static_cast<size_t>(y) * static_cast<size_t>(src_stride), row_bytes);
      }
    }
    return true;
  }

  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* s_row = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
    uint8_t* d_row = dst + static_cast<size_t>(y) * row_bytes;
    switch (src_format) {
      case PixelFormat32::kBgrx:
        for (uint32_t x = 0; x < width; ++x) {
          const size_t off = static_cast<size_t>(x) * 4u;
          d_row[off + 0u] = s_row[off + 0u];
          d_row[off + 1u] = s_row[off + 1u];
          d_row[off + 2u] = s_row[off + 2u];
          d_row[off + 3u] = 0xFFu;
        }
        break;
      case PixelFormat32::kRgba:
        for (uint32_t x = 0; x < width; ++x) {
          const size_t off = static_cast<size_t>(x) * 4u;
          d_row[off + 0u] = s_row[off + 2u];
          d_row[off + 1u] = s_row[off + 1u];
          d_row[off + 2u] = s_row[off + 0u];
          d_row[off + 3u] = s_row[off + 3u];
        }
        break;
      case PixelFormat32::kRgbx:
        for (uint32_t x = 0; x < width; ++x) {
          const size_t off = static_cast<size_t>(x) * 4u;
          d_row[off + 0u] = s_row[off + 2u];
          d_row[off + 1u] = s_row[off + 1u];
          d_row[off + 2u] = s_row[off + 0u];
          d_row[off + 3u] = 0xFFu;
        }
        break;
      case PixelFormat32::kBgra:
        break;
    }
  }
  return true;
}

bool ConvertAndResizeToBgra(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                            uint32_t src_stride, PixelFormat32 src_format, uint32_t dst_width,
                            uint32_t dst_height, std::vector<uint8_t>* out_bgra,
                            BgraResizeScratch* scratch) {
  if (src == nullptr || out_bgra == nullptr || src_width == 0 || src_height == 0 ||
      dst_width == 0 || dst_height == 0 || src_width > kMaxSupportedDim ||
      src_height > kMaxSupportedDim || dst_width > kMaxSupportedDim ||
      dst_height > kMaxSupportedDim) {
    return false;
  }
  if (static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(src_width) * 4ULL) {
    return false;
  }
  if (src_width == dst_width && src_height == dst_height) {
    return NormalizeRowMajorToBgra(src, src_width, src_height, src_stride, src_format, out_bgra);
  }

  const size_t total_bytes =
      static_cast<size_t>(dst_width) * static_cast<size_t>(dst_height) * 4u;
  out_bgra->resize(total_bytes);
  uint8_t* dst = out_bgra->data();

  switch (src_format) {
    case PixelFormat32::kBgra:
      BilinearResizeImpl<false, false>(src, src_width, src_height, src_stride, dst_width,
                                       dst_height, dst, scratch);
      return true;
    case PixelFormat32::kBgrx:
      BilinearResizeImpl<false, true>(src, src_width, src_height, src_stride, dst_width,
                                      dst_height, dst, scratch);
      return true;
    case PixelFormat32::kRgba:
      BilinearResizeImpl<true, false>(src, src_width, src_height, src_stride, dst_width,
                                      dst_height, dst, scratch);
      return true;
    case PixelFormat32::kRgbx:
      BilinearResizeImpl<true, true>(src, src_width, src_height, src_stride, dst_width, dst_height,
                                     dst, scratch);
      return true;
  }
  return false;
}

bool ValidateCursorBitmapMetaBounds(size_t meta_size, size_t cursor_struct_size,
                                    uint32_t bitmap_offset, size_t bitmap_struct_size,
                                    uint32_t bitmap_data_offset, uint32_t width, uint32_t height,
                                    int32_t stride, size_t* out_copy_bytes) noexcept {
  if (meta_size < cursor_struct_size || bitmap_offset < cursor_struct_size ||
      bitmap_offset > meta_size || (meta_size - bitmap_offset) < bitmap_struct_size) {
    return false;
  }
  if (width == 0u || height == 0u || width > 256u || height > 256u || stride <= 0) {
    return false;
  }
  const uint64_t min_stride = static_cast<uint64_t>(width) * 4ULL;
  const auto stride64 = static_cast<uint64_t>(stride);
  if (stride64 < min_stride || bitmap_data_offset < bitmap_struct_size) {
    return false;
  }
  const uint64_t pixel_bytes = stride64 * static_cast<uint64_t>(height);
  if (pixel_bytes > 256ULL * 256ULL * 4ULL) {
    return false;
  }
  const uint64_t data_start =
      static_cast<uint64_t>(bitmap_offset) + static_cast<uint64_t>(bitmap_data_offset);
  if (data_start > static_cast<uint64_t>(meta_size) ||
      pixel_bytes > (static_cast<uint64_t>(meta_size) - data_start)) {
    return false;
  }
  if (out_copy_bytes != nullptr) {
    *out_copy_bytes = static_cast<size_t>(pixel_bytes);
  }
  return true;
}

bool CompositeCursorBitmapToBgra(const uint8_t* cursor_pixels, uint32_t cursor_w,
                                 uint32_t cursor_h, uint32_t cursor_stride,
                                 PixelFormat32 cursor_format, int32_t cursor_x, int32_t cursor_y,
                                 int32_t hotspot_x, int32_t hotspot_y, uint32_t src_w,
                                 uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                 std::vector<uint8_t>* dst_bgra) {
  if (cursor_pixels == nullptr || dst_bgra == nullptr || cursor_w == 0 || cursor_h == 0 ||
      src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 ||
      static_cast<uint64_t>(cursor_stride) < static_cast<uint64_t>(cursor_w) * 4ULL) {
    return false;
  }
  const size_t expected_dst = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u;
  if (dst_bgra->size() < expected_dst) return false;

  const double scale_x = static_cast<double>(dst_w) / static_cast<double>(src_w);
  const double scale_y = static_cast<double>(dst_h) / static_cast<double>(src_h);
  const int32_t top_left_x =
      static_cast<int32_t>(std::lround(static_cast<double>(cursor_x - hotspot_x) * scale_x));
  const int32_t top_left_y =
      static_cast<int32_t>(std::lround(static_cast<double>(cursor_y - hotspot_y) * scale_y));
  const auto scaled_w = std::max<uint32_t>(
      1u, static_cast<uint32_t>(std::lround(static_cast<double>(cursor_w) * scale_x)));
  const auto scaled_h = std::max<uint32_t>(
      1u, static_cast<uint32_t>(std::lround(static_cast<double>(cursor_h) * scale_y)));

  const int32_t x_start = std::max<int32_t>(0, top_left_x);
  const int32_t y_start = std::max<int32_t>(0, top_left_y);
  const int32_t x_end = std::min<int32_t>(static_cast<int32_t>(dst_w),
                                          top_left_x + static_cast<int32_t>(scaled_w));
  const int32_t y_end = std::min<int32_t>(static_cast<int32_t>(dst_h),
                                          top_left_y + static_cast<int32_t>(scaled_h));
  if (x_start >= x_end || y_start >= y_end) return true;

  const bool swap_rb =
      (cursor_format == PixelFormat32::kRgba || cursor_format == PixelFormat32::kRgbx);
  const bool force_opaque =
      (cursor_format == PixelFormat32::kBgrx || cursor_format == PixelFormat32::kRgbx);
  const size_t idx_b = swap_rb ? 2u : 0u;
  const size_t idx_r = swap_rb ? 0u : 2u;

  uint8_t* dst = dst_bgra->data();
  for (int32_t dy = y_start; dy < y_end; ++dy) {
    const uint32_t cy = std::min<uint32_t>(
        cursor_h - 1u,
        static_cast<uint32_t>(
            (static_cast<uint64_t>(dy - top_left_y) * cursor_h) / scaled_h));
    const uint8_t* crow = cursor_pixels + static_cast<size_t>(cy) * cursor_stride;
    uint8_t* drow = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_w) * 4u;
    for (int32_t dx = x_start; dx < x_end; ++dx) {
      const uint32_t cx = std::min<uint32_t>(
          cursor_w - 1u,
          static_cast<uint32_t>(
              (static_cast<uint64_t>(dx - top_left_x) * cursor_w) / scaled_w));
      const uint8_t* spx = crow + static_cast<size_t>(cx) * 4u;
      const uint32_t a = force_opaque ? 255u : static_cast<uint32_t>(spx[3]);
      if (a == 0u) continue;
      uint8_t* dpx = drow + static_cast<size_t>(dx) * 4u;
      if (a == 255u) {
        dpx[0] = spx[idx_b];
        dpx[1] = spx[1];
        dpx[2] = spx[idx_r];
        dpx[3] = 0xFFu;
      } else {
        const uint32_t inv_a = 255u - a;
        dpx[0] = static_cast<uint8_t>((static_cast<uint32_t>(spx[idx_b]) * a +
                                       static_cast<uint32_t>(dpx[0]) * inv_a + 127u) /
                                      255u);
        dpx[1] = static_cast<uint8_t>((static_cast<uint32_t>(spx[1]) * a +
                                       static_cast<uint32_t>(dpx[1]) * inv_a + 127u) /
                                      255u);
        dpx[2] = static_cast<uint8_t>((static_cast<uint32_t>(spx[idx_r]) * a +
                                       static_cast<uint32_t>(dpx[2]) * inv_a + 127u) /
                                      255u);
        dpx[3] = 0xFFu;
      }
    }
  }
  return true;
}

uint32_t SelectPortalCursorMode(uint32_t available_modes) noexcept {
  if ((available_modes & kPortalCursorMetadata) != 0u) {
    return kPortalCursorMetadata;
  }
  if ((available_modes & kPortalCursorEmbedded) != 0u) {
    return kPortalCursorEmbedded;
  }
  return kPortalCursorHidden;
}

std::string MakePortalTokenKey(bool is_virtual, uint64_t object_id) {
  const std::string prefix = is_virtual ? "virtual" : "monitor";
  if (object_id == 0u) return prefix;
  return prefix + "_" + std::to_string(object_id);
}

std::string LoadPortalRestoreTokenForDisplay(const std::filesystem::path& path, bool is_virtual,
                                             uint64_t object_id) {
  const std::string specific_key = MakePortalTokenKey(is_virtual, object_id);
  if (std::string tok = LoadPortalRestoreToken(path, specific_key); !tok.empty()) {
    return tok;
  }
  return LoadPortalRestoreToken(path, is_virtual ? "virtual" : "monitor");
}

std::filesystem::path DefaultPortalTokenFilePath() {
  if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && *xdg != '\0') {
    return std::filesystem::path(xdg) / "openpicoconnect" / "portal_tokens.json";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".local" / "state" / "openpicoconnect" /
           "portal_tokens.json";
  }
  return "/tmp/openpicoconnect_portal_tokens.json";
}

std::string LoadPortalRestoreToken(const std::filesystem::path& path, std::string_view key) {
  if (path.empty() || key.empty()) return {};
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  std::ifstream in(path);
  if (!in.is_open()) return {};
  try {
    const auto j = nlohmann::json::parse(in);
    if (!j.is_object()) return {};
    const std::string k(key);
    if (j.contains(k) && j[k].is_string()) {
      return j[k].get<std::string>();
    }
    if (key == "monitor" && j.contains("screencast_restore_token") &&
        j["screencast_restore_token"].is_string()) {
      return j["screencast_restore_token"].get<std::string>();
    }
  } catch (...) {
  }
  return {};
}

bool SavePortalRestoreToken(const std::filesystem::path& path, std::string_view key,
                            std::string_view token) {
  if (path.empty() || key.empty() || token.empty()) return false;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  nlohmann::json j = nlohmann::json::object();
  if (std::ifstream in(path); in.is_open()) {
    try {
      auto existing = nlohmann::json::parse(in);
      if (existing.is_object()) j = std::move(existing);
    } catch (...) {
    }
  }
  j[std::string(key)] = std::string(token);
  return WriteJsonAtomically(path, j);
}

void ClearPortalRestoreToken(const std::filesystem::path& path, std::string_view key) {
  if (path.empty() || key.empty()) return;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  nlohmann::json j = nlohmann::json::object();
  if (std::ifstream in(path); in.is_open()) {
    try {
      auto existing = nlohmann::json::parse(in);
      if (existing.is_object()) j = std::move(existing);
    } catch (...) {
    }
  }
  j.erase(std::string(key));
  if (key == "monitor") {
    j.erase("screencast_restore_token");
  }
  if (j.empty()) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  } else {
    (void)WriteJsonAtomically(path, j);
  }
}

void ClearAllPortalRestoreTokens(const std::filesystem::path& path) {
  if (path.empty()) return;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

std::unique_ptr<ICaptureBackend> CreatePortalPipeWireCapture() {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
  return std::make_unique<PortalPipeWireCapture>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
