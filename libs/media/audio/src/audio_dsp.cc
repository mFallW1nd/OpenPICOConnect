#include "openpico/media/audio/audio_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <vector>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_AUDIO_DISABLE_AVX2)
#define OPENPICO_AUDIO_ENABLE_AVX2 1
#include <immintrin.h>
#else
#define OPENPICO_AUDIO_ENABLE_AVX2 0
#endif

#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

namespace {

constexpr double kPiD = std::numbers::pi_v<double>;
constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;
constexpr float kS16RoundTripScale = kS16ToFloatScale * kFloatToS16Scale;  // 32767 / 32768

inline float SanitizeUnitFloat(float sample) noexcept {
  return std::isfinite(sample) ? std::clamp(sample, -1.0F, 1.0F) : 0.0F;
}

#if OPENPICO_AUDIO_ENABLE_AVX2
bool CpuHasAvx2() noexcept {
  static const bool kHasAvx2 = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kHasAvx2;
}

__attribute__((target("avx2"))) bool AllSamplesUnitFiniteAvx2(const float* in,
                                                              size_t count) noexcept {
  const __m256 v_abs_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
  const __m256 v_one = _mm256_set1_ps(1.0F);
  size_t i = 0;
  for (; i + 8u <= count; i += 8u) {
    const __m256 x = _mm256_loadu_ps(in + i);
    const __m256 abs_x = _mm256_and_ps(x, v_abs_mask);
    // Ordered <= 1.0F fails for NaN, +/-Inf, and |x| > 1.0F in a single instruction.
    const __m256 ok = _mm256_cmp_ps(abs_x, v_one, _CMP_LE_OQ);
    if (_mm256_movemask_ps(ok) != 0xFF) {
      return false;
    }
  }
  for (; i < count; ++i) {
    if (!(in[i] >= -1.0F && in[i] <= 1.0F)) {
      return false;
    }
  }
  return true;
}

// 4-frame (8-sample) AVX2 Chebyshev stereo Hann crossfade: zero std::cos inside loop.
__attribute__((target("avx2"))) void CrossfadeStereoTrigAvx2(const int16_t* prev,
                                                             const int16_t* curr,
                                                             size_t frames_u,
                                                             int16_t* out) noexcept {
  const double step = kPiD / static_cast<double>(frames_u - 1u);
  const double cos1 = std::cos(step);
  const double cos2 = std::cos(2.0 * step);
  const double cos3 = std::cos(3.0 * step);
  const double cos4 = std::cos(4.0 * step);
  const __m256d v_two_cos4 = _mm256_set1_pd(2.0 * cos4);
  const __m256d v_half_d = _mm256_set1_pd(0.5);
  const __m256 v_one = _mm256_set1_ps(1.0F);
  const __m256 v_zero = _mm256_setzero_ps();
  const __m256 v_scale = _mm256_set1_ps(kS16RoundTripScale);

  // c_prev = [cos(-4s), cos(-3s), cos(-2s), cos(-s)] = [cos(4s), cos(3s), cos(2s), cos(s)]
  __m256d c_prev = _mm256_setr_pd(cos4, cos3, cos2, cos1);
  // c_cur  = [cos(0), cos(s), cos(2s), cos(3s)]
  __m256d c_cur = _mm256_setr_pd(1.0, cos1, cos2, cos3);

  size_t f = 0;
  for (; f + 4u <= frames_u; f += 4u) {
    const __m128 w4 = _mm256_cvtpd_ps(_mm256_sub_pd(v_half_d, _mm256_mul_pd(v_half_d, c_cur)));
    const __m128 w_lo = _mm_unpacklo_ps(w4, w4);
    const __m128 w_hi = _mm_unpackhi_ps(w4, w4);
    __m256 w8 = _mm256_insertf128_ps(_mm256_castps128_ps256(w_lo), w_hi, 1);
    w8 = _mm256_min_ps(_mm256_max_ps(w8, v_zero), v_one);

    const __m256 w_curr = _mm256_mul_ps(w8, v_scale);
    const __m256 w_prev = _mm256_mul_ps(_mm256_sub_ps(v_one, w8), v_scale);

    const __m128i p8 = _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(prev + f * 2u));
    const __m128i q8 = _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(curr + f * 2u));
    const __m256 fp = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(p8));
    const __m256 fq = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(q8));

    const __m256 mixed = _mm256_add_ps(_mm256_mul_ps(fp, w_prev), _mm256_mul_ps(fq, w_curr));
    const __m256i i32 = _mm256_cvttps_epi32(mixed);
    const __m128i out8 =
        _mm_packs_epi32(_mm256_castsi256_si128(i32), _mm256_extracti128_si256(i32, 1));
    _mm_storeu_si128(reinterpret_cast<__m128i_u*>(out + f * 2u), out8);

    const __m256d c_next = _mm256_sub_pd(_mm256_mul_pd(v_two_cos4, c_cur), c_prev);
    c_prev = c_cur;
    c_cur = c_next;
  }

  // Exact scalar Chebyshev tail (< 4 frames).
  alignas(32) double tail_c[4];
  _mm256_store_pd(tail_c, c_cur);
  for (size_t k = 0; f + k < frames_u; ++k) {
    const float w = std::clamp(static_cast<float>(0.5 - 0.5 * tail_c[k]), 0.0F, 1.0F);
    const float w_curr = w * kS16RoundTripScale;
    const float w_prev = (1.0F - w) * kS16RoundTripScale;
    const size_t base = (f + k) * 2u;
    out[base] = static_cast<int16_t>(static_cast<float>(prev[base]) * w_prev +
                                     static_cast<float>(curr[base]) * w_curr);
    out[base + 1u] = static_cast<int16_t>(static_cast<float>(prev[base + 1u]) * w_prev +
                                          static_cast<float>(curr[base + 1u]) * w_curr);
  }
}

// 8-wide AVX2 Kogge-Stone prefix scan for 1-pole LPF: y[i] = b * y[i-1] + a * x[i].
// Safe for both out-of-place and in-place (in == out) on unit-finite inputs.
__attribute__((target("avx2"))) void ApplyOnePoleLowpassAvx2(const float* in, size_t n,
                                                             double alpha_d,
                                                             float* out) noexcept {
  const double b_d = 1.0 - alpha_d;
  double bp[9];
  bp[0] = 1.0;
  for (int k = 1; k <= 8; ++k) {
    bp[k] = bp[k - 1] * b_d;
  }

  const float a_f = static_cast<float>(alpha_d);
  const float b_f = static_cast<float>(b_d);
  const float b8_f = static_cast<float>(bp[8]);

  const __m256 v_a = _mm256_set1_ps(a_f);
  const __m256 v_b1 = _mm256_set1_ps(b_f);
  const __m256 v_b2 = _mm256_set1_ps(static_cast<float>(bp[2]));
  const __m256 v_bmid =
      _mm256_setr_ps(0.0F, 0.0F, 0.0F, 0.0F, static_cast<float>(bp[1]), static_cast<float>(bp[2]),
                     static_cast<float>(bp[3]), static_cast<float>(bp[4]));
  const __m256 v_bpow = _mm256_setr_ps(
      static_cast<float>(bp[1]), static_cast<float>(bp[2]), static_cast<float>(bp[3]),
      static_cast<float>(bp[4]), static_cast<float>(bp[5]), static_cast<float>(bp[6]),
      static_cast<float>(bp[7]), static_cast<float>(bp[8]));
  const __m256 v_neg1 = _mm256_set1_ps(-1.0F);
  const __m256 v_pos1 = _mm256_set1_ps(1.0F);

  float y_carry = in[0];
  out[0] = y_carry;

  size_t i = 1;
  for (; i + 8u <= n; i += 8u) {
    const __m256 u = _mm256_mul_ps(v_a, _mm256_loadu_ps(in + i));
    const __m256 s1 = _mm256_castsi256_ps(_mm256_slli_si256(_mm256_castps_si256(u), 4));
    __m256 v = _mm256_add_ps(u, _mm256_mul_ps(v_b1, s1));
    const __m256 s2 = _mm256_castsi256_ps(_mm256_slli_si256(_mm256_castps_si256(v), 8));
    v = _mm256_add_ps(v, _mm256_mul_ps(v_b2, s2));

    const __m128 v3_bcast = _mm_permute_ps(_mm256_castps256_ps128(v), 0xFF);
    const __m256 carry_mid = _mm256_insertf128_ps(_mm256_setzero_ps(), v3_bcast, 1);
    v = _mm256_add_ps(v, _mm256_mul_ps(v_bmid, carry_mid));

    const __m256 y_vec = _mm256_add_ps(v, _mm256_mul_ps(v_bpow, _mm256_set1_ps(y_carry)));
    const float v7 = _mm_cvtss_f32(_mm_permute_ps(_mm256_extractf128_ps(v, 1), 0xFF));
    y_carry = std::clamp(b8_f * y_carry + v7, -1.0F, 1.0F);
    _mm256_storeu_ps(out + i, _mm256_min_ps(_mm256_max_ps(y_vec, v_neg1), v_pos1));
  }
  for (; i < n; ++i) {
    y_carry = std::clamp(b_f * y_carry + a_f * in[i], -1.0F, 1.0F);
    out[i] = y_carry;
  }
}

// 8-wide AVX2 Kogge-Stone prefix scan for 1-pole HPF: y[i] = alpha * y[i-1] + alpha*(x[i]-x[i-1]).
// Safe for both out-of-place and in-place (in == out) on unit-finite inputs.
__attribute__((target("avx2"))) void ApplyOnePoleHighpassAvx2(const float* in, size_t n,
                                                              double alpha_d,
                                                              float* out) noexcept {
  double bp[9];
  bp[0] = 1.0;
  for (int k = 1; k <= 8; ++k) {
    bp[k] = bp[k - 1] * alpha_d;
  }

  const float a_f = static_cast<float>(alpha_d);
  const float b8_f = static_cast<float>(bp[8]);

  const __m256 v_a = _mm256_set1_ps(a_f);
  const __m256 v_b2 = _mm256_set1_ps(static_cast<float>(bp[2]));
  const __m256 v_bmid =
      _mm256_setr_ps(0.0F, 0.0F, 0.0F, 0.0F, static_cast<float>(bp[1]), static_cast<float>(bp[2]),
                     static_cast<float>(bp[3]), static_cast<float>(bp[4]));
  const __m256 v_bpow = _mm256_setr_ps(
      static_cast<float>(bp[1]), static_cast<float>(bp[2]), static_cast<float>(bp[3]),
      static_cast<float>(bp[4]), static_cast<float>(bp[5]), static_cast<float>(bp[6]),
      static_cast<float>(bp[7]), static_cast<float>(bp[8]));
  const __m256 v_neg1 = _mm256_set1_ps(-1.0F);
  const __m256 v_pos1 = _mm256_set1_ps(1.0F);

  float prev_x = in[0];
  float y_carry = prev_x;
  out[0] = prev_x;

  size_t i = 1;
  for (; i + 8u <= n; i += 8u) {
    const __m256 x_cur = _mm256_loadu_ps(in + i);
    const float next_prev_x = in[i + 7u];

    const __m128 x_lo = _mm256_castps256_ps128(x_cur);
    const __m128 x_hi = _mm256_extractf128_ps(x_cur, 1);
    const __m128 prev_lo = _mm_move_ss(
        _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(x_lo), 4)), _mm_set_ss(prev_x));
    const __m128 prev_hi = _mm_move_ss(
        _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(x_hi), 4)), _mm_permute_ps(x_lo, 0xFF));
    const __m256 x_prev = _mm256_insertf128_ps(_mm256_castps128_ps256(prev_lo), prev_hi, 1);
    prev_x = next_prev_x;

    const __m256 u = _mm256_mul_ps(v_a, _mm256_sub_ps(x_cur, x_prev));
    const __m256 s1 = _mm256_castsi256_ps(_mm256_slli_si256(_mm256_castps_si256(u), 4));
    __m256 v = _mm256_add_ps(u, _mm256_mul_ps(v_a, s1));
    const __m256 s2 = _mm256_castsi256_ps(_mm256_slli_si256(_mm256_castps_si256(v), 8));
    v = _mm256_add_ps(v, _mm256_mul_ps(v_b2, s2));

    const __m128 v3_bcast = _mm_permute_ps(_mm256_castps256_ps128(v), 0xFF);
    const __m256 carry_mid = _mm256_insertf128_ps(_mm256_setzero_ps(), v3_bcast, 1);
    v = _mm256_add_ps(v, _mm256_mul_ps(v_bmid, carry_mid));

    const __m256 y_vec = _mm256_add_ps(v, _mm256_mul_ps(v_bpow, _mm256_set1_ps(y_carry)));
    const float v7 = _mm_cvtss_f32(_mm_permute_ps(_mm256_extractf128_ps(v, 1), 0xFF));
    y_carry = b8_f * y_carry + v7;
    _mm256_storeu_ps(out + i, _mm256_min_ps(_mm256_max_ps(y_vec, v_neg1), v_pos1));
  }
  for (; i < n; ++i) {
    const float x = in[i];
    y_carry = a_f * (y_carry + x - prev_x);
    prev_x = x;
    out[i] = std::clamp(y_carry, -1.0F, 1.0F);
  }
}
#endif

}  // namespace

bool AudioDsp::ApplyLinearFadeIn(std::span<const int16_t> in, int32_t fade_samples,
                                 std::span<int16_t> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.data() != out.data()) {
    std::memcpy(out.data(), in.data(), in.size_bytes());
  }
  if (fade_samples <= 0) {
    return true;
  }
  const size_t fade_len = std::min<size_t>(static_cast<size_t>(fade_samples), in.size());
  if (fade_len == 1u) {
    out[0] = static_cast<int16_t>(static_cast<float>(out[0]) * kS16RoundTripScale);
    return true;
  }
  const float inv_denom = kS16RoundTripScale / static_cast<float>(fade_len - 1u);
  for (size_t i = 0; i < fade_len; ++i) {
    const float scale = static_cast<float>(i) * inv_denom;
    out[i] = static_cast<int16_t>(static_cast<float>(out[i]) * scale);
  }
  return true;
}

bool AudioDsp::ApplyTrigWindowFadeIn(std::span<const int16_t> in, int32_t fade_samples,
                                     std::span<int16_t> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.data() != out.data()) {
    std::memcpy(out.data(), in.data(), in.size_bytes());
  }
  if (fade_samples <= 0) {
    return true;
  }
  const size_t fade_len = std::min<size_t>(static_cast<size_t>(fade_samples), in.size());
  if (fade_len == 1u) {
    out[0] = static_cast<int16_t>(static_cast<float>(out[0]) * kS16RoundTripScale);
    return true;
  }

  // 2nd-order Chebyshev cosine recurrence in double precision (zero std::cos inside loop).
  const double step = kPiD / static_cast<double>(fade_len - 1u);
  const double cos_step = std::cos(step);
  const double two_cos_step = 2.0 * cos_step;

  out[0] = 0;  // cos(0) = 1 -> w = 0.0
  double c_prev = 1.0;
  double c_cur = cos_step;
  for (size_t i = 1; i < fade_len; ++i) {
    const float w = std::clamp(static_cast<float>(0.5 - 0.5 * c_cur), 0.0F, 1.0F);
    out[i] = static_cast<int16_t>(static_cast<float>(out[i]) * (w * kS16RoundTripScale));
    const double c_next = two_cos_step * c_cur - c_prev;
    c_prev = c_cur;
    c_cur = c_next;
  }
  return true;
}

bool AudioDsp::CrossfadePrefixLinearForLossPacket(std::span<const int16_t> prev,
                                                  std::span<const int16_t> curr,
                                                  int32_t fade_frames, int32_t channels,
                                                  std::span<int16_t> out) noexcept {
  if (fade_frames < 1 || channels < 1) {
    return false;
  }
  const size_t frames_u = static_cast<size_t>(fade_frames);
  const size_t ch_u = static_cast<size_t>(channels);
  const size_t total_samples = frames_u * ch_u;
  if (prev.size() < total_samples || curr.size() < total_samples || out.size() < total_samples) {
    return false;
  }

  if (frames_u == 1u) {
    for (size_t ch = 0; ch < ch_u; ++ch) {
      out[ch] = static_cast<int16_t>(static_cast<float>(curr[ch]) * kS16RoundTripScale);
    }
    return true;
  }

  const float inv_denom = 1.0F / static_cast<float>(frames_u - 1u);
  // Frame-outer, channel-inner loop for contiguous sequential cache access.
  for (size_t f = 0; f < frames_u; ++f) {
    const float w = static_cast<float>(f) * inv_denom;
    const float w_curr = w * kS16RoundTripScale;
    const float w_prev = (1.0F - w) * kS16RoundTripScale;
    const size_t base = f * ch_u;
    for (size_t ch = 0; ch < ch_u; ++ch) {
      const size_t idx = base + ch;
      out[idx] = static_cast<int16_t>(static_cast<float>(prev[idx]) * w_prev +
                                      static_cast<float>(curr[idx]) * w_curr);
    }
  }
  return true;
}

namespace detail {

bool CrossfadePrefixTrigScalar(std::span<const int16_t> prev, std::span<const int16_t> curr,
                               int32_t fade_frames, int32_t channels,
                               std::span<int16_t> out) noexcept {
  if (fade_frames < 1 || channels < 1) {
    return false;
  }
  const size_t frames_u = static_cast<size_t>(fade_frames);
  const size_t ch_u = static_cast<size_t>(channels);
  const size_t total_samples = frames_u * ch_u;
  if (prev.size() < total_samples || curr.size() < total_samples || out.size() < total_samples) {
    return false;
  }

  if (frames_u == 1u) {
    for (size_t ch = 0; ch < ch_u; ++ch) {
      out[ch] = static_cast<int16_t>(static_cast<float>(curr[ch]) * kS16RoundTripScale);
    }
    return true;
  }

  // Frame-outer, channel-inner Chebyshev cosine recurrence (zero std::cos inside loop).
  const double step = kPiD / static_cast<double>(frames_u - 1u);
  const double cos_step = std::cos(step);
  const double two_cos_step = 2.0 * cos_step;

  // f = 0 -> cos(0) = 1.0 -> w = 0.0 -> 100% prev
  for (size_t ch = 0; ch < ch_u; ++ch) {
    out[ch] = static_cast<int16_t>(static_cast<float>(prev[ch]) * kS16RoundTripScale);
  }

  double c_prev = 1.0;
  double c_cur = cos_step;
  for (size_t f = 1; f < frames_u; ++f) {
    const float w = std::clamp(static_cast<float>(0.5 - 0.5 * c_cur), 0.0F, 1.0F);
    const float w_curr = w * kS16RoundTripScale;
    const float w_prev = (1.0F - w) * kS16RoundTripScale;
    const size_t base = f * ch_u;
    for (size_t ch = 0; ch < ch_u; ++ch) {
      const size_t idx = base + ch;
      out[idx] = static_cast<int16_t>(static_cast<float>(prev[idx]) * w_prev +
                                      static_cast<float>(curr[idx]) * w_curr);
    }
    const double c_next = two_cos_step * c_cur - c_prev;
    c_prev = c_cur;
    c_cur = c_next;
  }
  return true;
}

bool ApplyOnePoleLowpassScalar(std::span<const float> in, int32_t sample_rate, double cutoff_hz,
                               std::span<float> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.size() < 2u || sample_rate < 1 || !std::isfinite(cutoff_hz) || !(cutoff_hz > 0.0)) {
    for (size_t i = 0; i < in.size(); ++i) {
      out[i] = SanitizeUnitFloat(in[i]);
    }
    return true;
  }

  const double dt = 1.0 / static_cast<double>(sample_rate);
  const double rc = 1.0 / (kTwoPi * cutoff_hz);
  const double alpha = dt / (dt + rc);
  const float a_f = static_cast<float>(alpha);
  const float b_f = static_cast<float>(1.0 - alpha);
  float prev_y = SanitizeUnitFloat(in[0]);
  out[0] = prev_y;
  for (size_t i = 1; i < in.size(); ++i) {
    const float x = SanitizeUnitFloat(in[i]);
    prev_y = std::clamp(b_f * prev_y + a_f * x, -1.0F, 1.0F);
    out[i] = prev_y;
  }
  return true;
}

bool ApplyOnePoleHighpassScalar(std::span<const float> in, int32_t sample_rate, double cutoff_hz,
                                std::span<float> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.size() < 2u || sample_rate < 1 || !std::isfinite(cutoff_hz) || !(cutoff_hz > 0.0)) {
    for (size_t i = 0; i < in.size(); ++i) {
      out[i] = SanitizeUnitFloat(in[i]);
    }
    return true;
  }

  const double dt = 1.0 / static_cast<double>(sample_rate);
  const double rc = 1.0 / (kTwoPi * cutoff_hz);
  const double alpha = rc / (dt + rc);
  const float a_f = static_cast<float>(alpha);
  const float x0 = SanitizeUnitFloat(in[0]);
  out[0] = x0;
  float prev_y = x0;
  float prev_x = x0;

  for (size_t i = 1; i < in.size(); ++i) {
    const float x = SanitizeUnitFloat(in[i]);
    prev_y = a_f * (prev_y + x - prev_x);
    prev_x = x;
    out[i] = std::clamp(prev_y, -1.0F, 1.0F);
  }
  return true;
}

}  // namespace detail

bool AudioDsp::CrossfadePrefixTrigWindowForLossPacket(std::span<const int16_t> prev,
                                                      std::span<const int16_t> curr,
                                                      int32_t fade_frames, int32_t channels,
                                                      std::span<int16_t> out) noexcept {
  if (fade_frames < 1 || channels < 1) {
    return false;
  }
  const size_t frames_u = static_cast<size_t>(fade_frames);
  const size_t ch_u = static_cast<size_t>(channels);
  const size_t total_samples = frames_u * ch_u;
  if (prev.size() < total_samples || curr.size() < total_samples || out.size() < total_samples) {
    return false;
  }

#if OPENPICO_AUDIO_ENABLE_AVX2
  if (ch_u == 2u && frames_u >= 4u && CpuHasAvx2()) {
    CrossfadeStereoTrigAvx2(prev.data(), curr.data(), frames_u, out.data());
    return true;
  }
#endif
  return detail::CrossfadePrefixTrigScalar(prev, curr, fade_frames, channels, out);
}

// Reconstructed verbatim from ps_engine::audio_process::BuildProgressiveSlopeMuteTakeover
// (ps_server 0x1002dc328, WP-6 §4.5).
bool AudioDsp::BuildProgressiveSlopeMuteTakeover(float start_value, float start_slope,
                                                 std::span<float> out) noexcept {
  if (out.empty()) {
    return true;
  }
  if (!std::isfinite(start_value) || !std::isfinite(start_slope)) {
    std::fill(out.begin(), out.end(), 0.0F);
    return true;
  }
  start_value = std::clamp(start_value, -1.0F, 1.0F);
  start_slope = std::clamp(start_slope, -2.0F, 2.0F);
  if (out.size() == 1u) {
    out[0] = 0.0F;
    return true;
  }
  if (out.size() == 2u) {
    out[0] = std::clamp((start_value + start_slope) * 0.5F, -1.0F, 1.0F);
    out[1] = 0.0F;
    return true;
  }

  float y_f = start_value;
  double v = static_cast<double>(start_slope);
  const size_t n = out.size();

  for (size_t i = 0; i + 1u < n; ++i) {
    const double y = static_cast<double>(y_f);
    const size_t remaining = n - i;
    const double abs_y = std::abs(y);
    const double abs_v = std::abs(v);
    const double prod = v * y;

    const double slope_term = std::min(abs_v / 0.02, 1.0) * 0.2;
    const double diverging_term = (prod > 0.0) ? 0.35 : 0.0;
    const double intensity = std::min(abs_y * 0.65 + slope_term + diverging_term, 1.0);

    const double max_slope = 0.01 + 0.08 * intensity;
    const double desired_slope =
        std::clamp(-y / static_cast<double>(remaining), -max_slope, max_slope);
    double delta_v = desired_slope - v;

    if (prod > 0.0) {
      const double brake =
          abs_y * (0.25 + 0.75 * intensity) / static_cast<double>(remaining);
      delta_v += (y_f > 0.0F) ? -brake : brake;
    }

    const double base_accel = 0.002 + 0.014 * intensity;
    const double max_accel = ((remaining - 1u) < 4u ? 2.0 : 1.0) * base_accel;

    v = std::clamp(v + std::clamp(delta_v, -max_accel, max_accel), -max_slope, max_slope);
    const double y_next = y + v;

    const bool crossed_zero =
        (y_f > 0.0F && y_next <= 0.0) || (y_f < 0.0F && y_next >= 0.0);
    constexpr double kAmpStopThreshold = 1.0 / 16384.0;    // 0x3f10000000000000
    constexpr double kVelStopHeadroom = 1.0 / 32768.0;     // 0x3f00000000000000
    const bool settled =
        (std::abs(y_next) <= kAmpStopThreshold) && (std::abs(v) <= max_accel + kVelStopHeadroom);

    if (crossed_zero || settled) {
      std::fill(out.begin() + static_cast<ptrdiff_t>(i), out.end(), 0.0F);
      return true;
    }

    y_f = std::clamp(static_cast<float>(y_next), -1.0F, 1.0F);
    out[i] = y_f;
  }

  out[n - 1u] = 0.0F;
  return true;
}

bool AudioDsp::ApplyOnePoleLowpass(std::span<const float> in, int32_t sample_rate,
                                   double cutoff_hz, std::span<float> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.size() < 2u || sample_rate < 1 || !std::isfinite(cutoff_hz) || !(cutoff_hz > 0.0)) {
    return detail::ApplyOnePoleLowpassScalar(in, sample_rate, cutoff_hz, out);
  }

#if OPENPICO_AUDIO_ENABLE_AVX2
  if (in.size() >= 16u && CpuHasAvx2() && AllSamplesUnitFiniteAvx2(in.data(), in.size())) {
    const double dt = 1.0 / static_cast<double>(sample_rate);
    const double rc = 1.0 / (kTwoPi * cutoff_hz);
    const double alpha = dt / (dt + rc);
    ApplyOnePoleLowpassAvx2(in.data(), in.size(), alpha, out.data());
    return true;
  }
#endif
  return detail::ApplyOnePoleLowpassScalar(in, sample_rate, cutoff_hz, out);
}

bool AudioDsp::ApplyOnePoleHighpass(std::span<const float> in, int32_t sample_rate,
                                    double cutoff_hz, std::span<float> out) noexcept {
  if (out.size() < in.size()) {
    return false;
  }
  if (in.empty()) {
    return true;
  }
  if (in.size() < 2u || sample_rate < 1 || !std::isfinite(cutoff_hz) || !(cutoff_hz > 0.0)) {
    return detail::ApplyOnePoleHighpassScalar(in, sample_rate, cutoff_hz, out);
  }

#if OPENPICO_AUDIO_ENABLE_AVX2
  if (in.size() >= 16u && CpuHasAvx2() && AllSamplesUnitFiniteAvx2(in.data(), in.size())) {
    const double dt = 1.0 / static_cast<double>(sample_rate);
    const double rc = 1.0 / (kTwoPi * cutoff_hz);
    const double alpha = rc / (dt + rc);
    ApplyOnePoleHighpassAvx2(in.data(), in.size(), alpha, out.data());
    return true;
  }
#endif
  return detail::ApplyOnePoleHighpassScalar(in, sample_rate, cutoff_hz, out);
}

void SmoothMuteWorkspace::Reserve(size_t frames, size_t channels) {
  max_frames = frames;
  max_channels = channels;
  const size_t total = frames * channels;
  in_planar.assign(total, 0.0F);
  out_planar.assign(total, 0.0F);
  takeover.assign(frames, 0.0F);
  filtered.assign(frames, 0.0F);
}

// Reconstructed from ps_engine::audio_process::MergeInternal (kind=1, 0x1002dd27c, WP-6 §4.5).
// Uses pre-allocated workspace when provided for guaranteed zero heap allocations on RT threads.
bool AudioDsp::BuildProgressiveSlopeSmoothMuteSegment(std::span<const int16_t> prev_frame,
                                                      int32_t frames,
                                                      const AudioFrameFormat& format,
                                                      const SmoothMuteConfig& config,
                                                      std::span<int16_t> out,
                                                      int32_t* out_frames,
                                                      SmoothMuteWorkspace* workspace) {
  if (frames < 1 || format.sample_rate < 1 || format.channels < 1) {
    return false;
  }
  const size_t frames_u = static_cast<size_t>(frames);
  const size_t ch_u = static_cast<size_t>(format.channels);
  const size_t total_samples = frames_u * ch_u;
  if (prev_frame.size() < total_samples || out.size() < total_samples) {
    return false;
  }

  SmoothMuteWorkspace local_ws;
  SmoothMuteWorkspace* ws = workspace;
  if (ws == nullptr || ws->max_frames < frames_u || ws->max_channels < ch_u ||
      ws->in_planar.size() < total_samples || ws->out_planar.size() < total_samples ||
      ws->takeover.size() < frames_u || ws->filtered.size() < frames_u) {
    local_ws.Reserve(frames_u, ch_u);
    ws = &local_ws;
  }

  for (size_t f = 0; f < frames_u; ++f) {
    for (size_t ch = 0; ch < ch_u; ++ch) {
      ws->in_planar[ch * frames_u + f] = S16ToFloat(prev_frame[f * ch_u + ch]);
    }
  }

  std::span<float> takeover(ws->takeover.data(), frames_u);
  std::span<float> filtered(ws->filtered.data(), frames_u);

  for (size_t ch = 0; ch < ch_u; ++ch) {
    const std::span<const float> ch_in(ws->in_planar.data() + ch * frames_u, frames_u);
    const float last_val = ch_in[frames_u - 1u];
    const float last_slope =
        (frames_u >= 2u) ? (ch_in[frames_u - 1u] - ch_in[frames_u - 2u]) : 0.0F;

    const float abs_last = std::min(std::abs(last_val), 1.0F);
    const float slope_norm = std::min(std::abs(last_slope) / 0.02F, 1.0F);
    const float diverging = (last_val * last_slope > 0.0F) ? 0.4F : 0.0F;
    const float intensity = std::min(abs_last * 0.55F + slope_norm * 0.2F + diverging, 1.0F);

    // Adaptive ramp duration: 3.0 ms (quiet) down to 0.75 ms (high-energy / diverging).
    const double ramp_ms = 3.0 - 2.25 * static_cast<double>(intensity);
    const auto ramp_samples = static_cast<int32_t>(
        ramp_ms * static_cast<double>(format.sample_rate) / 1000.0 + 0.5);
    const size_t takeover_len = static_cast<size_t>(std::clamp(ramp_samples, 1, frames));

    std::fill(takeover.begin(), takeover.end(), 0.0F);
    if (!BuildProgressiveSlopeMuteTakeover(last_val, last_slope,
                                           std::span<float>(takeover.data(), takeover_len))) {
      return false;
    }

    std::span<const float> stage(takeover.data(), frames_u);
    if (config.enable_highpass) {
      if (!ApplyOnePoleHighpass(stage, format.sample_rate, config.highpass_cutoff_hz, filtered)) {
        return false;
      }
      stage = filtered;
      if (config.enable_lowpass) {
        if (!ApplyOnePoleLowpass(stage, format.sample_rate, config.lowpass_cutoff_hz, takeover)) {
          return false;
        }
        stage = takeover;
      }
    } else if (config.enable_lowpass) {
      if (!ApplyOnePoleLowpass(stage, format.sample_rate, config.lowpass_cutoff_hz, filtered)) {
        return false;
      }
      stage = filtered;
    }

    float* ch_out = ws->out_planar.data() + ch * frames_u;
    std::copy(stage.begin(), stage.end(), ch_out);
  }

  for (size_t f = 0; f < frames_u; ++f) {
    for (size_t ch = 0; ch < ch_u; ++ch) {
      out[f * ch_u + ch] = FloatToS16(ws->out_planar[ch * frames_u + f]);
    }
  }
  if (out_frames != nullptr) {
    *out_frames = frames;
  }
  return true;
}

}  // namespace openpico::media::audio
