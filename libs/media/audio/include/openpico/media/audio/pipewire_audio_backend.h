#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/result.h"
#include "openpico/media/audio/audio_backend.h"

namespace openpico::media::audio {

struct PipeWireBackendOptions {
  std::string speaker_node_name{kPicoVirtualSpeakerNodeName};
  std::string speaker_description{kPicoVirtualSpeakerDisplayName};
  std::string mic_node_name{kPicoVirtualMicNodeName};
  std::string mic_description{kPicoVirtualMicDisplayName};
  // When false, SetDefaultSpeaker/SetDefaultMicrophone become safe no-ops (useful in CI tests
  // running against a developer's live desktop PipeWire session).
  bool allow_default_switching = true;
  uint32_t connect_timeout_ms = 1000;
};

// Native Linux userspace virtual audio backend built on libpipewire-0.3 (ADR-0003 §4.2, WP-6 §5).
// Uses PIMPL so PipeWire C headers never leak into downstream C++23 translation units.
class PipeWireAudioBackend final : public IAudioBackend {
 public:
  explicit PipeWireAudioBackend(PipeWireBackendOptions options = {});
  ~PipeWireAudioBackend() override;

  PipeWireAudioBackend(const PipeWireAudioBackend&) = delete;
  PipeWireAudioBackend& operator=(const PipeWireAudioBackend&) = delete;

  // Returns true if compiled with libpipewire-0.3 support (OPENPICO_HAS_PIPEWIRE).
  [[nodiscard]] static bool IsCompiledWithPipeWire() noexcept;

  common::Result Initialize() override;
  void Shutdown() override;
  [[nodiscard]] bool IsInitialized() const noexcept override;

  common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) override;
  void StopSpeakerCapture() override;
  [[nodiscard]] bool IsCapturing() const noexcept override;

  common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) override;
  void StopVirtualMicrophone() override;
  [[nodiscard]] bool IsRendering() const noexcept override;

  void SetMicMute(bool muted) override;
  void SetMicVolume(float volume_0_to_1) override;

  [[nodiscard]] std::vector<AudioDeviceInfo> GetSpeakers() const override;
  [[nodiscard]] std::vector<AudioDeviceInfo> GetMicrophones() const override;
  [[nodiscard]] std::string GetDefaultSpeakerId() const override;
  [[nodiscard]] std::string GetDefaultMicrophoneId() const override;
  common::Result SetDefaultSpeaker(std::string_view device_id) override;
  common::Result SetDefaultMicrophone(std::string_view device_id) override;

  // Helper exposed for unit-testing PipeWire property -> AudioDeviceTransportType classification.
  [[nodiscard]] static AudioDeviceTransportType ClassifyPipeWireTransport(
      std::string_view bus, std::string_view api_name, std::string_view node_name,
      bool is_virtual) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace openpico::media::audio
