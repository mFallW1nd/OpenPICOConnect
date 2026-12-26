#include "openpico/capture/input_backend.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"

#if defined(OPENPICO_HAS_X11)
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#endif

namespace openpico::capture {
namespace {

#if defined(OPENPICO_HAS_X11)

unsigned int MaskToX11Button(uint32_t mask) noexcept {
  switch (mask) {
    case 1u:
      return 1u;  // Left
    case 2u:
      return 3u;  // Right
    case 4u:
      return 2u;  // Middle
    case 8u:
      return 8u;  // Back / Side
    case 16u:
      return 9u;  // Forward / Extra
    default:
      return 1u;
  }
}

class XTestInputBackend final : public IInputBackend {
 public:
  XTestInputBackend() = default;
  ~XTestInputBackend() override { Shutdown(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "xtest"; }

  common::Result Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ != nullptr) return common::Result::Ok();
    dpy_ = XOpenDisplay(nullptr);
    if (dpy_ == nullptr) return common::errors::engine::kNotSupported;
    int ev = 0;
    int err = 0;
    int maj = 0;
    int min = 0;
    if (XTestQueryExtension(dpy_, &ev, &err, &maj, &min) == 0) {
      XCloseDisplay(dpy_);
      dpy_ = nullptr;
      return common::errors::engine::kNotSupported;
    }
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ != nullptr) {
      XCloseDisplay(dpy_);
      dpy_ = nullptr;
    }
  }

  bool InjectPointerAbsolute(double x, double y, double /*display_w*/, double /*display_h*/,
                             bool /*is_drag*/, double /*rel_dx*/, double /*rel_dy*/,
                             uint32_t /*echo_tag*/) override {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ == nullptr) return false;
    constexpr double kCoordBound = 65536.0;
    const double cx = std::clamp(x, -kCoordBound, kCoordBound);
    const double cy = std::clamp(y, -kCoordBound, kCoordBound);
    XTestFakeMotionEvent(dpy_, -1, static_cast<int>(std::lround(cx)),
                         static_cast<int>(std::lround(cy)), CurrentTime);
    XFlush(dpy_);
    return true;
  }

  bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t /*click_count*/,
                           uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ == nullptr) return false;
    XTestFakeButtonEvent(dpy_, MaskToX11Button(button_mask), down ? True : False, CurrentTime);
    XFlush(dpy_);
    return true;
  }

  bool InjectScroll(double dx, double dy, bool is_precise, int32_t phase,
                    uint32_t /*echo_tag*/) override {
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ == nullptr) return false;
    if (phase == 4) {
      scroll_acc_v_ = 0.0;
      scroll_acc_h_ = 0.0;
      return true;
    }
    constexpr int kMaxXTestScrollSteps = 64;
    const double scale = is_precise ? (1.0 / 20.0) : 1.0;
    const int steps_v =
        detail::ConsumeClampedScrollSteps(&scroll_acc_v_, dy * scale, kMaxXTestScrollSteps);
    const int steps_h =
        detail::ConsumeClampedScrollSteps(&scroll_acc_h_, dx * scale, kMaxXTestScrollSteps);
    const int count_v = steps_v < 0 ? -steps_v : steps_v;
    const int count_h = steps_h < 0 ? -steps_h : steps_h;

    for (int i = 0; i < count_v; ++i) {
      const unsigned int btn = steps_v > 0 ? 4u : 5u;
      XTestFakeButtonEvent(dpy_, btn, True, CurrentTime);
      XTestFakeButtonEvent(dpy_, btn, False, CurrentTime);
    }
    for (int i = 0; i < count_h; ++i) {
      const unsigned int btn = steps_h < 0 ? 6u : 7u;
      XTestFakeButtonEvent(dpy_, btn, True, CurrentTime);
      XTestFakeButtonEvent(dpy_, btn, False, CurrentTime);
    }
    if (steps_v != 0 || steps_h != 0) {
      XFlush(dpy_);
    }
    return true;
  }

  bool InjectKey(uint16_t evdev_code, bool down, bool is_repeat,
                 uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dpy_ == nullptr || evdev_code == 0 || evdev_code > 247u) return false;
    // XKB auto-repeats held keys once KeyPress is injected; suppress synthetic repeats to avoid
    // double-repeating characters on X11.
    if (down && is_repeat) return true;
    // Standard X11 evdev keycode offset is +8.
    const unsigned int x_keycode = static_cast<unsigned int>(evdev_code) + 8u;
    XTestFakeKeyEvent(dpy_, x_keycode, down ? True : False, CurrentTime);
    XFlush(dpy_);
    return true;
  }

  bool StartCapture(CapturedEventCallback /*on_event*/, ShortcutCallback /*on_shortcut*/) override {
    // OPENPICO_OPTIONAL_BACKEND: XTest is injection-only; PC->HMD capture requires XInput2 grab.
    OPENPICO_LOG_WARN(
        "XTestInputBackend: reverse PC->HMD input capture is unsupported on XTest backend");
    return false;
  }

  void StopCapture() override {}
  void SetKeyboardForwardEnabled(bool /*enabled*/) override {}
  void SetPeerDisconnecting(bool /*disconnecting*/) override {}
  void SetInDisplayRegion(bool /*in_region*/) override {}
  MouseCursorStyle QueryCursorStyle() override { return MouseCursorStyle::kArrow; }

 private:
  mutable std::mutex mutex_;
  Display* dpy_ = nullptr;
  double scroll_acc_v_ = 0.0;
  double scroll_acc_h_ = 0.0;
  CapturedEventCallback on_event_;
  ShortcutCallback on_shortcut_;
};

#endif

}  // namespace

namespace detail {

int ConsumeClampedScrollSteps(double* accumulator, double delta, int max_steps) noexcept {
  if (accumulator == nullptr || max_steps <= 0) return 0;
  if (!std::isfinite(*accumulator)) {
    *accumulator = 0.0;
  }
  if (!std::isfinite(delta)) {
    return 0;
  }
  const double limit = static_cast<double>(max_steps);
  const double clamped_delta = std::clamp(delta, -limit, limit);
  const double next = std::clamp(*accumulator + clamped_delta, -limit, limit);
  const int steps = std::clamp(static_cast<int>(std::trunc(next)), -max_steps, max_steps);
  *accumulator = next - static_cast<double>(steps);
  if (!std::isfinite(*accumulator)) {
    *accumulator = 0.0;
  }
  return steps;
}

}  // namespace detail

std::unique_ptr<IInputBackend> CreateXTestInputBackend() {
#if defined(OPENPICO_HAS_X11)
  return std::make_unique<XTestInputBackend>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
