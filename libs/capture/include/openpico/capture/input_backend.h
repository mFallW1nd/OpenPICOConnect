#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/capture/keymap.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"

namespace openpico::capture {

// Pure abstract Linux input backend (HMD->PC injection + PC->HMD capture + cursor style).
class IInputBackend {
 public:
  using CapturedEventCallback = std::function<void(const common::InputDeviceEvent&)>;
  using ShortcutCallback = std::function<void(std::string_view shortcut)>;

  virtual ~IInputBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  virtual common::Result Initialize() = 0;
  virtual void Shutdown() = 0;

  // HMD -> PC injection (tagged logically with kAntiEchoTag 0x91C0).
  virtual bool InjectPointerAbsolute(double x, double y, double display_w, double display_h,
                                     bool is_drag, double rel_dx, double rel_dy,
                                     uint32_t echo_tag = kAntiEchoTag) = 0;
  virtual bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t click_count,
                                   uint32_t echo_tag = kAntiEchoTag) = 0;
  virtual bool InjectScroll(double dx, double dy, bool is_precise, int32_t phase,
                            uint32_t echo_tag = kAntiEchoTag) = 0;
  virtual bool InjectKey(uint16_t evdev_code, bool down, bool is_repeat,
                         uint32_t echo_tag = kAntiEchoTag) = 0;

  // PC -> HMD capture (EventTap / InputCapture).
  virtual bool StartCapture(CapturedEventCallback on_event, ShortcutCallback on_shortcut) = 0;
  virtual void StopCapture() = 0;
  virtual void SetKeyboardForwardEnabled(bool enabled) = 0;
  virtual void SetPeerDisconnecting(bool disconnecting) = 0;
  virtual void SetInDisplayRegion(bool in_region) = 0;

  // Optional live cursor shape query (used by X11/XFixes; PipeWire supplies SPA_META_Cursor).
  [[nodiscard]] virtual MouseCursorStyle QueryCursorStyle() = 0;
};

// Concrete backend factories (compiled conditionally based on platform deps).
[[nodiscard]] std::unique_ptr<IInputBackend> CreateLibeiInputBackend();
[[nodiscard]] std::unique_ptr<IInputBackend> CreateUinputInputBackend();
[[nodiscard]] std::unique_ptr<IInputBackend> CreateXTestInputBackend();
[[nodiscard]] std::vector<std::string_view> SelectInputBackendOrder(bool has_wayland, bool has_x11,
                                                                    bool has_libei_socket);
[[nodiscard]] std::unique_ptr<IInputBackend> CreateBestInputBackend();

namespace detail {

// Guards against NaN/Inf poisoning and clamps integer scroll step emission to [-max_steps,
// max_steps], returning 0 and resetting non-finite accumulators safely.
[[nodiscard]] int ConsumeClampedScrollSteps(double* accumulator, double delta,
                                            int max_steps) noexcept;

}  // namespace detail

// Logical display rectangle in desktop compositor coordinates for absolute pointer mapping.
struct DisplayGeometry {
  uint64_t display_id = 0;
  double origin_x = 0.0;
  double origin_y = 0.0;
  double width = 1920.0;
  double height = 1080.0;
  bool primary = false;
};

// Deterministic recording backend for unit tests & headless CI.
class MockInputBackend final : public IInputBackend {
 public:
  struct PointerMoveRecord {
    double x = 0.0;
    double y = 0.0;
    double display_w = 0.0;
    double display_h = 0.0;
    bool is_drag = false;
    double rel_dx = 0.0;
    double rel_dy = 0.0;
    uint32_t echo_tag = 0;
  };

  struct ButtonRecord {
    uint32_t button_mask = 0;
    bool down = false;
    uint32_t click_count = 0;
    uint32_t echo_tag = 0;
  };

  struct ScrollRecord {
    double dx = 0.0;
    double dy = 0.0;
    bool is_precise = false;
    int32_t phase = 0;
    uint32_t echo_tag = 0;
  };

  struct KeyRecord {
    uint16_t evdev_code = 0;
    bool down = false;
    bool is_repeat = false;
    uint32_t echo_tag = 0;
  };

  MockInputBackend() = default;
  ~MockInputBackend() override = default;

  [[nodiscard]] std::string_view Name() const noexcept override { return "mock"; }
  common::Result Initialize() override;
  void Shutdown() override;

  bool InjectPointerAbsolute(double x, double y, double display_w, double display_h, bool is_drag,
                             double rel_dx, double rel_dy, uint32_t echo_tag) override;
  bool InjectPointerButton(uint32_t button_mask, bool down, uint32_t click_count,
                           uint32_t echo_tag) override;
  bool InjectScroll(double dx, double dy, bool is_precise, int32_t phase,
                    uint32_t echo_tag) override;
  bool InjectKey(uint16_t evdev_code, bool down, bool is_repeat, uint32_t echo_tag) override;

  bool StartCapture(CapturedEventCallback on_event, ShortcutCallback on_shortcut) override;
  void StopCapture() override;
  void SetKeyboardForwardEnabled(bool enabled) override;
  void SetPeerDisconnecting(bool disconnecting) override;
  void SetInDisplayRegion(bool in_region) override;
  [[nodiscard]] MouseCursorStyle QueryCursorStyle() override;

  // Test helpers.
  void SetCursorStyleForTest(MouseCursorStyle style);
  [[nodiscard]] std::vector<PointerMoveRecord> PointerMoves() const;
  [[nodiscard]] std::vector<ButtonRecord> Buttons() const;
  [[nodiscard]] std::vector<ScrollRecord> Scrolls() const;
  [[nodiscard]] std::vector<KeyRecord> Keys() const;
  [[nodiscard]] bool CaptureActive() const;
  [[nodiscard]] bool KeyboardForwardEnabled() const;
  [[nodiscard]] bool PeerDisconnecting() const;
  [[nodiscard]] bool InDisplayRegion() const;
  void Clear();

 private:
  mutable std::mutex mutex_;
  bool initialized_ = false;
  bool capture_active_ = false;
  bool keyboard_forward_ = true;
  bool peer_disconnecting_ = false;
  bool in_display_region_ = false;
  MouseCursorStyle cursor_style_ = MouseCursorStyle::kArrow;
  CapturedEventCallback on_event_;
  ShortcutCallback on_shortcut_;
  std::vector<PointerMoveRecord> pointer_moves_;
  std::vector<ButtonRecord> buttons_;
  std::vector<ScrollRecord> scrolls_;
  std::vector<KeyRecord> keys_;
};

// Implements all WP-7 §6 behavioral state machines independently of OS backend:
// - Anti-echo tag (0x91C0) filtering
// - Super/Cmd+Q suppression, 500ms/100ms key-hold auto-repeat, modifier & Fn translation
// - 500ms multi-click, drag click-state clear, subpixel drag accumulator, 32.0f discrete scroll
// - Controller joystick arrows/scroll & XR shell region/button handling
// - Outgoing EventTap KBD_FIX stuck-key bitsets, 8ms/>=3px mouse coalescing, 60ms wheel /
//   350ms touchpad debounce, Ctrl+Super+K shortcut, g_6e088 numpad normalization
// - 50ms cursor style polling & 1000ms DetectMouseLost cursor restore
class InputProcessor {
 public:
  static constexpr int64_t kMultiClickWindowMs = 500;
  static constexpr int64_t kKeyHoldInitialDelayMs = 500;
  static constexpr int64_t kKeyHoldRepeatIntervalMs = 100;
  static constexpr int64_t kMouseDeltaCoalesceMs = 8;
  static constexpr double kMouseDeltaCoalesceMinPx = 3.0;
  static constexpr double kMouseDeltaWarnPx = 200.0;
  static constexpr int64_t kWheelCoalesceMs = 60;
  static constexpr int64_t kTouchpadStopDebounceMs = 350;
  static constexpr int64_t kCursorPollIntervalMs = 50;
  static constexpr int64_t kDetectMouseLostMs = 1000;
  static constexpr float kDiscreteScrollScale = 32.0F;
  static constexpr double kControllerScrollDetentScale = 0.25;
  static constexpr float kControllerScrollDeadzone = 0.15F;
  static constexpr float kLeftStickArrowThreshold = 0.8F;
  static constexpr float kLeftStickArrowReleaseThreshold = 0.4F;

  using OutgoingEventCallback = std::function<void(const common::InputDeviceEvent&)>;
  using ShortcutCallback = std::function<void(std::string_view shortcut)>;
  using CursorStyleCallback = std::function<void(MouseCursorStyle style)>;
  using ShowCursorCallback = std::function<void(bool show)>;

  explicit InputProcessor(IInputBackend* backend);
  explicit InputProcessor(std::shared_ptr<IInputBackend> backend);

  void SetCallbacks(OutgoingEventCallback on_outgoing, ShortcutCallback on_shortcut,
                    CursorStyleCallback on_cursor_style, ShowCursorCallback on_show_cursor);
  void SetKeyboardLayout(KeyboardLayoutKind layout) noexcept;
  void SetActiveDisplayGeometry(double origin_x, double origin_y, double width, double height);
  void SetDisplayGeometries(std::vector<DisplayGeometry> geometries);

  // Incoming HMD -> PC dispatchers.
  void ProcessInputDeviceEvent(const common::InputDeviceEvent& event, int64_t now_ms);
  void ProcessMotionEvent(const MotionInputEvent& event, int64_t now_ms);
  void ProcessControllerButtonEvent(const common::ControllerButton& event, int64_t now_ms);
  void ProcessXrShellInputEvent(const XrShellInputEvent& event, int64_t now_ms);

  // Periodic ticks (driven by CaptureClient queue or deterministically in unit tests).
  void TickKeyHoldRepeat(int64_t now_ms);
  void TickCursorPoll(int64_t now_ms, std::optional<MouseCursorStyle> stream_cursor = std::nullopt);
  void TickMouseLostCheck(int64_t now_ms);
  void ResetKeyboard();
  void ReleaseAllRemoteInputs();

  // Outgoing PC -> HMD (EventTap / InputCapture) state machine.
  void ActivateHmdControl(std::span<const uint16_t> currently_held_local_keys = {});
  void DeactivateHmdControl();
  void SetKeyboardForwardEnabled(bool enabled,
                                 std::span<const uint16_t> currently_held_local_keys = {});
  void SetPeerDisconnecting(bool disconnecting);
  void SetInDisplayRegion(bool in_region);

  // Returns true if event was swallowed (forwarded to HMD), false if passed through to host OS.
  bool OnHostMouseDelta(double dx, double dy, double abs_x, double abs_y, int64_t now_ms,
                        uint32_t echo_tag = 0);
  bool OnHostMouseButton(uint32_t button_index, bool down, uint32_t echo_tag = 0);
  bool OnHostScroll(double dv, double dh, bool is_precise, int32_t phase, bool has_momentum,
                    int64_t now_ms, uint32_t echo_tag = 0);
  bool OnHostKey(uint16_t evdev_code, bool down, uint32_t echo_tag = 0);
  void TickOutgoingTimers(int64_t now_ms);

  [[nodiscard]] bool IsHmdControlActive() const noexcept;
  [[nodiscard]] bool IsInDisplayRegion() const noexcept;
  [[nodiscard]] bool IsCursorVisible() const noexcept;
  [[nodiscard]] MouseCursorStyle LastCursorStyle() const noexcept;

 private:
  void ProcessMouseEventLocked(const common::InputDeviceEvent& event, int64_t now_ms);
  void ProcessKeyboardEventLocked(uint16_t evdev_code, bool down, bool is_android, bool is_media,
                                  int32_t raw_android_key, int64_t now_ms);
  void ReleaseAllRemoteInputsLocked();
  void EmitLeftButtonLocked(bool down, int64_t now_ms);
  void FlushMouseDeltaLocked(int64_t now_ms);
  void FlushDiscreteWheelLocked(int64_t now_ms);
  void FlushForwardedKeysToHmdLocked();
  void EmitOutgoingLocked(common::InputDeviceEvent event);

  mutable std::mutex mutex_;
  std::shared_ptr<IInputBackend> owned_backend_;
  IInputBackend* backend_ = nullptr;
  OutgoingEventCallback on_outgoing_;
  ShortcutCallback on_shortcut_;
  CursorStyleCallback on_cursor_style_;
  ShowCursorCallback on_show_cursor_;

  KeyboardLayoutKind layout_ = KeyboardLayoutKind::kDefault;
  double display_origin_x_ = 0.0;
  double display_origin_y_ = 0.0;
  double display_width_ = 1920.0;
  double display_height_ = 1080.0;
  double desktop_origin_x_ = 0.0;
  double desktop_origin_y_ = 0.0;
  double desktop_width_ = 1920.0;
  double desktop_height_ = 1080.0;
  std::vector<DisplayGeometry> display_geometries_;

  // Incoming state.
  bool left_button_down_ = false;
  bool right_button_down_ = false;
  uint32_t remote_other_buttons_down_mask_ = 0;
  bool dragged_since_left_down_ = false;
  uint32_t left_click_count_ = 0;
  int64_t last_left_down_ms_ = 0;
  double last_cursor_x_ = 0.0;
  double last_cursor_y_ = 0.0;
  double drag_frac_x_ = 0.0;
  double drag_frac_y_ = 0.0;
  bool in_display_region_ = false;
  bool cursor_visible_ = false;
  int64_t last_hmd_motion_ms_ = 0;
  MouseCursorStyle last_cursor_style_ = MouseCursorStyle::kUnknown;

  // Incoming HMD -> PC keyboard modifier / Cmd+Q / auto-repeat state (isolated from host).
  std::array<bool, 512> remote_keys_down_{};
  bool synthetic_shift_active_ = false;
  bool remote_meta_left_down_ = false;
  bool remote_meta_right_down_ = false;
  bool remote_ctrl_left_down_ = false;
  bool remote_ctrl_right_down_ = false;
  bool remote_fn_down_ = false;
  bool suppressed_cmd_q_ = false;
  uint16_t held_repeat_key_ = 0;
  int64_t held_repeat_down_ms_ = 0;
  int64_t held_repeat_last_ms_ = 0;

  // Host PC -> HMD physical modifier tracking for global shortcut (Ctrl+Super+K).
  bool host_meta_left_down_ = false;
  bool host_meta_right_down_ = false;
  bool host_ctrl_left_down_ = false;
  bool host_ctrl_right_down_ = false;

  // Controller edge tracking.
  bool ctrl_right_btn_down_ = false;
  bool ctrl_middle_btn_down_ = false;
  int left_stick_x_dir_ = 0;
  int left_stick_y_dir_ = 0;

  // Outgoing EventTap / KBD_FIX state.
  bool hmd_control_active_ = false;
  bool keyboard_forward_enabled_ = true;
  bool peer_disconnecting_ = false;
  std::array<bool, 768> forwarded_keys_down_{};
  std::array<bool, 768> local_keys_down_{};

  // Outgoing mouse & scroll coalescing.
  double pending_dx_ = 0.0;
  double pending_dy_ = 0.0;
  double last_abs_x_ = 0.0;
  double last_abs_y_ = 0.0;
  int64_t last_mouse_flush_ms_ = 0;

  double pending_wheel_dv_ = 0.0;
  double pending_wheel_dh_ = 0.0;
  int64_t last_wheel_flush_ms_ = 0;

  bool touchpad_scrolling_ = false;
  bool touchpad_stop_timer_armed_ = false;
  int64_t touchpad_stop_deadline_ms_ = 0;
};

}  // namespace openpico::capture
