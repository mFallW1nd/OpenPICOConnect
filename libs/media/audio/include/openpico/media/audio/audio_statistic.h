#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace openpico::media::audio {

// Exact 5-bucket peak-amplitude classification verified in ps_engine::AudioStatistic (WP-6 §4.6).
enum class AudioEnergyLevel : uint32_t {
  kSilent = 0,         // peak == 0
  kLevel0To60dB = 1,   // 1 .. 33 (< 0x22)
  kLevel60To40dB = 2,  // 34 .. 328 (0x22 .. 0x148)
  kLevel40To20dB = 3,  // 329 .. 3277 (0x149 .. 0xccd)
  kLevel20dBPlus = 4,  // >= 3278 (>= 0xcce)
};

inline constexpr int32_t kEnergyThreshold60dB = 0x22;   // 34
inline constexpr int32_t kEnergyThreshold40dB = 0x149;  // 329
inline constexpr int32_t kEnergyThreshold20dB = 0xcce;  // 3278
inline constexpr int32_t kFullEnergyThreshold = 0x7fff;  // 32767 (clipping)

[[nodiscard]] std::string_view EnergyLevelLabel(AudioEnergyLevel level) noexcept;

class AudioStatistic {
 public:
  AudioStatistic() = default;
  AudioStatistic(const AudioStatistic& other) noexcept;
  AudioStatistic& operator=(const AudioStatistic& other) noexcept;

  [[nodiscard]] static AudioEnergyLevel GetEnergyLevel(int32_t peak_abs_sample) noexcept;

  void InputAudio(std::span<const std::byte> pcm_s16le, int64_t timestamp_ms = -1) noexcept;
  void InputAudio(std::span<const int16_t> samples, int64_t timestamp_ms = -1) noexcept;
  void InputMute(int64_t timestamp_ms = -1) noexcept;

  void Reset() noexcept;

  [[nodiscard]] uint64_t FrameCount() const noexcept {
    return frame_count_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t BucketCount(AudioEnergyLevel level) const noexcept;
  [[nodiscard]] uint64_t FullEnergyCount() const noexcept {
    return full_energy_count_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] int64_t FirstTimestampMs() const noexcept {
    return first_timestamp_ms_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] int64_t LastTimestampMs() const noexcept {
    return last_timestamp_ms_.load(std::memory_order_relaxed);
  }

  // Matches ps_engine::AudioStatistic::ToString formatting (WP-6 §4.6).
  [[nodiscard]] std::string ToString() const;

 private:
  void UpdateTimestamps(int64_t timestamp_ms) noexcept;

  std::atomic<uint64_t> frame_count_{0};
  std::array<std::atomic<uint64_t>, 5> bucket_counts_{};
  std::atomic<uint64_t> full_energy_count_{0};
  std::atomic<int64_t> first_timestamp_ms_{0};
  std::atomic<int64_t> last_timestamp_ms_{0};
};

}  // namespace openpico::media::audio
