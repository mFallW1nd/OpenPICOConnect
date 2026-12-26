#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace openpico::common {

// -----------------------------------------------------------------------------
// 1:1 Identity Enums (numeric values match ps_rpc directly)
// -----------------------------------------------------------------------------

enum class ConnectionType : uint32_t {
  kUndefined = 0,
  kUdp = 1,
  kTcp = 2,
  kUsb = 3,
};

enum class Direction : uint32_t {
  kUndefined = 0,
  kSend = 1,
  kReceive = 2,
  kSendAndReceive = 3,
};

enum class ConnectionRole : uint32_t {
  kUndefined = 0,
  kServer = 1,
  kClient = 2,  // Non-zero default in ConnectionConfig (WP-1 §4.1)
};

enum class PackageType : uint32_t {
  kUndefined = 0,
  kRtp = 1,
  kRaw = 2,
  kDynamic = 3,
  kDynamicExtension = 4,
};

enum class AudioCodecType : uint32_t {
  kUndefined = 0,
  kPcm = 1,
};

enum class VideoCodecType : uint32_t {
  kUndefined = 0,
  kH264 = 1,
  kH265 = 2,
  kAv1 = 3,
};

enum class VideoCodecMode : uint32_t {
  kDefault = 0,
};

enum class VideoBitDepth : uint32_t {
  k8Bit = 0,
  k10Bit = 1,
};

enum class VideoCodecBitRateMode : uint32_t {
  kCq = 0,
  kVbr = 1,
  kCbr = 2,  // Non-zero default in VideoCodecConfig (WP-1 §4.1)
};

enum class VideoFrameType : uint32_t {
  kDelta = 0,
  kKeyFrame = 1,
};

enum class VideoColorStandard : uint32_t {
  kUnspecified = 0,
};

enum class VideoColorTransfer : uint32_t {
  kUnspecified = 0,
};

enum class TextureType : uint32_t {
  kDefault = 0,
};

enum class StreamingServiceType : uint32_t {
  kMr = 0,
  kMrExternal = 1,
};

enum class GraphicsImageType : int32_t {
  kInvalid = -1,
  kUndefined = 0,
  kD3D11Texture = 10001,
  kD3D11SharedHandle = 10002,
  kD3D12Resource = 10003,
  kOpenGLESTexture = 20001,
  kVulkanMemoryFd = 20002,  // Linux DMA-BUF / Vulkan opaque FD
  kCoreVideoPixelBuffer = 30001,
  kIosurfaceId = 30002,
};

enum class InputDeviceType : int32_t {
  kNone = 0,
  kMouse = 1,
  kKeyboardApple = 2,
  kKeyboardWindows = 3,
  kKeyboardUInput = 4,  // Linux evdev / uinput
  kKeyboardAndroid = 5,
};

enum class ColorModeType : uint32_t {
  kDefault = 0,
  kRec2020 = 1,
  kHsv1_4 = 2,
  kNone = 3,
};

enum class AudioOutputType : uint32_t {
  kHmd = 0,
  kComputer = 1,
  kHmdAndComputer = 2,
};

enum class PicoConnectConnectState : uint32_t {
  kPermitted = 0,
  kRefused = 1,
  kFinish = 2,
  kError = 3,
};

enum class HttpMethod : uint32_t {
  kGet = 0,
  kPost = 1,
  kPut = 2,
  kDelete = 3,
  kPatch = 4,
  kCustom = 5,
};

// All 10 verified VideoFrameExtension subclass IDs (WP-1 §3 & §4.2).
enum class VideoFrameExtensionType : uint32_t {
  kLayerInfo = 1,                      // proto oneof tag 102
  kTimeStatics = 2,                    // proto oneof tag 101
  kCodecInfo = 3,                      // local-only (media wire TLV type 3)
  kView = 4,                           // local-only
  kDisplayInfo = 5,                    // proto oneof tag 103
  kAlphaBlend = 6,                     // proto oneof tag 104
  kPassthroughLayers = 7,              // proto oneof tag 105
  kDepth = 8,                          // proto oneof tag 106
  kGazePoint2D = 9,                    // local-only (media wire TLV type 9)
  kExternalOffscreenFrameMetadata = 10,  // proto oneof tag 107
};

// -----------------------------------------------------------------------------
// +1 SHIFTED Enums (PIT-WIRE-01: C++ is 0-based with -1=Undefined; ps_rpc is +1!)
// Always convert via openpico::common::cvt::ToProto / FromProto.
// -----------------------------------------------------------------------------

enum class SessionStateType : int32_t {
  kUndefined = -1,
  kIdle = 0,
  kTrying = 1,
  kReady = 2,
  kFinished = 3,
  kError = 4,
};

enum class DeviceType : int32_t {
  kUndefined = -1,
  kHead = 0,
  kHandController = 1,
  kView = 2,
  kHeadBackup = 3,
};

enum class SideType : int32_t {
  kUndefined = -1,
  kLeft = 0,
  kRight = 1,
  kBoth = 2,
};

enum class DeviceTrackingOrigin : int32_t {
  kUndefined = -1,
  kEyeLevel = 0,
  kFloorLevel = 1,
  kStageLevel = 2,
};

// -----------------------------------------------------------------------------
// Verified String Conversions & Direction Helpers (WP-1 §3)
// -----------------------------------------------------------------------------

Direction ReverseDirection(Direction dir) noexcept;

std::string_view ToString(ConnectionType v) noexcept;
std::optional<ConnectionType> ConnectionTypeFromString(std::string_view s) noexcept;

std::string_view ToString(Direction v) noexcept;
std::optional<Direction> DirectionFromString(std::string_view s) noexcept;

std::string_view ToString(PackageType v) noexcept;
std::optional<PackageType> PackageTypeFromString(std::string_view s) noexcept;

std::string_view ToString(AudioCodecType v) noexcept;
std::optional<AudioCodecType> AudioCodecTypeFromString(std::string_view s) noexcept;

std::string_view ToString(VideoCodecType v) noexcept;
std::optional<VideoCodecType> VideoCodecTypeFromString(std::string_view s) noexcept;

std::string_view ToString(VideoBitDepth v) noexcept;
std::optional<VideoBitDepth> VideoBitDepthFromString(std::string_view s) noexcept;

std::string_view ToString(SessionStateType v) noexcept;
std::optional<SessionStateType> SessionStateTypeFromString(std::string_view s) noexcept;

std::string_view ToString(DeviceType v) noexcept;
std::optional<DeviceType> DeviceTypeFromString(std::string_view s) noexcept;

std::string_view ToString(SideType v) noexcept;
std::optional<SideType> SideTypeFromString(std::string_view s) noexcept;

std::string_view ToString(DeviceTrackingOrigin v) noexcept;
std::optional<DeviceTrackingOrigin> DeviceTrackingOriginFromString(std::string_view s) noexcept;

std::string_view ToString(ColorModeType v) noexcept;
std::optional<ColorModeType> ColorModeTypeFromString(std::string_view s) noexcept;

std::string_view ToString(AudioOutputType v) noexcept;
std::optional<AudioOutputType> AudioOutputTypeFromString(std::string_view s) noexcept;

std::string_view ToString(PicoConnectConnectState v) noexcept;
std::optional<PicoConnectConnectState> PicoConnectConnectStateFromString(
    std::string_view s) noexcept;

std::string_view ToString(HttpMethod v) noexcept;
std::optional<HttpMethod> HttpMethodFromString(std::string_view s) noexcept;

}  // namespace openpico::common
