#include "openpico/capture/input_backend.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/enums.h"

namespace openpico::capture {
namespace {

constexpr uint16_t kEvdevKeyQ = 16;
constexpr uint16_t kEvdevKeyK = 37;
constexpr uint16_t kEvdevKeyLeftCtrl = 29;
constexpr uint16_t kEvdevKeyRightCtrl = 97;
constexpr uint16_t kEvdevKeyLeftShift = 42;
constexpr uint16_t kEvdevKeyRightShift = 54;
constexpr uint16_t kEvdevKeyLeftMeta = 125;
constexpr uint16_t kEvdevKeyRightMeta = 126;
constexpr uint16_t kEvdevKeyFn = 464;
constexpr uint16_t kEvdevKeyUp = 103;
constexpr uint16_t kEvdevKeyDown = 108;
constexpr uint16_t kEvdevKeyLeft = 105;
constexpr uint16_t kEvdevKeyRight = 106;

constexpr uint32_t kMotionActionDropped = 0x2713u;  // 10003 (WP-7 §6.2)
constexpr uint32_t kMotionSubtypeScroll = 8u;
constexpr uint32_t kXrShellRegionKind = 0x63u;      // 99
constexpr uint32_t kXrShellLeftClickA = 10000u;     // 0x2710
constexpr uint32_t kXrShellLeftClickB = 10004u;     // 0x2714
constexpr uint32_t kXrShellRightClick = 10001u;     // 0x2711

constexpr int32_t kOutgoingMouseMoveCode = 100;     // 0x64
constexpr int32_t kOutgoingMouseWheelCode = 101;    // 0x65
constexpr int32_t kOutgoingTouchpadCode = 102;      // 0x66

constexpr int32_t kTouchpadPhaseEnded = 8;
constexpr int32_t kTouchpadPhaseCancelled = 16;

bool IsFiniteValue(double v) noexcept {
  return std::isfinite(v);
}

bool IsAutoRepeatableEvdev(uint16_t evdev_code) noexcept {
  // Printable/editing keys (excluding modifiers LeftCtrl=29 and LeftShift=42) plus Space(57),
  // Navigation/Arrows(102..109: Home/Up/PgUp/Left/Right/End/Down/PgDn), and Delete(111).
  if (evdev_code == kEvdevKeyLeftCtrl || evdev_code == kEvdevKeyLeftShift) return false;
  return (evdev_code >= 2u && evdev_code <= 53u) || evdev_code == 57u ||
         (evdev_code >= 102u && evdev_code <= 109u) || evdev_code == 111u;
}

}  // namespace

// -----------------------------------------------------------------------------
// MockInputBackend
// -----------------------------------------------------------------------------

common::Result MockInputBackend::Initialize() {
  std::lock_guard<std::mutex> lock(mutex_);
  initialized_ = true;
  return common::Result::Ok();
}

void MockInputBackend::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  capture_active_ = false;
  initialized_ = false;
  on_event_ = nullptr;
  on_shortcut_ = nullptr;
}

bool MockInputBackend::InjectPointerAbsolute(double x, double y, double display_w, double display_h,
                                             bool is_drag, double rel_dx, double rel_dy,
                                             uint32_t echo_tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  pointer_moves_.push_back(
      PointerMoveRecord{x, y, display_w, display_h, is_drag, rel_dx, rel_dy, echo_tag});
  return true;
}

bool MockInputBackend::InjectPointerButton(uint32_t button_mask, bool down, uint32_t click_count,
                                           uint32_t echo_tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  buttons_.push_back(ButtonRecord{button_mask, down, click_count, echo_tag});
  return true;
}

bool MockInputBackend::InjectScroll(double dx, double dy, bool is_precise, int32_t phase,
                                    uint32_t echo_tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  scrolls_.push_back(ScrollRecord{dx, dy, is_precise, phase, echo_tag});
  return true;
}

bool MockInputBackend::InjectKey(uint16_t evdev_code, bool down, bool is_repeat,
                                 uint32_t echo_tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  keys_.push_back(KeyRecord{evdev_code, down, is_repeat, echo_tag});
  return true;
}

bool MockInputBackend::StartCapture(CapturedEventCallback on_event, ShortcutCallback on_shortcut) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_event_ = std::move(on_event);
  on_shortcut_ = std::move(on_shortcut);
  capture_active_ = true;
  return true;
}

void MockInputBackend::StopCapture() {
  std::lock_guard<std::mutex> lock(mutex_);
  capture_active_ = false;
}

void MockInputBackend::SetKeyboardForwardEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(mutex_);
  keyboard_forward_ = enabled;
}

void MockInputBackend::SetPeerDisconnecting(bool disconnecting) {
  std::lock_guard<std::mutex> lock(mutex_);
  peer_disconnecting_ = disconnecting;
}

void MockInputBackend::SetInDisplayRegion(bool in_region) {
  std::lock_guard<std::mutex> lock(mutex_);
  in_display_region_ = in_region;
}

MouseCursorStyle MockInputBackend::QueryCursorStyle() {
  std::lock_guard<std::mutex> lock(mutex_);
  return cursor_style_;
}

void MockInputBackend::SetCursorStyleForTest(MouseCursorStyle style) {
  std::lock_guard<std::mutex> lock(mutex_);
  cursor_style_ = style;
}

std::vector<MockInputBackend::PointerMoveRecord> MockInputBackend::PointerMoves() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pointer_moves_;
}

std::vector<MockInputBackend::ButtonRecord> MockInputBackend::Buttons() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return buttons_;
}

std::vector<MockInputBackend::ScrollRecord> MockInputBackend::Scrolls() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return scrolls_;
}

std::vector<MockInputBackend::KeyRecord> MockInputBackend::Keys() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keys_;
}

bool MockInputBackend::CaptureActive() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return capture_active_;
}

bool MockInputBackend::KeyboardForwardEnabled() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return keyboard_forward_;
}

bool MockInputBackend::PeerDisconnecting() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return peer_disconnecting_;
}

bool MockInputBackend::InDisplayRegion() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return in_display_region_;
}

void MockInputBackend::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  pointer_moves_.clear();
  buttons_.clear();
  scrolls_.clear();
  keys_.clear();
}

std::vector<std::string_view> SelectInputBackendOrder(bool has_wayland, bool has_x11,
                                                      bool has_libei_socket) {
  std::vector<std::string_view> order;
  if (has_wayland) {
    // On Wayland, NEVER select XWayland XTest (it drops events for native Wayland windows and
    // GNOME Shell!). Prefer EIS when LIBEI_SOCKET is explicitly provisioned, otherwise /dev/uinput.
    if (has_libei_socket) {
      order.push_back("libei");
    }
    order.push_back("uinput");
    return order;
  }
  if (has_x11) {
    order.push_back("xtest");
    order.push_back("uinput");
    return order;
  }
  order.push_back("uinput");
  return order;
}

std::unique_ptr<IInputBackend> CreateBestInputBackend() {
  const char* wl = std::getenv("WAYLAND_DISPLAY");
  const char* disp = std::getenv("DISPLAY");
  const char* ei_sock = std::getenv("LIBEI_SOCKET");
  const bool has_wayland = (wl != nullptr && *wl != '\0');
  const bool has_x11 = (disp != nullptr && *disp != '\0');
  const bool has_libei_socket = (ei_sock != nullptr && *ei_sock != '\0');

  for (const std::string_view candidate :
       SelectInputBackendOrder(has_wayland, has_x11, has_libei_socket)) {
    std::unique_ptr<IInputBackend> backend;
    if (candidate == "libei") {
      backend = CreateLibeiInputBackend();
    } else if (candidate == "uinput") {
      backend = CreateUinputInputBackend();
    } else if (candidate == "xtest") {
      backend = CreateXTestInputBackend();
    }
    if (backend != nullptr && backend->Initialize().ok()) {
      OPENPICO_LOG_INFO(
          "CreateBestInputBackend: selected '{}' (wayland={}, x11={}, libei_socket={})",
          backend->Name(), has_wayland, has_x11, has_libei_socket);
      return backend;
    }
  }

  OPENPICO_LOG_WARN(
      "CreateBestInputBackend: all native input backends failed (wayland={}, x11={}); falling back "
      "to no-op mock input backend (check /dev/uinput permissions or 99-pico-vr.rules)",
      has_wayland, has_x11);
  auto mock = std::make_unique<MockInputBackend>();
  (void)mock->Initialize();
  return mock;
}

// -----------------------------------------------------------------------------
// InputProcessor
// -----------------------------------------------------------------------------

InputProcessor::InputProcessor(IInputBackend* backend) : backend_(backend) {}

InputProcessor::InputProcessor(std::shared_ptr<IInputBackend> backend)
    : owned_backend_(std::move(backend)), backend_(owned_backend_.get()) {}

void InputProcessor::SetCallbacks(OutgoingEventCallback on_outgoing, ShortcutCallback on_shortcut,
                                  CursorStyleCallback on_cursor_style,
                                  ShowCursorCallback on_show_cursor) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_outgoing_ = std::move(on_outgoing);
  on_shortcut_ = std::move(on_shortcut);
  on_cursor_style_ = std::move(on_cursor_style);
  on_show_cursor_ = std::move(on_show_cursor);
}

void InputProcessor::SetKeyboardLayout(KeyboardLayoutKind layout) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  layout_ = layout;
}

void InputProcessor::SetActiveDisplayGeometry(double origin_x, double origin_y, double width,
                                              double height) {
  std::lock_guard<std::mutex> lock(mutex_);
  display_origin_x_ = IsFiniteValue(origin_x) ? origin_x : 0.0;
  display_origin_y_ = IsFiniteValue(origin_y) ? origin_y : 0.0;
  display_width_ = (IsFiniteValue(width) && width > 0.0) ? width : 1920.0;
  display_height_ = (IsFiniteValue(height) && height > 0.0) ? height : 1080.0;
  desktop_origin_x_ = display_origin_x_;
  desktop_origin_y_ = display_origin_y_;
  desktop_width_ = display_width_;
  desktop_height_ = display_height_;
  display_geometries_.clear();
}

void InputProcessor::SetDisplayGeometries(std::vector<DisplayGeometry> geometries) {
  std::lock_guard<std::mutex> lock(mutex_);
  display_geometries_.clear();
  for (const auto& g : geometries) {
    if (IsFiniteValue(g.origin_x) && IsFiniteValue(g.origin_y) && IsFiniteValue(g.width) &&
        IsFiniteValue(g.height) && g.width > 0.0 && g.height > 0.0) {
      display_geometries_.push_back(g);
    }
  }
  if (display_geometries_.empty()) return;

  double min_x = display_geometries_[0].origin_x;
  double min_y = display_geometries_[0].origin_y;
  double max_x = display_geometries_[0].origin_x + display_geometries_[0].width;
  double max_y = display_geometries_[0].origin_y + display_geometries_[0].height;
  const DisplayGeometry* primary = &display_geometries_[0];
  for (const auto& g : display_geometries_) {
    min_x = std::min(min_x, g.origin_x);
    min_y = std::min(min_y, g.origin_y);
    max_x = std::max(max_x, g.origin_x + g.width);
    max_y = std::max(max_y, g.origin_y + g.height);
    if (g.primary) {
      primary = &g;
    }
  }
  display_origin_x_ = primary->origin_x;
  display_origin_y_ = primary->origin_y;
  display_width_ = primary->width;
  display_height_ = primary->height;
  desktop_origin_x_ = min_x;
  desktop_origin_y_ = min_y;
  desktop_width_ = std::max(1.0, max_x - min_x);
  desktop_height_ = std::max(1.0, max_y - min_y);
}

void InputProcessor::ProcessInputDeviceEvent(const common::InputDeviceEvent& event,
                                             int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  switch (event.DeviceTypeEnum()) {
    case common::InputDeviceType::kNone: {
      // type == 0: ResetKeyboard (releases all held remote keys/buttons; preserves host modifiers).
      ReleaseAllRemoteInputsLocked();
      break;
    }
    case common::InputDeviceType::kMouse:
      ProcessMouseEventLocked(event, now_ms);
      break;
    case common::InputDeviceType::kKeyboardApple: {
      if (event.keycode >= 0 && event.keycode < static_cast<int32_t>(kMacVkTableSize)) {
        const uint16_t evdev = MacVkToEvdev(static_cast<uint16_t>(event.keycode));
        if (evdev != kUnmappedEvdev) {
          ProcessKeyboardEventLocked(evdev, event.IsDown(), /*is_android=*/false,
                                     /*is_media=*/false, /*raw_android_key=*/0, now_ms);
        }
      }
      break;
    }
    case common::InputDeviceType::kKeyboardAndroid: {
      const bool is_media = IsAndroidMediaKey(event.keycode);
      if (is_media) {
        const uint16_t evdev = AndroidMediaKeyToEvdev(event.keycode);
        if (evdev != kUnmappedEvdev) {
          ProcessKeyboardEventLocked(evdev, event.IsDown(), /*is_android=*/true, /*is_media=*/true,
                                     event.keycode, now_ms);
        }
        break;
      }
      const EvdevKeyAction action = AndroidKeyToLinuxEvdevAction(event.keycode, layout_);
      if (action.evdev_code != kUnmappedEvdev) {
        const bool down = event.IsDown();
        const bool shift_held =
            remote_keys_down_[kEvdevKeyLeftShift] || remote_keys_down_[kEvdevKeyRightShift];
        if (action.needs_shift && down && !shift_held && !synthetic_shift_active_ &&
            backend_ != nullptr) {
          backend_->InjectKey(kEvdevKeyLeftShift, true, false, kAntiEchoTag);
          synthetic_shift_active_ = true;
        }
        ProcessKeyboardEventLocked(action.evdev_code, down, /*is_android=*/true,
                                   /*is_media=*/false, event.keycode, now_ms);
        if (action.needs_shift && !down && synthetic_shift_active_) {
          synthetic_shift_active_ = false;
          if (!shift_held && backend_ != nullptr) {
            backend_->InjectKey(kEvdevKeyLeftShift, false, false, kAntiEchoTag);
          }
        }
      }
      break;
    }
    case common::InputDeviceType::kKeyboardUInput: {
      // Native Linux evdev keycodes (1..248 or KEY_FN=464) forwarded directly on Linux hosts.
      if ((event.keycode >= 1 && event.keycode <= 248) ||
          event.keycode == static_cast<int32_t>(kEvdevKeyFn)) {
        ProcessKeyboardEventLocked(static_cast<uint16_t>(event.keycode), event.IsDown(),
                                   /*is_android=*/false, /*is_media=*/false,
                                   /*raw_android_key=*/0, now_ms);
      }
      break;
    }
    case common::InputDeviceType::kKeyboardWindows:
    default:
      // Ignored on incoming path per WP-7 §6.1.
      break;
  }
}

void InputProcessor::ProcessMouseEventLocked(const common::InputDeviceEvent& event,
                                             int64_t now_ms) {
  if (backend_ == nullptr) return;

  if (event.keycode == 0) {
    // Scroll event (WP-7 §6.2): rel_z == is_precise, abs_x == dh, abs_y == dv, abs_z == phase.
    // Normalized backend contract: !is_precise carries wheel detents (1.0 = 1 detent), while
    // is_precise carries continuous trackpad pixel deltas.
    if (!std::isfinite(event.abs_x) || !std::isfinite(event.abs_y) || !std::isfinite(event.rel_z) ||
        !std::isfinite(event.abs_z)) {
      return;
    }
    const bool is_precise = (event.rel_z >= 0.5F && event.rel_z <= 1.5F);
    constexpr double kMaxScrollDelta = 10000.0;
    const double dh = std::clamp(static_cast<double>(event.abs_x), -kMaxScrollDelta,
                                 kMaxScrollDelta);
    const double dv = std::clamp(static_cast<double>(event.abs_y), -kMaxScrollDelta,
                                 kMaxScrollDelta);
    int32_t mapped_phase = 0;
    if (is_precise) {
      const int32_t raw_phase = (event.abs_z >= -100.0F && event.abs_z <= 100.0F)
                                    ? static_cast<int32_t>(event.abs_z)
                                    : 0;
      if (raw_phase == 1) {
        mapped_phase = 1;  // Began
      } else if (raw_phase == 3) {
        mapped_phase = 4;  // Ended
      } else {
        mapped_phase = 2;  // Changed
      }
    }
    backend_->InjectScroll(dh, dv, is_precise, mapped_phase, kAntiEchoTag);
    return;
  }

  if (event.keycode == 1) {
    EmitLeftButtonLocked(event.IsDown(), now_ms);
    return;
  }

  if (event.keycode == 2) {
    right_button_down_ = event.IsDown();
    backend_->InjectPointerButton(2u, event.IsDown(), 1u, kAntiEchoTag);
  } else if (event.keycode == 4 || event.keycode == 8 || event.keycode == 16) {
    const auto mask = static_cast<uint32_t>(event.keycode);
    if (event.IsDown()) {
      remote_other_buttons_down_mask_ |= mask;
    } else {
      remote_other_buttons_down_mask_ &= ~mask;
    }
    backend_->InjectPointerButton(mask, event.IsDown(), 1u, kAntiEchoTag);
  }
}

void InputProcessor::EmitLeftButtonLocked(bool down, int64_t now_ms) {
  if (backend_ == nullptr) return;
  // Deduplicate repeated identical left-button states (WP-7 §6.2 click-echo dedup).
  if (down == left_button_down_) {
    return;
  }
  left_button_down_ = down;
  uint32_t click_state = 1u;
  if (down) {
    dragged_since_left_down_ = false;
    if (last_left_down_ms_ > 0 && (now_ms - last_left_down_ms_) <= kMultiClickWindowMs) {
      ++left_click_count_;
    } else {
      left_click_count_ = 1u;
    }
    last_left_down_ms_ = now_ms;
    click_state = left_click_count_;
  } else {
    click_state = dragged_since_left_down_ ? 0u : left_click_count_;
    dragged_since_left_down_ = false;
  }
  backend_->InjectPointerButton(1u, down, click_state, kAntiEchoTag);
}

void InputProcessor::ProcessKeyboardEventLocked(uint16_t evdev_code, bool down, bool is_android,
                                                bool /*is_media*/, int32_t /*raw_android_key*/,
                                                int64_t now_ms) {
  if (backend_ == nullptr) return;

  // Track remote HMD modifier keys (isolated from host keyboard modifiers).
  if (evdev_code == kEvdevKeyLeftMeta) remote_meta_left_down_ = down;
  if (evdev_code == kEvdevKeyRightMeta) remote_meta_right_down_ = down;
  if (evdev_code == kEvdevKeyLeftCtrl) remote_ctrl_left_down_ = down;
  if (evdev_code == kEvdevKeyRightCtrl) remote_ctrl_right_down_ = down;
  if (evdev_code == kEvdevKeyFn) remote_fn_down_ = down;

  // Cmd/Super + Q suppression (WP-7 §6.2).
  if (evdev_code == kEvdevKeyQ) {
    const bool meta_down = remote_meta_left_down_ || remote_meta_right_down_;
    if (down && meta_down) {
      suppressed_cmd_q_ = true;
      OPENPICO_LOG_DEBUG("Suppressing Super/Cmd+Q key down");
      return;
    }
    if (!down && suppressed_cmd_q_) {
      suppressed_cmd_q_ = false;
      OPENPICO_LOG_DEBUG("Suppressing Super/Cmd+Q key up");
      return;
    }
  }

  uint16_t mapped = evdev_code;
  if (!is_android && remote_fn_down_) {
    mapped = ApplyFnTranslationEvdev(evdev_code);
  }

  // Update key-hold auto-repeat tracking (WP-7 §6.2 CheckKeyHold).
  if (down && IsAutoRepeatableEvdev(mapped)) {
    held_repeat_key_ = mapped;
    held_repeat_down_ms_ = now_ms;
    held_repeat_last_ms_ = now_ms;
  } else if (!down && held_repeat_key_ == mapped) {
    held_repeat_key_ = 0;
  }

  if (mapped < remote_keys_down_.size()) {
    remote_keys_down_[mapped] = down;
  }
  backend_->InjectKey(mapped, down, /*is_repeat=*/false, kAntiEchoTag);
}

void InputProcessor::ReleaseAllRemoteInputsLocked() {
  if (backend_ != nullptr) {
    for (size_t k = 1; k < remote_keys_down_.size(); ++k) {
      if (remote_keys_down_[k]) {
        remote_keys_down_[k] = false;
        backend_->InjectKey(static_cast<uint16_t>(k), /*down=*/false, /*is_repeat=*/false,
                            kAntiEchoTag);
      }
    }
    if (synthetic_shift_active_) {
      synthetic_shift_active_ = false;
      backend_->InjectKey(kEvdevKeyLeftShift, /*down=*/false, /*is_repeat=*/false, kAntiEchoTag);
    }
    if (left_button_down_) {
      left_button_down_ = false;
      dragged_since_left_down_ = false;
      backend_->InjectPointerButton(1u, /*down=*/false, 0u, kAntiEchoTag);
    }
    if (right_button_down_ || ctrl_right_btn_down_) {
      right_button_down_ = false;
      ctrl_right_btn_down_ = false;
      backend_->InjectPointerButton(2u, /*down=*/false, 1u, kAntiEchoTag);
    }
    if (ctrl_middle_btn_down_ || (remote_other_buttons_down_mask_ & 4u) != 0u) {
      ctrl_middle_btn_down_ = false;
      remote_other_buttons_down_mask_ &= ~4u;
      backend_->InjectPointerButton(4u, /*down=*/false, 1u, kAntiEchoTag);
    }
    if ((remote_other_buttons_down_mask_ & 8u) != 0u) {
      remote_other_buttons_down_mask_ &= ~8u;
      backend_->InjectPointerButton(8u, /*down=*/false, 1u, kAntiEchoTag);
    }
    if ((remote_other_buttons_down_mask_ & 16u) != 0u) {
      remote_other_buttons_down_mask_ &= ~16u;
      backend_->InjectPointerButton(16u, /*down=*/false, 1u, kAntiEchoTag);
    }
  } else {
    remote_keys_down_.fill(false);
    synthetic_shift_active_ = false;
    left_button_down_ = false;
    dragged_since_left_down_ = false;
    right_button_down_ = false;
    ctrl_right_btn_down_ = false;
    ctrl_middle_btn_down_ = false;
    remote_other_buttons_down_mask_ = 0u;
  }

  remote_meta_left_down_ = false;
  remote_meta_right_down_ = false;
  remote_ctrl_left_down_ = false;
  remote_ctrl_right_down_ = false;
  remote_fn_down_ = false;
  suppressed_cmd_q_ = false;
  held_repeat_key_ = 0;
  left_stick_x_dir_ = 0;
  left_stick_y_dir_ = 0;
}

void InputProcessor::ProcessMotionEvent(const MotionInputEvent& event, int64_t now_ms) {
  if (event.action == kMotionActionDropped) return;
  if (event.subtype == kMotionSubtypeScroll) {
    if (!std::isfinite(event.scroll_v)) return;
  } else if (!std::isfinite(event.x_ratio) || !std::isfinite(event.y_ratio)) {
    return;
  }

  ShowCursorCallback show_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (backend_ == nullptr) return;
    const bool first_hmd_motion = (last_hmd_motion_ms_ == 0);
    last_hmd_motion_ms_ = now_ms;
    if (cursor_visible_ || first_hmd_motion) {
      cursor_visible_ = false;
      show_cb = on_show_cursor_;
    }

    if (event.subtype == kMotionSubtypeScroll) {
      constexpr double kMaxMotionScrollDetents = 1000.0;
      const double dv = std::clamp(static_cast<double>(event.scroll_v), -kMaxMotionScrollDetents,
                                   kMaxMotionScrollDetents);
      backend_->InjectScroll(0.0, dv, /*is_precise=*/false, 0, kAntiEchoTag);
    } else {
      double target_origin_x = display_origin_x_;
      double target_origin_y = display_origin_y_;
      double target_width = display_width_;
      double target_height = display_height_;
      double stage_origin_x = desktop_origin_x_;
      double stage_origin_y = desktop_origin_y_;
      double stage_width = desktop_width_;
      double stage_height = desktop_height_;

      if (!display_geometries_.empty()) {
        const DisplayGeometry* matched = nullptr;
        if (event.display_id != 0) {
          for (const auto& g : display_geometries_) {
            if (g.display_id == event.display_id) {
              matched = &g;
              break;
            }
          }
          if (matched == nullptr) {
            const uint32_t want_raw = ExtractRawDisplayId(event.display_id);
            for (const auto& g : display_geometries_) {
              if (ExtractRawDisplayId(g.display_id) == want_raw) {
                matched = &g;
                break;
              }
            }
          }
        }
        if (matched != nullptr) {
          target_origin_x = matched->origin_x;
          target_origin_y = matched->origin_y;
          target_width = matched->width;
          target_height = matched->height;
        }
      }

      const double rx = std::clamp(static_cast<double>(event.x_ratio), 0.0, 1.0);
      const double ry = std::clamp(static_cast<double>(event.y_ratio), 0.0, 1.0);
      const double abs_x = target_origin_x + rx * target_width;
      const double abs_y = target_origin_y + ry * target_height;
      const double stage_x = abs_x - stage_origin_x;
      const double stage_y = abs_y - stage_origin_y;

      const bool is_drag =
          left_button_down_ || right_button_down_ || event.left_down || event.right_down;
      double rel_dx = 0.0;
      double rel_dy = 0.0;
      if (is_drag) {
        dragged_since_left_down_ = true;
        const double raw_dx = (abs_x - last_cursor_x_) + drag_frac_x_;
        const double raw_dy = (abs_y - last_cursor_y_) + drag_frac_y_;
        rel_dx = std::trunc(raw_dx);
        rel_dy = std::trunc(raw_dy);
        drag_frac_x_ = raw_dx - rel_dx;
        drag_frac_y_ = raw_dy - rel_dy;
      } else {
        drag_frac_x_ = 0.0;
        drag_frac_y_ = 0.0;
      }
      last_cursor_x_ = abs_x;
      last_cursor_y_ = abs_y;

      backend_->InjectPointerAbsolute(stage_x, stage_y, stage_width, stage_height, is_drag, rel_dx,
                                      rel_dy, kAntiEchoTag);
    }
  }
  if (show_cb) show_cb(false);
}

void InputProcessor::ProcessControllerButtonEvent(const common::ControllerButton& event,
                                                  int64_t /*now_ms*/) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ == nullptr || !event.active) return;

  // state & 0x04 -> right mouse button.
  const bool right_btn = (event.state & 0x04u) != 0u;
  if (right_btn != ctrl_right_btn_down_) {
    ctrl_right_btn_down_ = right_btn;
    right_button_down_ = right_btn;
    backend_->InjectPointerButton(2u, right_btn, 1u, kAntiEchoTag);
  }

  const float joy_x =
      std::isfinite(event.joystick_x) ? std::clamp(event.joystick_x, -1.0F, 1.0F) : 0.0F;
  const float joy_y =
      std::isfinite(event.joystick_y) ? std::clamp(event.joystick_y, -1.0F, 1.0F) : 0.0F;

  if (event.side_type == common::SideType::kLeft && in_display_region_) {
    // Left joystick -> edge-triggered directional arrow taps with hysteresis (no 90 Hz spam).
    auto tap_arrow = [&](uint16_t evdev) {
      backend_->InjectKey(evdev, true, false, kAntiEchoTag);
      backend_->InjectKey(evdev, false, false, kAntiEchoTag);
    };
    int next_x_dir = left_stick_x_dir_;
    if (joy_x > kLeftStickArrowThreshold) {
      next_x_dir = 1;
    } else if (joy_x < -kLeftStickArrowThreshold) {
      next_x_dir = -1;
    } else if (std::abs(joy_x) < kLeftStickArrowReleaseThreshold) {
      next_x_dir = 0;
    }
    if (next_x_dir != left_stick_x_dir_) {
      left_stick_x_dir_ = next_x_dir;
      if (next_x_dir > 0) {
        tap_arrow(kEvdevKeyRight);
      } else if (next_x_dir < 0) {
        tap_arrow(kEvdevKeyLeft);
      }
    }

    int next_y_dir = left_stick_y_dir_;
    if (joy_y > kLeftStickArrowThreshold) {
      next_y_dir = 1;
    } else if (joy_y < -kLeftStickArrowThreshold) {
      next_y_dir = -1;
    } else if (std::abs(joy_y) < kLeftStickArrowReleaseThreshold) {
      next_y_dir = 0;
    }
    if (next_y_dir != left_stick_y_dir_) {
      left_stick_y_dir_ = next_y_dir;
      if (next_y_dir > 0) {
        tap_arrow(kEvdevKeyUp);
      } else if (next_y_dir < 0) {
        tap_arrow(kEvdevKeyDown);
      }
    }
  } else if (event.side_type == common::SideType::kRight) {
    // Right controller: state & 0x20 -> middle button; joystick -> normalized wheel detents.
    const bool middle_btn = (event.state & 0x20u) != 0u;
    if (middle_btn != ctrl_middle_btn_down_) {
      ctrl_middle_btn_down_ = middle_btn;
      if (middle_btn) {
        remote_other_buttons_down_mask_ |= 4u;
      } else {
        remote_other_buttons_down_mask_ &= ~4u;
      }
      backend_->InjectPointerButton(4u, middle_btn, 1u, kAntiEchoTag);
    }
    const float jx = std::abs(joy_x) >= kControllerScrollDeadzone ? joy_x : 0.0F;
    const float jy = std::abs(joy_y) >= kControllerScrollDeadzone ? joy_y : 0.0F;
    if (jx != 0.0F || jy != 0.0F) {
      const double dh = static_cast<double>(jx) * kControllerScrollDetentScale;
      const double dv = static_cast<double>(jy) * kControllerScrollDetentScale;
      backend_->InjectScroll(dh, dv, /*is_precise=*/false, 0, kAntiEchoTag);
    }
  }
}

void InputProcessor::ProcessXrShellInputEvent(const XrShellInputEvent& event, int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (event.event_kind == kXrShellRegionKind) {
    in_display_region_ = event.in_display_region;
    if (backend_ != nullptr) {
      backend_->SetInDisplayRegion(in_display_region_);
    }
    if (!in_display_region_) {
      last_cursor_style_ = MouseCursorStyle::kUnknown;
    }
    return;
  }

  if ((event.button_code | 4u) == kXrShellLeftClickB || event.button_code == kXrShellLeftClickA) {
    EmitLeftButtonLocked(event.down, now_ms);
  } else if (event.button_code == kXrShellRightClick && event.event_kind != 2u &&
             event.event_kind != 4u) {
    if (backend_ != nullptr) {
      right_button_down_ = event.down;
      backend_->InjectPointerButton(2u, event.down, 1u, kAntiEchoTag);
    }
  }
}

void InputProcessor::TickKeyHoldRepeat(int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ == nullptr || held_repeat_key_ == 0) return;
  if (suppressed_cmd_q_ && held_repeat_key_ == kEvdevKeyQ) return;

  if ((now_ms - held_repeat_down_ms_) >= kKeyHoldInitialDelayMs &&
      (now_ms - held_repeat_last_ms_) >= kKeyHoldRepeatIntervalMs) {
    held_repeat_last_ms_ = now_ms;
    backend_->InjectKey(held_repeat_key_, /*down=*/true, /*is_repeat=*/true, kAntiEchoTag);
  }
}

void InputProcessor::TickCursorPoll(int64_t /*now_ms*/,
                                    std::optional<MouseCursorStyle> stream_cursor) {
  CursorStyleCallback cb;
  MouseCursorStyle emitted = MouseCursorStyle::kUnknown;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!in_display_region_) return;
    // Suppressed when !tap_activate && cursor_visible (WP-7 §6.4).
    if (!hmd_control_active_ && cursor_visible_) return;

    const MouseCursorStyle style =
        stream_cursor.has_value()
            ? *stream_cursor
            : (backend_ != nullptr ? backend_->QueryCursorStyle() : MouseCursorStyle::kUnknown);
    if (style != last_cursor_style_) {
      last_cursor_style_ = style;
      emitted = style;
      cb = on_cursor_style_;
    }
  }
  if (cb) cb(emitted);
}

void InputProcessor::TickMouseLostCheck(int64_t now_ms) {
  ShowCursorCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (hmd_control_active_ || cursor_visible_ || last_hmd_motion_ms_ <= 0) return;
    if ((now_ms - last_hmd_motion_ms_) > kDetectMouseLostMs) {
      cursor_visible_ = true;
      cb = on_show_cursor_;
    }
  }
  if (cb) cb(true);
}

void InputProcessor::ResetKeyboard() {
  std::lock_guard<std::mutex> lock(mutex_);
  ReleaseAllRemoteInputsLocked();
}

void InputProcessor::ReleaseAllRemoteInputs() {
  std::lock_guard<std::mutex> lock(mutex_);
  ReleaseAllRemoteInputsLocked();
}

void InputProcessor::ActivateHmdControl(std::span<const uint16_t> currently_held_local_keys) {
  std::lock_guard<std::mutex> lock(mutex_);
  hmd_control_active_ = true;
  local_keys_down_.fill(false);
  for (const uint16_t k : currently_held_local_keys) {
    if (k < local_keys_down_.size()) {
      local_keys_down_[k] = true;
    }
  }
  if (backend_ != nullptr) {
    backend_->SetKeyboardForwardEnabled(keyboard_forward_enabled_);
    backend_->SetPeerDisconnecting(peer_disconnecting_);
  }
}

void InputProcessor::DeactivateHmdControl() {
  std::vector<common::InputDeviceEvent> flush_events;
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hmd_control_active_) return;
    hmd_control_active_ = false;
    out_cb = on_outgoing_;
    for (size_t k = 0; k < forwarded_keys_down_.size(); ++k) {
      if (forwarded_keys_down_[k]) {
        forwarded_keys_down_[k] = false;
        common::InputDeviceEvent ev{};
        ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
        ev.keycode = static_cast<int32_t>(k);
        ev.SetDown(false);
        NormalizeOutgoingKeyboardEvent(ev);
        flush_events.push_back(ev);
      }
    }
    common::InputDeviceEvent reset_ev{};
    reset_ev.SetDeviceTypeEnum(common::InputDeviceType::kNone);
    flush_events.push_back(reset_ev);
  }
  if (out_cb) {
    for (const auto& ev : flush_events) out_cb(ev);
  }
}

void InputProcessor::SetKeyboardForwardEnabled(
    bool enabled, std::span<const uint16_t> currently_held_local_keys) {
  std::vector<common::InputDeviceEvent> flush_events;
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool prev = keyboard_forward_enabled_;
    keyboard_forward_enabled_ = enabled;
    if (backend_ != nullptr) {
      backend_->SetKeyboardForwardEnabled(enabled);
    }
    if (!prev && enabled) {
      // OFF -> ON: snapshot local held keys (WP-7 §6.3 KBD_FIX).
      local_keys_down_.fill(false);
      for (const uint16_t k : currently_held_local_keys) {
        if (k < local_keys_down_.size()) local_keys_down_[k] = true;
      }
    } else if (prev && !enabled) {
      // ON -> OFF: release all forwarded keys + emit reset-keyboard (type=0).
      out_cb = on_outgoing_;
      for (size_t k = 0; k < forwarded_keys_down_.size(); ++k) {
        if (forwarded_keys_down_[k]) {
          forwarded_keys_down_[k] = false;
          common::InputDeviceEvent ev{};
          ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
          ev.keycode = static_cast<int32_t>(k);
          ev.SetDown(false);
          NormalizeOutgoingKeyboardEvent(ev);
          flush_events.push_back(ev);
        }
      }
      common::InputDeviceEvent reset_ev{};
      reset_ev.SetDeviceTypeEnum(common::InputDeviceType::kNone);
      flush_events.push_back(reset_ev);
    }
  }
  if (out_cb) {
    for (const auto& ev : flush_events) out_cb(ev);
  }
}

void InputProcessor::SetPeerDisconnecting(bool disconnecting) {
  std::lock_guard<std::mutex> lock(mutex_);
  peer_disconnecting_ = disconnecting;
  if (disconnecting) {
    ReleaseAllRemoteInputsLocked();
  }
  if (backend_ != nullptr) {
    backend_->SetPeerDisconnecting(disconnecting);
  }
}

void InputProcessor::SetInDisplayRegion(bool in_region) {
  std::lock_guard<std::mutex> lock(mutex_);
  in_display_region_ = in_region;
  if (backend_ != nullptr) {
    backend_->SetInDisplayRegion(in_region);
  }
  if (!in_region) {
    last_cursor_style_ = MouseCursorStyle::kUnknown;
  }
}

bool InputProcessor::OnHostMouseDelta(double dx, double dy, double abs_x, double abs_y,
                                      int64_t now_ms, uint32_t echo_tag) {
  // Anti-echo tag guard (0x91C0): never echo back our own injected events!
  if (echo_tag == kAntiEchoTag) return false;
  if (!IsFiniteValue(dx) || !IsFiniteValue(dy) || !IsFiniteValue(abs_x) || !IsFiniteValue(abs_y)) {
    return false;
  }

  std::optional<common::InputDeviceEvent> to_emit;
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hmd_control_active_ || peer_disconnecting_) return false;
    if (std::abs(dx) > kMouseDeltaWarnPx || std::abs(dy) > kMouseDeltaWarnPx) {
      OPENPICO_LOG_WARN("Large host mouse delta detected: dx={}, dy={}", dx, dy);
    }
    pending_dx_ += dx;
    pending_dy_ += dy;
    last_abs_x_ = abs_x;
    last_abs_y_ = abs_y;

    const bool time_ready =
        last_mouse_flush_ms_ == 0 || (now_ms - last_mouse_flush_ms_) > kMouseDeltaCoalesceMs;
    const bool dist_ready = (std::abs(pending_dx_) + std::abs(pending_dy_)) >=
                            kMouseDeltaCoalesceMinPx;
    if (time_ready || dist_ready) {
      common::InputDeviceEvent ev{};
      ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      ev.keycode = kOutgoingMouseMoveCode;
      ev.SetDown(true);
      ev.rel_x = static_cast<float>(pending_dx_);
      ev.rel_y = static_cast<float>(pending_dy_);
      ev.abs_x = static_cast<float>(last_abs_x_);
      ev.abs_y = static_cast<float>(last_abs_y_);
      pending_dx_ = 0.0;
      pending_dy_ = 0.0;
      last_mouse_flush_ms_ = now_ms;
      to_emit = ev;
      out_cb = on_outgoing_;
    }
  }
  if (to_emit.has_value() && out_cb) out_cb(*to_emit);
  return true;
}

bool InputProcessor::OnHostMouseButton(uint32_t button_index, bool down, uint32_t echo_tag) {
  if (echo_tag == kAntiEchoTag) return false;

  common::InputDeviceEvent ev{};
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hmd_control_active_ || peer_disconnecting_) return false;
    ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
    ev.keycode = static_cast<int32_t>(button_index);
    ev.SetDown(down);
    out_cb = on_outgoing_;
  }
  if (out_cb) out_cb(ev);
  return true;
}

bool InputProcessor::OnHostScroll(double dv, double dh, bool is_precise, int32_t phase,
                                  bool has_momentum, int64_t now_ms, uint32_t echo_tag) {
  if (echo_tag == kAntiEchoTag) return false;
  if (!IsFiniteValue(dv) || !IsFiniteValue(dh)) return false;

  std::optional<common::InputDeviceEvent> to_emit;
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hmd_control_active_ || peer_disconnecting_) return false;
    out_cb = on_outgoing_;

    if (!is_precise) {
      pending_wheel_dv_ += dv;
      pending_wheel_dh_ += dh;
      if (last_wheel_flush_ms_ == 0 || (now_ms - last_wheel_flush_ms_) >= kWheelCoalesceMs) {
        common::InputDeviceEvent ev{};
        ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
        ev.keycode = kOutgoingMouseWheelCode;
        ev.SetDown(true);
        ev.rel_x = static_cast<float>(pending_wheel_dv_);
        ev.rel_y = static_cast<float>(pending_wheel_dh_);
        ev.rel_z = 0.0F;
        pending_wheel_dv_ = 0.0;
        pending_wheel_dh_ = 0.0;
        last_wheel_flush_ms_ = now_ms;
        to_emit = ev;
      }
    } else {
      // Precise touchpad streaming with 350 ms stop debounce (WP-7 §6.3).
      if (phase == kTouchpadPhaseCancelled || has_momentum) {
        touchpad_stop_timer_armed_ = false;
        if (touchpad_scrolling_) {
          touchpad_scrolling_ = false;
          common::InputDeviceEvent stop_ev{};
          stop_ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
          stop_ev.keycode = kOutgoingTouchpadCode;
          stop_ev.SetDown(false);
          stop_ev.rel_z = 1.0F;
          to_emit = stop_ev;
        }
      } else if (phase == kTouchpadPhaseEnded) {
        touchpad_stop_timer_armed_ = true;
        touchpad_stop_deadline_ms_ = now_ms + kTouchpadStopDebounceMs;
      } else {
        touchpad_stop_timer_armed_ = false;
        touchpad_scrolling_ = true;
        common::InputDeviceEvent ev{};
        ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
        ev.keycode = kOutgoingTouchpadCode;
        ev.SetDown(true);
        ev.rel_x = static_cast<float>(dv);
        ev.rel_y = static_cast<float>(dh);
        ev.rel_z = 1.0F;
        to_emit = ev;
      }
    }
  }
  if (to_emit.has_value() && out_cb) out_cb(*to_emit);
  return true;
}

bool InputProcessor::OnHostKey(uint16_t evdev_code, bool down, uint32_t echo_tag) {
  if (echo_tag == kAntiEchoTag) return false;

  ShortcutCallback shortcut_cb;
  OutgoingEventCallback out_cb;
  std::optional<common::InputDeviceEvent> to_emit;
  bool swallow = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Track host physical modifiers for global shortcut detection (Ctrl+Super+K).
    if (evdev_code == kEvdevKeyLeftCtrl) host_ctrl_left_down_ = down;
    if (evdev_code == kEvdevKeyRightCtrl) host_ctrl_right_down_ = down;
    if (evdev_code == kEvdevKeyLeftMeta) host_meta_left_down_ = down;
    if (evdev_code == kEvdevKeyRightMeta) host_meta_right_down_ = down;

    const bool ctrl_down = host_ctrl_left_down_ || host_ctrl_right_down_;
    const bool meta_down = host_meta_left_down_ || host_meta_right_down_;
    if (down && evdev_code == kEvdevKeyK && ctrl_down && meta_down) {
      shortcut_cb = on_shortcut_;
    }

    if (!hmd_control_active_ || peer_disconnecting_) {
      if (evdev_code < local_keys_down_.size()) {
        local_keys_down_[evdev_code] = down;
      }
      swallow = false;
    } else if (!keyboard_forward_enabled_) {
      // KBD_FIX: when kbd_forward==0, release previously-forwarded key-up to HMD while passing
      // through to host OS.
      if (!down && evdev_code < forwarded_keys_down_.size() && forwarded_keys_down_[evdev_code]) {
        forwarded_keys_down_[evdev_code] = false;
        common::InputDeviceEvent ev{};
        ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
        ev.keycode = static_cast<int32_t>(evdev_code);
        ev.SetDown(false);
        NormalizeOutgoingKeyboardEvent(ev);
        to_emit = ev;
        out_cb = on_outgoing_;
      }
      swallow = false;
    } else {
      // KBD_FIX: when kbd_forward==1, allow local_keys_down key-up through to host OS.
      if (!down && evdev_code < local_keys_down_.size() && local_keys_down_[evdev_code]) {
        local_keys_down_[evdev_code] = false;
        swallow = false;
      } else {
        if (evdev_code < forwarded_keys_down_.size()) {
          forwarded_keys_down_[evdev_code] = down;
        }
        common::InputDeviceEvent ev{};
        ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
        ev.keycode = static_cast<int32_t>(evdev_code);
        ev.SetDown(down);
        NormalizeOutgoingKeyboardEvent(ev);
        to_emit = ev;
        out_cb = on_outgoing_;
        swallow = true;
      }
    }
  }

  if (shortcut_cb) shortcut_cb("Control+Command+K");
  if (to_emit.has_value() && out_cb) out_cb(*to_emit);
  return swallow;
}

void InputProcessor::TickOutgoingTimers(int64_t now_ms) {
  std::vector<common::InputDeviceEvent> to_emit;
  OutgoingEventCallback out_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hmd_control_active_ || peer_disconnecting_) return;
    out_cb = on_outgoing_;

    if ((pending_dx_ != 0.0 || pending_dy_ != 0.0) &&
        (now_ms - last_mouse_flush_ms_) > kMouseDeltaCoalesceMs) {
      common::InputDeviceEvent ev{};
      ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      ev.keycode = kOutgoingMouseMoveCode;
      ev.SetDown(true);
      ev.rel_x = static_cast<float>(pending_dx_);
      ev.rel_y = static_cast<float>(pending_dy_);
      ev.abs_x = static_cast<float>(last_abs_x_);
      ev.abs_y = static_cast<float>(last_abs_y_);
      pending_dx_ = 0.0;
      pending_dy_ = 0.0;
      last_mouse_flush_ms_ = now_ms;
      to_emit.push_back(ev);
    }

    if ((pending_wheel_dv_ != 0.0 || pending_wheel_dh_ != 0.0) &&
        (now_ms - last_wheel_flush_ms_) >= kWheelCoalesceMs) {
      common::InputDeviceEvent ev{};
      ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
      ev.keycode = kOutgoingMouseWheelCode;
      ev.SetDown(true);
      ev.rel_x = static_cast<float>(pending_wheel_dv_);
      ev.rel_y = static_cast<float>(pending_wheel_dh_);
      ev.rel_z = 0.0F;
      pending_wheel_dv_ = 0.0;
      pending_wheel_dh_ = 0.0;
      last_wheel_flush_ms_ = now_ms;
      to_emit.push_back(ev);
    }

    if (touchpad_stop_timer_armed_ && now_ms >= touchpad_stop_deadline_ms_) {
      touchpad_stop_timer_armed_ = false;
      if (touchpad_scrolling_) {
        touchpad_scrolling_ = false;
        common::InputDeviceEvent stop_ev{};
        stop_ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
        stop_ev.keycode = kOutgoingTouchpadCode;
        stop_ev.SetDown(false);
        stop_ev.rel_z = 1.0F;
        to_emit.push_back(stop_ev);
      }
    }
  }
  if (out_cb) {
    for (const auto& ev : to_emit) out_cb(ev);
  }
}

bool InputProcessor::IsHmdControlActive() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return hmd_control_active_;
}

bool InputProcessor::IsInDisplayRegion() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return in_display_region_;
}

bool InputProcessor::IsCursorVisible() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return cursor_visible_;
}

MouseCursorStyle InputProcessor::LastCursorStyle() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return last_cursor_style_;
}

}  // namespace openpico::capture
