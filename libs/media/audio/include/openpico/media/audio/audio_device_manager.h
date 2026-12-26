#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_jitter_buffer.h"

namespace openpico::media::audio {

// Persisted prior default audio devices for Layer-3 crash safety (PIT-AUDIO-01).
struct AudioRestoreState {
  int64_t pid = 0;
  std::string prev_sink;
  std::string prev_source;
  int64_t timestamp_ms = 0;

  friend bool operator==(const AudioRestoreState&, const AudioRestoreState&) noexcept = default;
};

struct AudioDeviceHistoryEntry {
  std::string device_id;
  std::string device_name;
  AudioDeviceRole role = AudioDeviceRole::kSpeaker;
  int64_t timestamp_ms = 0;
  bool available = true;
};

struct AudioDeviceManagerOptions {
  // Empty path uses DefaultRestoreStatePath() ($XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json,
  // falling back to $XDG_STATE_HOME / $HOME/.local/state / temp_directory_path).
  std::filesystem::path restore_state_path;
  AudioClockFn clock_fn;
  // Injectable PID-liveness check for deterministic stale-restore crash-recovery tests.
  std::function<bool(int64_t pid)> is_pid_alive_fn;
  int64_t current_pid = 0;  // 0 -> ::getpid()
};

// Clean-room port of ps_service::AudioDeviceManager (WP-6 §3.2–§3.3) with Linux 3-layer crash
// safety (PIT-AUDIO-01), 14-entry PCM preference table, 3-tier fallback, and ChangeAudioConfig.
class AudioDeviceManager {
 public:
  static constexpr int64_t kAvailabilityThrottleMs = 200;  // delta <= 0xc7 skipped (WP-6 §3.2)
  static constexpr size_t kMaxSnapshotDevices = 256;
  static constexpr int32_t kMinAudioLatencyMs = 0;
  static constexpr int32_t kMaxAudioLatencyMs = 200;
  static constexpr int32_t kDefaultAudioLatencyMs = 30;

  using OutputRouteChangedCallback = std::function<void(AudioOutputRoute route)>;
  using BypassChangedCallback = std::function<void(bool bypass)>;
  using LatencyChangedCallback = std::function<void(int32_t latency_ms)>;

  explicit AudioDeviceManager(std::shared_ptr<IAudioBackend> backend,
                              AudioDeviceManagerOptions options = {});
  ~AudioDeviceManager();

  AudioDeviceManager(const AudioDeviceManager&) = delete;
  AudioDeviceManager& operator=(const AudioDeviceManager&) = delete;

  // Exact 14-entry preferred speaker PCM table verified at ps_server 0x1004727f0..0x1004728c0.
  [[nodiscard]] static std::span<const common::AudioCodecConfig> PreferredAudioFormats() noexcept;

  // Recognizes both Linux PipeWire virtual node names and upstream macOS virtual UIDs.
  [[nodiscard]] static bool IsPicoDeviceId(std::string_view device_id) noexcept;

  // Resolves default $XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json
  // (falling back to $XDG_STATE_HOME / $HOME/.local/state / temp_directory_path).
  [[nodiscard]] static std::filesystem::path DefaultRestoreStatePath();

  // Initializes backend, runs Layer-3 stale audio_restore.json recovery, and snapshots defaults.
  [[nodiscard]] common::Result Init();

  // Layer-1 clean teardown: restores prior default mic & speaker, deletes audio_restore.json,
  // and shuts down backend (destroying virtual nodes).
  void Reset();

  [[nodiscard]] common::AudioCodecConfig GetSpeakerPreferredAudioFormat() const;

  // History & availability tracking (200 ms throttled).
  void PushDefaultHistory(std::string_view device_id, std::string_view device_name,
                          AudioDeviceRole role);
  void UpdateHistoryAvailability(bool force = false);

  // Switching to/from PICO virtual devices (persists audio_restore.json before switching!).
  [[nodiscard]] common::Result SetVirtualSpeakerDefault();
  [[nodiscard]] common::Result SetVirtualMicrophoneDefault();
  [[nodiscard]] common::Result ResetSpeakerDeviceSelect();
  [[nodiscard]] common::Result ResetMicrophoneDeviceSelect();

  // Exact 3-tier restore selection: history -> Tier 1 (Headphone/USB/BT) -> Tier 2 (Built-in) -> 3.
  [[nodiscard]] std::optional<AudioDeviceInfo> PickRestoreCandidate(AudioDeviceRole role) const;
  [[nodiscard]] std::optional<AudioDeviceInfo> PickFallbackSpeakerFromSnapshot() const;
  [[nodiscard]] std::optional<AudioDeviceInfo> PickFallbackMicrophoneFromSnapshot() const;

  // Deferred mic volume/mute semantics verified in WP-6 §3.2.
  [[nodiscard]] common::Result SetMicrophoneVolume(float volume_0_to_1);
  [[nodiscard]] common::Result SetMicrophoneMute(bool muted);
  void ApplyCachedMicrophoneVolumeAndMute();

  // Exact ChangeAudioConfig JSON handler verified at ps_server 0x10015c260:
  // keys: "mic" (bool), "micVolume" (0..100, divided by 100.0f before SetMicrophoneVolume),
  //       "changeDefaultMic" (bool), "output" ("hmd"|"pc"|"both"), "bypass" (bool),
  //       "latency" (0..200 ms, clamped), "micDenoise" (bool),
  //       "desktopSpatialAudioEnabled" (bool).
  [[nodiscard]] common::Result ApplyChangeAudioConfigJson(std::string_view json_text);

  // Parses "hmd"->kHmd, "pc"->kPc, "both"->kBoth, unknown->kHmd (ConvertConfig 0x10015d6d0).
  [[nodiscard]] static AudioOutputRoute ParseOutputRoute(std::string_view output_str) noexcept;

  void SetOutputRouteChangedCallback(OutputRouteChangedCallback cb);
  void SetBypassChangedCallback(BypassChangedCallback cb);
  void SetLatencyChangedCallback(LatencyChangedCallback cb);

  [[nodiscard]] AudioConfigState ConfigState() const;
  [[nodiscard]] int32_t AudioLatencyMs() const;
  [[nodiscard]] bool MicDenoiseEnabled() const;
  [[nodiscard]] bool DesktopSpatialAudioEnabled() const;
  [[nodiscard]] const std::filesystem::path& RestoreStatePath() const noexcept {
    return restore_state_path_;
  }
  [[nodiscard]] bool RecoveredFromStaleRestore() const noexcept {
    return recovered_from_stale_restore_;
  }
  [[nodiscard]] std::vector<AudioDeviceHistoryEntry> HistorySnapshot() const;

 private:
  static bool IsExternalTier1(const AudioDeviceInfo& dev) noexcept;
  static bool IsBuiltInTier2(const AudioDeviceInfo& dev) noexcept;

  // Returns true if another live PID owns audio_restore.json (skip orphan recovery).
  bool RecoverStaleRestoreFileLocked();
  void PersistRestoreFileLocked();
  void RemoveRestoreFileLocked();
  std::optional<AudioRestoreState> ReadRestoreFileLocked() const;
  void UpdateHistoryAvailabilityLocked(bool force);
  void PushDefaultHistoryLocked(std::string_view device_id, std::string_view device_name,
                                AudioDeviceRole role);
  std::optional<AudioDeviceInfo> PickRestoreCandidateLocked(AudioDeviceRole role) const;
  std::optional<AudioDeviceInfo> PickFallbackLocked(AudioDeviceRole role) const;
  std::optional<AudioDeviceInfo> FindDeviceInSnapshotLocked(std::string_view id,
                                                            AudioDeviceRole role) const;
  common::Result RestoreRoleLocked(AudioDeviceRole role, bool* need_reset_flag);

  std::shared_ptr<IAudioBackend> backend_;
  std::filesystem::path restore_state_path_;
  AudioClockFn clock_fn_;
  std::function<bool(int64_t)> is_pid_alive_fn_;
  int64_t current_pid_ = 0;

  mutable std::mutex mutex_;
  bool initialized_ = false;
  bool need_reset_speaker_ = false;
  bool need_reset_mic_ = false;
  bool owns_restore_file_ = false;
  bool recovered_from_stale_restore_ = false;
  int64_t last_availability_update_ms_ = 0;

  std::string saved_prev_speaker_id_;
  std::string saved_prev_mic_id_;
  std::vector<AudioDeviceHistoryEntry> history_;
  std::vector<AudioDeviceInfo> speaker_snapshot_;
  std::vector<AudioDeviceInfo> mic_snapshot_;

  AudioConfigState config_state_{};
  bool cached_mic_mute_ = false;
  float cached_mic_vol_ = 1.0F;

  OutputRouteChangedCallback on_output_route_changed_;
  BypassChangedCallback on_bypass_changed_;
  LatencyChangedCallback on_latency_changed_;
};

}  // namespace openpico::media::audio
