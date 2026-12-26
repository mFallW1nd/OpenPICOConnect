#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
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
#include "../src/bitstream_builders.h"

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
    if (fail_next_encode) {
      fail_next_encode = false;
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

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
  bool fail_next_encode = false;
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

TEST(EncoderProbeTest, SharedLibraryCandidateOrderAndDeduplication) {
  // 1. Default NVENC order includes NixOS /run/opengl-driver fallback.
  const auto nv_default = BuildSharedLibraryCandidates("", kNvencLibraryCandidates);
  ASSERT_EQ(nv_default.size(), 3U);
  EXPECT_EQ(nv_default[0], "libnvidia-encode.so.1");
  EXPECT_EQ(nv_default[1], "libnvidia-encode.so");
  EXPECT_EQ(nv_default[2], "/run/opengl-driver/lib/libnvidia-encode.so.1");

  // 2. Env override takes priority and trims ASCII whitespace; duplicates are collapsed.
  const auto nv_override = BuildSharedLibraryCandidates("  /opt/nvidia/libnvidia-encode.so.1 \n",
                                                        kNvencLibraryCandidates);
  ASSERT_EQ(nv_override.size(), 4U);
  EXPECT_EQ(nv_override[0], "/opt/nvidia/libnvidia-encode.so.1");
  EXPECT_EQ(nv_override[1], "libnvidia-encode.so.1");

  const auto nv_dup = BuildSharedLibraryCandidates("libnvidia-encode.so", kNvencLibraryCandidates);
  ASSERT_EQ(nv_dup.size(), 3U);
  EXPECT_EQ(nv_dup[0], "libnvidia-encode.so");
  EXPECT_EQ(nv_dup[1], "libnvidia-encode.so.1");
  EXPECT_EQ(nv_dup[2], "/run/opengl-driver/lib/libnvidia-encode.so.1");

  // 3. Whitespace-only env override is ignored; CUDA defaults include NixOS path.
  const auto cu_ws = BuildSharedLibraryCandidates(" \t ", kCudaLibraryCandidates);
  ASSERT_EQ(cu_ws.size(), 3U);
  EXPECT_EQ(cu_ws[0], "libcuda.so.1");
  EXPECT_EQ(cu_ws[1], "libcuda.so");
  EXPECT_EQ(cu_ws[2], "/run/opengl-driver/lib/libcuda.so.1");

  // 4. OpenSharedLibraryWithFallbacks returns nullptr cleanly when all candidates are absent.
  constexpr std::array<std::string_view, 2> kBogusLibs{
      "libopenpico_nonexistent_1.so.99",
      "/nonexistent/libopenpico_nonexistent_2.so",
  };
  EXPECT_EQ(OpenSharedLibraryWithFallbacks("OPENPICO_TEST_UNSET_LIB_VAR", kBogusLibs), nullptr);
}

TEST(EncoderProbeTest, SelectVaapiRenderNodePrefersMatchingCodecAndBitDepth) {
  GpuEncoderCapability nv{};
  nv.render_node = "/dev/dri/renderD128";
  nv.driver_name = "nvidia";
  nv.backend = EncoderBackendType::kNvenc;
  nv.supports_h264 = true;
  nv.supports_hevc_8bit = true;
  nv.supports_hevc_10bit = true;

  GpuEncoderCapability intel_h264_only{};
  intel_h264_only.render_node = "/dev/dri/renderD129";
  intel_h264_only.driver_name = "i915";
  intel_h264_only.backend = EncoderBackendType::kVaapi;
  intel_h264_only.supports_h264 = true;

  GpuEncoderCapability amd_hevc10{};
  amd_hevc10.render_node = "/dev/dri/renderD130";
  amd_hevc10.driver_name = "amdgpu";
  amd_hevc10.backend = EncoderBackendType::kVaapi;
  amd_hevc10.supports_h264 = true;
  amd_hevc10.supports_hevc_8bit = true;
  amd_hevc10.supports_hevc_10bit = true;

  const std::vector<GpuEncoderCapability> caps{nv, intel_h264_only, amd_hevc10};

  // Explicit preferred node is always honored verbatim.
  EXPECT_EQ(SelectVaapiRenderNode(caps, "/dev/dri/renderD129", common::VideoCodecType::kH265,
                                  common::VideoBitDepth::k10Bit),
            "/dev/dri/renderD129");

  // H.264 8-bit selects first matching VA-API node (never NVENC renderD128).
  EXPECT_EQ(SelectVaapiRenderNode(caps, "", common::VideoCodecType::kH264,
                                  common::VideoBitDepth::k8Bit),
            "/dev/dri/renderD129");

  // HEVC 8-bit & 10-bit skip H.264-only Intel node and pick AMD renderD130!
  EXPECT_EQ(SelectVaapiRenderNode(caps, "", common::VideoCodecType::kH265,
                                  common::VideoBitDepth::k8Bit),
            "/dev/dri/renderD130");
  EXPECT_EQ(SelectVaapiRenderNode(caps, "", common::VideoCodecType::kH265,
                                  common::VideoBitDepth::k10Bit),
            "/dev/dri/renderD130");

  // Unmatched codec falls back gracefully to first VA-API node, and empty caps -> "".
  EXPECT_EQ(SelectVaapiRenderNode(caps, "", common::VideoCodecType::kAv1,
                                  common::VideoBitDepth::k8Bit),
            "/dev/dri/renderD129");
  EXPECT_EQ(SelectVaapiRenderNode({nv}, "", common::VideoCodecType::kH264,
                                  common::VideoBitDepth::k8Bit),
            "");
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

TEST(SoftwareEncoderTest, DefaultParamsDisallowSoftwareFallback) {
  const VideoEncoderParams defaults{};
  EXPECT_FALSE(defaults.allow_software_fallback);
  EXPECT_TRUE(defaults.full_range);

  // Even when kSoftware is requested as preferred_backend, allow_software_fallback == false
  // must never silently construct SoftwareFallbackEncoder when no HW encoder supports the codec.
  VideoEncoderParams params{};
  params.codec = common::VideoCodecType::kUndefined;
  params.preferred_backend = EncoderBackendType::kSoftware;
  EXPECT_EQ(CreateBestEncoder(params), nullptr);

  VideoEncoderParams opt_in{};
  opt_in.codec = common::VideoCodecType::kH264;
  opt_in.width = 256U;
  opt_in.height = 256U;
  opt_in.preferred_backend = EncoderBackendType::kSoftware;
  opt_in.allow_software_fallback = true;
  auto enc = CreateBestEncoder(opt_in);
  ASSERT_NE(enc, nullptr);
  EXPECT_EQ(enc->BackendType(), EncoderBackendType::kSoftware);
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

    // Mid-stream force_idr=true MUST emit closed-RAP SPS+PPS+IDR / VPS+SPS+PPS+IDR
    // (regression for NV_ENC_PIC_FLAG_FORCEIDR=0x02 | OUTPUT_SPSPPS=0x04 ABI).
    auto mid_idr = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 2U), true);
    ASSERT_TRUE(mid_idr.has_value());
    EXPECT_TRUE(mid_idr->is_keyframe);
    EXPECT_TRUE(mid_idr->is_closed_rap);

    auto delta2 = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 3U), false);
    ASSERT_TRUE(delta2.has_value());
    EXPECT_FALSE(delta2->is_closed_rap);

    // RequestKeyframe() MUST also produce a closed RAP on the next frame.
    enc->RequestKeyframe();
    auto req_idr = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, 4U), false);
    ASSERT_TRUE(req_idr.has_value());
    EXPECT_TRUE(req_idr->is_keyframe);
    EXPECT_TRUE(req_idr->is_closed_rap);

    // Hot bitrate update via nvEncReconfigureEncoder + cross-thread encode (verifies CUDA TLS pop).
    EXPECT_TRUE(enc->UpdateBitrate(80000U, 96000U).ok());
    EXPECT_TRUE(enc->UpdateBitrate(15000U, 18000U).ok());
    EXPECT_TRUE(enc->UpdateBitrate(32000U, 38400U).ok());
    bool worker_ok = false;
    std::thread worker([&]() {
      std::vector<uint8_t> worker_bgra;
      auto r = enc->Encode(MakeBgraSurface(worker_bgra, 256U, 256U, 5U), false);
      worker_ok = r.has_value() && !enc->DeviceName().empty();
    });
    worker.join();
    EXPECT_TRUE(worker_ok);

    // kDmaBufFd is unsupported on NVENC and MUST return kNotSupported (never silently encode gray).
    RawVideoSurface dmabuf_surf{};
    dmabuf_surf.storage = RawVideoSurface::Storage::kDmaBufFd;
    dmabuf_surf.dma_buf_fd = 3;
    dmabuf_surf.width = 256U;
    dmabuf_surf.height = 256U;
    auto dmabuf_res = enc->Encode(dmabuf_surf, false);
    ASSERT_FALSE(dmabuf_res.has_value());
    EXPECT_EQ(dmabuf_res.error(), common::errors::engine::kNotSupported);

    // Oversized CPU surface, zero-dim surface, and undersized stride MUST be rejected cleanly.
    std::vector<uint8_t> big_bgra;
    EXPECT_FALSE(enc->Encode(MakeBgraSurface(big_bgra, 320U, 320U, 6U), false).has_value());

    RawVideoSurface bad_stride = MakeBgraSurface(bgra, 256U, 256U, 7U);
    bad_stride.stride[0] = 64U;
    EXPECT_FALSE(enc->Encode(bad_stride, false).has_value());

    RawVideoSurface zero_dim = MakeBgraSurface(bgra, 256U, 256U, 8U);
    zero_dim.width = 0U;
    EXPECT_FALSE(enc->Encode(zero_dim, false).has_value());

    // Null plane pointer and mismatched pixel-format/bit-depth MUST fail (no silent gray, QG-1).
    RawVideoSurface null_plane{};
    null_plane.storage = RawVideoSurface::Storage::kCpuBgra;
    null_plane.width = 256U;
    null_plane.height = 256U;
    EXPECT_FALSE(enc->Encode(null_plane, false).has_value());

    RawVideoSurface wrong_depth = MakeBgraSurface(bgra, 256U, 256U, 9U);
    wrong_depth.storage = (depth == common::VideoBitDepth::k10Bit)
                              ? RawVideoSurface::Storage::kCpuNv12
                              : RawVideoSurface::Storage::kCpuP010;
    EXPECT_FALSE(enc->Encode(wrong_depth, false).has_value());
  }

  // Odd or >16384 dimensions rejected cleanly at Initialize().
  {
    auto nv_bad = CreateNvencEncoder();
    VideoEncoderParams odd_p{};
    odd_p.codec = common::VideoCodecType::kH264;
    odd_p.width = 257U;
    odd_p.height = 256U;
    EXPECT_FALSE(nv_bad->Initialize(odd_p).ok());
    odd_p.width = 20000U;
    EXPECT_FALSE(nv_bad->Initialize(odd_p).ok());
  }

  // If GPU does not support AV1 (e.g. RTX 3060 Ampere), NVENC must cleanly return kNotSupported;
  // CreateBestEncoder must return nullptr by default and only fall back when explicitly enabled.
  if (!nv_cap->supports_av1) {
    auto nv = CreateNvencEncoder();
    VideoEncoderParams av1_params{};
    av1_params.codec = common::VideoCodecType::kAv1;
    av1_params.width = 256U;
    av1_params.height = 256U;
    EXPECT_FALSE(av1_params.allow_software_fallback);
    EXPECT_EQ(nv->Initialize(av1_params), common::errors::engine::kNotSupported);

    // Default allow_software_fallback == false refuses silent stub fallback.
    EXPECT_EQ(CreateBestEncoder(av1_params), nullptr);

    // Opt-in allow_software_fallback == true selects SoftwareFallbackEncoder.
    av1_params.allow_software_fallback = true;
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

    // Invalid DMA-BUF FD, oversized CPU surface, and undersized stride must return errors.
    RawVideoSurface bad_dmabuf{};
    bad_dmabuf.storage = RawVideoSurface::Storage::kDmaBufFd;
    bad_dmabuf.dma_buf_fd = -1;
    bad_dmabuf.width = 256U;
    bad_dmabuf.height = 256U;
    EXPECT_FALSE(enc->Encode(bad_dmabuf, false).has_value());

    std::vector<uint8_t> big_bgra;
    EXPECT_FALSE(enc->Encode(MakeBgraSurface(big_bgra, 320U, 320U, 6U), false).has_value());

    RawVideoSurface bad_stride = MakeBgraSurface(bgra, 256U, 256U, 7U);
    bad_stride.stride[0] = 64U;
    EXPECT_FALSE(enc->Encode(bad_stride, false).has_value());

    // Smaller top-left CPU surface is padded cleanly without heap over-read.
    std::vector<uint8_t> small_bgra;
    auto padded_small = enc->Encode(MakeBgraSurface(small_bgra, 192U, 192U, 8U), false);
    EXPECT_TRUE(padded_small.has_value());

    // Null plane and bit-depth mismatch rejected (zero silent gray fallback, QG-1).
    RawVideoSurface null_surf{};
    null_surf.storage = RawVideoSurface::Storage::kCpuBgra;
    null_surf.width = 256U;
    null_surf.height = 256U;
    EXPECT_FALSE(enc->Encode(null_surf, false).has_value());

    RawVideoSurface wrong_fmt = MakeBgraSurface(bgra, 256U, 256U, 9U);
    wrong_fmt.storage = (depth == common::VideoBitDepth::k10Bit)
                            ? RawVideoSurface::Storage::kCpuNv12
                            : RawVideoSurface::Storage::kCpuP010;
    EXPECT_FALSE(enc->Encode(wrong_fmt, false).has_value());

    // Encode >256 consecutive P-frames to prove monotonic 32-bit POC (zero wrap at 32/256!).
    for (uint32_t f = 10U; f < 275U; ++f) {
      auto pf = enc->Encode(MakeBgraSurface(bgra, 256U, 256U, f), false);
      ASSERT_TRUE(pf.has_value()) << "VA-API POC > 256 failed at frame " << f;
    }
  }
}

TEST(HardwareEncoderLiveTest, NvencAndVaapiPaddedDesktopAlignedEncode) {
  if (kSanitizerBuild) GTEST_SKIP() << "Skipping live GPU hardware encode under sanitizer";

  const auto caps = ProbeSystemEncoders();
  const GpuEncoderCapability* nv_cap = nullptr;
  const GpuEncoderCapability* va_cap = nullptr;
  for (const auto& c : caps) {
    if (c.backend == EncoderBackendType::kNvenc && nv_cap == nullptr) nv_cap = &c;
    if (c.backend == EncoderBackendType::kVaapi && va_cap == nullptr) va_cap = &c;
  }
  if (nv_cap == nullptr && va_cap == nullptr) {
    GTEST_SKIP() << "No hardware GPU encoder present";
  }

  struct DesktopPair {
    uint32_t src_w;
    uint32_t src_h;
    uint32_t enc_w;
    uint32_t enc_h;
  };
  const std::array<DesktopPair, 2> pairs{{
      {1280U, 720U, 1280U, 768U},
      {1920U, 1080U, 1920U, 1088U},
  }};
  const std::array<common::VideoCodecType, 2> codecs{
      common::VideoCodecType::kH264,
      common::VideoCodecType::kH265,
  };

  auto run_padded_check = [&](IVideoEncoder& enc, const DesktopPair& dp,
                              common::VideoCodecType codec, const std::string& render_node) {
    VideoEncoderParams params{};
    params.codec = codec;
    params.bit_depth = common::VideoBitDepth::k8Bit;
    params.width = dp.enc_w;
    params.height = dp.enc_h;
    params.fps = 60U;
    params.target_kbps = 20000U;
    params.render_node = render_node;
    ASSERT_TRUE(enc.Initialize(params).ok());

    std::vector<uint8_t> bgra;
    auto f0 = enc.Encode(MakeBgraSurface(bgra, dp.src_w, dp.src_h, 0U), true);
    ASSERT_TRUE(f0.has_value());
    EXPECT_TRUE(f0->is_closed_rap);

    auto f1 = enc.Encode(MakeBgraSurface(bgra, dp.src_w, dp.src_h, 1U), false);
    ASSERT_TRUE(f1.has_value());
    EXPECT_FALSE(f1->is_closed_rap);

    auto f2 = enc.Encode(MakeBgraSurface(bgra, dp.src_w, dp.src_h, 2U), true);
    ASSERT_TRUE(f2.has_value());
    EXPECT_TRUE(f2->is_keyframe);
    EXPECT_TRUE(f2->is_closed_rap);
  };

  if (nv_cap != nullptr) {
    for (const auto& dp : pairs) {
      for (const auto codec : codecs) {
        if (codec == common::VideoCodecType::kH264 && !nv_cap->supports_h264) continue;
        if (codec == common::VideoCodecType::kH265 && !nv_cap->supports_hevc_8bit) continue;
        auto enc = CreateNvencEncoder();
        run_padded_check(*enc, dp, codec, "");
      }
    }
  }

  if (va_cap != nullptr) {
    for (const auto& dp : pairs) {
      for (const auto codec : codecs) {
        if (codec == common::VideoCodecType::kH264 && !va_cap->supports_h264) continue;
        if (codec == common::VideoCodecType::kH265 && !va_cap->supports_hevc_8bit) continue;
        auto enc = CreateVaapiEncoder();
        run_padded_check(*enc, dp, codec, va_cap->render_node);
      }
    }
  }
}

namespace {

// Constructs a 4-quadrant BGRA test card: TL=Red, TR=Green, BL=Blue, BR=White.
RawVideoSurface MakeColorQuadrantBgra(std::vector<uint8_t>& buf, uint32_t w, uint32_t h,
                                      uint32_t idx) {
  buf.resize(static_cast<size_t>(w) * h * 4U);
  for (uint32_t y = 0U; y < h; ++y) {
    const bool top = y < (h / 2U);
    uint8_t* row = buf.data() + static_cast<size_t>(y) * w * 4U;
    for (uint32_t x = 0U; x < w; ++x) {
      const bool left = x < (w / 2U);
      uint8_t b = 0U;
      uint8_t g = 0U;
      uint8_t r = 0U;
      if (top && left) {
        r = 255U;  // Pure Red
      } else if (top && !left) {
        g = 255U;  // Pure Green
      } else if (!top && left) {
        b = 255U;  // Pure Blue
      } else {
        b = 255U;
        g = 255U;
        r = 255U;  // Pure White
      }
      row[x * 4U + 0U] = b;
      row[x * 4U + 1U] = g;
      row[x * 4U + 2U] = r;
      row[x * 4U + 3U] = 255U;
    }
  }
  RawVideoSurface s{};
  s.storage = RawVideoSurface::Storage::kCpuBgra;
  s.plane_data[0] = buf.data();
  s.stride[0] = w * 4U;
  s.width = w;
  s.height = h;
  s.frame_index = idx;
  s.timestamp_ns = static_cast<int64_t>(idx) * 11111111LL;
  return s;
}

bool DecodeFirstFrameRgb24WithFfmpeg(common::VideoCodecType codec,
                                     std::span<const std::byte> annexb, uint32_t expected_w,
                                     uint32_t expected_h, std::vector<uint8_t>* out_rgb) {
  if (out_rgb == nullptr || annexb.empty()) return false;
  if (::access("/usr/bin/ffmpeg", X_OK) != 0) return false;

  const std::string tag = std::to_string(::getpid()) + "_" + std::to_string(expected_w) + "x" +
                          std::to_string(expected_h);
  const std::filesystem::path in_path =
      std::filesystem::temp_directory_path() / ("openpico_golden_" + tag + ".bs");
  const std::filesystem::path out_path =
      std::filesystem::temp_directory_path() / ("openpico_golden_" + tag + ".rgb");

  {
    std::ofstream ofs(in_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(annexb.data()),
              static_cast<std::streamsize>(annexb.size()));
  }

  const char* fmt = (codec == common::VideoCodecType::kH264) ? "h264" : "hevc";
  const std::string cmd = std::string("/usr/bin/ffmpeg -y -v error -f ") + fmt + " -i \"" +
                          in_path.string() + "\" -frames:v 1 -f rawvideo -pix_fmt rgb24 \"" +
                          out_path.string() + "\"";
  const int rc = std::system(cmd.c_str());

  bool ok = false;
  const size_t expected_bytes = static_cast<size_t>(expected_w) * expected_h * 3U;
  if (rc == 0 && std::filesystem::exists(out_path)) {
    std::ifstream ifs(out_path, std::ios::binary);
    out_rgb->resize(expected_bytes);
    ifs.read(reinterpret_cast<char*>(out_rgb->data()),
             static_cast<std::streamsize>(expected_bytes));
    ok = (ifs.gcount() == static_cast<std::streamsize>(expected_bytes));
  }
  std::error_code ec;
  std::filesystem::remove(in_path, ec);
  std::filesystem::remove(out_path, ec);
  return ok;
}

struct FfprobeColorimetry {
  std::string pix_fmt;
  std::string color_range;
  std::string color_space;
  std::string color_transfer;
  std::string color_primaries;
};

bool ProbeColorimetryWithFfprobe(common::VideoCodecType codec, std::span<const std::byte> annexb,
                                 FfprobeColorimetry* out) {
  if (out == nullptr || annexb.empty()) return false;
  if (::access("/usr/bin/ffprobe", X_OK) != 0) return false;

  const std::string tag = std::to_string(::getpid()) + "_" + std::to_string(annexb.size());
  const std::filesystem::path in_path =
      std::filesystem::temp_directory_path() / ("openpico_probe_" + tag + ".bs");
  const std::filesystem::path out_path =
      std::filesystem::temp_directory_path() / ("openpico_probe_" + tag + ".txt");

  {
    std::ofstream ofs(in_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(annexb.data()),
              static_cast<std::streamsize>(annexb.size()));
  }

  const char* fmt = (codec == common::VideoCodecType::kH264) ? "h264" : "hevc";
  const std::string cmd =
      std::string("/usr/bin/ffprobe -v error -f ") + fmt + " -i \"" + in_path.string() +
      "\" -select_streams v:0 -show_entries "
      "stream=pix_fmt,color_range,color_space,color_transfer,color_primaries "
      "-of default=noprint_wrappers=1 > \"" +
      out_path.string() + "\"";
  const int rc = std::system(cmd.c_str());

  bool ok = false;
  if (rc == 0 && std::filesystem::exists(out_path)) {
    std::ifstream ifs(out_path);
    std::string line;
    *out = FfprobeColorimetry{};
    while (std::getline(ifs, line)) {
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      const std::string key = line.substr(0U, eq);
      const std::string val = line.substr(eq + 1U);
      if (key == "pix_fmt") out->pix_fmt = val;
      if (key == "color_range") out->color_range = val;
      if (key == "color_space") out->color_space = val;
      if (key == "color_transfer") out->color_transfer = val;
      if (key == "color_primaries") out->color_primaries = val;
    }
    ok = !out->pix_fmt.empty();
  }
  std::error_code ec;
  std::filesystem::remove(in_path, ec);
  std::filesystem::remove(out_path, ec);
  return ok;
}

// 5-band BGRx (alpha=0x00, matching PipeWire SPA_VIDEO_FORMAT_BGRx) color accuracy test card:
// [0]=Neutral Gray (128,128,128), [1]=White (255,255,255),
// [2]=Red (240,10,10), [3]=Green (10,240,10), [4]=Blue (10,10,240).
RawVideoSurface MakeFiveBandBgrx(std::vector<uint8_t>& buf, uint32_t w, uint32_t h, uint32_t idx) {
  buf.resize(static_cast<size_t>(w) * h * 4U);
  const std::array<std::array<uint8_t, 3>, 5> bands{{
      {128U, 128U, 128U},
      {255U, 255U, 255U},
      {240U, 10U, 10U},
      {10U, 240U, 10U},
      {10U, 10U, 240U},
  }};
  for (uint32_t y = 0U; y < h; ++y) {
    uint8_t* row = buf.data() + static_cast<size_t>(y) * w * 4U;
    for (uint32_t x = 0U; x < w; ++x) {
      const size_t band = std::min<size_t>(4U, (static_cast<size_t>(x) * 5U) / w);
      row[x * 4U + 0U] = bands[band][2];  // B
      row[x * 4U + 1U] = bands[band][1];  // G
      row[x * 4U + 2U] = bands[band][0];  // R
      row[x * 4U + 3U] = 0x00U;           // X (alpha=0x00 from PipeWire BGRx)
    }
  }
  RawVideoSurface s{};
  s.storage = RawVideoSurface::Storage::kCpuBgra;
  s.plane_data[0] = buf.data();
  s.stride[0] = w * 4U;
  s.width = w;
  s.height = h;
  s.frame_index = idx;
  s.timestamp_ns = static_cast<int64_t>(idx) * 11111111LL;
  return s;
}

}  // namespace

TEST(HardwareEncoderLiveTest, NvencBt709FullRangeVuiAndZeroGreenCast) {
  if (kSanitizerBuild) GTEST_SKIP() << "Skipping live GPU + ffprobe/ffmpeg test under sanitizer";
  if (::access("/usr/bin/ffmpeg", X_OK) != 0 || ::access("/usr/bin/ffprobe", X_OK) != 0) {
    GTEST_SKIP() << "/usr/bin/ffmpeg or /usr/bin/ffprobe not installed";
  }

  const auto caps = ProbeSystemEncoders();
  const GpuEncoderCapability* nv_cap = nullptr;
  for (const auto& c : caps) {
    if (c.backend == EncoderBackendType::kNvenc) {
      nv_cap = &c;
      break;
    }
  }
  if (nv_cap == nullptr) GTEST_SKIP() << "No NVIDIA NVENC GPU present";

  struct ColorCase {
    const char* name;
    common::VideoCodecType codec;
    common::VideoBitDepth depth;
    uint32_t w;
    uint32_t h;
  };
  std::vector<ColorCase> cases;
  if (nv_cap->supports_h264) {
    cases.push_back({"nvenc_h264_bt709", common::VideoCodecType::kH264,
                     common::VideoBitDepth::k8Bit, 1920U, 1088U});
  }
  if (nv_cap->supports_hevc_8bit) {
    cases.push_back({"nvenc_hevc8_bt709", common::VideoCodecType::kH265,
                     common::VideoBitDepth::k8Bit, 3840U, 2176U});
  }
  if (nv_cap->supports_hevc_10bit) {
    cases.push_back({"nvenc_hevc10_bt709", common::VideoCodecType::kH265,
                     common::VideoBitDepth::k10Bit, 3840U, 2176U});
  }

  for (const auto& tc : cases) {
    auto enc = CreateNvencEncoder();
    VideoEncoderParams params{};  // Default full_range == true (BT.709 full range).
    ASSERT_TRUE(params.full_range) << tc.name;
    params.codec = tc.codec;
    params.bit_depth = tc.depth;
    params.width = tc.w;
    params.height = tc.h;
    params.fps = 90U;
    params.target_kbps = 60000U;
    ASSERT_TRUE(enc->Initialize(params).ok()) << tc.name;

    std::vector<uint8_t> bgrx;
    auto idr = enc->Encode(MakeFiveBandBgrx(bgrx, tc.w, tc.h, 0U), true);
    ASSERT_TRUE(idr.has_value()) << tc.name;
    EXPECT_TRUE(idr->is_closed_rap) << tc.name;
    EXPECT_EQ(idr->full_range_flag, 1) << tc.name;
    EXPECT_EQ(ParseVideoFullRange(tc.codec, idr->bitstream), 1) << tc.name;

    // Verify exact BT.709 Full-Range VUI tags via real ffprobe.
    FfprobeColorimetry probe{};
    ASSERT_TRUE(ProbeColorimetryWithFfprobe(tc.codec, idr->bitstream, &probe)) << tc.name;
    EXPECT_EQ(probe.color_range, "pc") << tc.name;
    EXPECT_EQ(probe.color_space, "bt709") << tc.name;
    EXPECT_EQ(probe.color_primaries, "bt709") << tc.name;
    EXPECT_EQ(probe.color_transfer, "bt709") << tc.name;

    // Decode via real ffmpeg and verify neutral gray has zero green cast and full-range white.
    std::vector<uint8_t> rgb;
    ASSERT_TRUE(DecodeFirstFrameRgb24WithFfmpeg(tc.codec, idr->bitstream, tc.w, tc.h, &rgb))
        << tc.name;
    auto band_px = [&](uint32_t band) -> std::array<int, 3> {
      const uint32_t x = (tc.w * (band * 2U + 1U)) / 10U;
      const uint32_t y = tc.h / 2U;
      const size_t off = (static_cast<size_t>(y) * tc.w + x) * 3U;
      return {static_cast<int>(rgb[off + 0U]), static_cast<int>(rgb[off + 1U]),
              static_cast<int>(rgb[off + 2U])};
    };

    const auto gray = band_px(0U);
    EXPECT_LE(std::abs(gray[1] - gray[0]), 2) << tc.name << " green cast vs R";
    EXPECT_LE(std::abs(gray[1] - gray[2]), 2) << tc.name << " green cast vs B";
    EXPECT_LE(std::abs(gray[0] - 128), 3) << tc.name << " gray R drift";
    EXPECT_LE(std::abs(gray[1] - 128), 3) << tc.name << " gray G drift";
    EXPECT_LE(std::abs(gray[2] - 128), 3) << tc.name << " gray B drift";

    const auto white = band_px(1U);
    EXPECT_GE(white[0], 250) << tc.name << " white R (full-range)";
    EXPECT_GE(white[1], 250) << tc.name << " white G (full-range)";
    EXPECT_GE(white[2], 250) << tc.name << " white B (full-range)";
    EXPECT_LE(std::abs(white[1] - white[0]), 2) << tc.name << " white tint";

    const auto red = band_px(2U);
    EXPECT_GE(red[0], 230) << tc.name << " red R";
    EXPECT_LE(red[1], 20) << tc.name << " red G";
    EXPECT_LE(red[2], 20) << tc.name << " red B";

    const auto green = band_px(3U);
    EXPECT_LE(green[0], 20) << tc.name << " green R";
    EXPECT_GE(green[1], 230) << tc.name << " green G";
    EXPECT_LE(green[2], 20) << tc.name << " green B";

    const auto blue = band_px(4U);
    EXPECT_LE(blue[0], 20) << tc.name << " blue R";
    EXPECT_LE(blue[1], 20) << tc.name << " blue G";
    EXPECT_GE(blue[2], 230) << tc.name << " blue B";
  }
}

TEST(HardwareEncoderLiveTest, RealFfmpegPixelDecodeVerifiesNonBlackAndExactColors) {
  if (kSanitizerBuild) GTEST_SKIP() << "Skipping live GPU + ffmpeg decode test under sanitizer";
  if (::access("/usr/bin/ffmpeg", X_OK) != 0) GTEST_SKIP() << "/usr/bin/ffmpeg not installed";

  const auto caps = ProbeSystemEncoders();
  const GpuEncoderCapability* nv_cap = nullptr;
  const GpuEncoderCapability* va_cap = nullptr;
  for (const auto& c : caps) {
    if (c.backend == EncoderBackendType::kNvenc && nv_cap == nullptr) nv_cap = &c;
    if (c.backend == EncoderBackendType::kVaapi && va_cap == nullptr) va_cap = &c;
  }
  if (nv_cap == nullptr && va_cap == nullptr) GTEST_SKIP() << "No hardware GPU encoder present";

  auto verify_pipeline = [](const char* label, std::unique_ptr<IVideoEncoder> enc,
                            common::VideoCodecType codec, common::VideoBitDepth depth,
                            uint32_t src_w, uint32_t src_h, uint32_t enc_w, uint32_t enc_h,
                            const std::string& render_node) {
    VideoSendStream send;
    VideoSendStreamConfig cfg{};
    cfg.stream_id = label;
    cfg.description = "desktop_golden";
    cfg.package_type = common::PackageType::kDynamic;
    cfg.encoder_params.codec = codec;
    cfg.encoder_params.bit_depth = depth;
    cfg.encoder_params.width = enc_w;
    cfg.encoder_params.height = enc_h;
    cfg.encoder_params.fps = 90U;
    cfg.encoder_params.target_kbps = 60000U;
    cfg.encoder_params.render_node = render_node;

    std::vector<std::vector<std::byte>> packets;
    ASSERT_TRUE(send.Initialize(
                        cfg,
                        [&](std::vector<std::byte> pkt, const base::TransportMediaMetadata&) {
                          packets.push_back(std::move(pkt));
                          return true;
                        },
                        std::move(enc))
                    .ok())
        << label;

    std::vector<uint8_t> bgra;
    common::VideoFrameExtensionList exts;
    auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
    ts->pose_generated_timestamp_ns = 1000000000LL;
    ts->capture_start_timestamp_ns = 1000000000LL;
    exts.Set(std::move(ts));

    // Frame 0 (IDR), Frame 1 (delta), Frame 2 (forced mid-stream IDR via RequestKeyframe).
    ASSERT_TRUE(send.SubmitFrame(MakeColorQuadrantBgra(bgra, src_w, src_h, 0U), exts).ok());
    ASSERT_TRUE(send.SubmitFrame(MakeColorQuadrantBgra(bgra, src_w, src_h, 1U), exts).ok());
    send.RequestKeyframe(/*arm_idr_gate=*/true);
    ASSERT_TRUE(send.SubmitFrame(MakeColorQuadrantBgra(bgra, src_w, src_h, 2U), exts).ok());
    ASSERT_EQ(packets.size(), 3U);

    // Verify sub-ms encode latency telemetry counters are populated cleanly.
    const auto c = send.Counters();
    EXPECT_EQ(c.frames_sent, 3U);
    EXPECT_EQ(c.keyframes_sent, 2U);
    EXPECT_EQ(c.encode_errors, 0U);
    EXPECT_EQ(c.send_failures, 0U);
    EXPECT_GT(c.last_encode_ms, 0.0);
    EXPECT_GT(c.ema_encode_ms, 0.0);
    EXPECT_GE(c.max_encode_ms, c.last_encode_ms);

    // Decode BOTH frame 0 IDR AND mid-stream forced IDR (frame 2) through real ffmpeg!
    for (const size_t idx : {size_t{0}, size_t{2}}) {
      auto parsed = DeserializeVideoPacket(common::PackageType::kDynamic, packets[idx]);
      ASSERT_TRUE(parsed.has_value()) << label << " frame " << idx;
      EXPECT_TRUE(IsClosedRandomAccessPoint(codec, parsed->data)) << label << " frame " << idx;

      std::vector<uint8_t> rgb;
      ASSERT_TRUE(DecodeFirstFrameRgb24WithFfmpeg(codec, parsed->data, enc_w, enc_h, &rgb))
          << label << " frame " << idx;

      auto px = [&](uint32_t x, uint32_t y) -> std::array<uint8_t, 3> {
        const size_t off = (static_cast<size_t>(y) * enc_w + x) * 3U;
        return {rgb[off + 0U], rgb[off + 1U], rgb[off + 2U]};
      };

      const auto tl = px(src_w / 4U, src_h / 4U);
      const auto tr = px((src_w * 3U) / 4U, src_h / 4U);
      const auto bl = px(src_w / 4U, (src_h * 3U) / 4U);
      const auto br = px((src_w * 3U) / 4U, (src_h * 3U) / 4U);

      EXPECT_GT(tl[0], 180U) << label << " TL Red R";
      EXPECT_LT(tl[1], 55U) << label << " TL Red G";
      EXPECT_LT(tl[2], 55U) << label << " TL Red B";

      EXPECT_LT(tr[0], 55U) << label << " TR Green R";
      EXPECT_GT(tr[1], 180U) << label << " TR Green G";
      EXPECT_LT(tr[2], 55U) << label << " TR Green B";

      EXPECT_LT(bl[0], 55U) << label << " BL Blue R";
      EXPECT_LT(bl[1], 55U) << label << " BL Blue G";
      EXPECT_GT(bl[2], 180U) << label << " BL Blue B";

      EXPECT_GT(br[0], 200U) << label << " BR White R";
      EXPECT_GT(br[1], 200U) << label << " BR White G";
      EXPECT_GT(br[2], 200U) << label << " BR White B";

      if (enc_h > src_h + 4U) {
        const auto pad = px(src_w / 2U, src_h + 3U);
        EXPECT_LT(pad[0], 25U) << label << " pad black R";
        EXPECT_LT(pad[1], 25U) << label << " pad black G";
        EXPECT_LT(pad[2], 25U) << label << " pad black B";
      }
    }
  };

  if (nv_cap != nullptr) {
    if (nv_cap->supports_h264) {
      verify_pipeline("nvenc_h264_1080p", CreateNvencEncoder(), common::VideoCodecType::kH264,
                      common::VideoBitDepth::k8Bit, 1920U, 1080U, 1920U, 1088U, "");
    }
    if (nv_cap->supports_hevc_8bit) {
      verify_pipeline("nvenc_hevc_4k", CreateNvencEncoder(), common::VideoCodecType::kH265,
                      common::VideoBitDepth::k8Bit, 3840U, 2160U, 3840U, 2176U, "");
    }
    if (nv_cap->supports_hevc_10bit) {
      verify_pipeline("nvenc_hevc10_4k", CreateNvencEncoder(), common::VideoCodecType::kH265,
                      common::VideoBitDepth::k10Bit, 3840U, 2160U, 3840U, 2176U, "");
    }
  }
  if (va_cap != nullptr && va_cap->supports_h264) {
    verify_pipeline("vaapi_h264_720p", CreateVaapiEncoder(), common::VideoCodecType::kH264,
                    common::VideoBitDepth::k8Bit, 1280U, 720U, 1280U, 768U, va_cap->render_node);
  }
}

TEST(SoftwareEncoderTest, Nv12AndP010PaddingFillsAlignmentMargins) {
  // Verify NV12 limited & full range padding for 1280x720 -> 1280x768 and right+bottom padding.
  for (const bool full_range : {false, true}) {
    constexpr uint32_t kSrcW = 20U;
    constexpr uint32_t kSrcH = 12U;
    constexpr uint32_t kDstW = 32U;
    constexpr uint32_t kDstH = 24U;
    constexpr uint32_t kStride = 64U;

    std::vector<uint8_t> bgra(static_cast<size_t>(kSrcW) * kSrcH * 4U, 0xFFU);
    std::vector<uint8_t> y_plane(static_cast<size_t>(kStride) * kDstH, 0xAAU);
    std::vector<uint8_t> uv_plane(static_cast<size_t>(kStride) * (kDstH / 2U), 0x55U);

    detail::ConvertBgraToNv12(bgra.data(), kSrcW * 4U, kSrcW, kSrcH, y_plane.data(), kStride,
                              uv_plane.data(), kStride, full_range);
    detail::FillNv12Padding(y_plane.data(), kStride, uv_plane.data(), kStride, kSrcW, kSrcH, kDstW,
                            kDstH, full_range);

    const uint8_t expected_black_y = full_range ? 0U : 16U;
    EXPECT_GT(y_plane[0], 200U);  // Active white pixel untouched
    // Right margin of active row and bottom margin rows MUST be black Y, neutral UV (128).
    EXPECT_EQ(y_plane[kSrcW], expected_black_y);
    EXPECT_EQ(y_plane[kDstW - 1U], expected_black_y);
    EXPECT_EQ(y_plane[static_cast<size_t>(kSrcH) * kStride], expected_black_y);
    EXPECT_EQ(y_plane[static_cast<size_t>(kDstH - 1U) * kStride + (kDstW - 1U)], expected_black_y);
    EXPECT_EQ(uv_plane[kSrcW], 128U);
    EXPECT_EQ(uv_plane[static_cast<size_t>(kSrcH / 2U) * kStride], 128U);
    EXPECT_EQ(uv_plane[static_cast<size_t>(kDstH / 2U - 1U) * kStride + (kDstW - 1U)], 128U);

    // P010LE 10-bit margin verification.
    constexpr uint32_t kP010Stride = kDstW * 2U + 16U;
    std::vector<uint8_t> y10(static_cast<size_t>(kP010Stride) * kDstH, 0xAAU);
    std::vector<uint8_t> uv10(static_cast<size_t>(kP010Stride) * (kDstH / 2U), 0x55U);
    detail::ConvertBgraToP010(bgra.data(), kSrcW * 4U, kSrcW, kSrcH, y10.data(), kP010Stride,
                              uv10.data(), kP010Stride, full_range);
    detail::FillP010Padding(y10.data(), kP010Stride, uv10.data(), kP010Stride, kSrcW, kSrcH, kDstW,
                            kDstH, full_range);

    const uint16_t expected_black_y10 =
        full_range ? 0U : static_cast<uint16_t>((16U << 8U) & 0xFFC0U);
    constexpr uint16_t kNeutralUv10 = static_cast<uint16_t>((128U << 8U) & 0xFFC0U);
    const auto* y10_row0 = reinterpret_cast<const uint16_t*>(y10.data());
    const auto* y10_bot =
        reinterpret_cast<const uint16_t*>(y10.data() + static_cast<size_t>(kSrcH) * kP010Stride);
    const auto* uv10_bot = reinterpret_cast<const uint16_t*>(
        uv10.data() + static_cast<size_t>(kSrcH / 2U) * kP010Stride);
    EXPECT_GT(y10_row0[0], 0xC000U);
    EXPECT_EQ(y10_row0[kSrcW], expected_black_y10);
    EXPECT_EQ(y10_bot[0], expected_black_y10);
    EXPECT_EQ(uv10_bot[0], kNeutralUv10);
    EXPECT_EQ(uv10_bot[kDstW - 1U], kNeutralUv10);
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

TEST(VideoSendStreamTest, EncodeFailureRestoresIdrGateAndKeyframeRequest) {
  auto mock = std::make_unique<GateTestMockEncoder>();
  GateTestMockEncoder* mock_ptr = mock.get();

  std::vector<bool> sent_rap;
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "fail_gate";
  cfg.package_type = common::PackageType::kRaw;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  cfg.idr_gate_retry_timeout_ms = 500;
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata& meta) {
                        sent_rap.push_back(meta.is_closed_rap);
                        return true;
                      },
                      std::move(mock))
                  .ok());

  std::vector<uint8_t> bgra;
  // Arm ABR IDR gate, then fail the first encode -> MUST stay kAwaitingIdr (no 500ms stall!).
  send.RequestKeyframe(/*arm_idr_gate=*/true, 1000);
  mock_ptr->fail_next_encode = true;
  EXPECT_FALSE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 0U), {}, 1010).ok());
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kAwaitingIdr);

  // Only 10ms later (< 500ms timeout!) next frame MUST immediately retry IDR and release gate!
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 1U), {}, 1020).ok());
  ASSERT_EQ(sent_rap.size(), 1U);
  EXPECT_TRUE(sent_rap[0]);
  EXPECT_EQ(send.Counters().idr_gate_state, IdrGateState::kNormal);

  // Normal-state keyframe request + encode failure MUST NOT lose the keyframe request.
  send.RequestKeyframe(/*arm_idr_gate=*/false, 3000);
  mock_ptr->fail_next_encode = true;
  EXPECT_FALSE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 2U), {}, 3010).ok());
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 3U), {}, 3020).ok());
  ASSERT_EQ(sent_rap.size(), 2U);
  EXPECT_TRUE(sent_rap[1]);
}

TEST(VideoCscTest, FusedAvx2MatchesScalarBitExactForNv12AndP010) {
  struct DimCase {
    uint32_t w;
    uint32_t h;
    uint32_t extra_src_stride;
    uint32_t extra_dst_stride;
  };
  const DimCase cases[] = {
      {17U, 13U, 0U, 0U},
      {32U, 16U, 12U, 8U},
      {64U, 33U, 16U, 16U},
      {191U, 107U, 20U, 12U},
      {1024U, 512U, 0U, 0U},  // Exercises aligned non-temporal streaming-store AVX2 path.
  };
  constexpr uint8_t kCorners[8][3] = {
      {0U, 0U, 0U},       {255U, 255U, 255U}, {255U, 0U, 0U},   {0U, 255U, 0U},
      {0U, 0U, 255U},     {255U, 255U, 0U},   {0U, 255U, 255U}, {255U, 0U, 255U},
  };

  for (const DimCase& tc : cases) {
    const uint32_t src_stride = tc.w * 4U + tc.extra_src_stride;
    std::vector<uint8_t> bgra(static_cast<size_t>(src_stride) * tc.h, 0U);
    uint32_t seed = 0x12345678U ^ (tc.w * 131U) ^ (tc.h * 977U);
    for (uint32_t y = 0U; y < tc.h; ++y) {
      uint8_t* row = bgra.data() + static_cast<size_t>(y) * src_stride;
      for (uint32_t x = 0U; x < tc.w; ++x) {
        if (y == 0U && x < 8U) {
          row[x * 4U + 0U] = kCorners[x][0];
          row[x * 4U + 1U] = kCorners[x][1];
          row[x * 4U + 2U] = kCorners[x][2];
          row[x * 4U + 3U] = 255U;
        } else {
          seed = seed * 1664525U + 1013904223U;
          row[x * 4U + 0U] = static_cast<uint8_t>((seed >> 24U) & 0xFFU);
          row[x * 4U + 1U] = static_cast<uint8_t>((seed >> 16U) & 0xFFU);
          row[x * 4U + 2U] = static_cast<uint8_t>((seed >> 8U) & 0xFFU);
          row[x * 4U + 3U] = static_cast<uint8_t>(seed & 0xFFU);
        }
      }
    }

    for (const bool full_range : {true, false}) {
      // 1. NV12 bit-exact parity.
      const uint32_t nv_y_stride = tc.w + tc.extra_dst_stride;
      const uint32_t nv_uv_stride = (tc.w & ~1U) + tc.extra_dst_stride + 2U;
      const size_t uv_rows = tc.h / 2U;
      std::vector<uint8_t> y_fast(static_cast<size_t>(nv_y_stride) * tc.h, 0xA5U);
      const size_t nv_uv_bytes = static_cast<size_t>(nv_uv_stride) * std::max<size_t>(1U, uv_rows);
      std::vector<uint8_t> uv_fast(nv_uv_bytes, 0x5AU);
      std::vector<uint8_t> y_ref = y_fast;
      std::vector<uint8_t> uv_ref = uv_fast;

      detail::ConvertBgraToNv12(bgra.data(), src_stride, tc.w, tc.h, y_fast.data(), nv_y_stride,
                                uv_fast.data(), nv_uv_stride, full_range);
      detail::ConvertBgraToNv12Scalar(bgra.data(), src_stride, tc.w, tc.h, y_ref.data(),
                                      nv_y_stride, uv_ref.data(), nv_uv_stride, full_range);
      EXPECT_EQ(y_fast, y_ref) << "NV12 Y mismatch " << tc.w << "x" << tc.h
                               << " full=" << full_range;
      EXPECT_EQ(uv_fast, uv_ref) << "NV12 UV mismatch " << tc.w << "x" << tc.h
                                 << " full=" << full_range;

      // 2. P010LE bit-exact parity.
      const uint32_t p10_y_stride = tc.w * 2U + tc.extra_dst_stride * 2U;
      const uint32_t p10_uv_stride = (tc.w & ~1U) * 2U + tc.extra_dst_stride * 2U + 4U;
      std::vector<uint8_t> p10_y_fast(static_cast<size_t>(p10_y_stride) * tc.h, 0xA5U);
      std::vector<uint8_t> p10_uv_fast(
          static_cast<size_t>(p10_uv_stride) * std::max<size_t>(1U, uv_rows), 0x5AU);
      std::vector<uint8_t> p10_y_ref = p10_y_fast;
      std::vector<uint8_t> p10_uv_ref = p10_uv_fast;

      detail::ConvertBgraToP010(bgra.data(), src_stride, tc.w, tc.h, p10_y_fast.data(),
                                p10_y_stride, p10_uv_fast.data(), p10_uv_stride, full_range);
      detail::ConvertBgraToP010Scalar(bgra.data(), src_stride, tc.w, tc.h, p10_y_ref.data(),
                                      p10_y_stride, p10_uv_ref.data(), p10_uv_stride, full_range);
      EXPECT_EQ(p10_y_fast, p10_y_ref)
          << "P010 Y mismatch " << tc.w << "x" << tc.h << " full=" << full_range;
      EXPECT_EQ(p10_uv_fast, p10_uv_ref)
          << "P010 UV mismatch " << tc.w << "x" << tc.h << " full=" << full_range;
    }
  }
}

TEST(VideoSendStreamTest, VerifiedNalFlagsTrustEncoderWithoutRedundantAnnexBScan) {
  class FlagEncoder final : public IVideoEncoder {
   public:
    bool verified = true;
    bool report_rap = true;

    EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kMock; }
    std::string DeviceName() const override { return "FlagMock"; }
    common::Result Initialize(const VideoEncoderParams&) override { return common::Result::Ok(); }
    std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                            bool /*force_idr*/) override {
      EncodedVideoFrame out{};
      out.frame_index = input.frame_index;
      // Deliberately emit a non-RAP P-slice payload; verified==true trusts encoder flags directly,
      // while verified==false falls back to full Annex-B bitstream parsing.
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x41}, std::byte{0x9A}};
      out.is_closed_rap = report_rap;
      out.is_keyframe = report_rap;
      out.nal_flags_verified = verified;
      return out;
    }
    void RequestKeyframe() override {}
    common::Result UpdateBitrate(uint32_t, uint32_t) override { return common::Result::Ok(); }
    void Shutdown() override {}
  };

  auto mock = std::make_unique<FlagEncoder>();
  FlagEncoder* mock_ptr = mock.get();

  std::vector<base::TransportMediaMetadata> metas;
  VideoSendStream send;
  VideoSendStreamConfig cfg{};
  cfg.stream_id = "verified_flags";
  cfg.package_type = common::PackageType::kRaw;
  cfg.encoder_params.codec = common::VideoCodecType::kH264;
  ASSERT_TRUE(send.Initialize(
                      cfg,
                      [&](std::vector<std::byte>, const base::TransportMediaMetadata& meta) {
                        metas.push_back(meta);
                        return true;
                      },
                      std::move(mock))
                  .ok());

  std::vector<uint8_t> bgra;
  // 1. verified=true, report_rap=true -> trusts encoder flag (closed RAP, non-droppable).
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 0U), {}, 1000).ok());
  ASSERT_EQ(metas.size(), 1U);
  EXPECT_TRUE(metas[0].is_closed_rap);
  EXPECT_FALSE(metas[0].droppable);

  // 2. verified=false, report_rap=true -> falls back to Annex-B parser (sees P-slice 0x41 -> false).
  mock_ptr->verified = false;
  ASSERT_TRUE(send.SubmitFrame(MakeBgraSurface(bgra, 64U, 64U, 1U), {}, 1016).ok());
  ASSERT_EQ(metas.size(), 2U);
  EXPECT_FALSE(metas[1].is_closed_rap);
  EXPECT_TRUE(metas[1].droppable);
}

TEST(NvencEncoderLiveTest, PinnedHostCacheEvictsLruSafelyAcrossDistinctBuffers) {
  if (kSanitizerBuild) {
    GTEST_SKIP() << "NVENC driver skipped under sanitizers";
  }
  auto enc = CreateNvencEncoder();
  VideoEncoderParams p{};
  p.codec = common::VideoCodecType::kH265;
  p.width = 256U;
  p.height = 128U;
  p.fps = 60U;
  p.target_kbps = 8000U;
  p.full_range = true;
  if (!enc->Initialize(p).ok()) {
    GTEST_SKIP() << "No live NVENC GPU available";
  }

  // Submit 12 distinct host buffers (> 8-slot LRU cache) to verify pinning, eviction, and cleanup.
  std::vector<std::vector<uint8_t>> buffers(12U);
  for (size_t i = 0U; i < buffers.size(); ++i) {
    buffers[i].assign(static_cast<size_t>(p.width) * p.height * 4U,
                      static_cast<uint8_t>(20U + i * 15U));
    RawVideoSurface surf{};
    surf.storage = RawVideoSurface::Storage::kCpuBgra;
    surf.plane_data[0] = buffers[i].data();
    surf.stride[0] = p.width * 4U;
    surf.width = p.width;
    surf.height = p.height;
    surf.frame_index = static_cast<uint32_t>(i);
    auto encoded = enc->Encode(surf, i == 0U);
    ASSERT_TRUE(encoded.has_value());
    EXPECT_TRUE(encoded->nal_flags_verified);
    EXPECT_FALSE(encoded->bitstream.empty());
    if (i == 0U) {
      EXPECT_TRUE(encoded->is_closed_rap);
      EXPECT_EQ(encoded->full_range_flag, 1);
    }
  }
  enc->Shutdown();
}

}  // namespace
}  // namespace openpico::media::video
