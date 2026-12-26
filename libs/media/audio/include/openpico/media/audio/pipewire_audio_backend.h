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

// Lock-free atomic health telemetry snapshot for PipeWireAudioBackend (safe from any thread).
struct PipeWireAudioStats {
  uint64_t capture_rt_callbacks = 0;
  uint64_t capture_dispatched_chunks = 0;
  uint64_t capture_overflow_samples = 0;
  uint64_t capture_corrupted_chunks = 0;
  uint64_t capture_stream_errors = 0;
  uint64_t mic_rt_callbacks = 0;
  uint64_t mic_pulled_chunks = 0;
  uint64_t mic_stream_errors = 0;
  uint32_t negotiated_capture_rate = 0;
  uint32_t negotiated_capture_channels = 0;
  uint32_t negotiated_mic_rate = 0;
  uint32_t negotiated_mic_channels = 0;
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

  [[nodiscard]] PipeWireAudioStats StatsSnapshot() const noexcept;

  // Helper exposed for unit-testing PipeWire property -> AudioDeviceTransportType classification.
  [[nodiscard]] static AudioDeviceTransportType ClassifyPipeWireTransport(
      std::string_view bus, std::string_view api_name, std::string_view node_name,
      bool is_virtual) noexcept;

  // Pure helper parsing WirePlumber 0.4/0.5 metadata values (JSON {"name":"..."}, JSON string,
  // or plain Spa:String) while trimming whitespace and rejecting malformed JSON/null values.
  [[nodiscard]] static std::string ExtractNameFromMetadataValue(std::string_view value);

  // Pure helper resolving the effective default device ID from PipeWire metadata and node list.
  // Prefers WirePlumber's active default.audio.{sink,source} over stale configured entries while
  // still surfacing dangling pico_virtual_* configured defaults for crash/teardown recovery.
  [[nodiscard]] static std::string ResolveEffectiveDefaultDevice(
      std::string_view default_name, std::string_view configured_name,
      std::string_view pico_virtual_name, AudioDeviceRole role,
      const std::vector<AudioDeviceInfo>& known_nodes);

  // Pure helper selecting the physical Audio/Sink node to tap in "both" monitor mode.
  // Prefers active default.audio.sink (never pico_virtual_speaker) over stale configured sink.
  [[nodiscard]] static std::string ResolveMonitorTargetSink(
      std::string_view default_sink_name, std::string_view configured_sink_name,
      std::string_view pico_speaker_name, const std::vector<AudioDeviceInfo>& known_nodes);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace openpico::media::audio
