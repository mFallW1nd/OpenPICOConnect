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
  static constexpr uint64_t kConfigFlagBit = uint64_t{1} << 40u;
  static constexpr uint64_t PackStreamConfig(uint32_t sample_rate, uint8_t channel_id) noexcept {
    return kConfigFlagBit | (static_cast<uint64_t>(channel_id) << 32u) |
           static_cast<uint64_t>(sample_rate);
  }

  mutable std::mutex mutex_;
  mutable std::mutex callback_mutex_;
  common::AudioStream local_param_{};
  common::AudioStream remote_param_{};
  // Single-word atomic config snapshot (configured | channel_id | sample_rate) prevents tearing
  // between Reset() and OnCapturedAudio() (never sends PCM on channel 0).
  std::atomic<uint64_t> packed_config_{0};
  std::shared_ptr<const MediaSendCallback> send_callback_;
  AudioStatistic stats_;
  std::atomic<bool> bypass_{false};
  std::atomic<uint64_t> sent_packets_{0};
  std::atomic<uint64_t> sent_bytes_{0};
  std::atomic<uint64_t> failed_sends_{0};
  std::atomic<uint64_t> rate_mismatches_{0};
};

// HMD mic -> Host virtual mic audio stream (WP-6 §4.2: AudioReceiveStream + ReceiverDynamic).
// Accepts 0-byte-header raw S16LE PCM packets, routes into AudioSink, and applies mic volume/mute.
class AudioReceiveStream {
 public:
  AudioReceiveStream() = default;
  ~AudioReceiveStream();

  AudioReceiveStream(const AudioReceiveStream&) = delete;
  AudioReceiveStream& operator=(const AudioReceiveStream&) = delete;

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

  // Called by host audio render backend (or tests) to pull volume/mute-adjusted S16LE frames.
  // Strictly lock-free, spinlock-free, and never executes ~AudioSink() on PipeWire's RT thread.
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
  static constexpr uint64_t kRxConfigFlagBit = uint64_t{1} << 32u;
  static constexpr uint64_t kSinkPublishedBit = uint64_t{1};
  static constexpr uint64_t kSinkActiveStep = uint64_t{2};

  class SinkAccessGuard {
   public:
    explicit SinkAccessGuard(std::atomic<uint64_t>& state) noexcept : state_(state) {
      uint64_t cur = state_.load(std::memory_order_acquire);
      while ((cur & kSinkPublishedBit) != 0u) {
        if (state_.compare_exchange_weak(cur, cur + kSinkActiveStep, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
          acquired_ = true;
          return;
        }
      }
    }
    ~SinkAccessGuard() noexcept {
      if (acquired_) {
        state_.fetch_sub(kSinkActiveStep, std::memory_order_acq_rel);
      }
    }
    SinkAccessGuard(const SinkAccessGuard&) = delete;
    SinkAccessGuard& operator=(const SinkAccessGuard&) = delete;
    [[nodiscard]] bool Acquired() const noexcept { return acquired_; }

   private:
    std::atomic<uint64_t>& state_;
    bool acquired_ = false;
  };

  std::shared_ptr<AudioSink> SwapSinkLocked(std::shared_ptr<AudioSink> new_sink);

  mutable std::mutex mutex_;
  common::AudioStream local_param_{};
  common::AudioStream remote_param_{};
  // Single-word atomic RX config (configured | expected_channel).
  std::atomic<uint64_t> packed_config_{0};
  // Control-thread-only shared_ptr owner + lock-free raw pointer & quiescent gate for RT/RX paths.
  std::shared_ptr<AudioSink> owned_sink_;
  std::atomic<AudioSink*> rt_sink_{nullptr};
  std::atomic<uint64_t> sink_access_state_{0};

  std::atomic<bool> bypass_{false};
  std::atomic<bool> mic_muted_{false};
  std::atomic<float> mic_volume_{1.0F};
  std::atomic<uint64_t> received_packets_{0};
  std::atomic<uint64_t> received_bytes_{0};
  std::atomic<uint64_t> channel_mismatches_{0};
};

}  // namespace openpico::media::audio
