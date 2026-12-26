#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>

#include "openpico/base/data_buffer.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/media/audio/audio_jitter_buffer.h"
#include "openpico/media/audio/audio_statistic.h"

namespace openpico::media::audio {

// Verified factory predicate from AudioSender::Create / AudioReceiver::Create (WP-6 §4.2):
// Only PackageType::kRaw (2) and PackageType::kDynamic (3) are valid (0-byte audio wire header).
[[nodiscard]] constexpr bool IsSupportedAudioPackageType(common::PackageType type) noexcept {
  return type == common::PackageType::kRaw || type == common::PackageType::kDynamic;
}

// Host -> HMD speaker audio stream (WP-6 §4.2: AudioSendStream + AudioSenderDynamic).
// Wire payload: RAW uncompressed S16LE interleaved PCM with ZERO audio-layer header bytes.
class AudioSendStream {
 public:
  using MediaSendCallback = std::function<bool(uint8_t channel_id, base::DataBuffer payload)>;

  AudioSendStream() = default;

  [[nodiscard]] common::Result SetLocalParam(const common::AudioStream& param);
  [[nodiscard]] common::Result SetRemoteParam(const common::AudioStream& param);
  void Reset();

  void SetSendCallback(MediaSendCallback callback);
  void EnableBypass(bool bypass) noexcept { bypass_.store(bypass, std::memory_order_release); }
  [[nodiscard]] bool IsBypassEnabled() const noexcept {
    return bypass_.load(std::memory_order_acquire);
  }

  // Validates sample_rate match, honors bypass, records AudioStatistic, and emits raw PCM.
  [[nodiscard]] bool OnCapturedAudio(std::span<const std::byte> pcm_s16le,
                                     const common::AudioCodecConfig& format);
  [[nodiscard]] bool OnCapturedSamples(std::span<const int16_t> samples,
                                       uint32_t sample_rate_hz);

  [[nodiscard]] common::AudioStream LocalParam() const;
  [[nodiscard]] uint64_t SentPacketCount() const noexcept {
    return sent_packets_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t SentByteCount() const noexcept {
    return sent_bytes_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t FailedSendCount() const noexcept {
    return failed_sends_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t SampleRateMismatchCount() const noexcept {
    return rate_mismatches_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] AudioStatistic StatsSnapshot() const;

 private:
  mutable std::mutex mutex_;
  common::AudioStream local_param_{};
  common::AudioStream remote_param_{};
  // Lock-free hot-path mirrors so OnCapturedAudio never contends on mutex_.
  std::atomic<bool> configured_{false};
  std::atomic<uint32_t> expected_sample_rate_{0};
  std::atomic<uint8_t> channel_id_{0};
  std::atomic<std::shared_ptr<const MediaSendCallback>> send_callback_;
  AudioStatistic stats_;
  std::atomic<bool> bypass_{false};
  std::atomic<uint64_t> sent_packets_{0};
  std::atomic<uint64_t> sent_bytes_{0};
  std::atomic<uint64_t> failed_sends_{0};
  std::atomic<uint64_t> rate_mismatches_{0};
};

// HMD mic -> Host virtual microphone audio stream (WP-6 §4.2: AudioReceiveStream + ReceiverDynamic).
// Accepts 0-byte-header raw S16LE PCM packets, routes into AudioSink, and applies mic volume/mute.
class AudioReceiveStream {
 public:
  AudioReceiveStream() = default;

  [[nodiscard]] common::Result SetLocalParam(const common::AudioStream& param);
  [[nodiscard]] common::Result SetRemoteParam(const common::AudioStream& param);
  void Reset();

  void AttachSink(std::shared_ptr<AudioSink> sink);
  [[nodiscard]] std::shared_ptr<AudioSink> Sink() const;

  void EnableBypass(bool bypass) noexcept { bypass_.store(bypass, std::memory_order_release); }
  [[nodiscard]] bool IsBypassEnabled() const noexcept {
    return bypass_.load(std::memory_order_acquire);
  }

  void SetMicMute(bool muted) noexcept { mic_muted_.store(muted, std::memory_order_release); }
  [[nodiscard]] bool IsMicMuted() const noexcept {
    return mic_muted_.load(std::memory_order_acquire);
  }
  void SetMicVolume(float volume_0_to_1) noexcept;
  [[nodiscard]] float MicVolume() const noexcept {
    return mic_volume_.load(std::memory_order_acquire);
  }

  // Called by MediaTransport on incoming raw PCM packet (0-byte audio wire header).
  [[nodiscard]] bool OnReceiveMediaData(uint8_t channel_id, std::span<const std::byte> raw_pcm);

  // Called by host audio render backend (or test harness) to pull volume/mute-adjusted S16LE frames.
  size_t PullRenderedSamples(std::span<int16_t> out_samples,
                             AudioPullResult* out_pull_result = nullptr);

  [[nodiscard]] common::AudioStream LocalParam() const;
  [[nodiscard]] uint64_t ReceivedPacketCount() const noexcept {
    return received_packets_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t ReceivedByteCount() const noexcept {
    return received_bytes_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] uint64_t ChannelMismatchCount() const noexcept {
    return channel_mismatches_.load(std::memory_order_relaxed);
  }

 private:
  mutable std::mutex mutex_;
  common::AudioStream local_param_{};
  common::AudioStream remote_param_{};
  // Lock-free hot-path mirrors so OnReceiveMediaData and PullRenderedSamples never lock mutex_.
  std::atomic<bool> configured_{false};
  std::atomic<uint32_t> expected_channel_{0};
  std::atomic<std::shared_ptr<AudioSink>> sink_;

  std::atomic<bool> bypass_{false};
  std::atomic<bool> mic_muted_{false};
  std::atomic<float> mic_volume_{1.0F};
  std::atomic<uint64_t> received_packets_{0};
  std::atomic<uint64_t> received_bytes_{0};
  std::atomic<uint64_t> channel_mismatches_{0};
};

}  // namespace openpico::media::audio
