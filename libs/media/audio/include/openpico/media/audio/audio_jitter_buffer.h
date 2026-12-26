#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "openpico/common/models.h"
#include "openpico/media/audio/audio_dsp.h"
#include "openpico/media/audio/audio_statistic.h"

namespace openpico::media::audio {

// Injectable monotonic millisecond clock (defaults to openpico::base::TimestampMs).
using AudioClockFn = std::function<int64_t()>;

inline constexpr uint32_t kMinAudioSampleRateHz = 8000u;
inline constexpr uint32_t kMaxAudioSampleRateHz = 384000u;
inline constexpr uint32_t kMinAudioChannels = 1u;
inline constexpr uint32_t kMaxAudioChannels = 8u;
inline constexpr uint32_t kMinJitterBufferMs = 1u;
inline constexpr uint32_t kMaxJitterBufferMs = 10000u;

[[nodiscard]] constexpr bool IsValidPcmCodecConfig(
    const common::AudioCodecConfig& cfg) noexcept {
  if (cfg.codec_type != common::AudioCodecType::kPcm) {
    return false;
  }
  if (cfg.sample_rate < kMinAudioSampleRateHz || cfg.sample_rate > kMaxAudioSampleRateHz) {
    return false;
  }
  if (cfg.channels < kMinAudioChannels || cfg.channels > kMaxAudioChannels) {
    return false;
  }
  return cfg.sample_depth == 8u || cfg.sample_depth == 16u || cfg.sample_depth == 24u ||
         cfg.sample_depth == 32u;
}

[[nodiscard]] common::AudioCodecConfig DefaultPcmCodecConfig() noexcept;

// Exact clean-room port of ps_engine::PacketJitterEstimator (WP-6 §4.4, ps_server 0x1002de61c).
class PacketJitterEstimator {
 public:
  static constexpr int32_t kStallResetThresholdMs = 301;    // 0x12d
  static constexpr int32_t kWarmupSpikeThresholdMs = 101;   // 0x65
  static constexpr uint64_t kWarmupMaxPacketCount = 50;     // 0x32

  PacketJitterEstimator(int32_t window_size, int32_t min_jitter_ms, int32_t expected_interval_ms,
                        AudioClockFn clock_fn = {});

  void PacketArrived() noexcept;
  inline void PacketArrivedAt(int64_t now_ms) noexcept {
    if (!has_last_arrival_) [[unlikely]] {
      last_arrival_ms_ = now_ms;
      has_last_arrival_ = true;
      ++packet_count_;
      return;
    }

    const int64_t delta64 = now_ms - last_arrival_ms_;
    last_arrival_ms_ = now_ms;

    // Single unsigned comparison catches both negative backward jumps and >= 301 ms stalls.
    if (static_cast<uint64_t>(delta64) >= static_cast<uint64_t>(kStallResetThresholdMs))
        [[unlikely]] {
      if (delta64 >= kStallResetThresholdMs) {
        Reset();
        last_arrival_ms_ = now_ms;
        has_last_arrival_ = true;
        ++packet_count_;
      }
      return;
    }

    ++packet_count_;

    if (packet_count_ <= kWarmupMaxPacketCount) [[unlikely]] {
      if (delta64 >= kWarmupSpikeThresholdMs) {
        return;
      }
    }

    const int32_t d32 = static_cast<int32_t>(delta64);

    // O(1) amortized sliding-window maximum via fixed-capacity circular monotonic deque.
    // Samples <= min_jitter_ms_ can never exceed the floor, so only > min_jitter_ms_ are stored.
    const uint32_t seq = sample_seq_++;
    if (d32 <= min_jitter_ms_) {
      if (dq_head_ != dq_tail_ && seq == front_expire_seq_) [[unlikely]] {
        const uint32_t next_head = dq_head_ + 1u;
        dq_head_ = next_head;
        if (next_head != dq_tail_) {
          const MonotonicEntry& front = deque_[next_head & deque_mask_];
          front_expire_seq_ = front.seq + window_cap_;
          max_jitter_ms_ = front.value;
        } else {
          max_jitter_ms_ = min_jitter_ms_;
        }
      }
      return;
    }

    MonotonicEntry* const dq = deque_.get();
    const uint32_t mask = deque_mask_;
    if (d32 >= max_jitter_ms_) {
      dq[0] = MonotonicEntry{seq, d32};
      dq_head_ = 0;
      dq_tail_ = 1;
      front_expire_seq_ = seq + window_cap_;
      max_jitter_ms_ = d32;
      return;
    }

    uint32_t head = dq_head_;
    uint32_t tail = dq_tail_;
    if (head != tail && seq == front_expire_seq_) [[unlikely]] {
      ++head;
      dq_head_ = head;
      if (head == tail || d32 >= dq[head & mask].value) {
        dq[0] = MonotonicEntry{seq, d32};
        dq_head_ = 0;
        dq_tail_ = 1;
        front_expire_seq_ = seq + window_cap_;
        max_jitter_ms_ = d32;
        return;
      }
      const MonotonicEntry& front = dq[head & mask];
      front_expire_seq_ = front.seq + window_cap_;
      max_jitter_ms_ = front.value;
    }

    // Sentinel guarantee: dq[head & mask].value > d32, so the back-pop loop stops before head.
    while (dq[(tail - 1u) & mask].value <= d32) {
      --tail;
    }
    dq[tail & mask] = MonotonicEntry{seq, d32};
    dq_tail_ = tail + 1u;
  }
  void Reset() noexcept;

  [[nodiscard]] int32_t GetJitterMs() const noexcept { return max_jitter_ms_; }
  [[nodiscard]] int32_t MinJitterMs() const noexcept { return min_jitter_ms_; }
  [[nodiscard]] uint64_t PacketCount() const noexcept { return packet_count_; }

 private:
  struct MonotonicEntry {
    uint32_t seq = 0;
    int32_t value = 0;
  };

  static uint32_t NextPowerOfTwo(uint32_t n) noexcept;

  int32_t window_size_ = 100;
  uint32_t window_cap_ = 101;
  int32_t min_jitter_ms_ = 10;
  int32_t expected_interval_ms_ = 10;
  AudioClockFn clock_fn_;

  // Pre-allocated power-of-two circular monotonic deque for O(1) amortized sliding-window max.
  std::unique_ptr<MonotonicEntry[]> deque_;
  uint32_t deque_mask_ = 0;
  uint32_t dq_head_ = 0;
  uint32_t dq_tail_ = 0;
  uint32_t sample_seq_ = 0;
  uint32_t front_expire_seq_ = 0;
  int32_t max_jitter_ms_ = 10;
  int64_t last_arrival_ms_ = 0;
  bool has_last_arrival_ = false;
  uint64_t packet_count_ = 0;
};

// Packed high-32 fade status values verified in AudioJitterBufferSimple::PullAudioData.
enum class AudioFadeStatus : uint32_t {
  kNormal = 0,
  kFadeIn = 1,
  kFadeOut = 2,
  kCrossfade = 3,
  kMute = 4,
};

struct AudioPullResult {
  uint32_t drop_count = 0;
  AudioFadeStatus fade_status = AudioFadeStatus::kNormal;

  // Exact uint64_t return packing verified at ps_server 0x1002da944: low32=drop, high32=fade.
  [[nodiscard]] constexpr uint64_t Pack() const noexcept {
    return static_cast<uint64_t>(drop_count) |
           (static_cast<uint64_t>(static_cast<uint32_t>(fade_status)) << 32u);
  }
};

struct AudioJitterBufferConfig {
  uint32_t max_buffer_size_ms = 100;
  common::AudioCodecConfig codec = DefaultPcmCodecConfig();
};

// Wait-free atomic health counters exported by AudioJitterBufferSimple for non-RT telemetry.
struct AudioJitterBufferStats {
  uint64_t inserted_packets = 0;
  uint64_t inserted_bytes = 0;
  uint64_t ring_overflow_packets = 0;
  uint64_t malformed_packets = 0;
  uint64_t pull_count = 0;
  uint64_t normal_pulls = 0;
  uint64_t underrun_events = 0;
  uint64_t mute_pulls = 0;
  uint64_t fade_in_events = 0;
  uint64_t crossfade_events = 0;
  uint64_t overrun_drop_chunks = 0;
  int32_t net_jitter_ms = 0;
  int32_t dev_jitter_ms = 0;
  int32_t target_ms = 0;
  uint64_t buffered_ms = 0;
};

// Exact clean-room port of ps_engine::AudioJitterBufferSimple (WP-6 §4.4, 0x1002d92a0).
// Lock-free SPSC between InsertPacket() (network thread) and PullAudioData() (audio RT thread).
class AudioJitterBufferSimple {
 public:
  static constexpr size_t kRingCapacityBytes = 0x100000u;  // 1 MiB
  static constexpr size_t kRingMask = kRingCapacityBytes - 1u;
  static constexpr int32_t kMinClampedTargetBaseMs = 30;
  static constexpr int32_t kMaxClampedTargetBaseMs = 140;
  static constexpr int32_t kTargetHeadroomMs = 10;  // final adaptive target in [40, 150] ms
  static constexpr int32_t kMaxConfiguredTargetLatencyMs = 200;
  static constexpr uint32_t kLogIntervalPulls = 1000;

  explicit AudioJitterBufferSimple(AudioClockFn clock_fn = {});

  AudioJitterBufferSimple(const AudioJitterBufferSimple&) = delete;
  AudioJitterBufferSimple& operator=(const AudioJitterBufferSimple&) = delete;

  [[nodiscard]] bool Init(const AudioJitterBufferConfig& config);
  void Reset();

  // Producer thread (network RX): appends raw S16LE PCM payload and updates net_jitter_.
  [[nodiscard]] bool InsertPacket(std::span<const std::byte> data);
  [[nodiscard]] bool InsertPacketAt(std::span<const std::byte> data, int64_t now_ms);

  // Consumer thread (RT audio pull): adapts overrun threshold [40..150] ms, pulls PCM or runs PLC.
  [[nodiscard]] AudioPullResult PullAudioData(std::span<std::byte> out);
  [[nodiscard]] AudioPullResult PullAudioDataAt(std::span<std::byte> out, int64_t now_ms);

  [[nodiscard]] bool CanApplyFade(size_t size_bytes) const noexcept;
  [[nodiscard]] size_t MsToBufferSize(int32_t ms) const noexcept;
  [[nodiscard]] uint64_t GetBufferReadableSizeMs() const noexcept;
  [[nodiscard]] size_t ReadableBytes() const noexcept;
  // Optional configured latency floor in [0, 200] ms (0 = pure adaptive [40, 150] ms).
  void SetTargetLatencyMs(int32_t latency_ms) noexcept;
  [[nodiscard]] int32_t TargetLatencyMs() const noexcept {
    return configured_target_latency_ms_.load(std::memory_order_acquire);
  }
  [[nodiscard]] int32_t LastTargetMs() const noexcept {
    return last_target_ms_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] int32_t NetJitterMs() const noexcept {
    return cached_net_jitter_ms_.load(std::memory_order_acquire);
  }
  [[nodiscard]] int32_t DeviceJitterMs() const noexcept {
    return cached_dev_jitter_ms_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t PullCount() const noexcept {
    return pull_count_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] AudioJitterBufferStats StatsSnapshot() const noexcept;
  [[nodiscard]] bool Initialized() const noexcept { return initialized_; }

 private:
  static constexpr uint32_t kStateNormal = 1;
  static constexpr uint32_t kStateFirstUnderrun = 2;
  static constexpr uint32_t kStateContinuousUnderrun = 3;
  static constexpr size_t kPreallocatedMaxFrames = 4096;

  size_t ReadFromRing(std::span<std::byte> dst) noexcept;
  bool ApplyFadeOutSmoothMute(std::span<std::byte> out) noexcept;
  bool ApplyFadeInTrig(std::span<std::byte> out) noexcept;
  bool ApplyCrossfadePrefixTrig(std::span<std::byte> out) noexcept;

  AudioClockFn clock_fn_;
  uint32_t max_buffer_size_ms_ = 0;
  common::AudioCodecConfig codec_{};
  size_t max_buffer_bytes_ = 0;
  size_t bytes_per_frame_ = 4;
  bool initialized_ = false;

  std::unique_ptr<std::byte[]> ring_;
  alignas(64) std::atomic<uint64_t> write_pos_{0};
  alignas(64) std::atomic<uint64_t> read_pos_{0};

  // Producer-owned network jitter estimator + lock-free atomic snapshot for consumer.
  std::unique_ptr<PacketJitterEstimator> net_jitter_;
  alignas(64) std::atomic<int32_t> cached_net_jitter_ms_{20};

  // Consumer-owned device jitter estimator, pre-allocated RT PLC scratch buffers, and state.
  std::unique_ptr<PacketJitterEstimator> dev_jitter_;
  alignas(64) std::atomic<int32_t> cached_dev_jitter_ms_{10};
  std::vector<std::byte> last_frame_buf_;
  size_t last_frame_valid_bytes_ = 0;
  std::vector<int16_t> fade_tmp_buf_;
  std::vector<int16_t> scratch_prev_samples_;
  std::vector<int16_t> scratch_curr_samples_;
  SmoothMuteWorkspace smooth_mute_workspace_;
  uint32_t last_state_ = kStateContinuousUnderrun;
  uint32_t curr_state_ = kStateContinuousUnderrun;
  std::atomic<uint64_t> inserted_packets_{0};
  std::atomic<uint64_t> inserted_bytes_{0};
  std::atomic<uint64_t> ring_overflow_packets_{0};
  std::atomic<uint64_t> malformed_packets_{0};
  std::atomic<uint64_t> pull_count_{0};
  std::atomic<uint64_t> normal_pulls_{0};
  std::atomic<uint64_t> underrun_events_{0};
  std::atomic<uint64_t> mute_pulls_{0};
  std::atomic<uint64_t> fade_in_events_{0};
  std::atomic<uint64_t> crossfade_events_{0};
  std::atomic<uint64_t> overrun_drop_chunks_{0};
  std::atomic<int32_t> configured_target_latency_ms_{0};
  std::atomic<int32_t> last_target_ms_{40};
};

// Clean-room port of ps_engine::AudioSinkImpl (WP-6 §4.3: 1000 ms startup holdoff + jitter buffer).
class AudioSink {
 public:
  static constexpr int64_t kStartupHoldoffMs = 1000;  // 0x3e8
  static constexpr uint32_t kDefaultMaxDelayMs = 100;  // 0x64
  static constexpr uint32_t kStatsLogInterval = 3000;  // 30 s @ 10 ms/chunk
  static constexpr int64_t kHealthWarnIntervalMs = 10000;  // rate-limited non-RT warnings

  explicit AudioSink(AudioClockFn clock_fn = {});

  [[nodiscard]] bool Init(const common::AudioCodecConfig& codec = DefaultPcmCodecConfig(),
                          uint32_t max_delay_ms = kDefaultMaxDelayMs);
  void Start();
  void Stop();
  void Reset();

  // Network thread ingress: discards packets while startup holdoff is active.
  bool OnAudioData(std::span<const std::byte> pcm_data);

  // Audio RT render pull: zeroes out and returns 0 during [0, 1000) ms holdoff;
  // unlocks packet insertion at >= 1000 ms and pulls PCM from AudioJitterBufferSimple.
  size_t PullRenderData(std::span<std::byte> out, AudioPullResult* out_pull_result = nullptr);

  [[nodiscard]] bool IsStarted() const noexcept {
    return (lifecycle_state_.load(std::memory_order_acquire) & kRunningBit) != 0u;
  }
  [[nodiscard]] bool IsHoldoffComplete() const noexcept {
    return begin_pull_.load(std::memory_order_acquire);
  }
  [[nodiscard]] const common::AudioCodecConfig& CodecConfig() const noexcept { return codec_; }
  [[nodiscard]] const AudioJitterBufferSimple& JitterBuffer() const noexcept {
    return jitter_buffer_;
  }
  [[nodiscard]] AudioJitterBufferStats JitterStats() const noexcept {
    return jitter_buffer_.StatsSnapshot();
  }
  void SetTargetLatencyMs(int32_t latency_ms) noexcept {
    jitter_buffer_.SetTargetLatencyMs(latency_ms);
  }
  [[nodiscard]] int32_t TargetLatencyMs() const noexcept {
    return jitter_buffer_.TargetLatencyMs();
  }
  [[nodiscard]] const AudioStatistic& InputStats() const noexcept { return input_stats_; }
  [[nodiscard]] const AudioStatistic& OutputStats() const noexcept { return output_stats_; }

 private:
  static constexpr uint64_t kRunningBit = uint64_t{1};
  static constexpr uint64_t kActiveStep = uint64_t{2};

  class ActiveOpGuard {
   public:
    explicit ActiveOpGuard(std::atomic<uint64_t>& state) noexcept : state_(state) {
      uint64_t cur = state_.load(std::memory_order_acquire);
      while ((cur & kRunningBit) != 0u) {
        if (state_.compare_exchange_weak(cur, cur + kActiveStep, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
          acquired_ = true;
          return;
        }
      }
    }
    ~ActiveOpGuard() noexcept {
      if (acquired_) {
        state_.fetch_sub(kActiveStep, std::memory_order_acq_rel);
      }
    }
    ActiveOpGuard(const ActiveOpGuard&) = delete;
    ActiveOpGuard& operator=(const ActiveOpGuard&) = delete;
    [[nodiscard]] bool Acquired() const noexcept { return acquired_; }

   private:
    std::atomic<uint64_t>& state_;
    bool acquired_ = false;
  };

  void StopAndQuiesceLocked() noexcept;
  void MaybeLogHealthOnNetworkThread(int64_t now_ms) noexcept;

  AudioClockFn clock_fn_;
  common::AudioCodecConfig codec_{};
  AudioJitterBufferSimple jitter_buffer_;
  AudioStatistic input_stats_;
  AudioStatistic output_stats_;

  // Control-plane lock (Init/Start/Stop/Reset only; NEVER locked on RT pull or network RX).
  std::mutex control_mutex_;
  // Bit 0 = running, upper bits = active in-flight OnAudioData / PullRenderData calls.
  std::atomic<uint64_t> lifecycle_state_{0};
  std::atomic<bool> begin_pull_{false};
  std::atomic<int64_t> start_time_ms_{0};
  std::atomic<uint64_t> rx_packet_count_{0};
  std::atomic<uint64_t> pull_callback_count_{0};

  // Network-thread-only health-logging watermarks (never touched from RT audio thread).
  int64_t last_health_warn_ms_ = 0;
  uint64_t last_warn_underruns_ = 0;
  uint64_t last_warn_overruns_ = 0;
  uint64_t last_warn_overflows_ = 0;
};

}  // namespace openpico::media::audio
