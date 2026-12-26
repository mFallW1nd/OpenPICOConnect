#include <cstdint>
#include <string>

#include <boost/asio/io_context.hpp>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pdc/pdc.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/common.pb.h"
#include "ps_rpc/streaming/hand_tracking.pb.h"
#include "ps_rpc/streaming/mr/mr.pb.h"
#include "service_detector/broadcast_message.pb.h"

#include "openpico/base/module_info.h"
#include "openpico/common/module_info.h"

namespace openpico::tests {
namespace {

TEST(ProtoSmokeTest, BroadcastMessageRoundTrip) {
  ps_service::BroadcastMessage original;
  original.set_password("PicoStreamingServiceDiscoveryBroadcast000");
  original.set_id("xre_linux_host_001");
  original.set_port(54123U);

  std::string wire;
  ASSERT_TRUE(original.SerializeToString(&wire));
  ASSERT_FALSE(wire.empty());

  ps_service::BroadcastMessage decoded;
  ASSERT_TRUE(decoded.ParseFromString(wire));
  EXPECT_EQ(decoded.password(), "PicoStreamingServiceDiscoveryBroadcast000");
  EXPECT_EQ(decoded.password().size(), 41U);
  EXPECT_EQ(decoded.id(), "xre_linux_host_001");
  EXPECT_EQ(decoded.port(), 54123U);
}

TEST(ProtoSmokeTest, ConnectPeerServiceAndClockSyncRoundTrip) {
  ps_rpc::ConnectPeerServiceReq req;
  req.mutable_device_info()->set_device_id("dev-linux-01");
  req.mutable_device_info()->set_device_name("devbox");
  req.mutable_device_info()->set_device_os_type("Linux");
  req.mutable_device_info()->set_device_version("26.04");
  req.mutable_service_info()->set_service_id("xre_devbox");
  req.mutable_service_info()->set_service_name("OpenPICOConnect");
  req.mutable_service_info()->set_service_version("2.5.6.7");
  req.mutable_service_info()->set_service_type(ps_rpc::kStreamingServiceMRExternal);
  req.set_connection_id("conn-0001");
  req.set_telemetry_trace_id("trace-0001");

  std::string wire;
  ASSERT_TRUE(req.SerializeToString(&wire));

  ps_rpc::ConnectPeerServiceReq decoded_req;
  ASSERT_TRUE(decoded_req.ParseFromString(wire));
  EXPECT_EQ(decoded_req.device_info().device_os_type(), "Linux");
  EXPECT_EQ(decoded_req.service_info().service_type(), ps_rpc::kStreamingServiceMRExternal);
  EXPECT_EQ(decoded_req.connection_id(), "conn-0001");

  ps_rpc::ClockSyncResp sync_resp;
  sync_resp.set_sequence(42U);
  sync_resp.set_t1_us(1000000);
  sync_resp.set_t2_us(1001500);
  sync_resp.set_t3_us(1001600);

  std::string sync_wire;
  ASSERT_TRUE(sync_resp.SerializeToString(&sync_wire));

  ps_rpc::ClockSyncResp decoded_sync;
  ASSERT_TRUE(decoded_sync.ParseFromString(sync_wire));
  EXPECT_EQ(decoded_sync.sequence(), 42U);
  EXPECT_EQ(decoded_sync.t1_us(), 1000000);
  EXPECT_EQ(decoded_sync.t2_us(), 1001500);
  EXPECT_EQ(decoded_sync.t3_us(), 1001600);
}

TEST(ProtoSmokeTest, SwitchEventMessageWrappingDesktopStreamingRequest) {
  ps_rpc::pico_connect::StartDisplayStreamingRequest start_req;
  start_req.set_request_id("req-42");
  auto* param = start_req.add_streaming_params();
  param->set_display_id("dp-0");
  param->mutable_resolution()->set_width(1920.0F);
  param->mutable_resolution()->set_height(1080.0F);
  param->mutable_resolution()->set_scale(1.0);
  param->set_frame_rate(90);
  param->set_bitrate_kbps(50000);

  std::string inner_wire;
  ASSERT_TRUE(start_req.SerializeToString(&inner_wire));

  ps_rpc::EventMessage envelope;
  envelope.set_event_id(7);
  // Per WP-4: Switch channels use unqualified Descriptor::name() as event_type.
  envelope.set_event_type(std::string(start_req.GetDescriptor()->name()));
  envelope.set_contents(inner_wire);

  std::string outer_wire;
  ASSERT_TRUE(envelope.SerializeToString(&outer_wire));

  ps_rpc::EventMessage decoded_env;
  ASSERT_TRUE(decoded_env.ParseFromString(outer_wire));
  EXPECT_EQ(decoded_env.event_id(), 7);
  EXPECT_EQ(decoded_env.event_type(), "StartDisplayStreamingRequest");

  ps_rpc::pico_connect::StartDisplayStreamingRequest decoded_inner;
  ASSERT_TRUE(decoded_inner.ParseFromString(decoded_env.contents()));
  ASSERT_EQ(decoded_inner.streaming_params_size(), 1);
  EXPECT_EQ(decoded_inner.streaming_params(0).display_id(), "dp-0");
  EXPECT_EQ(decoded_inner.streaming_params(0).frame_rate(), 90);
  EXPECT_EQ(decoded_inner.streaming_params(0).bitrate_kbps(), 50000);
}

TEST(ProtoSmokeTest, VideoAndAudioStreamConfigRoundTrip) {
  ps_rpc::VideoStream video;
  video.set_stream_id("vid-main");
  video.set_description("desktop-0");
  video.set_render_width(2560);
  video.set_render_height(1440);
  video.set_effective_width(2560);
  video.set_effective_height(1440);
  auto* vcfg = video.mutable_video_codec_config();
  vcfg->set_video_codec_type(ps_rpc::VideoCodecConfig::kH265);
  vcfg->set_width(2560);
  vcfg->set_height(1440);
  vcfg->set_bitrate_kbps(60000);
  vcfg->set_fps(90);
  vcfg->set_gop(90U);

  std::string video_wire;
  ASSERT_TRUE(video.SerializeToString(&video_wire));
  ps_rpc::VideoStream decoded_video;
  ASSERT_TRUE(decoded_video.ParseFromString(video_wire));
  EXPECT_EQ(decoded_video.video_codec_config().video_codec_type(),
            ps_rpc::VideoCodecConfig::kH265);
  EXPECT_EQ(decoded_video.render_width(), 2560);
  EXPECT_EQ(decoded_video.video_codec_config().fps(), 90);

  ps_rpc::AudioStream audio;
  audio.set_stream_id("aud-speaker");
  auto* acfg = audio.mutable_audio_codec_config();
  acfg->set_audio_codec_type(ps_rpc::AudioCodecConfig::kPcm);
  acfg->set_channels(2U);
  acfg->set_sample_depth(16U);
  acfg->set_sample_rate(48000U);

  std::string audio_wire;
  ASSERT_TRUE(audio.SerializeToString(&audio_wire));
  ps_rpc::AudioStream decoded_audio;
  ASSERT_TRUE(decoded_audio.ParseFromString(audio_wire));
  EXPECT_EQ(decoded_audio.audio_codec_config().audio_codec_type(), ps_rpc::AudioCodecConfig::kPcm);
  EXPECT_EQ(decoded_audio.audio_codec_config().channels(), 2U);
  EXPECT_EQ(decoded_audio.audio_codec_config().sample_depth(), 16U);
  EXPECT_EQ(decoded_audio.audio_codec_config().sample_rate(), 48000U);
}

TEST(ProtoSmokeTest, LinuxReadyEnumsAndVideoFrameExtensionTags) {
  EXPECT_EQ(static_cast<int>(ps_rpc::kVulkanMemoryFd), 20002);
  EXPECT_EQ(static_cast<int>(ps_rpc::kIOSurfaceID), 30002);
  EXPECT_EQ(static_cast<int>(ps_rpc::pico_connect::kInputDeviceKeyboardUInput), 4);

  ps_rpc::GraphicsImage img;
  img.set_image_type(ps_rpc::kVulkanMemoryFd);
  img.set_vulkan_memory_fd(42);

  std::string img_wire;
  ASSERT_TRUE(img.SerializeToString(&img_wire));
  ps_rpc::GraphicsImage decoded_img;
  ASSERT_TRUE(decoded_img.ParseFromString(img_wire));
  EXPECT_EQ(decoded_img.image_type(), ps_rpc::kVulkanMemoryFd);
  EXPECT_EQ(decoded_img.vulkan_memory_fd(), 42);

  // Verify VideoFrameExtension oneof tags match WP-1 / WP-5 (101..107).
  const auto* desc = ps_rpc::VideoFrameExtension::descriptor();
  ASSERT_NE(desc, nullptr);
  EXPECT_NE(desc->FindFieldByNumber(101), nullptr);
  ASSERT_NE(desc->FindFieldByNumber(102), nullptr);
  EXPECT_EQ(desc->FindFieldByNumber(102)->name(), "layer_info");
  EXPECT_NE(desc->FindFieldByNumber(103), nullptr);
  EXPECT_NE(desc->FindFieldByNumber(104), nullptr);
  EXPECT_NE(desc->FindFieldByNumber(105), nullptr);
  EXPECT_NE(desc->FindFieldByNumber(106), nullptr);
  EXPECT_NE(desc->FindFieldByNumber(107), nullptr);
}

TEST(ProtoSmokeTest, DesktopInputAppInfoTrackingMrAndPdcRoundTrip) {
  ps_rpc::pico_connect::InputDeviceEvent input;
  input.set_type(ps_rpc::pico_connect::kInputDeviceKeyboardUInput);
  input.set_keycode(30);  // KEY_A
  input.set_down(true);

  std::string input_wire;
  ASSERT_TRUE(input.SerializeToString(&input_wire));
  ps_rpc::pico_connect::InputDeviceEvent decoded_input;
  ASSERT_TRUE(decoded_input.ParseFromString(input_wire));
  EXPECT_EQ(decoded_input.type(), ps_rpc::pico_connect::kInputDeviceKeyboardUInput);
  EXPECT_EQ(decoded_input.keycode(), 30);
  EXPECT_TRUE(decoded_input.down());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_code(20060708);
  app_info.set_app_version_name("20.6.7.8");
  app_info.set_platform_type("Linux");
  std::string app_wire;
  ASSERT_TRUE(app_info.SerializeToString(&app_wire));
  ps_rpc::pico_connect::PICOConnectAppInfo decoded_app;
  ASSERT_TRUE(decoded_app.ParseFromString(app_wire));
  EXPECT_EQ(decoded_app.app_version_name(), "20.6.7.8");

  ps_rpc::HandAimState hand;
  hand.set_status(1U);
  hand.set_pinch_strength_index(0.75F);
  std::string hand_wire;
  ASSERT_TRUE(hand.SerializeToString(&hand_wire));
  ps_rpc::HandAimState decoded_hand;
  ASSERT_TRUE(decoded_hand.ParseFromString(hand_wire));
  EXPECT_FLOAT_EQ(decoded_hand.pinch_strength_index(), 0.75F);

  ps_rpc::CreateSenseDataProviderPICO mr_msg;
  mr_msg.set_provider(0x1234ULL);
  std::string mr_wire;
  ASSERT_TRUE(mr_msg.SerializeToString(&mr_wire));
  ps_rpc::CreateSenseDataProviderPICO decoded_mr;
  ASSERT_TRUE(decoded_mr.ParseFromString(mr_wire));
  EXPECT_EQ(decoded_mr.provider(), 0x1234ULL);

  ps_rpc::pdc::UpdateHMDStateEvent pdc_evt;
  pdc_evt.set_state_type(ps_rpc::pdc::kHMDDeviceStateConnected);
  pdc_evt.set_device_id("pico4u-01");
  std::string pdc_wire;
  ASSERT_TRUE(pdc_evt.SerializeToString(&pdc_wire));
  ps_rpc::pdc::UpdateHMDStateEvent decoded_pdc;
  ASSERT_TRUE(decoded_pdc.ParseFromString(pdc_wire));
  EXPECT_EQ(decoded_pdc.state_type(), ps_rpc::pdc::kHMDDeviceStateConnected);
  EXPECT_EQ(decoded_pdc.device_id(), "pico4u-01");
}

TEST(ProtoSmokeTest, CoreFoundationDependenciesSmoke) {
  EXPECT_EQ(openpico::base::ModuleName(), "openpico_base");
  EXPECT_EQ(openpico::common::ModuleName(), "openpico_common");

  boost::asio::io_context io;
  EXPECT_FALSE(io.stopped());

  const nlohmann::json j = {{"service", "openpico-server"}, {"port", 54000}};
  EXPECT_EQ(j.at("port").get<int>(), 54000);
  EXPECT_EQ(fmt::format("{}:{}", j.at("service").get<std::string>(), 54000),
            "openpico-server:54000");
  EXPECT_NE(spdlog::default_logger(), nullptr);
}

}  // namespace
}  // namespace openpico::tests
