#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "openpico/common/cvt.h"
#include "openpico/common/media_models.h"

namespace openpico::common::tests {
namespace {

TEST(ModelsTest, VerifiedNonZeroDefaults) {
  const VideoCodecConfig vcfg{};
  EXPECT_EQ(vcfg.bitrate_mode, VideoCodecBitRateMode::kCbr);
  EXPECT_EQ(static_cast<uint32_t>(vcfg.bitrate_mode), 2u);

  const ConnectionConfig ccfg{};
  EXPECT_EQ(ccfg.role, ConnectionRole::kClient);
  EXPECT_EQ(static_cast<uint32_t>(ccfg.role), 2u);

  const PackageConfig pcfg{};
  EXPECT_EQ(pcfg.rtp_param.payload_type, 0xFFu);

  const VideoStream vs{};
  EXPECT_EQ(vs.graphics_binding, 0xFFFFFFFFu);
  EXPECT_EQ(vs.video_codec_config.bitrate_mode, VideoCodecBitRateMode::kCbr);
  EXPECT_EQ(vs.connection_config.role, ConnectionRole::kClient);
  EXPECT_EQ(vs.package_config.rtp_param.payload_type, 0xFFu);

  const VideoFrameExtensionCodecInfo codec_ext{};
  EXPECT_EQ(codec_ext.video_full_range_flag, -1);

  const GraphicsImage img{};
  EXPECT_EQ(img.type, GraphicsImageType::kInvalid);

  const DevicePose pose{};
  EXPECT_EQ(pose.device_type, DeviceType::kUndefined);
  EXPECT_EQ(pose.side_type, SideType::kUndefined);

  const ControllerButton btn{};
  EXPECT_EQ(btn.side_type, SideType::kUndefined);
  EXPECT_TRUE(btn.IsIdle());

  ControllerButton active_btn = btn;
  active_btn.active = true;
  EXPECT_TRUE(active_btn.IsIdle());
  active_btn.trigger_value = 0.5F;
  EXPECT_FALSE(active_btn.IsIdle());

  const HttpRequest req{};
  EXPECT_EQ(req.method, HttpMethod::kGet);
  EXPECT_EQ(req.timeout_ms, 10000u);
  EXPECT_TRUE(req.follow_redirects);

  AudioStream as{};
  EXPECT_FALSE(as.SetStreamId(""));
  EXPECT_FALSE(as.SetStreamId(std::string(32, 'a')));
  EXPECT_TRUE(as.SetStreamId(std::string(31, 'a')));

  SessionParam sp{};
  EXPECT_FALSE(sp.SetSessionId(std::string(1024, 's')));
  EXPECT_TRUE(sp.SetSessionId(std::string(1023, 's')));
}

TEST(EdgeCompressionTest, CalculateCutValAndBounds) {
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, 0.5F), 200u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, 0.25F), 300u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, 0.0F), 400u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, 1.0F), 0u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, -0.1F), 0u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, std::numeric_limits<float>::quiet_NaN()),
            0u);
  EXPECT_EQ(EdgeCompressionConfig::CalculateCutVal(400u, std::numeric_limits<float>::infinity()),
            0u);

  EdgeCompressionConfig cfg{
      .original_width = 2160u,
      .original_height = 2160u,
      .edge_width = 400u,
      .edge_height = 300u,
      .compression = 0.5F,
  };
  EXPECT_TRUE(cfg.IsValid());
  EXPECT_EQ(cfg.CompressedWidth(), 2160u - 2u * 200u);
  EXPECT_EQ(cfg.CompressedHeight(), 2160u - 2u * 150u);

  cfg.compression = 1.0F;
  EXPECT_FALSE(cfg.IsValid());
  EXPECT_EQ(cfg.CompressedWidth(), 0u);
  EXPECT_EQ(cfg.CompressedHeight(), 0u);
}

TEST(VideoFrameExtensionsTest, AllTenTypesOneofTagsAndProtoRoundTrip) {
  // Verify exact WP-1 / WP-5 oneof tag mapping for all 10 extension IDs.
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kLayerInfo), 102);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kTimeStatics), 101);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kCodecInfo), std::nullopt);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kView), std::nullopt);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kDisplayInfo), 103);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kAlphaBlend), 104);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kPassthroughLayers), 105);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kDepth), 106);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kGazePoint2D), std::nullopt);
  EXPECT_EQ(ProtoOneofTagForExtension(VideoFrameExtensionType::kExternalOffscreenFrameMetadata),
            107);

  VideoFrame frame{};
  frame.image = GraphicsImage{.type = GraphicsImageType::kVulkanMemoryFd, .handle = 77u};
  frame.timestamp_ms = 123456;
  frame.frame_index = 99u;

  auto layer = std::make_unique<VideoFrameExtensionLayerInfo>();
  layer->layer_index = 2;
  layer->layer_frame_type = 1;
  layer->bounds = Bounds{.u_min = 0.0F, .u_max = 1.0F, .v_min = 0.0F, .v_max = 1.0F};
  frame.extensions.Set(std::move(layer));

  auto timing = std::make_unique<VideoFrameExtensionTimeStatics>();
  timing->pose_generated_timestamp_ns = 1000;
  timing->capture_start_timestamp_ns = 2000;
  timing->present_time_cost_ns = 3000;
  timing->gpu_render_time_ns = 4000;
  frame.extensions.Set(std::move(timing));

  // Local-only extensions (should be stored in VideoFrameExtensionList, omitted in ps_rpc proto).
  auto codec_info = std::make_unique<VideoFrameExtensionCodecInfo>();
  codec_info->codec_type = VideoCodecType::kH265;
  codec_info->frame_type = VideoFrameType::kKeyFrame;
  frame.extensions.Set(std::move(codec_info));

  auto view = std::make_unique<VideoFrameExtensionView>();
  view->width = 1920u;
  view->height = 1080u;
  frame.extensions.Set(std::move(view));

  auto disp = std::make_unique<VideoFrameExtensionDisplayInfo>();
  disp->display_id = "dp-virtual-0";
  frame.extensions.Set(std::move(disp));

  auto alpha = std::make_unique<VideoFrameExtensionAlphaBlend>();
  alpha->environment_blend_mode = 3;
  alpha->use_alpha_blend_fb_extension = true;
  frame.extensions.Set(std::move(alpha));

  auto pt = std::make_unique<VideoFrameExtensionPassthroughLayers>();
  pt->passthroughlayers = {10u, 20u};
  frame.extensions.Set(std::move(pt));

  auto depth = std::make_unique<VideoFrameExtensionDepth>();
  depth->near_z = 0.1F;
  depth->far_z = 10.0F;
  depth->rawdata = {0xAAu, 0xBBu};
  frame.extensions.Set(std::move(depth));

  auto gaze = std::make_unique<VideoFrameExtensionGazePoint2D>();
  gaze->x = 0.5F;
  gaze->y = 0.4F;
  frame.extensions.Set(std::move(gaze));

  auto offscreen = std::make_unique<VideoFrameExtensionExternalOffscreenFrameMetadata>();
  offscreen->left_view_pose_matrix[0] = 1.0F;
  offscreen->right_view_pose_matrix[15] = 1.0F;
  offscreen->depth_meters = 2.5F;
  offscreen->producer_version = 7u;
  offscreen->ptw_single_point_valid = true;
  frame.extensions.Set(std::move(offscreen));

  EXPECT_EQ(frame.extensions.Size(), 10u);

  // Verify deep copy preserves all 10 extensions.
  const VideoFrameExtensionList cloned = frame.extensions;
  EXPECT_EQ(cloned.Size(), 10u);
  ASSERT_NE(cloned.Find<VideoFrameExtensionView>(), nullptr);
  EXPECT_EQ(cloned.Find<VideoFrameExtensionView>()->width, 1920u);

  // Proto round-trip serializes exactly the 7 proto-mapped extensions (tags 101..107).
  ps_rpc::VideoFrame pb_frame;
  cvt::ToProto(frame, &pb_frame);
  EXPECT_EQ(pb_frame.extensions_size(), 7);

  const VideoFrame decoded = cvt::FromProto(pb_frame);
  EXPECT_EQ(decoded.image, frame.image);
  EXPECT_EQ(decoded.timestamp_ms, 123456);
  EXPECT_EQ(decoded.frame_index, 99u);
  EXPECT_EQ(decoded.extensions.Size(), 7u);

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionLayerInfo>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionLayerInfo>()->layer_index, 2);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionLayerInfo>()->layer_frame_type, 1);

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionTimeStatics>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionTimeStatics>()->gpu_render_time_ns, 4000);

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionDisplayInfo>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionDisplayInfo>()->display_id, "dp-virtual-0");

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionAlphaBlend>(), nullptr);
  EXPECT_TRUE(
      decoded.extensions.Find<VideoFrameExtensionAlphaBlend>()->use_alpha_blend_fb_extension);

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionPassthroughLayers>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionPassthroughLayers>()->passthroughlayers,
            (std::vector<uint64_t>{10u, 20u}));

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionDepth>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionDepth>()->rawdata,
            (std::vector<uint8_t>{0xAAu, 0xBBu}));

  ASSERT_NE(decoded.extensions.Find<VideoFrameExtensionExternalOffscreenFrameMetadata>(), nullptr);
  EXPECT_FLOAT_EQ(
      decoded.extensions.Find<VideoFrameExtensionExternalOffscreenFrameMetadata>()->depth_meters,
      2.5F);

  // Local-only extensions must not appear after proto round-trip.
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionCodecInfo>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionView>(), nullptr);
  EXPECT_EQ(decoded.extensions.Find<VideoFrameExtensionGazePoint2D>(), nullptr);

  // Idempotency on reused protobuf out objects (no duplicate appends or stale fields).
  cvt::ToProto(frame, &pb_frame);
  EXPECT_EQ(pb_frame.extensions_size(), 7);

  ps_rpc::VideoFrameExtension reused_ext;
  VideoFrameExtensionPassthroughLayers pt2;
  pt2.passthroughlayers = {1u, 2u};
  ASSERT_TRUE(cvt::ToProto(pt2, &reused_ext));
  ASSERT_TRUE(cvt::ToProto(pt2, &reused_ext));
  EXPECT_EQ(reused_ext.passthroughlayers().passthroughlayer_size(), 2);

  VideoFrameExtensionView local_only;
  EXPECT_FALSE(cvt::ToProto(local_only, &reused_ext));
  EXPECT_EQ(reused_ext.extension_case(), ps_rpc::VideoFrameExtension::EXTENSION_NOT_SET);

  ps_rpc::GraphicsImage reused_img;
  cvt::ToProto(GraphicsImage{.type = GraphicsImageType::kVulkanMemoryFd, .handle = 77u},
               &reused_img);
  EXPECT_EQ(reused_img.image_case(), ps_rpc::GraphicsImage::kVulkanMemoryFd);
  cvt::ToProto(GraphicsImage{.type = GraphicsImageType::kInvalid, .handle = 0u}, &reused_img);
  EXPECT_EQ(reused_img.image_case(), ps_rpc::GraphicsImage::IMAGE_NOT_SET);
}

}  // namespace
}  // namespace openpico::common::tests
