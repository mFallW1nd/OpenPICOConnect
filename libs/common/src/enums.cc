#include "openpico/common/enums.h"

namespace openpico::common {

Direction ReverseDirection(Direction dir) noexcept {
  switch (dir) {
    case Direction::kSend:
      return Direction::kReceive;
    case Direction::kReceive:
      return Direction::kSend;
    case Direction::kSendAndReceive:
      return Direction::kSendAndReceive;
    case Direction::kUndefined:
    default:
      return Direction::kUndefined;
  }
}

std::string_view ToString(ConnectionType v) noexcept {
  switch (v) {
    case ConnectionType::kUdp:
      return "Udp";
    case ConnectionType::kTcp:
      return "Tcp";
    case ConnectionType::kUsb:
      return "Usb";
    case ConnectionType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<ConnectionType> ConnectionTypeFromString(std::string_view s) noexcept {
  if (s == "Udp" || s == "udp") return ConnectionType::kUdp;
  if (s == "Tcp" || s == "tcp") return ConnectionType::kTcp;
  if (s == "Usb" || s == "usb") return ConnectionType::kUsb;
  if (s == "Undefined") return ConnectionType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(Direction v) noexcept {
  switch (v) {
    case Direction::kSend:
      return "Send";
    case Direction::kReceive:
      return "Receive";
    case Direction::kSendAndReceive:
      return "SendAndReceive";
    case Direction::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<Direction> DirectionFromString(std::string_view s) noexcept {
  if (s == "Send") return Direction::kSend;
  if (s == "Receive") return Direction::kReceive;
  if (s == "SendAndReceive") return Direction::kSendAndReceive;
  if (s == "Undefined") return Direction::kUndefined;
  return std::nullopt;
}

std::string_view ToString(PackageType v) noexcept {
  switch (v) {
    case PackageType::kRtp:
      return "Rtp";
    case PackageType::kRaw:
      return "Raw";
    case PackageType::kDynamic:
      return "Dynamic";
    case PackageType::kDynamicExtension:
      return "DynamicExtension";
    case PackageType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<PackageType> PackageTypeFromString(std::string_view s) noexcept {
  if (s == "Rtp") return PackageType::kRtp;
  if (s == "Raw") return PackageType::kRaw;
  if (s == "Dynamic") return PackageType::kDynamic;
  if (s == "DynamicExtension") return PackageType::kDynamicExtension;
  if (s == "Undefined") return PackageType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(AudioCodecType v) noexcept {
  switch (v) {
    case AudioCodecType::kPcm:
      return "Pcm";
    case AudioCodecType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<AudioCodecType> AudioCodecTypeFromString(std::string_view s) noexcept {
  if (s == "Pcm" || s == "pcm") return AudioCodecType::kPcm;
  if (s == "Undefined") return AudioCodecType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(VideoCodecType v) noexcept {
  switch (v) {
    case VideoCodecType::kH264:
      return "H264";
    case VideoCodecType::kH265:
      return "H265";
    case VideoCodecType::kAv1:
      return "AV1";
    case VideoCodecType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<VideoCodecType> VideoCodecTypeFromString(std::string_view s) noexcept {
  if (s == "H264" || s == "h264" || s == "avc") return VideoCodecType::kH264;
  if (s == "H265" || s == "h265" || s == "hevc") return VideoCodecType::kH265;
  if (s == "AV1" || s == "av1") return VideoCodecType::kAv1;
  if (s == "Undefined") return VideoCodecType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(VideoBitDepth v) noexcept {
  switch (v) {
    case VideoBitDepth::k8Bit:
      return "8Bit";
    case VideoBitDepth::k10Bit:
      return "10Bit";
    default:
      return "Undefined";
  }
}

std::optional<VideoBitDepth> VideoBitDepthFromString(std::string_view s) noexcept {
  if (s == "8Bit") return VideoBitDepth::k8Bit;
  if (s == "10Bit") return VideoBitDepth::k10Bit;
  return std::nullopt;
}

std::string_view ToString(SessionStateType v) noexcept {
  switch (v) {
    case SessionStateType::kIdle:
      return "kIdle";
    case SessionStateType::kTrying:
      return "kTrying";
    case SessionStateType::kReady:
      return "kReady";
    case SessionStateType::kFinished:
      return "kFinished";
    case SessionStateType::kError:
      return "kError";
    case SessionStateType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<SessionStateType> SessionStateTypeFromString(std::string_view s) noexcept {
  if (s == "kIdle") return SessionStateType::kIdle;
  if (s == "kTrying") return SessionStateType::kTrying;
  if (s == "kReady") return SessionStateType::kReady;
  if (s == "kFinished") return SessionStateType::kFinished;
  if (s == "kError") return SessionStateType::kError;
  if (s == "Undefined") return SessionStateType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(DeviceType v) noexcept {
  switch (v) {
    case DeviceType::kHead:
      return "Head";
    case DeviceType::kHandController:
      return "HandController";
    case DeviceType::kView:
      return "View";
    case DeviceType::kHeadBackup:
      return "HeadBackup";
    case DeviceType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<DeviceType> DeviceTypeFromString(std::string_view s) noexcept {
  if (s == "Head") return DeviceType::kHead;
  if (s == "HandController") return DeviceType::kHandController;
  if (s == "View") return DeviceType::kView;
  if (s == "HeadBackup") return DeviceType::kHeadBackup;
  if (s == "Undefined") return DeviceType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(SideType v) noexcept {
  switch (v) {
    case SideType::kLeft:
      return "Left";
    case SideType::kRight:
      return "Right";
    case SideType::kBoth:
      return "Both";
    case SideType::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<SideType> SideTypeFromString(std::string_view s) noexcept {
  if (s == "Left") return SideType::kLeft;
  if (s == "Right") return SideType::kRight;
  if (s == "Both") return SideType::kBoth;
  if (s == "Undefined") return SideType::kUndefined;
  return std::nullopt;
}

std::string_view ToString(DeviceTrackingOrigin v) noexcept {
  switch (v) {
    case DeviceTrackingOrigin::kEyeLevel:
      return "EyeLevel";
    case DeviceTrackingOrigin::kFloorLevel:
      return "FloorLevel";
    case DeviceTrackingOrigin::kStageLevel:
      return "StageLevel";
    case DeviceTrackingOrigin::kUndefined:
    default:
      return "Undefined";
  }
}

std::optional<DeviceTrackingOrigin> DeviceTrackingOriginFromString(std::string_view s) noexcept {
  if (s == "EyeLevel") return DeviceTrackingOrigin::kEyeLevel;
  if (s == "FloorLevel") return DeviceTrackingOrigin::kFloorLevel;
  if (s == "StageLevel") return DeviceTrackingOrigin::kStageLevel;
  if (s == "Undefined") return DeviceTrackingOrigin::kUndefined;
  return std::nullopt;
}

std::string_view ToString(ColorModeType v) noexcept {
  switch (v) {
    case ColorModeType::kDefault:
      return "kDefault";
    case ColorModeType::kRec2020:
      return "kREC2020";
    case ColorModeType::kHsv1_4:
      return "kHSV1_4";
    case ColorModeType::kNone:
      return "kNone";
    default:
      return "kDefault";
  }
}

std::optional<ColorModeType> ColorModeTypeFromString(std::string_view s) noexcept {
  if (s == "kDefault") return ColorModeType::kDefault;
  if (s == "kREC2020") return ColorModeType::kRec2020;
  if (s == "kHSV1_4") return ColorModeType::kHsv1_4;
  if (s == "kNone") return ColorModeType::kNone;
  return std::nullopt;
}

std::string_view ToString(AudioOutputType v) noexcept {
  switch (v) {
    case AudioOutputType::kHmd:
      return "HMD";
    case AudioOutputType::kComputer:
      return "Computer";
    case AudioOutputType::kHmdAndComputer:
      return "HMDAndComputer";
    default:
      return "Undefined";
  }
}

std::optional<AudioOutputType> AudioOutputTypeFromString(std::string_view s) noexcept {
  if (s == "HMD" || s == "hmd") return AudioOutputType::kHmd;
  if (s == "Computer" || s == "pc") return AudioOutputType::kComputer;
  if (s == "HMDAndComputer" || s == "both") return AudioOutputType::kHmdAndComputer;
  return std::nullopt;
}

std::string_view ToString(PicoConnectConnectState v) noexcept {
  switch (v) {
    case PicoConnectConnectState::kPermitted:
      return "kPermitted";
    case PicoConnectConnectState::kRefused:
      return "kRefused";
    case PicoConnectConnectState::kFinish:
      return "kFinish";
    case PicoConnectConnectState::kError:
      return "kError";
    default:
      return "Undefined";
  }
}

std::optional<PicoConnectConnectState> PicoConnectConnectStateFromString(
    std::string_view s) noexcept {
  if (s == "kPermitted") return PicoConnectConnectState::kPermitted;
  if (s == "kRefused") return PicoConnectConnectState::kRefused;
  if (s == "kFinish") return PicoConnectConnectState::kFinish;
  if (s == "kError") return PicoConnectConnectState::kError;
  return std::nullopt;
}

std::string_view ToString(HttpMethod v) noexcept {
  switch (v) {
    case HttpMethod::kGet:
      return "GET";
    case HttpMethod::kPost:
      return "POST";
    case HttpMethod::kPut:
      return "PUT";
    case HttpMethod::kDelete:
      return "DELETE";
    case HttpMethod::kPatch:
      return "PATCH";
    case HttpMethod::kCustom:
      return "CUSTOM";
    default:
      return "GET";
  }
}

std::optional<HttpMethod> HttpMethodFromString(std::string_view s) noexcept {
  if (s == "GET") return HttpMethod::kGet;
  if (s == "POST") return HttpMethod::kPost;
  if (s == "PUT") return HttpMethod::kPut;
  if (s == "DELETE") return HttpMethod::kDelete;
  if (s == "PATCH") return HttpMethod::kPatch;
  if (s == "CUSTOM") return HttpMethod::kCustom;
  return std::nullopt;
}

}  // namespace openpico::common
