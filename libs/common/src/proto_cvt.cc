#include "openpico/common/proto_cvt.h"

#include <algorithm>
#include <cstring>

namespace openpico::common::cvt {

// -----------------------------------------------------------------------------
// +1 SHIFTED Enums (PIT-WIRE-01)
// -----------------------------------------------------------------------------

ps_rpc::DeviceType ToProto(DeviceType v) noexcept {
  switch (v) {
    case DeviceType::kHead:
      return ps_rpc::kDeviceTypeHead;
    case DeviceType::kHandController:
      return ps_rpc::kDeviceTypeHandController;
    case DeviceType::kView:
      return ps_rpc::kDeviceTypeView;
    case DeviceType::kHeadBackup:
      return ps_rpc::kDeviceTypeHeadBackup;
    case DeviceType::kUndefined:
    default:
      return ps_rpc::kDeviceTypeUndef;
  }
}

DeviceType FromProto(ps_rpc::DeviceType v) noexcept {
  switch (v) {
    case ps_rpc::kDeviceTypeHead:
      return DeviceType::kHead;
    case ps_rpc::kDeviceTypeHandController:
      return DeviceType::kHandController;
    case ps_rpc::kDeviceTypeView:
      return DeviceType::kView;
    case ps_rpc::kDeviceTypeHeadBackup:
      return DeviceType::kHeadBackup;
    case ps_rpc::kDeviceTypeUndef:
    default:
      return DeviceType::kUndefined;
  }
}

ps_rpc::SideType ToProto(SideType v) noexcept {
  switch (v) {
    case SideType::kLeft:
      return ps_rpc::kSideLeft;
    case SideType::kRight:
      return ps_rpc::kSideRight;
    case SideType::kBoth:
      return ps_rpc::kSideBoth;
    case SideType::kUndefined:
    default:
      return ps_rpc::kSideUndef;
  }
}

SideType FromProto(ps_rpc::SideType v) noexcept {
  switch (v) {
    case ps_rpc::kSideLeft:
      return SideType::kLeft;
    case ps_rpc::kSideRight:
      return SideType::kRight;
    case ps_rpc::kSideBoth:
      return SideType::kBoth;
    case ps_rpc::kSideUndef:
    default:
      return SideType::kUndefined;
  }
}

ps_rpc::DeviceTrackingOriginEvent::TrackingOriginLevelType ToProto(
    DeviceTrackingOrigin v) noexcept {
  switch (v) {
    case DeviceTrackingOrigin::kEyeLevel:
      return ps_rpc::DeviceTrackingOriginEvent::kEyeLevel;
    case DeviceTrackingOrigin::kFloorLevel:
      return ps_rpc::DeviceTrackingOriginEvent::kFloorLevel;
    case DeviceTrackingOrigin::kStageLevel:
      return ps_rpc::DeviceTrackingOriginEvent::kStageLevel;
    case DeviceTrackingOrigin::kUndefined:
    default:
      return ps_rpc::DeviceTrackingOriginEvent::kUndefined;
  }
}

DeviceTrackingOrigin FromProto(
    ps_rpc::DeviceTrackingOriginEvent::TrackingOriginLevelType v) noexcept {
  switch (v) {
    case ps_rpc::DeviceTrackingOriginEvent::kEyeLevel:
      return DeviceTrackingOrigin::kEyeLevel;
    case ps_rpc::DeviceTrackingOriginEvent::kFloorLevel:
      return DeviceTrackingOrigin::kFloorLevel;
    case ps_rpc::DeviceTrackingOriginEvent::kStageLevel:
      return DeviceTrackingOrigin::kStageLevel;
    case ps_rpc::DeviceTrackingOriginEvent::kUndefined:
    default:
      return DeviceTrackingOrigin::kUndefined;
  }
}

ps_rpc::SessionState ToProto(SessionStateType v) noexcept {
  switch (v) {
    case SessionStateType::kIdle:
      return ps_rpc::kSessionStateIdle;
    case SessionStateType::kTrying:
      return ps_rpc::kSessionStateTrying;
    case SessionStateType::kReady:
      return ps_rpc::kSessionStateReady;
    case SessionStateType::kFinished:
      return ps_rpc::kSessionStateFinished;
    case SessionStateType::kError:
      return ps_rpc::kSessionStateError;
    case SessionStateType::kUndefined:
    default:
      return ps_rpc::kSessionUndefined;
  }
}

SessionStateType FromProto(ps_rpc::SessionState v) noexcept {
  switch (v) {
    case ps_rpc::kSessionStateIdle:
      return SessionStateType::kIdle;
    case ps_rpc::kSessionStateTrying:
      return SessionStateType::kTrying;
    case ps_rpc::kSessionStateReady:
      return SessionStateType::kReady;
    case ps_rpc::kSessionStateFinished:
      return SessionStateType::kFinished;
    case ps_rpc::kSessionStateError:
      return SessionStateType::kError;
    case ps_rpc::kSessionUndefined:
    default:
      return SessionStateType::kUndefined;
  }
}

// -----------------------------------------------------------------------------
// 1:1 Identity Enums
// -----------------------------------------------------------------------------

ps_rpc::ConnectionType ToProto(ConnectionType v) noexcept {
  switch (v) {
    case ConnectionType::kUdp:
      return ps_rpc::kConnectionUdp;
    case ConnectionType::kTcp:
      return ps_rpc::kConnectionTcp;
    case ConnectionType::kUsb:
      return ps_rpc::kConnectionUsb;
    case ConnectionType::kUndefined:
    default:
      return ps_rpc::kConnectionUndef;
  }
}

ConnectionType FromProto(ps_rpc::ConnectionType v) noexcept {
  switch (v) {
    case ps_rpc::kConnectionUdp:
      return ConnectionType::kUdp;
    case ps_rpc::kConnectionTcp:
      return ConnectionType::kTcp;
    case ps_rpc::kConnectionUsb:
      return ConnectionType::kUsb;
    case ps_rpc::kConnectionUndef:
    default:
      return ConnectionType::kUndefined;
  }
}

ps_rpc::Direction ToProto(Direction v) noexcept {
  switch (v) {
    case Direction::kSend:
      return ps_rpc::kSend;
    case Direction::kReceive:
      return ps_rpc::kReceive;
    case Direction::kSendAndReceive:
      return ps_rpc::kSendAndReceive;
    case Direction::kUndefined:
    default:
      return ps_rpc::kUndefinedDirection;
  }
}

Direction FromProto(ps_rpc::Direction v) noexcept {
  switch (v) {
    case ps_rpc::kSend:
      return Direction::kSend;
    case ps_rpc::kReceive:
      return Direction::kReceive;
    case ps_rpc::kSendAndReceive:
      return Direction::kSendAndReceive;
    case ps_rpc::kUndefinedDirection:
    default:
      return Direction::kUndefined;
  }
}

ps_rpc::PackageConfig::PackageType ToProto(PackageType v) noexcept {
  switch (v) {
    case PackageType::kRtp:
      return ps_rpc::PackageConfig::kRtp;
    case PackageType::kRaw:
      return ps_rpc::PackageConfig::kRaw;
    case PackageType::kDynamic:
      return ps_rpc::PackageConfig::kDynamic;
    case PackageType::kDynamicExtension:
      return ps_rpc::PackageConfig::kDynamicExtension;
    case PackageType::kUndefined:
    default:
      return ps_rpc::PackageConfig::kUndefinedPacketType;
  }
}

PackageType FromProto(ps_rpc::PackageConfig::PackageType v) noexcept {
  switch (v) {
    case ps_rpc::PackageConfig::kRtp:
      return PackageType::kRtp;
    case ps_rpc::PackageConfig::kRaw:
      return PackageType::kRaw;
    case ps_rpc::PackageConfig::kDynamic:
      return PackageType::kDynamic;
    case ps_rpc::PackageConfig::kDynamicExtension:
      return PackageType::kDynamicExtension;
    case ps_rpc::PackageConfig::kUndefinedPacketType:
    default:
      return PackageType::kUndefined;
  }
}

ps_rpc::AudioCodecConfig::AudioCodecType ToProto(AudioCodecType v) noexcept {
  switch (v) {
    case AudioCodecType::kPcm:
      return ps_rpc::AudioCodecConfig::kPcm;
    case AudioCodecType::kUndefined:
    default:
      return ps_rpc::AudioCodecConfig::kUndefinedAudioCodecType;
  }
}

AudioCodecType FromProto(ps_rpc::AudioCodecConfig::AudioCodecType v) noexcept {
  switch (v) {
    case ps_rpc::AudioCodecConfig::kPcm:
      return AudioCodecType::kPcm;
    case ps_rpc::AudioCodecConfig::kUndefinedAudioCodecType:
    default:
      return AudioCodecType::kUndefined;
  }
}

ps_rpc::VideoCodecConfig::VideoCodecType ToProto(VideoCodecType v) noexcept {
  switch (v) {
    case VideoCodecType::kH264:
      return ps_rpc::VideoCodecConfig::kH264;
    case VideoCodecType::kH265:
      return ps_rpc::VideoCodecConfig::kH265;
    case VideoCodecType::kAv1:
      return ps_rpc::VideoCodecConfig::kAV1;
    case VideoCodecType::kUndefined:
    default:
      return ps_rpc::VideoCodecConfig::kUndefinedVideoCodecType;
  }
}

VideoCodecType FromProto(ps_rpc::VideoCodecConfig::VideoCodecType v) noexcept {
  switch (v) {
    case ps_rpc::VideoCodecConfig::kH264:
      return VideoCodecType::kH264;
    case ps_rpc::VideoCodecConfig::kH265:
      return VideoCodecType::kH265;
    case ps_rpc::VideoCodecConfig::kAV1:
      return VideoCodecType::kAv1;
    case ps_rpc::VideoCodecConfig::kUndefinedVideoCodecType:
    default:
      return VideoCodecType::kUndefined;
  }
}

ps_rpc::VideoCodecConfig::VideoBitDepth ToProto(VideoBitDepth v) noexcept {
  switch (v) {
    case VideoBitDepth::k10Bit:
      return ps_rpc::VideoCodecConfig::k10Bit;
    case VideoBitDepth::k8Bit:
    default:
      return ps_rpc::VideoCodecConfig::k8Bit;
  }
}

VideoBitDepth FromProto(ps_rpc::VideoCodecConfig::VideoBitDepth v) noexcept {
  switch (v) {
    case ps_rpc::VideoCodecConfig::k10Bit:
      return VideoBitDepth::k10Bit;
    case ps_rpc::VideoCodecConfig::k8Bit:
    default:
      return VideoBitDepth::k8Bit;
  }
}

ps_rpc::StreamingServiceType ToProto(StreamingServiceType v) noexcept {
  return (v == StreamingServiceType::kMrExternal) ? ps_rpc::kStreamingServiceMRExternal
                                                  : ps_rpc::kStreamingServiceMR;
}

StreamingServiceType FromProto(ps_rpc::StreamingServiceType v) noexcept {
  return (v == ps_rpc::kStreamingServiceMRExternal) ? StreamingServiceType::kMrExternal
                                                    : StreamingServiceType::kMr;
}

ps_rpc::GraphicsImageType ToProto(GraphicsImageType v) noexcept {
  switch (v) {
    case GraphicsImageType::kUndefined:
      return ps_rpc::kRawMemory;
    case GraphicsImageType::kD3D11Texture:
      return ps_rpc::kD3D11Texture2D;
    case GraphicsImageType::kD3D11SharedHandle:
      return ps_rpc::kD3D11SharedHandle;
    case GraphicsImageType::kD3D12Resource:
      return ps_rpc::kD3D12Resource;
    case GraphicsImageType::kOpenGLESTexture:
      return ps_rpc::kOpenGLESTexture;
    case GraphicsImageType::kVulkanMemoryFd:
      return ps_rpc::kVulkanMemoryFd;
    case GraphicsImageType::kCoreVideoPixelBuffer:
      return ps_rpc::kCoreVideoPixelBuffer;
    case GraphicsImageType::kIosurfaceId:
      return ps_rpc::kIOSurfaceID;
    case GraphicsImageType::kInvalid:
    default:
      // Verified in ps_server 0x1001fcfbc: unknown/invalid maps to kOpenGLESTexture (20001).
      return ps_rpc::kOpenGLESTexture;
  }
}

GraphicsImageType FromProto(ps_rpc::GraphicsImageType v) noexcept {
  switch (v) {
    case ps_rpc::kRawMemory:
      return GraphicsImageType::kUndefined;
    case ps_rpc::kD3D11Texture2D:
      return GraphicsImageType::kD3D11Texture;
    case ps_rpc::kD3D11SharedHandle:
      return GraphicsImageType::kD3D11SharedHandle;
    case ps_rpc::kD3D12Resource:
      return GraphicsImageType::kD3D12Resource;
    case ps_rpc::kOpenGLESTexture:
      return GraphicsImageType::kOpenGLESTexture;
    case ps_rpc::kVulkanMemoryFd:
      return GraphicsImageType::kVulkanMemoryFd;
    case ps_rpc::kCoreVideoPixelBuffer:
      return GraphicsImageType::kCoreVideoPixelBuffer;
    case ps_rpc::kIOSurfaceID:
      return GraphicsImageType::kIosurfaceId;
    default:
      return GraphicsImageType::kInvalid;
  }
}

ps_rpc::pico_connect::InputDeviceType ToProto(InputDeviceType v) noexcept {
  switch (v) {
    case InputDeviceType::kMouse:
      return ps_rpc::pico_connect::kInputDeviceMouse;
    case InputDeviceType::kKeyboardApple:
      return ps_rpc::pico_connect::kInputDeviceKeyboardApple;
    case InputDeviceType::kKeyboardWindows:
      return ps_rpc::pico_connect::kInputDeviceKeyboardWindows;
    case InputDeviceType::kKeyboardUInput:
      return ps_rpc::pico_connect::kInputDeviceKeyboardUInput;
    case InputDeviceType::kKeyboardAndroid:
      return ps_rpc::pico_connect::kInputDeviceKeyboardAndroid;
    case InputDeviceType::kNone:
    default:
      return ps_rpc::pico_connect::kInputDeviceNone;
  }
}

InputDeviceType FromProto(ps_rpc::pico_connect::InputDeviceType v) noexcept {
  switch (v) {
    case ps_rpc::pico_connect::kInputDeviceMouse:
      return InputDeviceType::kMouse;
    case ps_rpc::pico_connect::kInputDeviceKeyboardApple:
      return InputDeviceType::kKeyboardApple;
    case ps_rpc::pico_connect::kInputDeviceKeyboardWindows:
      return InputDeviceType::kKeyboardWindows;
    case ps_rpc::pico_connect::kInputDeviceKeyboardUInput:
      return InputDeviceType::kKeyboardUInput;
    case ps_rpc::pico_connect::kInputDeviceKeyboardAndroid:
      return InputDeviceType::kKeyboardAndroid;
    case ps_rpc::pico_connect::kInputDeviceNone:
    default:
      return InputDeviceType::kNone;
  }
}

// -----------------------------------------------------------------------------
// Composite Wire Converters
// -----------------------------------------------------------------------------

void ToProto(const Result& in, ps_rpc::Result* out) {
  if (out == nullptr) return;
  out->set_result_code(static_cast<int32_t>(in.code()));
  out->set_description(in.description().data(), in.description().size());
}

Result FromProto(const ps_rpc::Result& in) {
  return Result(static_cast<uint32_t>(in.result_code()), in.description());
}

void ToProto(const DeviceInfo& in, ps_rpc::DeviceInfo* out) {
  if (out == nullptr) return;
  out->set_device_id(in.device_id);
  out->set_device_name(in.device_name);
  out->set_device_os_type(in.device_os_type);
  out->set_device_version(in.device_version);
}

DeviceInfo FromProto(const ps_rpc::DeviceInfo& in) {
  return DeviceInfo{
      .device_id = in.device_id(),
      .device_name = in.device_name(),
      .device_os_type = in.device_os_type(),
      .device_version = in.device_version(),
  };
}

void ToProto(const ServiceInfo& in, ps_rpc::ServiceInfo* out) {
  if (out == nullptr) return;
  out->set_service_id(in.service_id);
  out->set_service_name(in.service_name);
  out->set_service_version(in.service_version);
  out->set_service_type(ToProto(in.service_type));
}

ServiceInfo FromProto(const ps_rpc::ServiceInfo& in) {
  return ServiceInfo{
      .service_type = FromProto(in.service_type()),
      .service_id = in.service_id(),
      .service_name = in.service_name(),
      .service_version = in.service_version(),
  };
}

void ToProto(const Vector& in, ps_rpc::Vector* out) {
  if (out == nullptr) return;
  out->set_x(in.x);
  out->set_y(in.y);
  out->set_z(in.z);
}

Vector FromProto(const ps_rpc::Vector& in) {
  return Vector{.x = in.x(), .y = in.y(), .z = in.z()};
}

void ToProto(const Quaternion& in, ps_rpc::Quaternion* out) {
  if (out == nullptr) return;
  out->set_x(in.x);
  out->set_y(in.y);
  out->set_z(in.z);
  out->set_w(in.w);
}

Quaternion FromProto(const ps_rpc::Quaternion& in) {
  return Quaternion{.x = in.x(), .y = in.y(), .z = in.z(), .w = in.w()};
}

void ToProto(const Pose& in, ps_rpc::Pose* out) {
  if (out == nullptr) return;
  ToProto(in.orientation, out->mutable_orientation());
  ToProto(in.position, out->mutable_position());
}

Pose FromProto(const ps_rpc::Pose& in) {
  Pose out{};
  if (in.has_orientation()) out.orientation = FromProto(in.orientation());
  if (in.has_position()) out.position = FromProto(in.position());
  return out;
}

void ToProto(const MotionParam& in, ps_rpc::MotionParam* out) {
  if (out == nullptr) return;
  ToProto(in.velocity, out->mutable_velocity());
  ToProto(in.acceleration, out->mutable_acceleration());
}

MotionParam FromProto(const ps_rpc::MotionParam& in) {
  MotionParam out{};
  if (in.has_velocity()) out.velocity = FromProto(in.velocity());
  if (in.has_acceleration()) out.acceleration = FromProto(in.acceleration());
  return out;
}

void ToProto(const Bounds& in, ps_rpc::Bounds* out) {
  if (out == nullptr) return;
  out->set_u_min(in.u_min);
  out->set_u_max(in.u_max);
  out->set_v_min(in.v_min);
  out->set_v_max(in.v_max);
}

Bounds FromProto(const ps_rpc::Bounds& in) {
  return Bounds{
      .u_min = in.u_min(),
      .u_max = in.u_max(),
      .v_min = in.v_min(),
      .v_max = in.v_max(),
  };
}

void ToProto(const GraphicsImage& in, ps_rpc::GraphicsImage* out) {
  if (out == nullptr) return;
  out->set_image_type(ToProto(in.type));
  switch (in.type) {
    case GraphicsImageType::kD3D11Texture:
      out->set_d3d11_texture(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kD3D11SharedHandle:
      out->set_d3d11_shared_handle(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kD3D12Resource:
      out->set_d3d12_resource(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kOpenGLESTexture:
      out->set_opengles_texture(static_cast<uint32_t>(in.handle));
      break;
    case GraphicsImageType::kVulkanMemoryFd:
      out->set_vulkan_memory_fd(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kCoreVideoPixelBuffer:
      out->set_core_video_pixel_buffer(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kIosurfaceId:
      out->set_io_surface_id(static_cast<int64_t>(in.handle));
      break;
    case GraphicsImageType::kUndefined:
    case GraphicsImageType::kInvalid:
    default:
      out->clear_image();
      break;
  }
}

GraphicsImage FromProto(const ps_rpc::GraphicsImage& in) {
  GraphicsImage out{};
  out.type = FromProto(in.image_type());
  switch (in.image_case()) {
    case ps_rpc::GraphicsImage::kD3D11Texture:
      out.handle = static_cast<uint64_t>(in.d3d11_texture());
      break;
    case ps_rpc::GraphicsImage::kD3D11SharedHandle:
      out.handle = static_cast<uint64_t>(in.d3d11_shared_handle());
      break;
    case ps_rpc::GraphicsImage::kD3D12Resource:
      out.handle = static_cast<uint64_t>(in.d3d12_resource());
      break;
    case ps_rpc::GraphicsImage::kOpenglesTexture:
      out.handle = static_cast<uint64_t>(in.opengles_texture());
      break;
    case ps_rpc::GraphicsImage::kVulkanMemoryFd:
      out.handle = static_cast<uint64_t>(in.vulkan_memory_fd());
      break;
    case ps_rpc::GraphicsImage::kCoreVideoPixelBuffer:
      out.handle = static_cast<uint64_t>(in.core_video_pixel_buffer());
      break;
    case ps_rpc::GraphicsImage::kIoSurfaceId:
      out.handle = static_cast<uint64_t>(in.io_surface_id());
      break;
    case ps_rpc::GraphicsImage::IMAGE_NOT_SET:
    default:
      out.handle = 0;
      break;
  }
  return out;
}

void ToProto(const AudioCodecConfig& in, ps_rpc::AudioCodecConfig* out) {
  if (out == nullptr) return;
  out->set_audio_codec_type(ToProto(in.codec_type));
  out->set_channels(in.channels);
  out->set_sample_depth(in.sample_depth);
  out->set_sample_rate(in.sample_rate);
}

AudioCodecConfig FromProto(const ps_rpc::AudioCodecConfig& in) {
  return AudioCodecConfig{
      .codec_type = FromProto(in.audio_codec_type()),
      .channels = in.channels(),
      .sample_depth = in.sample_depth(),
      .sample_rate = in.sample_rate(),
  };
}

void ToProto(const VideoCodecConfig& in, ps_rpc::VideoCodecConfig* out) {
  if (out == nullptr) return;
  out->set_video_codec_type(ToProto(in.codec_type));
  out->set_width(in.width);
  out->set_height(in.height);
  out->set_bitrate_kbps(in.bitrate_kbps);
  out->set_fps(in.fps);
  out->set_slice_enabled(in.slice_enabled);
  out->set_gop(in.gop);
  out->set_bit_depth(ToProto(in.bit_depth));
}

VideoCodecConfig FromProto(const ps_rpc::VideoCodecConfig& in) {
  VideoCodecConfig out{};
  out.codec_type = FromProto(in.video_codec_type());
  out.width = in.width();
  out.height = in.height();
  out.bitrate_kbps = in.bitrate_kbps();
  out.fps = in.fps();
  out.slice_enabled = in.slice_enabled();
  out.gop = in.gop();
  out.bit_depth = FromProto(in.bit_depth());
  return out;
}

void ToProto(const ConnectionConfig& in, ps_rpc::ConnectionConfig* out) {
  if (out == nullptr) return;
  out->set_connection_type(ToProto(in.connection_type));
  out->set_addr(in.addr.ip);
  out->set_port(in.addr.port);
  out->set_direction(ToProto(in.direction));
  out->set_channel(in.channel);
}

ConnectionConfig FromProto(const ps_rpc::ConnectionConfig& in) {
  ConnectionConfig out{};
  out.connection_type = FromProto(in.connection_type());
  out.addr.ip = in.addr();
  out.addr.port = static_cast<uint16_t>(in.port() & 0xFFFFu);
  out.direction = FromProto(in.direction());
  out.channel = in.channel();
  return out;
}

void ToProto(const PackageConfig& in, ps_rpc::PackageConfig* out) {
  if (out == nullptr) return;
  out->set_packet_type(ToProto(in.package_type));
  auto* rtp = out->mutable_rtp_param();
  rtp->set_payload_type(in.rtp_param.payload_type);
  rtp->set_ssrc(in.rtp_param.ssrc);
}

PackageConfig FromProto(const ps_rpc::PackageConfig& in) {
  PackageConfig out{};
  out.package_type = FromProto(in.packet_type());
  if (in.has_rtp_param()) {
    out.rtp_param.payload_type = static_cast<uint8_t>(in.rtp_param().payload_type() & 0xFFu);
    out.rtp_param.ssrc = in.rtp_param().ssrc();
  }
  return out;
}

void ToProto(const AudioStream& in, ps_rpc::AudioStream* out) {
  if (out == nullptr) return;
  out->set_stream_id(in.stream_id);
  ToProto(in.audio_codec_config, out->mutable_audio_codec_config());
  ToProto(in.connection_config, out->mutable_connection_config());
  ToProto(in.package_config, out->mutable_package_config());
}

AudioStream FromProto(const ps_rpc::AudioStream& in) {
  AudioStream out{};
  out.stream_id = in.stream_id();
  if (in.has_audio_codec_config()) out.audio_codec_config = FromProto(in.audio_codec_config());
  if (in.has_connection_config()) out.connection_config = FromProto(in.connection_config());
  if (in.has_package_config()) out.package_config = FromProto(in.package_config());
  return out;
}

void ToProto(const VideoStream& in, ps_rpc::VideoStream* out) {
  if (out == nullptr) return;
  out->set_stream_id(in.stream_id);
  out->set_description(in.description);
  ToProto(in.video_codec_config, out->mutable_video_codec_config());
  ToProto(in.connection_config, out->mutable_connection_config());
  ToProto(in.package_config, out->mutable_package_config());
  out->set_render_width(in.render_width);
  out->set_render_height(in.render_height);
  out->set_effective_width(in.effective_width);
  out->set_effective_height(in.effective_height);
  out->set_alpha_extension(in.alpha_extension);
}

VideoStream FromProto(const ps_rpc::VideoStream& in) {
  VideoStream out{};
  out.stream_id = in.stream_id();
  out.description = in.description();
  if (in.has_video_codec_config()) out.video_codec_config = FromProto(in.video_codec_config());
  if (in.has_connection_config()) out.connection_config = FromProto(in.connection_config());
  if (in.has_package_config()) out.package_config = FromProto(in.package_config());
  out.render_width = in.render_width();
  out.render_height = in.render_height();
  out.effective_width = in.effective_width();
  out.effective_height = in.effective_height();
  out.alpha_extension = in.alpha_extension();
  return out;
}

void ToProto(const EventStreamConfig& in, ps_rpc::EventStream* out) {
  if (out == nullptr) return;
  out->set_stream_id(in.stream_id);
  ToProto(in.connection_config, out->mutable_connection_config());
}

EventStreamConfig FromProto(const ps_rpc::EventStream& in) {
  EventStreamConfig out{};
  out.stream_id = in.stream_id();
  if (in.has_connection_config()) out.connection_config = FromProto(in.connection_config());
  return out;
}

void ToProto(const UdpProbeParam& in, ps_rpc::UdpProbeParam* out) {
  if (out == nullptr) return;
  out->set_port(in.port);
  out->set_nonce(in.nonce);
  out->set_version(in.version);
}

UdpProbeParam FromProto(const ps_rpc::UdpProbeParam& in) {
  return UdpProbeParam{
      .port = in.port(),
      .nonce = in.nonce(),
      .version = in.version(),
  };
}

void ToProto(const SessionParam& in, ps_rpc::SessionParam* out) {
  if (out == nullptr) return;
  out->set_session_id(in.session_id);
  out->set_description(in.description);
  out->set_connection_type(ToProto(in.connection_type));
  out->clear_audio_streams();
  for (const auto& stream : in.audio_streams) {
    ToProto(stream, out->add_audio_streams());
  }
  out->clear_video_streams();
  for (const auto& stream : in.video_streams) {
    ToProto(stream, out->add_video_streams());
  }
  out->clear_event_streams();
  for (const auto& stream : in.event_streams) {
    ToProto(stream, out->add_event_streams());
  }
  if (in.has_udp_probe) {
    ToProto(in.udp_probe, out->mutable_udp_probe());
  } else {
    out->clear_udp_probe();
  }
}

SessionParam FromProto(const ps_rpc::SessionParam& in) {
  SessionParam out{};
  out.session_id = in.session_id();
  out.description = in.description();
  out.connection_type = FromProto(in.connection_type());
  out.audio_streams.reserve(static_cast<size_t>(in.audio_streams_size()));
  for (const auto& stream : in.audio_streams()) {
    out.audio_streams.push_back(FromProto(stream));
  }
  out.video_streams.reserve(static_cast<size_t>(in.video_streams_size()));
  for (const auto& stream : in.video_streams()) {
    out.video_streams.push_back(FromProto(stream));
  }
  out.event_streams.reserve(static_cast<size_t>(in.event_streams_size()));
  for (const auto& stream : in.event_streams()) {
    out.event_streams.push_back(FromProto(stream));
  }
  if (in.has_udp_probe()) {
    out.has_udp_probe = true;
    out.udp_probe = FromProto(in.udp_probe());
  }
  return out;
}

bool ToProto(const VideoFrameExtension& in, ps_rpc::VideoFrameExtension* out) {
  if (out == nullptr) return false;
  out->Clear();
  switch (in.ExtensionType()) {
    case VideoFrameExtensionType::kTimeStatics: {
      const auto& src = static_cast<const VideoFrameExtensionTimeStatics&>(in);
      auto* dst = out->mutable_time_statics();
      dst->set_pose_generated_timestamp_ns(src.pose_generated_timestamp_ns);
      dst->set_capture_start_timestamp_ns(src.capture_start_timestamp_ns);
      dst->set_present_time_cost_ns(src.present_time_cost_ns);
      dst->set_gpu_render_time_ns(src.gpu_render_time_ns);
      return true;
    }
    case VideoFrameExtensionType::kLayerInfo: {
      const auto& src = static_cast<const VideoFrameExtensionLayerInfo&>(in);
      auto* dst = out->mutable_layer_info();
      dst->set_layer_index(src.layer_index);
      ToProto(src.pose, dst->mutable_pose());
      dst->set_layer_frame_type(src.layer_frame_type);
      ToProto(src.bounds, dst->mutable_bounds());
      ToProto(src.left_eye_pose, dst->mutable_left_eye_pose());
      ToProto(src.right_eye_pose, dst->mutable_right_eye_pose());
      return true;
    }
    case VideoFrameExtensionType::kDisplayInfo: {
      const auto& src = static_cast<const VideoFrameExtensionDisplayInfo&>(in);
      out->mutable_display_info()->set_display_id(src.display_id);
      return true;
    }
    case VideoFrameExtensionType::kAlphaBlend: {
      const auto& src = static_cast<const VideoFrameExtensionAlphaBlend&>(in);
      auto* dst = out->mutable_alpha_blend();
      dst->set_environment_blend_mode(src.environment_blend_mode);
      dst->set_composition_layer_flags(src.composition_layer_flags);
      dst->set_use_alpha_blend_fb_extension(src.use_alpha_blend_fb_extension);
      return true;
    }
    case VideoFrameExtensionType::kPassthroughLayers: {
      const auto& src = static_cast<const VideoFrameExtensionPassthroughLayers&>(in);
      auto* dst = out->mutable_passthroughlayers();
      for (const uint64_t layer : src.passthroughlayers) {
        dst->add_passthroughlayer(static_cast<int64_t>(layer));
      }
      return true;
    }
    case VideoFrameExtensionType::kDepth: {
      const auto& src = static_cast<const VideoFrameExtensionDepth&>(in);
      auto* dst = out->mutable_depth();
      dst->set_near_z(src.near_z);
      dst->set_far_z(src.far_z);
      dst->set_minz(src.minz);
      dst->set_maxz(src.maxz);
      dst->set_rawdata(src.rawdata.data(), src.rawdata.size());
      return true;
    }
    case VideoFrameExtensionType::kExternalOffscreenFrameMetadata: {
      const auto& src = static_cast<const VideoFrameExtensionExternalOffscreenFrameMetadata&>(in);
      auto* dst = out->mutable_external_offscreen_frame_metadata();
      for (const float v : src.left_view_pose_matrix) {
        dst->add_left_view_pose_matrix(v);
      }
      for (const float v : src.right_view_pose_matrix) {
        dst->add_right_view_pose_matrix(v);
      }
      dst->set_center_x(src.center_x);
      dst->set_center_y(src.center_y);
      dst->set_center_z(src.center_z);
      dst->set_depth_meters(src.depth_meters);
      dst->set_producer_version(src.producer_version);
      dst->set_reprojection_mode_override(src.reprojection_mode_override);
      dst->set_ptw_single_point_valid(src.ptw_single_point_valid);
      ToProto(src.ptw_single_point_aabb_min_world_position,
              dst->mutable_ptw_single_point_aabb_min_world_position());
      ToProto(src.ptw_single_point_aabb_max_world_position,
              dst->mutable_ptw_single_point_aabb_max_world_position());
      return true;
    }
    case VideoFrameExtensionType::kCodecInfo:
    case VideoFrameExtensionType::kView:
    case VideoFrameExtensionType::kGazePoint2D:
    default:
      return false;
  }
}

std::unique_ptr<VideoFrameExtension> FromProto(const ps_rpc::VideoFrameExtension& in) {
  switch (in.extension_case()) {
    case ps_rpc::VideoFrameExtension::kTimeStatics: {
      auto ext = std::make_unique<VideoFrameExtensionTimeStatics>();
      const auto& src = in.time_statics();
      ext->pose_generated_timestamp_ns = src.pose_generated_timestamp_ns();
      ext->capture_start_timestamp_ns = src.capture_start_timestamp_ns();
      ext->present_time_cost_ns = src.present_time_cost_ns();
      ext->gpu_render_time_ns = src.gpu_render_time_ns();
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kLayerInfo: {
      auto ext = std::make_unique<VideoFrameExtensionLayerInfo>();
      const auto& src = in.layer_info();
      ext->layer_index = src.layer_index();
      if (src.has_pose()) ext->pose = FromProto(src.pose());
      ext->layer_frame_type = src.layer_frame_type();
      if (src.has_bounds()) ext->bounds = FromProto(src.bounds());
      if (src.has_left_eye_pose()) ext->left_eye_pose = FromProto(src.left_eye_pose());
      if (src.has_right_eye_pose()) ext->right_eye_pose = FromProto(src.right_eye_pose());
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kDisplayInfo: {
      auto ext = std::make_unique<VideoFrameExtensionDisplayInfo>();
      ext->display_id = in.display_info().display_id();
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kAlphaBlend: {
      auto ext = std::make_unique<VideoFrameExtensionAlphaBlend>();
      const auto& src = in.alpha_blend();
      ext->environment_blend_mode = src.environment_blend_mode();
      ext->composition_layer_flags = src.composition_layer_flags();
      ext->use_alpha_blend_fb_extension = src.use_alpha_blend_fb_extension();
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kPassthroughlayers: {
      auto ext = std::make_unique<VideoFrameExtensionPassthroughLayers>();
      const auto& src = in.passthroughlayers();
      ext->passthroughlayers.reserve(static_cast<size_t>(src.passthroughlayer_size()));
      for (const int64_t layer : src.passthroughlayer()) {
        ext->passthroughlayers.push_back(static_cast<uint64_t>(layer));
      }
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kDepth: {
      auto ext = std::make_unique<VideoFrameExtensionDepth>();
      const auto& src = in.depth();
      ext->near_z = src.near_z();
      ext->far_z = src.far_z();
      ext->minz = src.minz();
      ext->maxz = src.maxz();
      ext->rawdata.resize(src.rawdata().size());
      if (!src.rawdata().empty()) {
        std::memcpy(ext->rawdata.data(), src.rawdata().data(), src.rawdata().size());
      }
      return ext;
    }
    case ps_rpc::VideoFrameExtension::kExternalOffscreenFrameMetadata: {
      auto ext = std::make_unique<VideoFrameExtensionExternalOffscreenFrameMetadata>();
      const auto& src = in.external_offscreen_frame_metadata();
      const size_t left_n =
          std::min<size_t>(ext->left_view_pose_matrix.size(),
                           static_cast<size_t>(src.left_view_pose_matrix_size()));
      for (size_t i = 0; i < left_n; ++i) {
        ext->left_view_pose_matrix[i] = src.left_view_pose_matrix(static_cast<int>(i));
      }
      const size_t right_n =
          std::min<size_t>(ext->right_view_pose_matrix.size(),
                           static_cast<size_t>(src.right_view_pose_matrix_size()));
      for (size_t i = 0; i < right_n; ++i) {
        ext->right_view_pose_matrix[i] = src.right_view_pose_matrix(static_cast<int>(i));
      }
      ext->center_x = src.center_x();
      ext->center_y = src.center_y();
      ext->center_z = src.center_z();
      ext->depth_meters = src.depth_meters();
      ext->producer_version = src.producer_version();
      ext->reprojection_mode_override = src.reprojection_mode_override();
      ext->ptw_single_point_valid = src.ptw_single_point_valid();
      if (src.has_ptw_single_point_aabb_min_world_position()) {
        ext->ptw_single_point_aabb_min_world_position =
            FromProto(src.ptw_single_point_aabb_min_world_position());
      }
      if (src.has_ptw_single_point_aabb_max_world_position()) {
        ext->ptw_single_point_aabb_max_world_position =
            FromProto(src.ptw_single_point_aabb_max_world_position());
      }
      return ext;
    }
    case ps_rpc::VideoFrameExtension::EXTENSION_NOT_SET:
    default:
      return nullptr;
  }
}

void ToProto(const VideoFrame& in, ps_rpc::VideoFrame* out) {
  if (out == nullptr) return;
  ToProto(in.image, out->mutable_image());
  out->set_timestamp_ms(in.timestamp_ms);
  out->set_frame_index(in.frame_index);
  out->clear_extensions();
  for (const auto& ext : in.extensions.Items()) {
    if (ext == nullptr) continue;
    ps_rpc::VideoFrameExtension encoded;
    if (ToProto(*ext, &encoded)) {
      *out->add_extensions() = std::move(encoded);
    }
  }
}

VideoFrame FromProto(const ps_rpc::VideoFrame& in) {
  VideoFrame out{};
  if (in.has_image()) out.image = FromProto(in.image());
  out.timestamp_ms = in.timestamp_ms();
  out.frame_index = in.frame_index();
  for (const auto& ext : in.extensions()) {
    if (auto decoded = FromProto(ext); decoded != nullptr) {
      out.extensions.Set(std::move(decoded));
    }
  }
  return out;
}

void ToProto(const DevicePose& in, ps_rpc::DevicePose* out) {
  if (out == nullptr) return;
  out->set_device_type(ToProto(in.device_type));
  if (in.side_type != SideType::kUndefined) {
    out->set_hand_side(ToProto(in.side_type));
  } else {
    out->clear_hand_side();
  }
  out->set_active(in.active);
  out->set_timestamp_ns(in.timestamp_ns);
  ToProto(in.position, out->mutable_position());
  ToProto(in.rotation, out->mutable_rotation());
  ToProto(in.linear, out->mutable_linear());
  ToProto(in.angular, out->mutable_angular());
  out->set_location_flags(in.location_flags);
}

DevicePose FromProto(const ps_rpc::DevicePose& in) {
  DevicePose out{};
  out.device_type = FromProto(in.device_type());
  out.side_type = in.has_hand_side() ? FromProto(in.hand_side()) : SideType::kUndefined;
  out.active = in.active();
  out.timestamp_ns = in.timestamp_ns();
  if (in.has_position()) out.position = FromProto(in.position());
  if (in.has_rotation()) out.rotation = FromProto(in.rotation());
  if (in.has_linear()) out.linear = FromProto(in.linear());
  if (in.has_angular()) out.angular = FromProto(in.angular());
  out.location_flags = in.location_flags();
  return out;
}

void ToProto(const DeviceFovInfo& in, ps_rpc::FovInfo* out) {
  if (out == nullptr) return;
  out->set_eye_side(ToProto(in.side_type));
  out->set_left(in.left);
  out->set_right(in.right);
  out->set_up(in.up);
  out->set_down(in.down);
}

DeviceFovInfo FromProto(const ps_rpc::FovInfo& in) {
  return DeviceFovInfo{
      .side_type = FromProto(in.eye_side()),
      .left = in.left(),
      .right = in.right(),
      .up = in.up(),
      .down = in.down(),
  };
}

void ToProto(const DeviceBattery& in, ps_rpc::DeviceBatteryVolume* out) {
  if (out == nullptr) return;
  out->set_device_type(ToProto(in.device_type));
  if (in.side_type != SideType::kUndefined) {
    out->set_hand_side(ToProto(in.side_type));
  } else {
    out->clear_hand_side();
  }
  out->set_active(in.active);
  out->set_battery_percent(in.battery_percent);
}

DeviceBattery FromProto(const ps_rpc::DeviceBatteryVolume& in) {
  DeviceBattery out{};
  out.device_type = FromProto(in.device_type());
  out.side_type = in.has_hand_side() ? FromProto(in.hand_side()) : SideType::kUndefined;
  out.active = in.active();
  out.battery_percent = static_cast<uint8_t>(std::clamp(in.battery_percent(), 0, 255));
  return out;
}

void ToProto(const ControllerButton& in, ps_rpc::ControllerButtonEvent* out) {
  if (out == nullptr) return;
  out->set_timestamp_ms(in.timestamp_ms);
  out->set_hand_side(ToProto(in.side_type));
  out->set_active(in.active);
  out->set_state(in.state);
  out->set_joystick_x(in.joystick_x);
  out->set_joystick_y(in.joystick_y);
  out->set_trigger_value(in.trigger_value);
  out->set_grip_value(in.grip_value);
}

ControllerButton FromProto(const ps_rpc::ControllerButtonEvent& in) {
  return ControllerButton{
      .timestamp_ms = in.timestamp_ms(),
      .side_type = FromProto(in.hand_side()),
      .active = in.active(),
      .state = in.state(),
      .joystick_x = in.joystick_x(),
      .joystick_y = in.joystick_y(),
      .trigger_value = in.trigger_value(),
      .grip_value = in.grip_value(),
  };
}

void ToProto(const ControllerState& in, ps_rpc::ControllerState* out) {
  if (out == nullptr) return;
  out->set_side_type(ToProto(in.side_type));
  out->set_active(in.active);
  out->set_battery_percent(in.battery_percent);
}

ControllerState FromProto(const ps_rpc::ControllerState& in) {
  return ControllerState{
      .side_type = FromProto(in.side_type()),
      .active = in.active(),
      .battery_percent = static_cast<uint8_t>(std::clamp(in.battery_percent(), 0, 255)),
  };
}

void ToProto(const ControllerVibration& in, ps_rpc::ControllerVibrationEvent* out) {
  if (out == nullptr) return;
  out->set_side_type(ToProto(in.side_type));
  out->set_amplitude(in.amplitude);
  out->set_duration(in.duration);
  out->set_frequency(in.frequency);
}

ControllerVibration FromProto(const ps_rpc::ControllerVibrationEvent& in) {
  return ControllerVibration{
      .side_type = FromProto(in.side_type()),
      .amplitude = in.amplitude(),
      .duration = in.duration(),
      .frequency = in.frequency(),
  };
}

void ToProto(const InputDeviceEvent& in, ps_rpc::pico_connect::InputDeviceEvent* out) {
  if (out == nullptr) return;
  out->set_type(ToProto(in.DeviceTypeEnum()));
  out->set_keycode(in.keycode);
  out->set_down(in.IsDown());
  out->mutable_relative()->set_x(in.rel_x);
  out->mutable_relative()->set_y(in.rel_y);
  out->mutable_relative()->set_z(in.rel_z);
  out->mutable_absolute()->set_x(in.abs_x);
  out->mutable_absolute()->set_y(in.abs_y);
  out->mutable_absolute()->set_z(in.abs_z);
}

InputDeviceEvent FromProto(const ps_rpc::pico_connect::InputDeviceEvent& in) {
  InputDeviceEvent out{};
  out.SetDeviceTypeEnum(FromProto(in.type()));
  out.keycode = in.keycode();
  out.SetDown(in.down());
  if (in.has_relative()) {
    out.rel_x = in.relative().x();
    out.rel_y = in.relative().y();
    out.rel_z = in.relative().z();
  }
  if (in.has_absolute()) {
    out.abs_x = in.absolute().x();
    out.abs_y = in.absolute().y();
    out.abs_z = in.absolute().z();
  }
  return out;
}

void ToProto(const ImageProcessingParam& in, ps_rpc::ImageProcessingParam* out) {
  if (out == nullptr) return;
  out->set_bright(in.bright);
  out->set_saturation(in.saturation);
  out->set_contrast(in.contrast);
  out->set_gamma(in.gamma);
  out->set_sharpening(in.sharpening);
}

ImageProcessingParam FromProto(const ps_rpc::ImageProcessingParam& in) {
  return ImageProcessingParam{
      .bright = in.bright(),
      .saturation = in.saturation(),
      .contrast = in.contrast(),
      .gamma = in.gamma(),
      .sharpening = in.sharpening(),
      .color_mode = ColorModeType::kDefault,
  };
}

}  // namespace openpico::common::cvt
