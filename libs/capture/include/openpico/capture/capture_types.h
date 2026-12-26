#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/video_frame.h"

namespace openpico::capture {

inline constexpr uint64_t kInvalidDisplayId = ~uint64_t{0};
inline constexpr uint32_t kMaxVirtualDisplays = 3;
inline constexpr uint32_t kMaxCaptureObjects = 16;
inline constexpr uint32_t kMaxResolutionsPerDisplay = 64;
inline constexpr uint32_t kCaptureFrameRingSlots = 7;
inline constexpr int32_t kCaptureFpsHeadroom = 5;
inline constexpr uint32_t kMaxPhysicalDisplayRefreshHz = 90;
inline constexpr uint32_t kVirtualDisplayMaxWidth = 5760;
inline constexpr uint32_t kVirtualDisplayMaxHeight = 3240;
inline constexpr uint32_t kCaptureMaxDimension = 5760;
inline constexpr std::string_view kVirtualDisplayNamePrefix = "PICO Streaming Display ";

// Display object types matching WP-7 §4.6.
enum class DisplayType : int32_t {
  kPhysical = 1,
  kVirtual = 2,
  kPicoPhysical = 4,
};

// Display privacy screen states matching WP-7 §5.3.
enum class PrivacyState : int32_t {
  kOff = 0,
  kBlank = 1,
  kCloseMirror = 2,
};

// Codec enum matching WP-7 §7 / addon_arm64.node CheckIfSupportSuchCodecType.
enum class CodecType : int32_t {
  kAvc = 1,
  kHevc = 2,
  kAv1 = 3,
};

// Cursor style enum matching ps_common::MouseCursorStyle (WP-7 §6.4).
enum class MouseCursorStyle : int32_t {
  kUnknown = 0,
  kArrow = 1,
  kIBeam = 2,
  kCrosshair = 3,
  kPointingHand = 4,
  kResizeHorizontal = 5,
  kResizeVertical = 6,
  kResizeNwSe = 7,
  kResizeNeSw = 8,
  kOpenHand = 9,
  kClosedHand = 10,
  kNotAllowed = 11,
};

[[nodiscard]] constexpr uint64_t MakeCaptureObjectId(uint32_t raw_id, DisplayType type) noexcept {
  return static_cast<uint64_t>(raw_id) | (static_cast<uint64_t>(static_cast<uint32_t>(type)) << 48);
}

[[nodiscard]] constexpr uint32_t ExtractRawDisplayId(uint64_t object_id) noexcept {
  return static_cast<uint32_t>(object_id & 0xFFFFFFFFULL);
}

[[nodiscard]] constexpr DisplayType ExtractDisplayType(uint64_t object_id) noexcept {
  return static_cast<DisplayType>(static_cast<int32_t>((object_id >> 48) & 0xFFFFULL));
}

[[nodiscard]] bool IsPicoVirtualDisplayName(std::string_view name) noexcept;
[[nodiscard]] bool IsPicoPhysicalDisplayName(std::string_view name) noexcept;

struct DisplayModeInfo {
  double width = 0.0;
  double height = 0.0;
  bool preferred = false;
  double scale = 1.0;

  friend bool operator==(const DisplayModeInfo&, const DisplayModeInfo&) noexcept = default;
};

struct DisplayInfo {
  DisplayType type = DisplayType::kPhysical;
  bool primary = false;
  bool dead = false;
  uint64_t id = 0;
  double coord_x = 0.0;
  double coord_y = 0.0;
  uint64_t current_resolution_index = 0;
  std::vector<DisplayModeInfo> supported_resolutions;
  std::string name;
  uint32_t rotate_deg = 0;
  uint32_t refresh_rate = 60;
};

struct CapturedFrame {
  uint64_t object_id = 0;
  int64_t timestamp_ms = 0;
  uint32_t frame_index = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  uint32_t ring_slot = 0;
  uint32_t drm_fourcc = 0;    // e.g., DRM_FORMAT_ARGB8888 (0x34325241) for BGRA8888
  uint64_t drm_modifier = 0;  // 0 = DRM_FORMAT_MOD_LINEAR
  bool is_hdr = false;        // True when captured from a 10-bit HDR PipeWire stream
  common::GraphicsImage image{};
  std::vector<uint8_t> bgra_pixels;  // Populated when borrowed_src_pixels is null (e.g. cursor/X11)
  // Optional non-owning direct pixel source descriptor (valid strictly during FrameCallback).
  // When set (e.g. active Wayland PipeWire frames without OS cursor compositing), bgra_pixels is
  // left empty so bridges convert/resize straight into DesktopFrameIpc SHM in a single pass.
  const uint8_t* borrowed_src_pixels = nullptr;
  uint32_t borrowed_src_width = 0;
  uint32_t borrowed_src_height = 0;
  uint32_t borrowed_src_stride = 0;
  uint32_t borrowed_src_format = 0;  // Castable to PixelFormat32
  std::optional<MouseCursorStyle> cursor_style;
};

// Incoming HMD motion event matching WP-7 §6.2 ProcessMotionEvent.
struct MotionInputEvent {
  uint64_t display_id = 0;
  uint32_t action = 0;   // field_28: 10003 (0x2713) dropped
  uint32_t subtype = 0;  // field_2c: 8 = scroll wheel
  float x_ratio = 0.0F;  // field_30 normalized [0.0, 1.0]
  float y_ratio = 0.0F;  // field_34 normalized [0.0, 1.0]
  float scroll_v = 0.0F; // field_3c vertical scroll delta
  bool left_down = false;
  bool right_down = false;
};

// Incoming XR shell button / region event matching WP-7 §6.2 ProcessXRShellInputEvent.
struct XrShellInputEvent {
  uint32_t event_kind = 0;   // field_8: 99 (0x63) = in_display_region toggle
  uint32_t button_code = 0;  // field_c: 10000/10004 = left click, 10001 = right click
  bool down = false;
  bool in_display_region = false;
};

}  // namespace openpico::capture
