#include "openpico/capture/input_capture_portal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/base/unique_handle.h"
#include "openpico/capture/keymap.h"
#include "openpico/common/enums.h"

#if defined(OPENPICO_HAS_GIO)
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <unistd.h>
#endif

#if defined(OPENPICO_HAS_LIBEI)
#include <libei.h>
#endif

namespace openpico::capture {
namespace {

constexpr uint32_t kEvdevKeyEsc = 1u;
constexpr uint32_t kEvdevKeyLeftCtrl = 29u;
constexpr uint32_t kEvdevKeyK = 37u;
constexpr uint32_t kEvdevKeyLeftAlt = 56u;
constexpr uint32_t kEvdevKeyRightCtrl = 97u;
constexpr uint32_t kEvdevKeyRightAlt = 100u;
constexpr uint32_t kEvdevKeyLeftMeta = 125u;
constexpr uint32_t kEvdevKeyRightMeta = 126u;

constexpr uint32_t kEvdevBtnLeft = 0x110u;
constexpr uint32_t kEvdevBtnRight = 0x111u;
constexpr uint32_t kEvdevBtnMiddle = 0x112u;
constexpr uint32_t kEvdevBtnSide = 0x113u;
constexpr uint32_t kEvdevBtnExtra = 0x114u;
constexpr std::array<uint32_t, 5> kTrackedEvdevButtons = {
    kEvdevBtnLeft, kEvdevBtnRight, kEvdevBtnMiddle, kEvdevBtnSide, kEvdevBtnExtra,
};

std::optional<size_t> TrackedButtonIndex(uint32_t evdev_button) noexcept {
  for (size_t i = 0; i < kTrackedEvdevButtons.size(); ++i) {
    if (kTrackedEvdevButtons[i] == evdev_button) {
      return i;
    }
  }
  return std::nullopt;
}

constexpr int32_t kOutgoingMouseMoveCode = 100;
constexpr int32_t kOutgoingMouseWheelCode = 101;
constexpr int32_t kOutgoingTouchpadCode = 102;
constexpr double kMaxScrollDelta = 10000.0;
constexpr double kEiDiscreteUnitsPerDetent = 120.0;

struct Interval64 {
  int64_t begin = 0;
  int64_t end = 0;  // Half-open [begin, end)
};

void SubtractInterval(std::vector<Interval64>* segments, int64_t cut_begin, int64_t cut_end) {
  if (segments == nullptr || cut_end <= cut_begin) return;
  std::vector<Interval64> next;
  next.reserve(segments->size() + 1u);
  for (const auto& seg : *segments) {
    if (cut_end <= seg.begin || cut_begin >= seg.end) {
      next.push_back(seg);
      continue;
    }
    if (cut_begin > seg.begin) {
      next.push_back(Interval64{seg.begin, cut_begin});
    }
    if (cut_end < seg.end) {
      next.push_back(Interval64{cut_end, seg.end});
    }
  }
  *segments = std::move(next);
}

bool FitsInt32(int64_t v) noexcept {
  return v >= static_cast<int64_t>(std::numeric_limits<int32_t>::min()) &&
         v <= static_cast<int64_t>(std::numeric_limits<int32_t>::max());
}

void AppendOuterEdgeBarriers(std::span<const InputCaptureZone> zones, EdgePreference edge,
                             uint32_t* next_id, std::vector<PointerBarrier>* out) {
  if (next_id == nullptr || out == nullptr) return;
  for (size_t i = 0; i < zones.size(); ++i) {
    const auto& z = zones[i];
    if (z.width == 0u || z.height == 0u) continue;
    const int64_t zx0 = static_cast<int64_t>(z.x);
    const int64_t zy0 = static_cast<int64_t>(z.y);
    const int64_t zx1 = zx0 + static_cast<int64_t>(z.width);
    const int64_t zy1 = zy0 + static_cast<int64_t>(z.height);

    const bool is_vertical = (edge == EdgePreference::kLeft || edge == EdgePreference::kRight);
    const int64_t edge_coord =
        (edge == EdgePreference::kLeft)
            ? zx0
            : ((edge == EdgePreference::kRight) ? zx1
                                                : ((edge == EdgePreference::kTop) ? zy0 : zy1));
    std::vector<Interval64> segments = {is_vertical ? Interval64{zy0, zy1} : Interval64{zx0, zx1}};

    for (size_t j = 0; j < zones.size(); ++j) {
      if (i == j) continue;
      const auto& o = zones[j];
      if (o.width == 0u || o.height == 0u) continue;
      const int64_t ox0 = static_cast<int64_t>(o.x);
      const int64_t oy0 = static_cast<int64_t>(o.y);
      const int64_t ox1 = ox0 + static_cast<int64_t>(o.width);
      const int64_t oy1 = oy0 + static_cast<int64_t>(o.height);

      if (edge == EdgePreference::kLeft) {
        if (ox1 == edge_coord || (ox0 < edge_coord && ox1 > edge_coord)) {
          SubtractInterval(&segments, oy0, oy1);
        }
      } else if (edge == EdgePreference::kRight) {
        if (ox0 == edge_coord || (ox0 < edge_coord && ox1 > edge_coord)) {
          SubtractInterval(&segments, oy0, oy1);
        }
      } else if (edge == EdgePreference::kTop) {
        if (oy1 == edge_coord || (oy0 < edge_coord && oy1 > edge_coord)) {
          SubtractInterval(&segments, ox0, ox1);
        }
      } else if (edge == EdgePreference::kBottom) {
        if (oy0 == edge_coord || (oy0 < edge_coord && oy1 > edge_coord)) {
          SubtractInterval(&segments, ox0, ox1);
        }
      }
      if (segments.empty()) break;
    }

    for (const auto& seg : segments) {
      if (seg.end <= seg.begin) continue;
      const int64_t end_inclusive = seg.end - 1;
      if (!FitsInt32(edge_coord) || !FitsInt32(seg.begin) || !FitsInt32(end_inclusive)) continue;

      PointerBarrier barrier{};
      barrier.barrier_id = (*next_id)++;
      if (is_vertical) {
        barrier.x1 = static_cast<int32_t>(edge_coord);
        barrier.y1 = static_cast<int32_t>(seg.begin);
        barrier.x2 = static_cast<int32_t>(edge_coord);
        barrier.y2 = static_cast<int32_t>(end_inclusive);
      } else {
        barrier.x1 = static_cast<int32_t>(seg.begin);
        barrier.y1 = static_cast<int32_t>(edge_coord);
        barrier.x2 = static_cast<int32_t>(end_inclusive);
        barrier.y2 = static_cast<int32_t>(edge_coord);
      }
      out->push_back(barrier);
    }
  }
}

#if defined(OPENPICO_HAS_GIO)

constexpr const char* kPortalDesktopBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalDesktopObjectPath = "/org/freedesktop/portal/desktop";
constexpr const char* kInputCaptureInterface = "org.freedesktop.portal.InputCapture";
constexpr const char* kPortalDesktopAppId = "openpico-connect";
constexpr uint32_t kInputCaptureFastTimeoutMs = 3000u;
constexpr uint32_t kInputCaptureInteractiveTimeoutMs = 60000u;

std::atomic<uint64_t> g_ic_token_seq{1};

std::string MakeUniqueInputCaptureToken(std::string_view prefix) {
  const uint64_t seq = g_ic_token_seq.fetch_add(1u, std::memory_order_relaxed);
  return std::string(prefix) + "_" + std::to_string(static_cast<int64_t>(::getpid())) + "_" +
         std::to_string(seq);
}

std::string SanitizeSenderPath(const char* unique_name) {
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

bool ParseZonesFromVariant(GVariant* results, InputCaptureZoneSet* out) {
  if (results == nullptr || out == nullptr) return false;
  if (!g_variant_is_of_type(results, G_VARIANT_TYPE_VARDICT)) return false;

  InputCaptureZoneSet parsed{};
  guint32 zone_set_u32 = 0u;
  if (g_variant_lookup(results, "zone_set", "u", &zone_set_u32)) {
    parsed.zone_set = static_cast<uint32_t>(zone_set_u32);
  }

  GVariant* zones_var = g_variant_lookup_value(results, "zones", G_VARIANT_TYPE("a(uuii)"));
  if (zones_var == nullptr) return false;

  constexpr gsize kMaxPortalZones = 256u;
  const gsize count = std::min(g_variant_n_children(zones_var), kMaxPortalZones);
  parsed.zones.reserve(static_cast<size_t>(count));
  for (gsize i = 0; i < count; ++i) {
    guint32 w = 0u;
    guint32 h = 0u;
    gint32 x = 0;
    gint32 y = 0;
    g_variant_get_child(zones_var, i, "(uuii)", &w, &h, &x, &y);
    if (w == 0u || h == 0u || w > 65536u || h > 65536u) continue;
    parsed.zones.push_back(InputCaptureZone{
        static_cast<uint32_t>(w),
        static_cast<uint32_t>(h),
        static_cast<int32_t>(x),
        static_cast<int32_t>(y),
    });
  }
  g_variant_unref(zones_var);
  if (parsed.zones.empty()) return false;
  *out = std::move(parsed);
  return true;
}

GVariant* BuildBarriersVariant(std::span<const PointerBarrier> barriers) {
  GVariantBuilder list_builder;
  g_variant_builder_init(&list_builder, G_VARIANT_TYPE("aa{sv}"));
  for (const auto& b : barriers) {
    if (!IsValidPointerBarrier(b)) continue;
    GVariantBuilder dict_builder;
    g_variant_builder_init(&dict_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&dict_builder, "{sv}", "barrier_id",
                          g_variant_new_uint32(static_cast<guint32>(b.barrier_id)));
    g_variant_builder_add(
        &dict_builder, "{sv}", "position",
        g_variant_new("(iiii)", static_cast<gint32>(b.x1), static_cast<gint32>(b.y1),
                      static_cast<gint32>(b.x2), static_cast<gint32>(b.y2)));
    g_variant_builder_add_value(&list_builder, g_variant_builder_end(&dict_builder));
  }
  return g_variant_builder_end(&list_builder);
}

bool ParseBarriersFromVariant(GVariant* barriers_var, std::vector<PointerBarrier>* out) {
  if (barriers_var == nullptr || out == nullptr) return false;
  if (!g_variant_is_of_type(barriers_var, G_VARIANT_TYPE("aa{sv}"))) return false;
  std::vector<PointerBarrier> parsed;
  const gsize count = g_variant_n_children(barriers_var);
  parsed.reserve(static_cast<size_t>(count));
  for (gsize i = 0; i < count; ++i) {
    GVariant* dict = g_variant_get_child_value(barriers_var, i);
    if (dict == nullptr) continue;
    guint32 bid = 0u;
    gint32 x1 = 0;
    gint32 y1 = 0;
    gint32 x2 = 0;
    gint32 y2 = 0;
    const bool has_id = g_variant_lookup(dict, "barrier_id", "u", &bid) != FALSE;
    const bool has_pos =
        g_variant_lookup(dict, "position", "(iiii)", &x1, &y1, &x2, &y2) != FALSE;
    g_variant_unref(dict);
    if (has_id && has_pos) {
      PointerBarrier b{static_cast<uint32_t>(bid), static_cast<int32_t>(x1),
                       static_cast<int32_t>(y1), static_cast<int32_t>(x2),
                       static_cast<int32_t>(y2)};
      if (IsValidPointerBarrier(b)) {
        parsed.push_back(b);
      }
    }
  }
  *out = std::move(parsed);
  return true;
}

#endif  // OPENPICO_HAS_GIO

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_LIBEI)

struct InputCaptureCancelHandle {
  std::mutex mutex;
  bool cancelled = false;
  GMainContext* context = nullptr;
  GMainLoop* loop = nullptr;
  GCancellable* cancellable = nullptr;

  static gboolean QuitLoopIdle(gpointer user_data) {
    auto* loop_ptr = static_cast<GMainLoop*>(user_data);
    if (loop_ptr != nullptr) {
      g_main_loop_quit(loop_ptr);
    }
    return G_SOURCE_REMOVE;
  }

  static void UnrefLoop(gpointer user_data) {
    if (user_data != nullptr) {
      g_main_loop_unref(static_cast<GMainLoop*>(user_data));
    }
  }

  void Cancel() {
    std::lock_guard<std::mutex> lock(mutex);
    cancelled = true;
    if (cancellable != nullptr) {
      g_cancellable_cancel(cancellable);
    }
    if (context != nullptr && loop != nullptr) {
      GSource* idle = g_idle_source_new();
      g_source_set_priority(idle, G_PRIORITY_HIGH);
      g_source_set_callback(idle, &QuitLoopIdle, g_main_loop_ref(loop), &UnrefLoop);
      g_source_attach(idle, context);
      g_source_unref(idle);
      g_main_context_wakeup(context);
    }
  }
};

struct InputCaptureRequestState {
  GMainLoop* loop = nullptr;
  bool got_response = false;
  bool timed_out = false;
  uint32_t response_code = 2u;
  GVariant* results = nullptr;

  ~InputCaptureRequestState() {
    if (results != nullptr) {
      g_variant_unref(results);
      results = nullptr;
    }
  }
};

void OnInputCaptureRequestResponse(GDBusConnection* /*conn*/, const gchar* /*sender_name*/,
                                   const gchar* /*object_path*/, const gchar* /*interface_name*/,
                                   const gchar* /*signal_name*/, GVariant* parameters,
                                   gpointer user_data) {
  auto* st = static_cast<InputCaptureRequestState*>(user_data);
  if (st == nullptr || st->got_response || parameters == nullptr) return;
  if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})"))) return;
  guint32 code = 2u;
  GVariant* dict = nullptr;
  g_variant_get(parameters, "(u@a{sv})", &code, &dict);
  st->response_code = static_cast<uint32_t>(code);
  st->results = dict;
  st->got_response = true;
  if (st->loop != nullptr) {
    g_main_loop_quit(st->loop);
  }
}

gboolean OnInputCaptureRequestTimeout(gpointer user_data) {
  auto* st = static_cast<InputCaptureRequestState*>(user_data);
  if (st != nullptr) {
    st->timed_out = true;
    if (st->loop != nullptr) {
      g_main_loop_quit(st->loop);
    }
  }
  return G_SOURCE_REMOVE;
}

bool QueryInputCaptureUint32Property(GDBusConnection* bus, const char* prop_name,
                                     uint32_t* out_val, GCancellable* cancellable) {
  if (bus == nullptr || prop_name == nullptr || out_val == nullptr) return false;
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, kPortalDesktopBusName, kPortalDesktopObjectPath, "org.freedesktop.DBus.Properties",
      "Get", g_variant_new("(ss)", kInputCaptureInterface, prop_name), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, 1500, cancellable, &err);
  if (err != nullptr) {
    g_error_free(err);
    return false;
  }
  if (reply == nullptr) return false;

  bool ok = false;
  GVariant* inner = nullptr;
  g_variant_get(reply, "(v)", &inner);
  if (inner != nullptr) {
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
      *out_val = static_cast<uint32_t>(g_variant_get_uint32(inner));
      ok = true;
    }
    g_variant_unref(inner);
  }
  g_variant_unref(reply);
  return ok;
}

std::string LookupSessionHandleFromDict(GVariant* dict) {
  if (dict == nullptr || !g_variant_is_of_type(dict, G_VARIANT_TYPE_VARDICT)) return {};
  std::string handle;
  if (GVariant* sh = g_variant_lookup_value(dict, "session_handle", nullptr); sh != nullptr) {
    if (g_variant_is_of_type(sh, G_VARIANT_TYPE_STRING) ||
        g_variant_is_of_type(sh, G_VARIANT_TYPE_OBJECT_PATH)) {
      handle = g_variant_get_string(sh, nullptr);
    }
    g_variant_unref(sh);
  }
  return handle;
}

void CloseInputCaptureSession(GDBusConnection* bus, const std::string& session_handle) {
  if (bus == nullptr || session_handle.empty() || g_dbus_connection_is_closed(bus)) return;
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, kPortalDesktopBusName, session_handle.c_str(), "org.freedesktop.portal.Session", "Close",
      nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  if (err != nullptr) g_error_free(err);
  if (reply != nullptr) g_variant_unref(reply);
}

#endif  // OPENPICO_HAS_GIO && OPENPICO_HAS_LIBEI

}  // namespace

EdgePreference ParseEdgePreference(std::string_view value) noexcept {
  std::string lower;
  lower.reserve(value.size());
  for (const char ch : value) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  if (lower == "left") return EdgePreference::kLeft;
  if (lower == "top") return EdgePreference::kTop;
  if (lower == "bottom") return EdgePreference::kBottom;
  if (lower == "all") return EdgePreference::kAll;
  return EdgePreference::kRight;
}

std::vector<PointerBarrier> ComputeEdgePointerBarriers(std::span<const InputCaptureZone> zones,
                                                       EdgePreference edge_preference) {
  std::vector<PointerBarrier> barriers;
  if (zones.empty()) return barriers;

  uint32_t next_id = 1u;
  if (edge_preference == EdgePreference::kAll) {
    AppendOuterEdgeBarriers(zones, EdgePreference::kLeft, &next_id, &barriers);
    AppendOuterEdgeBarriers(zones, EdgePreference::kRight, &next_id, &barriers);
    AppendOuterEdgeBarriers(zones, EdgePreference::kTop, &next_id, &barriers);
    AppendOuterEdgeBarriers(zones, EdgePreference::kBottom, &next_id, &barriers);
  } else {
    AppendOuterEdgeBarriers(zones, edge_preference, &next_id, &barriers);
  }
  return barriers;
}

bool IsValidPointerBarrier(const PointerBarrier& barrier) noexcept {
  if (barrier.barrier_id == 0u) return false;
  const bool horizontal = (barrier.y1 == barrier.y2 && barrier.x1 <= barrier.x2);
  const bool vertical = (barrier.x1 == barrier.x2 && barrier.y1 <= barrier.y2);
  return horizontal || vertical;
}

uint32_t EvdevButtonToPicoButtonMask(uint32_t evdev_button) noexcept {
  switch (evdev_button) {
    case kEvdevBtnLeft:
      return 1u;
    case kEvdevBtnRight:
      return 2u;
    case kEvdevBtnMiddle:
      return 4u;
    case kEvdevBtnSide:
      return 8u;
    case kEvdevBtnExtra:
      return 16u;
    default:
      return 0u;
  }
}

std::optional<common::InputDeviceEvent> ToInputDeviceEvent(
    const CapturedInputEvent& event) noexcept {
  common::InputDeviceEvent out{};
  switch (event.kind) {
    case CapturedInputKind::kPointerMotion:
      if (!std::isfinite(event.dx) || !std::isfinite(event.dy) || !std::isfinite(event.abs_x) ||
          !std::isfinite(event.abs_y)) {
        return std::nullopt;
      }
      out.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      out.keycode = kOutgoingMouseMoveCode;
      out.SetDown(true);
      out.rel_x = static_cast<float>(event.dx);
      out.rel_y = static_cast<float>(event.dy);
      out.abs_x = static_cast<float>(event.abs_x);
      out.abs_y = static_cast<float>(event.abs_y);
      return out;
    case CapturedInputKind::kPointerButton: {
      const uint32_t mask = EvdevButtonToPicoButtonMask(event.code);
      if (mask == 0u) return std::nullopt;
      out.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      out.keycode = static_cast<int32_t>(mask);
      out.SetDown(event.down);
      return out;
    }
    case CapturedInputKind::kScrollDiscrete:
      if (!std::isfinite(event.dx) || !std::isfinite(event.dy)) return std::nullopt;
      out.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      out.keycode = kOutgoingMouseWheelCode;
      out.SetDown(true);
      // Outgoing wire layout matches InputProcessor::OnHostScroll (rel_x=dv, rel_y=dh, rel_z=0).
      out.rel_x = static_cast<float>(event.dy);
      out.rel_y = static_cast<float>(event.dx);
      out.rel_z = 0.0F;
      return out;
    case CapturedInputKind::kScrollDelta:
      if (!std::isfinite(event.dx) || !std::isfinite(event.dy)) return std::nullopt;
      out.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      out.keycode = kOutgoingTouchpadCode;
      out.SetDown(true);
      out.rel_x = static_cast<float>(event.dy);
      out.rel_y = static_cast<float>(event.dx);
      out.rel_z = 1.0F;
      return out;
    case CapturedInputKind::kScrollStop:
      out.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      out.keycode = kOutgoingTouchpadCode;
      out.SetDown(false);
      out.rel_z = 1.0F;
      return out;
    case CapturedInputKind::kKeyboardKey:
      if (event.code == 0u || event.code > 767u) return std::nullopt;
      out.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
      out.keycode = static_cast<int32_t>(event.code);
      out.SetDown(event.down);
      NormalizeOutgoingKeyboardEvent(out);
      return out;
    case CapturedInputKind::kResetKeyboard:
      out.SetDeviceTypeEnum(common::InputDeviceType::kNone);
      return out;
  }
  return std::nullopt;
}

void InputCaptureStateMachine::OnActivated(uint32_t activation_id, double cursor_x,
                                           double cursor_y) noexcept {
  captured_active_ = true;
  activation_id_ = activation_id;
  if (std::isfinite(cursor_x) && std::isfinite(cursor_y)) {
    cursor_x_ = cursor_x;
    cursor_y_ = cursor_y;
    has_cursor_pos_ = true;
  }
}

std::vector<CapturedInputEvent> InputCaptureStateMachine::OnDeactivated() {
  captured_active_ = false;
  lctrl_down_ = false;
  rctrl_down_ = false;
  lalt_down_ = false;
  ralt_down_ = false;
  lmeta_down_ = false;
  rmeta_down_ = false;
  return FlushAllHeld();
}

size_t InputCaptureStateMachine::HeldKeyCount() const noexcept {
  size_t count = 0;
  for (const bool down : forwarded_keys_down_) {
    if (down) ++count;
  }
  return count;
}

size_t InputCaptureStateMachine::HeldButtonCount() const noexcept {
  size_t count = 0;
  for (const bool down : forwarded_buttons_down_) {
    if (down) ++count;
  }
  return count;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnPointerMotion(double dx,
                                                                            double dy) noexcept {
  if (!captured_active_ || peer_disconnecting_ || !std::isfinite(dx) || !std::isfinite(dy)) {
    return std::nullopt;
  }
  cursor_x_ += dx;
  cursor_y_ += dy;
  has_cursor_pos_ = true;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kPointerMotion;
  ev.dx = dx;
  ev.dy = dy;
  ev.abs_x = cursor_x_;
  ev.abs_y = cursor_y_;
  return ev;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnPointerAbsolute(
    double abs_x, double abs_y) noexcept {
  if (!captured_active_ || peer_disconnecting_ || !std::isfinite(abs_x) || !std::isfinite(abs_y)) {
    return std::nullopt;
  }
  const double dx = has_cursor_pos_ ? (abs_x - cursor_x_) : 0.0;
  const double dy = has_cursor_pos_ ? (abs_y - cursor_y_) : 0.0;
  cursor_x_ = abs_x;
  cursor_y_ = abs_y;
  has_cursor_pos_ = true;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kPointerMotion;
  ev.dx = dx;
  ev.dy = dy;
  ev.abs_x = cursor_x_;
  ev.abs_y = cursor_y_;
  return ev;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnPointerButton(uint32_t evdev_button,
                                                                            bool down) noexcept {
  const auto btn_idx = TrackedButtonIndex(evdev_button);
  if (!captured_active_ || peer_disconnecting_ || !btn_idx.has_value()) {
    return std::nullopt;
  }
  forwarded_buttons_down_[*btn_idx] = down;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kPointerButton;
  ev.code = evdev_button;
  ev.down = down;
  return ev;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnScrollDelta(double dx,
                                                                          double dy) noexcept {
  if (!captured_active_ || peer_disconnecting_ || !std::isfinite(dx) || !std::isfinite(dy)) {
    return std::nullopt;
  }
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kScrollDelta;
  // Convert libei vertical scroll (+down) to OpenPICOConnect convention (+up).
  ev.dx = std::clamp(dx, -kMaxScrollDelta, kMaxScrollDelta);
  ev.dy = std::clamp(-dy, -kMaxScrollDelta, kMaxScrollDelta);
  return ev;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnScrollDiscrete(
    int32_t discrete_dx, int32_t discrete_dy) noexcept {
  if (!captured_active_ || peer_disconnecting_) return std::nullopt;
  if (discrete_dx == 0 && discrete_dy == 0) return std::nullopt;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kScrollDiscrete;
  ev.dx = std::clamp(static_cast<double>(discrete_dx) / kEiDiscreteUnitsPerDetent, -kMaxScrollDelta,
                     kMaxScrollDelta);
  ev.dy = std::clamp(-static_cast<double>(discrete_dy) / kEiDiscreteUnitsPerDetent,
                     -kMaxScrollDelta, kMaxScrollDelta);
  return ev;
}

std::optional<CapturedInputEvent> InputCaptureStateMachine::OnScrollStop() noexcept {
  if (!captured_active_ || peer_disconnecting_) return std::nullopt;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kScrollStop;
  return ev;
}

InputCaptureKeyResult InputCaptureStateMachine::OnKeyboardKey(uint32_t evdev_key, bool down) {
  InputCaptureKeyResult res{};
  if (evdev_key == kEvdevKeyLeftCtrl) lctrl_down_ = down;
  if (evdev_key == kEvdevKeyRightCtrl) rctrl_down_ = down;
  if (evdev_key == kEvdevKeyLeftAlt) lalt_down_ = down;
  if (evdev_key == kEvdevKeyRightAlt) ralt_down_ = down;
  if (evdev_key == kEvdevKeyLeftMeta) lmeta_down_ = down;
  if (evdev_key == kEvdevKeyRightMeta) rmeta_down_ = down;

  const bool ctrl_down = lctrl_down_ || rctrl_down_;
  const bool alt_down = lalt_down_ || ralt_down_;
  const bool meta_down = lmeta_down_ || rmeta_down_;

  if (down && evdev_key == kEvdevKeyK && ctrl_down && meta_down) {
    res.triggered_shortcut = true;
    res.shortcut_name = "Control+Command+K";
  }

  // Escape shortcut: Ctrl+Alt+Esc releases pointer/keyboard cleanly back to PC host.
  if (captured_active_ && down && evdev_key == kEvdevKeyEsc && ctrl_down && alt_down) {
    res.triggered_escape = true;
    res.events_to_emit = OnDeactivated();
    return res;
  }

  if (!captured_active_ || peer_disconnecting_ || evdev_key == 0u ||
      evdev_key >= forwarded_keys_down_.size()) {
    return res;
  }

  if (!keyboard_forward_enabled_) {
    if (!down && forwarded_keys_down_[evdev_key]) {
      forwarded_keys_down_[evdev_key] = false;
      CapturedInputEvent ev{};
      ev.kind = CapturedInputKind::kKeyboardKey;
      ev.code = evdev_key;
      ev.down = false;
      res.events_to_emit.push_back(ev);
    }
    return res;
  }

  forwarded_keys_down_[evdev_key] = down;
  CapturedInputEvent ev{};
  ev.kind = CapturedInputKind::kKeyboardKey;
  ev.code = evdev_key;
  ev.down = down;
  res.events_to_emit.push_back(ev);
  return res;
}

std::vector<CapturedInputEvent> InputCaptureStateMachine::FlushHeldKeys() {
  std::vector<CapturedInputEvent> out;
  bool any_released = false;
  for (size_t k = 1u; k < forwarded_keys_down_.size(); ++k) {
    if (forwarded_keys_down_[k]) {
      forwarded_keys_down_[k] = false;
      CapturedInputEvent ev{};
      ev.kind = CapturedInputKind::kKeyboardKey;
      ev.code = static_cast<uint32_t>(k);
      ev.down = false;
      out.push_back(ev);
      any_released = true;
    }
  }
  if (any_released) {
    CapturedInputEvent reset{};
    reset.kind = CapturedInputKind::kResetKeyboard;
    out.push_back(reset);
  }
  return out;
}

std::vector<CapturedInputEvent> InputCaptureStateMachine::FlushHeldButtons() {
  std::vector<CapturedInputEvent> out;
  for (size_t i = 0; i < forwarded_buttons_down_.size(); ++i) {
    if (forwarded_buttons_down_[i]) {
      forwarded_buttons_down_[i] = false;
      CapturedInputEvent ev{};
      ev.kind = CapturedInputKind::kPointerButton;
      ev.code = kTrackedEvdevButtons[i];
      ev.down = false;
      out.push_back(ev);
    }
  }
  return out;
}

std::vector<CapturedInputEvent> InputCaptureStateMachine::FlushAllHeld() {
  std::vector<CapturedInputEvent> out = FlushHeldKeys();
  std::vector<CapturedInputEvent> btns = FlushHeldButtons();
  out.insert(out.end(), btns.begin(), btns.end());
  return out;
}

// -----------------------------------------------------------------------------
// InputCapturePortalBackend::Impl
// -----------------------------------------------------------------------------

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_LIBEI)

struct InputCapturePortalBackend::Impl {
  explicit Impl(EdgePreference pref) : edge_preference(pref) {}
  ~Impl() { Stop(); }

  GCancellable* AcquireSetupCancellable() {
    std::lock_guard<std::mutex> lock(cancel_mutex);
    if (stopping.load(std::memory_order_acquire)) {
      return nullptr;
    }
    if (setup_cancellable == nullptr) {
      setup_cancellable = g_cancellable_new();
    }
    return static_cast<GCancellable*>(g_object_ref(setup_cancellable));
  }

  void ResetSetupCancellable() {
    GCancellable* old = nullptr;
    {
      std::lock_guard<std::mutex> lock(cancel_mutex);
      old = setup_cancellable;
      setup_cancellable = nullptr;
    }
    if (old != nullptr) {
      g_object_unref(old);
    }
  }

  bool OpenPrivatePortalBus() {
    GCancellable* cancel = AcquireSetupCancellable();
    if (cancel == nullptr) return false;
    GError* err = nullptr;
    gchar* addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancel, &err);
    if (err != nullptr) {
      g_error_free(err);
      err = nullptr;
    }
    if (addr != nullptr) {
      const auto flags = static_cast<GDBusConnectionFlags>(
          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
      bus = g_dbus_connection_new_for_address_sync(addr, flags, nullptr, cancel, &err);
      g_free(addr);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (bus != nullptr) {
        is_private_bus = true;
      }
    }
    if (bus == nullptr && !stopping.load(std::memory_order_acquire)) {
      bus = g_bus_get_sync(G_BUS_TYPE_SESSION, cancel, &err);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (bus == nullptr) {
        g_object_unref(cancel);
        return false;
      }
      is_private_bus = false;
    }
    if (bus == nullptr) {
      g_object_unref(cancel);
      return false;
    }

    // Bind dedicated connection to "openpico-connect" via host Registry (PIT-IMPL-28).
    GVariantBuilder reg_opts;
    g_variant_builder_init(&reg_opts, G_VARIANT_TYPE_VARDICT);
    GVariant* reg_reply = g_dbus_connection_call_sync(
        bus, kPortalDesktopBusName, kPortalDesktopObjectPath,
        "org.freedesktop.host.portal.Registry", "Register",
        g_variant_new("(sa{sv})", kPortalDesktopAppId, &reg_opts), nullptr, G_DBUS_CALL_FLAGS_NONE,
        2000, cancel, &err);
    g_object_unref(cancel);
    if (err != nullptr) {
      OPENPICO_LOG_DEBUG("InputCapturePortalBackend: host Registry skipped ({})", err->message);
      g_error_free(err);
    } else {
      OPENPICO_LOG_INFO("InputCapturePortalBackend: registered portal host app_id='{}'",
                        kPortalDesktopAppId);
    }
    if (reg_reply != nullptr) g_variant_unref(reg_reply);
    return !stopping.load(std::memory_order_acquire);
  }

  void ClosePortalBus() {
    if (bus != nullptr) {
      if (is_private_bus && !g_dbus_connection_is_closed(bus)) {
        GError* err = nullptr;
        (void)g_dbus_connection_close_sync(bus, nullptr, &err);
        if (err != nullptr) g_error_free(err);
      }
      g_object_unref(bus);
      bus = nullptr;
      is_private_bus = false;
    }
  }

  bool CallPortalRequest(const char* method_name, GVariant* params,
                         const std::string& expected_req_path, uint32_t timeout_ms,
                         uint32_t* out_response_code, GVariant** out_results) {
    if (bus == nullptr || stopping.load(std::memory_order_acquire)) {
      if (params != nullptr && g_variant_is_floating(params)) {
        g_variant_unref(g_variant_ref_sink(params));
      }
      return false;
    }

    GMainContext* req_ctx = g_main_context_new();
    GMainLoop* req_loop = g_main_loop_new(req_ctx, FALSE);
    GCancellable* cancellable = g_cancellable_new();
    g_main_context_push_thread_default(req_ctx);

    auto handle = std::make_shared<InputCaptureCancelHandle>();
    {
      std::lock_guard<std::mutex> lock(handle->mutex);
      handle->context = req_ctx;
      handle->loop = req_loop;
      handle->cancellable = cancellable;
    }
    {
      std::lock_guard<std::mutex> lock(cancel_mutex);
      if (stopping.load(std::memory_order_acquire)) {
        if (params != nullptr && g_variant_is_floating(params)) {
          g_variant_unref(g_variant_ref_sink(params));
        }
        g_main_context_pop_thread_default(req_ctx);
        g_object_unref(cancellable);
        g_main_loop_unref(req_loop);
        g_main_context_unref(req_ctx);
        return false;
      }
      active_cancel = handle;
    }

    InputCaptureRequestState state{};
    state.loop = req_loop;
    guint sub_id = g_dbus_connection_signal_subscribe(
        bus, kPortalDesktopBusName, "org.freedesktop.portal.Request", "Response",
        expected_req_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        &OnInputCaptureRequestResponse, &state, nullptr);

    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface, method_name,
        params, G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
        static_cast<gint>(kInputCaptureFastTimeoutMs), cancellable, &err);

    bool ok = false;
    if (err != nullptr || reply == nullptr) {
      if (err != nullptr) {
        const bool was_cancelled =
            g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE;
        if (!was_cancelled) {
          OPENPICO_LOG_WARN("InputCapturePortalBackend: {} failed: {}", method_name, err->message);
        }
        g_error_free(err);
      }
    } else {
      const gchar* actual_path = nullptr;
      g_variant_get(reply, "(&o)", &actual_path);
      if (actual_path != nullptr && expected_req_path != actual_path && !state.got_response) {
        g_dbus_connection_signal_unsubscribe(bus, sub_id);
        sub_id = g_dbus_connection_signal_subscribe(
            bus, kPortalDesktopBusName, "org.freedesktop.portal.Request", "Response", actual_path,
            nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnInputCaptureRequestResponse, &state, nullptr);
      }
      g_variant_unref(reply);

      bool already_cancelled = false;
      {
        std::lock_guard<std::mutex> lock(handle->mutex);
        already_cancelled = handle->cancelled;
      }
      if (!state.got_response && !already_cancelled) {
        GSource* timeout_src = g_timeout_source_new(timeout_ms);
        g_source_set_callback(timeout_src, &OnInputCaptureRequestTimeout, &state, nullptr);
        g_source_attach(timeout_src, req_ctx);
        g_main_loop_run(req_loop);
        g_source_destroy(timeout_src);
        g_source_unref(timeout_src);
      }

      bool was_cancelled = false;
      {
        std::lock_guard<std::mutex> lock(handle->mutex);
        was_cancelled = handle->cancelled;
      }
      if (state.got_response && !was_cancelled) {
        if (out_response_code != nullptr) *out_response_code = state.response_code;
        if (out_results != nullptr) {
          *out_results = state.results;
          state.results = nullptr;
        }
        ok = true;
      }
    }

    if (sub_id != 0u) {
      g_dbus_connection_signal_unsubscribe(bus, sub_id);
    }
    {
      std::lock_guard<std::mutex> lock(cancel_mutex);
      if (active_cancel == handle) active_cancel.reset();
    }
    {
      std::lock_guard<std::mutex> lock(handle->mutex);
      handle->context = nullptr;
      handle->loop = nullptr;
      handle->cancellable = nullptr;
    }
    g_main_context_pop_thread_default(req_ctx);
    g_object_unref(cancellable);
    g_main_loop_unref(req_loop);
    g_main_context_unref(req_ctx);
    return ok;
  }

  bool CreateSessionV2(const std::string& sender, uint32_t requested_caps) {
    GCancellable* cancel = AcquireSetupCancellable();
    if (cancel == nullptr) return false;
    const std::string sess_tok = MakeUniqueInputCaptureToken("openpico_ic_sess");
    GVariantBuilder create_opts;
    g_variant_builder_init(&create_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&create_opts, "{sv}", "session_handle_token",
                          g_variant_new_string(sess_tok.c_str()));

    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface,
        "CreateSession2", g_variant_new("(a{sv})", &create_opts), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kInputCaptureFastTimeoutMs), cancel, &err);
    g_object_unref(cancel);
    if (err != nullptr || reply == nullptr) {
      if (err != nullptr) {
        OPENPICO_LOG_DEBUG("InputCapturePortalBackend: CreateSession2 unavailable ({})",
                           err->message);
        g_error_free(err);
      }
      if (reply != nullptr) g_variant_unref(reply);
      return false;
    }

    GVariant* results_dict = g_variant_get_child_value(reply, 0);
    std::string handle = LookupSessionHandleFromDict(results_dict);
    if (results_dict != nullptr) g_variant_unref(results_dict);
    g_variant_unref(reply);
    if (handle.empty()) return false;

    const std::string start_tok = MakeUniqueInputCaptureToken("openpico_ic_start");
    const std::string start_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + start_tok;
    GVariantBuilder start_opts;
    g_variant_builder_init(&start_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&start_opts, "{sv}", "handle_token",
                          g_variant_new_string(start_tok.c_str()));
    g_variant_builder_add(&start_opts, "{sv}", "capabilities",
                          g_variant_new_uint32(static_cast<guint32>(requested_caps)));

    uint32_t resp_code = 2u;
    GVariant* start_results = nullptr;
    const bool start_ok =
        CallPortalRequest("Start", g_variant_new("(osa{sv})", handle.c_str(), "", &start_opts),
                          start_req_path, kInputCaptureInteractiveTimeoutMs, &resp_code,
                          &start_results);
    if (start_results != nullptr) g_variant_unref(start_results);
    if (!start_ok || resp_code != 0u) {
      CloseInputCaptureSession(bus, handle);
      return false;
    }

    session_handle = std::move(handle);
    return true;
  }

  bool CreateSessionV1(const std::string& sender, uint32_t requested_caps) {
    const std::string create_tok = MakeUniqueInputCaptureToken("openpico_ic_create");
    const std::string sess_tok = MakeUniqueInputCaptureToken("openpico_ic_sess");
    const std::string create_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + create_tok;

    GVariantBuilder create_opts;
    g_variant_builder_init(&create_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&create_opts, "{sv}", "handle_token",
                          g_variant_new_string(create_tok.c_str()));
    g_variant_builder_add(&create_opts, "{sv}", "session_handle_token",
                          g_variant_new_string(sess_tok.c_str()));
    g_variant_builder_add(&create_opts, "{sv}", "capabilities",
                          g_variant_new_uint32(static_cast<guint32>(requested_caps)));

    uint32_t resp_code = 2u;
    GVariant* results = nullptr;
    const bool ok = CallPortalRequest(
        "CreateSession", g_variant_new("(sa{sv})", "", &create_opts), create_req_path,
        kInputCaptureInteractiveTimeoutMs, &resp_code, &results);
    if (!ok || resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      return false;
    }
    std::string handle = LookupSessionHandleFromDict(results);
    g_variant_unref(results);
    if (handle.empty()) return false;
    session_handle = std::move(handle);
    return true;
  }

  bool RefreshZonesAndBarriers(const std::string& sender) {
    if (bus == nullptr || session_handle.empty()) return false;
    const std::string zones_tok = MakeUniqueInputCaptureToken("openpico_ic_zones");
    const std::string zones_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + zones_tok;

    GVariantBuilder zones_opts;
    g_variant_builder_init(&zones_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&zones_opts, "{sv}", "handle_token",
                          g_variant_new_string(zones_tok.c_str()));

    uint32_t resp_code = 2u;
    GVariant* results = nullptr;
    if (!CallPortalRequest("GetZones",
                           g_variant_new("(oa{sv})", session_handle.c_str(), &zones_opts),
                           zones_req_path, kInputCaptureFastTimeoutMs, &resp_code, &results) ||
        resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      return false;
    }

    InputCaptureZoneSet zset{};
    const bool parsed = ParseZonesFromVariant(results, &zset);
    g_variant_unref(results);
    if (!parsed) {
      OPENPICO_LOG_WARN("InputCapturePortalBackend: GetZones returned no valid zones");
      return false;
    }

    EdgePreference pref = EdgePreference::kRight;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      pref = edge_preference;
    }
    const auto barriers = ComputeEdgePointerBarriers(zset.zones, pref);
    if (barriers.empty()) {
      OPENPICO_LOG_WARN("InputCapturePortalBackend: computed 0 outer-edge pointer barriers");
      return false;
    }

    const std::string bar_tok = MakeUniqueInputCaptureToken("openpico_ic_barriers");
    const std::string bar_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + bar_tok;
    GVariantBuilder bar_opts;
    g_variant_builder_init(&bar_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&bar_opts, "{sv}", "handle_token",
                          g_variant_new_string(bar_tok.c_str()));

    GVariant* barriers_var = BuildBarriersVariant(barriers);
    resp_code = 2u;
    GVariant* bar_results = nullptr;
    const bool bar_ok = CallPortalRequest(
        "SetPointerBarriers",
        g_variant_new("(oa{sv}@aa{sv}u)", session_handle.c_str(), &bar_opts, barriers_var,
                      static_cast<guint32>(zset.zone_set)),
        bar_req_path, kInputCaptureFastTimeoutMs, &resp_code, &bar_results);
    if (!bar_ok || resp_code != 0u) {
      if (bar_results != nullptr) g_variant_unref(bar_results);
      OPENPICO_LOG_WARN("InputCapturePortalBackend: SetPointerBarriers failed (code={})",
                        resp_code);
      return false;
    }

    size_t failed_count = 0;
    if (bar_results != nullptr) {
      if (GVariant* failed = g_variant_lookup_value(bar_results, "failed_barriers",
                                                    G_VARIANT_TYPE("au"));
          failed != nullptr) {
        failed_count = static_cast<size_t>(g_variant_n_children(failed));
        g_variant_unref(failed);
      }
      g_variant_unref(bar_results);
    }
    if (failed_count >= barriers.size()) {
      OPENPICO_LOG_WARN("InputCapturePortalBackend: all {} pointer barriers rejected by portal",
                        barriers.size());
      return false;
    }
    if (failed_count > 0u) {
      OPENPICO_LOG_WARN("InputCapturePortalBackend: {}/{} pointer barriers rejected by portal",
                        failed_count, barriers.size());
    }
    OPENPICO_LOG_INFO(
        "InputCapturePortalBackend: configured {} pointer barrier(s) across {} zone(s) "
        "(zone_set={})",
        barriers.size() - failed_count, zset.zones.size(), zset.zone_set);
    return true;
  }

  bool ConnectEisReceiver() {
    GCancellable* cancel = AcquireSetupCancellable();
    if (cancel == nullptr) return false;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    GUnixFDList* fd_list = nullptr;
    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface,
        "ConnectToEIS", g_variant_new("(oa{sv})", session_handle.c_str(), &opts),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
        static_cast<gint>(kInputCaptureFastTimeoutMs), nullptr, &fd_list, cancel, &err);
    g_object_unref(cancel);
    if (err != nullptr || reply == nullptr || fd_list == nullptr) {
      if (err != nullptr) {
        OPENPICO_LOG_WARN("InputCapturePortalBackend: ConnectToEIS failed: {}", err->message);
        g_error_free(err);
      }
      if (reply != nullptr) g_variant_unref(reply);
      if (fd_list != nullptr) g_object_unref(fd_list);
      return false;
    }

    gint32 fd_idx = -1;
    g_variant_get(reply, "(h)", &fd_idx);
    base::UniqueFd eis_fd(g_unix_fd_list_get(fd_list, fd_idx, &err));
    g_variant_unref(reply);
    g_object_unref(fd_list);
    if (err != nullptr || !eis_fd.Valid()) {
      if (err != nullptr) g_error_free(err);
      return false;
    }
    (void)::fcntl(eis_fd.Get(), F_SETFD, FD_CLOEXEC);

    ei_ctx = ei_new_receiver(this);
    if (ei_ctx == nullptr) {
      return false;
    }
    ei_configure_name(ei_ctx, "OpenPICOConnect");
    if (ei_setup_backend_fd(ei_ctx, eis_fd.Get()) != 0) {
      // On non-zero return, libei has not taken FD ownership; UniqueFd closes eis_fd cleanly.
      OPENPICO_LOG_WARN("InputCapturePortalBackend: ei_setup_backend_fd failed");
      ei_unref(ei_ctx);
      ei_ctx = nullptr;
      return false;
    }
    (void)eis_fd.Release();
    return true;
  }

  void CallPortalRelease(uint32_t activation_id) {
    if (bus == nullptr || session_handle.empty() || g_dbus_connection_is_closed(bus)) return;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "activation_id",
                          g_variant_new_uint32(static_cast<guint32>(activation_id)));
    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface, "Release",
        g_variant_new("(oa{sv})", session_handle.c_str(), &opts), nullptr, G_DBUS_CALL_FLAGS_NONE,
        1500, nullptr, &err);
    if (err != nullptr) {
      OPENPICO_LOG_WARN("InputCapturePortalBackend: Release(activation_id={}) failed: {}",
                        activation_id, err->message);
      g_error_free(err);
    }
    if (reply != nullptr) g_variant_unref(reply);
  }

  void EmitCapturedEvent(const CapturedInputEvent& ev) {
    if (!on_event) return;
    if (const auto wire = ToInputDeviceEvent(ev); wire.has_value()) {
      on_event(*wire);
    }
  }

  void EmitCapturedEvents(const std::vector<CapturedInputEvent>& events) {
    for (const auto& ev : events) {
      EmitCapturedEvent(ev);
    }
  }

  static gboolean OnZonesRefreshIdle(gpointer user_data) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || self->stopping.load(std::memory_order_acquire)) {
      return G_SOURCE_REMOVE;
    }
    self->zones_refresh_pending.store(false, std::memory_order_release);
    (void)self->RefreshZonesAndBarriers(self->sender_path);
    return G_SOURCE_REMOVE;
  }

  static void OnPortalSignal(GDBusConnection* /*conn*/, const gchar* /*sender_name*/,
                             const gchar* /*object_path*/, const gchar* /*interface_name*/,
                             const gchar* signal_name, GVariant* parameters, gpointer user_data) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || signal_name == nullptr || parameters == nullptr) return;
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(oa{sv})"))) return;

    const gchar* sig_session = nullptr;
    GVariant* opts = nullptr;
    g_variant_get(parameters, "(&o@a{sv})", &sig_session, &opts);
    const bool matches = (sig_session != nullptr && self->session_handle == sig_session);
    if (!matches) {
      if (opts != nullptr) g_variant_unref(opts);
      return;
    }

    const std::string_view sig(signal_name);
    if (sig == "Activated") {
      guint32 act_id = 0u;
      gdouble cx = 0.0;
      gdouble cy = 0.0;
      bool has_pos = false;
      if (opts != nullptr) {
        (void)g_variant_lookup(opts, "activation_id", "u", &act_id);
        has_pos = g_variant_lookup(opts, "cursor_position", "(dd)", &cx, &cy) != FALSE;
      }
      {
        std::lock_guard<std::mutex> lock(self->state_mutex);
        self->state_machine.OnActivated(
            static_cast<uint32_t>(act_id),
            has_pos ? static_cast<double>(cx) : self->state_machine.CursorX(),
            has_pos ? static_cast<double>(cy) : self->state_machine.CursorY());
      }
      OPENPICO_LOG_INFO("InputCapturePortalBackend: Activated (activation_id={})", act_id);
    } else if (sig == "Deactivated" || sig == "Disabled") {
      std::vector<CapturedInputEvent> flush;
      {
        std::lock_guard<std::mutex> lock(self->state_mutex);
        flush = self->state_machine.OnDeactivated();
      }
      self->EmitCapturedEvents(flush);
      OPENPICO_LOG_INFO("InputCapturePortalBackend: {}", sig);
    } else if (sig == "ZonesChanged") {
      if (!self->zones_refresh_pending.exchange(true, std::memory_order_acq_rel) &&
          self->worker_ctx != nullptr) {
        GSource* idle = g_idle_source_new();
        g_source_set_callback(idle, &OnZonesRefreshIdle, self, nullptr);
        g_source_attach(idle, self->worker_ctx);
        g_source_unref(idle);
      }
    }

    if (opts != nullptr) g_variant_unref(opts);
  }

  static gboolean OnEiFdReadable(gint /*fd*/, GIOCondition condition, gpointer user_data) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || self->ei_ctx == nullptr) return G_SOURCE_REMOVE;

    ei_dispatch(self->ei_ctx);
    bool disconnected = false;
    while (ei_event* ev = ei_get_event(self->ei_ctx)) {
      const ei_event_type type = ei_event_get_type(ev);
      if (type == EI_EVENT_CONNECT) {
        OPENPICO_LOG_INFO("InputCapturePortalBackend: libei receiver connected");
      } else if (type == EI_EVENT_DISCONNECT) {
        disconnected = true;
      } else if (type == EI_EVENT_SEAT_ADDED) {
        ei_seat* seat = ei_event_get_seat(ev);
        if (seat != nullptr) {
          ei_seat_bind_capabilities(seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                    EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_BUTTON,
                                    EI_DEVICE_CAP_SCROLL, nullptr);
        }
      } else if (type == EI_EVENT_DEVICE_ADDED) {
        ei_device* dev = ei_event_get_device(ev);
        const char* dname = dev != nullptr ? ei_device_get_name(dev) : nullptr;
        OPENPICO_LOG_DEBUG("InputCapturePortalBackend: EIS device added '{}'",
                           dname != nullptr ? dname : "unnamed");
      } else if (type == EI_EVENT_DEVICE_STOP_EMULATING) {
        std::vector<CapturedInputEvent> flush;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          flush = self->state_machine.FlushAllHeld();
        }
        self->EmitCapturedEvents(flush);
      } else if (type == EI_EVENT_POINTER_MOTION) {
        const double dx = ei_event_pointer_get_dx(ev);
        const double dy = ei_event_pointer_get_dy(ev);
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnPointerMotion(dx, dy);
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_POINTER_MOTION_ABSOLUTE) {
        const double ax = ei_event_pointer_get_absolute_x(ev);
        const double ay = ei_event_pointer_get_absolute_y(ev);
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnPointerAbsolute(ax, ay);
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_BUTTON_BUTTON) {
        const uint32_t btn = ei_event_button_get_button(ev);
        const bool press = ei_event_button_get_is_press(ev);
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnPointerButton(btn, press);
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_SCROLL_DELTA) {
        const double dx = ei_event_scroll_get_dx(ev);
        const double dy = ei_event_scroll_get_dy(ev);
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnScrollDelta(dx, dy);
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_SCROLL_DISCRETE) {
        const int32_t ddx = ei_event_scroll_get_discrete_dx(ev);
        const int32_t ddy = ei_event_scroll_get_discrete_dy(ev);
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnScrollDiscrete(ddx, ddy);
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_SCROLL_STOP || type == EI_EVENT_SCROLL_CANCEL) {
        std::optional<CapturedInputEvent> out;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          out = self->state_machine.OnScrollStop();
        }
        if (out.has_value()) self->EmitCapturedEvent(*out);
      } else if (type == EI_EVENT_KEYBOARD_KEY) {
        const uint32_t key = ei_event_keyboard_get_key(ev);
        const bool press = ei_event_keyboard_get_key_is_press(ev);
        InputCaptureKeyResult res{};
        uint32_t act_id = 0u;
        {
          std::lock_guard<std::mutex> lock(self->state_mutex);
          act_id = self->state_machine.ActivationId();
          res = self->state_machine.OnKeyboardKey(key, press);
        }
        self->EmitCapturedEvents(res.events_to_emit);
        if (res.triggered_shortcut && self->on_shortcut) {
          self->on_shortcut(res.shortcut_name);
        }
        if (res.triggered_escape) {
          OPENPICO_LOG_INFO(
              "InputCapturePortalBackend: Ctrl+Alt+Esc escape triggered; releasing activation {}",
              act_id);
          self->CallPortalRelease(act_id);
        }
      }
      ei_event_unref(ev);
    }

    if (disconnected || (condition & (G_IO_HUP | G_IO_ERR)) != 0) {
      std::vector<CapturedInputEvent> flush;
      {
        std::lock_guard<std::mutex> lock(self->state_mutex);
        flush = self->state_machine.OnDeactivated();
      }
      self->EmitCapturedEvents(flush);
      if (self->worker_loop != nullptr) {
        g_main_loop_quit(self->worker_loop);
      }
      return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
  }

  void WorkerMain(std::promise<bool> ready_promise) {
    GMainContext* ctx = g_main_context_new();
    GMainLoop* loop = g_main_loop_new(ctx, FALSE);
    g_main_context_push_thread_default(ctx);

    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      worker_ctx = ctx;
      worker_loop = loop;
    }

    const std::array<const char*, 4> kSignals = {
        "Activated",
        "Deactivated",
        "Disabled",
        "ZonesChanged",
    };
    std::array<guint, 4> sub_ids{};
    for (size_t i = 0; i < kSignals.size(); ++i) {
      sub_ids[i] = g_dbus_connection_signal_subscribe(
          bus, kPortalDesktopBusName, kInputCaptureInterface, kSignals[i], kPortalDesktopObjectPath,
          nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnPortalSignal, this, nullptr);
    }

    GSource* ei_source = nullptr;
    const int ei_fd = ei_get_fd(ei_ctx);
    if (ei_fd >= 0) {
      ei_source = g_unix_fd_source_new(
          ei_fd, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR));
      g_source_set_callback(ei_source, G_SOURCE_FUNC(OnEiFdReadable), this, nullptr);
      g_source_attach(ei_source, ctx);
    }

    GCancellable* enable_cancel = AcquireSetupCancellable();
    bool enable_ok = false;
    if (enable_cancel != nullptr) {
      GVariantBuilder enable_opts;
      g_variant_builder_init(&enable_opts, G_VARIANT_TYPE_VARDICT);
      GError* err = nullptr;
      GVariant* enable_reply = g_dbus_connection_call_sync(
          bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface, "Enable",
          g_variant_new("(oa{sv})", session_handle.c_str(), &enable_opts), nullptr,
          G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kInputCaptureFastTimeoutMs), enable_cancel,
          &err);
      g_object_unref(enable_cancel);
      enable_ok = (err == nullptr) && !stopping.load(std::memory_order_acquire);
      if (err != nullptr) {
        OPENPICO_LOG_WARN("InputCapturePortalBackend: Enable failed: {}", err->message);
        g_error_free(err);
      }
      if (enable_reply != nullptr) g_variant_unref(enable_reply);
    }

    ready_promise.set_value(enable_ok);

    if (enable_ok && !stopping.load(std::memory_order_acquire)) {
      g_main_loop_run(loop);
    }

    // Flush any held keys before teardown.
    std::vector<CapturedInputEvent> flush;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      flush = state_machine.OnDeactivated();
    }
    EmitCapturedEvents(flush);

    if (ei_source != nullptr) {
      g_source_destroy(ei_source);
      g_source_unref(ei_source);
    }
    for (const guint sid : sub_ids) {
      if (sid != 0u && bus != nullptr) {
        g_dbus_connection_signal_unsubscribe(bus, sid);
      }
    }
    if (bus != nullptr && !session_handle.empty() && !g_dbus_connection_is_closed(bus)) {
      GVariantBuilder disable_opts;
      g_variant_builder_init(&disable_opts, G_VARIANT_TYPE_VARDICT);
      GError* dis_err = nullptr;
      GVariant* dis_reply = g_dbus_connection_call_sync(
          bus, kPortalDesktopBusName, kPortalDesktopObjectPath, kInputCaptureInterface, "Disable",
          g_variant_new("(oa{sv})", session_handle.c_str(), &disable_opts), nullptr,
          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &dis_err);
      if (dis_err != nullptr) g_error_free(dis_err);
      if (dis_reply != nullptr) g_variant_unref(dis_reply);
      CloseInputCaptureSession(bus, session_handle);
    }
    session_handle.clear();

    if (ei_ctx != nullptr) {
      ei_unref(ei_ctx);
      ei_ctx = nullptr;
    }
    ClosePortalBus();

    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      worker_ctx = nullptr;
      worker_loop = nullptr;
    }
    running.store(false, std::memory_order_release);
    g_main_context_pop_thread_default(ctx);
    g_main_loop_unref(loop);
    g_main_context_unref(ctx);
  }

  bool Start(IInputBackend::CapturedEventCallback event_cb,
             IInputBackend::ShortcutCallback shortcut_cb) {
    Stop();
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
    stopping.store(false, std::memory_order_release);
    zones_refresh_pending.store(false, std::memory_order_release);
    ResetSetupCancellable();

    if (!OpenPrivatePortalBus()) {
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }

    GCancellable* prop_cancel = AcquireSetupCancellable();
    uint32_t supported_caps = 0u;
    const bool has_caps =
        prop_cancel != nullptr &&
        QueryInputCaptureUint32Property(bus, "SupportedCapabilities", &supported_caps, prop_cancel);
    uint32_t portal_version = 1u;
    if (has_caps && (supported_caps & kInputCaptureCapKeyboardPointer) != 0u) {
      (void)QueryInputCaptureUint32Property(bus, "version", &portal_version, prop_cancel);
    }
    if (prop_cancel != nullptr) {
      g_object_unref(prop_cancel);
    }
    if (!has_caps || (supported_caps & kInputCaptureCapKeyboardPointer) == 0u) {
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }
    const uint32_t requested_caps = supported_caps & kInputCaptureCapKeyboardPointer;

    sender_path = SanitizeSenderPath(g_dbus_connection_get_unique_name(bus));
    if (sender_path.empty()) {
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }

    bool session_created = false;
    if (portal_version >= 2u) {
      session_created = CreateSessionV2(sender_path, requested_caps);
    }
    if (!session_created && !stopping.load(std::memory_order_acquire)) {
      session_created = CreateSessionV1(sender_path, requested_caps);
    }
    if (!session_created) {
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }

    if (!RefreshZonesAndBarriers(sender_path)) {
      CloseInputCaptureSession(bus, session_handle);
      session_handle.clear();
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }

    if (!ConnectEisReceiver()) {
      CloseInputCaptureSession(bus, session_handle);
      session_handle.clear();
      ClosePortalBus();
      ResetSetupCancellable();
      return false;
    }

    on_event = std::move(event_cb);
    on_shortcut = std::move(shortcut_cb);
    running.store(true, std::memory_order_release);

    std::promise<bool> ready_promise;
    std::future<bool> ready_future = ready_promise.get_future();
    worker_thread = std::thread(&Impl::WorkerMain, this, std::move(ready_promise));

    const bool enabled = ready_future.get();
    if (!enabled) {
      if (worker_thread.joinable()) {
        worker_thread.join();
      }
      on_event = nullptr;
      on_shortcut = nullptr;
      running.store(false, std::memory_order_release);
      return false;
    }

    OPENPICO_LOG_INFO(
        "InputCapturePortalBackend: active (portal v{}, caps={:#x}) — press Ctrl+Alt+Esc to "
        "release back to PC",
        portal_version, requested_caps);
    return true;
  }

  void Stop() {
    stopping.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(cancel_mutex);
      if (setup_cancellable != nullptr) {
        g_cancellable_cancel(setup_cancellable);
      }
      if (active_cancel != nullptr) {
        active_cancel->Cancel();
      }
    }
    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      if (worker_ctx != nullptr && worker_loop != nullptr) {
        GSource* idle = g_idle_source_new();
        g_source_set_priority(idle, G_PRIORITY_HIGH);
        g_source_set_callback(idle, &InputCaptureCancelHandle::QuitLoopIdle,
                              g_main_loop_ref(worker_loop), &InputCaptureCancelHandle::UnrefLoop);
        g_source_attach(idle, worker_ctx);
        g_source_unref(idle);
        g_main_context_wakeup(worker_ctx);
      }
    }

    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex);
    if (worker_thread.joinable()) {
      worker_thread.join();
    }
    if (ei_ctx != nullptr) {
      ei_unref(ei_ctx);
      ei_ctx = nullptr;
    }
    if (bus != nullptr && !session_handle.empty()) {
      CloseInputCaptureSession(bus, session_handle);
      session_handle.clear();
    }
    ClosePortalBus();
    ResetSetupCancellable();
    on_event = nullptr;
    on_shortcut = nullptr;
    running.store(false, std::memory_order_release);
  }

  std::mutex lifecycle_mutex;
  std::mutex cancel_mutex;
  std::mutex loop_mutex;
  std::mutex state_mutex;
  GCancellable* setup_cancellable = nullptr;
  std::shared_ptr<InputCaptureCancelHandle> active_cancel;
  EdgePreference edge_preference = EdgePreference::kRight;
  InputCaptureStateMachine state_machine;
  std::atomic<bool> running{false};
  std::atomic<bool> stopping{false};
  std::atomic<bool> zones_refresh_pending{false};
  GDBusConnection* bus = nullptr;
  bool is_private_bus = false;
  std::string sender_path;
  std::string session_handle;
  ei* ei_ctx = nullptr;
  GMainContext* worker_ctx = nullptr;
  GMainLoop* worker_loop = nullptr;
  IInputBackend::CapturedEventCallback on_event;
  IInputBackend::ShortcutCallback on_shortcut;
  std::thread worker_thread;
};

#else

struct InputCapturePortalBackend::Impl {
  explicit Impl(EdgePreference pref) : edge_preference(pref) {}
  bool Start(IInputBackend::CapturedEventCallback /*on_event*/,
             IInputBackend::ShortcutCallback /*on_shortcut*/) {
    return false;
  }
  void Stop() {}

  std::mutex state_mutex;
  EdgePreference edge_preference = EdgePreference::kRight;
  InputCaptureStateMachine state_machine;
  std::atomic<bool> running{false};
};

#endif

InputCapturePortalBackend::InputCapturePortalBackend(EdgePreference edge_preference)
    : impl_(std::make_unique<Impl>(edge_preference)) {}

InputCapturePortalBackend::~InputCapturePortalBackend() {
  Stop();
}

bool InputCapturePortalBackend::IsCompiledWithSupport() noexcept {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_LIBEI)
  return true;
#else
  return false;
#endif
}

bool InputCapturePortalBackend::Start(IInputBackend::CapturedEventCallback on_event,
                                      IInputBackend::ShortcutCallback on_shortcut) {
  return impl_->Start(std::move(on_event), std::move(on_shortcut));
}

void InputCapturePortalBackend::Stop() {
  if (impl_ != nullptr) {
    impl_->Stop();
  }
}

void InputCapturePortalBackend::SetKeyboardForwardEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->state_machine.SetKeyboardForwardEnabled(enabled);
}

void InputCapturePortalBackend::SetPeerDisconnecting(bool disconnecting) {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->state_machine.SetPeerDisconnecting(disconnecting);
}

void InputCapturePortalBackend::SetEdgePreference(EdgePreference edge_preference) {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  impl_->edge_preference = edge_preference;
}

bool InputCapturePortalBackend::IsRunning() const noexcept {
  return impl_ != nullptr && impl_->running.load(std::memory_order_acquire);
}

namespace detail {

bool ParseInputCaptureZoneTuples(const std::vector<std::array<int64_t, 4>>& raw, uint32_t zone_set,
                                 InputCaptureZoneSet* out) {
  if (out == nullptr) return false;
  InputCaptureZoneSet parsed{};
  parsed.zone_set = zone_set;
  parsed.zones.reserve(raw.size());
  for (const auto& t : raw) {
    const int64_t w = t[0];
    const int64_t h = t[1];
    const int64_t x = t[2];
    const int64_t y = t[3];
    if (w <= 0 || h <= 0 || w > 65536 || h > 65536 || !FitsInt32(x) || !FitsInt32(y)) {
      continue;
    }
    parsed.zones.push_back(InputCaptureZone{
        static_cast<uint32_t>(w),
        static_cast<uint32_t>(h),
        static_cast<int32_t>(x),
        static_cast<int32_t>(y),
    });
  }
  if (parsed.zones.empty()) return false;
  *out = std::move(parsed);
  return true;
}

bool RoundTripInputCaptureGVariantForTest(const InputCaptureZoneSet& in_zones,
                                          const std::vector<PointerBarrier>& in_bars,
                                          InputCaptureZoneSet* out_zones,
                                          std::vector<PointerBarrier>* out_bars) {
#if defined(OPENPICO_HAS_GIO)
  if (out_zones == nullptr || out_bars == nullptr) return false;

  GVariantBuilder zones_arr;
  g_variant_builder_init(&zones_arr, G_VARIANT_TYPE("a(uuii)"));
  for (const auto& z : in_zones.zones) {
    g_variant_builder_add(&zones_arr, "(uuii)", static_cast<guint32>(z.width),
                          static_cast<guint32>(z.height), static_cast<gint32>(z.x),
                          static_cast<gint32>(z.y));
  }
  GVariantBuilder dict;
  g_variant_builder_init(&dict, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&dict, "{sv}", "zone_set",
                        g_variant_new_uint32(static_cast<guint32>(in_zones.zone_set)));
  g_variant_builder_add(&dict, "{sv}", "zones", g_variant_builder_end(&zones_arr));
  GVariant* zones_dict = g_variant_ref_sink(g_variant_builder_end(&dict));
  const bool zones_ok = ParseZonesFromVariant(zones_dict, out_zones);
  g_variant_unref(zones_dict);

  GVariant* bars_var = g_variant_ref_sink(BuildBarriersVariant(in_bars));
  const bool bars_ok = ParseBarriersFromVariant(bars_var, out_bars);
  g_variant_unref(bars_var);
  return zones_ok && bars_ok;
#else
  (void)in_zones;
  (void)in_bars;
  (void)out_zones;
  (void)out_bars;
  return false;
#endif
}

}  // namespace detail

}  // namespace openpico::capture
