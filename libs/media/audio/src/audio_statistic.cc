#include "openpico/media/audio/audio_statistic.h"

#include <algorithm>
#include <cstring>
#include <sstream>

#include "openpico/base/time_util.h"

namespace openpico::media::audio {

std::string_view EnergyLevelLabel(AudioEnergyLevel level) noexcept {
  switch (level) {
    case AudioEnergyLevel::kSilent:
      return "Silent";
    case AudioEnergyLevel::kLevel0To60dB:
      return "0-60dB";
    case AudioEnergyLevel::kLevel60To40dB:
      return "60-40dB";
    case AudioEnergyLevel::kLevel40To20dB:
      return "40-20dB";
    case AudioEnergyLevel::kLevel20dBPlus:
      return "20dB+";
  }
  return "Unknown";
}

AudioStatistic::AudioStatistic(const AudioStatistic& other) noexcept {
  frame_count_.store(other.frame_count_.load(std::memory_order_relaxed),
                     std::memory_order_relaxed);
  for (size_t i = 0; i < bucket_counts_.size(); ++i) {
    bucket_counts_[i].store(other.bucket_counts_[i].load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
  }
  full_energy_count_.store(other.full_energy_count_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
  first_timestamp_ms_.store(other.first_timestamp_ms_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
  last_timestamp_ms_.store(other.last_timestamp_ms_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
}

AudioStatistic& AudioStatistic::operator=(const AudioStatistic& other) noexcept {
  if (this == &other) {
    return *this;
  }
  frame_count_.store(other.frame_count_.load(std::memory_order_relaxed),
                     std::memory_order_relaxed);
  for (size_t i = 0; i < bucket_counts_.size(); ++i) {
    bucket_counts_[i].store(other.bucket_counts_[i].load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
  }
  full_energy_count_.store(other.full_energy_count_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
  first_timestamp_ms_.store(other.first_timestamp_ms_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
  last_timestamp_ms_.store(other.last_timestamp_ms_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
  return *this;
}

AudioEnergyLevel AudioStatistic::GetEnergyLevel(int32_t peak_abs_sample) noexcept {
  if (peak_abs_sample < 1) {
    return AudioEnergyLevel::kSilent;
  }
  if (peak_abs_sample < kEnergyThreshold60dB) {
    return AudioEnergyLevel::kLevel0To60dB;
  }
  if (peak_abs_sample < kEnergyThreshold40dB) {
    return AudioEnergyLevel::kLevel60To40dB;
  }
  if (peak_abs_sample < kEnergyThreshold20dB) {
    return AudioEnergyLevel::kLevel40To20dB;
  }
  return AudioEnergyLevel::kLevel20dBPlus;
}

void AudioStatistic::UpdateTimestamps(int64_t timestamp_ms) noexcept {
  const int64_t now = (timestamp_ms >= 0) ? timestamp_ms : base::TimestampMs();
  int64_t expected = 0;
  (void)first_timestamp_ms_.compare_exchange_strong(expected, now, std::memory_order_relaxed);
  last_timestamp_ms_.store(now, std::memory_order_relaxed);
}

void AudioStatistic::InputAudio(std::span<const std::byte> pcm_s16le,
                                int64_t timestamp_ms) noexcept {
  if (pcm_s16le.empty()) {
    return;
  }
  UpdateTimestamps(timestamp_ms);
  if (pcm_s16le.size() < sizeof(int16_t)) {
    return;
  }

  const size_t sample_count = pcm_s16le.size() / sizeof(int16_t);
  int32_t peak = 0;
  for (size_t i = 0; i < sample_count; ++i) {
    int16_t sample = 0;
    std::memcpy(&sample, pcm_s16le.data() + i * sizeof(int16_t), sizeof(int16_t));
    const int32_t val = static_cast<int32_t>(sample);
    const int32_t abs_val = (val >= 0) ? val : -val;
    peak = std::max(peak, abs_val);
  }

  if (peak >= kFullEnergyThreshold) {
    full_energy_count_.fetch_add(1, std::memory_order_relaxed);
  }
  const auto level = GetEnergyLevel(peak);
  bucket_counts_[static_cast<size_t>(level)].fetch_add(1, std::memory_order_relaxed);
  frame_count_.fetch_add(1, std::memory_order_relaxed);
}

void AudioStatistic::InputAudio(std::span<const int16_t> samples, int64_t timestamp_ms) noexcept {
  if (samples.empty()) {
    return;
  }
  UpdateTimestamps(timestamp_ms);

  int32_t peak = 0;
  for (const int16_t sample : samples) {
    const int32_t val = static_cast<int32_t>(sample);
    const int32_t abs_val = (val >= 0) ? val : -val;
    peak = std::max(peak, abs_val);
  }

  if (peak >= kFullEnergyThreshold) {
    full_energy_count_.fetch_add(1, std::memory_order_relaxed);
  }
  const auto level = GetEnergyLevel(peak);
  bucket_counts_[static_cast<size_t>(level)].fetch_add(1, std::memory_order_relaxed);
  frame_count_.fetch_add(1, std::memory_order_relaxed);
}

void AudioStatistic::InputMute(int64_t timestamp_ms) noexcept {
  UpdateTimestamps(timestamp_ms);
  bucket_counts_[static_cast<size_t>(AudioEnergyLevel::kSilent)].fetch_add(
      1, std::memory_order_relaxed);
  frame_count_.fetch_add(1, std::memory_order_relaxed);
}

void AudioStatistic::Reset() noexcept {
  frame_count_.store(0, std::memory_order_relaxed);
  for (auto& bucket : bucket_counts_) {
    bucket.store(0, std::memory_order_relaxed);
  }
  full_energy_count_.store(0, std::memory_order_relaxed);
  first_timestamp_ms_.store(0, std::memory_order_relaxed);
  last_timestamp_ms_.store(0, std::memory_order_relaxed);
}

uint64_t AudioStatistic::BucketCount(AudioEnergyLevel level) const noexcept {
  const auto idx = static_cast<size_t>(level);
  return (idx < bucket_counts_.size()) ? bucket_counts_[idx].load(std::memory_order_relaxed) : 0;
}

std::string AudioStatistic::ToString() const {
  const uint64_t frames = frame_count_.load(std::memory_order_relaxed);
  if (frames == 0) {
    return "No frames";
  }

  const int64_t first_ms = first_timestamp_ms_.load(std::memory_order_relaxed);
  const int64_t last_ms = last_timestamp_ms_.load(std::memory_order_relaxed);
  const uint64_t full_energy = full_energy_count_.load(std::memory_order_relaxed);

  std::ostringstream oss;
  oss << "Frames: " << frames;
  if (first_ms > 0 && last_ms >= first_ms) {
    oss << ", Time: " << (last_ms - first_ms) << "ms";
  }
  oss << " | ";

  const auto denom = static_cast<float>(frames);
  for (size_t i = 0; i < bucket_counts_.size(); ++i) {
    const auto level = static_cast<AudioEnergyLevel>(i);
    const uint64_t count = bucket_counts_[i].load(std::memory_order_relaxed);
    const float pct = (static_cast<float>(count) * 100.0F) / denom;
    oss << EnergyLevelLabel(level) << ": " << pct;
    if (i + 1u < bucket_counts_.size()) {
      oss << ", ";
    }
  }
  const float clip_pct = (static_cast<float>(full_energy) * 100.0F) / denom;
  oss << ", FullEnerge: " << clip_pct;
  return oss.str();
}

}  // namespace openpico::media::audio
