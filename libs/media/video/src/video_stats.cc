#include "openpico/media/video/video_stats.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "openpico/base/time_util.h"

namespace openpico::media::video {

namespace {

int64_t ResolveNowMs(int64_t now_ms) noexcept {
  return (now_ms > 0) ? now_ms : base::TimestampMs();
}

}  // namespace

void AverageCalculator::Reset() noexcept {
  samples_.clear();
  sum_ = 0;
  overflow_ = false;
}

void AverageCalculator::EraseOld(int64_t now_ms) noexcept {
  const int64_t cutoff =
      (now_ms > std::numeric_limits<int64_t>::min() + window_ms_)
          ? (now_ms - window_ms_)
          : std::numeric_limits<int64_t>::min();
  while (!samples_.empty() && samples_.front().timestamp_ms < cutoff) {
    if (!overflow_) {
      sum_ -= samples_.front().value;
    }
    samples_.pop_front();
  }
  if (samples_.empty()) {
    sum_ = 0;
    overflow_ = false;
  }
}

void AverageCalculator::Update(int64_t value, int64_t now_ms) {
  EraseOld(now_ms);
  if (!overflow_) {
    if ((value > 0 && sum_ > std::numeric_limits<int64_t>::max() - value) ||
        (value < 0 && sum_ < std::numeric_limits<int64_t>::min() - value)) {
      overflow_ = true;
    } else {
      sum_ += value;
    }
  }
  samples_.push_back(Sample{value, now_ms});
}

int64_t AverageCalculator::GetAverageValue(int64_t now_ms) {
  EraseOld(now_ms);
  if (overflow_) return -1;
  if (samples_.empty()) return 0;
  const float mean =
      static_cast<float>(sum_) / static_cast<float>(samples_.size());
  return static_cast<int64_t>(std::floor(mean));
}

common::VideoStreamStats VideoStreamStatsSnapshot::ToCommonStats() const noexcept {
  common::VideoStreamStats out{};
  out.bitrate_kbps = bitrate_kibps;
  out.frame_rate = fps;
  out.encode_time_cost_ns = avg_encode_ms * 1000000LL;
  out.decode_time_cost_ns = avg_decode_ms * 1000000LL;
  out.capture_time_cost_ns = avg_pre_encode_ms * 1000000LL;
  out.gpu_render_cost_ns = avg_gpu_render_ms * 1000000LL;
  out.total_time_cost_ns = avg_total_latency_ms * 1000000LL;
  return out;
}

VideoStreamStatsCalculator::VideoStreamStatsCalculator()
    : bitrate_stats_(kWindowMs, kBitrateScale),
      recv_fps_stats_(kWindowMs, kFpsScale),
      decoded_fps_stats_(kWindowMs, kFpsScale),
      recv_fps_stats2_(kWindowMs, kFpsScale),
      total_latency_avg_(kWindowMs),
      encode_avg_(kWindowMs),
      pre_encode_avg_(kWindowMs),
      gpu_render_avg_(kWindowMs),
      decode_avg_(kWindowMs) {}

void VideoStreamStatsCalculator::Reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  bitrate_stats_.Reset();
  recv_fps_stats_.Reset();
  decoded_fps_stats_.Reset();
  recv_fps_stats2_.Reset();
  total_latency_avg_.Reset();
  encode_avg_.Reset();
  pre_encode_avg_.Reset();
  gpu_render_avg_.Reset();
  decode_avg_.Reset();

  cached_bitrate_ = 0U;
  cached_fps_ = 0U;
  cached_encode_ms_ = 0;
  cached_decode_ms_ = 0;
  cached_pre_encode_ms_ = 0;
  cached_gpu_render_ms_ = 0;
  cached_total_ms_ = 0;

  has_latest_frame_ = false;
  last_frame_index_ = 0U;
  last_pre_encode_ms_ = 0;
  last_gpu_render_ms_ = 0;
  last_encode_ms_ = 0;
  last_total_ms_ = 0;
}

void VideoStreamStatsCalculator::InsertReceiveFrame(uint32_t frame_index, int64_t frame_size_bytes,
                                                    int64_t pre_encode_ms, int64_t encode_ms,
                                                    int64_t gpu_render_ms,
                                                    int64_t total_latency_ms, int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  const int64_t clamped_bytes = std::clamp<int64_t>(frame_size_bytes, 0, kMaxSingleFrameBytes);

  std::lock_guard<std::mutex> lock(mutex_);
  bitrate_stats_.Update(clamped_bytes, ts_ms);
  recv_fps_stats_.Update(1, ts_ms);
  recv_fps_stats2_.Update(1, ts_ms);

  pre_encode_avg_.Update(pre_encode_ms, ts_ms);
  encode_avg_.Update(encode_ms, ts_ms);
  gpu_render_avg_.Update(gpu_render_ms, ts_ms);
  total_latency_avg_.Update(total_latency_ms, ts_ms);

  has_latest_frame_ = true;
  last_frame_index_ = frame_index;
  last_pre_encode_ms_ = pre_encode_ms;
  last_gpu_render_ms_ = gpu_render_ms;
  last_encode_ms_ = encode_ms;
  last_total_ms_ = total_latency_ms;
}

void VideoStreamStatsCalculator::InsertDecodedFrame(int64_t decode_ms, int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  std::lock_guard<std::mutex> lock(mutex_);
  decoded_fps_stats_.Update(1, ts_ms);
  decode_avg_.Update(decode_ms, ts_ms);
}

VideoStreamStatsSnapshot VideoStreamStatsCalculator::GetStats(bool use_recv_fps, int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  std::lock_guard<std::mutex> lock(mutex_);

  if (const auto br = bitrate_stats_.Rate(ts_ms); br.has_value()) {
    cached_bitrate_ = static_cast<uint32_t>(*br);
  }
  const auto fps_opt =
      use_recv_fps ? recv_fps_stats2_.Rate(ts_ms) : decoded_fps_stats_.Rate(ts_ms);
  if (fps_opt.has_value()) {
    cached_fps_ = static_cast<uint32_t>(*fps_opt);
  }

  auto refresh_positive = [](AverageCalculator& calc, int64_t now, int64_t* cached) {
    const int64_t val = calc.GetAverageValue(now);
    if (val > 0) *cached = val;
  };
  refresh_positive(encode_avg_, ts_ms, &cached_encode_ms_);
  refresh_positive(decode_avg_, ts_ms, &cached_decode_ms_);
  refresh_positive(pre_encode_avg_, ts_ms, &cached_pre_encode_ms_);
  refresh_positive(gpu_render_avg_, ts_ms, &cached_gpu_render_ms_);
  refresh_positive(total_latency_avg_, ts_ms, &cached_total_ms_);

  VideoStreamStatsSnapshot snap{};
  snap.bitrate_kibps = cached_bitrate_;
  snap.fps = cached_fps_;
  snap.avg_encode_ms = cached_encode_ms_;
  snap.avg_decode_ms = cached_decode_ms_;
  snap.avg_pre_encode_ms = cached_pre_encode_ms_;
  snap.avg_gpu_render_ms = cached_gpu_render_ms_;
  snap.avg_total_latency_ms = cached_total_ms_;
  snap.has_latest_frame = has_latest_frame_;
  snap.last_frame_index = last_frame_index_;
  snap.last_pre_encode_ms = last_pre_encode_ms_;
  snap.last_gpu_render_ms = last_gpu_render_ms_;
  snap.last_encode_ms = last_encode_ms_;
  snap.last_total_ms = last_total_ms_;
  return snap;
}

PacketJitterEstimator::PacketJitterEstimator(int32_t window_packets, int32_t min_jitter_ms,
                                             int32_t expected_interval_ms)
    : ring_(static_cast<size_t>(std::max<int32_t>(1, window_packets)) + 1U),
      min_jitter_ms_(std::max<int32_t>(0, min_jitter_ms)),
      expected_interval_ms_(std::max<int32_t>(1, expected_interval_ms)),
      current_jitter_ms_(std::max<int32_t>(0, min_jitter_ms)) {}

void PacketJitterEstimator::Reset() noexcept {
  for (Entry& e : ring_) {
    e = Entry{};
  }
  max_index_ = 0U;
  write_index_ = 1U % ring_.size();
  last_arrival_ms_ = 0;
  packet_count_ = 0;
  current_jitter_ms_ = min_jitter_ms_;
}

void PacketJitterEstimator::FindMaxJitterAndUpdateIndex() noexcept {
  int32_t best = min_jitter_ms_;
  size_t best_idx = 0U;
  for (size_t i = 0U; i < ring_.size(); ++i) {
    if (ring_[i].seq > 0 && ring_[i].delta_ms >= best) {
      best = ring_[i].delta_ms;
      best_idx = i;
    }
  }
  max_index_ = best_idx;
  current_jitter_ms_ = best;
}

int64_t PacketJitterEstimator::PacketArrived(int64_t now_ms) noexcept {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  if (packet_count_ == 0) {
    last_arrival_ms_ = ts_ms;
    packet_count_ = 1;
    current_jitter_ms_ = min_jitter_ms_;
    return 0;
  }

  const int64_t delta_ms = std::max<int64_t>(0, ts_ms - last_arrival_ms_);
  last_arrival_ms_ = ts_ms;

  // Complete reset on large gap (>= 301 ms, WP-5 §5.7).
  if (delta_ms >= kResetDeltaMsThreshold) {
    Reset();
    last_arrival_ms_ = ts_ms;
    packet_count_ = 1;
    return delta_ms;
  }

  ++packet_count_;

  // Discard warmup spikes >= 101 ms during first 50 packets (WP-5 §5.7).
  if (delta_ms >= kWarmupDeltaMsThreshold && packet_count_ <= kWarmupPacketLimit) {
    return delta_ms;
  }

  const int32_t delta_i32 = static_cast<int32_t>(
      std::min<int64_t>(delta_ms, std::numeric_limits<int32_t>::max()));
  const size_t slot = write_index_;
  ring_[slot] = Entry{delta_i32, packet_count_};
  write_index_ = (write_index_ + 1U) % ring_.size();

  if (delta_i32 >= current_jitter_ms_) {
    current_jitter_ms_ = std::max(delta_i32, min_jitter_ms_);
    max_index_ = slot;
  } else if (slot == max_index_) {
    FindMaxJitterAndUpdateIndex();
  }
  return delta_ms;
}

}  // namespace openpico::media::video
