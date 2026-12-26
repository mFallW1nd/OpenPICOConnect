#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/video_frame.h"
#include "openpico/common/video_frame_extensions.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_packetizer.h"
#include "openpico/media/video/video_send_stream.h"

namespace openpico::media::video {
namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitizerBuild = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kSanitizerBuild = true;
#else
constexpr bool kSanitizerBuild = false;
#endif
#else
constexpr bool kSanitizerBuild = false;
#endif

RawVideoSurface MakeBgraSurface(std::vector<uint8_t>& buf, uint32_t w, uint32_t h, uint32_t idx) {
  buf.assign(static_cast<size_t>(w) * h * 4U, static_cast<uint8_t>((idx * 37U + 64U) & 0xFFU));
  RawVideoSurface s{};
  s.storage = RawVideoSurface::Storage::kCpuBgra;
  s.plane_data[0] = buf.data();
  s.stride[0] = w * 4U;
  s.width = w;
  s.height = h;
  s.frame_index = idx;
  s.timestamp_ns = static_cast<int64_t>(idx) * 16666667LL;
  return s;
}

// Mock encoder that can emit synthetic non-RAP frames on demand to test the 3-state ABR IDR gate.
class GateTestMockEncoder final : public IVideoEncoder {
 public:
  EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kMock; }
  std::string DeviceName() const override { return "GateTestMockEncoder"; }

  common::Result Initialize(const VideoEncoderParams& params) override {
    params_ = params;
    return common::Result::Ok();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    ++encode_calls;
    if (force_idr) ++force_idr_calls;

    EncodedVideoFrame out{};
    out.frame_index = input.frame_index;
    out.encode_start_ms = 1000;
    out.encode_finish_ms = 1004;
    if (suppress_rap_outputs) {
      // Non-IDR P-slice NAL (fails IsClosedRandomAccessPoint!)
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                       std::byte{0x01}, std::byte{0x41}, std::byte{0x9A}};
      out.is_keyframe = false;
      out.is_closed_rap = false;
    } else if (force_idr) {
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x67}, std::byte{0x64}, std::byte{0x00}, std::byte{0x00},
                       std::byte{0x00}, std::byte{0x01}, std::byte{0x68}, std::byte{0xEE},
                       std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x65}, std::byte{0x88}};
      out.is_keyframe = true;
      out.is_closed_rap = true;
    } else {
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                       std::byte{0x01}, std::byte{0x41}, std::byte{0x9A}};
      out.is_keyframe = false;
      out.is_closed_rap = false;
    }
    return out;
  }

  void RequestKeyframe() override { ++keyframe_callbacks; }

  common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) override {
    (void)max_kbps;
    last_bitrate_kbps = target_kbps;
    return common::Result::Ok();
  }

  void Shutdown() override {}

  VideoEncoderParams params_{};
  bool suppress_rap_outputs = false;
  uint32_t encode_calls = 0U;
  uint32_t force_idr_calls = 0U;
  uint32_t keyframe_callbacks = 0U;
  uint32_t last_bitrate_kbps = 0U;
};

TEST(EncoderProbeTest, DiscoversEncodersAndSoftwareFallback) {
  const auto caps = ProbeSystemEncoders();
  ASSERT_FALSE(caps.empty());

  bool has_software = false;
  for (const auto& cap : caps) {
    if (cap.backend == EncoderBackendType::kSoftware) {
      has_software = true;
      EXPECT_TRUE(cap.supports_h264);
      EXPECT_TRUE(cap.supports_hevc_8bit);
      EXPECT_TRUE(cap.supports_hevc_10bit);
      EXPECT_TRUE(cap.supports_av1);
    }
    // Verify VA-API never erroneously binds to an NVIDIA driver node (PIT-GPU-01).
    if (cap.backend == EncoderBackendType::kVaapi) {
      EXPECT_NE(cap.driver_name, "nvidia");
      EXPECT_NE(cap.vendor_id, 0x10deU);
    }
  }
  EXPECT_TRUE(has_software);
  EXPECT_TRUE(
      SupportsVideoCodec(common::VideoCodecType::kH264, common::VideoBitDepth::k8Bit, true));
  EXPECT_TRUE(
      SupportsVideoCodec(common::VideoCodecType::kAv1, common::VideoBitDepth::k10Bit, true));
}

TEST(SoftwareEncoderTest, EncodesAllCodecsAndBitDepthsWithHotBitrateUpdate) {
  const std::array<std::pair<common::VideoCodecType, common::VideoBitDepth>, 4> configs{{
      {common::VideoCodecType::kH264, common::VideoBitDepth::k8Bit},
      {common::VideoCodecType::kH265, common::VideoBitDepth::k8Bit},
      {common::VideoCodecType::kH265, common::VideoBitDepth::k10Bit},
      {common::VideoCodecType::kAv1, common::VideoBitDepth::k8Bit},
  }};

  std::vector<uint8_t> bgra;
  for (const auto& [codec, depth] : configs) {
    auto enc = CreateSoftwareFallbackEncoder();
    VideoEncoderParams params{};
    params.codec = codec;
    params.bit_depth = depth;
    params.width = 256U;
    params.height = 256U;
    params.fps = 60U;
    params.target_kbps = 40000U;
    params.gop_frames = 3U;
    ASSERT_TRUE(enc->Initialize(params).ok());

    auto f0 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 0U), false);
    ASSERT_TRUE(f0.has_value());
    EXPECT_TRUE(f0->is_keyframe);
    EXPECT_TRUE(f0->is_closed_rap);

    auto f1 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 1U), false);
    ASSERT_TRUE(f1.has_value());
    EXPECT_FALSE(f1->is_closed_rap);

    ASSERT_TRUE(enc->UpdateBitrate(25000U, 30000U).ok());

    auto f2 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 2U), false);
    ASSERT_TRUE(f2.has_value());
    EXPECT_FALSE(f2->is_closed_rap);

    // Frame 3 hits gop_frames == 3 -> automatic closed RAP IDR!
    auto f3 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 3U), false);
    ASSERT_TRUE(f3.has_value());
    EXPECT_TRUE(f3->is_closed_rap);
  }
}

TEST(HardwareEncoderLiveTest, NvencLiveEncodeAndHotReconfigure) {
  if (kSanitizerBuild) GTEST_SKIP() << "Skipping live libcuda.so hardware encode under sanitizer";

  const auto caps = ProbeSystemEncoders();
  const GpuEncoderCapability* nv_cap = nullptr;
  for (const auto& c : caps) {
    if (c.backend == EncoderBackendType::kNvenc) {
      nv_cap = &c;
      break;
    }
  }
  if (nv_cap == nullptr) GTEST_SKIP() << "No NVIDIA NVENC GPU present";

  std::vector<uint8_t> bgra;
  // Test H.264 8-bit, HEVC 8-bit, and HEVC 10-bit (when GPU reports 10-bit support).
  std::vector<std::pair<common::VideoCodecType, common::VideoBitDepth>> modes;
  if (nv_cap->supports_h264) {
    modes.emplace_back(common::VideoCodecType::kH264, common::VideoBitDepth::k8Bit);
  }
  if (nv_cap->supports_hevc_8bit) {
    modes.emplace_back(common::VideoCodecType::kH265, common::VideoBitDepth::k8Bit);
  }
  if (nv_cap->supports_hevc_10bit) {
    modes.emplace_back(common::VideoCodecType::kH265, common::VideoBitDepth::k10Bit);
  }

  for (const auto& [codec, depth] : modes) {
    auto enc = CreateNvencEncoder();
    VideoEncoderParams params{};
    params.codec = codec;
    params.bit_depth = depth;
    params.width = 256U;
    params.height = 256U;
    params.fps = 60U;
    params.target_kbps = 10000U;
    ASSERT_TRUE(enc->Initialize(params).ok()) << "NVENC init failed";

    auto idr = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 0U), true);
    ASSERT_TRUE(idr.has_value());
    EXPECT_TRUE(idr->is_closed_rap);
    if (codec == common::VideoCodecType::kH265 && depth == common::VideoBitDepth::k10Bit) {
      H265SpsInfo info{};
      ASSERT_TRUE(ParseH265SpsInfo(idr->bitstream, &info));
      EXPECT_TRUE(info.IsMain10());
    }

    auto delta = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 1U), false);
    ASSERT_TRUE(delta.has_value());
    EXPECT_FALSE(delta->is_closed_rap);

    // Hot bitrate update via nvEncReconfigureEncoder + cross-thread encode (verifies CUDA TLS pop).
    EXPECT_TRUE(enc->UpdateBitrate(20000U, 24000U).ok());
    bool worker_ok = false;
    std::thread worker([&]() {
      std::vector<uint8_t> worker_bgra;
      auto r = enc->Encode(MakeBgraSurface(worker_bgra, 256U, 256U, 2U), false);
      worker_ok = r.has_value() && !enc->DeviceName().empty();
    });
    worker.join();
    EXPECT_TRUE(worker_ok);

    // Undersized CPU surface must be rejected cleanly (prevents heap over-read).
    std::vector<uint8_t> small_bgra;
    auto bad_surf = enc->Encode(MakeBgraSurface(small_bgra, 64U, 64U, 3U), false);
    EXPECT_FALSE(bad_surf.has_value());
  }

  // If GPU does not support AV1 (e.g. RTX 3060 Ampere), NVENC must cleanly return kNotSupported
  // and CreateBestEncoder must fall back to SoftwareFallbackEncoder.
  if (!nv_cap->supports_av1) {
    auto nv = CreateNvencEncoder();
    VideoEncoderParams av1_params{};
    av1_params.codec = common::VideoCodecType::kAv1;
    av1_params.width = 256U;
    av1_params.height = 256U;
    EXPECT_EQ(nv->Initialize(av1_params), common::errors::engine::kNotSupported);

    auto best = CreateBestEncoder(av1_params);
    ASSERT_NE(best, nullptr);
    EXPECT_EQ(best->BackendType(), EncoderBackendType::kSoftware);
  }
}

TEST(HardwareEncoderLiveTest, VaapiLiveEncodeAndHotBitrateUpdate) {
  if (kSanitizerBuild) GTEST_SKIP() << "Skipping live Mesa VA-API hardware encode under sanitizer";

  const auto caps = ProbeSystemEncoders();
  const GpuEncoderCapability* va_cap = nullptr;
  for (const auto& c : caps) {
    if (c.backend == EncoderBackendType::kVaapi) {
      va_cap = &c;
      break;
    }
  }
  if (va_cap == nullptr) GTEST_SKIP() << "No VA-API hardware GPU present";

  std::vector<std::pair<common::VideoCodecType, common::VideoBitDepth>> modes;
  if (va_cap->supports_h264) {
    modes.emplace_back(common::VideoCodecType::kH264, common::VideoBitDepth::k8Bit);
  }
  if (va_cap->supports_hevc_8bit) {
    modes.emplace_back(common::VideoCodecType::kH265, common::VideoBitDepth::k8Bit);
  }
  if (va_cap->supports_hevc_10bit) {
    modes.emplace_back(common::VideoCodecType::kH265, common::VideoBitDepth::k10Bit);
  }

  std::vector<uint8_t> bgra;
  for (const auto& [codec, depth] : modes) {
    auto enc = CreateVaapiEncoder();
    VideoEncoderParams params{};
    params.codec = codec;
    params.bit_depth = depth;
    params.width = 256U;
    params.height = 256U;
    params.fps = 60U;
    params.target_kbps = 60000U;  // >= 43 Mbps exercises 64-bit VA-API RC target_percentage math!
    params.render_node = va_cap->render_node;
    ASSERT_TRUE(enc->Initialize(params).ok()) << "VA-API init failed on " << va_cap->render_node;

    // Exercise IDR -> P -> mid-stream force_idr -> P -> RequestKeyframe -> P (gop_frame_num reset).
    auto f0 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 0U), true);
    ASSERT_TRUE(f0.has_value());
    EXPECT_TRUE(f0->is_closed_rap);
    if (codec == common::VideoCodecType::kH265 && depth == common::VideoBitDepth::k10Bit) {
      H265SpsInfo info{};
      ASSERT_TRUE(ParseH265SpsInfo(f0->bitstream, &info));
      EXPECT_TRUE(info.IsMain10());
    }

    EXPECT_TRUE(enc->UpdateBitrate(100000U, 120000U).ok());
    auto f1 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 1U), false);
    ASSERT_TRUE(f1.has_value());
    EXPECT_FALSE(f1->is_closed_rap);

    auto f2 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 2U), true);
    ASSERT_TRUE(f2.has_value());
    EXPECT_TRUE(f2->is_closed_rap);

    auto f3 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 3U), false);
    ASSERT_TRUE(f3.has_value());
    EXPECT_FALSE(f3->is_closed_rap);

    enc->RequestKeyframe();
    auto f4 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 4U), false);
    ASSERT_TRUE(f4.has_value());
    EXPECT_TRUE(f4->is_closed_rap);

    auto f5 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 5U), false);
    ASSERT_TRUE(f5.has_value());
    EXPECT_FALSE(f5->is_closed_rap);

    // Invalid DMA-BUF FD and undersized CPU surfaces must return errors, not encode garbage.
    RawVideoSurface bad_dmabuf{};
    bad_dmabuf.storage = RawVideoSurface::Storage::kDmaBufFd;
    bad_dmabuf.dma_buf_fd = -1;
    bad_dmabuf.width = 256U;
    bad_dmabuf.height = 256U;
    EXPECT_FALSE(enc->Encode(bad_dmabuf, false).has_value());

    std::vector<uint8_t> small_bgra;
    EXPECT_FALSE(enc->Encode(MakeBgraSurface(small_bgra, 64U, 64U, 6U), false).has_value());
  }
}

TEST(VideoSendStreamTest, LoopbackExtensionsControlPacketAndIdrGate) {
  std::vector<common::VideoFrame> received_frames;
  std::vector<base::TransportMediaMetadata> sent_metas;
  std::vector<std::vector<std::byte>> sent_controls;

  VideoReceiveStream recv(
      common::PackageType::kDynamicExtension,
      [&](common::VideoFrame f) { received_frames.push_back(std::move(f)); },
      [&](std::vector<std::byte> ctrl) {
        sent_controls.push_back(std::move(ctrl));
        return true;
      });

  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "left_eye";
  cfg.description = "left_eye";
  cfg.package_type = common::PackageType::kDynamicExtension;
  cfg.encoder_params.codec = common::VideoCodecType::kH265;
  cfg.encoder_params.width = 256U;
  cfg.encoder_params.height = 256U;
  cfg.encoder_params.preferred_backend = EncoderBackendType::kSoftware;

  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte> pkt, const base::TransportMediaMetadata& meta) {
                        sent_metas.push_back(meta);
                        return recv.OnWirePacket(pkt, 2000).ok();
                      },
                      CreateSoftwareFallbackEncoder())
                  .ok());

  std::vector<uint8_t> bgra;
  common::VideoFrameExtensionList exts;
  auto li = std::make_unique<common::VideoFrameExtensionLayerInfo>();
  li->pose.position = {1.0F, 2.0F, 3.0F};
  exts.Set(std::move(li));
  auto disp = std::make_unique<common::VideoFrameExtensionDisplayInfo>();
  disp->display_id = "local_only";
  exts.Set(std::move(disp));

  // Frame 0 -> IDR closed RAP (droppable == false, media_type == 2).
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 0U), exts, 1000).ok());
  // Frame 1 -> Delta (droppable == true, is_closed_rap == false).
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 1U), exts, 1016).ok());

  ASSERT_EQ(sent_metas.size(), 2U);
  EXPECT_EQ(sent_metas[0].media_type, 2U);
  EXPECT_TRUE(sent_metas[0].is_closed_rap);
  EXPECT_FALSE(sent_metas[0].droppable);
  EXPECT_FALSE(sent_metas[1].is_closed_rap);
  EXPECT_TRUE(sent_metas[1].droppable);

  ASSERT_EQ(received_frames.size(), 2U);
  EXPECT_EQ(received_frames[0].extensions.Find<common::VideoFrameExtensionCodecInfo>(), nullptr);
  EXPECT_EQ(received_frames[0].extensions.Find<common::VideoFrameExtensionDisplayInfo>(), nullptr);
  ASSERT_NE(received_frames[0].extensions.Find<common::VideoFrameExtensionLayerInfo>(), nullptr);

  // Reverse 0xBD 0x01 IDR request from receiver -> forces keyframe on next frame; throttled < 1000ms.
  ASSERT_TRUE(recv.RequestKeyframe());
  ASSERT_EQ(sent_controls.size(), 1U);
  EXPECT_TRUE(send.OnControlPacket(sent_controls[0], 2000));
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 2U), exts, 2016).ok());
  EXPECT_TRUE(sent_metas.back().is_closed_rap);

  // Second peer keyframe request within 1000 ms is throttled -> emits delta frame.
  EXPECT_TRUE(send.OnControlPacket(sent_controls[0], 2200));
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 3U), exts, 2216).ok());
  EXPECT_FALSE(sent_metas.back().is_closed_rap);

  // ABR skip_encode drops frames and clearing skip_encode arms ABR IDR gate -> forces IDR!
  send.SetSkipEncode(true, 2300);
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 4U), exts, 2316).ok());
  EXPECT_EQ(send.Counters().dropped_skip_encode, 1U);
  send.SetSkipEncode(false, 2350);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kAwaitingIdr);
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 256U, 256U, 5U), exts, 2366).ok());
  EXPECT_TRUE(sent_metas.back().is_closed_rap);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kNormal);
}

TEST(VideoSendStreamTest, ThreeStateAbrIdrGateDropsNonRapAndRetriesAfter500ms) {
  auto mock = std::make_unique<GateTestMockEncoder>();
  GateTestMockEncoder* mock_ptr = mock.get();

  size_t sent_count = 0U;
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "desktop0";
  cfg.package_type = common::PackageType::kRaw;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  cfg.idr_gate_retry_timeout_ms = 500;
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata&) {
                        ++sent_count;
                        return true;
                      },
                      std::move(mock))
                  .ok());

  std::vector<uint8_t> bgra;
  // Arm ABR IDR gate while encoder suppresses closed-RAP output.
  mock_ptr->suppress_rap_outputs = true;
  send.RequestKeyframe(/*arm_idr_gate=*/true, 1000);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kAwaitingIdr);

  // Frame at 1010 ms transitions AWAITING -> IN_FLIGHT, but non-RAP output is discarded!
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 0U), {}, 1010).ok());
  EXPECT_EQ(sent_count, 0U);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kIdrInFlight);

  // Frame at 1200 ms (< 500 ms timeout) is dropped before invoking encoder.
  const uint32_t calls_before = mock_ptr->encode_calls;
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 1U), {}, 1200).ok());
  EXPECT_EQ(mock_ptr->encode_calls, calls_before);
  EXPECT_EQ(sent_count, 0U);

  // Frame at 1520 ms (>= 500 ms timeout) retries IDR; allow closed RAP -> releases gate to NORMAL!
  mock_ptr->suppress_rap_outputs = false;
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 2U), {}, 1520).ok());
  EXPECT_EQ(sent_count, 1U);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kNormal);
}

TEST(VideoSendStreamTest, ReentrantCallbackDoesNotDeadlock) {
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "reentrant_eye";
  cfg.package_type = common::PackageType::kRaw;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  cfg.encoder_params.width = 64U;
  cfg.encoder_params.height = 64U;

  bool callback_ran = false;
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata&) {
                        callback_ran = true;
                        // Re-entrantly invoke VideoSendStream methods from transport callback!
                        (void)send.Counters();
                        send.RequestKeyframe(/*arm_idr_gate=*/true, 1050);
                        return true;
                      },
                      CreateSoftwareFallbackEncoder())
                  .ok());

  std::vector<uint8_t> bgra;
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 0U), {}, 1000).ok());
  EXPECT_TRUE(callback_ran);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kAwaitingIdr);
}

TEST(VideoSendStreamTest, FailedIdrSendRearmsAbrIdrGate) {
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "idr_fail_eye";
  cfg.package_type = common::PackageType::kRaw;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  cfg.encoder_params.width = 64U;
  cfg.encoder_params.height = 64U;

  bool allow_send = false;
  std::vector<bool> sent_rap_flags;
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata& meta) {
                        if (!allow_send) return false;
                        sent_rap_flags.push_back(meta.is_closed_rap);
                        return true;
                      },
                      CreateSoftwareFallbackEncoder())
                  .ok());

  std::vector<uint8_t> bgra;
  send.RequestKeyframe(/*arm_idr_gate=*/true, 1000);
  // Transport rejects the IDR packet -> must fail AND keep ABR IDR gate armed!
  auto res_fail = send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 0U), {}, 1010);
  EXPECT_FALSE(res_fail.ok());
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kAwaitingIdr);

  // Next frame succeeds -> MUST be a closed RAP IDR and release the gate to kNormal.
  allow_send = true;
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 1U), {}, 1030).ok());
  ASSERT_EQ(sent_rap_flags.size(), 1U);
  EXPECT_TRUE(sent_rap_flags[0]);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kNormal);
}

TEST(VideoSendStreamTest, ConcurrentAccessIsThreadSafeUnderTsan) {
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "tsan_eye";
  cfg.package_type = common::PackageType::kDynamicExtension;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  cfg.encoder_params.width = 128U;
  cfg.encoder_params.height = 128U;

  std::atomic<uint64_t> sent_packets{0U};
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata&) {
                        sent_packets.fetch_add(1U, std::memory_order_relaxed);
                        return true;
                      },
                      CreateSoftwareFallbackEncoder())
                  .ok());

  std::atomic<bool> stop{false};
  std::thread ctrl_thread([&]() {
    int64_t t = 1000;
    for (int i = 0; i < 40 && !stop.load(std::memory_order_relaxed); ++i) {
      t += 25;
      (void)send.OnControlPacket(kIdrRequestPacket, t);
      (void)send.UpdateBitrate(30000U + static_cast<uint32_t>(i * 500));
      (void)send.Counters();
      (void)send.Stats(t);
    }
  });

  std::vector<uint8_t> bgra;
  for (uint32_t i = 0U; i < 40U; ++i) {
    (void)send.SubmitFrame(MakeBgraSurface(bgra, 128U, 128U, i), {}, 1000 + i * 16);
  }
  stop.store(true, std::memory_order_relaxed);
  ctrl_thread.join();

  EXPECT_GT(sent_packets.load(std::memory_order_relaxed), 0U);
  send.Shutdown();
}

}  // namespace
}  // namespace openpico::media::video
