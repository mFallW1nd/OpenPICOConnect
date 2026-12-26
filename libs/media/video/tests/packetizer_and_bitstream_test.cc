#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/video_frame.h"
#include "openpico/common/video_frame_extensions.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/mesh_utils.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_packetizer.h"

namespace openpico::media::video {
namespace {

std::vector<std::byte> Bytes(std::initializer_list<uint8_t> init) {
  std::vector<std::byte> out;
  out.reserve(init.size());
  for (uint8_t b : init) out.push_back(static_cast<std::byte>(b));
  return out;
}

TEST(VideoPacketizerTest, ControlPacketRoundTripAndValidation) {
  const auto pkt = SerializeControlPacket(kControlPacketTypeKeyframeRequest);
  EXPECT_EQ(pkt[0], std::byte{0xBD});
  EXPECT_EQ(pkt[1], std::byte{0x01});
  EXPECT_EQ(ParseControlPacket(pkt), kControlPacketTypeKeyframeRequest);

  EXPECT_EQ(ParseControlPacket(Bytes({0xBD})), kControlPacketTypeInvalid);
  EXPECT_EQ(ParseControlPacket(Bytes({0xBC, 0x01})), kControlPacketTypeInvalid);
  EXPECT_EQ(ParseControlPacket(Bytes({0xBD, 0x02})), kControlPacketTypeInvalid);
  EXPECT_EQ(ParseControlPacket(Bytes({0xBD, 0x00})), kControlPacketTypeInvalid);
}

TEST(VideoPacketizerTest, RawPacketRoundTripAndTruncation) {
  common::VideoFrame frame{};
  frame.frame_index = 0x12345678U;
  frame.data = Bytes({0x00, 0x00, 0x00, 0x01, 0x65, 0xAA, 0xBB});

  const auto wire = SerializeVideoPacket(common::PackageType::kRaw, frame);
  ASSERT_EQ(wire.size(), 4U + frame.data.size());
  EXPECT_EQ(wire[0], std::byte{0x12});
  EXPECT_EQ(wire[1], std::byte{0x34});
  EXPECT_EQ(wire[2], std::byte{0x56});
  EXPECT_EQ(wire[3], std::byte{0x78});

  ReceivedFrameTiming timing{};
  auto parsed = DeserializeVideoPacket(common::PackageType::kRaw, wire, &timing);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->frame_index, 0x12345678U);
  EXPECT_EQ(parsed->data, frame.data);
  EXPECT_TRUE(timing.valid);
  EXPECT_EQ(timing.bitstream_bytes, frame.data.size());

  auto truncated = DeserializeVideoPacket(common::PackageType::kRaw, Bytes({0x00, 0x01, 0x02}));
  EXPECT_FALSE(truncated.has_value());
}

TEST(VideoPacketizerTest, DynamicPacket60ByteMixedEndianLayoutAndGpuTimeQuirk) {
  common::VideoFrame frame{};
  frame.frame_index = 42U;
  frame.data = Bytes({0x00, 0x00, 0x00, 0x01, 0x65});

  auto li = std::make_unique<common::VideoFrameExtensionLayerInfo>();
  li->pose.orientation = {0.25F, -0.5F, 0.75F, 1.0F};
  li->pose.position = {1.5F, -2.25F, 3.75F};
  frame.extensions.Set(std::move(li));

  auto gp = std::make_unique<common::VideoFrameExtensionGazePoint2D>();
  gp->x = 0.42F;
  gp->y = 0.68F;
  frame.extensions.Set(std::move(gp));

  auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  ts->pose_generated_timestamp_ns = 0x0102030405060708LL;
  ts->capture_start_timestamp_ns = 1000000000LL;  // 1000 ms
  ts->gpu_render_time_ns = 7;  // Exercises verified upstream raw u32 truncation quirk
  frame.extensions.Set(std::move(ts));

  auto ci = std::make_unique<common::VideoFrameExtensionCodecInfo>();
  ci->start_timestamp_ms = 1012;
  ci->finish_timestamp_ms = 1019;
  frame.extensions.Set(std::move(ci));

  const auto wire = SerializeVideoPacket(common::PackageType::kDynamic, frame);
  ASSERT_EQ(wire.size(), kDynamicVideoHeaderSize + frame.data.size());

  // Verify big-endian frame_index at offset 0x00.
  EXPECT_EQ(wire[0], std::byte{0x00});
  EXPECT_EQ(wire[3], std::byte{42});

  // Verify little-endian IEEE-754 float at offset 0x04 (orientation.x = 0.25F = 0x3e800000).
  const uint32_t expected_f = std::bit_cast<uint32_t>(0.25F);
  EXPECT_EQ(static_cast<uint8_t>(wire[4]), static_cast<uint8_t>(expected_f & 0xFFU));
  EXPECT_EQ(static_cast<uint8_t>(wire[7]), static_cast<uint8_t>((expected_f >> 24U) & 0xFFU));

  // Verify big-endian pose_generated_tm_ns at offset 0x28..0x2F.
  EXPECT_EQ(wire[0x28], std::byte{0x01});
  EXPECT_EQ(wire[0x2F], std::byte{0x08});

  ReceivedFrameTiming timing{};
  auto parsed = DeserializeVideoPacket(common::PackageType::kDynamic, wire, &timing);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->frame_index, 42U);
  EXPECT_EQ(parsed->data, frame.data);

  const auto* out_li = parsed->extensions.Find<common::VideoFrameExtensionLayerInfo>();
  ASSERT_NE(out_li, nullptr);
  EXPECT_FLOAT_EQ(out_li->pose.orientation.x, 0.25F);
  EXPECT_FLOAT_EQ(out_li->pose.orientation.w, 1.0F);
  EXPECT_FLOAT_EQ(out_li->pose.position.z, 3.75F);

  const auto* out_gp = parsed->extensions.Find<common::VideoFrameExtensionGazePoint2D>();
  ASSERT_NE(out_gp, nullptr);
  EXPECT_FLOAT_EQ(out_gp->x, 0.42F);
  EXPECT_FLOAT_EQ(out_gp->y, 0.68F);

  const auto* out_ts = parsed->extensions.Find<common::VideoFrameExtensionTimeStatics>();
  ASSERT_NE(out_ts, nullptr);
  EXPECT_EQ(out_ts->pose_generated_timestamp_ns, 0x0102030405060708LL);
  EXPECT_EQ(out_ts->gpu_render_time_ns, 7000000LL);

  EXPECT_TRUE(timing.valid);
  EXPECT_EQ(timing.pre_encode_ms, 12);
  EXPECT_EQ(timing.encode_duration_ms, 7);
  EXPECT_EQ(timing.gpu_render_ms, 7);

  // Dynamic receiver strictly requires > 60 bytes (at least 1 bitstream byte).
  auto header_only = DeserializeVideoPacket(
      common::PackageType::kDynamic, std::span<const std::byte>(wire.data(), 60U));
  EXPECT_FALSE(header_only.has_value());
}

TEST(VideoPacketizerTest, DynamicPacketGuardsUnsetCaptureTimestamp) {
  common::VideoFrame frame{};
  frame.frame_index = 7U;
  frame.data = Bytes({0x00, 0x00, 0x00, 0x01, 0x65});

  auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  ts->pose_generated_timestamp_ns = 1700000000123456789LL;
  ts->capture_start_timestamp_ns = 0;  // Unset on desktop ingress (must NOT underflow/overflow!)
  frame.extensions.Set(std::move(ts));

  auto ci = std::make_unique<common::VideoFrameExtensionCodecInfo>();
  ci->start_timestamp_ms = 1700000000120LL;
  ci->finish_timestamp_ms = 1700000000125LL;
  frame.extensions.Set(std::move(ci));

  const auto wire = SerializeVideoPacket(common::PackageType::kDynamic, frame);
  ASSERT_EQ(wire.size(), kDynamicVideoHeaderSize + frame.data.size());

  ReceivedFrameTiming timing{};
  auto parsed = DeserializeVideoPacket(common::PackageType::kDynamic, wire, &timing);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(timing.valid);
  EXPECT_EQ(timing.pre_encode_ms, 0);
  EXPECT_EQ(timing.encode_duration_ms, 5);
  EXPECT_EQ(timing.pose_generated_tm_ns, 1700000000123456789LL);

  // Also verify kDynamicExtension deserializer guards capture_start_timestamp_ns == 0.
  const auto ext_wire = SerializeVideoPacket(common::PackageType::kDynamicExtension, frame);
  ReceivedFrameTiming ext_timing{};
  auto ext_parsed =
      DeserializeVideoPacket(common::PackageType::kDynamicExtension, ext_wire, &ext_timing, true);
  ASSERT_TRUE(ext_parsed.has_value());
  EXPECT_TRUE(ext_timing.valid);
  EXPECT_EQ(ext_timing.pre_encode_ms, 0);
  EXPECT_EQ(ext_timing.encode_duration_ms, 5);

  // Negative pre-encode delta (skewed capture clock ahead of encode start) clamps to 0.
  auto skewed = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  skewed->pose_generated_timestamp_ns = 2000000000LL;
  skewed->capture_start_timestamp_ns = 1700000000500LL * 1000000LL;
  frame.extensions.Set(std::move(skewed));
  const auto skewed_wire = SerializeVideoPacket(common::PackageType::kDynamic, frame);
  ReceivedFrameTiming skewed_timing{};
  ASSERT_TRUE(DeserializeVideoPacket(common::PackageType::kDynamic, skewed_wire, &skewed_timing)
                  .has_value());
  EXPECT_EQ(skewed_timing.pre_encode_ms, 0);
}

TEST(VideoPacketizerTest, ExtensionPacketAllSevenWireTypesAndLocalSkipAndCodecInfoStrip) {
  common::VideoFrame frame{};
  frame.frame_index = 99U;
  frame.data = Bytes({0x00, 0x00, 0x00, 0x01, 0x67, 0x64});

  auto li = std::make_unique<common::VideoFrameExtensionLayerInfo>();
  li->pose.orientation = {0.1F, 0.2F, 0.3F, 0.9F};
  li->pose.position = {4.0F, 5.0F, 6.0F};
  frame.extensions.Set(std::move(li));

  auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  ts->pose_generated_timestamp_ns = 10000000000LL;
  ts->capture_start_timestamp_ns = 10005000000LL;
  ts->gpu_render_time_ns = 4000000LL;
  frame.extensions.Set(std::move(ts));

  auto ci = std::make_unique<common::VideoFrameExtensionCodecInfo>();
  ci->start_timestamp_ms = 10010;
  ci->finish_timestamp_ms = 10016;
  frame.extensions.Set(std::move(ci));

  // Local-only extensions 4, 5, 10 MUST be skipped without incrementing extension_count.
  auto view = std::make_unique<common::VideoFrameExtensionView>();
  view->width = 1920U;
  frame.extensions.Set(std::move(view));

  auto disp = std::make_unique<common::VideoFrameExtensionDisplayInfo>();
  disp->display_id = "HDMI-A-1";
  frame.extensions.Set(std::move(disp));

  auto ab = std::make_unique<common::VideoFrameExtensionAlphaBlend>();
  ab->environment_blend_mode = 3;
  ab->composition_layer_flags = 0x15;
  ab->use_alpha_blend_fb_extension = true;
  frame.extensions.Set(std::move(ab));

  auto pl = std::make_unique<common::VideoFrameExtensionPassthroughLayers>();
  pl->passthroughlayers = {1001ULL, 2002ULL};
  frame.extensions.Set(std::move(pl));

  auto depth = std::make_unique<common::VideoFrameExtensionDepth>();
  depth->near_z = 0.1F;
  depth->far_z = 100.0F;
  depth->minz = 0.2F;
  depth->maxz = 50.0F;
  depth->rawdata = {0xDE, 0xAD, 0xBE, 0xEF};
  frame.extensions.Set(std::move(depth));

  auto gp = std::make_unique<common::VideoFrameExtensionGazePoint2D>();
  gp->x = 0.5F;
  gp->y = 0.25F;
  frame.extensions.Set(std::move(gp));

  auto ext_meta = std::make_unique<common::VideoFrameExtensionExternalOffscreenFrameMetadata>();
  ext_meta->producer_version = 7ULL;
  frame.extensions.Set(std::move(ext_meta));

  const auto wire = SerializeVideoPacket(common::PackageType::kDynamicExtension, frame);
  ASSERT_GT(wire.size(), kExtensionVideoMinHeaderSize);
  // Exactly 7 wire TLVs emitted (local-only types 4, 5, 10 excluded).
  EXPECT_EQ(static_cast<uint8_t>(wire[4]), 7U);

  // Expected payload size: 5 + 7*6 + (28 + 24 + 16 + 17 + 20 + 24 + 8) + 6 = 190 bytes.
  EXPECT_EQ(wire.size(), 5U + 42U + 137U + frame.data.size());

  ReceivedFrameTiming timing{};
  auto parsed = DeserializeVideoPacket(common::PackageType::kDynamicExtension, wire, &timing, true);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->frame_index, 99U);
  EXPECT_EQ(parsed->data, frame.data);

  // Timing extracted before stripping CodecInfo!
  EXPECT_TRUE(timing.valid);
  EXPECT_EQ(timing.pre_encode_ms, 5);
  EXPECT_EQ(timing.encode_duration_ms, 6);
  EXPECT_EQ(timing.gpu_render_ms, 4);

  // CodecInfo (type 3) MUST be stripped for decoder; local-only 4/5/10 absent.
  EXPECT_EQ(parsed->extensions.Find<common::VideoFrameExtensionCodecInfo>(), nullptr);
  EXPECT_EQ(parsed->extensions.Find<common::VideoFrameExtensionView>(), nullptr);
  EXPECT_EQ(parsed->extensions.Find<common::VideoFrameExtensionDisplayInfo>(), nullptr);
  EXPECT_EQ(parsed->extensions.Find<common::VideoFrameExtensionExternalOffscreenFrameMetadata>(),
            nullptr);

  // Remaining 6 wire extensions intact.
  ASSERT_NE(parsed->extensions.Find<common::VideoFrameExtensionLayerInfo>(), nullptr);
  ASSERT_NE(parsed->extensions.Find<common::VideoFrameExtensionTimeStatics>(), nullptr);
  const auto* out_ab = parsed->extensions.Find<common::VideoFrameExtensionAlphaBlend>();
  ASSERT_NE(out_ab, nullptr);
  EXPECT_EQ(out_ab->environment_blend_mode, 3);
  EXPECT_EQ(out_ab->composition_layer_flags, 0x15);
  EXPECT_TRUE(out_ab->use_alpha_blend_fb_extension);

  const auto* out_pl = parsed->extensions.Find<common::VideoFrameExtensionPassthroughLayers>();
  ASSERT_NE(out_pl, nullptr);
  EXPECT_EQ(out_pl->passthroughlayers, (std::vector<uint64_t>{1001ULL, 2002ULL}));

  const auto* out_depth = parsed->extensions.Find<common::VideoFrameExtensionDepth>();
  ASSERT_NE(out_depth, nullptr);
  EXPECT_FLOAT_EQ(out_depth->near_z, 0.1F);
  EXPECT_FLOAT_EQ(out_depth->far_z, 100.0F);
  EXPECT_EQ(out_depth->rawdata, (std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));

  const auto* out_gp = parsed->extensions.Find<common::VideoFrameExtensionGazePoint2D>();
  ASSERT_NE(out_gp, nullptr);
  EXPECT_FLOAT_EQ(out_gp->x, 0.5F);
  EXPECT_FLOAT_EQ(out_gp->y, 0.25F);
}

TEST(VideoPacketizerTest, RejectsRtpAndMalformedTlvs) {
  common::VideoFrame frame{};
  frame.data = Bytes({0x01, 0x02});
  EXPECT_TRUE(SerializeVideoPacket(common::PackageType::kRtp, frame).empty());

  auto rtp_res = DeserializeVideoPacket(common::PackageType::kRtp, Bytes({0x01, 0x02, 0x03, 0x04}));
  ASSERT_FALSE(rtp_res.has_value());
  EXPECT_EQ(rtp_res.error(), common::errors::engine::kNotSupported);

  // Malicious TLV claiming 0x7FFFFFFF length must be rejected safely without OOM.
  const auto bad_tlv = Bytes({0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x08, 0x7F, 0xFF, 0xFF, 0xFF});
  EXPECT_FALSE(DeserializeVideoPacket(common::PackageType::kDynamicExtension, bad_tlv).has_value());

  // Malformed LayerInfo with wrong payload length (4 instead of 28).
  const auto bad_len = Bytes(
      {0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00});
  EXPECT_FALSE(DeserializeVideoPacket(common::PackageType::kDynamicExtension, bad_len).has_value());
}

TEST(BitstreamParserTest, AnnexBConversionAndClosedRapRules) {
  // AVCC length-prefixed SPS(7) + PPS(8) + IDR(5) -> Annex-B.
  const auto avcc = Bytes({0x00, 0x00, 0x00, 0x02, 0x67, 0x64, 0x00, 0x00, 0x00, 0x02, 0x68, 0xEE,
                           0x00, 0x00, 0x00, 0x02, 0x65, 0x88});
  const auto annexb = ConvertLengthPrefixedToAnnexB(avcc);
  ASSERT_EQ(annexb.size(), avcc.size());
  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kH264, annexb));
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kH264, annexb));

  // H.264 IDR without SPS+PPS is IsKeyFrame==true, IsClosedRandomAccessPoint==false!
  const auto idr_only = Bytes({0x00, 0x00, 0x00, 0x01, 0x65, 0x88});
  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kH264, idr_only));
  EXPECT_FALSE(IsClosedRandomAccessPoint(common::VideoCodecType::kH264, idr_only));

  // PrependParameterSets turns IDR-only into a closed RAP.
  const auto sps = Bytes({0x67, 0x64});
  const auto pps = Bytes({0x68, 0xEE});
  const std::array<std::span<const std::byte>, 2> ps_list{sps, pps};
  const auto fixed = PrependParameterSets(ps_list, idr_only);
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kH264, fixed));

  // H.265 VPS(32)+SPS(33)+PPS(34)+IDR_W_RADL(19) passes; CRA(21) MUST BE REJECTED!
  const auto hevc_idr = Bytes({0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x00, 0x00, 0x00, 0x01, 0x42,
                               0x01, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0x00, 0x00, 0x00, 0x01,
                               0x26, 0x01, 0xAF});
  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kH265, hevc_idr));
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kH265, hevc_idr));

  auto hevc_cra = hevc_idr;
  hevc_cra[22] = static_cast<std::byte>(21U << 1U);  // CRA_NUT = 21
  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kH265, hevc_cra));
  EXPECT_FALSE(IsClosedRandomAccessPoint(common::VideoCodecType::kH265, hevc_cra));
}

TEST(BitstreamParserTest, Av1ParserKeyFrameStrictnessAnd32ObuCap) {
  // OBU_SEQUENCE_HEADER (type=1, size=1) + OBU_FRAME (type=6, INTRA_ONLY=0x40 -> non-strict!)
  const auto av1_intra_only = Bytes({0x0A, 0x01, 0x00, 0x32, 0x02, 0x40, 0x00});
  const Av1Parser p1(av1_intra_only);
  EXPECT_TRUE(p1.HasSequenceHeader());
  EXPECT_TRUE(p1.HasKeyFrame());
  EXPECT_FALSE(p1.HasStrictKeyFrame());
  EXPECT_FALSE(IsClosedRandomAccessPoint(common::VideoCodecType::kAv1, av1_intra_only));

  // Strict KEY_FRAME (b = 0x10 <= 0x1F) + Sequence Header -> closed RAP!
  const auto av1_strict_key = Bytes({0x0A, 0x01, 0x00, 0x32, 0x02, 0x10, 0x00});
  const Av1Parser p2(av1_strict_key);
  EXPECT_TRUE(p2.HasSequenceHeader());
  EXPECT_TRUE(p2.HasKeyFrame());
  EXPECT_TRUE(p2.HasStrictKeyFrame());
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kAv1, av1_strict_key));

  // show_existing_frame = 1 (0x80) -> NOT a keyframe.
  const auto av1_show_existing = Bytes({0x0A, 0x01, 0x00, 0x32, 0x02, 0x80, 0x00});
  EXPECT_FALSE(Av1Parser(av1_show_existing).HasKeyFrame());

  // 32 padding OBUs before sequence header -> ignored due to kAv1MaxObuScanCount == 32 cap.
  std::vector<std::byte> padded;
  for (size_t i = 0U; i < kAv1MaxObuScanCount; ++i) {
    padded.push_back(std::byte{0x7A});  // OBU_PADDING (type=15, has_size=1)
    padded.push_back(std::byte{0x00});  // size = 0
  }
  padded.push_back(std::byte{0x0A});
  padded.push_back(std::byte{0x01});
  padded.push_back(std::byte{0x00});
  EXPECT_FALSE(Av1Parser(padded).HasSequenceHeader());
}

TEST(BitstreamParserTest, H265SpsMain10AndFullRangeAcrossCodecs) {
  auto enc = CreateSoftwareFallbackEncoder();
  VideoEncoderParams p{};
  p.codec = common::VideoCodecType::kH265;
  p.bit_depth = common::VideoBitDepth::k10Bit;
  p.width = 1920U;
  p.height = 1080U;
  p.fps = 60U;
  p.full_range = true;
  ASSERT_TRUE(enc->Initialize(p).ok());

  RawVideoSurface surf{};
  surf.width = 1920U;
  surf.height = 1080U;
  auto frame = enc->Encode(surf, true);
  ASSERT_TRUE(frame.has_value());
  EXPECT_TRUE(frame->is_closed_rap);

  H265SpsInfo info{};
  ASSERT_TRUE(ParseH265SpsInfo(frame->bitstream, &info));
  EXPECT_TRUE(info.IsMain10());
  EXPECT_EQ(info.general_profile_idc, 2U);
  EXPECT_EQ(info.bit_depth_luma, 10U);
  EXPECT_EQ(info.bit_depth_chroma, 10U);
  EXPECT_EQ(info.pic_width_in_luma_samples, 1920U);
  EXPECT_EQ(info.pic_height_in_luma_samples, 1080U);
  EXPECT_EQ(info.video_full_range_flag, 1);
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kH265, frame->bitstream), 1);

  // Also verify H.264 limited range & AV1 full range parsing.
  p.codec = common::VideoCodecType::kH264;
  p.bit_depth = common::VideoBitDepth::k8Bit;
  p.full_range = false;
  ASSERT_TRUE(enc->Initialize(p).ok());
  auto f264 = enc->Encode(surf, true);
  ASSERT_TRUE(f264.has_value());
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kH264, f264->bitstream), 0);

  p.codec = common::VideoCodecType::kAv1;
  p.full_range = true;
  ASSERT_TRUE(enc->Initialize(p).ok());
  auto fav1 = enc->Encode(surf, true);
  ASSERT_TRUE(fav1.has_value());
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kAv1, fav1->bitstream), 1);

  // Crafted HEVC SPS with out-of-spec ue(v) bit_depth_luma_minus8 = 10 (> 8) must be rejected.
  // Layout after 2B NAL header (42 01): 1B vps/layers(01) + 12B PTL + 2B RBSP (AC 2F -> bd=10).
  const std::vector<std::byte> bad_sps =
      Bytes({0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x01, 0x01,
             0x01, 0x80, 0x01, 0x01, 0x01, 0x01, 0x01, 0x78, 0xAC, 0x2F});
  H265SpsInfo bad_info{};
  EXPECT_FALSE(ParseH265SpsInfo(bad_sps, &bad_info));

  // Truncated H.264 High-profile SPS hitting EOF inside ReadUe/SkipH264ScalingList (zero UB).
  const std::vector<std::byte> trunc_h264_sps =
      Bytes({0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x29, 0xAC, 0x00, 0x00});
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kH264, trunc_h264_sps), -1);

  // H.264 High-profile SPS with scaling list containing large negative se(v) delta_scale.
  const std::vector<std::byte> neg_scale_sps =
      Bytes({0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x29, 0xAA, 0xE0, 0x00, 0x20, 0x00});
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kH264, neg_scale_sps), -1);

  // Truncated AV1 OBU_SEQUENCE_HEADER hitting EOF inside uvlc() must fail cleanly.
  const std::vector<std::byte> trunc_av1 = Bytes({0x0A, 0x02, 0x00, 0x00});
  int32_t av1_fr = -1;
  EXPECT_FALSE(Av1Parser(trunc_av1).GetVideoFullRange(&av1_fr));
}

TEST(VideoPacketizerTest, AdversarialWireTimestampsAvoidSignedOverflow) {
  common::VideoFrameExtensionList exts;
  auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  ts->capture_start_timestamp_ns = std::numeric_limits<int64_t>::max();
  ts->gpu_render_time_ns = 1000000LL;
  exts.Set(std::move(ts));

  common::VideoFrameExtensionCodecInfo ci{};
  ci.codec_type = common::VideoCodecType::kH264;
  ci.frame_type = common::VideoFrameType::kKeyFrame;
  ci.start_timestamp_ms = std::numeric_limits<int64_t>::min();
  ci.finish_timestamp_ms = std::numeric_limits<int64_t>::max();

  const std::vector<std::byte> bs = Bytes({0x00, 0x00, 0x00, 0x01, 0x65, 0x88});
  const auto wire = SerializeVideoPacket(common::PackageType::kDynamicExtension, 7U, bs, exts, &ci);
  ReceivedFrameTiming timing{};
  auto decoded = DeserializeVideoPacket(common::PackageType::kDynamicExtension, wire, &timing);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(timing.valid);
  EXPECT_EQ(timing.pre_encode_ms, 0);
  EXPECT_EQ(timing.encode_duration_ms, std::numeric_limits<int64_t>::max());
}

TEST(MeshUtilsTest, AadtResolutionAlignmentCurvesAndGridBorderCut) {
  EXPECT_EQ(AADTProcessorHelper::CalculateAADTResolution(2000, false), 1333);
  EXPECT_EQ(AADTProcessorHelper::CalculateAADTResolution(3000, false), 1650);
  EXPECT_EQ(AADTProcessorHelper::CalculateAADTResolution(2000, true), 1000);
  EXPECT_EQ(AADTProcessorHelper::CalculateAADTResolution(3600, true), 1500);
  EXPECT_EQ(AADTProcessorHelper::AlignValue(1080, 64), 1088);
  EXPECT_EQ(AADTProcessorHelper::AlignValue(1920, 64), 1920);
  // Exact integer alignment without 24-bit float rounding loss above 2^24.
  EXPECT_EQ(AADTProcessorHelper::AlignValue(20000001, 64), 20000064);

  // Oversized mesh dimensions rejected cleanly without OOM / index overflow.
  MeshUtils big_mesh;
  EXPECT_FALSE(big_mesh.Init({5000, 5000}, {-1.0F, 1.0F, -1.0F, 1.0F},
                             {0.0F, 1.0F, 0.0F, 1.0F}, MeshType::kCompression,
                             BorderCutType::kNone, false, true));

  // Curve 1 symmetry & exact breakpoints.
  EXPECT_FLOAT_EQ(MeshUtils::EvalCurve1(0.0F), 0.0F);
  EXPECT_FLOAT_EQ(MeshUtils::EvalCurve1(0.25F), 0.125F);
  EXPECT_FLOAT_EQ(MeshUtils::EvalCurve1(0.5F), 0.5F);
  EXPECT_FLOAT_EQ(MeshUtils::EvalCurve1(0.75F), 0.875F);
  EXPECT_FLOAT_EQ(MeshUtils::EvalCurve1(1.0F), 1.0F);

  // Curve 2 preset 0..2 continuity at endpoints and midpoint.
  for (const auto& preset : kMeshCurve2Presets) {
    EXPECT_NEAR(MeshUtils::EvalCurve2(0.0F, preset), 0.0F, 1e-5F);
    EXPECT_NEAR(MeshUtils::EvalCurve2(0.5F, preset), 0.5F, 1e-4F);
    EXPECT_NEAR(MeshUtils::EvalCurve2(1.0F, preset), 1.0F, 1e-5F);
    EXPECT_NEAR(MeshUtils::EvalCurve2(preset.a - 1e-4F, preset), preset.c, 1e-3F);
  }

  // Default 32x32 grid with kCutLeft trims 1 column -> 31 cols, u_min = 1/32.
  MeshUtils mesh;
  mesh.SetCurve2Preset(0U);
  ASSERT_TRUE(mesh.Init({32, 32}, {-1.0F, 1.0F, -1.0F, 1.0F}, {0.0F, 1.0F, 0.0F, 1.0F},
                        MeshType::kCompression, BorderCutType::kCutLeft, true));
  EXPECT_EQ(mesh.EffectiveCols(), 31);
  EXPECT_EQ(mesh.EffectiveRows(), 32);
  EXPECT_NEAR(mesh.EffectiveUvRange().u_min, 1.0F / 32.0F, 1e-6F);
  EXPECT_NEAR(mesh.EffectiveNdcRange().x_min, -1.0F + 2.0F / 32.0F, 1e-6F);
  EXPECT_EQ(mesh.Vertices().size(), 33U * 32U);
  EXPECT_EQ(mesh.Indices().size(), 32U * 31U * 6U);
}

}  // namespace
}  // namespace openpico::media::video
