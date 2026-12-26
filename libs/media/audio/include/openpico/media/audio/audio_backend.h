#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/media/audio/audio_ring_buffer.h"

namespace openpico::media::audio {

// Canonical Linux PipeWire node identifiers (WP-6 §5.2–§5.3 & ADR-0003 §4.2).
inline constexpr std::string_view kPicoVirtualSpeakerNodeName = "pico_virtual_speaker";
inline constexpr std::string_view kPicoVirtualSpeakerDisplayName = "PICO Virtual Speaker";
inline constexpr std::string_view kPicoVirtualMicNodeName = "pico_virtual_microphone";
inline constexpr std::string_view kPicoVirtualMicDisplayName = "PICO Virtual Microphone";

// Upstream macOS virtual HAL UIDs (WP-6 §2.2), also recognized by IsPicoDeviceId().
inline constexpr std::string_view kPicoMacSpeakerUid = "PicoVirtualSpeaker_UID";
inline constexpr std::string_view kPicoMacSpeakerIoUid = "PicoVirtualSpeaker_IO_UID";
inline constexpr std::string_view kPicoMacMicUid = "PicoVirtualMicrophone_UID";
inline constexpr std::string_view kPicoMacMicIoUid = "PicoVirtualMicrophone_IO_UID";

// Exact 0..8 transport classification verified at ps_server GetDeviceTransportType (0x1001e17ec).
enum class AudioDeviceTransportType : uint32_t {
  kUnknown = 0,
  kBuiltIn = 1,
  kUsb = 2,
  kBluetooth = 3,
  kHdmi = 4,
  kDisplayPort = 5,
  kThunderbolt = 6,
  kAirPlay = 7,
  kVirtual = 8,
};

enum class AudioDeviceRole : uint32_t {
  kSpeaker = 0,
  kMicrophone = 1,
};

// Matches DESIGN-0001 §4.4 AudioOutputRoute and common::AudioOutputType 1:1.
enum class AudioOutputRoute : uint32_t {
  kHmd = 0,
  kPc = 1,
  kBoth = 2,
};

[[nodiscard]] constexpr common::AudioOutputType ToCommonOutputType(
    AudioOutputRoute route) noexcept {
  return static_cast<common::AudioOutputType>(static_cast<uint32_t>(route));
}

[[nodiscard]] constexpr AudioOutputRoute FromCommonOutputType(
    common::AudioOutputType type) noexcept {
  return static_cast<AudioOutputRoute>(static_cast<uint32_t>(type));
}

[[nodiscard]] std::string_view ToString(AudioDeviceTransportType type) noexcept;

struct AudioDeviceInfo {
  std::string id;    // PipeWire node.name (or macOS UID)
  std::string name;  // Human-readable node.description
  AudioDeviceRole role = AudioDeviceRole::kSpeaker;
  AudioDeviceTransportType transport_type = AudioDeviceTransportType::kUnknown;
  bool is_headphone = false;
  bool is_virtual = false;
  bool is_default = false;
  float volume = 1.0F;
  bool muted = false;

  friend bool operator==(const AudioDeviceInfo&, const AudioDeviceInfo&) noexcept = default;
};

struct AudioConfigState {
  bool mic_enabled = true;
  float mic_volume = 1.0F;  // [0.0, 1.0]
  bool change_default_mic = true;
  AudioOutputRoute output = AudioOutputRoute::kBoth;
  bool bypass = false;
  int32_t latency_ms = 30;  // [0, 200] ms (default 30 ms from settings.json)
  bool mic_denoise = true;
  bool desktop_spatial_audio_enabled = true;

  friend bool operator==(const AudioConfigState&, const AudioConfigState&) noexcept = default;
};

// Strictly lock-free PCM callbacks invoked from RT PipeWire thread (or test harness).
using AudioCaptureCallback = std::function<void(std::span<const int16_t> interleaved_s16_480f)>;
using AudioRenderCallback = std::function<void(std::span<int16_t> out_interleaved_s16_480f)>;

class IAudioBackend {
 public:
  virtual ~IAudioBackend() = default;

  virtual common::Result Initialize() = 0;
  virtual void Shutdown() = 0;
  [[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

  virtual common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) = 0;
  virtual void StopSpeakerCapture() = 0;
  [[nodiscard]] virtual bool IsCapturing() const noexcept = 0;

  virtual common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) = 0;
  virtual void StopVirtualMicrophone() = 0;
  [[nodiscard]] virtual bool IsRendering() const noexcept = 0;

  virtual void SetMicMute(bool muted) = 0;
  virtual void SetMicVolume(float volume_0_to_1) = 0;

  [[nodiscard]] virtual std::vector<AudioDeviceInfo> GetSpeakers() const = 0;
  [[nodiscard]] virtual std::vector<AudioDeviceInfo> GetMicrophones() const = 0;
  [[nodiscard]] virtual std::string GetDefaultSpeakerId() const = 0;
  [[nodiscard]] virtual std::string GetDefaultMicrophoneId() const = 0;
  virtual common::Result SetDefaultSpeaker(std::string_view device_id) = 0;
  virtual common::Result SetDefaultMicrophone(std::string_view device_id) = 0;

  [[nodiscard]] virtual bool IsFormatSupported(const common::AudioCodecConfig& config) const {
    return config.codec_type == common::AudioCodecType::kPcm && config.channels > 0 &&
           config.sample_depth == kDefaultSampleDepthBits && config.sample_rate > 0;
  }
};

// Deterministic headless backend for CI and unit tests (zero PipeWire daemon dependency).
class NullTestAudioBackend final : public IAudioBackend {
 public:
  NullTestAudioBackend();

  common::Result Initialize() override;
  void Shutdown() override;
  [[nodiscard]] bool IsInitialized() const noexcept override {
    return initialized_.load(std::memory_order_acquire);
  }

  common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) override;
  void StopSpeakerCapture() override;
  [[nodiscard]] bool IsCapturing() const noexcept override {
    return capturing_.load(std::memory_order_acquire);
  }

  common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) override;
  void StopVirtualMicrophone() override;
  [[nodiscard]] bool IsRendering() const noexcept override {
    return rendering_.load(std::memory_order_acquire);
  }

  void SetMicMute(bool muted) override;
  void SetMicVolume(float volume_0_to_1) override;

  [[nodiscard]] std::vector<AudioDeviceInfo> GetSpeakers() const override;
  [[nodiscard]] std::vector<AudioDeviceInfo> GetMicrophones() const override;
  [[nodiscard]] std::string GetDefaultSpeakerId() const override;
  [[nodiscard]] std::string GetDefaultMicrophoneId() const override;
  common::Result SetDefaultSpeaker(std::string_view device_id) override;
  common::Result SetDefaultMicrophone(std::string_view device_id) override;

  // Test instrumentation helpers:
  void SetSpeakers(std::vector<AudioDeviceInfo> speakers);
  void SetMicrophones(std::vector<AudioDeviceInfo> microphones);
  void InjectCapturedSamples(std::span<const int16_t> samples);
  bool PullRenderedSamples(std::span<int16_t> out_samples);

  [[nodiscard]] AudioOutputRoute ActiveCaptureRoute() const noexcept {
    return active_route_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool AppliedMicMuted() const noexcept {
    return mic_muted_.load(std::memory_order_acquire);
  }
  [[nodiscard]] float AppliedMicVolume() const noexcept {
    return mic_volume_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint32_t SetMicVolumeCallCount() const noexcept {
    return set_mic_vol_calls_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint32_t SetMicMuteCallCount() const noexcept {
    return set_mic_mute_calls_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool VirtualSpeakerVisible() const noexcept {
    return virtual_speaker_visible_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool VirtualMicVisible() const noexcept {
    return virtual_mic_visible_.load(std::memory_order_acquire);
  }

 private:
  mutable std::mutex mutex_;
  std::atomic<bool> initialized_{false};
  std::atomic<bool> capturing_{false};
  std::atomic<bool> rendering_{false};
  std::atomic<bool> virtual_speaker_visible_{false};
  std::atomic<bool> virtual_mic_visible_{false};
  std::atomic<AudioOutputRoute> active_route_{AudioOutputRoute::kHmd};
  std::atomic<bool> mic_muted_{false};
  std::atomic<float> mic_volume_{1.0F};
  std::atomic<uint32_t> set_mic_vol_calls_{0};
  std::atomic<uint32_t> set_mic_mute_calls_{0};

  std::vector<AudioDeviceInfo> speakers_;
  std::vector<AudioDeviceInfo> microphones_;
  std::string default_speaker_id_;
  std::string default_mic_id_;

  AudioCaptureCallback capture_cb_;
  AudioRenderCallback render_cb_;
  AudioChunkRepacketizer repacketizer_;
};

}  // namespace openpico::media::audio
