#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include "openpico/base/rate_statistics.h"
#include "openpico/common/models.h"

namespace openpico::media::video {

// Sliding-window arithmetic mean matching ps_engine::AverageCalculator (0x1001d5088, 0x1001d5650).
class AverageCalculator {
 public:
  explicit AverageCalculator(int64_t window_ms = 1000) noexcept : window_ms_(window_ms) {}

  void Reset() noexcept;
  void Update(int64_t value, int64_t now_ms);

  // Returns floor(float(sum) / float(count)) over samples within window_ms_,
  // 0 if empty, or -1 (UINT64_MAX) on overflow.
  [[nodiscard]] int64_t GetAverageValue(int64_t now_ms);

 private:
  struct Sample {
    int64_t value = 0;
    int64_t timestamp_ms = 0;
  };

  void EraseOld(int64_t now_ms) noexcept;

  int64_t window_ms_ = 1000;
  std::deque<Sample> samples_;
  int64_t sum_ = 0;
  bool overflow_ = false;
};

// Complete output snapshot from VideoStreamStatsCalculator::GetStats (0x1001d53b8, WP-5 §5.7).
struct VideoStreamStatsSnapshot {
  uint32_t bitrate_kibps = 0;  // RateStatistics scale=7.8125f (bytes * 8 / 1024 / s)
  uint32_t fps = 0;
  int64_t avg_encode_ms = 0;
  int64_t avg_decode_ms = 0;
  int64_t avg_pre_encode_ms = 0;
  int64_t avg_gpu_render_ms = 0;
  int64_t avg_total_latency_ms = 0;

  bool has_latest_frame = false;
  uint32_t last_frame_index = 0;
  int64_t last_pre_encode_ms = 0;
  int64_t last_gpu_render_ms = 0;
  int64_t last_encode_ms = 0;
  int64_t last_total_ms = 0;

  [[nodiscard]] common::VideoStreamStats ToCommonStats() const noexcept;
};

// Thread-safe sliding 1000 ms video stream statistics calculator matching
// ps_engine::VideoStreamStatsCalculator (0x1001d4bc0..0x1001d5650, WP-5 §5.7).
class VideoStreamStatsCalculator {
 public:
  static constexpr int64_t kWindowMs = 1000;
  static constexpr float kBitrateScale = 7.8125F;  // 8000.0f / 1024.0f (0x40fa0000)
  static constexpr float kFpsScale = 1000.0F;      // 0x447a0000
  static constexpr int64_t kMaxSingleFrameBytes = 1024LL * 1024LL;  // 1 MiB (0x100000)

  VideoStreamStatsCalculator();

  void Reset();

  void InsertReceiveFrame(uint32_t frame_index, int64_t frame_size_bytes, int64_t pre_encode_ms,
                          int64_t encode_ms, int64_t gpu_render_ms, int64_t total_latency_ms,
                          int64_t now_ms = 0);

  void InsertDecodedFrame(int64_t decode_ms, int64_t now_ms = 0);

  [[nodiscard]] VideoStreamStatsSnapshot GetStats(bool use_recv_fps = true, int64_t now_ms = 0);

 private:
  mutable std::mutex mutex_;
  base::RateStatistics bitrate_stats_;
  base::RateStatistics recv_fps_stats_;
  base::RateStatistics decoded_fps_stats_;
  base::RateStatistics recv_fps_stats2_;

  AverageCalculator total_latency_avg_;
  AverageCalculator encode_avg_;
  AverageCalculator pre_encode_avg_;
  AverageCalculator gpu_render_avg_;
  AverageCalculator decode_avg_;

  uint32_t cached_bitrate_ = 0;
  uint32_t cached_fps_ = 0;
  int64_t cached_encode_ms_ = 0;
  int64_t cached_decode_ms_ = 0;
  int64_t cached_pre_encode_ms_ = 0;
  int64_t cached_gpu_render_ms_ = 0;
  int64_t cached_total_ms_ = 0;

  bool has_latest_frame_ = false;
  uint32_t last_frame_index_ = 0;
  int64_t last_pre_encode_ms_ = 0;
  int64_t last_gpu_render_ms_ = 0;
  int64_t last_encode_ms_ = 0;
  int64_t last_total_ms_ = 0;
};

// Sliding circular-window max inter-arrival jitter estimator matching
// ps_engine::PacketJitterEstimator (0x1002de61c..0x1002defbc, WP-5 §5.7).
class PacketJitterEstimator {
 public:
  static constexpr int64_t kResetDeltaMsThreshold = 301;   // 0x12D
  static constexpr int64_t kWarmupDeltaMsThreshold = 101;  // 0x65
  static constexpr int64_t kWarmupPacketLimit = 50;        // 0x32

  PacketJitterEstimator(int32_t window_packets, int32_t min_jitter_ms,
                        int32_t expected_interval_ms = 10);

  void Reset() noexcept;

  // Records a packet arrival at now_ms (if now_ms == 0, uses base::TimestampMs()).
  int64_t PacketArrived(int64_t now_ms = 0) noexcept;

  [[nodiscard]] int32_t GetJitterMs() const noexcept { return current_jitter_ms_; }
  [[nodiscard]] int64_t PacketCount() const noexcept { return packet_count_; }
  [[nodiscard]] int32_t ExpectedIntervalMs() const noexcept { return expected_interval_ms_; }

 private:
  struct Entry {
    int32_t delta_ms = 0;
    int64_t seq = 0;
  };

  void FindMaxJitterAndUpdateIndex() noexcept;

  std::vector<Entry> ring_;
  int32_t min_jitter_ms_ = 0;
  int32_t expected_interval_ms_ = 10;
  size_t max_index_ = 0;
  size_t write_index_ = 1;
  int64_t last_arrival_ms_ = 0;
  int64_t packet_count_ = 0;
  int32_t current_jitter_ms_ = 0;
};

}  // namespace openpico::media::video
