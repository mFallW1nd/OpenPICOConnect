#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

#include "../src/bitstream_builders.h"
#include "openpico/common/enums.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/media/video/hdr_color_convert.h"
#include "openpico/media/video/video_encoder.h"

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

uint32_t PackAbgr2101010(uint32_t r10, uint32_t g10, uint32_t b10, uint32_t a2 = 3U) noexcept {
  return (r10 & 0x3FFU) | ((g10 & 0x3FFU) << 10U) | ((b10 & 0x3FFU) << 20U) | ((a2 & 0x3U) << 30U);
}

uint32_t PackArgb2101010(uint32_t r10, uint32_t g10, uint32_t b10, uint32_t a2 = 3U) noexcept {
  return (b10 & 0x3FFU) | ((g10 & 0x3FFU) << 10U) | ((r10 & 0x3FFU) << 20U) | ((a2 & 0x3U) << 30U);
}

// IEEE-754 binary32 -> binary16 encoder for constructing RGBA16F test surfaces.
uint16_t FloatToHalf(float f) noexcept {
  const uint32_t bits = std::bit_cast<uint32_t>(f);
  const uint16_t sign = static_cast<uint16_t>((bits >> 16U) & 0x8000U);
  const uint32_t exp = (bits >> 23U) & 0xFFU;
  const uint32_t mant = bits & 0x007FFFFFU;
  if (exp == 0xFFU) {
    if (mant == 0U) return static_cast<uint16_t>(sign | 0x7C00U);  // +/- Inf
    return static_cast<uint16_t>(sign | 0x7E00U);                  // qNaN
  }
  const int32_t unbiased = static_cast<int32_t>(exp) - 127;
  if (unbiased > 15) {
    return static_cast<uint16_t>(sign | 0x7BFFU);  // Clamp overflow to max finite half
  }
  if (unbiased < -24) {
    return sign;  // Underflow to +/- 0
  }
  if (unbiased < -14) {
    // Subnormal half-float.
    const uint32_t full_m = mant | 0x00800000U;
    const uint32_t shift = static_cast<uint32_t>(-14 - unbiased + 13);
    return static_cast<uint16_t>(sign | static_cast<uint16_t>(full_m >> shift));
  }
  const uint16_t h_exp = static_cast<uint16_t>(static_cast<uint32_t>(unbiased + 15) << 10U);
  const uint16_t h_mant = static_cast<uint16_t>(mant >> 13U);
  return static_cast<uint16_t>(sign | h_exp | h_mant);
}

struct FfprobeStreamVui {
  std::string pix_fmt;
  std::string color_range;
  std::string color_space;
  std::string color_transfer;
  std::string color_primaries;
};

bool ProbeStreamVuiWithFfprobe(common::VideoCodecType codec, std::span<const std::byte> bitstream,
                               FfprobeStreamVui* out) {
  if (out == nullptr || bitstream.empty()) return false;
  if (::access("/usr/bin/ffprobe", X_OK) != 0) return false;

  static uint32_t seq = 0U;
  const std::string tag = std::to_string(::getpid()) + "_hdr_" + std::to_string(++seq);
  const std::filesystem::path in_path =
      std::filesystem::temp_directory_path() / ("openpico_hdr_probe_" + tag + ".bs");
  const std::filesystem::path out_path =
      std::filesystem::temp_directory_path() / ("openpico_hdr_probe_" + tag + ".txt");

  {
    std::ofstream ofs(in_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(bitstream.data()),
              static_cast<std::streamsize>(bitstream.size()));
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
    *out = FfprobeStreamVui{};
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

bool DecodeFirstFrameYuv420P10WithFfmpeg(std::span<const std::byte> hevc_annexb, uint32_t w,
                                         uint32_t h, std::vector<uint16_t>* out_y,
                                         std::vector<uint16_t>* out_u,
                                         std::vector<uint16_t>* out_v) {
  if (hevc_annexb.empty() || out_y == nullptr || out_u == nullptr || out_v == nullptr) return false;
  if (::access("/usr/bin/ffmpeg", X_OK) != 0) return false;

  static uint32_t seq = 0U;
  const std::string tag = std::to_string(::getpid()) + "_hdr10dec_" + std::to_string(++seq);
  const std::filesystem::path in_path =
      std::filesystem::temp_directory_path() / ("openpico_hdr_dec_" + tag + ".hevc");
  const std::filesystem::path out_path =
      std::filesystem::temp_directory_path() / ("openpico_hdr_dec_" + tag + ".yuv");

  {
    std::ofstream ofs(in_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(hevc_annexb.data()),
              static_cast<std::streamsize>(hevc_annexb.size()));
  }

  const std::string cmd = std::string("/usr/bin/ffmpeg -nostdin -y -v error -f hevc -i \"") +
                          in_path.string() + "\" -frames:v 1 -f rawvideo -pix_fmt yuv420p10le \"" +
                          out_path.string() + "\"";
  const int rc = std::system(cmd.c_str());

  bool ok = false;
  const size_t y_samples = static_cast<size_t>(w) * h;
  const size_t c_samples = static_cast<size_t>(w / 2U) * (h / 2U);
  const size_t total_bytes = (y_samples + 2U * c_samples) * sizeof(uint16_t);
  if (rc == 0 && std::filesystem::exists(out_path)) {
    std::ifstream ifs(out_path, std::ios::binary);
    out_y->resize(y_samples);
    out_u->resize(c_samples);
    out_v->resize(c_samples);
    ifs.read(reinterpret_cast<char*>(out_y->data()),
             static_cast<std::streamsize>(y_samples * sizeof(uint16_t)));
    ifs.read(reinterpret_cast<char*>(out_u->data()),
             static_cast<std::streamsize>(c_samples * sizeof(uint16_t)));
    ifs.read(reinterpret_cast<char*>(out_v->data()),
             static_cast<std::streamsize>(c_samples * sizeof(uint16_t)));
    ok = (static_cast<size_t>(ifs.gcount()) == c_samples * sizeof(uint16_t)) &&
         (std::filesystem::file_size(out_path) == total_bytes);
  }
  std::error_code ec;
  std::filesystem::remove(in_path, ec);
  std::filesystem::remove(out_path, ec);
  return ok;
}

TEST(HdrColorConvertTest, ComputeColorVuiParamsMatchesItuTH273AndPreservesDefaults) {
  const VideoEncoderParams defaults{};
  EXPECT_EQ(defaults.color_space, VideoColorSpace::kSdrBt709);
  EXPECT_TRUE(defaults.full_range);
  EXPECT_FALSE(defaults.allow_software_fallback);

  const ColorVuiParams sdr_full = ComputeColorVuiParams(VideoColorSpace::kSdrBt709, true);
  EXPECT_EQ(sdr_full.color_primaries, 1U);
  EXPECT_EQ(sdr_full.transfer_characteristics, 1U);
  EXPECT_EQ(sdr_full.matrix_coefficients, 1U);
  EXPECT_TRUE(sdr_full.video_full_range_flag);

  const ColorVuiParams sdr_lim = ComputeColorVuiParams(VideoColorSpace::kSdrBt709, false);
  EXPECT_EQ(sdr_lim.color_primaries, 1U);
  EXPECT_EQ(sdr_lim.transfer_characteristics, 1U);
  EXPECT_EQ(sdr_lim.matrix_coefficients, 1U);
  EXPECT_FALSE(sdr_lim.video_full_range_flag);

  const ColorVuiParams hdr_lim = ComputeColorVuiParams(VideoColorSpace::kHdr10PqBt2020, false);
  EXPECT_EQ(hdr_lim.color_primaries, 9U);
  EXPECT_EQ(hdr_lim.transfer_characteristics, 16U);
  EXPECT_EQ(hdr_lim.matrix_coefficients, 9U);
  EXPECT_FALSE(hdr_lim.video_full_range_flag);

  const ColorVuiParams hdr_full = ComputeColorVuiParams(VideoColorSpace::kHdr10PqBt2020, true);
  EXPECT_EQ(hdr_full.color_primaries, 9U);
  EXPECT_EQ(hdr_full.transfer_characteristics, 16U);
  EXPECT_EQ(hdr_full.matrix_coefficients, 9U);
  EXPECT_TRUE(hdr_full.video_full_range_flag);
}

TEST(HdrColorConvertTest, HalfToFloatAndPqSt2084ReferenceCurve) {
  // IEEE-754 binary16 edge cases: +0, -0, 1.0, -2.0, 12.5 (1000 nits scRGB), 125.0 (10000 nits),
  // smallest subnormal (2^-24), +Inf, NaN.
  EXPECT_FLOAT_EQ(HalfToFloat(0x0000U), 0.0F);
  EXPECT_FLOAT_EQ(HalfToFloat(0x8000U), -0.0F);
  EXPECT_FLOAT_EQ(HalfToFloat(0x3C00U), 1.0F);
  EXPECT_FLOAT_EQ(HalfToFloat(0xC000U), -2.0F);
  EXPECT_NEAR(HalfToFloat(FloatToHalf(12.5F)), 12.5F, 1e-3F);
  EXPECT_NEAR(HalfToFloat(FloatToHalf(125.0F)), 125.0F, 0.25F);
  EXPECT_NEAR(HalfToFloat(0x0001U), std::ldexp(1.0F, -24), 1e-10F);
  EXPECT_TRUE(std::isinf(HalfToFloat(0x7C00U)));
  EXPECT_TRUE(std::isnan(HalfToFloat(0x7E00U)));

  // Exact SMPTE ST 2084 PQ OETF reference checkpoints (1.0 = 10,000 nits).
  EXPECT_FLOAT_EQ(LinearToPqSt2084(0.0F), 0.0F);
  EXPECT_FLOAT_EQ(LinearToPqSt2084(-0.5F), 0.0F);
  EXPECT_FLOAT_EQ(LinearToPqSt2084(1.0F), 1.0F);
  EXPECT_FLOAT_EQ(LinearToPqSt2084(2.0F), 1.0F);
  EXPECT_NEAR(LinearToPqSt2084(0.01F), 0.508078F, 1e-4F);   // 100 nits
  EXPECT_NEAR(LinearToPqSt2084(0.10F), 0.751827F, 1e-4F);   // 1,000 nits
  EXPECT_NEAR(LinearToPqSt2084(0.40F), 0.902572F, 1e-4F);   // 4,000 nits
}

TEST(HdrColorConvertTest, AbgrAndArgb2101010Avx2MatchesScalarBitExact) {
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
      {256U, 128U, 0U, 0U},
  };
  constexpr uint32_t kCorners[8][3] = {
      {0U, 0U, 0U},       {1023U, 1023U, 1023U}, {1023U, 0U, 0U},    {0U, 1023U, 0U},
      {0U, 0U, 1023U},    {512U, 512U, 512U},    {1023U, 1023U, 0U}, {0U, 1023U, 1023U},
  };

  for (const DimCase& tc : cases) {
    const uint32_t src_stride = tc.w * 4U + tc.extra_src_stride;
    std::vector<uint8_t> abgr(static_cast<size_t>(src_stride) * tc.h, 0U);
    std::vector<uint8_t> argb(static_cast<size_t>(src_stride) * tc.h, 0U);
    uint32_t seed = 0x9E3779B9U ^ (tc.w * 257U) ^ (tc.h * 613U);

    for (uint32_t y = 0U; y < tc.h; ++y) {
      uint8_t* abgr_row = abgr.data() + static_cast<size_t>(y) * src_stride;
      uint8_t* argb_row = argb.data() + static_cast<size_t>(y) * src_stride;
      for (uint32_t x = 0U; x < tc.w; ++x) {
        uint32_t r = 0U;
        uint32_t g = 0U;
        uint32_t b = 0U;
        if (y < 2U && x < 16U) {
          const size_t ci = x / 2U;
          r = kCorners[ci][0];
          g = kCorners[ci][1];
          b = kCorners[ci][2];
        } else {
          seed = seed * 1664525U + 1013904223U;
          r = (seed >> 22U) & 0x3FFU;
          seed = seed * 1664525U + 1013904223U;
          g = (seed >> 22U) & 0x3FFU;
          seed = seed * 1664525U + 1013904223U;
          b = (seed >> 22U) & 0x3FFU;
        }
        const uint32_t p_abgr = PackAbgr2101010(r, g, b);
        const uint32_t p_argb = PackArgb2101010(r, g, b);
        std::memcpy(abgr_row + static_cast<size_t>(x) * 4U, &p_abgr, sizeof(p_abgr));
        std::memcpy(argb_row + static_cast<size_t>(x) * 4U, &p_argb, sizeof(p_argb));
      }
    }

    const uint32_t y_stride = tc.w * 2U + tc.extra_dst_stride * 2U;
    const uint32_t uv_stride = (tc.w & ~1U) * 2U + tc.extra_dst_stride * 2U + 4U;
    const size_t uv_rows = std::max<size_t>(1U, tc.h / 2U);

    for (const bool full_range : {false, true}) {
      for (const bool bt2020 : {true, false}) {
        std::vector<uint8_t> y_fast(static_cast<size_t>(y_stride) * tc.h, 0xA5U);
        std::vector<uint8_t> uv_fast(static_cast<size_t>(uv_stride) * uv_rows, 0x5AU);
        std::vector<uint8_t> y_ref = y_fast;
        std::vector<uint8_t> uv_ref = uv_fast;

        ConvertAbgr2101010ToP010(abgr.data(), tc.w, tc.h, src_stride, y_fast.data(), y_stride,
                                 uv_fast.data(), uv_stride, full_range, bt2020);
        ConvertAbgr2101010ToP010Scalar(abgr.data(), tc.w, tc.h, src_stride, y_ref.data(), y_stride,
                                       uv_ref.data(), uv_stride, full_range, bt2020);
        ASSERT_EQ(y_fast, y_ref) << "ABGR2101010 Y mismatch " << tc.w << "x" << tc.h;
        ASSERT_EQ(uv_fast, uv_ref) << "ABGR2101010 UV mismatch " << tc.w << "x" << tc.h;

        // ARGB2101010 with identical RGB values MUST match ABGR2101010 AND its scalar reference!
        std::vector<uint8_t> y_argb(static_cast<size_t>(y_stride) * tc.h, 0xA5U);
        std::vector<uint8_t> uv_argb(static_cast<size_t>(uv_stride) * uv_rows, 0x5AU);
        std::vector<uint8_t> y_argb_ref = y_argb;
        std::vector<uint8_t> uv_argb_ref = uv_argb;
        ConvertArgb2101010ToP010(argb.data(), tc.w, tc.h, src_stride, y_argb.data(), y_stride,
                                 uv_argb.data(), uv_stride, full_range, bt2020);
        ConvertArgb2101010ToP010Scalar(argb.data(), tc.w, tc.h, src_stride, y_argb_ref.data(),
                                       y_stride, uv_argb_ref.data(), uv_stride, full_range, bt2020);
        EXPECT_EQ(y_argb, y_argb_ref);
        EXPECT_EQ(uv_argb, uv_argb_ref);
        EXPECT_EQ(y_argb, y_fast);
        EXPECT_EQ(uv_argb, uv_fast);

        // Verify corner invariants on row 0 (each corner occupies a 2x2 block at x = 2*ci).
        const auto* y0 = reinterpret_cast<const uint16_t*>(y_fast.data());
        const auto* uv0 = reinterpret_cast<const uint16_t*>(uv_fast.data());
        const uint16_t expected_black = full_range ? 0U : static_cast<uint16_t>(64U << 6U);
        const uint16_t expected_white =
            full_range ? static_cast<uint16_t>(1023U << 6U) : static_cast<uint16_t>(940U << 6U);
        constexpr uint16_t kNeutralChroma = static_cast<uint16_t>(512U << 6U);

        // Black (ci=0), White (ci=1), Mid-gray 512 (ci=5): exact neutral chroma, zero LSB noise.
        EXPECT_EQ(y0[0], expected_black);
        EXPECT_EQ(uv0[0], kNeutralChroma);
        EXPECT_EQ(uv0[1], kNeutralChroma);
        EXPECT_EQ(y0[2], expected_white);
        EXPECT_EQ(uv0[2], kNeutralChroma);
        EXPECT_EQ(uv0[3], kNeutralChroma);
        EXPECT_EQ(uv0[10], kNeutralChroma);
        EXPECT_EQ(uv0[11], kNeutralChroma);

        // Every P010 sample has lower 6 bits zero.
        for (uint32_t x = 0U; x < tc.w; ++x) {
          EXPECT_EQ(y0[x] & 0x003FU, 0U);
        }
      }
    }
  }
}

TEST(HdrColorConvertTest, Rgba16FToP010Hdr10PqAvx2MatchesScalarBitExact) {
  struct DimCase {
    uint32_t w;
    uint32_t h;
    uint32_t extra_src_stride;
    uint32_t extra_dst_stride;
  };
  const DimCase cases[] = {
      {17U, 13U, 0U, 0U},
      {32U, 16U, 16U, 8U},
      {64U, 33U, 24U, 16U},
      {191U, 107U, 16U, 12U},
  };

  for (const DimCase& tc : cases) {
    const uint32_t src_stride = tc.w * 8U + tc.extra_src_stride;
    std::vector<uint8_t> rgba16f(static_cast<size_t>(src_stride) * tc.h, 0U);
    uint32_t seed = 0xA5A51234U ^ (tc.w * 97U) ^ (tc.h * 521U);

    auto write_px = [&](uint32_t x, uint32_t y, uint16_t hr, uint16_t hg, uint16_t hb) {
      uint16_t px[4] = {hr, hg, hb, 0x3C00U};
      std::memcpy(rgba16f.data() + static_cast<size_t>(y) * src_stride +
                      static_cast<size_t>(x) * 8U,
                  px, sizeof(px));
    };

    for (uint32_t y = 0U; y < tc.h; ++y) {
      for (uint32_t x = 0U; x < tc.w; ++x) {
        if (y < 2U && x < 2U) {
          // 0 nits black.
          write_px(x, y, FloatToHalf(0.0F), FloatToHalf(0.0F), FloatToHalf(0.0F));
        } else if (y < 2U && x < 4U) {
          // 1,000 nits neutral gray in scRGB (12.5 * 80 nits = 1000 nits).
          const uint16_t h1k = FloatToHalf(12.5F);
          write_px(x, y, h1k, h1k, h1k);
        } else if (y < 2U && x < 6U) {
          // 10,000 nits peak white in scRGB (125.0 * 80 nits = 10000 nits).
          const uint16_t h10k = FloatToHalf(125.0F);
          write_px(x, y, h10k, h10k, h10k);
        } else if (y < 2U && x < 8U) {
          // Adversarial IEEE-754 half-float values: NaN, +Inf, -Inf.
          write_px(x, y, 0x7E00U, 0x7C00U, 0xFC00U);
        } else if (y < 2U && x < 10U) {
          // Wide-gamut scRGB pixel with slightly negative G/B + high R.
          write_px(x, y, FloatToHalf(15.0F), FloatToHalf(-0.5F), FloatToHalf(-0.25F));
        } else {
          seed = seed * 1664525U + 1013904223U;
          const float rf = static_cast<float>(seed & 0xFFFFU) / 2048.0F - 1.0F;
          seed = seed * 1664525U + 1013904223U;
          const float gf = static_cast<float>(seed & 0xFFFFU) / 2048.0F - 1.0F;
          seed = seed * 1664525U + 1013904223U;
          const float bf = static_cast<float>(seed & 0xFFFFU) / 2048.0F - 1.0F;
          write_px(x, y, FloatToHalf(rf), FloatToHalf(gf), FloatToHalf(bf));
        }
      }
    }

    const uint32_t y_stride = tc.w * 2U + tc.extra_dst_stride * 2U;
    const uint32_t uv_stride = (tc.w & ~1U) * 2U + tc.extra_dst_stride * 2U + 4U;
    const size_t uv_rows = std::max<size_t>(1U, tc.h / 2U);

    for (const bool full_range : {false, true}) {
      for (const bool src_bt2020 : {false, true}) {
        std::vector<uint8_t> y_fast(static_cast<size_t>(y_stride) * tc.h, 0xA5U);
        std::vector<uint8_t> uv_fast(static_cast<size_t>(uv_stride) * uv_rows, 0x5AU);
        std::vector<uint8_t> y_ref = y_fast;
        std::vector<uint8_t> uv_ref = uv_fast;

        ConvertRgba16FToP010Hdr10Pq(rgba16f.data(), tc.w, tc.h, src_stride, y_fast.data(), y_stride,
                                    uv_fast.data(), uv_stride, full_range, src_bt2020, 80.0F);
        ConvertRgba16FToP010Hdr10PqScalar(rgba16f.data(), tc.w, tc.h, src_stride, y_ref.data(),
                                          y_stride, uv_ref.data(), uv_stride, full_range,
                                          src_bt2020, 80.0F);

        ASSERT_EQ(y_fast, y_ref) << "RGBA16F PQ Y mismatch " << tc.w << "x" << tc.h
                                 << " full=" << full_range << " bt2020=" << src_bt2020;
        ASSERT_EQ(uv_fast, uv_ref) << "RGBA16F PQ UV mismatch " << tc.w << "x" << tc.h
                                   << " full=" << full_range << " bt2020=" << src_bt2020;

        // Verify 1,000-nit neutral gray (x=2) and 10,000-nit peak white (x=4).
        const auto* y0 = reinterpret_cast<const uint16_t*>(y_fast.data());
        const auto* uv0 = reinterpret_cast<const uint16_t*>(uv_fast.data());
        const int32_t y_1k = static_cast<int32_t>(y0[2] >> 6U);
        const int32_t expected_1k = full_range ? 769 : 723;  // PQ(0.1)=0.7518 -> 769 full / 723 TV
        EXPECT_NEAR(y_1k, expected_1k, 2);
        EXPECT_EQ(uv0[2], static_cast<uint16_t>(512U << 6U));
        EXPECT_EQ(uv0[3], static_cast<uint16_t>(512U << 6U));

        const uint16_t expected_peak =
            full_range ? static_cast<uint16_t>(1023U << 6U) : static_cast<uint16_t>(940U << 6U);
        EXPECT_EQ(y0[4], expected_peak);
        EXPECT_EQ(uv0[4], static_cast<uint16_t>(512U << 6U));
        EXPECT_EQ(uv0[5], static_cast<uint16_t>(512U << 6U));
      }
    }
  }
}

TEST(HdrColorConvertTest, BgraToP010Bt2020Avx2MatchesScalarBitExact) {
  constexpr uint32_t kW = 67U;
  constexpr uint32_t kH = 35U;
  constexpr uint32_t kSrcStride = kW * 4U + 12U;
  constexpr uint32_t kYStride = kW * 2U + 16U;
  constexpr uint32_t kUvStride = (kW & ~1U) * 2U + 16U;

  std::vector<uint8_t> bgra(static_cast<size_t>(kSrcStride) * kH, 0U);
  uint32_t seed = 0x55AA33CCU;
  for (uint32_t y = 0U; y < kH; ++y) {
    uint8_t* row = bgra.data() + static_cast<size_t>(y) * kSrcStride;
    for (uint32_t x = 0U; x < kW; ++x) {
      if (y < 2U && x < 2U) {
        // Pure red (B=0, G=0, R=255): exercises BT.2020 K_R = 0.2627 vs BT.709 K_R = 0.2126.
        row[x * 4U + 0U] = 0U;
        row[x * 4U + 1U] = 0U;
        row[x * 4U + 2U] = 255U;
        row[x * 4U + 3U] = 255U;
      } else if (y < 2U && x < 4U) {
        // Neutral gray (128, 128, 128).
        row[x * 4U + 0U] = 128U;
        row[x * 4U + 1U] = 128U;
        row[x * 4U + 2U] = 128U;
        row[x * 4U + 3U] = 255U;
      } else {
        seed = seed * 1664525U + 1013904223U;
        row[x * 4U + 0U] = static_cast<uint8_t>((seed >> 24U) & 0xFFU);
        row[x * 4U + 1U] = static_cast<uint8_t>((seed >> 16U) & 0xFFU);
        row[x * 4U + 2U] = static_cast<uint8_t>((seed >> 8U) & 0xFFU);
        row[x * 4U + 3U] = 255U;
      }
    }
  }

  for (const bool full_range : {false, true}) {
    std::vector<uint8_t> y_fast(static_cast<size_t>(kYStride) * kH, 0xA5U);
    std::vector<uint8_t> uv_fast(static_cast<size_t>(kUvStride) * (kH / 2U), 0x5AU);
    std::vector<uint8_t> y_ref = y_fast;
    std::vector<uint8_t> uv_ref = uv_fast;

    ConvertBgraToP010Bt2020(bgra.data(), kW, kH, kSrcStride, y_fast.data(), kYStride,
                            uv_fast.data(), kUvStride, full_range);
    ConvertBgraToP010Bt2020Scalar(bgra.data(), kW, kH, kSrcStride, y_ref.data(), kYStride,
                                  uv_ref.data(), kUvStride, full_range);
    ASSERT_EQ(y_fast, y_ref);
    ASSERT_EQ(uv_fast, uv_ref);

    // Pure red luma under BT.2020 full-range is ~0.2627 * 1023 = 269 (vs BT.709 ~217).
    const auto* y0 = reinterpret_cast<const uint16_t*>(y_fast.data());
    const auto* uv0 = reinterpret_cast<const uint16_t*>(uv_fast.data());
    const int32_t red_y = static_cast<int32_t>(y0[0] >> 6U);
    EXPECT_NEAR(red_y, full_range ? 269 : 294, 2);
    // Neutral gray must have exact zero chroma tint.
    EXPECT_EQ(uv0[2], static_cast<uint16_t>(512U << 6U));
    EXPECT_EQ(uv0[3], static_cast<uint16_t>(512U << 6U));
  }
}

TEST(BitstreamParserAv1Test, ParsesObuSequenceHeaderKeyframeInterFrameAndHdr10ColorConfig) {
  // Build a non-reduced AV1 OBU_SEQUENCE_HEADER (HDR10 10-bit BT.2020 PQ, 3840x2160) so we test
  // full temporal unit framing with OBU_TEMPORAL_DELIMITER + OBU_SEQUENCE_HEADER + OBU_FRAME /
  // OBU_FRAME_HEADER + OBU_TILE_GROUP!
  auto build_normal_av1_seq = [](uint32_t w, uint32_t h, bool ten_bit, bool full_range,
                                 VideoColorSpace cs) -> std::vector<uint8_t> {
    const ColorVuiParams vui = ComputeColorVuiParams(cs, full_range);
    detail::BitWriter bw;
    bw.WriteBits(0U, 3U);   // seq_profile = 0 (Main)
    bw.WriteBit(0U);        // still_picture = 0
    bw.WriteBit(0U);        // reduced_still_picture_header = 0 (normal video stream)
    bw.WriteBit(0U);        // timing_info_present_flag = 0
    bw.WriteBit(0U);        // initial_display_delay_present_flag = 0
    bw.WriteBits(0U, 5U);   // operating_points_cnt_minus_1 = 0
    bw.WriteBits(0U, 12U);  // operating_point_idc[0]
    bw.WriteBits(12U, 5U);  // seq_level_idx[0] = 5.0 (>7 -> seq_tier follows!)
    bw.WriteBit(0U);        // seq_tier[0] = 0
    bw.WriteBits(15U, 4U);  // frame_width_bits_minus_1 = 15
    bw.WriteBits(15U, 4U);  // frame_height_bits_minus_1 = 15
    bw.WriteBits(w - 1U, 16U);
    bw.WriteBits(h - 1U, 16U);
    bw.WriteBit(0U);  // frame_id_numbers_present_flag = 0
    bw.WriteBit(0U);  // use_128x128_superblock
    bw.WriteBit(0U);  // enable_filter_intra
    bw.WriteBit(0U);  // enable_intra_edge_filter
    bw.WriteBit(0U);  // enable_interintra_compound
    bw.WriteBit(0U);  // enable_masked_compound
    bw.WriteBit(0U);  // enable_warped_motion
    bw.WriteBit(0U);  // enable_dual_filter
    bw.WriteBit(0U);  // enable_order_hint = 0
    bw.WriteBit(1U);  // seq_choose_screen_content_tools = 1
    bw.WriteBit(1U);  // seq_choose_integer_mv = 1
    bw.WriteBit(0U);  // enable_superres
    bw.WriteBit(1U);  // enable_cdef
    bw.WriteBit(0U);  // enable_restoration
    // color_config()
    bw.WriteBit(ten_bit ? 1U : 0U);                 // high_bitdepth
    bw.WriteBit(0U);                                // mono_chrome = 0
    bw.WriteBit(1U);                                // color_description_present_flag = 1
    bw.WriteBits(vui.color_primaries, 8U);          // color_primaries
    bw.WriteBits(vui.transfer_characteristics, 8U); // transfer_characteristics
    bw.WriteBits(vui.matrix_coefficients, 8U);      // matrix_coefficients
    bw.WriteBit(vui.video_full_range_flag ? 1U : 0U);
    bw.WriteBits(0U, 2U);  // chroma_sample_position
    bw.WriteBit(0U);       // separate_uv_delta_q
    bw.WriteBit(0U);       // film_grain_params_present
    bw.WriteBit(1U);       // trailing_one_bit
    bw.ByteAlignZero();
    return bw.Bytes();
  };

  // 1. HDR10 10-bit BT.2020 PQ keyframe: TD + SEQ_HDR + OBU_FRAME (KEY_FRAME = 0x10).
  const auto seq_hdr10 =
      build_normal_av1_seq(3840U, 2160U, true, false, VideoColorSpace::kHdr10PqBt2020);
  std::vector<std::byte> key_unit;
  detail::AppendAv1Obu(key_unit, static_cast<uint8_t>(Av1ObuType::kTemporalDelimiter), {});
  detail::AppendAv1Obu(key_unit, static_cast<uint8_t>(Av1ObuType::kSequenceHeader), seq_hdr10);
  const std::array<uint8_t, 4> key_frame_body{0x10U, 0x00U, 0xAAU, 0x55U};
  detail::AppendAv1Obu(key_unit, static_cast<uint8_t>(Av1ObuType::kFrame), key_frame_body);

  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kAv1, key_unit));
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kAv1, key_unit));
  EXPECT_EQ(ParseVideoFullRange(common::VideoCodecType::kAv1, key_unit), 0);

  Av1BitstreamInfo key_info{};
  ASSERT_TRUE(ParseAv1BitstreamInfo(key_unit, &key_info));
  EXPECT_EQ(key_info.obu_count, 3U);
  EXPECT_TRUE(key_info.has_sequence_header);
  EXPECT_TRUE(key_info.has_frame_header);
  EXPECT_TRUE(key_info.is_keyframe);
  EXPECT_TRUE(key_info.is_strict_keyframe);
  EXPECT_FALSE(key_info.is_inter_frame);
  EXPECT_EQ(key_info.frame_type, 0U);
  EXPECT_TRUE(key_info.seq_header.IsHdr10PqBt2020());
  EXPECT_EQ(key_info.seq_header.seq_profile, 0U);
  EXPECT_EQ(key_info.seq_header.bit_depth, 10U);
  EXPECT_EQ(key_info.seq_header.max_frame_width, 3840U);
  EXPECT_EQ(key_info.seq_header.max_frame_height, 2160U);
  EXPECT_EQ(key_info.seq_header.color_primaries, 9);
  EXPECT_EQ(key_info.seq_header.transfer_characteristics, 16);
  EXPECT_EQ(key_info.seq_header.matrix_coefficients, 9);
  EXPECT_EQ(key_info.seq_header.color_range, 0);

  // 2. Inter-frame with separate OBU_FRAME_HEADER (type=3, INTER_FRAME=0x30) + OBU_TILE_GROUP (4).
  std::vector<std::byte> inter_unit;
  detail::AppendAv1Obu(inter_unit, static_cast<uint8_t>(Av1ObuType::kTemporalDelimiter), {});
  const std::array<uint8_t, 3> inter_hdr{0x30U, 0x01U, 0x02U};
  const std::array<uint8_t, 4> tile_grp{0xDEU, 0xADU, 0xBEU, 0xEFU};
  detail::AppendAv1Obu(inter_unit, static_cast<uint8_t>(Av1ObuType::kFrameHeader), inter_hdr);
  detail::AppendAv1Obu(inter_unit, static_cast<uint8_t>(Av1ObuType::kTileGroup), tile_grp);

  EXPECT_FALSE(IsKeyFrame(common::VideoCodecType::kAv1, inter_unit));
  EXPECT_FALSE(IsClosedRandomAccessPoint(common::VideoCodecType::kAv1, inter_unit));

  Av1BitstreamInfo inter_info{};
  ASSERT_TRUE(ParseAv1BitstreamInfo(inter_unit, &inter_info));
  EXPECT_FALSE(inter_info.has_sequence_header);
  EXPECT_TRUE(inter_info.has_frame_header);
  EXPECT_FALSE(inter_info.is_keyframe);
  EXPECT_FALSE(inter_info.is_strict_keyframe);
  EXPECT_TRUE(inter_info.is_inter_frame);
  EXPECT_EQ(inter_info.frame_type, 1U);

  // 3. SDR 8-bit BT.709 Full-Range sequence header + INTRA_ONLY (0x40) is NOT a closed RAP!
  const auto seq_sdr = build_normal_av1_seq(1920U, 1080U, false, true, VideoColorSpace::kSdrBt709);
  std::vector<std::byte> intra_only_unit;
  detail::AppendAv1Obu(intra_only_unit, static_cast<uint8_t>(Av1ObuType::kSequenceHeader), seq_sdr);
  const std::array<uint8_t, 2> intra_only_body{0x40U, 0x00U};
  detail::AppendAv1Obu(intra_only_unit, static_cast<uint8_t>(Av1ObuType::kFrame), intra_only_body);

  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kAv1, intra_only_unit));
  EXPECT_FALSE(IsClosedRandomAccessPoint(common::VideoCodecType::kAv1, intra_only_unit));
  Av1SequenceHeaderInfo sdr_seq_info{};
  ASSERT_TRUE(ParseAv1SequenceHeader(intra_only_unit, &sdr_seq_info));
  EXPECT_FALSE(sdr_seq_info.IsHdr10PqBt2020());
  EXPECT_EQ(sdr_seq_info.bit_depth, 8U);
  EXPECT_EQ(sdr_seq_info.color_primaries, 1);
  EXPECT_EQ(sdr_seq_info.transfer_characteristics, 1);
  EXPECT_EQ(sdr_seq_info.matrix_coefficients, 1);
  EXPECT_EQ(sdr_seq_info.color_range, 1);

  // 4. Forbidden OBU header bit (0x80) must stop cleanly and return false.
  const std::array<std::byte, 4> bad_obu{std::byte{0x8A}, std::byte{0x01}, std::byte{0x00},
                                         std::byte{0x00}};
  Av1BitstreamInfo bad_info{};
  EXPECT_FALSE(ParseAv1BitstreamInfo(bad_obu, &bad_info));
}

TEST(BitstreamParserAv1Test, BuildHevcSpsNalEncodesMainAndMain10Hdr10PqBt2020Vui) {
  // 1. 8-bit Main SDR BT.709 Full-Range.
  const auto sps_main =
      detail::BuildHevcSpsNal(1920U, 1080U, false, true, VideoColorSpace::kSdrBt709);
  H265SpsInfo main_info{};
  ASSERT_TRUE(ParseH265SpsInfo(sps_main, &main_info));
  EXPECT_EQ(main_info.general_profile_idc, 1U);
  EXPECT_EQ(main_info.bit_depth_luma, 8U);
  EXPECT_EQ(main_info.bit_depth_chroma, 8U);
  EXPECT_FALSE(main_info.IsMain10());
  EXPECT_FALSE(main_info.IsHdr10PqBt2020());
  EXPECT_EQ(main_info.video_full_range_flag, 1);
  EXPECT_EQ(main_info.colour_primaries, 1);
  EXPECT_EQ(main_info.transfer_characteristics, 1);
  EXPECT_EQ(main_info.matrix_coeffs, 1);

  // 2. 10-bit Main10 HDR10 BT.2020 PQ (both limited and full range).
  for (const bool full_range : {false, true}) {
    const auto vps_sps_pps = detail::BuildHevcVpsSpsPps(3840U, 2160U, true, full_range,
                                                        VideoColorSpace::kHdr10PqBt2020);
    H265SpsInfo hdr_info{};
    ASSERT_TRUE(ParseH265SpsInfo(vps_sps_pps, &hdr_info));
    EXPECT_TRUE(hdr_info.IsMain10());
    EXPECT_TRUE(hdr_info.IsHdr10PqBt2020());
    EXPECT_EQ(hdr_info.general_profile_idc, 2U);
    EXPECT_EQ(hdr_info.bit_depth_luma, 10U);
    EXPECT_EQ(hdr_info.bit_depth_chroma, 10U);
    EXPECT_EQ(hdr_info.pic_width_in_luma_samples, 3840U);
    EXPECT_EQ(hdr_info.pic_height_in_luma_samples, 2160U);
    EXPECT_EQ(hdr_info.video_full_range_flag, full_range ? 1 : 0);
    EXPECT_EQ(hdr_info.colour_primaries, 9);
    EXPECT_EQ(hdr_info.transfer_characteristics, 16);
    EXPECT_EQ(hdr_info.matrix_coeffs, 9);
  }

  // 3. In-place RewriteHevcSpsVui preserves VPS/PPS/IDR NALUs while updating SPS VUI colorimetry.
  auto sdr_au = detail::BuildHevcVpsSpsPps(1280U, 720U, true, true, VideoColorSpace::kSdrBt709);
  const std::array<std::byte, 8> dummy_idr{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                           std::byte{0x01}, std::byte{0x26}, std::byte{0x01},
                                           std::byte{0xAF}, std::byte{0x55}};
  sdr_au.insert(sdr_au.end(), dummy_idr.begin(), dummy_idr.end());

  const ColorVuiParams hdr_vui = ComputeColorVuiParams(VideoColorSpace::kHdr10PqBt2020, false);
  const auto patched_hdr =
      RewriteHevcSpsVui(sdr_au, hdr_vui.color_primaries, hdr_vui.transfer_characteristics,
                        hdr_vui.matrix_coefficients, hdr_vui.video_full_range_flag);
  ASSERT_FALSE(patched_hdr.empty());
  EXPECT_TRUE(IsKeyFrame(common::VideoCodecType::kH265, patched_hdr));
  EXPECT_TRUE(IsClosedRandomAccessPoint(common::VideoCodecType::kH265, patched_hdr));
  ASSERT_GE(patched_hdr.size(), dummy_idr.size());
  EXPECT_TRUE(std::equal(dummy_idr.begin(), dummy_idr.end(),
                         patched_hdr.end() - static_cast<ptrdiff_t>(dummy_idr.size())));

  H265SpsInfo patched_info{};
  ASSERT_TRUE(ParseH265SpsInfo(patched_hdr, &patched_info));
  EXPECT_TRUE(patched_info.IsMain10());
  EXPECT_TRUE(patched_info.IsHdr10PqBt2020());
  EXPECT_EQ(patched_info.pic_width_in_luma_samples, 1280U);
  EXPECT_EQ(patched_info.pic_height_in_luma_samples, 720U);
  EXPECT_EQ(patched_info.video_full_range_flag, 0);
  EXPECT_EQ(patched_info.colour_primaries, 9);
  EXPECT_EQ(patched_info.transfer_characteristics, 16);
  EXPECT_EQ(patched_info.matrix_coeffs, 9);
}

TEST(LiveHdr10HevcEncodeAndFfprobeVuiTest, EncodesAbgr2101010AndRgba16FWithRealFfprobeBt2020Pq) {
  if (kSanitizerBuild) {
    GTEST_SKIP() << "Skipping live GPU + ffprobe/ffmpeg HDR10 test under sanitizer";
  }
  if (::access("/usr/bin/ffprobe", X_OK) != 0 || ::access("/usr/bin/ffmpeg", X_OK) != 0) {
    GTEST_SKIP() << "/usr/bin/ffprobe or /usr/bin/ffmpeg not installed";
  }

  const auto caps = ProbeSystemEncoders();
  std::vector<const GpuEncoderCapability*> hw10_list;
  for (const auto& c : caps) {
    if ((c.backend == EncoderBackendType::kNvenc || c.backend == EncoderBackendType::kVaapi) &&
        c.supports_hevc_10bit) {
      hw10_list.push_back(&c);
    }
  }
  if (hw10_list.empty()) {
    GTEST_SKIP() << "No hardware HEVC 10-bit (NVENC/VA-API) encoder present";
  }

  constexpr uint32_t kW = 512U;
  constexpr uint32_t kH = 256U;

  // Build 10-bit PQ-encoded ABGR2101010 test frame: left half neutral ~1000-nit PQ gray (769),
  // right half bright HDR highlight (920, 600, 300).
  std::vector<uint8_t> abgr_buf(static_cast<size_t>(kW) * kH * 4U, 0U);
  for (uint32_t y = 0U; y < kH; ++y) {
    uint8_t* row = abgr_buf.data() + static_cast<size_t>(y) * kW * 4U;
    for (uint32_t x = 0U; x < kW; ++x) {
      const uint32_t px =
          (x < kW / 2U) ? PackAbgr2101010(769U, 769U, 769U) : PackAbgr2101010(920U, 600U, 300U);
      std::memcpy(row + static_cast<size_t>(x) * 4U, &px, sizeof(px));
    }
  }

  // Build linear scRGB RGBA16F test frame: left half 1,000-nit neutral gray (12.5 * 80 nits),
  // right half 400-nit warm amber (5.0, 2.5, 0.5).
  std::vector<uint8_t> rgba16f_buf(static_cast<size_t>(kW) * kH * 8U, 0U);
  const uint16_t h12_5 = FloatToHalf(12.5F);
  const uint16_t h5_0 = FloatToHalf(5.0F);
  const uint16_t h2_5 = FloatToHalf(2.5F);
  const uint16_t h0_5 = FloatToHalf(0.5F);
  const uint16_t h1_0 = FloatToHalf(1.0F);
  for (uint32_t y = 0U; y < kH; ++y) {
    uint8_t* row = rgba16f_buf.data() + static_cast<size_t>(y) * kW * 8U;
    for (uint32_t x = 0U; x < kW; ++x) {
      const std::array<uint16_t, 4> px =
          (x < kW / 2U) ? std::array<uint16_t, 4>{h12_5, h12_5, h12_5, h1_0}
                        : std::array<uint16_t, 4>{h5_0, h2_5, h0_5, h1_0};
      std::memcpy(row + static_cast<size_t>(x) * 8U, px.data(), sizeof(px));
    }
  }

  for (const GpuEncoderCapability* hw10 : hw10_list) {
    SCOPED_TRACE(std::string(ToString(hw10->backend)) + " (" + hw10->gpu_name + ")");
    for (const bool full_range : {false, true}) {
      std::unique_ptr<IVideoEncoder> enc = (hw10->backend == EncoderBackendType::kNvenc)
                                               ? CreateNvencEncoder()
                                               : CreateVaapiEncoder();
      VideoEncoderParams params{};
      params.codec = common::VideoCodecType::kH265;
      params.bit_depth = common::VideoBitDepth::k10Bit;
      params.color_space = VideoColorSpace::kHdr10PqBt2020;
      params.full_range = full_range;
      params.hdr_metadata = HdrMasteringMetadata{1000U, 400U, 1000U, 50U};
      params.width = kW;
      params.height = kH;
      params.fps = 60U;
      params.target_kbps = 25000U;
      params.render_node = hw10->render_node;
      ASSERT_TRUE(enc->Initialize(params).ok())
          << "HDR10 HEVC Main10 init failed on " << hw10->gpu_name;

      // 1. Submit kCpuAbgr2101010 keyframe.
      RawVideoSurface abgr_surf{};
      abgr_surf.storage = RawVideoSurface::Storage::kCpuAbgr2101010;
      abgr_surf.plane_data[0] = abgr_buf.data();
      abgr_surf.stride[0] = kW * 4U;
      abgr_surf.width = kW;
      abgr_surf.height = kH;
      abgr_surf.frame_index = 0U;

      auto f_abgr = enc->Encode(abgr_surf, true);
      ASSERT_TRUE(f_abgr.has_value());
      EXPECT_TRUE(f_abgr->is_closed_rap);
      EXPECT_EQ(f_abgr->full_range_flag, full_range ? 1 : 0);

      H265SpsInfo sps{};
      ASSERT_TRUE(ParseH265SpsInfo(f_abgr->bitstream, &sps));
      EXPECT_TRUE(sps.IsMain10());
      EXPECT_TRUE(sps.IsHdr10PqBt2020());

      FfprobeStreamVui probe{};
      ASSERT_TRUE(
          ProbeStreamVuiWithFfprobe(common::VideoCodecType::kH265, f_abgr->bitstream, &probe));
      EXPECT_EQ(probe.pix_fmt, "yuv420p10le");
      EXPECT_EQ(probe.color_primaries, "bt2020");
      EXPECT_EQ(probe.color_transfer, "smpte2084");
      EXPECT_EQ(probe.color_space, "bt2020nc");
      EXPECT_EQ(probe.color_range, full_range ? "pc" : "tv");

      // Real ffmpeg 10-bit pixel decode check on neutral gray band (x = kW / 4, y = kH / 2).
      std::vector<uint16_t> dec_y;
      std::vector<uint16_t> dec_u;
      std::vector<uint16_t> dec_v;
      ASSERT_TRUE(DecodeFirstFrameYuv420P10WithFfmpeg(f_abgr->bitstream, kW, kH, &dec_y, &dec_u,
                                                      &dec_v));
      const int32_t sample_y = dec_y[static_cast<size_t>(kH / 2U) * kW + (kW / 4U)];
      const int32_t sample_u = dec_u[static_cast<size_t>(kH / 4U) * (kW / 2U) + (kW / 8U)];
      const int32_t sample_v = dec_v[static_cast<size_t>(kH / 4U) * (kW / 2U) + (kW / 8U)];
      EXPECT_NEAR(sample_y, full_range ? 769 : 723, 8);
      EXPECT_NEAR(sample_u, 512, 4);
      EXPECT_NEAR(sample_v, 512, 4);

      // 2. Submit kCpuRgba16F HDR10 scRGB keyframe on the same encoder session.
      RawVideoSurface f16_surf{};
      f16_surf.storage = RawVideoSurface::Storage::kCpuRgba16F;
      f16_surf.plane_data[0] = rgba16f_buf.data();
      f16_surf.stride[0] = kW * 8U;
      f16_surf.width = kW;
      f16_surf.height = kH;
      f16_surf.frame_index = 1U;

      auto f_f16 = enc->Encode(f16_surf, true);
      ASSERT_TRUE(f_f16.has_value());
      EXPECT_TRUE(f_f16->is_closed_rap);

      FfprobeStreamVui probe_f16{};
      ASSERT_TRUE(
          ProbeStreamVuiWithFfprobe(common::VideoCodecType::kH265, f_f16->bitstream, &probe_f16));
      EXPECT_EQ(probe_f16.pix_fmt, "yuv420p10le");
      EXPECT_EQ(probe_f16.color_primaries, "bt2020");
      EXPECT_EQ(probe_f16.color_transfer, "smpte2084");
      EXPECT_EQ(probe_f16.color_space, "bt2020nc");

      ASSERT_TRUE(
          DecodeFirstFrameYuv420P10WithFfmpeg(f_f16->bitstream, kW, kH, &dec_y, &dec_u, &dec_v));
      const int32_t f16_y = dec_y[static_cast<size_t>(kH / 2U) * kW + (kW / 4U)];
      const int32_t f16_u = dec_u[static_cast<size_t>(kH / 4U) * (kW / 2U) + (kW / 8U)];
      const int32_t f16_v = dec_v[static_cast<size_t>(kH / 4U) * (kW / 2U) + (kW / 8U)];
      EXPECT_NEAR(f16_y, full_range ? 769 : 723, 8);
      EXPECT_NEAR(f16_u, 512, 4);
      EXPECT_NEAR(f16_v, 512, 4);

      // 3. Undersized RGBA16F stride must be rejected cleanly with kInvalidParam.
      RawVideoSurface bad_f16 = f16_surf;
      bad_f16.stride[0] = kW * 4U;  // Needs >= kW * 8 bytes!
      EXPECT_FALSE(enc->Encode(bad_f16, false).has_value());
    }

    // 4. Verify 8-bit encoder cleanly rejects 10-bit HDR inputs (zero silent truncation).
    {
      std::unique_ptr<IVideoEncoder> enc8 = (hw10->backend == EncoderBackendType::kNvenc)
                                                ? CreateNvencEncoder()
                                                : CreateVaapiEncoder();
      VideoEncoderParams p8{};
      p8.codec = common::VideoCodecType::kH265;
      p8.bit_depth = common::VideoBitDepth::k8Bit;
      p8.width = kW;
      p8.height = kH;
      p8.fps = 60U;
      p8.target_kbps = 10000U;
      p8.render_node = hw10->render_node;
      if (enc8->Initialize(p8).ok()) {
        RawVideoSurface hdr_in{};
        hdr_in.storage = RawVideoSurface::Storage::kCpuAbgr2101010;
        hdr_in.plane_data[0] = abgr_buf.data();
        hdr_in.stride[0] = kW * 4U;
        hdr_in.width = kW;
        hdr_in.height = kH;
        EXPECT_FALSE(enc8->Encode(hdr_in, true).has_value());
        hdr_in.storage = RawVideoSurface::Storage::kCpuRgba16F;
        hdr_in.plane_data[0] = rgba16f_buf.data();
        hdr_in.stride[0] = kW * 8U;
        EXPECT_FALSE(enc8->Encode(hdr_in, true).has_value());
      }
    }

    // 5. Verify AV1 behavior: NVENC cleanly returns kNotSupported on pre-Ada GPUs (RTX 3060) or
    // encodes real AV1 OBU keyframes on Ada/Blackwell; VA-API cleanly guards AV1 as kNotSupported.
    if (hw10->backend == EncoderBackendType::kNvenc) {
      auto nv_av1 = CreateNvencEncoder();
      VideoEncoderParams av1_p{};
      av1_p.codec = common::VideoCodecType::kAv1;
      av1_p.bit_depth = common::VideoBitDepth::k10Bit;
      av1_p.color_space = VideoColorSpace::kHdr10PqBt2020;
      av1_p.full_range = false;
      av1_p.width = kW;
      av1_p.height = kH;
      av1_p.fps = 60U;
      av1_p.target_kbps = 25000U;
      av1_p.render_node = hw10->render_node;
      const common::Result init_res = nv_av1->Initialize(av1_p);
      if (!hw10->supports_av1) {
        EXPECT_EQ(init_res, common::errors::engine::kNotSupported);
      } else {
        ASSERT_TRUE(init_res.ok());
        RawVideoSurface abgr_surf{};
        abgr_surf.storage = RawVideoSurface::Storage::kCpuAbgr2101010;
        abgr_surf.plane_data[0] = abgr_buf.data();
        abgr_surf.stride[0] = kW * 4U;
        abgr_surf.width = kW;
        abgr_surf.height = kH;
        auto f_av1 = nv_av1->Encode(abgr_surf, true);
        ASSERT_TRUE(f_av1.has_value());
        EXPECT_TRUE(f_av1->is_closed_rap);
        Av1BitstreamInfo av1_info{};
        ASSERT_TRUE(ParseAv1BitstreamInfo(f_av1->bitstream, &av1_info));
        EXPECT_TRUE(av1_info.has_sequence_header);
        EXPECT_TRUE(av1_info.is_strict_keyframe);
        EXPECT_TRUE(av1_info.seq_header.IsHdr10PqBt2020());
      }
    } else if (hw10->backend == EncoderBackendType::kVaapi) {
      auto va_av1 = CreateVaapiEncoder();
      VideoEncoderParams av1_p{};
      av1_p.codec = common::VideoCodecType::kAv1;
      av1_p.bit_depth = common::VideoBitDepth::k8Bit;
      av1_p.width = kW;
      av1_p.height = kH;
      av1_p.fps = 60U;
      av1_p.target_kbps = 25000U;
      av1_p.render_node = hw10->render_node;
      EXPECT_EQ(va_av1->Initialize(av1_p), common::errors::engine::kNotSupported);
    }
  }
}

TEST(HdrColorConvertTest, AdversarialBoundsOddStridesNanInfAndSubnormalHalfs) {
  // 1. Null pointers, zero dimensions, huge overflowing dimensions, and undersized strides must
  //    return cleanly without touching any output sentinel bytes.
  std::vector<uint8_t> src(64U, 0x7FU);
  std::vector<uint8_t> y_out(64U, 0xCCU);
  std::vector<uint8_t> uv_out(64U, 0x33U);
  const std::vector<uint8_t> y_sentinel = y_out;
  const std::vector<uint8_t> uv_sentinel = uv_out;

  ConvertAbgr2101010ToP010(nullptr, 4U, 4U, 16U, y_out.data(), 8U, uv_out.data(), 8U, true, true);
  ConvertAbgr2101010ToP010(src.data(), 0U, 4U, 16U, y_out.data(), 8U, uv_out.data(), 8U, true,
                           true);
  ConvertAbgr2101010ToP010(src.data(), 4U, 0U, 16U, y_out.data(), 8U, uv_out.data(), 8U, true,
                           true);
  ConvertAbgr2101010ToP010(src.data(), 65536U, 4U, 16U, y_out.data(), 8U, uv_out.data(), 8U, true,
                           true);
  ConvertAbgr2101010ToP010(src.data(), 4U, 4U, 12U, y_out.data(), 8U, uv_out.data(), 8U, true,
                           true);
  ConvertAbgr2101010ToP010(src.data(), 4U, 4U, 16U, y_out.data(), 6U, uv_out.data(), 8U, true,
                           true);
  ConvertAbgr2101010ToP010(src.data(), 4U, 4U, 16U, y_out.data(), 8U, uv_out.data(), 6U, true,
                           true);
  ConvertArgb2101010ToP010(src.data(), 4U, 4U, 12U, y_out.data(), 8U, uv_out.data(), 8U, false,
                           false);
  ConvertBgraToP010Bt2020(src.data(), 4U, 4U, 12U, y_out.data(), 8U, uv_out.data(), 8U, true);
  ConvertRgba16FToP010Hdr10Pq(src.data(), 4U, 4U, 24U, y_out.data(), 8U, uv_out.data(), 8U, true,
                              false, 80.0F);
  ConvertRgba16FToP010Hdr10Pq(src.data(), 40000U, 2U, 320000U, y_out.data(), 80000U, uv_out.data(),
                              80000U, true, false, 80.0F);
  EXPECT_EQ(y_out, y_sentinel);
  EXPECT_EQ(uv_out, uv_sentinel);

  // 2. Odd (1-byte unaligned) y_stride & uv_stride must not trigger UBSan misaligned stores and
  //    must match bit-exact between runtime AVX2 and scalar reference across all formats.
  constexpr uint32_t kW = 19U;
  constexpr uint32_t kH = 5U;
  constexpr uint32_t kSrcStride4 = kW * 4U + 3U;
  constexpr uint32_t kSrcStride8 = kW * 8U + 5U;
  constexpr uint32_t kOddYStride = kW * 2U + 1U;
  constexpr uint32_t kOddUvStride = (kW & ~1U) * 2U + 3U;

  std::vector<uint8_t> abgr_unaligned(static_cast<size_t>(kSrcStride4) * kH + 1U, 0x5AU);
  for (uint32_t y = 0U; y < kH; ++y) {
    uint8_t* row = abgr_unaligned.data() + 1U + static_cast<size_t>(y) * kSrcStride4;
    for (uint32_t x = 0U; x < kW; ++x) {
      const uint32_t px = PackAbgr2101010((x * 53U + y * 97U) & 0x3FFU,
                                          (x * 131U + y * 29U) & 0x3FFU,
                                          (x * 71U + y * 173U) & 0x3FFU);
      std::memcpy(row + static_cast<size_t>(x) * 4U, &px, sizeof(px));
    }
  }
  std::vector<uint8_t> y_fast(static_cast<size_t>(kOddYStride) * kH + 1U, 0xA5U);
  std::vector<uint8_t> uv_fast(static_cast<size_t>(kOddUvStride) * (kH / 2U) + 1U, 0x5AU);
  std::vector<uint8_t> y_ref = y_fast;
  std::vector<uint8_t> uv_ref = uv_fast;

  ConvertAbgr2101010ToP010(abgr_unaligned.data() + 1U, kW, kH, kSrcStride4, y_fast.data() + 1U,
                           kOddYStride, uv_fast.data() + 1U, kOddUvStride, true, true);
  ConvertAbgr2101010ToP010Scalar(abgr_unaligned.data() + 1U, kW, kH, kSrcStride4, y_ref.data() + 1U,
                                 kOddYStride, uv_ref.data() + 1U, kOddUvStride, true, true);
  EXPECT_EQ(y_fast, y_ref);
  EXPECT_EQ(uv_fast, uv_ref);

  // 3. Adversarial IEEE-754 binary16 pixels (NaN, sNaN, +Inf, -Inf, -0.0, +/-subnormals, max half)
  //    and adversarial reference_white_nits values (0, negative, NaN, +Inf, 1e38F).
  const std::array<uint16_t, 12> kEdgeHalfs = {
      0x0000U,  // +0.0
      0x8000U,  // -0.0
      0x0001U,  // smallest +subnormal
      0x8001U,  // smallest -subnormal
      0x03FFU,  // largest +subnormal
      0x3C00U,  // +1.0
      0xBC00U,  // -1.0
      0x7BFFU,  // max finite +65504.0
      0x7C00U,  // +Inf
      0xFC00U,  // -Inf
      0x7E00U,  // qNaN
      0x7D01U,  // sNaN
  };
  std::vector<uint8_t> f16_buf(static_cast<size_t>(kSrcStride8) * kH + 1U, 0x00U);
  for (uint32_t y = 0U; y < kH; ++y) {
    uint8_t* row = f16_buf.data() + 1U + static_cast<size_t>(y) * kSrcStride8;
    for (uint32_t x = 0U; x < kW; ++x) {
      const size_t base = static_cast<size_t>(y * kW + x);
      const std::array<uint16_t, 4> px = {
          kEdgeHalfs[base % kEdgeHalfs.size()],
          kEdgeHalfs[(base + 3U) % kEdgeHalfs.size()],
          kEdgeHalfs[(base + 7U) % kEdgeHalfs.size()],
          0x3C00U,
      };
      std::memcpy(row + static_cast<size_t>(x) * 8U, px.data(), sizeof(px));
    }
  }
  const std::array<float, 6> kAdversarialWhites = {
      0.0F,
      -80.0F,
      std::numeric_limits<float>::quiet_NaN(),
      std::numeric_limits<float>::infinity(),
      1.0e38F,
      80.0F,
  };
  for (const float white : kAdversarialWhites) {
    for (const bool src_bt2020 : {false, true}) {
      std::fill(y_fast.begin(), y_fast.end(), 0xA5U);
      std::fill(uv_fast.begin(), uv_fast.end(), 0x5AU);
      y_ref = y_fast;
      uv_ref = uv_fast;
      ConvertRgba16FToP010Hdr10Pq(f16_buf.data() + 1U, kW, kH, kSrcStride8, y_fast.data() + 1U,
                                  kOddYStride, uv_fast.data() + 1U, kOddUvStride, false, src_bt2020,
                                  white);
      ConvertRgba16FToP010Hdr10PqScalar(f16_buf.data() + 1U, kW, kH, kSrcStride8, y_ref.data() + 1U,
                                        kOddYStride, uv_ref.data() + 1U, kOddUvStride, false,
                                        src_bt2020, white);
      ASSERT_EQ(y_fast, y_ref) << "white=" << white << " bt2020=" << src_bt2020;
      ASSERT_EQ(uv_fast, uv_ref) << "white=" << white << " bt2020=" << src_bt2020;
    }
  }
}

TEST(BitstreamParserAv1Test, AdversarialFuzzAndRewriteHevcSpsVuiFfmpegTraceHeaders) {
  // 1. Truncated HEVC SPS right after bit_depth_chroma_minus8 must return false AND keep
  //    out_info->valid == false (regression guard for partial-write bug).
  const auto valid_sps =
      detail::BuildHevcSpsNal(1920U, 1080U, false, true, VideoColorSpace::kSdrBt709);
  ASSERT_GT(valid_sps.size(), 26U);
  for (size_t cut = 0U; cut < valid_sps.size(); ++cut) {
    H265SpsInfo info{};
    const auto slice = std::span<const std::byte>(valid_sps.data(), cut);
    const bool ok = ParseH265SpsInfo(slice, &info);
    if (!ok) {
      EXPECT_FALSE(info.valid) << "Truncated HEVC SPS at cut=" << cut << " left info.valid=true";
    }
  }

  // 2. Malformed HEVC SPS with chroma_format_idc = 5 (> 3) must be rejected.
  {
    detail::BitWriter bad;
    bad.WriteBits(0U, 4U);
    bad.WriteBits(0U, 3U);
    bad.WriteBit(1U);
    detail::WriteHevcProfileTierLevel(bad, 1U, 120U);
    bad.WriteUe(0U);   // sps_seq_parameter_set_id
    bad.WriteUe(5U);   // invalid chroma_format_idc
    bad.WriteUe(64U);  // width
    bad.WriteUe(64U);  // height
    bad.WriteRbspTrailingBits();
    std::vector<std::byte> bad_nal;
    const std::array<uint8_t, 2> sps_hdr{static_cast<uint8_t>(33U << 1U), 0x01U};
    detail::AppendAnnexBNal(bad_nal, sps_hdr, bad.Bytes());
    H265SpsInfo info{};
    EXPECT_FALSE(ParseH265SpsInfo(bad_nal, &info));
    EXPECT_FALSE(info.valid);
    EXPECT_TRUE(RewriteHevcSpsVui(bad_nal, 1U, 1U, 1U, true).empty());
  }

  // 3. Malformed AV1 OBUs: LEB128 > UINT32_MAX, invalid seq_profile=5, and deterministic fuzz.
  {
    // OBU_SEQUENCE_HEADER (type=1, has_size=1) with 5-byte LEB128 encoding 0x1'0000'0000 (> u32).
    const std::array<std::byte, 7> huge_leb{std::byte{0x0A}, std::byte{0x80}, std::byte{0x80},
                                            std::byte{0x80}, std::byte{0x80}, std::byte{0x10},
                                            std::byte{0x00}};
    Av1BitstreamInfo info{};
    EXPECT_FALSE(ParseAv1BitstreamInfo(huge_leb, &info));
    EXPECT_FALSE(info.has_sequence_header);

    // Invalid seq_profile = 5 (> 2) inside OBU_SEQUENCE_HEADER.
    std::vector<std::byte> bad_prof;
    const std::array<uint8_t, 8> bad_seq_payload{0xA0U, 0x00U, 0x00U, 0x00U,
                                                 0x00U, 0x00U, 0x00U, 0x00U};
    detail::AppendAv1Obu(bad_prof, static_cast<uint8_t>(Av1ObuType::kSequenceHeader),
                         bad_seq_payload);
    Av1SequenceHeaderInfo seq_info{};
    EXPECT_FALSE(ParseAv1SequenceHeader(bad_prof, &seq_info));
    EXPECT_FALSE(seq_info.valid);

    // Deterministic PRNG fuzz across H.264 / H.265 / AV1 parsers + RewriteHevcSpsVui.
    uint32_t rng = 0xC0FFEE11U;
    std::vector<std::byte> fuzz(128U);
    for (int iter = 0; iter < 64; ++iter) {
      const size_t len = static_cast<size_t>(iter % 96 + 1);
      fuzz.resize(len);
      for (size_t i = 0U; i < len; ++i) {
        rng = rng * 1664525U + 1013904223U;
        fuzz[i] = static_cast<std::byte>((rng >> 24U) & 0xFFU);
      }
      if (len >= 6U && (iter % 3 == 0)) {
        fuzz[0] = std::byte{0x00};
        fuzz[1] = std::byte{0x00};
        fuzz[2] = std::byte{0x00};
        fuzz[3] = std::byte{0x01};
        fuzz[4] = static_cast<std::byte>(33U << 1U);
        fuzz[5] = std::byte{0x01};
      }
      H265SpsInfo h265_info{};
      (void)ParseH265SpsInfo(fuzz, &h265_info);
      (void)RewriteHevcSpsVui(fuzz, 1U, 1U, 1U, true);
      Av1BitstreamInfo av1_info{};
      (void)ParseAv1BitstreamInfo(fuzz, &av1_info);
      (void)ParseVideoFullRange(common::VideoCodecType::kH264, fuzz);
      (void)ParseVideoFullRange(common::VideoCodecType::kH265, fuzz);
      (void)ParseVideoFullRange(common::VideoCodecType::kAv1, fuzz);
      (void)ConvertLengthPrefixedToAnnexB(fuzz);
    }
  }

  // 4. Real-boundary ITU-T H.265 VUI compliance check using `/usr/bin/ffmpeg -nostdin` +
  //    `-bsf:v trace_headers` + `ffprobe` on a real libx265 HEVC keyframe rewritten by
  //    RewriteHevcSpsVui (both SDR BT.709 Full-Range and HDR10 BT.2020 PQ Limited-Range).
  if (::access("/usr/bin/ffmpeg", X_OK) != 0 || ::access("/usr/bin/ffprobe", X_OK) != 0) {
    GTEST_SKIP() << "/usr/bin/ffmpeg or /usr/bin/ffprobe not available";
  }
  const std::string tag = std::to_string(::getpid()) + "_vui_trace";
  const std::filesystem::path src_hevc =
      std::filesystem::temp_directory_path() / ("openpico_src_" + tag + ".hevc");
  const std::filesystem::path rw_hevc =
      std::filesystem::temp_directory_path() / ("openpico_rw_" + tag + ".hevc");
  const std::filesystem::path err_log =
      std::filesystem::temp_directory_path() / ("openpico_err_" + tag + ".log");
  auto cleanup = [&]() {
    std::error_code ec;
    std::filesystem::remove(src_hevc, ec);
    std::filesystem::remove(rw_hevc, ec);
    std::filesystem::remove(err_log, ec);
  };

  const std::string gen_cmd =
      "/usr/bin/ffmpeg -nostdin -y -v error -f lavfi -i color=c=blue:s=128x128:d=0.04 "
      "-frames:v 1 -pix_fmt yuv420p -c:v libx265 -x265-params log-level=none -f hevc \"" +
      src_hevc.string() + "\" 2>\"" + err_log.string() + "\"";
  const int gen_rc = std::system(gen_cmd.c_str());
  if (gen_rc != 0 || !std::filesystem::exists(src_hevc)) {
    cleanup();
    GTEST_SKIP() << "ffmpeg libx265 unavailable in this environment";
  }

  std::ifstream ifs(src_hevc, std::ios::binary);
  const std::vector<char> raw_chars((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
  ASSERT_FALSE(raw_chars.empty());
  std::vector<std::byte> orig_au(raw_chars.size());
  std::memcpy(orig_au.data(), raw_chars.data(), raw_chars.size());

  struct VuiCase {
    uint8_t cp;
    uint8_t tc;
    uint8_t mc;
    bool full_range;
    const char* expect_primaries;
    const char* expect_transfer;
    const char* expect_space;
    const char* expect_range;
  };
  const std::array<VuiCase, 2> kCases = {{
      {1U, 1U, 1U, true, "bt709", "bt709", "bt709", "pc"},
      {9U, 16U, 9U, false, "bt2020", "smpte2084", "bt2020nc", "tv"},
  }};

  for (const auto& tc : kCases) {
    const auto rewritten = RewriteHevcSpsVui(orig_au, tc.cp, tc.tc, tc.mc, tc.full_range);
    ASSERT_FALSE(rewritten.empty());

    H265SpsInfo parsed{};
    ASSERT_TRUE(ParseH265SpsInfo(rewritten, &parsed));
    EXPECT_EQ(parsed.colour_primaries, tc.cp);
    EXPECT_EQ(parsed.transfer_characteristics, tc.tc);
    EXPECT_EQ(parsed.matrix_coeffs, tc.mc);
    EXPECT_EQ(parsed.video_full_range_flag, tc.full_range ? 1 : 0);

    {
      std::ofstream ofs(rw_hevc, std::ios::binary | std::ios::trunc);
      ASSERT_TRUE(ofs.good());
      ofs.write(reinterpret_cast<const char*>(rewritten.data()),
                static_cast<std::streamsize>(rewritten.size()));
    }

    // 4a. trace_headers MUST parse rewritten SPS VUI with ZERO errors!
    const std::string trace_cmd =
        "/usr/bin/ffmpeg -nostdin -v error -f hevc -i \"" + rw_hevc.string() +
        "\" -c copy -bsf:v trace_headers -f null - 2>\"" + err_log.string() + "\"";
    EXPECT_EQ(std::system(trace_cmd.c_str()), 0);
    {
      std::ifstream efs(err_log);
      const std::string err_text((std::istreambuf_iterator<char>(efs)),
                                 std::istreambuf_iterator<char>());
      EXPECT_TRUE(err_text.empty()) << "ffmpeg trace_headers reported errors: " << err_text;
    }

    // 4b. Full software HEVC decode MUST succeed with zero errors.
    const std::string dec_cmd = "/usr/bin/ffmpeg -nostdin -v error -f hevc -i \"" +
                                rw_hevc.string() + "\" -frames:v 1 -f null - 2>\"" +
                                err_log.string() + "\"";
    EXPECT_EQ(std::system(dec_cmd.c_str()), 0);
    {
      std::ifstream efs(err_log);
      const std::string err_text((std::istreambuf_iterator<char>(efs)),
                                 std::istreambuf_iterator<char>());
      EXPECT_TRUE(err_text.empty()) << "ffmpeg HEVC decode reported errors: " << err_text;
    }

    // 4c. ffprobe MUST read back the exact rewritten ITU-T H.273 VUI fields.
    FfprobeStreamVui probe{};
    ASSERT_TRUE(ProbeStreamVuiWithFfprobe(common::VideoCodecType::kH265, rewritten, &probe));
    EXPECT_EQ(probe.color_primaries, tc.expect_primaries);
    EXPECT_EQ(probe.color_transfer, tc.expect_transfer);
    EXPECT_EQ(probe.color_space, tc.expect_space);
    EXPECT_EQ(probe.color_range, tc.expect_range);
  }
  cleanup();
}

}  // namespace
}  // namespace openpico::media::video
