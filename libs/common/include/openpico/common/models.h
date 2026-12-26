#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/edge_compression.h"
#include "openpico/common/enums.h"

namespace openpico::common {

// -----------------------------------------------------------------------------
// Geometry & Math Primitives (WP-1 §4.3)
// -----------------------------------------------------------------------------

struct Vector {
  float x = 0.0F;
  float y = 0.0F;
  float z = 0.0F;

  friend bool operator==(const Vector&, const Vector&) noexcept = default;
};

struct Quaternion {
  float x = 0.0F;
  float y = 0.0F;
  float z = 0.0F;
  float w = 0.0F;

  friend bool operator==(const Quaternion&, const Quaternion&) noexcept = default;
};

struct Pose {
  Quaternion orientation{};
  Vector position{};

  friend bool operator==(const Pose&, const Pose&) noexcept = default;
};

struct MotionParam {
  Vector velocity{};
  Vector acceleration{};

  friend bool operator==(const MotionParam&, const MotionParam&) noexcept = default;
};

struct Bounds {
  float u_min = 0.0F;
  float u_max = 0.0F;
  float v_min = 0.0F;
  float v_max = 0.0F;

  friend bool operator==(const Bounds&, const Bounds&) noexcept = default;
};

struct Color {
  float r = 0.0F;
  float g = 0.0F;
  float b = 0.0F;
  float a = 0.0F;

  friend bool operator==(const Color&, const Color&) noexcept = default;
};

// -----------------------------------------------------------------------------
// Media & Session Configuration Models (WP-1 §4.1 — exact non-zero defaults!)
// -----------------------------------------------------------------------------

inline constexpr size_t kMaxStreamIdBytes = 31;       // upstream strnlen < 0x20
inline constexpr size_t kMaxSessionTextBytes = 1023;  // upstream strnlen <= 0x3ff

struct NetworkAddress {
  std::string ip;
  uint16_t port = 0;

  friend bool operator==(const NetworkAddress&, const NetworkAddress&) noexcept = default;
};

struct AudioCodecConfig {
  AudioCodecType codec_type = AudioCodecType::kUndefined;
  uint32_t channels = 0;
  uint32_t sample_depth = 0;
  uint32_t sample_rate = 0;

  friend bool operator==(const AudioCodecConfig&, const AudioCodecConfig&) noexcept = default;
};

struct VideoCodecConfig {
  VideoCodecType codec_type = VideoCodecType::kUndefined;
  VideoCodecMode codec_mode = VideoCodecMode::kDefault;
  VideoBitDepth bit_depth = VideoBitDepth::k8Bit;
  int32_t width = 0;
  int32_t height = 0;
  int32_t bitrate_kbps = 0;
  int32_t fps = 0;
  int32_t color_format = 0;
  // Non-zero upstream default: 2 (CBR) verified at libps_common 0x13204 / 0x08098.
  VideoCodecBitRateMode bitrate_mode = VideoCodecBitRateMode::kCbr;
  bool slice_enabled = false;
  uint32_t gop = 0;

  friend bool operator==(const VideoCodecConfig&, const VideoCodecConfig&) noexcept = default;
};

struct ConnectionConfig {
  ConnectionType connection_type = ConnectionType::kUndefined;
  NetworkAddress addr{};
  Direction direction = Direction::kUndefined;
  // Non-zero upstream default: 2 verified at libps_common 0x05b90.
  ConnectionRole role = ConnectionRole::kClient;
  uint32_t channel = 0;

  friend bool operator==(const ConnectionConfig&, const ConnectionConfig&) noexcept = default;
};

struct RtpParam {
  // Non-zero upstream default: 0xFF verified at libps_common 0x05134 / 0x08098.
  uint8_t payload_type = 0xFFu;
  uint32_t ssrc = 0;

  friend bool operator==(const RtpParam&, const RtpParam&) noexcept = default;
};

struct PackageConfig {
  PackageType package_type = PackageType::kUndefined;
  RtpParam rtp_param{};

  friend bool operator==(const PackageConfig&, const PackageConfig&) noexcept = default;
};

struct AudioStream {
  std::string stream_id;
  AudioCodecConfig audio_codec_config{};
  ConnectionConfig connection_config{};
  PackageConfig package_config{};

  [[nodiscard]] bool SetStreamId(std::string_view id) {
    if (id.empty() || id.size() > kMaxStreamIdBytes) return false;
    stream_id.assign(id);
    return true;
  }

  friend bool operator==(const AudioStream&, const AudioStream&) noexcept = default;
};

struct VideoStream {
  std::string stream_id;
  std::string description;
  VideoCodecConfig video_codec_config{};
  ConnectionConfig connection_config{};
  PackageConfig package_config{};
  // Non-zero upstream default: 0xFFFFFFFF verified at libps_common 0x08098.
  uint32_t graphics_binding = 0xFFFFFFFFu;
  int32_t render_width = 0;
  int32_t render_height = 0;
  int32_t effective_width = 0;
  int32_t effective_height = 0;
  bool alpha_extension = false;

  [[nodiscard]] bool SetStreamId(std::string_view id) {
    if (id.empty() || id.size() > kMaxStreamIdBytes) return false;
    stream_id.assign(id);
    return true;
  }

  friend bool operator==(const VideoStream&, const VideoStream&) noexcept = default;
};

struct EventStreamConfig {
  std::string stream_id;
  ConnectionConfig connection_config{};

  friend bool operator==(const EventStreamConfig&, const EventStreamConfig&) noexcept = default;
};

struct UdpProbeParam {
  uint32_t port = 0;
  uint64_t nonce = 0;
  uint32_t version = 0;

  friend bool operator==(const UdpProbeParam&, const UdpProbeParam&) noexcept = default;
};

struct StreamParam {
  std::vector<VideoStream> video_streams;
  std::vector<AudioStream> audio_streams;
  EdgeCompressionConfig edge_compression{};

  friend bool operator==(const StreamParam&, const StreamParam&) noexcept = default;
};

struct SessionParam {
  std::string session_id;
  std::string description;
  ConnectionType connection_type = ConnectionType::kUndefined;
  std::vector<AudioStream> audio_streams;
  std::vector<VideoStream> video_streams;
  std::vector<EventStreamConfig> event_streams;
  UdpProbeParam udp_probe{};
  bool has_udp_probe = false;

  [[nodiscard]] bool SetSessionId(std::string_view id) {
    if (id.size() > kMaxSessionTextBytes) return false;
    session_id.assign(id);
    return true;
  }

  [[nodiscard]] bool SetDescription(std::string_view desc) {
    if (desc.size() > kMaxSessionTextBytes) return false;
    description.assign(desc);
    return true;
  }

  friend bool operator==(const SessionParam&, const SessionParam&) noexcept = default;
};

struct DriverMediaConfig {
  int32_t render_width = 0;
  int32_t render_height = 0;
  int32_t frame_rate = 0;

  friend bool operator==(const DriverMediaConfig&, const DriverMediaConfig&) noexcept = default;
};

struct EventRecord {
  std::string event_type;
  std::string contents;

  friend bool operator==(const EventRecord&, const EventRecord&) noexcept = default;
};

// -----------------------------------------------------------------------------
// Device, Tracking, Input & Telemetry Models (WP-1 §4.3)
// -----------------------------------------------------------------------------

struct DevicePose {
  DeviceType device_type = DeviceType::kUndefined;
  SideType side_type = SideType::kUndefined;
  bool active = false;
  int64_t timestamp_ns = 0;
  Vector position{};
  Quaternion rotation{};
  MotionParam linear{};
  MotionParam angular{};
  uint64_t location_flags = 0;

  friend bool operator==(const DevicePose&, const DevicePose&) noexcept = default;
};

struct DeviceFovInfo {
  SideType side_type = SideType::kUndefined;
  float left = 0.0F;
  float right = 0.0F;
  float up = 0.0F;
  float down = 0.0F;

  friend bool operator==(const DeviceFovInfo&, const DeviceFovInfo&) noexcept = default;
};

struct DeviceBattery {
  bool active = false;
  uint8_t battery_percent = 0;
  DeviceType device_type = DeviceType::kUndefined;
  SideType side_type = SideType::kUndefined;

  friend bool operator==(const DeviceBattery&, const DeviceBattery&) noexcept = default;
};

struct ControllerButton {
  int64_t timestamp_ms = 0;
  SideType side_type = SideType::kUndefined;
  bool active = false;
  uint32_t state = 0;
  float joystick_x = 0.0F;
  float joystick_y = 0.0F;
  float trigger_value = 0.0F;
  float grip_value = 0.0F;

  // Exact upstream semantics (libps_common 0x04824).
  [[nodiscard]] bool IsIdle() const noexcept {
    return !active || (state == 0u && joystick_x == 0.0F && joystick_y == 0.0F &&
                       trigger_value == 0.0F && grip_value == 0.0F);
  }

  friend bool operator==(const ControllerButton&, const ControllerButton&) noexcept = default;
};

struct ControllerState {
  SideType side_type = SideType::kUndefined;
  bool active = false;
  uint8_t battery_percent = 0;

  friend bool operator==(const ControllerState&, const ControllerState&) noexcept = default;
};

struct ControllerVibration {
  SideType side_type = SideType::kUndefined;
  float amplitude = 0.0F;
  float duration = 0.0F;
  float frequency = 0.0F;

  friend bool operator==(const ControllerVibration&, const ControllerVibration&) noexcept = default;
};

struct HmdState {
  uint8_t battery_percent = 0;

  friend bool operator==(const HmdState&, const HmdState&) noexcept = default;
};

struct HmdStatisticsData {
  uint64_t timestamp_ms = 0;
  std::array<uint64_t, 2> average_transfer_time{};
  std::array<uint64_t, 2> average_decode_time{};
  std::array<float, 2> packet_loss{};

  friend bool operator==(const HmdStatisticsData&, const HmdStatisticsData&) noexcept = default;
};

// Byte-exact 36-byte InputDeviceEvent layout verified in WP-1 §4.3 & WP-7 §6.
struct InputDeviceEvent {
  int32_t type = static_cast<int32_t>(InputDeviceType::kNone);
  int32_t keycode = 0;
  uint8_t down = 0;
  uint8_t reserved[3] = {0, 0, 0};
  float rel_x = 0.0F;
  float rel_y = 0.0F;
  float rel_z = 0.0F;
  float abs_x = 0.0F;
  float abs_y = 0.0F;
  float abs_z = 0.0F;

  [[nodiscard]] InputDeviceType DeviceTypeEnum() const noexcept {
    return static_cast<InputDeviceType>(type);
  }
  void SetDeviceTypeEnum(InputDeviceType t) noexcept { type = static_cast<int32_t>(t); }

  [[nodiscard]] bool IsDown() const noexcept { return down != 0u; }
  void SetDown(bool is_down) noexcept { down = is_down ? 1u : 0u; }

  friend bool operator==(const InputDeviceEvent&, const InputDeviceEvent&) noexcept = default;
};
static_assert(sizeof(InputDeviceEvent) == 36, "InputDeviceEvent must be exactly 36 bytes");

struct VideoStreamStats {
  uint32_t bitrate_kbps = 0;
  uint32_t frame_rate = 0;
  int64_t encode_time_cost_ns = 0;
  int64_t decode_time_cost_ns = 0;
  int64_t capture_time_cost_ns = 0;
  int64_t gpu_render_cost_ns = 0;
  int64_t total_time_cost_ns = 0;

  friend bool operator==(const VideoStreamStats&, const VideoStreamStats&) noexcept = default;
};

struct ImageProcessingParam {
  float bright = 0.0F;
  float saturation = 0.0F;
  float contrast = 0.0F;
  float gamma = 0.0F;
  float sharpening = 0.0F;
  ColorModeType color_mode = ColorModeType::kDefault;

  friend bool operator==(const ImageProcessingParam&,
                         const ImageProcessingParam&) noexcept = default;
};

struct EyeTrackingData {
  Vector khr_pos{};
  Quaternion khr_rot{};
  std::array<int32_t, 3> pose_status{};
  std::array<Vector, 3> gaze_point{};
  std::array<Vector, 3> gaze_vec{};
  std::array<float, 2> eye_openness{};
  std::array<float, 2> pupil_diameter{};
  std::array<Vector, 2> pos_guide{};
  Vector foveated_gaze_dir{};
  bool khr_available = false;
  bool pico_available = false;
  int64_t timestamp_ns = 0;

  friend bool operator==(const EyeTrackingData&, const EyeTrackingData&) noexcept = default;
};

struct DeviceInfo {
  std::string device_id;
  std::string device_name;
  std::string device_os_type;
  std::string device_version;

  // Masks device_id when device_os_type == "Android" (matching libps_common 0x12200).
  [[nodiscard]] std::string ToString() const;

  friend bool operator==(const DeviceInfo&, const DeviceInfo&) noexcept = default;
};

struct ServiceInfo {
  StreamingServiceType service_type = StreamingServiceType::kMr;
  std::string service_id;
  std::string service_name;
  std::string service_version;

  friend bool operator==(const ServiceInfo&, const ServiceInfo&) noexcept = default;
};

struct ConnectionInfo {
  std::string connection_id;
  ConnectionType type = ConnectionType::kUndefined;
  DeviceInfo device_info{};
  ServiceInfo service_info{};
  bool compatible = false;

  friend bool operator==(const ConnectionInfo&, const ConnectionInfo&) noexcept = default;
};

// -----------------------------------------------------------------------------
// Internal HTTP Request Model (WP-1 §4.4: method 0..5, default timeout 10000 ms)
// -----------------------------------------------------------------------------

inline constexpr uint32_t kDefaultHttpTimeoutMs = 10000;

struct HttpRequest {
  HttpMethod method = HttpMethod::kGet;
  std::string custom_method;
  std::string url;
  std::map<std::string, std::string> headers;
  std::vector<std::byte> body;
  uint32_t timeout_ms = kDefaultHttpTimeoutMs;
  bool follow_redirects = true;

  friend bool operator==(const HttpRequest&, const HttpRequest&) noexcept = default;
};

struct HttpResponse {
  int32_t status_code = 0;
  std::map<std::string, std::string> headers;
  std::vector<std::byte> body;
  std::string error_message;

  [[nodiscard]] bool IsSuccess() const noexcept {
    return status_code >= 200 && status_code < 300 && error_message.empty();
  }
};

}  // namespace openpico::common
