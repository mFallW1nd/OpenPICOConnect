#include <gtest/gtest.h>

#include "openpico/common/cvt.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/types.h"

namespace openpico::common::tests {
namespace {

TEST(EnumsAndCvtTest, PlusOneShiftedDeviceType) {
  EXPECT_EQ(static_cast<int32_t>(DeviceType::kUndefined), -1);
  EXPECT_EQ(static_cast<int32_t>(DeviceType::kHead), 0);
  EXPECT_EQ(static_cast<int32_t>(DeviceType::kHandController), 1);
  EXPECT_EQ(static_cast<int32_t>(DeviceType::kView), 2);
  EXPECT_EQ(static_cast<int32_t>(DeviceType::kHeadBackup), 3);

  EXPECT_EQ(cvt::ToProto(DeviceType::kUndefined), ps_rpc::kDeviceTypeUndef);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceType::kUndefined)), 0);
  EXPECT_EQ(cvt::ToProto(DeviceType::kHead), ps_rpc::kDeviceTypeHead);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceType::kHead)), 1);
  EXPECT_EQ(cvt::ToProto(DeviceType::kHandController), ps_rpc::kDeviceTypeHandController);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceType::kHandController)), 2);
  EXPECT_EQ(cvt::ToProto(DeviceType::kView), ps_rpc::kDeviceTypeView);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceType::kView)), 3);
  EXPECT_EQ(cvt::ToProto(DeviceType::kHeadBackup), ps_rpc::kDeviceTypeHeadBackup);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceType::kHeadBackup)), 4);

  for (const auto v : {DeviceType::kUndefined, DeviceType::kHead, DeviceType::kHandController,
                       DeviceType::kView, DeviceType::kHeadBackup}) {
    EXPECT_EQ(cvt::FromProto(cvt::ToProto(v)), v);
  }
}

TEST(EnumsAndCvtTest, PlusOneShiftedSideType) {
  EXPECT_EQ(static_cast<int32_t>(SideType::kUndefined), -1);
  EXPECT_EQ(static_cast<int32_t>(SideType::kLeft), 0);
  EXPECT_EQ(static_cast<int32_t>(SideType::kRight), 1);
  EXPECT_EQ(static_cast<int32_t>(SideType::kBoth), 2);

  EXPECT_EQ(static_cast<int>(cvt::ToProto(SideType::kUndefined)), 0);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SideType::kLeft)), 1);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SideType::kRight)), 2);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SideType::kBoth)), 3);

  for (const auto v : {SideType::kUndefined, SideType::kLeft, SideType::kRight, SideType::kBoth}) {
    EXPECT_EQ(cvt::FromProto(cvt::ToProto(v)), v);
  }
}

TEST(EnumsAndCvtTest, PlusOneShiftedTrackingOriginAndSessionState) {
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceTrackingOrigin::kUndefined)), 0);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceTrackingOrigin::kEyeLevel)), 1);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceTrackingOrigin::kFloorLevel)), 2);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(DeviceTrackingOrigin::kStageLevel)), 3);
  for (const auto v : {DeviceTrackingOrigin::kUndefined, DeviceTrackingOrigin::kEyeLevel,
                       DeviceTrackingOrigin::kFloorLevel, DeviceTrackingOrigin::kStageLevel}) {
    EXPECT_EQ(cvt::FromProto(cvt::ToProto(v)), v);
  }

  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kUndefined)), 0);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kIdle)), 1);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kTrying)), 2);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kReady)), 3);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kFinished)), 4);
  EXPECT_EQ(static_cast<int>(cvt::ToProto(SessionStateType::kError)), 5);
  for (const auto v :
       {SessionStateType::kUndefined, SessionStateType::kIdle, SessionStateType::kTrying,
        SessionStateType::kReady, SessionStateType::kFinished, SessionStateType::kError}) {
    EXPECT_EQ(cvt::FromProto(cvt::ToProto(v)), v);
  }
}

TEST(EnumsAndCvtTest, IdentityEnumsAndStringTables) {
  EXPECT_EQ(ReverseDirection(Direction::kSend), Direction::kReceive);
  EXPECT_EQ(ReverseDirection(Direction::kReceive), Direction::kSend);
  EXPECT_EQ(ReverseDirection(Direction::kSendAndReceive), Direction::kSendAndReceive);
  EXPECT_EQ(ReverseDirection(Direction::kUndefined), Direction::kUndefined);

  EXPECT_EQ(ToString(ConnectionType::kUdp), "Udp");
  EXPECT_EQ(ToString(ConnectionType::kTcp), "Tcp");
  EXPECT_EQ(ToString(ConnectionType::kUsb), "Usb");
  EXPECT_EQ(ToString(ConnectionType::kUndefined), "Undefined");
  EXPECT_EQ(ConnectionTypeFromString("Usb"), ConnectionType::kUsb);

  EXPECT_EQ(ToString(SessionStateType::kIdle), "kIdle");
  EXPECT_EQ(ToString(SessionStateType::kReady), "kReady");
  EXPECT_EQ(ToString(ColorModeType::kRec2020), "kREC2020");
  EXPECT_EQ(ToString(ColorModeType::kHsv1_4), "kHSV1_4");
  EXPECT_EQ(ToString(AudioOutputType::kHmd), "HMD");
  EXPECT_EQ(ToString(AudioOutputType::kComputer), "Computer");
  EXPECT_EQ(ToString(AudioOutputType::kHmdAndComputer), "HMDAndComputer");
  EXPECT_EQ(AudioOutputTypeFromString("hmd"), AudioOutputType::kHmd);
  EXPECT_EQ(AudioOutputTypeFromString("pc"), AudioOutputType::kComputer);
  EXPECT_EQ(AudioOutputTypeFromString("both"), AudioOutputType::kHmdAndComputer);
  EXPECT_EQ(ToString(PicoConnectConnectState::kPermitted), "kPermitted");

  EXPECT_EQ(cvt::ToProto(GraphicsImageType::kVulkanMemoryFd), ps_rpc::kVulkanMemoryFd);
  EXPECT_EQ(cvt::FromProto(ps_rpc::kVulkanMemoryFd), GraphicsImageType::kVulkanMemoryFd);
  EXPECT_EQ(cvt::ToProto(GraphicsImageType::kIosurfaceId), ps_rpc::kIOSurfaceID);
  EXPECT_EQ(cvt::ToProto(GraphicsImageType::kInvalid), ps_rpc::kOpenGLESTexture);
  EXPECT_EQ(cvt::ToProto(InputDeviceType::kKeyboardUInput),
            ps_rpc::pico_connect::kInputDeviceKeyboardUInput);
  EXPECT_EQ(cvt::FromProto(ps_rpc::pico_connect::kInputDeviceKeyboardUInput),
            InputDeviceType::kKeyboardUInput);
}

TEST(EnumsAndCvtTest, CompositeMessageRoundTrips) {
  // Result
  ps_rpc::Result pb_res;
  cvt::ToProto(errors::service::kAccessDenied.ToResult(), &pb_res);
  EXPECT_EQ(static_cast<uint32_t>(pb_res.result_code()), 0x10000428u);
  EXPECT_EQ(cvt::FromProto(pb_res), errors::service::kAccessDenied);

  // DeviceInfo (including Android ID masking in ToString)
  DeviceInfo android_dev{
      .device_id = "ABCDEF123456",
      .device_name = "PICO 4 Ultra",
      .device_os_type = "Android",
      .device_version = "5.12.0",
  };
  EXPECT_NE(android_dev.ToString().find("AB****56"), std::string::npos);
  ps_rpc::DeviceInfo pb_dev;
  cvt::ToProto(android_dev, &pb_dev);
  EXPECT_EQ(cvt::FromProto(pb_dev), android_dev);

  // SessionParam with video, audio, event & UDP probe
  SessionParam sp{};
  ASSERT_TRUE(sp.SetSessionId("sess-01"));
  ASSERT_TRUE(sp.SetDescription("desktop-session"));
  sp.connection_type = ConnectionType::kTcp;
  sp.has_udp_probe = true;
  sp.udp_probe = UdpProbeParam{.port = 55000u, .nonce = 0x123456789ABCDEF0ULL, .version = 1u};

  AudioStream as{};
  ASSERT_TRUE(as.SetStreamId("aud0"));
  as.audio_codec_config =
      AudioCodecConfig{.codec_type = AudioCodecType::kPcm, .channels = 2u, .sample_depth = 16u,
                       .sample_rate = 48000u};
  as.connection_config.connection_type = ConnectionType::kTcp;
  as.connection_config.channel = 2u;
  as.package_config.package_type = PackageType::kRaw;
  sp.audio_streams.push_back(as);

  VideoStream vs{};
  ASSERT_TRUE(vs.SetStreamId("vid0"));
  vs.description = "display-0";
  vs.video_codec_config.codec_type = VideoCodecType::kH265;
  vs.video_codec_config.width = 2560;
  vs.video_codec_config.height = 1440;
  vs.video_codec_config.fps = 90;
  vs.video_codec_config.bit_depth = VideoBitDepth::k10Bit;
  vs.package_config.package_type = PackageType::kDynamicExtension;
  vs.render_width = 2560;
  vs.render_height = 1440;
  vs.alpha_extension = true;
  sp.video_streams.push_back(vs);

  ps_rpc::SessionParam pb_sp;
  cvt::ToProto(sp, &pb_sp);
  const SessionParam decoded_sp = cvt::FromProto(pb_sp);
  EXPECT_EQ(decoded_sp, sp);

  // DevicePose optional hand_side handling
  DevicePose head_pose{};
  head_pose.device_type = DeviceType::kHead;
  head_pose.side_type = SideType::kUndefined;
  head_pose.active = true;
  head_pose.timestamp_ns = 999999;
  ps_rpc::DevicePose pb_pose;
  cvt::ToProto(head_pose, &pb_pose);
  EXPECT_FALSE(pb_pose.has_hand_side());
  EXPECT_EQ(pb_pose.device_type(), ps_rpc::kDeviceTypeHead);
  EXPECT_EQ(cvt::FromProto(pb_pose), head_pose);

  // InputDeviceEvent
  InputDeviceEvent ev{};
  ev.SetDeviceTypeEnum(InputDeviceType::kKeyboardUInput);
  ev.keycode = 30;
  ev.SetDown(true);
  ev.rel_x = 1.5F;
  ev.abs_y = 0.25F;
  ps_rpc::pico_connect::InputDeviceEvent pb_ev;
  cvt::ToProto(ev, &pb_ev);
  EXPECT_EQ(cvt::FromProto(pb_ev), ev);

  // DeviceFovInfo, DeviceBattery, ControllerButton, ControllerState, ControllerVibration, ImageParam
  const DeviceFovInfo fov{
      .side_type = SideType::kLeft, .left = -0.8F, .right = 0.8F, .up = 0.7F, .down = -0.7F};
  ps_rpc::FovInfo pb_fov;
  cvt::ToProto(fov, &pb_fov);
  EXPECT_EQ(pb_fov.eye_side(), ps_rpc::kSideLeft);
  EXPECT_EQ(cvt::FromProto(pb_fov), fov);

  const DeviceBattery batt{
      .active = true,
      .battery_percent = 87u,
      .device_type = DeviceType::kHandController,
      .side_type = SideType::kRight,
  };
  ps_rpc::DeviceBatteryVolume pb_batt;
  cvt::ToProto(batt, &pb_batt);
  EXPECT_EQ(pb_batt.device_type(), ps_rpc::kDeviceTypeHandController);
  ASSERT_TRUE(pb_batt.has_hand_side());
  EXPECT_EQ(pb_batt.hand_side(), ps_rpc::kSideRight);
  EXPECT_EQ(cvt::FromProto(pb_batt), batt);

  const ControllerButton btn{
      .timestamp_ms = 5000,
      .side_type = SideType::kLeft,
      .active = true,
      .state = 0x12u,
      .joystick_x = 0.25F,
      .joystick_y = -0.5F,
      .trigger_value = 0.8F,
      .grip_value = 0.4F,
  };
  ps_rpc::ControllerButtonEvent pb_btn;
  cvt::ToProto(btn, &pb_btn);
  EXPECT_EQ(cvt::FromProto(pb_btn), btn);

  const ControllerState cstate{
      .side_type = SideType::kRight, .active = true, .battery_percent = 95u};
  ps_rpc::ControllerState pb_cstate;
  cvt::ToProto(cstate, &pb_cstate);
  EXPECT_EQ(cvt::FromProto(pb_cstate), cstate);

  const ControllerVibration vib{
      .side_type = SideType::kBoth, .amplitude = 0.6F, .duration = 0.2F, .frequency = 160.0F};
  ps_rpc::ControllerVibrationEvent pb_vib;
  cvt::ToProto(vib, &pb_vib);
  EXPECT_EQ(cvt::FromProto(pb_vib), vib);

  const ImageProcessingParam img_param{
      .bright = 0.5F,
      .saturation = 1.1F,
      .contrast = 1.0F,
      .gamma = 0.9F,
      .sharpening = 0.75F,
      .color_mode = ColorModeType::kDefault,
  };
  ps_rpc::ImageProcessingParam pb_img_param;
  cvt::ToProto(img_param, &pb_img_param);
  EXPECT_EQ(cvt::FromProto(pb_img_param), img_param);

  // Reused-message idempotency for SessionParam, DevicePose, and DeviceBattery.
  cvt::ToProto(sp, &pb_sp);
  EXPECT_EQ(pb_sp.audio_streams_size(), 1);
  EXPECT_EQ(pb_sp.video_streams_size(), 1);
  SessionParam sp_no_probe = sp;
  sp_no_probe.has_udp_probe = false;
  cvt::ToProto(sp_no_probe, &pb_sp);
  EXPECT_FALSE(pb_sp.has_udp_probe());
  EXPECT_EQ(pb_sp.audio_streams_size(), 1);

  DevicePose ctrl_pose = head_pose;
  ctrl_pose.side_type = SideType::kLeft;
  cvt::ToProto(ctrl_pose, &pb_pose);
  ASSERT_TRUE(pb_pose.has_hand_side());
  cvt::ToProto(head_pose, &pb_pose);
  EXPECT_FALSE(pb_pose.has_hand_side());

  DeviceBattery head_batt = batt;
  head_batt.side_type = SideType::kUndefined;
  cvt::ToProto(head_batt, &pb_batt);
  EXPECT_FALSE(pb_batt.has_hand_side());
}

}  // namespace
}  // namespace openpico::common::tests
