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
  if (first_timestamp_ms_ == 0) {
    first_timestamp_ms_ = now;
  }
  last_timestamp_ms_ = now;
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
    ++full_energy_count_;
  }
  const auto level = GetEnergyLevel(peak);
  ++bucket_counts_[static_cast<size_t>(level)];
  ++frame_count_;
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
    ++full_energy_count_;
  }
  const auto level = GetEnergyLevel(peak);
  ++bucket_counts_[static_cast<size_t>(level)];
  ++frame_count_;
}

void AudioStatistic::InputMute(int64_t timestamp_ms) noexcept {
  UpdateTimestamps(timestamp_ms);
  ++bucket_counts_[static_cast<size_t>(AudioEnergyLevel::kSilent)];
  ++frame_count_;
}

void AudioStatistic::Reset() noexcept {
  frame_count_ = 0;
  bucket_counts_.fill(0);
  full_energy_count_ = 0;
  first_timestamp_ms_ = 0;
  last_timestamp_ms_ = 0;
}

uint64_t AudioStatistic::BucketCount(AudioEnergyLevel level) const noexcept {
  const auto idx = static_cast<size_t>(level);
  return (idx < bucket_counts_.size()) ? bucket_counts_[idx] : 0;
}

std::string AudioStatistic::ToString() const {
  if (frame_count_ == 0) {
    return "No frames";
  }

  std::ostringstream oss;
  oss << "Frames: " << frame_count_;
  if (first_timestamp_ms_ > 0 && last_timestamp_ms_ >= first_timestamp_ms_) {
    oss << ", Time: " << (last_timestamp_ms_ - first_timestamp_ms_) << "ms";
  }
  oss << " | ";

  const auto denom = static_cast<float>(frame_count_);
  for (size_t i = 0; i < bucket_counts_.size(); ++i) {
    const auto level = static_cast<AudioEnergyLevel>(i);
    const float pct = (static_cast<float>(bucket_counts_[i]) * 100.0F) / denom;
    oss << EnergyLevelLabel(level) << ": " << pct;
    if (i + 1u < bucket_counts_.size()) {
      oss << ", ";
    }
  }
  const float clip_pct = (static_cast<float>(full_energy_count_) * 100.0F) / denom;
  oss << ", FullEnerge: " << clip_pct;
  return oss.str();
}

}  // namespace openpico::media::audio
