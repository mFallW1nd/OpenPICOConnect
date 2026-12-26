#include "openpico/capture/input_backend.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <utility>

#include "openpico/base/log.h"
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

class UinputInputBackend final : public IInputBackend {
 public:
  UinputInputBackend() = default;
  ~UinputInputBackend() override { Shutdown(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "uinput"; }

  common::Result Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ != nullptr) return common::Result::Ok();

    dev_ = libevdev_new();
    if (dev_ == nullptr) return common::errors::engine::kMemoryError;
    libevdev_set_name(dev_, "OpenPICOConnect Virtual Input");
    libevdev_set_id_vendor(dev_, static_cast<int>(kAntiEchoTag));
    libevdev_set_id_product(dev_, 0x5723);

    // Enable keyboard keys (1..248 + KEY_FN = 464).
    libevdev_enable_event_type(dev_, EV_KEY);
    for (unsigned int code = 1; code <= 248; ++code) {
      libevdev_enable_event_code(dev_, EV_KEY, code, nullptr);
    }
    libevdev_enable_event_code(dev_, EV_KEY, KEY_FN, nullptr);
    libevdev_enable_event_code(dev_, EV_KEY, BTN_LEFT, nullptr);
    libevdev_enable_event_code(dev_, EV_KEY, BTN_RIGHT, nullptr);
    libevdev_enable_event_code(dev_, EV_KEY, BTN_MIDDLE, nullptr);
    libevdev_enable_event_code(dev_, EV_KEY, BTN_SIDE, nullptr);
    libevdev_enable_event_code(dev_, EV_KEY, BTN_EXTRA, nullptr);

    // Enable relative scroll/drag axes.
    libevdev_enable_event_type(dev_, EV_REL);
    libevdev_enable_event_code(dev_, EV_REL, REL_X, nullptr);
    libevdev_enable_event_code(dev_, EV_REL, REL_Y, nullptr);
    libevdev_enable_event_code(dev_, EV_REL, REL_WHEEL, nullptr);
    libevdev_enable_event_code(dev_, EV_REL, REL_HWHEEL, nullptr);

    // Enable absolute pointer axes [0..65535].
    libevdev_enable_event_type(dev_, EV_ABS);
    input_absinfo abs_cfg{};
    abs_cfg.minimum = 0;
    abs_cfg.maximum = kUinputAbsMax;
    libevdev_enable_event_code(dev_, EV_ABS, ABS_X, &abs_cfg);
    libevdev_enable_event_code(dev_, EV_ABS, ABS_Y, &abs_cfg);

    const int err =
        libevdev_uinput_create_from_device(dev_, LIBEVDEV_UINPUT_OPEN_MANAGED, &uinput_);
    if (err != 0) {
      libevdev_free(dev_);
      dev_ = nullptr;
      uinput_ = nullptr;
      return common::errors::engine::kNotSupported;
    }
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ != nullptr) {
      libevdev_uinput_destroy(uinput_);
      uinput_ = nullptr;
    }
    if (dev_ != nullptr) {
      libevdev_free(dev_);
      dev_ = nullptr;
    }
  }

  bool InjectPointerAbsolute(double x, double y, double display_w, double display_h,
                             bool /*is_drag*/, double /*rel_dx*/, double /*rel_dy*/,
                             uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ == nullptr || display_w <= 0.0 || display_h <= 0.0) return false;
    const double nx = std::clamp(x / display_w, 0.0, 1.0);
    const double ny = std::clamp(y / display_h, 0.0, 1.0);
    const auto ax = static_cast<int>(std::lround(nx * static_cast<double>(kUinputAbsMax)));
    const auto ay = static_cast<int>(std::lround(ny * static_cast<double>(kUinputAbsMax)));
    libevdev_uinput_write_event(uinput_, EV_ABS, ABS_X, ax);
    libevdev_uinput_write_event(uinput_, EV_ABS, ABS_Y, ay);
    libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t /*click_count*/,
                           uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ == nullptr) return false;
    libevdev_uinput_write_event(uinput_, EV_KEY, MaskToEvdevBtn(button_mask), down ? 1 : 0);
    libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool InjectScroll(double dx, double dy, bool /*is_precise*/, int32_t /*phase*/,
                    uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ == nullptr) return false;
    const auto iv = static_cast<int>(std::lround(dy));
    const auto ih = static_cast<int>(std::lround(dx));
    if (iv != 0) libevdev_uinput_write_event(uinput_, EV_REL, REL_WHEEL, iv);
    if (ih != 0) libevdev_uinput_write_event(uinput_, EV_REL, REL_HWHEEL, ih);
    libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool InjectKey(uint16_t evdev_code, bool down, bool is_repeat, uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (uinput_ == nullptr || evdev_code == 0) return false;
    const int val = down ? (is_repeat ? 2 : 1) : 0;
    libevdev_uinput_write_event(uinput_, EV_KEY, evdev_code, val);
    libevdev_uinput_write_event(uinput_, EV_SYN, SYN_REPORT, 0);
    return true;
  }

  bool StartCapture(CapturedEventCallback on_event, ShortcutCallback on_shortcut) override {
    std::lock_guard<std::mutex> lock(mutex_);
    on_event_ = std::move(on_event);
    on_shortcut_ = std::move(on_shortcut);
    return true;
  }

  void StopCapture() override {}
  void SetKeyboardForwardEnabled(bool /*enabled*/) override {}
  void SetPeerDisconnecting(bool /*disconnecting*/) override {}
  void SetInDisplayRegion(bool /*in_region*/) override {}
  MouseCursorStyle QueryCursorStyle() override { return MouseCursorStyle::kUnknown; }

 private:
  mutable std::mutex mutex_;
  libevdev* dev_ = nullptr;
  libevdev_uinput* uinput_ = nullptr;
  CapturedEventCallback on_event_;
  ShortcutCallback on_shortcut_;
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
