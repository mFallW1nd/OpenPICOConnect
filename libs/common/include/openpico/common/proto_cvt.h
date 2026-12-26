#pragma once

#include <optional>

#include "ps_rpc/common.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/common.pb.h"

#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/common/video_frame.h"
#include "openpico/common/video_frame_extensions.h"

namespace openpico::common::cvt {

// -----------------------------------------------------------------------------
// +1 SHIFTED Enums (PIT-WIRE-01 single source of truth)
// -----------------------------------------------------------------------------
ps_rpc::DeviceType ToProto(DeviceType v) noexcept;
DeviceType FromProto(ps_rpc::DeviceType v) noexcept;

ps_rpc::SideType ToProto(SideType v) noexcept;
SideType FromProto(ps_rpc::SideType v) noexcept;

ps_rpc::DeviceTrackingOriginEvent::TrackingOriginLevelType ToProto(DeviceTrackingOrigin v) noexcept;
DeviceTrackingOrigin FromProto(
    ps_rpc::DeviceTrackingOriginEvent::TrackingOriginLevelType v) noexcept;

ps_rpc::SessionState ToProto(SessionStateType v) noexcept;
SessionStateType FromProto(ps_rpc::SessionState v) noexcept;

// -----------------------------------------------------------------------------
// 1:1 Identity Enums
// -----------------------------------------------------------------------------
ps_rpc::ConnectionType ToProto(ConnectionType v) noexcept;
ConnectionType FromProto(ps_rpc::ConnectionType v) noexcept;

ps_rpc::Direction ToProto(Direction v) noexcept;
Direction FromProto(ps_rpc::Direction v) noexcept;

ps_rpc::PackageConfig::PackageType ToProto(PackageType v) noexcept;
PackageType FromProto(ps_rpc::PackageConfig::PackageType v) noexcept;

ps_rpc::AudioCodecConfig::AudioCodecType ToProto(AudioCodecType v) noexcept;
AudioCodecType FromProto(ps_rpc::AudioCodecConfig::AudioCodecType v) noexcept;

ps_rpc::VideoCodecConfig::VideoCodecType ToProto(VideoCodecType v) noexcept;
VideoCodecType FromProto(ps_rpc::VideoCodecConfig::VideoCodecType v) noexcept;

ps_rpc::VideoCodecConfig::VideoBitDepth ToProto(VideoBitDepth v) noexcept;
VideoBitDepth FromProto(ps_rpc::VideoCodecConfig::VideoBitDepth v) noexcept;

ps_rpc::StreamingServiceType ToProto(StreamingServiceType v) noexcept;
StreamingServiceType FromProto(ps_rpc::StreamingServiceType v) noexcept;

ps_rpc::GraphicsImageType ToProto(GraphicsImageType v) noexcept;
GraphicsImageType FromProto(ps_rpc::GraphicsImageType v) noexcept;

ps_rpc::pico_connect::InputDeviceType ToProto(InputDeviceType v) noexcept;
InputDeviceType FromProto(ps_rpc::pico_connect::InputDeviceType v) noexcept;

// -----------------------------------------------------------------------------
// Composite Wire Converters
// -----------------------------------------------------------------------------
void ToProto(const Result& in, ps_rpc::Result* out);
Result FromProto(const ps_rpc::Result& in);

void ToProto(const DeviceInfo& in, ps_rpc::DeviceInfo* out);
DeviceInfo FromProto(const ps_rpc::DeviceInfo& in);

void ToProto(const ServiceInfo& in, ps_rpc::ServiceInfo* out);
ServiceInfo FromProto(const ps_rpc::ServiceInfo& in);

void ToProto(const Vector& in, ps_rpc::Vector* out);
Vector FromProto(const ps_rpc::Vector& in);

void ToProto(const Quaternion& in, ps_rpc::Quaternion* out);
Quaternion FromProto(const ps_rpc::Quaternion& in);

void ToProto(const Pose& in, ps_rpc::Pose* out);
Pose FromProto(const ps_rpc::Pose& in);

void ToProto(const MotionParam& in, ps_rpc::MotionParam* out);
MotionParam FromProto(const ps_rpc::MotionParam& in);

void ToProto(const Bounds& in, ps_rpc::Bounds* out);
Bounds FromProto(const ps_rpc::Bounds& in);

void ToProto(const GraphicsImage& in, ps_rpc::GraphicsImage* out);
GraphicsImage FromProto(const ps_rpc::GraphicsImage& in);

void ToProto(const AudioCodecConfig& in, ps_rpc::AudioCodecConfig* out);
AudioCodecConfig FromProto(const ps_rpc::AudioCodecConfig& in);

void ToProto(const VideoCodecConfig& in, ps_rpc::VideoCodecConfig* out);
VideoCodecConfig FromProto(const ps_rpc::VideoCodecConfig& in);

void ToProto(const ConnectionConfig& in, ps_rpc::ConnectionConfig* out);
ConnectionConfig FromProto(const ps_rpc::ConnectionConfig& in);

void ToProto(const PackageConfig& in, ps_rpc::PackageConfig* out);
PackageConfig FromProto(const ps_rpc::PackageConfig& in);

void ToProto(const AudioStream& in, ps_rpc::AudioStream* out);
AudioStream FromProto(const ps_rpc::AudioStream& in);

void ToProto(const VideoStream& in, ps_rpc::VideoStream* out);
VideoStream FromProto(const ps_rpc::VideoStream& in);

void ToProto(const EventStreamConfig& in, ps_rpc::EventStream* out);
EventStreamConfig FromProto(const ps_rpc::EventStream& in);

void ToProto(const UdpProbeParam& in, ps_rpc::UdpProbeParam* out);
UdpProbeParam FromProto(const ps_rpc::UdpProbeParam& in);

void ToProto(const SessionParam& in, ps_rpc::SessionParam* out);
SessionParam FromProto(const ps_rpc::SessionParam& in);

// Returns true if extension has a ps_rpc oneof representation (tags 101..107);
// returns false for local-only extensions (CodecInfo=3, View=4, GazePoint2D=9).
bool ToProto(const VideoFrameExtension& in, ps_rpc::VideoFrameExtension* out);
std::unique_ptr<VideoFrameExtension> FromProto(const ps_rpc::VideoFrameExtension& in);

void ToProto(const VideoFrame& in, ps_rpc::VideoFrame* out);
VideoFrame FromProto(const ps_rpc::VideoFrame& in);

void ToProto(const DevicePose& in, ps_rpc::DevicePose* out);
DevicePose FromProto(const ps_rpc::DevicePose& in);

void ToProto(const DeviceFovInfo& in, ps_rpc::FovInfo* out);
DeviceFovInfo FromProto(const ps_rpc::FovInfo& in);

void ToProto(const DeviceBattery& in, ps_rpc::DeviceBatteryVolume* out);
DeviceBattery FromProto(const ps_rpc::DeviceBatteryVolume& in);

void ToProto(const ControllerButton& in, ps_rpc::ControllerButtonEvent* out);
ControllerButton FromProto(const ps_rpc::ControllerButtonEvent& in);

void ToProto(const ControllerState& in, ps_rpc::ControllerState* out);
ControllerState FromProto(const ps_rpc::ControllerState& in);

void ToProto(const ControllerVibration& in, ps_rpc::ControllerVibrationEvent* out);
ControllerVibration FromProto(const ps_rpc::ControllerVibrationEvent& in);

void ToProto(const InputDeviceEvent& in, ps_rpc::pico_connect::InputDeviceEvent* out);
InputDeviceEvent FromProto(const ps_rpc::pico_connect::InputDeviceEvent& in);

void ToProto(const ImageProcessingParam& in, ps_rpc::ImageProcessingParam* out);
ImageProcessingParam FromProto(const ps_rpc::ImageProcessingParam& in);

}  // namespace openpico::common::cvt
