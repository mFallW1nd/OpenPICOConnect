#pragma once

#include <cstdint>
#include <deque>
#include <limits>
#include <optional>

namespace openpico::base {

// Sliding-window rate estimator matching upstream ps_base::RateStatistics (WP-2 §7.3).
// Example scales: 8000.0f for bps over ms (bytes * 8 * 1000 / ms),
// 7.8125f (1000 / 128) for kbps over ms in WP-5 VideoStreamStatsCalculator.
class RateStatistics {
 public:
  static constexpr uint64_t kInvalidRate = std::numeric_limits<uint64_t>::max();

  RateStatistics(int64_t max_window_size_ms, float scale);

  void Reset();
  void Update(int64_t count, int64_t now_ms);

  [[nodiscard]] std::optional<uint64_t> Rate(int64_t now_ms);
  [[nodiscard]] uint64_t RateOrSentinel(int64_t now_ms);

  [[nodiscard]] bool SetWindowSize(int64_t window_size_ms, int64_t now_ms);

  [[nodiscard]] int64_t AccumulatedCount() const noexcept { return accumulated_count_; }
  [[nodiscard]] int32_t NumSamples() const noexcept { return num_samples_; }
  [[nodiscard]] int64_t CurrentWindowSizeMs() const noexcept { return current_window_size_ms_; }

 private:
  struct Bucket {
    int64_t sum = 0;
    int32_t num_samples = 0;
    int64_t timestamp_ms = 0;
  };

  void EraseOld(int64_t now_ms);

  std::deque<Bucket> buckets_;
  int64_t accumulated_count_ = 0;
  int64_t first_timestamp_ms_ = -1;
  bool overflow_ = false;
  int32_t num_samples_ = 0;
  float scale_ = 1.0F;
  int64_t max_window_size_ms_ = 0;
  int64_t current_window_size_ms_ = 0;
};

}  // namespace openpico::base
