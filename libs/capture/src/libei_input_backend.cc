#include "openpico/capture/input_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/common/error_codes.h"

#if defined(OPENPICO_HAS_LIBEI)
#include <libei.h>
#include <linux/input-event-codes.h>
#include <unistd.h>
#endif

namespace openpico::capture {
namespace {

#if defined(OPENPICO_HAS_LIBEI)

uint32_t MaskToEvdevButton(uint32_t button_mask) noexcept {
  switch (button_mask) {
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

class LibeiInputBackend final : public IInputBackend {
 public:
  LibeiInputBackend() = default;
  ~LibeiInputBackend() override { Shutdown(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "libei"; }

  common::Result Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ei_ctx_ != nullptr) return common::Result::Ok();

    ei_ctx_ = ei_new_sender(this);
    if (ei_ctx_ == nullptr) {
      return common::errors::engine::kNotSupported;
    }
    ei_configure_name(ei_ctx_, "OpenPICOConnect");

    // Attempt direct EIS socket connection (if LIBEI_SOCKET is set by compositor/portal).
    if (ei_setup_backend_socket(ei_ctx_, nullptr) != 0) {
      ei_unref(ei_ctx_);
      ei_ctx_ = nullptr;
      return common::errors::engine::kNotSupported;
    }
    PumpEventsLocked();
    return common::Result::Ok();
  }

  void Shutdown() override {
    StopCapture();
    std::lock_guard<std::mutex> lock(mutex_);
    capture_active_ = false;
    if (pointer_abs_ != nullptr) {
      if (emulating_pointer_abs_) ei_device_stop_emulating(pointer_abs_);
      ei_device_unref(pointer_abs_);
      pointer_abs_ = nullptr;
      emulating_pointer_abs_ = false;
    }
    if (pointer_rel_ != nullptr) {
      if (emulating_pointer_rel_) ei_device_stop_emulating(pointer_rel_);
      ei_device_unref(pointer_rel_);
      pointer_rel_ = nullptr;
      emulating_pointer_rel_ = false;
    }
    if (keyboard_ != nullptr) {
      if (emulating_keyboard_) ei_device_stop_emulating(keyboard_);
      ei_device_unref(keyboard_);
      keyboard_ = nullptr;
      emulating_keyboard_ = false;
    }
    if (ei_ctx_ != nullptr) {
      ei_unref(ei_ctx_);
      ei_ctx_ = nullptr;
    }
  }

  bool InjectPointerAbsolute(double x, double y, double /*display_w*/, double /*display_h*/,
                             bool is_drag, double rel_dx, double rel_dy,
                             uint32_t /*echo_tag*/) override {
    if (!std::isfinite(x) || !std::isfinite(y) ||
        (is_drag && (!std::isfinite(rel_dx) || !std::isfinite(rel_dy)))) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ei_ctx_ == nullptr) return false;
    PumpEventsLocked();
    const auto now_us = static_cast<uint64_t>(base::TimestampUs());
    if (pointer_abs_ != nullptr) {
      if (!emulating_pointer_abs_) {
        ei_device_start_emulating(pointer_abs_, ++emulate_seq_);
        emulating_pointer_abs_ = true;
      }
      ei_device_pointer_motion_absolute(pointer_abs_, x, y);
      ei_device_frame(pointer_abs_, now_us);
      return true;
    }
    if (is_drag && pointer_rel_ != nullptr) {
      if (!emulating_pointer_rel_) {
        ei_device_start_emulating(pointer_rel_, ++emulate_seq_);
        emulating_pointer_rel_ = true;
      }
      ei_device_pointer_motion(pointer_rel_, rel_dx, rel_dy);
      ei_device_frame(pointer_rel_, now_us);
      return true;
    }
    return false;
  }

  bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t /*click_count*/,
                           uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ei_ctx_ == nullptr) return false;
    PumpEventsLocked();
    ei_device* dev = pointer_abs_ != nullptr ? pointer_abs_ : pointer_rel_;
    if (dev == nullptr) return false;
    if (dev == pointer_abs_ && !emulating_pointer_abs_) {
      ei_device_start_emulating(dev, ++emulate_seq_);
      emulating_pointer_abs_ = true;
    } else if (dev == pointer_rel_ && !emulating_pointer_rel_) {
      ei_device_start_emulating(dev, ++emulate_seq_);
      emulating_pointer_rel_ = true;
    }
    ei_device_button_button(dev, MaskToEvdevButton(button_mask), down);
    ei_device_frame(dev, static_cast<uint64_t>(base::TimestampUs()));
    return true;
  }

  bool InjectScroll(double dx, double dy, bool is_precise, int32_t /*phase*/,
                    uint32_t /*echo_tag*/) override {
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (ei_ctx_ == nullptr) return false;
    PumpEventsLocked();
    ei_device* dev = pointer_abs_ != nullptr ? pointer_abs_ : pointer_rel_;
    if (dev == nullptr) return false;
    if (dev == pointer_abs_ && !emulating_pointer_abs_) {
      ei_device_start_emulating(dev, ++emulate_seq_);
      emulating_pointer_abs_ = true;
    } else if (dev == pointer_rel_ && !emulating_pointer_rel_) {
      ei_device_start_emulating(dev, ++emulate_seq_);
      emulating_pointer_rel_ = true;
    }
    constexpr double kScrollClamp = 10000.0;
    const double cdx = std::clamp(dx, -kScrollClamp, kScrollClamp);
    const double cdy = std::clamp(dy, -kScrollClamp, kScrollClamp);
    if (is_precise) {
      ei_device_scroll_delta(dev, cdx, cdy);
    } else {
      ei_device_scroll_discrete(dev, static_cast<int32_t>(std::lround(cdx)),
                                static_cast<int32_t>(std::lround(cdy)));
    }
    ei_device_frame(dev, static_cast<uint64_t>(base::TimestampUs()));
    return true;
  }

  bool InjectKey(uint16_t evdev_code, bool down, bool /*is_repeat*/,
                 uint32_t /*echo_tag*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ei_ctx_ == nullptr) return false;
    PumpEventsLocked();
    if (keyboard_ == nullptr) return false;
    if (!emulating_keyboard_) {
      ei_device_start_emulating(keyboard_, ++emulate_seq_);
      emulating_keyboard_ = true;
    }
    ei_device_keyboard_key(keyboard_, static_cast<uint32_t>(evdev_code), down);
    ei_device_frame(keyboard_, static_cast<uint64_t>(base::TimestampUs()));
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
        capture_active_ = true;
        return true;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (!warned_capture_unsupported_) {
        warned_capture_unsupported_ = true;
        OPENPICO_LOG_WARN(
            "LibeiInputBackend: Wayland InputCapture portal unavailable; reverse PC->HMD "
            "edge-crossing capture disabled");
      }
      return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!warned_capture_unsupported_) {
      warned_capture_unsupported_ = true;
      // OPENPICO_OPTIONAL_BACKEND: ei_new_sender is injection-only; PC->HMD capture needs
      // Wayland InputCapture portal + EIS receiver.
      OPENPICO_LOG_WARN(
          "LibeiInputBackend: reverse PC->HMD input capture requires Wayland InputCapture "
          "portal + EIS receiver");
    }
    return false;
  }

  void StopCapture() override {
    std::unique_ptr<InputCapturePortalBackend> local_capture;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      capture_active_ = false;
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

  void SetInDisplayRegion(bool in_region) override {
    std::lock_guard<std::mutex> lock(mutex_);
    in_display_region_ = in_region;
  }

  MouseCursorStyle QueryCursorStyle() override { return MouseCursorStyle::kUnknown; }

 private:
  void PumpEventsLocked() {
    if (ei_ctx_ == nullptr) return;
    ei_dispatch(ei_ctx_);
    while (ei_event* ev = ei_get_event(ei_ctx_)) {
      const ei_event_type type = ei_event_get_type(ev);
      if (type == EI_EVENT_SEAT_ADDED) {
        ei_seat* seat = ei_event_get_seat(ev);
        ei_seat_bind_capabilities(seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                  EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_BUTTON,
                                  EI_DEVICE_CAP_SCROLL, nullptr);
      } else if (type == EI_EVENT_DEVICE_ADDED) {
        ei_device* dev = ei_event_get_device(ev);
        if (pointer_abs_ == nullptr &&
            ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
          pointer_abs_ = ei_device_ref(dev);
        }
        if (pointer_rel_ == nullptr && ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER)) {
          pointer_rel_ = ei_device_ref(dev);
        }
        if (keyboard_ == nullptr && ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD)) {
          keyboard_ = ei_device_ref(dev);
        }
      } else if (type == EI_EVENT_DEVICE_REMOVED) {
        ei_device* dev = ei_event_get_device(ev);
        if (dev != nullptr) {
          if (dev == pointer_abs_) {
            ei_device_unref(pointer_abs_);
            pointer_abs_ = nullptr;
            emulating_pointer_abs_ = false;
          }
          if (dev == pointer_rel_) {
            ei_device_unref(pointer_rel_);
            pointer_rel_ = nullptr;
            emulating_pointer_rel_ = false;
          }
          if (dev == keyboard_) {
            ei_device_unref(keyboard_);
            keyboard_ = nullptr;
            emulating_keyboard_ = false;
          }
        }
      } else if (type == EI_EVENT_DEVICE_PAUSED) {
        ei_device* dev = ei_event_get_device(ev);
        if (dev != nullptr) {
          if (dev == pointer_abs_) emulating_pointer_abs_ = false;
          if (dev == pointer_rel_) emulating_pointer_rel_ = false;
          if (dev == keyboard_) emulating_keyboard_ = false;
        }
      }
      ei_event_unref(ev);
    }
  }

  mutable std::mutex mutex_;
  ei* ei_ctx_ = nullptr;
  ei_device* pointer_abs_ = nullptr;
  ei_device* pointer_rel_ = nullptr;
  ei_device* keyboard_ = nullptr;
  bool emulating_pointer_abs_ = false;
  bool emulating_pointer_rel_ = false;
  bool emulating_keyboard_ = false;
  uint32_t emulate_seq_ = 0;
  bool capture_active_ = false;
  bool keyboard_forward_ = true;
  bool peer_disconnecting_ = false;
  bool in_display_region_ = false;
  bool warned_capture_unsupported_ = false;
  std::unique_ptr<InputCapturePortalBackend> input_capture_;
  CapturedEventCallback on_event_;
  ShortcutCallback on_shortcut_;
};

#endif

}  // namespace

std::unique_ptr<IInputBackend> CreateLibeiInputBackend() {
#if defined(OPENPICO_HAS_LIBEI)
  return std::make_unique<LibeiInputBackend>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
