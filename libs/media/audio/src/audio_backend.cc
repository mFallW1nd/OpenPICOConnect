#include "openpico/media/audio/audio_backend.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "openpico/common/error_codes.h"

namespace openpico::media::audio {

std::string_view ToString(AudioDeviceTransportType type) noexcept {
  switch (type) {
    case AudioDeviceTransportType::kUnknown:
      return "Unknown";
    case AudioDeviceTransportType::kBuiltIn:
      return "BuiltIn";
    case AudioDeviceTransportType::kUsb:
      return "USB";
    case AudioDeviceTransportType::kBluetooth:
      return "Bluetooth";
    case AudioDeviceTransportType::kHdmi:
      return "HDMI";
    case AudioDeviceTransportType::kDisplayPort:
      return "DisplayPort";
    case AudioDeviceTransportType::kThunderbolt:
      return "Thunderbolt";
    case AudioDeviceTransportType::kAirPlay:
      return "AirPlay";
    case AudioDeviceTransportType::kVirtual:
      return "Virtual";
  }
  return "Unknown";
}

// -----------------------------------------------------------------------------
// NullTestAudioBackend
// -----------------------------------------------------------------------------

NullTestAudioBackend::NullTestAudioBackend() {
  AudioDeviceInfo builtin_spk{};
  builtin_spk.id = "alsa_output.pci-builtin.analog-stereo";
  builtin_spk.name = "Built-in Analog Speaker";
  builtin_spk.role = AudioDeviceRole::kSpeaker;
  builtin_spk.transport_type = AudioDeviceTransportType::kBuiltIn;
  builtin_spk.is_default = true;
  speakers_.push_back(builtin_spk);
  default_speaker_id_ = builtin_spk.id;

  AudioDeviceInfo builtin_mic{};
  builtin_mic.id = "alsa_input.pci-builtin.analog-stereo";
  builtin_mic.name = "Built-in Analog Microphone";
  builtin_mic.role = AudioDeviceRole::kMicrophone;
  builtin_mic.transport_type = AudioDeviceTransportType::kBuiltIn;
  builtin_mic.is_default = true;
  microphones_.push_back(builtin_mic);
  default_mic_id_ = builtin_mic.id;
}

common::Result NullTestAudioBackend::Initialize() {
  std::lock_guard<std::mutex> lock(mutex_);
  initialized_ = true;
  return common::Result::Ok();
}

void NullTestAudioBackend::Shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);
  capturing_ = false;
  rendering_ = false;
  virtual_speaker_visible_ = false;
  virtual_mic_visible_ = false;
  capture_cb_ = nullptr;
  render_cb_ = nullptr;
  repacketizer_.Reset();
  initialized_ = false;
}

common::Result NullTestAudioBackend::StartSpeakerCapture(AudioOutputRoute route,
                                                         AudioCaptureCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_) {
    return common::errors::engine::kAudioDeviceNotInited;
  }
  active_route_ = route;
  if (route == AudioOutputRoute::kPc) {
    capturing_ = false;
    capture_cb_ = nullptr;
    return common::Result::Ok();
  }
  if (!cb) {
    return common::errors::engine::kAudioDeviceInvalidParam;
  }
  repacketizer_.Reset();
  capture_cb_ = std::move(cb);
  capturing_ = true;
  if (route == AudioOutputRoute::kHmd) {
    virtual_speaker_visible_ = true;
  }
  return common::Result::Ok();
}

void NullTestAudioBackend::StopSpeakerCapture() {
  std::lock_guard<std::mutex> lock(mutex_);
  capturing_ = false;
  virtual_speaker_visible_ = false;
  capture_cb_ = nullptr;
  repacketizer_.Reset();
}

common::Result NullTestAudioBackend::StartVirtualMicrophone(bool set_as_default,
                                                            AudioRenderCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_) {
    return common::errors::engine::kAudioDeviceNotInited;
  }
  if (!cb) {
    return common::errors::engine::kAudioDeviceInvalidParam;
  }
  render_cb_ = std::move(cb);
  rendering_ = true;
  virtual_mic_visible_ = true;
  if (set_as_default) {
    default_mic_id_ = std::string(kPicoVirtualMicNodeName);
  }
  return common::Result::Ok();
}

void NullTestAudioBackend::StopVirtualMicrophone() {
  std::lock_guard<std::mutex> lock(mutex_);
  rendering_ = false;
  virtual_mic_visible_ = false;
  render_cb_ = nullptr;
}

void NullTestAudioBackend::SetMicMute(bool muted) {
  std::lock_guard<std::mutex> lock(mutex_);
  mic_muted_ = muted;
  ++set_mic_mute_calls_;
}

void NullTestAudioBackend::SetMicVolume(float volume_0_to_1) {
  if (!std::isfinite(volume_0_to_1)) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  mic_volume_ = std::clamp(volume_0_to_1, 0.0F, 1.0F);
  ++set_mic_vol_calls_;
}

std::vector<AudioDeviceInfo> NullTestAudioBackend::GetSpeakers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AudioDeviceInfo> out = speakers_;
  if (virtual_speaker_visible_) {
    AudioDeviceInfo v{};
    v.id = std::string(kPicoVirtualSpeakerNodeName);
    v.name = std::string(kPicoVirtualSpeakerDisplayName);
    v.role = AudioDeviceRole::kSpeaker;
    v.transport_type = AudioDeviceTransportType::kVirtual;
    v.is_virtual = true;
    out.push_back(std::move(v));
  }
  for (auto& d : out) {
    d.is_default = (d.id == default_speaker_id_);
  }
  return out;
}

std::vector<AudioDeviceInfo> NullTestAudioBackend::GetMicrophones() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AudioDeviceInfo> out = microphones_;
  if (virtual_mic_visible_) {
    AudioDeviceInfo v{};
    v.id = std::string(kPicoVirtualMicNodeName);
    v.name = std::string(kPicoVirtualMicDisplayName);
    v.role = AudioDeviceRole::kMicrophone;
    v.transport_type = AudioDeviceTransportType::kVirtual;
    v.is_virtual = true;
    out.push_back(std::move(v));
  }
  for (auto& d : out) {
    d.is_default = (d.id == default_mic_id_);
  }
  return out;
}

std::string NullTestAudioBackend::GetDefaultSpeakerId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return default_speaker_id_;
}

std::string NullTestAudioBackend::GetDefaultMicrophoneId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return default_mic_id_;
}

common::Result NullTestAudioBackend::SetDefaultSpeaker(std::string_view device_id) {
  if (device_id.empty()) {
    return common::errors::engine::kAudioDeviceInvalidParam;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (device_id == kPicoVirtualSpeakerNodeName || device_id == kPicoMacSpeakerUid) {
    virtual_speaker_visible_ = true;
  }
  default_speaker_id_ = std::string(device_id);
  return common::Result::Ok();
}

common::Result NullTestAudioBackend::SetDefaultMicrophone(std::string_view device_id) {
  if (device_id.empty()) {
    return common::errors::engine::kAudioDeviceInvalidParam;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (device_id == kPicoVirtualMicNodeName || device_id == kPicoMacMicUid) {
    virtual_mic_visible_ = true;
  }
  default_mic_id_ = std::string(device_id);
  return common::Result::Ok();
}

void NullTestAudioBackend::SetSpeakers(std::vector<AudioDeviceInfo> speakers) {
  std::lock_guard<std::mutex> lock(mutex_);
  speakers_ = std::move(speakers);
}

void NullTestAudioBackend::SetMicrophones(std::vector<AudioDeviceInfo> microphones) {
  std::lock_guard<std::mutex> lock(mutex_);
  microphones_ = std::move(microphones);
}

void NullTestAudioBackend::InjectCapturedSamples(std::span<const int16_t> samples) {
  AudioCaptureCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!capturing_ || !capture_cb_) {
      return;
    }
    (void)repacketizer_.PushS16(samples);
    cb = capture_cb_;
    (void)repacketizer_.DrainChunks(cb);
  }
}

bool NullTestAudioBackend::PullRenderedSamples(std::span<int16_t> out_samples) {
  AudioRenderCallback cb;
  bool muted = false;
  float vol = 1.0F;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!rendering_ || !render_cb_) {
      if (!out_samples.empty()) {
        std::memset(out_samples.data(), 0, out_samples.size_bytes());
      }
      return false;
    }
    cb = render_cb_;
    muted = mic_muted_;
    vol = mic_volume_;
  }
  cb(out_samples);
  if (muted) {
    std::memset(out_samples.data(), 0, out_samples.size_bytes());
  } else {
    ApplyGainS16(out_samples, vol);
  }
  return true;
}

}  // namespace openpico::media::audio
