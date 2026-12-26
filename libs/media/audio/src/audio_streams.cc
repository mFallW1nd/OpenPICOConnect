#include "openpico/media/audio/audio_streams.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

// -----------------------------------------------------------------------------
// AudioSendStream (WP-6 §4.2: 0-byte audio wire header, raw S16LE PCM)
// -----------------------------------------------------------------------------

common::Result AudioSendStream::SetLocalParam(const common::AudioStream& param) {
  if (param.audio_codec_config.codec_type != common::AudioCodecType::kPcm ||
      param.audio_codec_config.sample_rate == 0 || param.audio_codec_config.channels == 0 ||
      param.audio_codec_config.sample_depth == 0) {
    return common::errors::engine::kInvalidLocalSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  local_param_ = param;
  configured_ = true;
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
  std::lock_guard<std::mutex> lock(mutex_);
  configured_ = false;
  local_param_ = {};
  remote_param_ = {};
  stats_.Reset();
  bypass_.store(false, std::memory_order_release);
}

void AudioSendStream::SetSendCallback(MediaSendCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  send_callback_ = std::move(callback);
}

bool AudioSendStream::OnCapturedAudio(std::span<const std::byte> pcm_s16le,
                                      const common::AudioCodecConfig& format) {
  if (pcm_s16le.empty()) {
    return false;
  }
  if (bypass_.load(std::memory_order_acquire)) {
    return true;
  }

  MediaSendCallback cb;
  uint8_t channel_id = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!configured_) {
      return false;
    }
    if (format.sample_rate != local_param_.audio_codec_config.sample_rate) {
      OPENPICO_LOG_WARN("AudioSendStream sample rate mismatch: got {} expected {}",
                        format.sample_rate, local_param_.audio_codec_config.sample_rate);
      return false;
    }
    stats_.InputAudio(pcm_s16le);
    cb = send_callback_;
    channel_id = static_cast<uint8_t>(local_param_.connection_config.channel & 0xFFu);
  }

  if (!cb) {
    return false;
  }

  // Exact WP-6 §4.2 wire format: ZERO audio-layer header bytes — raw PCM payload verbatim.
  base::DataBuffer wire_payload(pcm_s16le);
  const bool ok = cb(channel_id, std::move(wire_payload));
  if (ok) {
    sent_packets_.fetch_add(1, std::memory_order_relaxed);
    sent_bytes_.fetch_add(pcm_s16le.size(), std::memory_order_relaxed);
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
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

// -----------------------------------------------------------------------------
// AudioReceiveStream (WP-6 §4.2: 0-byte audio wire header -> AudioSink)
// -----------------------------------------------------------------------------

common::Result AudioReceiveStream::SetLocalParam(const common::AudioStream& param) {
  if (param.audio_codec_config.codec_type != common::AudioCodecType::kPcm ||
      param.audio_codec_config.sample_rate == 0 || param.audio_codec_config.channels == 0 ||
      param.audio_codec_config.sample_depth == 0) {
    return common::errors::engine::kInvalidLocalSessionParam;
  }
  if (!IsSupportedAudioPackageType(param.package_config.package_type)) {
    return common::errors::engine::kNotSupported;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  local_param_ = param;
  configured_ = true;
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
  {
    std::lock_guard<std::mutex> lock(mutex_);
    configured_ = false;
    local_param_ = {};
    remote_param_ = {};
  }
  sink_.store(nullptr, std::memory_order_release);
  bypass_.store(false, std::memory_order_release);
}

void AudioReceiveStream::AttachSink(std::shared_ptr<AudioSink> sink) {
  sink_.store(std::move(sink), std::memory_order_release);
}

std::shared_ptr<AudioSink> AudioReceiveStream::Sink() const {
  return sink_.load(std::memory_order_acquire);
}

void AudioReceiveStream::SetMicVolume(float volume_0_to_1) noexcept {
  if (std::isnan(volume_0_to_1)) {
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

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!configured_) {
      return false;
    }
    const uint32_t expected_ch = local_param_.connection_config.channel;
    if (expected_ch != 0 && static_cast<uint32_t>(channel_id) != expected_ch) {
      return false;
    }
  }

  const std::shared_ptr<AudioSink> sink = sink_.load(std::memory_order_acquire);
  if (!sink) {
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

  // Zero mutex contention on RT audio render thread.
  const std::shared_ptr<AudioSink> sink = sink_.load(std::memory_order_acquire);
  if (!sink) {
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
