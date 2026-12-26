#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace openpico::media::audio {

// Exact parameters matching ps_engine::audio_process (WP-6 §4.5, g_10040d290).
struct AudioFrameFormat {
  int32_t sample_rate = 48000;
  int32_t channels = 2;
};

struct SmoothMuteConfig {
  bool enable_highpass = true;
  bool enable_lowpass = false;
  double highpass_cutoff_hz = 50.0;
  double lowpass_cutoff_hz = 8000.0;
};

// Pre-allocated scratch workspace enabling zero-allocation RT smooth-mute synthesis.
struct SmoothMuteWorkspace {
  std::vector<float> in_planar;
  std::vector<float> out_planar;
  std::vector<float> takeover;
  std::vector<float> filtered;
  size_t max_frames = 0;
  size_t max_channels = 0;

  void Reserve(size_t frames, size_t channels);
};

// Clean-room implementation of ps_engine::audio_process Int16 click/glitch concealment DSP.
// Note: Upstream contains NO AGC, AEC, noise suppression, or resampler.
class AudioDsp {
 public:
  // Linear ramp fade-in over the first min(fade_samples, in.size()) samples.
  static bool ApplyLinearFadeIn(std::span<const int16_t> in, int32_t fade_samples,
                                std::span<int16_t> out) noexcept;

  // Hann half-window fade-in: w[i] = 0.5 - 0.5 * cos(pi * i / (N - 1)).
  static bool ApplyTrigWindowFadeIn(std::span<const int16_t> in, int32_t fade_samples,
                                    std::span<int16_t> out) noexcept;

  // Per-channel linear crossfade from prev to curr over the first fade_frames frames.
  static bool CrossfadePrefixLinearForLossPacket(std::span<const int16_t> prev,
                                                 std::span<const int16_t> curr,
                                                 int32_t fade_frames, int32_t channels,
                                                 std::span<int16_t> out) noexcept;

  // Per-channel Hann crossfade from prev to curr over the first fade_frames frames.
  static bool CrossfadePrefixTrigWindowForLossPacket(std::span<const int16_t> prev,
                                                     std::span<const int16_t> curr,
                                                     int32_t fade_frames, int32_t channels,
                                                     std::span<int16_t> out) noexcept;

  // Adaptive progressive-slope decay from (start_value, start_slope) smoothly to 0.0.
  static bool BuildProgressiveSlopeMuteTakeover(float start_value, float start_slope,
                                                std::span<float> out) noexcept;

  // Builds a click-free mute segment continuing from prev_frame (0.75..3.0 ms adaptive ramp +
  // optional 50 Hz 1-pole HPF and 8000 Hz 1-pole LPF). Pass a pre-reserved workspace for
  // guaranteed zero heap allocations on RT audio threads.
  static bool BuildProgressiveSlopeSmoothMuteSegment(std::span<const int16_t> prev_frame,
                                                     int32_t frames,
                                                     const AudioFrameFormat& format,
                                                     const SmoothMuteConfig& config,
                                                     std::span<int16_t> out,
                                                     int32_t* out_frames = nullptr,
                                                     SmoothMuteWorkspace* workspace = nullptr);

  // 1-pole RC IIR high-pass filter: rc = 1 / (2*pi*fc), alpha = rc / (dt + rc).
  static bool ApplyOnePoleHighpass(std::span<const float> in, int32_t sample_rate,
                                   double cutoff_hz, std::span<float> out) noexcept;

  // 1-pole RC IIR low-pass filter: rc = 1 / (2*pi*fc), alpha = dt / (dt + rc).
  static bool ApplyOnePoleLowpass(std::span<const float> in, int32_t sample_rate,
                                  double cutoff_hz, std::span<float> out) noexcept;
};

namespace detail {
// Exact scalar reference DSP paths (used on non-x86_64 / ARM64 and exposed for AVX2 parity tests).
bool CrossfadePrefixTrigScalar(std::span<const int16_t> prev, std::span<const int16_t> curr,
                               int32_t fade_frames, int32_t channels,
                               std::span<int16_t> out) noexcept;
bool ApplyOnePoleLowpassScalar(std::span<const float> in, int32_t sample_rate, double cutoff_hz,
                               std::span<float> out) noexcept;
bool ApplyOnePoleHighpassScalar(std::span<const float> in, int32_t sample_rate, double cutoff_hz,
                                std::span<float> out) noexcept;
}  // namespace detail

}  // namespace openpico::media::audio
