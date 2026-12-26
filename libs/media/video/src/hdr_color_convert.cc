#include "openpico/media/video/hdr_color_convert.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
#include <immintrin.h>
#endif

namespace openpico::media::video {

namespace {

// 14-bit fixed-point RGB10 (0..1023) -> YCbCr10 coefficients.
// Y sums to 16384 (full) or 14030 (limited, 876/1023*16384); Cb/Cr sum to exactly 0 (zero tint).
struct Yuv10Coeffs {
  int32_t yr;
  int32_t yg;
  int32_t yb;
  int32_t y_bias;
  int32_t y_min;
  int32_t y_max;
  int32_t ur;
  int32_t ug;
  int32_t ub;
  int32_t vr;
  int32_t vg;
  int32_t vb;
  int32_t c_bias;
  int32_t c_min;
  int32_t c_max;
};

constexpr int32_t kRound14 = 8192;
constexpr int32_t kLimitedYOffset14 = 64 << 14;
constexpr int32_t kChromaCenter14 = 512 << 14;

constexpr Yuv10Coeffs SelectYuv10Coeffs(bool full_range, bool bt2020) noexcept {
  if (bt2020) {
    if (full_range) {
      return {4304, 11108, 972,  kRound14, 0,   1023, -2288, -5904, 8192,
              8192, -7533, -659, kRound14 + kChromaCenter14, 0, 1023};
    }
    return {3686, 9512,  832,  kRound14 + kLimitedYOffset14, 64, 940, -2004, -5171, 7175,
            7175, -6598, -577, kRound14 + kChromaCenter14,   64, 960};
  }
  if (full_range) {
    return {3483, 11718, 1183, kRound14, 0,   1023, -1877, -6315, 8192,
            8192, -7441, -751, kRound14 + kChromaCenter14, 0, 1023};
  }
  return {2983, 10034, 1013, kRound14 + kLimitedYOffset14, 64, 940, -1644, -5531, 7175,
          7175, -6517, -658, kRound14 + kChromaCenter14,   64, 960};
}

inline uint16_t ComputeY10P010(int32_t r, int32_t g, int32_t b, const Yuv10Coeffs& c) noexcept {
  const int32_t y10 = std::clamp((c.yr * r + c.yg * g + c.yb * b + c.y_bias) >> 14,
                                 c.y_min, c.y_max);
  return static_cast<uint16_t>(static_cast<uint32_t>(y10) << 6U);
}

inline void ComputeUv10P010(int32_t r, int32_t g, int32_t b, const Yuv10Coeffs& c, uint16_t* u_out,
                            uint16_t* v_out) noexcept {
  const int32_t u10 = std::clamp((c.ur * r + c.ug * g + c.ub * b + c.c_bias) >> 14,
                                 c.c_min, c.c_max);
  const int32_t v10 = std::clamp((c.vr * r + c.vg * g + c.vb * b + c.c_bias) >> 14,
                                 c.c_min, c.c_max);
  *u_out = static_cast<uint16_t>(static_cast<uint32_t>(u10) << 6U);
  *v_out = static_cast<uint16_t>(static_cast<uint32_t>(v10) << 6U);
}

template <bool kArgbOrder>
inline void UnpackRgb10Pixel(uint32_t px, int32_t* r, int32_t* g, int32_t* b) noexcept {
  if constexpr (kArgbOrder) {
    *b = static_cast<int32_t>(px & 0x3FFU);
    *g = static_cast<int32_t>((px >> 10U) & 0x3FFU);
    *r = static_cast<int32_t>((px >> 20U) & 0x3FFU);
  } else {
    *r = static_cast<int32_t>(px & 0x3FFU);
    *g = static_cast<int32_t>((px >> 10U) & 0x3FFU);
    *b = static_cast<int32_t>((px >> 20U) & 0x3FFU);
  }
}

inline void UnpackBgraToRgb10(const uint8_t* p, int32_t* r, int32_t* g, int32_t* b) noexcept {
  const uint32_t b8 = p[0];
  const uint32_t g8 = p[1];
  const uint32_t r8 = p[2];
  *b = static_cast<int32_t>((b8 << 2U) | (b8 >> 6U));
  *g = static_cast<int32_t>((g8 << 2U) | (g8 >> 6U));
  *r = static_cast<int32_t>((r8 << 2U) | (r8 >> 6U));
}

inline uint32_t ReadU32Le(const uint8_t* p) noexcept {
  uint32_t v = 0U;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline void StoreU16Le(uint8_t* dst, uint16_t v) noexcept {
  std::memcpy(dst, &v, sizeof(v));
}

constexpr uint32_t kMaxConvertDim = 32768U;

inline bool ValidateP010Params(const uint8_t* src, uint32_t width, uint32_t height,
                               uint32_t src_stride, uint32_t src_bpp, uint8_t* y_dst,
                               uint32_t y_stride, uint8_t* uv_dst, uint32_t uv_stride,
                               uint32_t* out_eff_src_stride) noexcept {
  if (src == nullptr || y_dst == nullptr || uv_dst == nullptr || width == 0U || height == 0U ||
      width > kMaxConvertDim || height > kMaxConvertDim) {
    return false;
  }
  const uint64_t min_src_stride = static_cast<uint64_t>(width) * static_cast<uint64_t>(src_bpp);
  if (src_stride != 0U && static_cast<uint64_t>(src_stride) < min_src_stride) {
    return false;
  }
  const uint64_t min_y_stride = static_cast<uint64_t>(width) * 2ULL;
  if (static_cast<uint64_t>(y_stride) < min_y_stride) {
    return false;
  }
  if (height >= 2U && width >= 2U) {
    const uint64_t min_uv_stride = static_cast<uint64_t>(width & ~1U) * 2ULL;
    if (static_cast<uint64_t>(uv_stride) < min_uv_stride) {
      return false;
    }
  }
  *out_eff_src_stride =
      (src_stride != 0U) ? src_stride : static_cast<uint32_t>(min_src_stride);
  return true;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
inline bool CpuHasAvx2() noexcept {
  static const bool kHasAvx2 = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kHasAvx2;
}

inline bool CpuHasAvx2F16c() noexcept {
  static const bool kHasAvx2F16c = []() noexcept {
    __builtin_cpu_init();
    return (__builtin_cpu_supports("avx2") != 0) && (__builtin_cpu_supports("f16c") != 0);
  }();
  return kHasAvx2F16c;
}
#endif

// Log2-indexed piecewise-linear SMPTE ST 2084 PQ LUT over [2^-32, 1.0].
// 32 octaves * 128 segments/octave = 4096 intervals (4098 entries so lut[idx + 1] is always valid).
constexpr uint32_t kPqLutMinBits = 0x2F800000U;  // 2^-32 in IEEE-754 binary32
constexpr uint32_t kPqLutIntervals = 4096U;
constexpr size_t kPqLutSize = kPqLutIntervals + 2U;

const std::array<float, kPqLutSize>& GetPqSt2084Lut() noexcept {
  static const std::array<float, kPqLutSize> kLut = []() {
    std::array<float, kPqLutSize> tbl{};
    for (uint32_t i = 0U; i <= kPqLutIntervals; ++i) {
      const uint32_t bits = kPqLutMinBits + (i << 16U);
      const float lin = std::bit_cast<float>(bits);
      tbl[i] = LinearToPqSt2084(lin);
    }
    tbl[kPqLutIntervals] = 1.0F;
    tbl[kPqLutIntervals + 1U] = 1.0F;
    return tbl;
  }();
  return kLut;
}

inline float SanitizeFiniteHalfScalar(float x) noexcept {
  if (!(x == x)) return 0.0F;
  if (x < -65504.0F) return -65504.0F;
  if (x > 65504.0F) return 65504.0F;
  return x;
}

inline float Clamp01Scalar(float x) noexcept {
  const float non_neg = (x > 0.0F) ? x : 0.0F;
  return (non_neg < 1.0F) ? non_neg : 1.0F;
}

// Evaluates PQ via exact shared LUT arithmetic (no FMA) for 100% scalar/AVX2 bit-exactness.
inline int32_t EvalPq10BitFromLutScalar(float linear_01, const float* lut) noexcept {
  const uint32_t bits = std::bit_cast<uint32_t>(linear_01);
  if (bits < kPqLutMinBits) return 0;
  const uint32_t delta = bits - kPqLutMinBits;
  const uint32_t idx = delta >> 16U;
  const float frac = static_cast<float>(delta & 0xFFFFU) * (1.0F / 65536.0F);
  const float y0 = lut[idx];
  const float y1 = lut[idx + 1U];
  const float pq = y0 + frac * (y1 - y0);
  const int32_t v10 = static_cast<int32_t>(pq * 1023.0F + 0.5F);
  return std::clamp(v10, 0, 1023);
}

// ITU-R BT.2087 linear BT.709 -> linear BT.2020 primary conversion matrix (exact D65 row sums = 1).
constexpr float kBt709To2020_RR = 0.6274040F;
constexpr float kBt709To2020_RG = 0.3292820F;
constexpr float kBt709To2020_RB = 0.0433140F;
constexpr float kBt709To2020_GR = 0.0690970F;
constexpr float kBt709To2020_GG = 0.9195410F;
constexpr float kBt709To2020_GB = 0.0113620F;
constexpr float kBt709To2020_BR = 0.0163916F;
constexpr float kBt709To2020_BG = 0.0880134F;
constexpr float kBt709To2020_BB = 0.8955950F;

inline void UnpackRgba16FPixelToPq10Scalar(const uint8_t* p, float scale_to_10k,
                                           bool src_is_bt2020, const float* lut, int32_t* r10,
                                           int32_t* g10, int32_t* b10) noexcept {
  uint16_t h[4] = {};
  std::memcpy(h, p, sizeof(h));
  float rf = SanitizeFiniteHalfScalar(HalfToFloat(h[0]));
  float gf = SanitizeFiniteHalfScalar(HalfToFloat(h[1]));
  float bf = SanitizeFiniteHalfScalar(HalfToFloat(h[2]));

  if (!src_is_bt2020) {
    const float r2020 = (kBt709To2020_RR * rf + kBt709To2020_RG * gf) + kBt709To2020_RB * bf;
    const float g2020 = (kBt709To2020_GR * rf + kBt709To2020_GG * gf) + kBt709To2020_GB * bf;
    const float b2020 = (kBt709To2020_BR * rf + kBt709To2020_BG * gf) + kBt709To2020_BB * bf;
    rf = r2020;
    gf = g2020;
    bf = b2020;
  }

  const float rl = Clamp01Scalar(rf * scale_to_10k);
  const float gl = Clamp01Scalar(gf * scale_to_10k);
  const float bl = Clamp01Scalar(bf * scale_to_10k);

  *r10 = EvalPq10BitFromLutScalar(rl, lut);
  *g10 = EvalPq10BitFromLutScalar(gl, lut);
  *b10 = EvalPq10BitFromLutScalar(bl, lut);
}

template <bool kArgbOrder>
void ConvertRgb10PackedToP010ScalarImpl(const uint8_t* src, uint32_t width, uint32_t height,
                                        uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                        uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                        bool bt2020) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 4U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, bt2020);

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_dst + static_cast<size_t>(y + 1U) * y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r00, &g00, &b00);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x + 1U) * 4U), &r01, &g01,
                                   &b01);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x) * 4U), &r10, &g10, &b10);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x + 1U) * 4U), &r11, &g11,
                                   &b11);

      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));

      const int32_t r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int32_t g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int32_t b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010(r_avg, g_avg, b_avg, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r0, &g0, &b0);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x) * 4U), &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }
  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    for (uint32_t x = 0U; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)

// Shared AVX2 8-pixel luma + 4-pair 2x2-box-averaged chroma P010LE emitters.
struct Avx2Yuv10State {
  __m256i yr;
  __m256i yg;
  __m256i yb;
  __m256i y_bias;
  __m256i y_min;
  __m256i y_max;
  __m128i ur;
  __m128i ug;
  __m128i ub;
  __m128i vr;
  __m128i vg;
  __m128i vb;
  __m128i c_bias;
  __m128i c_min;
  __m128i c_max;
  __m128i two;
};

__attribute__((target("avx2"))) inline Avx2Yuv10State MakeAvx2Yuv10State(
    const Yuv10Coeffs& c) noexcept {
  return {
      _mm256_set1_epi32(c.yr),   _mm256_set1_epi32(c.yg),   _mm256_set1_epi32(c.yb),
      _mm256_set1_epi32(c.y_bias), _mm256_set1_epi32(c.y_min), _mm256_set1_epi32(c.y_max),
      _mm_set1_epi32(c.ur),      _mm_set1_epi32(c.ug),      _mm_set1_epi32(c.ub),
      _mm_set1_epi32(c.vr),      _mm_set1_epi32(c.vg),      _mm_set1_epi32(c.vb),
      _mm_set1_epi32(c.c_bias),  _mm_set1_epi32(c.c_min),   _mm_set1_epi32(c.c_max),
      _mm_set1_epi32(2),
  };
}

__attribute__((target("avx2"))) inline void StoreY8P010Avx2(__m256i r, __m256i g, __m256i b,
                                                            const Avx2Yuv10State& st,
                                                            uint8_t* dst_ptr) noexcept {
  const __m256i sum =
      _mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(r, st.yr), _mm256_mullo_epi32(g, st.yg)),
                       _mm256_add_epi32(_mm256_mullo_epi32(b, st.yb), st.y_bias));
  const __m256i y10 =
      _mm256_max_epi32(st.y_min, _mm256_min_epi32(_mm256_srai_epi32(sum, 14), st.y_max));
  const __m256i y_p010 = _mm256_slli_epi32(y10, 6);
  const __m256i packed = _mm256_packus_epi32(y_p010, y_p010);
  const __m128i out = _mm_unpacklo_epi64(_mm256_castsi256_si128(packed),
                                         _mm256_extracti128_si256(packed, 1));
  _mm_storeu_si128(reinterpret_cast<__m128i_u*>(dst_ptr), out);
}

__attribute__((target("avx2"))) inline __m128i BoxAvg2x2Avx2(__m256i row0, __m256i row1,
                                                             __m128i two) noexcept {
  const __m256i vsum = _mm256_add_epi32(row0, row1);
  const __m256i hsum = _mm256_hadd_epi32(vsum, vsum);
  const __m128i pairs = _mm_unpacklo_epi64(_mm256_castsi256_si128(hsum),
                                           _mm256_extracti128_si256(hsum, 1));
  return _mm_srli_epi32(_mm_add_epi32(pairs, two), 2);
}

__attribute__((target("avx2"))) inline void StoreUv4P010Avx2(__m256i r0, __m256i g0, __m256i b0,
                                                             __m256i r1, __m256i g1, __m256i b1,
                                                             const Avx2Yuv10State& st,
                                                             uint8_t* dst_uv_ptr) noexcept {
  const __m128i ra = BoxAvg2x2Avx2(r0, r1, st.two);
  const __m128i ga = BoxAvg2x2Avx2(g0, g1, st.two);
  const __m128i ba = BoxAvg2x2Avx2(b0, b1, st.two);

  const __m128i u_sum =
      _mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(ra, st.ur), _mm_mullo_epi32(ga, st.ug)),
                    _mm_add_epi32(_mm_mullo_epi32(ba, st.ub), st.c_bias));
  const __m128i v_sum =
      _mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(ra, st.vr), _mm_mullo_epi32(ga, st.vg)),
                    _mm_add_epi32(_mm_mullo_epi32(ba, st.vb), st.c_bias));

  const __m128i u10 =
      _mm_max_epi32(st.c_min, _mm_min_epi32(_mm_srai_epi32(u_sum, 14), st.c_max));
  const __m128i v10 =
      _mm_max_epi32(st.c_min, _mm_min_epi32(_mm_srai_epi32(v_sum, 14), st.c_max));

  const __m128i u_p010 = _mm_slli_epi32(u10, 6);
  const __m128i v_p010 = _mm_slli_epi32(v10, 6);
  const __m128i uv = _mm_or_si128(u_p010, _mm_slli_epi32(v_p010, 16));
  _mm_storeu_si128(reinterpret_cast<__m128i_u*>(dst_uv_ptr), uv);
}

template <bool kArgbOrder>
__attribute__((target("avx2"))) inline void UnpackRgb10x8Avx2(const uint8_t* ptr, __m256i mask10,
                                                              __m256i* r, __m256i* g,
                                                              __m256i* b) noexcept {
  const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(ptr));
  if constexpr (kArgbOrder) {
    *b = _mm256_and_si256(px, mask10);
    *g = _mm256_and_si256(_mm256_srli_epi32(px, 10), mask10);
    *r = _mm256_and_si256(_mm256_srli_epi32(px, 20), mask10);
  } else {
    *r = _mm256_and_si256(px, mask10);
    *g = _mm256_and_si256(_mm256_srli_epi32(px, 10), mask10);
    *b = _mm256_and_si256(_mm256_srli_epi32(px, 20), mask10);
  }
}

template <bool kArgbOrder>
__attribute__((target("avx2"))) void ConvertRgb10PackedToP010Avx2(
    const uint8_t* __restrict src, uint32_t width, uint32_t height, uint32_t eff_stride,
    uint8_t* __restrict y_dst, uint32_t y_stride, uint8_t* __restrict uv_dst, uint32_t uv_stride,
    bool full_range, bool bt2020) noexcept {
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, bt2020);
  const Avx2Yuv10State st = MakeAvx2Yuv10State(c);
  const __m256i mask10 = _mm256_set1_epi32(0x3FF);

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_out0 + y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      __m256i r1;
      __m256i g1;
      __m256i b1;
      UnpackRgb10x8Avx2<kArgbOrder>(row0 + static_cast<size_t>(x) * 4U, mask10, &r0, &g0, &b0);
      UnpackRgb10x8Avx2<kArgbOrder>(row1 + static_cast<size_t>(x) * 4U, mask10, &r1, &g1, &b1);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
      StoreY8P010Avx2(r1, g1, b1, st, y_out1 + static_cast<size_t>(x) * 2U);
      StoreUv4P010Avx2(r0, g0, b0, r1, g1, b1, st, uv_out + static_cast<size_t>(x) * 2U);
    }

    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r00, &g00, &b00);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x + 1U) * 4U), &r01, &g01,
                                   &b01);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x) * 4U), &r10, &g10, &b10);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x + 1U) * 4U), &r11, &g11,
                                   &b11);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010((r00 + r01 + r10 + r11 + 2) >> 2, (g00 + g01 + g10 + g11 + 2) >> 2,
                      (b00 + b01 + b10 + b11 + 2) >> 2, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r0, &g0, &b0);
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row1 + static_cast<size_t>(x) * 4U), &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }

  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      UnpackRgb10x8Avx2<kArgbOrder>(row0 + static_cast<size_t>(x) * 4U, mask10, &r0, &g0, &b0);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
    }
    for (; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackRgb10Pixel<kArgbOrder>(ReadU32Le(row0 + static_cast<size_t>(x) * 4U), &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

__attribute__((target("avx2"))) inline void UnpackBgraToRgb10x8Avx2(const uint8_t* ptr,
                                                                    __m256i mask8, __m256i* r,
                                                                    __m256i* g,
                                                                    __m256i* b) noexcept {
  const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(ptr));
  const __m256i b8 = _mm256_and_si256(px, mask8);
  const __m256i g8 = _mm256_and_si256(_mm256_srli_epi32(px, 8), mask8);
  const __m256i r8 = _mm256_and_si256(_mm256_srli_epi32(px, 16), mask8);
  *b = _mm256_or_si256(_mm256_slli_epi32(b8, 2), _mm256_srli_epi32(b8, 6));
  *g = _mm256_or_si256(_mm256_slli_epi32(g8, 2), _mm256_srli_epi32(g8, 6));
  *r = _mm256_or_si256(_mm256_slli_epi32(r8, 2), _mm256_srli_epi32(r8, 6));
}

__attribute__((target("avx2"))) void ConvertBgraToP010Bt2020Avx2(
    const uint8_t* __restrict src, uint32_t width, uint32_t height, uint32_t eff_stride,
    uint8_t* __restrict y_dst, uint32_t y_stride, uint8_t* __restrict uv_dst, uint32_t uv_stride,
    bool full_range) noexcept {
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, /*bt2020=*/true);
  const Avx2Yuv10State st = MakeAvx2Yuv10State(c);
  const __m256i mask8 = _mm256_set1_epi32(0xFF);

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_out0 + y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      __m256i r1;
      __m256i g1;
      __m256i b1;
      UnpackBgraToRgb10x8Avx2(row0 + static_cast<size_t>(x) * 4U, mask8, &r0, &g0, &b0);
      UnpackBgraToRgb10x8Avx2(row1 + static_cast<size_t>(x) * 4U, mask8, &r1, &g1, &b1);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
      StoreY8P010Avx2(r1, g1, b1, st, y_out1 + static_cast<size_t>(x) * 2U);
      StoreUv4P010Avx2(r0, g0, b0, r1, g1, b1, st, uv_out + static_cast<size_t>(x) * 2U);
    }

    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r00, &g00, &b00);
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x + 1U) * 4U, &r01, &g01, &b01);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x) * 4U, &r10, &g10, &b10);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x + 1U) * 4U, &r11, &g11, &b11);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010((r00 + r01 + r10 + r11 + 2) >> 2, (g00 + g01 + g10 + g11 + 2) >> 2,
                      (b00 + b01 + b10 + b11 + 2) >> 2, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r0, &g0, &b0);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x) * 4U, &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }

  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      UnpackBgraToRgb10x8Avx2(row0 + static_cast<size_t>(x) * 4U, mask8, &r0, &g0, &b0);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
    }
    for (; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

__attribute__((target("avx2,f16c"))) inline __m256 SanitizeHalfAvx2(__m256 x, __m256 neg_max,
                                                                    __m256 pos_max) noexcept {
  const __m256 valid = _mm256_cmp_ps(x, x, _CMP_EQ_OQ);
  const __m256 clean = _mm256_and_ps(x, valid);
  return _mm256_min_ps(_mm256_max_ps(clean, neg_max), pos_max);
}

__attribute__((target("avx2,f16c"))) inline __m256i EvalPq10BitFromLutAvx2(
    __m256 lin_01, const float* lut) noexcept {
  const __m256i bits = _mm256_castps_si256(lin_01);
  const __m256i min_bits = _mm256_set1_epi32(static_cast<int32_t>(kPqLutMinBits));
  const __m256i min_minus1 = _mm256_set1_epi32(static_cast<int32_t>(kPqLutMinBits - 1U));
  const __m256i above_min = _mm256_cmpgt_epi32(bits, min_minus1);
  const __m256i delta = _mm256_and_si256(_mm256_sub_epi32(bits, min_bits), above_min);
  const __m256i idx = _mm256_srli_epi32(delta, 16);
  const __m256 frac =
      _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(delta, _mm256_set1_epi32(0xFFFF))),
                    _mm256_set1_ps(1.0F / 65536.0F));
  const __m256 y0 = _mm256_i32gather_ps(lut, idx, 4);
  const __m256 y1 = _mm256_i32gather_ps(lut + 1, idx, 4);
  const __m256 pq_raw = _mm256_add_ps(y0, _mm256_mul_ps(frac, _mm256_sub_ps(y1, y0)));
  const __m256 pq = _mm256_and_ps(pq_raw, _mm256_castsi256_ps(above_min));
  const __m256 scaled =
      _mm256_add_ps(_mm256_mul_ps(pq, _mm256_set1_ps(1023.0F)), _mm256_set1_ps(0.5F));
  const __m256i v10 = _mm256_cvttps_epi32(scaled);
  return _mm256_max_epi32(_mm256_setzero_si256(),
                          _mm256_min_epi32(v10, _mm256_set1_epi32(1023)));
}

__attribute__((target("avx2,f16c"))) inline __m256 LoadRgba16FPairF32Avx2(
    const uint8_t* a, const uint8_t* b) noexcept {
  const __m128i lo = _mm_loadl_epi64(reinterpret_cast<const __m128i_u*>(a));
  const __m128i hi = _mm_loadl_epi64(reinterpret_cast<const __m128i_u*>(b));
  return _mm256_cvtph_ps(_mm_unpacklo_epi64(lo, hi));
}

__attribute__((target("avx2,f16c"))) inline void UnpackRgba16Fx8ToPq10Avx2(
    const uint8_t* ptr, float scale_to_10k, bool src_is_bt2020, const float* lut, __m256i* r10,
    __m256i* g10, __m256i* b10) noexcept {
  // Load 8 RGBA16F pixels as [p0 | p4], [p1 | p5], [p2 | p6], [p3 | p7] so dual 4x4 transpose
  // produces contiguous lanes [0, 1, 2, 3, 4, 5, 6, 7] with zero cross-lane permutes.
  const __m256 p04 = LoadRgba16FPairF32Avx2(ptr + 0U, ptr + 32U);
  const __m256 p15 = LoadRgba16FPairF32Avx2(ptr + 8U, ptr + 40U);
  const __m256 p26 = LoadRgba16FPairF32Avx2(ptr + 16U, ptr + 48U);
  const __m256 p37 = LoadRgba16FPairF32Avx2(ptr + 24U, ptr + 56U);

  const __m256 t0 = _mm256_unpacklo_ps(p04, p15);
  const __m256 t1 = _mm256_unpacklo_ps(p26, p37);
  const __m256 t2 = _mm256_unpackhi_ps(p04, p15);
  const __m256 t3 = _mm256_unpackhi_ps(p26, p37);

  const __m256 neg_max = _mm256_set1_ps(-65504.0F);
  const __m256 pos_max = _mm256_set1_ps(65504.0F);
  __m256 rf = SanitizeHalfAvx2(_mm256_shuffle_ps(t0, t1, 0x44), neg_max, pos_max);
  __m256 gf = SanitizeHalfAvx2(_mm256_shuffle_ps(t0, t1, 0xEE), neg_max, pos_max);
  __m256 bf = SanitizeHalfAvx2(_mm256_shuffle_ps(t2, t3, 0x44), neg_max, pos_max);

  if (!src_is_bt2020) {
    const __m256 r2020 = _mm256_add_ps(
        _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(kBt709To2020_RR), rf),
                      _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_RG), gf)),
        _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_RB), bf));
    const __m256 g2020 = _mm256_add_ps(
        _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(kBt709To2020_GR), rf),
                      _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_GG), gf)),
        _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_GB), bf));
    const __m256 b2020 = _mm256_add_ps(
        _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(kBt709To2020_BR), rf),
                      _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_BG), gf)),
        _mm256_mul_ps(_mm256_set1_ps(kBt709To2020_BB), bf));
    rf = r2020;
    gf = g2020;
    bf = b2020;
  }

  const __m256 v_scale = _mm256_set1_ps(scale_to_10k);
  const __m256 v_zero = _mm256_setzero_ps();
  const __m256 v_one = _mm256_set1_ps(1.0F);
  const __m256 rl = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(rf, v_scale), v_zero), v_one);
  const __m256 gl = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(gf, v_scale), v_zero), v_one);
  const __m256 bl = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(bf, v_scale), v_zero), v_one);

  *r10 = EvalPq10BitFromLutAvx2(rl, lut);
  *g10 = EvalPq10BitFromLutAvx2(gl, lut);
  *b10 = EvalPq10BitFromLutAvx2(bl, lut);
}

__attribute__((target("avx2,f16c"))) void ConvertRgba16FToP010Hdr10PqAvx2(
    const uint8_t* __restrict src, uint32_t width, uint32_t height, uint32_t eff_stride,
    uint8_t* __restrict y_dst, uint32_t y_stride, uint8_t* __restrict uv_dst, uint32_t uv_stride,
    bool full_range, bool src_is_bt2020, float scale_to_10k) noexcept {
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, /*bt2020=*/true);
  const Avx2Yuv10State st = MakeAvx2Yuv10State(c);
  const float* lut = GetPqSt2084Lut().data();

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_out0 + y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      __m256i r1;
      __m256i g1;
      __m256i b1;
      UnpackRgba16Fx8ToPq10Avx2(row0 + static_cast<size_t>(x) * 8U, scale_to_10k, src_is_bt2020,
                                lut, &r0, &g0, &b0);
      UnpackRgba16Fx8ToPq10Avx2(row1 + static_cast<size_t>(x) * 8U, scale_to_10k, src_is_bt2020,
                                lut, &r1, &g1, &b1);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
      StoreY8P010Avx2(r1, g1, b1, st, y_out1 + static_cast<size_t>(x) * 2U);
      StoreUv4P010Avx2(r0, g0, b0, r1, g1, b1, st, uv_out + static_cast<size_t>(x) * 2U);
    }

    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r00, &g00, &b00);
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x + 1U) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r01, &g01, &b01);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r10, &g10, &b10);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x + 1U) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r11, &g11, &b11);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010((r00 + r01 + r10 + r11 + 2) >> 2, (g00 + g01 + g10 + g11 + 2) >> 2,
                      (b00 + b01 + b10 + b11 + 2) >> 2, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r0, &g0, &b0);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }

  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      __m256i r0;
      __m256i g0;
      __m256i b0;
      UnpackRgba16Fx8ToPq10Avx2(row0 + static_cast<size_t>(x) * 8U, scale_to_10k, src_is_bt2020,
                                lut, &r0, &g0, &b0);
      StoreY8P010Avx2(r0, g0, b0, st, y_out0 + static_cast<size_t>(x) * 2U);
    }
    for (; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

#endif  // x86_64 AVX2

}  // namespace

ColorVuiParams ComputeColorVuiParams(VideoColorSpace color_space, bool full_range) noexcept {
  switch (color_space) {
    case VideoColorSpace::kHdr10PqBt2020:
      return ColorVuiParams{9U, 16U, 9U, full_range};
    case VideoColorSpace::kSdrBt709:
    default:
      return ColorVuiParams{1U, 1U, 1U, full_range};
  }
}

float HalfToFloat(uint16_t h) noexcept {
  const uint32_t sign = static_cast<uint32_t>(h & 0x8000U) << 16U;
  const uint32_t exp = static_cast<uint32_t>(h & 0x7C00U) >> 10U;
  const uint32_t mant = static_cast<uint32_t>(h & 0x03FFU);

  if (exp == 0U) {
    if (mant == 0U) {
      return std::bit_cast<float>(sign);  // +/- 0.0F
    }
    // Subnormal binary16 -> normalize into binary32.
    uint32_t m = mant;
    uint32_t e = 127U - 14U;
    while ((m & 0x0400U) == 0U) {
      m <<= 1U;
      --e;
    }
    m &= 0x03FFU;
    return std::bit_cast<float>(sign | (e << 23U) | (m << 13U));
  }
  if (exp == 31U) {
    // Inf or quiet NaN.
    const uint32_t f_mant = (mant != 0U) ? ((mant << 13U) | 0x00400000U) : 0U;
    return std::bit_cast<float>(sign | 0x7F800000U | f_mant);
  }
  const uint32_t f_exp = (exp + (127U - 15U)) << 23U;
  return std::bit_cast<float>(sign | f_exp | (mant << 13U));
}

float LinearToPqSt2084(float linear_norm) noexcept {
  if (!(linear_norm > 0.0F)) return 0.0F;
  if (linear_norm >= 1.0F) return 1.0F;

  // Exact SMPTE ST 2084 constants evaluated in double precision for reference accuracy.
  constexpr double kM1 = 2610.0 / 16384.0;
  constexpr double kM2 = (2523.0 / 4096.0) * 128.0;
  constexpr double kC1 = 3424.0 / 4096.0;
  constexpr double kC2 = (2413.0 / 4096.0) * 32.0;
  constexpr double kC3 = (2392.0 / 4096.0) * 32.0;

  const double lm1 = std::pow(static_cast<double>(linear_norm), kM1);
  const double num = kC1 + kC2 * lm1;
  const double den = 1.0 + kC3 * lm1;
  const double pq = std::pow(std::max(0.0, num / den), kM2);
  return static_cast<float>(std::clamp(pq, 0.0, 1.0));
}

void ConvertAbgr2101010ToP010Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                    uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                    uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                    bool bt2020) noexcept {
  ConvertRgb10PackedToP010ScalarImpl<false>(src, width, height, src_stride, y_dst, y_stride, uv_dst,
                                            uv_stride, full_range, bt2020);
}

void ConvertAbgr2101010ToP010(const uint8_t* src, uint32_t width, uint32_t height,
                              uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                              uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                              bool bt2020) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 4U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2()) {
    ConvertRgb10PackedToP010Avx2<false>(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                        uv_stride, full_range, bt2020);
    return;
  }
#endif
  ConvertRgb10PackedToP010ScalarImpl<false>(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                            uv_stride, full_range, bt2020);
}

void ConvertArgb2101010ToP010Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                    uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                    uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                    bool bt2020) noexcept {
  ConvertRgb10PackedToP010ScalarImpl<true>(src, width, height, src_stride, y_dst, y_stride, uv_dst,
                                           uv_stride, full_range, bt2020);
}

void ConvertArgb2101010ToP010(const uint8_t* src, uint32_t width, uint32_t height,
                              uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                              uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                              bool bt2020) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 4U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2()) {
    ConvertRgb10PackedToP010Avx2<true>(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                       uv_stride, full_range, bt2020);
    return;
  }
#endif
  ConvertRgb10PackedToP010ScalarImpl<true>(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                           uv_stride, full_range, bt2020);
}

void ConvertRgba16FToP010Hdr10PqScalar(const uint8_t* src, uint32_t width, uint32_t height,
                                       uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                       uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                       bool src_is_bt2020, float reference_white_nits) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 8U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
  const float safe_white =
      (reference_white_nits > 0.0F && std::isfinite(reference_white_nits))
          ? std::min(reference_white_nits, 1000000.0F)
          : 80.0F;
  const float scale_to_10k = safe_white / 10000.0F;
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, /*bt2020=*/true);
  const float* lut = GetPqSt2084Lut().data();

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_dst + static_cast<size_t>(y + 1U) * y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r00, &g00, &b00);
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x + 1U) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r01, &g01, &b01);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r10, &g10, &b10);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x + 1U) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r11, &g11, &b11);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010((r00 + r01 + r10 + r11 + 2) >> 2, (g00 + g01 + g10 + g11 + 2) >> 2,
                      (b00 + b01 + b10 + b11 + 2) >> 2, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r0, &g0, &b0);
      UnpackRgba16FPixelToPq10Scalar(row1 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }
  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    for (uint32_t x = 0U; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackRgba16FPixelToPq10Scalar(row0 + static_cast<size_t>(x) * 8U, scale_to_10k,
                                     src_is_bt2020, lut, &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

void ConvertRgba16FToP010Hdr10Pq(const uint8_t* src, uint32_t width, uint32_t height,
                                 uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                 uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                 bool src_is_bt2020, float reference_white_nits) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 8U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
  const float safe_white =
      (reference_white_nits > 0.0F && std::isfinite(reference_white_nits))
          ? std::min(reference_white_nits, 1000000.0F)
          : 80.0F;
  const float scale_to_10k = safe_white / 10000.0F;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2F16c()) {
    ConvertRgba16FToP010Hdr10PqAvx2(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                    uv_stride, full_range, src_is_bt2020, scale_to_10k);
    return;
  }
#endif
  ConvertRgba16FToP010Hdr10PqScalar(src, width, height, eff_stride, y_dst, y_stride, uv_dst,
                                    uv_stride, full_range, src_is_bt2020, safe_white);
}

void ConvertBgraToP010Bt2020Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                   uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                   uint8_t* uv_dst, uint32_t uv_stride, bool full_range) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 4U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
  const Yuv10Coeffs c = SelectYuv10Coeffs(full_range, /*bt2020=*/true);

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    const uint8_t* row1 = row0 + eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    uint8_t* y_out1 = y_dst + static_cast<size_t>(y + 1U) * y_stride;
    uint8_t* uv_out = uv_dst + static_cast<size_t>(y >> 1U) * uv_stride;

    uint32_t x = 0U;
    for (; x + 1U < width; x += 2U) {
      int32_t r00 = 0;
      int32_t g00 = 0;
      int32_t b00 = 0;
      int32_t r01 = 0;
      int32_t g01 = 0;
      int32_t b01 = 0;
      int32_t r10 = 0;
      int32_t g10 = 0;
      int32_t b10 = 0;
      int32_t r11 = 0;
      int32_t g11 = 0;
      int32_t b11 = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r00, &g00, &b00);
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x + 1U) * 4U, &r01, &g01, &b01);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x) * 4U, &r10, &g10, &b10);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x + 1U) * 4U, &r11, &g11, &b11);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r00, g00, b00, c));
      StoreU16Le(y_out0 + x_off + 2U, ComputeY10P010(r01, g01, b01, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r10, g10, b10, c));
      StoreU16Le(y_out1 + x_off + 2U, ComputeY10P010(r11, g11, b11, c));
      uint16_t u16 = 0U;
      uint16_t v16 = 0U;
      ComputeUv10P010((r00 + r01 + r10 + r11 + 2) >> 2, (g00 + g01 + g10 + g11 + 2) >> 2,
                      (b00 + b01 + b10 + b11 + 2) >> 2, c, &u16, &v16);
      StoreU16Le(uv_out + x_off, u16);
      StoreU16Le(uv_out + x_off + 2U, v16);
    }
    if (x < width) {
      int32_t r0 = 0;
      int32_t g0 = 0;
      int32_t b0 = 0;
      int32_t r1 = 0;
      int32_t g1 = 0;
      int32_t b1 = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r0, &g0, &b0);
      UnpackBgraToRgb10(row1 + static_cast<size_t>(x) * 4U, &r1, &g1, &b1);
      const size_t x_off = static_cast<size_t>(x) * 2U;
      StoreU16Le(y_out0 + x_off, ComputeY10P010(r0, g0, b0, c));
      StoreU16Le(y_out1 + x_off, ComputeY10P010(r1, g1, b1, c));
    }
  }
  if (y < height) {
    const uint8_t* row0 = src + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out0 = y_dst + static_cast<size_t>(y) * y_stride;
    for (uint32_t x = 0U; x < width; ++x) {
      int32_t r = 0;
      int32_t g = 0;
      int32_t b = 0;
      UnpackBgraToRgb10(row0 + static_cast<size_t>(x) * 4U, &r, &g, &b);
      StoreU16Le(y_out0 + static_cast<size_t>(x) * 2U, ComputeY10P010(r, g, b, c));
    }
  }
}

void ConvertBgraToP010Bt2020(const uint8_t* src, uint32_t width, uint32_t height,
                             uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                             uint8_t* uv_dst, uint32_t uv_stride, bool full_range) noexcept {
  uint32_t eff_stride = 0U;
  if (!ValidateP010Params(src, width, height, src_stride, 4U, y_dst, y_stride, uv_dst, uv_stride,
                          &eff_stride)) {
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2()) {
    ConvertBgraToP010Bt2020Avx2(src, width, height, eff_stride, y_dst, y_stride, uv_dst, uv_stride,
                                full_range);
    return;
  }
#endif
  ConvertBgraToP010Bt2020Scalar(src, width, height, eff_stride, y_dst, y_stride, uv_dst, uv_stride,
                                full_range);
}

}  // namespace openpico::media::video
