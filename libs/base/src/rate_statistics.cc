#include "openpico/base/rate_statistics.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace openpico::base {

namespace {
// Float representation of 2^63 (0x5f000000 in IEEE-754) matching upstream overflow guard.
constexpr float kMaxRateFloat = 9223372036854775808.0F;
}  // namespace

RateStatistics::RateStatistics(int64_t max_window_size_ms, float scale)
    : scale_(scale),
      max_window_size_ms_(max_window_size_ms),
      current_window_size_ms_(max_window_size_ms) {}

void RateStatistics::Reset() {
  buckets_.clear();
  accumulated_count_ = 0;
  first_timestamp_ms_ = -1;
  overflow_ = false;
  num_samples_ = 0;
}

void RateStatistics::Update(int64_t count, int64_t now_ms) {
  if (count < 0) {
    return;
  }
  EraseOld(now_ms);

  if (first_timestamp_ms_ == -1 || num_samples_ == 0) {
    first_timestamp_ms_ = now_ms;
  }

  if (std::numeric_limits<int64_t>::max() - count < accumulated_count_) {
    overflow_ = true;
    return;
  }
  accumulated_count_ += count;
  ++num_samples_;

  if (!buckets_.empty() && buckets_.back().timestamp_ms == now_ms) {
    buckets_.back().sum += count;
    ++buckets_.back().num_samples;
  } else {
    buckets_.push_back(Bucket{
        .sum = count,
        .num_samples = 1,
        .timestamp_ms = now_ms,
    });
  }
}

std::optional<uint64_t> RateStatistics::Rate(int64_t now_ms) {
  EraseOld(now_ms);

  if (overflow_ || num_samples_ == 0 || first_timestamp_ms_ < 0) {
    return std::nullopt;
  }

  int64_t active_window_size = now_ms - first_timestamp_ms_ + 1;
  if (active_window_size <= 0) {
    return std::nullopt;
  }
  if (num_samples_ == 1 && active_window_size <= 1) {
    // Matches WebRTC / upstream RateStatistics behavior: require either >=2 samples
    // or >1ms span when window is full; if single sample at t=0, use full window if >0.
    active_window_size = current_window_size_ms_;
  } else if (active_window_size < current_window_size_ms_) {
    // Keep elapsed window while ramping up.
  } else {
    active_window_size = current_window_size_ms_;
  }

  if (active_window_size <= 0) {
    return std::nullopt;
  }

  const float scale_per_ms = scale_ / static_cast<float>(active_window_size);
  const float rate_f = static_cast<float>(accumulated_count_) * scale_per_ms + 0.5F;
  if (!std::isfinite(rate_f) || rate_f < 0.0F || rate_f >= kMaxRateFloat) {
    overflow_ = true;
    return std::nullopt;
  }
  return static_cast<uint64_t>(rate_f);
}

uint64_t RateStatistics::RateOrSentinel(int64_t now_ms) {
  const auto rate = Rate(now_ms);
  return rate.has_value() ? *rate : kInvalidRate;
}

bool RateStatistics::SetWindowSize(int64_t window_size_ms, int64_t now_ms) {
  if (window_size_ms <= 0 || window_size_ms > max_window_size_ms_) {
    return false;
  }
  current_window_size_ms_ = window_size_ms;
  EraseOld(now_ms);
  return true;
}

void RateStatistics::EraseOld(int64_t now_ms) {
  const int64_t cutoff = now_ms - current_window_size_ms_;
  while (!buckets_.empty() && buckets_.front().timestamp_ms <= cutoff) {
    accumulated_count_ -= buckets_.front().sum;
    num_samples_ -= buckets_.front().num_samples;
    buckets_.pop_front();
  }
  if (num_samples_ <= 0) {
    accumulated_count_ = 0;
    num_samples_ = 0;
    if (!buckets_.empty()) {
      buckets_.clear();
    }
    first_timestamp_ms_ = -1;
    overflow_ = false;
  } else if (!buckets_.empty() && first_timestamp_ms_ <= cutoff) {
    first_timestamp_ms_ = cutoff + 1;
  }
}

}  // namespace openpico::base
