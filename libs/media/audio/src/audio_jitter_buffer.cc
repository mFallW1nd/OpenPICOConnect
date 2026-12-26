#include "openpico/media/audio/audio_jitter_buffer.h"

#include <algorithm>
#include <cstring>
#include <thread>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/media/audio/audio_dsp.h"
#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

common::AudioCodecConfig DefaultPcmCodecConfig() noexcept {
  common::AudioCodecConfig cfg{};
  cfg.codec_type = common::AudioCodecType::kPcm;
  cfg.channels = kDefaultChannels;
  cfg.sample_depth = kDefaultSampleDepthBits;
  cfg.sample_rate = kDefaultSampleRateHz;
  return cfg;
}

// -----------------------------------------------------------------------------
// PacketJitterEstimator (WP-6 §4.4, ps_server 0x1002de61c..0x1002defbc)
// -----------------------------------------------------------------------------

PacketJitterEstimator::PacketJitterEstimator(int32_t window_size, int32_t min_jitter_ms,
                                             int32_t expected_interval_ms, AudioClockFn clock_fn)
    : window_size_(std::max<int32_t>(window_size, 1)),
      min_jitter_ms_(std::max<int32_t>(min_jitter_ms, 0)),
      expected_interval_ms_(expected_interval_ms),
      clock_fn_(std::move(clock_fn)),
      history_(static_cast<size_t>(window_size_) + 1u, min_jitter_ms_),
      max_jitter_ms_(min_jitter_ms_) {
  (void)expected_interval_ms_;
}

void PacketJitterEstimator::PacketArrived() noexcept {
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  PacketArrivedAt(now_ms);
}

void PacketJitterEstimator::PacketArrivedAt(int64_t now_ms) noexcept {
  if (!has_last_arrival_) {
    last_arrival_ms_ = now_ms;
    has_last_arrival_ = true;
    ++packet_count_;
    return;
  }

  const int64_t delta64 = now_ms - last_arrival_ms_;
  last_arrival_ms_ = now_ms;

  if (delta64 < 0) {
    return;
  }

  if (delta64 >= kStallResetThresholdMs) {
    Reset();
    last_arrival_ms_ = now_ms;
    has_last_arrival_ = true;
    ++packet_count_;
    return;
  }

  ++packet_count_;

  if (delta64 >= kWarmupSpikeThresholdMs && packet_count_ <= kWarmupMaxPacketCount) {
    return;
  }

  const auto sample_ms =
      std::max<int32_t>(static_cast<int32_t>(delta64), min_jitter_ms_);

  const bool overwriting_max = (filled_count_ == history_.size() && write_index_ == max_index_);
  history_[write_index_] = sample_ms;
  if (filled_count_ < history_.size()) {
    ++filled_count_;
  }

  if (sample_ms >= max_jitter_ms_) {
    max_jitter_ms_ = sample_ms;
    max_index_ = write_index_;
  } else if (overwriting_max) {
    RecomputeMaxJitter();
  }

  write_index_ = (write_index_ + 1u) % history_.size();
}

void PacketJitterEstimator::Reset() noexcept {
  std::fill(history_.begin(), history_.end(), min_jitter_ms_);
  write_index_ = 0;
  filled_count_ = 0;
  max_index_ = 0;
  max_jitter_ms_ = min_jitter_ms_;
  last_arrival_ms_ = 0;
  has_last_arrival_ = false;
  packet_count_ = 0;
}

void PacketJitterEstimator::RecomputeMaxJitter() noexcept {
  int32_t best = min_jitter_ms_;
  size_t best_idx = 0;
  for (size_t i = 0; i < filled_count_; ++i) {
    if (history_[i] >= best) {
      best = history_[i];
      best_idx = i;
    }
  }
  max_jitter_ms_ = best;
  max_index_ = best_idx;
}

// -----------------------------------------------------------------------------
// AudioJitterBufferSimple (WP-6 §4.4, ps_server 0x1002d92a0..0x1002db660)
// -----------------------------------------------------------------------------

AudioJitterBufferSimple::AudioJitterBufferSimple(AudioClockFn clock_fn)
    : clock_fn_(std::move(clock_fn)),
      ring_(std::make_unique<std::byte[]>(kRingCapacityBytes)) {}

bool AudioJitterBufferSimple::Init(const AudioJitterBufferConfig& config) {
  if (!IsValidPcmCodecConfig(config.codec) || config.max_buffer_size_ms < kMinJitterBufferMs ||
      config.max_buffer_size_ms > kMaxJitterBufferMs) {
    return false;
  }

  codec_ = config.codec;
  max_buffer_size_ms_ = config.max_buffer_size_ms;
  const size_t bytes_per_sample = std::max<size_t>(1u, codec_.sample_depth / 8u);
  bytes_per_frame_ = std::max<size_t>(1u, static_cast<size_t>(codec_.channels) * bytes_per_sample);
  const size_t calc_bytes = MsToBufferSize(static_cast<int32_t>(config.max_buffer_size_ms));
  max_buffer_bytes_ = std::min(calc_bytes, kRingCapacityBytes);

  net_jitter_ = std::make_unique<PacketJitterEstimator>(100, 20, 10, clock_fn_);
  dev_jitter_ = std::make_unique<PacketJitterEstimator>(100, 10, 10, clock_fn_);
  cached_net_jitter_ms_.store(net_jitter_->GetJitterMs(), std::memory_order_release);
  cached_dev_jitter_ms_.store(dev_jitter_->GetJitterMs(), std::memory_order_release);

  // Pre-allocate all RT PLC scratch workspaces up front (zero heap allocs on PullAudioData!).
  const size_t max_frames = kPreallocatedMaxFrames;
  const size_t channels = std::max<size_t>(codec_.channels, 1u);
  const size_t max_samples = max_frames * channels;
  const size_t max_bytes = max_samples * sizeof(int16_t);
  last_frame_buf_.assign(max_bytes, std::byte{0});
  fade_tmp_buf_.assign(max_samples, 0);
  scratch_prev_samples_.assign(max_samples, 0);
  scratch_curr_samples_.assign(max_samples, 0);
  smooth_mute_workspace_.Reserve(max_frames, channels);

  initialized_ = true;
  Reset();
  return true;
}

void AudioJitterBufferSimple::Reset() {
  // Store write_pos_ before read_pos_ so 3rd-thread observers never pair r=0 with stale w_old.
  write_pos_.store(0, std::memory_order_release);
  read_pos_.store(0, std::memory_order_release);
  if (net_jitter_) {
    net_jitter_->Reset();
    cached_net_jitter_ms_.store(net_jitter_->GetJitterMs(), std::memory_order_release);
  }
  if (dev_jitter_) {
    dev_jitter_->Reset();
    cached_dev_jitter_ms_.store(dev_jitter_->GetJitterMs(), std::memory_order_release);
  }
  last_state_ = kStateContinuousUnderrun;
  curr_state_ = kStateContinuousUnderrun;
  inserted_packets_.store(0, std::memory_order_relaxed);
  inserted_bytes_.store(0, std::memory_order_relaxed);
  ring_overflow_packets_.store(0, std::memory_order_relaxed);
  malformed_packets_.store(0, std::memory_order_relaxed);
  pull_count_.store(0, std::memory_order_relaxed);
  normal_pulls_.store(0, std::memory_order_relaxed);
  underrun_events_.store(0, std::memory_order_relaxed);
  mute_pulls_.store(0, std::memory_order_relaxed);
  fade_in_events_.store(0, std::memory_order_relaxed);
  crossfade_events_.store(0, std::memory_order_relaxed);
  overrun_drop_chunks_.store(0, std::memory_order_relaxed);
  // Zero-fill without releasing pre-allocated capacity (RT-safe).
  std::fill(last_frame_buf_.begin(), last_frame_buf_.end(), std::byte{0});
  last_frame_valid_bytes_ = 0;
  last_target_ms_.store(40, std::memory_order_relaxed);
}

bool AudioJitterBufferSimple::InsertPacket(std::span<const std::byte> data) {
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  return InsertPacketAt(data, now_ms);
}

bool AudioJitterBufferSimple::InsertPacketAt(std::span<const std::byte> data, int64_t now_ms) {
  if (!initialized_ || data.empty()) {
    return false;
  }

  // Enforce whole-frame PCM alignment so a corrupted/truncated packet can never permanently
  // shift stereo S16LE byte/channel boundaries inside the ring buffer.
  const size_t frame_bytes = std::max<size_t>(bytes_per_frame_, 1u);
  const size_t aligned_size = (data.size() / frame_bytes) * frame_bytes;
  if (aligned_size != data.size()) {
    malformed_packets_.fetch_add(1, std::memory_order_relaxed);
  }
  if (aligned_size == 0) {
    return false;
  }

  net_jitter_->PacketArrivedAt(now_ms);
  cached_net_jitter_ms_.store(net_jitter_->GetJitterMs(), std::memory_order_release);

  const uint64_t w = write_pos_.load(std::memory_order_relaxed);
  const uint64_t r = read_pos_.load(std::memory_order_acquire);
  const size_t used = (w >= r) ? std::min<size_t>(static_cast<size_t>(w - r), kRingCapacityBytes)
                               : kRingCapacityBytes;
  const size_t writable = kRingCapacityBytes - used;
  // Reject the whole packet on overflow rather than truncating and misaligning stereo S16 frames.
  if (writable < aligned_size) {
    ring_overflow_packets_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const size_t to_write = aligned_size;
  const size_t offset = static_cast<size_t>(w & kRingMask);
  const size_t first = std::min(to_write, kRingCapacityBytes - offset);
  std::memcpy(ring_.get() + offset, data.data(), first);
  if (to_write > first) {
    std::memcpy(ring_.get(), data.data() + first, to_write - first);
  }

  write_pos_.store(w + to_write, std::memory_order_release);
  inserted_packets_.fetch_add(1, std::memory_order_relaxed);
  inserted_bytes_.fetch_add(to_write, std::memory_order_relaxed);
  return true;
}

size_t AudioJitterBufferSimple::ReadFromRing(std::span<std::byte> dst) noexcept {
  const uint64_t r = read_pos_.load(std::memory_order_relaxed);
  const uint64_t w = write_pos_.load(std::memory_order_acquire);
  if (w <= r) {
    return 0;
  }
  const size_t available = std::min<size_t>(static_cast<size_t>(w - r), kRingCapacityBytes);
  const size_t to_read = std::min(dst.size(), available);
  if (to_read == 0) {
    return 0;
  }

  const size_t offset = static_cast<size_t>(r & kRingMask);
  const size_t first = std::min(to_read, kRingCapacityBytes - offset);
  std::memcpy(dst.data(), ring_.get() + offset, first);
  if (to_read > first) {
    std::memcpy(dst.data() + first, ring_.get(), to_read - first);
  }

  read_pos_.store(r + to_read, std::memory_order_release);
  return to_read;
}

bool AudioJitterBufferSimple::ApplyFadeOutSmoothMute(std::span<std::byte> out) noexcept {
  const size_t sample_count = out.size() / sizeof(int16_t);
  const uint32_t channels = codec_.channels;
  if (channels == 0 || sample_count == 0 || (sample_count % channels) != 0u ||
      last_frame_valid_bytes_ < out.size() || scratch_prev_samples_.size() < sample_count ||
      fade_tmp_buf_.size() < sample_count) {
    return false;
  }
  const auto frames = static_cast<int32_t>(sample_count / channels);
  if (frames < 1 || static_cast<size_t>(frames) > smooth_mute_workspace_.max_frames ||
      static_cast<size_t>(channels) > smooth_mute_workspace_.max_channels) {
    return false;
  }

  std::memcpy(scratch_prev_samples_.data(), last_frame_buf_.data(), out.size());

  AudioFrameFormat fmt{};
  fmt.sample_rate = static_cast<int32_t>(codec_.sample_rate);
  fmt.channels = static_cast<int32_t>(channels);

  // Exact SmoothMuteConfig from g_10040d290: { enable_hp=true, enable_lp=false, 50.0, 8000.0 }.
  SmoothMuteConfig cfg{};
  cfg.enable_highpass = true;
  cfg.enable_lowpass = false;
  cfg.highpass_cutoff_hz = 50.0;
  cfg.lowpass_cutoff_hz = 8000.0;

  int32_t out_frames = 0;
  const bool ok = AudioDsp::BuildProgressiveSlopeSmoothMuteSegment(
      std::span<const int16_t>(scratch_prev_samples_.data(), sample_count), frames, fmt, cfg,
      std::span<int16_t>(fade_tmp_buf_.data(), sample_count), &out_frames, &smooth_mute_workspace_);
  if (ok) {
    std::memcpy(out.data(), fade_tmp_buf_.data(), out.size());
  }
  return ok;
}

bool AudioJitterBufferSimple::ApplyFadeInTrig(std::span<std::byte> out) noexcept {
  const size_t sample_count = out.size() / sizeof(int16_t);
  if (sample_count == 0 || scratch_curr_samples_.size() < sample_count ||
      fade_tmp_buf_.size() < sample_count) {
    return false;
  }

  std::memcpy(scratch_curr_samples_.data(), out.data(), out.size());

  const auto fade_samples = static_cast<int32_t>(sample_count / 2u);
  const bool ok = AudioDsp::ApplyTrigWindowFadeIn(
      std::span<const int16_t>(scratch_curr_samples_.data(), sample_count), fade_samples,
      std::span<int16_t>(fade_tmp_buf_.data(), sample_count));
  if (ok) {
    std::memcpy(out.data(), fade_tmp_buf_.data(), out.size());
  }
  return ok;
}

bool AudioJitterBufferSimple::ApplyCrossfadePrefixTrig(std::span<std::byte> out) noexcept {
  const uint32_t channels = codec_.channels;
  if (channels == 0 || last_frame_valid_bytes_ < out.size()) {
    return false;
  }
  const size_t bytes_per_frame = static_cast<size_t>(channels) * sizeof(int16_t);
  const size_t total_frames = out.size() / bytes_per_frame;
  const auto fade_frames = static_cast<int32_t>(total_frames / 2u);
  if (fade_frames < 1) {
    return false;
  }

  const size_t fade_samples = static_cast<size_t>(fade_frames) * channels;
  if (scratch_prev_samples_.size() < fade_samples || scratch_curr_samples_.size() < fade_samples ||
      fade_tmp_buf_.size() < fade_samples) {
    return false;
  }

  std::memcpy(scratch_prev_samples_.data(), last_frame_buf_.data(),
              fade_samples * sizeof(int16_t));
  std::memcpy(scratch_curr_samples_.data(), out.data(), fade_samples * sizeof(int16_t));

  const bool ok = AudioDsp::CrossfadePrefixTrigWindowForLossPacket(
      std::span<const int16_t>(scratch_prev_samples_.data(), fade_samples),
      std::span<const int16_t>(scratch_curr_samples_.data(), fade_samples), fade_frames,
      static_cast<int32_t>(channels), std::span<int16_t>(fade_tmp_buf_.data(), fade_samples));
  if (ok) {
    std::memcpy(out.data(), fade_tmp_buf_.data(), fade_samples * sizeof(int16_t));
  }
  return ok;
}

AudioPullResult AudioJitterBufferSimple::PullAudioData(std::span<std::byte> out) {
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  return PullAudioDataAt(out, now_ms);
}

AudioPullResult AudioJitterBufferSimple::PullAudioDataAt(std::span<std::byte> out,
                                                         int64_t now_ms) {
  AudioPullResult result{};
  if (!initialized_ || out.empty()) {
    return result;
  }

  dev_jitter_->PacketArrivedAt(now_ms);
  const int32_t dev_ms = dev_jitter_->GetJitterMs();
  cached_dev_jitter_ms_.store(dev_ms, std::memory_order_release);

  const bool can_fade = CanApplyFade(out.size());
  curr_state_ = kStateNormal;
  pull_count_.fetch_add(1, std::memory_order_relaxed);

  const int32_t net_ms = cached_net_jitter_ms_.load(std::memory_order_acquire);
  const int32_t sum_ms = net_ms + dev_ms;
  const int32_t rounded_ms = ((sum_ms + 9) / 10) * 10;
  const int32_t clamped_ms =
      std::clamp(rounded_ms, kMinClampedTargetBaseMs, kMaxClampedTargetBaseMs);
  const int32_t adaptive_target_ms = clamped_ms + kTargetHeadroomMs;  // [40, 150] ms
  const int32_t configured_floor_ms =
      configured_target_latency_ms_.load(std::memory_order_acquire);
  const int32_t target_ms =
      std::clamp(std::max(adaptive_target_ms, configured_floor_ms),
                 kMinClampedTargetBaseMs + kTargetHeadroomMs, kMaxConfiguredTargetLatencyMs);
  last_target_ms_.store(target_ms, std::memory_order_relaxed);

  // Floor overrun ceiling to out.size() so large caller pulls never drop into false underrun.
  const size_t max_bytes = std::max(MsToBufferSize(target_ms), out.size());

  // Bounded adaptive overrun drop loop using monotonic local (r, w) and w >= r check so an
  // out-of-band reset or wraparound can NEVER underflow or spin on PipeWire's RT thread.
  const size_t max_drop_iters = (kRingCapacityBytes / out.size()) + 1u;
  while (result.drop_count < max_drop_iters) {
    const uint64_t r = read_pos_.load(std::memory_order_relaxed);
    const uint64_t w = write_pos_.load(std::memory_order_acquire);
    if (w < r) {
      break;
    }
    const size_t avail = std::min<size_t>(static_cast<size_t>(w - r), kRingCapacityBytes);
    if (avail <= max_bytes) {
      break;
    }
    size_t dropped = 0;
    if (result.drop_count == 0 && out.size() <= last_frame_buf_.size()) {
      dropped = ReadFromRing(std::span<std::byte>(last_frame_buf_.data(), out.size()));
      last_frame_valid_bytes_ = dropped;
    } else {
      dropped = ReadFromRing(out);
    }
    if (dropped == 0) {
      break;
    }
    ++result.drop_count;
  }

  if (result.drop_count > 0) {
    overrun_drop_chunks_.fetch_add(result.drop_count, std::memory_order_relaxed);
  }

  const uint64_t r_cur = read_pos_.load(std::memory_order_relaxed);
  const uint64_t w_cur = write_pos_.load(std::memory_order_acquire);
  const size_t avail_cur =
      (w_cur >= r_cur) ? std::min<size_t>(static_cast<size_t>(w_cur - r_cur), kRingCapacityBytes)
                       : 0u;
  if (avail_cur >= out.size()) {
    (void)ReadFromRing(out);
    result.fade_status = AudioFadeStatus::kNormal;
    normal_pulls_.fetch_add(1, std::memory_order_relaxed);
  } else {
    std::memset(out.data(), 0, out.size());
    if (last_state_ == kStateNormal) {
      curr_state_ = kStateFirstUnderrun;
      result.fade_status = AudioFadeStatus::kNormal;
      underrun_events_.fetch_add(1, std::memory_order_relaxed);
    } else {
      curr_state_ = kStateContinuousUnderrun;
      result.fade_status = AudioFadeStatus::kMute;
      mute_pulls_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  if (can_fade) {
    if (curr_state_ == kStateFirstUnderrun) {
      if (ApplyFadeOutSmoothMute(out)) {
        result.fade_status = AudioFadeStatus::kFadeOut;
      }
    } else if (curr_state_ == kStateNormal && last_state_ != kStateNormal) {
      if (ApplyFadeInTrig(out)) {
        result.fade_status = AudioFadeStatus::kFadeIn;
        fade_in_events_.fetch_add(1, std::memory_order_relaxed);
      }
    } else if (result.drop_count > 0 && last_state_ == kStateNormal) {
      if (ApplyCrossfadePrefixTrig(out)) {
        result.fade_status = AudioFadeStatus::kCrossfade;
        crossfade_events_.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  if (out.size() <= last_frame_buf_.size()) {
    std::memcpy(last_frame_buf_.data(), out.data(), out.size());
    last_frame_valid_bytes_ = out.size();
  }
  last_state_ = curr_state_;
  return result;
}

bool AudioJitterBufferSimple::CanApplyFade(size_t size_bytes) const noexcept {
  return codec_.sample_depth == 16u && bytes_per_frame_ > 0u &&
         (size_bytes % bytes_per_frame_) == 0u;
}

size_t AudioJitterBufferSimple::MsToBufferSize(int32_t ms) const noexcept {
  if (ms <= 0) {
    return 0;
  }
  const uint64_t numerator = static_cast<uint64_t>(codec_.sample_rate) *
                             static_cast<uint64_t>(ms) *
                             static_cast<uint64_t>(codec_.sample_depth) *
                             static_cast<uint64_t>(codec_.channels);
  return static_cast<size_t>(numerator / 8000u);
}

uint64_t AudioJitterBufferSimple::GetBufferReadableSizeMs() const noexcept {
  const uint64_t bytes_per_sec =
      (static_cast<uint64_t>(codec_.sample_rate) * static_cast<uint64_t>(codec_.sample_depth) *
       static_cast<uint64_t>(codec_.channels)) /
      8u;
  if (bytes_per_sec == 0) {
    return 0;
  }
  return (static_cast<uint64_t>(ReadableBytes()) * 1000u) / bytes_per_sec;
}

size_t AudioJitterBufferSimple::ReadableBytes() const noexcept {
  // Load read_pos_ before write_pos_ so 3rd-thread observers never suffer w - r underflow.
  const uint64_t r = read_pos_.load(std::memory_order_acquire);
  const uint64_t w = write_pos_.load(std::memory_order_acquire);
  return (w >= r) ? std::min<size_t>(static_cast<size_t>(w - r), kRingCapacityBytes) : 0u;
}

void AudioJitterBufferSimple::SetTargetLatencyMs(int32_t latency_ms) noexcept {
  const int32_t clamped = std::clamp(latency_ms, 0, kMaxConfiguredTargetLatencyMs);
  configured_target_latency_ms_.store(clamped, std::memory_order_release);
}

AudioJitterBufferStats AudioJitterBufferSimple::StatsSnapshot() const noexcept {
  AudioJitterBufferStats st{};
  st.inserted_packets = inserted_packets_.load(std::memory_order_relaxed);
  st.inserted_bytes = inserted_bytes_.load(std::memory_order_relaxed);
  st.ring_overflow_packets = ring_overflow_packets_.load(std::memory_order_relaxed);
  st.malformed_packets = malformed_packets_.load(std::memory_order_relaxed);
  st.pull_count = pull_count_.load(std::memory_order_relaxed);
  st.normal_pulls = normal_pulls_.load(std::memory_order_relaxed);
  st.underrun_events = underrun_events_.load(std::memory_order_relaxed);
  st.mute_pulls = mute_pulls_.load(std::memory_order_relaxed);
  st.fade_in_events = fade_in_events_.load(std::memory_order_relaxed);
  st.crossfade_events = crossfade_events_.load(std::memory_order_relaxed);
  st.overrun_drop_chunks = overrun_drop_chunks_.load(std::memory_order_relaxed);
  st.net_jitter_ms = cached_net_jitter_ms_.load(std::memory_order_acquire);
  st.dev_jitter_ms = cached_dev_jitter_ms_.load(std::memory_order_acquire);
  st.target_ms = last_target_ms_.load(std::memory_order_relaxed);
  st.buffered_ms = GetBufferReadableSizeMs();
  return st;
}

// -----------------------------------------------------------------------------
// AudioSink (WP-6 §4.3, ps_engine::AudioSinkImpl)
// -----------------------------------------------------------------------------

AudioSink::AudioSink(AudioClockFn clock_fn)
    : clock_fn_(clock_fn), jitter_buffer_(std::move(clock_fn)) {
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
}

void AudioSink::StopAndQuiesceLocked() noexcept {
  lifecycle_state_.fetch_and(~kRunningBit, std::memory_order_acq_rel);
  begin_pull_.store(false, std::memory_order_release);
  // Wait for any in-flight OnAudioData / PullRenderData to drain (strict release->acquire edge).
  while ((lifecycle_state_.load(std::memory_order_acquire) & ~kRunningBit) != 0u) {
    std::this_thread::yield();
  }
}

bool AudioSink::Init(const common::AudioCodecConfig& codec, uint32_t max_delay_ms) {
  std::lock_guard<std::mutex> lock(control_mutex_);
  StopAndQuiesceLocked();
  codec_ = codec;
  AudioJitterBufferConfig cfg{};
  cfg.max_buffer_size_ms = max_delay_ms;
  cfg.codec = codec;
  return jitter_buffer_.Init(cfg);
}

void AudioSink::Start() {
  std::lock_guard<std::mutex> lock(control_mutex_);
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  start_time_ms_.store(now_ms, std::memory_order_release);
  begin_pull_.store(false, std::memory_order_release);
  lifecycle_state_.fetch_or(kRunningBit, std::memory_order_release);
}

void AudioSink::Stop() {
  std::lock_guard<std::mutex> lock(control_mutex_);
  StopAndQuiesceLocked();
}

void AudioSink::Reset() {
  std::lock_guard<std::mutex> lock(control_mutex_);
  StopAndQuiesceLocked();
  jitter_buffer_.Reset();
  input_stats_.Reset();
  output_stats_.Reset();
  rx_packet_count_.store(0, std::memory_order_relaxed);
  pull_callback_count_.store(0, std::memory_order_relaxed);
  last_health_warn_ms_ = 0;
  last_warn_underruns_ = 0;
  last_warn_overruns_ = 0;
  last_warn_overflows_ = 0;
}

void AudioSink::MaybeLogHealthOnNetworkThread(int64_t now_ms) noexcept {
  const uint64_t rx_pkts = rx_packet_count_.load(std::memory_order_relaxed);
  const AudioJitterBufferStats st = jitter_buffer_.StatsSnapshot();

  // Periodic steady-state health summary every ~30 s (kStatsLogInterval = 3000 packets).
  if (rx_pkts > 0 && (rx_pkts % kStatsLogInterval) == 0) {
    OPENPICO_LOG_INFO(
        "AudioSink health: rx_pkts={} pulls={} buf={}ms target={}ms net_jit={}ms dev_jit={}ms "
        "underruns={} overrun_drops={} overflows={} malformed={}",
        rx_pkts, st.pull_count, st.buffered_ms, st.target_ms, st.net_jitter_ms, st.dev_jitter_ms,
        st.underrun_events, st.overrun_drop_chunks, st.ring_overflow_packets, st.malformed_packets);
    last_health_warn_ms_ = now_ms;
    last_warn_underruns_ = st.underrun_events;
    last_warn_overruns_ = st.overrun_drop_chunks;
    last_warn_overflows_ = st.ring_overflow_packets;
    return;
  }

  // Rate-limited warning on sustained underruns, heavy clock-skew overruns, or ring overflows
  // (runs strictly on network RX thread — never from PipeWire RT thread).
  const uint64_t d_under =
      (st.underrun_events >= last_warn_underruns_) ? (st.underrun_events - last_warn_underruns_)
                                                   : 0u;
  const uint64_t d_over = (st.overrun_drop_chunks >= last_warn_overruns_)
                              ? (st.overrun_drop_chunks - last_warn_overruns_)
                              : 0u;
  const uint64_t d_ovf = (st.ring_overflow_packets >= last_warn_overflows_)
                             ? (st.ring_overflow_packets - last_warn_overflows_)
                             : 0u;
  const bool anomaly = (d_under >= 10u) || (d_over >= 25u) || (d_ovf >= 5u);
  if (anomaly && (last_health_warn_ms_ == 0 || (now_ms - last_health_warn_ms_) >=
                                                   kHealthWarnIntervalMs)) {
    OPENPICO_LOG_WARN(
        "AudioSink jitter anomaly: +underruns={} +overrun_drops={} +overflows={} "
        "(buf={}ms target={}ms net_jit={}ms dev_jit={}ms rx_pkts={} pulls={})",
        d_under, d_over, d_ovf, st.buffered_ms, st.target_ms, st.net_jitter_ms, st.dev_jitter_ms,
        rx_pkts, st.pull_count);
    last_health_warn_ms_ = now_ms;
    last_warn_underruns_ = st.underrun_events;
    last_warn_overruns_ = st.overrun_drop_chunks;
    last_warn_overflows_ = st.ring_overflow_packets;
  }
}

bool AudioSink::OnAudioData(std::span<const std::byte> pcm_data) {
  if (pcm_data.empty()) {
    return false;
  }
  ActiveOpGuard op_guard(lifecycle_state_);
  if (!op_guard.Acquired()) {
    return false;
  }
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  input_stats_.InputAudio(pcm_data, now_ms);
  rx_packet_count_.fetch_add(1, std::memory_order_relaxed);

  // Exact upstream AudioSinkImpl behavior: discard incoming packets until 1000 ms holdoff ends.
  if (!begin_pull_.load(std::memory_order_acquire)) {
    return false;
  }
  const bool inserted = jitter_buffer_.InsertPacketAt(pcm_data, now_ms);
  MaybeLogHealthOnNetworkThread(now_ms);
  return inserted;
}

size_t AudioSink::PullRenderData(std::span<std::byte> out, AudioPullResult* out_pull_result) {
  if (out.empty()) {
    return 0;
  }
  ActiveOpGuard op_guard(lifecycle_state_);
  if (!op_guard.Acquired()) {
    std::memset(out.data(), 0, out.size());
    return 0;
  }

  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  if (!begin_pull_.load(std::memory_order_acquire)) {
    const int64_t start_ms = start_time_ms_.load(std::memory_order_acquire);
    if (now_ms - start_ms < kStartupHoldoffMs) {
      std::memset(out.data(), 0, out.size());
      output_stats_.InputMute(now_ms);
      if (out_pull_result != nullptr) {
        out_pull_result->drop_count = 0;
        out_pull_result->fade_status = AudioFadeStatus::kMute;
      }
      return 0;
    }
    begin_pull_.store(true, std::memory_order_release);
  }

  // Strictly lock-free, allocation-free, logging-free RT pull path.
  const AudioPullResult pull = jitter_buffer_.PullAudioDataAt(out, now_ms);
  if (out_pull_result != nullptr) {
    *out_pull_result = pull;
  }
  output_stats_.InputAudio(out, now_ms);
  pull_callback_count_.fetch_add(1, std::memory_order_relaxed);
  return out.size();
}

}  // namespace openpico::media::audio
