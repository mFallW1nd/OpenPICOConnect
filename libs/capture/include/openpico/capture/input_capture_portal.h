#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "openpico/capture/input_backend.h"
#include "openpico/common/models.h"

namespace openpico::capture {

// XDG Desktop Portal InputCapture capability bitmask values.
inline constexpr uint32_t kInputCaptureCapKeyboard = 1u;
inline constexpr uint32_t kInputCaptureCapPointer = 2u;
inline constexpr uint32_t kInputCaptureCapTouchscreen = 4u;
inline constexpr uint32_t kInputCaptureCapKeyboardPointer =
    kInputCaptureCapKeyboard | kInputCaptureCapPointer;

// Monitor zone rectangle reported by org.freedesktop.portal.InputCapture GetZones.
struct InputCaptureZone {
  uint32_t width = 0;
  uint32_t height = 0;
  int32_t x = 0;
  int32_t y = 0;

  friend bool operator==(const InputCaptureZone&, const InputCaptureZone&) noexcept = default;
};

// Parsed GetZones response payload (zones array + opaque zone_set generation ID).
struct InputCaptureZoneSet {
  uint32_t zone_set = 0;
  std::vector<InputCaptureZone> zones;

  friend bool operator==(const InputCaptureZoneSet&, const InputCaptureZoneSet&) noexcept = default;
};

// Screen edge along which sliding the physical mouse enters HMD PCH control.
enum class EdgePreference : uint32_t {
  kRight = 0,
  kLeft = 1,
  kTop = 2,
  kBottom = 3,
  kAll = 4,
};

// Axis-aligned inclusive pointer barrier passed to SetPointerBarriers.
// Per xdg-desktop-portal InputCapture: horizontal barriers have y1 == y2 and span [x1..x2]
// inclusively along the top pixel edge; vertical barriers have x1 == x2 and span [y1..y2]
// inclusively along the left pixel edge.
struct PointerBarrier {
  uint32_t barrier_id = 0;
  int32_t x1 = 0;
  int32_t y1 = 0;
  int32_t x2 = 0;
  int32_t y2 = 0;

  friend bool operator==(const PointerBarrier&, const PointerBarrier&) noexcept = default;
};

// Normalized captured PC -> HMD input event emitted from libei receiver events.
enum class CapturedInputKind : uint32_t {
  kPointerMotion = 0,
  kPointerButton = 1,
  kScrollDelta = 2,
  kScrollDiscrete = 3,
  kScrollStop = 4,
  kKeyboardKey = 5,
  kResetKeyboard = 6,
};

struct CapturedInputEvent {
  CapturedInputKind kind = CapturedInputKind::kPointerMotion;
  double dx = 0.0;
  double dy = 0.0;
  double abs_x = 0.0;
  double abs_y = 0.0;
  uint32_t code = 0;  // evdev BTN_* for pointer buttons, evdev KEY_* for keyboard
  bool down = false;

  friend bool operator==(const CapturedInputEvent&, const CapturedInputEvent&) noexcept = default;
};

// Parses an edge name ("right", "left", "top", "bottom", "all"); defaults to kRight.
[[nodiscard]] EdgePreference ParseEdgePreference(std::string_view value) noexcept;

// Computes exact outer-edge pointer barriers for the requested screen edge(s), excluding
// internal shared edges between adjacent monitors.
[[nodiscard]] std::vector<PointerBarrier> ComputeEdgePointerBarriers(
    std::span<const InputCaptureZone> zones,
    EdgePreference edge_preference = EdgePreference::kRight);

// Validates that a barrier has a non-zero ID and is strictly horizontal or vertical.
[[nodiscard]] bool IsValidPointerBarrier(const PointerBarrier& barrier) noexcept;

// Maps Linux evdev BTN_LEFT..BTN_EXTRA to PICO mouse button mask (1, 2, 4, 8, 16; 0 if unknown).
[[nodiscard]] uint32_t EvdevButtonToPicoButtonMask(uint32_t evdev_button) noexcept;

// Converts a normalized CapturedInputEvent into the wire-compatible common::InputDeviceEvent
// expected by InputProcessor / CoreServiceBridge for outgoing PCH packets.
[[nodiscard]] std::optional<common::InputDeviceEvent> ToInputDeviceEvent(
    const CapturedInputEvent& event) noexcept;

// Result of processing a captured host key event through InputCaptureStateMachine.
struct InputCaptureKeyResult {
  bool triggered_escape = false;
  bool triggered_shortcut = false;
  std::string_view shortcut_name;
  std::vector<CapturedInputEvent> events_to_emit;
};

// Pure, unit-testable state machine for InputCapture activation, Ctrl+Alt+Esc escape combo,
// Ctrl+Super+K shortcut, held-key release tracking, and normalized event emission.
class InputCaptureStateMachine {
 public:
  void OnActivated(uint32_t activation_id, double cursor_x, double cursor_y) noexcept;
  [[nodiscard]] std::vector<CapturedInputEvent> OnDeactivated();

  void SetKeyboardForwardEnabled(bool enabled) noexcept { keyboard_forward_enabled_ = enabled; }
  void SetPeerDisconnecting(bool disconnecting) noexcept { peer_disconnecting_ = disconnecting; }

  [[nodiscard]] bool IsCaptured() const noexcept { return captured_active_; }
  [[nodiscard]] uint32_t ActivationId() const noexcept { return activation_id_; }
  [[nodiscard]] double CursorX() const noexcept { return cursor_x_; }
  [[nodiscard]] double CursorY() const noexcept { return cursor_y_; }
  [[nodiscard]] size_t HeldKeyCount() const noexcept;
  [[nodiscard]] size_t HeldButtonCount() const noexcept;

  [[nodiscard]] std::optional<CapturedInputEvent> OnPointerMotion(double dx, double dy) noexcept;
  [[nodiscard]] std::optional<CapturedInputEvent> OnPointerAbsolute(double abs_x,
                                                                    double abs_y) noexcept;
  [[nodiscard]] std::optional<CapturedInputEvent> OnPointerButton(uint32_t evdev_button,
                                                                  bool down) noexcept;
  [[nodiscard]] std::optional<CapturedInputEvent> OnScrollDelta(double dx, double dy) noexcept;
  [[nodiscard]] std::optional<CapturedInputEvent> OnScrollDiscrete(int32_t discrete_dx,
                                                                   int32_t discrete_dy) noexcept;
  [[nodiscard]] std::optional<CapturedInputEvent> OnScrollStop() noexcept;
  [[nodiscard]] InputCaptureKeyResult OnKeyboardKey(uint32_t evdev_key, bool down);
  [[nodiscard]] std::vector<CapturedInputEvent> FlushHeldKeys();
  [[nodiscard]] std::vector<CapturedInputEvent> FlushHeldButtons();
  [[nodiscard]] std::vector<CapturedInputEvent> FlushAllHeld();

 private:
  bool captured_active_ = false;
  uint32_t activation_id_ = 0;
  double cursor_x_ = 0.0;
  double cursor_y_ = 0.0;
  bool has_cursor_pos_ = false;
  bool keyboard_forward_enabled_ = true;
  bool peer_disconnecting_ = false;
  bool lctrl_down_ = false;
  bool rctrl_down_ = false;
  bool lalt_down_ = false;
  bool ralt_down_ = false;
  bool lmeta_down_ = false;
  bool rmeta_down_ = false;
  std::array<bool, 768> forwarded_keys_down_{};
  std::array<bool, 5> forwarded_buttons_down_{};
};

// Native Wayland reverse PC -> HMD edge-crossing input capture backend using
// org.freedesktop.portal.InputCapture (v1/v2) + libei-1.0 receiver.
class InputCapturePortalBackend {
 public:
  explicit InputCapturePortalBackend(EdgePreference edge_preference = EdgePreference::kRight);
  ~InputCapturePortalBackend();

  InputCapturePortalBackend(const InputCapturePortalBackend&) = delete;
  InputCapturePortalBackend& operator=(const InputCapturePortalBackend&) = delete;

  [[nodiscard]] static bool IsCompiledWithSupport() noexcept;

  [[nodiscard]] bool Start(IInputBackend::CapturedEventCallback on_event,
                           IInputBackend::ShortcutCallback on_shortcut);
  void Stop();

  void SetKeyboardForwardEnabled(bool enabled);
  void SetPeerDisconnecting(bool disconnecting);
  void SetEdgePreference(EdgePreference edge_preference);

  [[nodiscard]] bool IsRunning() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

namespace detail {

// Validates raw (width, height, x, y) zone tuples into an InputCaptureZoneSet.
[[nodiscard]] bool ParseInputCaptureZoneTuples(const std::vector<std::array<int64_t, 4>>& raw,
                                               uint32_t zone_set, InputCaptureZoneSet* out);

// Round-trips InputCapture zones & barriers through real GVariant serialization/parsing when
// built with GIO (returns false if GIO is disabled).
[[nodiscard]] bool RoundTripInputCaptureGVariantForTest(const InputCaptureZoneSet& in_zones,
                                                        const std::vector<PointerBarrier>& in_bars,
                                                        InputCaptureZoneSet* out_zones,
                                                        std::vector<PointerBarrier>* out_bars);

}  // namespace detail

}  // namespace openpico::capture
