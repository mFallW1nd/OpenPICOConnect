#include "openpico/media/audio/audio_streams.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

// -----------------------------------------------------------------------------
// AudioSendStream (WP-6 §4.2: 0-byte audio wire header, raw S16LE PCM)
// -----------------------------------------------------------------------------

common::Result AudioSendStream::SetLocalParam(const common::AudioStream& param) {
  if (!IsValidPcmCodecConfig(param.audio_codec_config) ||
      param.connection_config.channel > 255u) {
    return common::errors::engine::kInvalidLocalSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  local_param_ = param;
  const uint64_t packed = PackStreamConfig(
      param.audio_codec_config.sample_rate,
      static_cast<uint8_t>(param.connection_config.channel));
  packed_config_.store(packed, std::memory_order_release);
  return common::Result::Ok();
}

common::Result AudioSendStream::SetRemoteParam(const common::AudioStream& param) {
  if (param.audio_codec_config.codec_type != common::AudioCodecType::kPcm) {
    return common::errors::engine::kInvalidRemoteSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  remote_param_ = param;
  return common::Result::Ok();
}

void AudioSendStream::Reset() {
  // Clear send_callback_ first and atomically clear packed_config_ so OnCapturedAudio()
  // can never race Reset() to emit PCM on channel 0.
  std::shared_ptr<const MediaSendCallback> old_cb;
  {
    std::lock_guard<std::mutex> cb_lock(callback_mutex_);
    old_cb = std::move(send_callback_);
  }
  packed_config_.store(0, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_param_ = {};
    remote_param_ = {};
  }
  stats_.Reset();
  bypass_.store(false, std::memory_order_release);
  sent_packets_.store(0, std::memory_order_relaxed);
  sent_bytes_.store(0, std::memory_order_relaxed);
  failed_sends_.store(0, std::memory_order_relaxed);
  rate_mismatches_.store(0, std::memory_order_relaxed);
  old_cb.reset();
}

void AudioSendStream::SetSendCallback(MediaSendCallback callback) {
  std::shared_ptr<const MediaSendCallback> next_cb;
  if (callback) {
    next_cb = std::make_shared<const MediaSendCallback>(std::move(callback));
  }
  std::shared_ptr<const MediaSendCallback> old_cb;
  {
    std::lock_guard<std::mutex> cb_lock(callback_mutex_);
    old_cb = std::move(send_callback_);
    send_callback_ = std::move(next_cb);
  }
  old_cb.reset();
}

bool AudioSendStream::OnCapturedAudio(std::span<const std::byte> pcm_s16le,
                                      const common::AudioCodecConfig& format) {
  if (pcm_s16le.empty()) {
    return false;
  }
  if (bypass_.load(std::memory_order_acquire)) {
    return true;
  }
  const uint64_t cfg = packed_config_.load(std::memory_order_acquire);
  if ((cfg & kConfigFlagBit) == 0u) {
    return false;
  }

  const uint32_t expected_rate = static_cast<uint32_t>(cfg & 0xFFFFFFFFu);
  const uint8_t channel_id = static_cast<uint8_t>((cfg >> 32u) & 0xFFu);
  if (format.sample_rate != expected_rate) {
    const uint64_t mismatches = rate_mismatches_.fetch_add(1, std::memory_order_relaxed);
    if (mismatches < 3u || (mismatches % 1000u) == 0u) {
      OPENPICO_LOG_WARN("AudioSendStream sample rate mismatch #{}: got {} expected {}",
                        mismatches + 1u, format.sample_rate, expected_rate);
    }
    return false;
  }

  std::shared_ptr<const MediaSendCallback> cb;
  {
    std::lock_guard<std::mutex> cb_lock(callback_mutex_);
    cb = send_callback_;
  }
  if (!cb || !(*cb)) {
    return false;
  }

  stats_.InputAudio(pcm_s16le);

  // Exact WP-6 §4.2 wire format: ZERO audio-layer header bytes — raw PCM payload verbatim.
  base::DataBuffer wire_payload(pcm_s16le);
  const bool ok = (*cb)(channel_id, std::move(wire_payload));
  if (ok) {
    sent_packets_.fetch_add(1, std::memory_order_relaxed);
    sent_bytes_.fetch_add(pcm_s16le.size(), std::memory_order_relaxed);
  } else {
    const uint64_t fails = failed_sends_.fetch_add(1, std::memory_order_relaxed);
    if (fails < 3u || (fails % 500u) == 0u) {
      OPENPICO_LOG_WARN("AudioSendStream send failed #{} on ch={} ({} B)", fails + 1u,
                        static_cast<unsigned>(channel_id), pcm_s16le.size());
    }
  }
  return ok;
}

bool AudioSendStream::OnCapturedSamples(std::span<const int16_t> samples, uint32_t sample_rate_hz) {
  common::AudioCodecConfig fmt = DefaultPcmCodecConfig();
  fmt.sample_rate = sample_rate_hz;
  return OnCapturedAudio(std::as_bytes(samples), fmt);
}

common::AudioStream AudioSendStream::LocalParam() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return local_param_;
}

AudioStatistic AudioSendStream::StatsSnapshot() const {
  return stats_;
}

// -----------------------------------------------------------------------------
// AudioReceiveStream (WP-6 §4.2: 0-byte audio wire header -> AudioSink)
// -----------------------------------------------------------------------------

AudioReceiveStream::~AudioReceiveStream() {
  static_assert(std::atomic<AudioSink*>::is_always_lock_free);
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  std::shared_ptr<AudioSink> old_sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    old_sink = SwapSinkLocked(nullptr);
  }
  old_sink.reset();
}

std::shared_ptr<AudioSink> AudioReceiveStream::SwapSinkLocked(std::shared_ptr<AudioSink> new_sink) {
  // Unpublish raw RT sink pointer and wait for all active RT/RX pulls to drain before swapping,
  // ensuring zero spinlocks and zero ~AudioSink() heap frees on PipeWire's RT thread.
  sink_access_state_.fetch_and(~kSinkPublishedBit, std::memory_order_acq_rel);
  while ((sink_access_state_.load(std::memory_order_acquire) & ~kSinkPublishedBit) != 0u) {
    std::this_thread::yield();
  }
  std::shared_ptr<AudioSink> old_sink = std::move(owned_sink_);
  owned_sink_ = std::move(new_sink);
  rt_sink_.store(owned_sink_.get(), std::memory_order_release);
  if (owned_sink_ != nullptr) {
    sink_access_state_.fetch_or(kSinkPublishedBit, std::memory_order_release);
  }
  return old_sink;
}

common::Result AudioReceiveStream::SetLocalParam(const common::AudioStream& param) {
  if (!IsValidPcmCodecConfig(param.audio_codec_config) ||
      param.connection_config.channel > 255u) {
    return common::errors::engine::kInvalidLocalSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  local_param_ = param;
  const uint64_t packed =
      kRxConfigFlagBit | static_cast<uint64_t>(param.connection_config.channel);
  packed_config_.store(packed, std::memory_order_release);
  return common::Result::Ok();
}

common::Result AudioReceiveStream::SetRemoteParam(const common::AudioStream& param) {
  if (param.audio_codec_config.codec_type != common::AudioCodecType::kPcm) {
    return common::errors::engine::kInvalidRemoteSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  remote_param_ = param;
  return common::Result::Ok();
}

void AudioReceiveStream::Reset() {
  packed_config_.store(0, std::memory_order_release);
  std::shared_ptr<AudioSink> old_sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_param_ = {};
    remote_param_ = {};
    old_sink = SwapSinkLocked(nullptr);
  }
  bypass_.store(false, std::memory_order_release);
  received_packets_.store(0, std::memory_order_relaxed);
  received_bytes_.store(0, std::memory_order_relaxed);
  channel_mismatches_.store(0, std::memory_order_relaxed);
  old_sink.reset();
}

void AudioReceiveStream::AttachSink(std::shared_ptr<AudioSink> sink) {
  std::shared_ptr<AudioSink> old_sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    old_sink = SwapSinkLocked(std::move(sink));
  }
  old_sink.reset();
}

std::shared_ptr<AudioSink> AudioReceiveStream::Sink() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return owned_sink_;
}

void AudioReceiveStream::SetMicVolume(float volume_0_to_1) noexcept {
  if (!std::isfinite(volume_0_to_1)) {
    return;
  }
  mic_volume_.store(std::clamp(volume_0_to_1, 0.0F, 1.0F), std::memory_order_release);
}

bool AudioReceiveStream::OnReceiveMediaData(uint8_t channel_id,
                                            std::span<const std::byte> raw_pcm) {
  if (raw_pcm.empty()) {
    return false;
  }
  if (bypass_.load(std::memory_order_acquire)) {
    return true;
  }
  const uint64_t cfg = packed_config_.load(std::memory_order_acquire);
  if ((cfg & kRxConfigFlagBit) == 0u) {
    return false;
  }

  const uint32_t expected_ch = static_cast<uint32_t>(cfg & 0xFFu);
  if (expected_ch != 0 && static_cast<uint32_t>(channel_id) != expected_ch) {
    channel_mismatches_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  SinkAccessGuard sink_guard(sink_access_state_);
  if (!sink_guard.Acquired()) {
    return false;
  }
  AudioSink* const sink = rt_sink_.load(std::memory_order_acquire);
  if (sink == nullptr) {
    return false;
  }

  received_packets_.fetch_add(1, std::memory_order_relaxed);
  received_bytes_.fetch_add(raw_pcm.size(), std::memory_order_relaxed);
  return sink->OnAudioData(raw_pcm);
}

size_t AudioReceiveStream::PullRenderedSamples(std::span<int16_t> out_samples,
                                               AudioPullResult* out_pull_result) {
  if (out_samples.empty()) {
    return 0;
  }

  // Strictly lock-free, spinlock-free RT audio render pull (never invokes ~AudioSink()).
  SinkAccessGuard sink_guard(sink_access_state_);
  AudioSink* const sink =
      sink_guard.Acquired() ? rt_sink_.load(std::memory_order_acquire) : nullptr;
  if (sink == nullptr) {
    std::memset(out_samples.data(), 0, out_samples.size_bytes());
    return 0;
  }

  const size_t pulled_bytes =
      sink->PullRenderData(std::as_writable_bytes(out_samples), out_pull_result);
  if (pulled_bytes == 0) {
    return 0;
  }

  const size_t pulled_samples = pulled_bytes / sizeof(int16_t);
  const auto active_span = out_samples.first(pulled_samples);
  if (mic_muted_.load(std::memory_order_acquire)) {
    std::memset(active_span.data(), 0, active_span.size_bytes());
  } else {
    const float vol = mic_volume_.load(std::memory_order_acquire);
    ApplyGainS16(active_span, vol);
  }
  return pulled_samples;
}

common::AudioStream AudioReceiveStream::LocalParam() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return local_param_;
}

}  // namespace openpico::media::audio
