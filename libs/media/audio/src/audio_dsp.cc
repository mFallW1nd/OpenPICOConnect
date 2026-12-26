#include "openpico/media/audio/audio_dsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <vector>

#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi_v<double>;
constexpr float kPiF = std::numbers::pi_v<float>;

inline float SanitizeUnitFloat(float sample) noexcept {
  return std::isfinite(sample) ? std::clamp(sample, -1.0F, 1.0F) : 0.0F;
}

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
  for (size_t i = 0; i < fade_len; ++i) {
    const float w =
        (fade_len == 1u) ? 1.0F : static_cast<float>(i) / static_cast<float>(fade_len - 1u);
    const float s = S16ToFloat(out[i]) * w;
    out[i] = FloatToS16(s);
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
  for (size_t i = 0; i < fade_len; ++i) {
    float w = 1.0F;
    if (fade_len > 1u) {
      const float phase = kPiF * static_cast<float>(i) / static_cast<float>(fade_len - 1u);
      w = 0.5F - 0.5F * std::cos(phase);
    }
    const float s = S16ToFloat(out[i]) * w;
    out[i] = FloatToS16(s);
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

  for (size_t ch = 0; ch < ch_u; ++ch) {
    for (size_t f = 0; f < frames_u; ++f) {
      const float w =
          (frames_u == 1u) ? 1.0F : static_cast<float>(f) / static_cast<float>(frames_u - 1u);
      const size_t idx = f * ch_u + ch;
      const float mixed = S16ToFloat(prev[idx]) * (1.0F - w) + S16ToFloat(curr[idx]) * w;
      out[idx] = FloatToS16(mixed);
    }
  }
  return true;
}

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

  for (size_t ch = 0; ch < ch_u; ++ch) {
    for (size_t f = 0; f < frames_u; ++f) {
      float w = 1.0F;
      if (frames_u > 1u) {
        const float phase = kPiF * static_cast<float>(f) / static_cast<float>(frames_u - 1u);
        w = 0.5F - 0.5F * std::cos(phase);
      }
      const size_t idx = f * ch_u + ch;
      const float mixed = S16ToFloat(prev[idx]) * (1.0F - w) + S16ToFloat(curr[idx]) * w;
      out[idx] = FloatToS16(mixed);
    }
  }
  return true;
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
    for (size_t i = 0; i < in.size(); ++i) {
      out[i] = SanitizeUnitFloat(in[i]);
    }
    return true;
  }

  const double dt = 1.0 / static_cast<double>(sample_rate);
  const double rc = 1.0 / (kTwoPi * cutoff_hz);
  const double alpha = dt / (dt + rc);

  float prev_y = SanitizeUnitFloat(in[0]);
  out[0] = prev_y;
  for (size_t i = 1; i < in.size(); ++i) {
    const double y_d = static_cast<double>(prev_y);
    const double x_d = static_cast<double>(SanitizeUnitFloat(in[i]));
    prev_y = std::clamp(static_cast<float>(y_d + alpha * (x_d - y_d)), -1.0F, 1.0F);
    out[i] = prev_y;
  }
  return true;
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
    for (size_t i = 0; i < in.size(); ++i) {
      out[i] = SanitizeUnitFloat(in[i]);
    }
    return true;
  }

  const double dt = 1.0 / static_cast<double>(sample_rate);
  const double rc = 1.0 / (kTwoPi * cutoff_hz);
  const double alpha = rc / (dt + rc);

  const float x0 = SanitizeUnitFloat(in[0]);
  out[0] = x0;
  double prev_y = static_cast<double>(x0);
  double prev_x = static_cast<double>(x0);

  for (size_t i = 1; i < in.size(); ++i) {
    const double x_d = static_cast<double>(SanitizeUnitFloat(in[i]));
    prev_y = alpha * (prev_y + x_d - prev_x);
    prev_x = x_d;
    out[i] = std::clamp(static_cast<float>(prev_y), -1.0F, 1.0F);
  }
  return true;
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
