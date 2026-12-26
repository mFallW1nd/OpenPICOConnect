#include "openpico/capture/input_backend.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/wayland_display_probe.h"
#include "openpico/common/error_codes.h"

#if defined(OPENPICO_HAS_LIBEVDEV)
#include <libevdev/libevdev-uinput.h>
#include <libevdev/libevdev.h>
#include <linux/input-event-codes.h>
#endif

namespace openpico::capture {
namespace {

#if defined(OPENPICO_HAS_LIBEVDEV)

constexpr int32_t kUinputAbsMax = 65535;
constexpr int32_t kHiResUnitsPerDetent = 120;
// Normalized InjectScroll contract: !is_precise passes wheel detents directly (1.0 = 1 detent =
// 120 Linux REL_WHEEL_HI_RES units); is_precise passes continuous trackpad pixel deltas.
constexpr double kDiscreteToHiResScale = static_cast<double>(kHiResUnitsPerDetent);
constexpr double kPreciseToHiResScale = 6.0;

uint32_t MaskToEvdevBtn(uint32_t mask) noexcept {
  switch (mask) {
    case 1u:
      return BTN_LEFT;
    case 2u:
      return BTN_RIGHT;
    case 4u:
      return BTN_MIDDLE;
    case 8u:
      return BTN_SIDE;
    case 16u:
      return BTN_EXTRA;
    default:
      return BTN_LEFT;
  }
}

bool IsValidKeyboardEvdevCode(uint16_t code) noexcept {
  return (code >= 1u && code <= 248u) || code == KEY_FN;
}

class UinputInputBackend final : public IInputBackend {
 public:
  UinputInputBackend() = default;
  ~UinputInputBackend() override { Shutdown(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "uinput"; }

  common::Result Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (kbd_uinput_ != nullptr && ptr_uinput_ != nullptr) return common::Result::Ok();

    // 1. Dedicated virtual keyboard device (udev ID_INPUT_KEYBOARD=1, libinput KEYBOARD).
    kbd_dev_ = libevdev_new();
    if (kbd_dev_ == nullptr) return common::errors::engine::kMemoryError;
    libevdev_set_name(kbd_dev_, "OpenPICOConnect Virtual Keyboard");
    libevdev_set_id_bustype(kbd_dev_, BUS_USB);
    libevdev_set_id_vendor(kbd_dev_, static_cast<int>(kAntiEchoTag));
    libevdev_set_id_product(kbd_dev_, 0x5723);
    libevdev_set_id_version(kbd_dev_, 1);

    libevdev_enable_event_type(kbd_dev_, EV_KEY);
    for (unsigned int code = 1; code <= 248; ++code) {
      libevdev_enable_event_code(kbd_dev_, EV_KEY, code, nullptr);
    }
    libevdev_enable_event_code(kbd_dev_, EV_KEY, KEY_FN, nullptr);

    int err = libevdev_uinput_create_from_device(kbd_dev_, LIBEVDEV_UINPUT_OPEN_MANAGED,
                                                 &kbd_uinput_);
    if (err != 0) {
      OPENPICO_LOG_WARN(
          "UinputInputBackend: failed to create virtual keyboard via /dev/uinput ({}: {}){}", -err,
          std::strerror(-err), detail::FormatUinputFailureHint(-err));
      DestroyDevicesLocked();
      return common::errors::engine::kNotSupported;
    }

    // 2. Dedicated virtual absolute pointer + wheel device (QEMU usb-tablet profile:
    // EV_ABS ABS_X/Y + BTN_LEFT..BTN_EXTRA + REL_WHEEL/HWHEEL/_HI_RES, NO REL_X/Y and NO
    // INPUT_PROP_DIRECT -> udev ID_INPUT_MOUSE=1, libinput POINTER emitting
    // POINTER_MOTION_ABSOLUTE, POINTER_BUTTON, and POINTER_SCROLL_WHEEL on GNOME Mutter).
    ptr_dev_ = libevdev_new();
    if (ptr_dev_ == nullptr) {
      DestroyDevicesLocked();
      return common::errors::engine::kMemoryError;
    }
    libevdev_set_name(ptr_dev_, "OpenPICOConnect Virtual Pointer");
    libevdev_set_id_bustype(ptr_dev_, BUS_USB);
    libevdev_set_id_vendor(ptr_dev_, static_cast<int>(kAntiEchoTag));
    libevdev_set_id_product(ptr_dev_, 0x5724);
    libevdev_set_id_version(ptr_dev_, 1);

    libevdev_enable_event_type(ptr_dev_, EV_KEY);
    libevdev_enable_event_code(ptr_dev_, EV_KEY, BTN_LEFT, nullptr);
    libevdev_enable_event_code(ptr_dev_, EV_KEY, BTN_RIGHT, nullptr);
    libevdev_enable_event_code(ptr_dev_, EV_KEY, BTN_MIDDLE, nullptr);
    libevdev_enable_event_code(ptr_dev_, EV_KEY, BTN_SIDE, nullptr);
    libevdev_enable_event_code(ptr_dev_, EV_KEY, BTN_EXTRA, nullptr);

    libevdev_enable_event_type(ptr_dev_, EV_ABS);
    input_absinfo abs_cfg{};
    abs_cfg.minimum = 0;
    abs_cfg.maximum = kUinputAbsMax;
    libevdev_enable_event_code(ptr_dev_, EV_ABS, ABS_X, &abs_cfg);
    libevdev_enable_event_code(ptr_dev_, EV_ABS, ABS_Y, &abs_cfg);

    libevdev_enable_event_type(ptr_dev_, EV_REL);
    libevdev_enable_event_code(ptr_dev_, EV_REL, REL_WHEEL, nullptr);
    libevdev_enable_event_code(ptr_dev_, EV_REL, REL_HWHEEL, nullptr);
#if defined(REL_WHEEL_HI_RES)
    libevdev_enable_event_code(ptr_dev_, EV_REL, REL_WHEEL_HI_RES, nullptr);
#endif
#if defined(REL_HWHEEL_HI_RES)
    libevdev_enable_event_code(ptr_dev_, EV_REL, REL_HWHEEL_HI_RES, nullptr);
#endif

    err = libevdev_uinput_create_from_device(ptr_dev_, LIBEVDEV_UINPUT_OPEN_MANAGED, &ptr_uinput_);
    if (err != 0) {
      OPENPICO_LOG_WARN(
          "UinputInputBackend: failed to create virtual pointer via /dev/uinput ({}: {}){}", -err,
          std::strerror(-err), detail::FormatUinputFailureHint(-err));
      DestroyDevicesLocked();
      return common::errors::engine::kNotSupported;
    }

    const char* kbd_node = libevdev_uinput_get_devnode(kbd_uinput_);
    const char* ptr_node = libevdev_uinput_get_devnode(ptr_uinput_);
    OPENPICO_LOG_INFO("UinputInputBackend: initialized virtual keyboard={} pointer={}",
                      kbd_node != nullptr ? kbd_node : "uinput-kbd",
                      ptr_node != nullptr ? ptr_node : "uinput-ptr");
    return common::Result::Ok();
  }

  void Shutdown() override {
    StopCapture();
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyDevicesLocked();
  }

  bool InjectPointerAbsolute(double x, double y, double display_w, double display_h,
                             bool /*is_drag*/, double /*rel_dx*/, double /*rel_dy*/,
                             uint32_t /*echo_tag*/) override {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(display_w) ||
        !std::isfinite(display_h) || display_w <= 0.0 || display_h <= 0.0) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ptr_uinput_ == nullptr) return false;
    const double nx = std::clamp(x / display_w, 0.0, 1.0);
    const double ny = std::clamp(y / display_h, 0.0, 1.0);
    const auto ax = static_cast<int>(std::lround(nx * static_cast<double>(kUinputAbsMax)));
    const auto ay = static_cast<int>(std::lround(ny * static_cast<double>(kUinputAbsMax)));
    libevdev_uinput_write_event(ptr_uinput_, EV_ABS, ABS_X, ax);
    libevdev_uinput_write_event(ptr_uinput_, EV_ABS, ABS_Y, ay);
    libevdev_uinput_write_event(ptr_uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t /*click_count*/,
                           uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ptr_uinput_ == nullptr) return false;
    libevdev_uinput_write_event(ptr_uinput_, EV_KEY, MaskToEvdevBtn(button_mask), down ? 1 : 0);
    libevdev_uinput_write_event(ptr_uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool InjectScroll(double dx, double dy, bool is_precise, int32_t phase,
                    uint32_t /*echo_tag*/) override {
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (ptr_uinput_ == nullptr) return false;
    if (phase == 4) {
      scroll_hi_acc_v_ = 0.0;
      scroll_hi_acc_h_ = 0.0;
      detent_rem_v_ = 0;
      detent_rem_h_ = 0;
      return true;
    }

    constexpr int kMaxHiResPerEvent = 64 * kHiResUnitsPerDetent;
    const double scale = is_precise ? kPreciseToHiResScale : kDiscreteToHiResScale;
    const int hi_v =
        detail::ConsumeClampedScrollSteps(&scroll_hi_acc_v_, dy * scale, kMaxHiResPerEvent);
    const int hi_h =
        detail::ConsumeClampedScrollSteps(&scroll_hi_acc_h_, dx * scale, kMaxHiResPerEvent);

    bool wrote = false;
    if (hi_v != 0) {
      detent_rem_v_ += hi_v;
      const int detents_v = detent_rem_v_ / kHiResUnitsPerDetent;
      detent_rem_v_ -= detents_v * kHiResUnitsPerDetent;
#if defined(REL_WHEEL_HI_RES)
      libevdev_uinput_write_event(ptr_uinput_, EV_REL, REL_WHEEL_HI_RES, hi_v);
      wrote = true;
#endif
      if (detents_v != 0) {
        libevdev_uinput_write_event(ptr_uinput_, EV_REL, REL_WHEEL, detents_v);
        wrote = true;
      }
    }
    if (hi_h != 0) {
      detent_rem_h_ += hi_h;
      const int detents_h = detent_rem_h_ / kHiResUnitsPerDetent;
      detent_rem_h_ -= detents_h * kHiResUnitsPerDetent;
#if defined(REL_HWHEEL_HI_RES)
      libevdev_uinput_write_event(ptr_uinput_, EV_REL, REL_HWHEEL_HI_RES, hi_h);
      wrote = true;
#endif
      if (detents_h != 0) {
        libevdev_uinput_write_event(ptr_uinput_, EV_REL, REL_HWHEEL, detents_h);
        wrote = true;
      }
    }
    if (wrote) {
      libevdev_uinput_write_event(ptr_uinput_, EV_SYN, SYN_REPORT, 0);
    }
    return true;
  }

  bool InjectKey(uint16_t evdev_code, bool down, bool is_repeat, uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (kbd_uinput_ == nullptr || !IsValidKeyboardEvdevCode(evdev_code)) return false;
    // Linux Wayland/X11 compositors natively auto-repeat held uinput keys while EV_KEY=1 is down;
    // suppress synthetic software repeats (matching XTestInputBackend) to prevent duplicate keys.
    if (down && is_repeat) return true;
    const int val = down ? 1 : 0;
    libevdev_uinput_write_event(kbd_uinput_, EV_KEY, evdev_code, val);
    libevdev_uinput_write_event(kbd_uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool StartCapture(CapturedEventCallback on_event, ShortcutCallback on_shortcut) override {
    StopCapture();

    const char* wl = std::getenv("WAYLAND_DISPLAY");
    const bool has_wayland = (wl != nullptr && *wl != '\0');
    if (has_wayland && InputCapturePortalBackend::IsCompiledWithSupport()) {
      const char* edge_env = std::getenv("OPENPICO_PCH_EDGE");
      const EdgePreference edge =
          (edge_env != nullptr && *edge_env != '\0') ? ParseEdgePreference(edge_env)
                                                     : EdgePreference::kRight;
      auto portal = std::make_unique<InputCapturePortalBackend>(edge);
      {
        std::lock_guard<std::mutex> lock(mutex_);
        portal->SetKeyboardForwardEnabled(keyboard_forward_);
        portal->SetPeerDisconnecting(peer_disconnecting_);
      }
      if (portal->Start(std::move(on_event), std::move(on_shortcut))) {
        std::lock_guard<std::mutex> lock(mutex_);
        input_capture_ = std::move(portal);
        return true;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (!warned_capture_unsupported_) {
        warned_capture_unsupported_ = true;
        OPENPICO_LOG_WARN(
            "UinputInputBackend: Wayland InputCapture portal unavailable on this compositor; "
            "reverse PC->HMD edge-crossing capture disabled");
      }
      return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!warned_capture_unsupported_) {
      warned_capture_unsupported_ = true;
      // OPENPICO_OPTIONAL_BACKEND: reverse PC->HMD capture requires Wayland InputCapture portal.
      OPENPICO_LOG_WARN(
          "UinputInputBackend: reverse PC->HMD input capture requires Wayland InputCapture "
          "portal + libei");
    }
    return false;
  }

  void StopCapture() override {
    std::unique_ptr<InputCapturePortalBackend> local_capture;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      local_capture = std::move(input_capture_);
    }
    if (local_capture != nullptr) {
      local_capture->Stop();
    }
  }

  void SetKeyboardForwardEnabled(bool enabled) override {
    std::lock_guard<std::mutex> lock(mutex_);
    keyboard_forward_ = enabled;
    if (input_capture_ != nullptr) {
      input_capture_->SetKeyboardForwardEnabled(enabled);
    }
  }

  void SetPeerDisconnecting(bool disconnecting) override {
    std::lock_guard<std::mutex> lock(mutex_);
    peer_disconnecting_ = disconnecting;
    if (input_capture_ != nullptr) {
      input_capture_->SetPeerDisconnecting(disconnecting);
    }
  }

  void SetInDisplayRegion(bool /*in_region*/) override {}
  MouseCursorStyle QueryCursorStyle() override { return MouseCursorStyle::kUnknown; }

 private:
  void DestroyDevicesLocked() {
    if (ptr_uinput_ != nullptr) {
      libevdev_uinput_destroy(ptr_uinput_);
      ptr_uinput_ = nullptr;
    }
    if (ptr_dev_ != nullptr) {
      libevdev_free(ptr_dev_);
      ptr_dev_ = nullptr;
    }
    if (kbd_uinput_ != nullptr) {
      libevdev_uinput_destroy(kbd_uinput_);
      kbd_uinput_ = nullptr;
    }
    if (kbd_dev_ != nullptr) {
      libevdev_free(kbd_dev_);
      kbd_dev_ = nullptr;
    }
    scroll_hi_acc_v_ = 0.0;
    scroll_hi_acc_h_ = 0.0;
    detent_rem_v_ = 0;
    detent_rem_h_ = 0;
  }

  mutable std::mutex mutex_;
  libevdev* kbd_dev_ = nullptr;
  libevdev_uinput* kbd_uinput_ = nullptr;
  libevdev* ptr_dev_ = nullptr;
  libevdev_uinput* ptr_uinput_ = nullptr;
  double scroll_hi_acc_v_ = 0.0;
  double scroll_hi_acc_h_ = 0.0;
  int detent_rem_v_ = 0;
  int detent_rem_h_ = 0;
  std::unique_ptr<InputCapturePortalBackend> input_capture_;
  bool keyboard_forward_ = true;
  bool peer_disconnecting_ = false;
  bool warned_capture_unsupported_ = false;
};

#endif

}  // namespace

std::unique_ptr<IInputBackend> CreateUinputInputBackend() {
#if defined(OPENPICO_HAS_LIBEVDEV)
  return std::make_unique<UinputInputBackend>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
