#include "openpico/media/audio/audio_device_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <system_error>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/desktop_stream_params.h"
#include "openpico/common/error_codes.h"

namespace openpico::media::audio {

namespace {

constexpr common::AudioCodecConfig MakePcmFormat(uint32_t channels, uint32_t sample_rate) {
  common::AudioCodecConfig cfg{};
  cfg.codec_type = common::AudioCodecType::kPcm;
  cfg.channels = channels;
  cfg.sample_depth = 16;
  cfg.sample_rate = sample_rate;
  return cfg;
}

// Exact 14-entry preferred speaker PCM priority table verified in
// __GLOBAL__sub_I_audio_device_manager.cpp (ps_server 0x1004727f0..0x1004728c0, WP-6 §3.2).
constexpr std::array<common::AudioCodecConfig, 14> kPreferredAudioFormats = {{
    MakePcmFormat(2, 48000),
    MakePcmFormat(2, 44100),
    MakePcmFormat(2, 16000),
    MakePcmFormat(2, 96000),
    MakePcmFormat(2, 32000),
    MakePcmFormat(2, 8000),
    MakePcmFormat(1, 48000),
    MakePcmFormat(1, 44100),
    MakePcmFormat(1, 16000),
    MakePcmFormat(1, 96000),
    MakePcmFormat(1, 32000),
    MakePcmFormat(1, 8000),
    MakePcmFormat(1, 192000),
    MakePcmFormat(2, 192000),
}};

constexpr size_t kMaxRestoreFileBytes = 64u * 1024u;

class FdGuard {
 public:
  explicit FdGuard(int fd) noexcept : fd_(fd) {}
  ~FdGuard() noexcept { Close(); }
  FdGuard(const FdGuard&) = delete;
  FdGuard& operator=(const FdGuard&) = delete;

  [[nodiscard]] int Get() const noexcept { return fd_; }
  int Close() noexcept {
    if (fd_ < 0) {
      return 0;
    }
    const int rc = ::close(fd_);
    fd_ = -1;
    return rc;
  }

 private:
  int fd_ = -1;
};

bool StartsWithOpenPicoCaseInsensitive(std::string_view name) noexcept {
  constexpr std::string_view kPrefix = "openpico";
  if (name.size() < kPrefix.size()) {
    return false;
  }
  for (size_t i = 0; i < kPrefix.size(); ++i) {
    const auto c = static_cast<unsigned char>(name[i]);
    if (std::tolower(c) != static_cast<unsigned char>(kPrefix[i])) {
      return false;
    }
  }
  return true;
}

bool IsProcessOpenPicoBinary(pid_t pid) noexcept {
  // Check /proc/<pid>/comm first (short kernel task name, max 15 chars + '\n').
  const std::string comm_path = "/proc/" + std::to_string(static_cast<long long>(pid)) + "/comm";
  const int fd = ::open(comm_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    FdGuard guard(fd);
    char buf[64]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1u);
    if (n > 0) {
      std::string_view comm(buf, static_cast<size_t>(n));
      while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) {
        comm.remove_suffix(1u);
      }
      if (StartsWithOpenPicoCaseInsensitive(comm)) {
        return true;
      }
    }
  }

  // Fallback to /proc/<pid>/exe symlink basename (handles renamed threads or >15-char binaries).
  const std::string exe_path = "/proc/" + std::to_string(static_cast<long long>(pid)) + "/exe";
  char link_buf[4096]{};
  const ssize_t link_len = ::readlink(exe_path.c_str(), link_buf, sizeof(link_buf) - 1u);
  if (link_len > 0) {
    std::string_view target(link_buf, static_cast<size_t>(link_len));
    if (const size_t slash = target.rfind('/'); slash != std::string_view::npos) {
      target.remove_prefix(slash + 1u);
    }
    if (StartsWithOpenPicoCaseInsensitive(target)) {
      return true;
    }
  }
  return false;
}

bool DefaultIsPidAlive(int64_t pid) noexcept {
  if (pid <= 0 || pid > static_cast<int64_t>(std::numeric_limits<pid_t>::max())) {
    return false;
  }
  const auto native_pid = static_cast<pid_t>(pid);
  if (::kill(native_pid, 0) != 0) {
    // ESRCH -> dead; EPERM -> recycled PID owned by another UID (not our daemon).
    return false;
  }
  return IsProcessOpenPicoBinary(native_pid);
}

bool EnsureSecureParentDir(const std::filesystem::path& parent) {
  if (parent.empty()) {
    return true;
  }
  struct stat st{};
  bool existed = (::lstat(parent.c_str(), &st) == 0);
  if (!existed) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec || ::lstat(parent.c_str(), &st) != 0) {
      return false;
    }
  }
  if (!S_ISDIR(st.st_mode)) {
    // Reject symlinks or non-directory parent paths.
    return false;
  }
  const uid_t my_uid = ::geteuid();
  if ((st.st_mode & S_ISVTX) == 0 && st.st_uid != my_uid) {
    return false;
  }
  const std::string dir_name = parent.filename().string();
  if ((!existed || dir_name.starts_with("openpico")) && st.st_uid == my_uid) {
    (void)::chmod(parent.c_str(), 0700);
  }
  return true;
}

bool WriteAllFd(int fd, std::string_view data) noexcept {
  size_t written_total = 0;
  while (written_total < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written_total, data.size() - written_total);
    if (n > 0) {
      written_total += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool FsyncFd(int fd) noexcept {
  while (true) {
    if (::fsync(fd) == 0) {
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
}

uint64_t NextTempNonce() noexcept {
  static std::atomic<uint64_t> seq{0};
  const uint64_t s = seq.fetch_add(1u, std::memory_order_relaxed);
  try {
    std::random_device rd;
    const uint64_t r = (static_cast<uint64_t>(rd()) << 32u) ^ static_cast<uint64_t>(rd());
    return r ^ (s * uint64_t{0x9E3779B97F4A7C15});
  } catch (...) {
    return (static_cast<uint64_t>(base::TimestampMs()) << 16u) ^ s;
  }
}

}  // namespace

std::span<const common::AudioCodecConfig> AudioDeviceManager::PreferredAudioFormats() noexcept {
  return kPreferredAudioFormats;
}

bool AudioDeviceManager::IsPicoDeviceId(std::string_view device_id) noexcept {
  return device_id == kPicoVirtualSpeakerNodeName || device_id == kPicoVirtualMicNodeName ||
         device_id == kPicoMacSpeakerUid || device_id == kPicoMacSpeakerIoUid ||
         device_id == kPicoMacMicUid || device_id == kPicoMacMicIoUid;
}

std::filesystem::path AudioDeviceManager::DefaultRestoreStatePath() {
  // Prefer $XDG_RUNTIME_DIR (tmpfs per-boot, immune to cross-reboot PID reuse; PIT-AUDIO-01).
  if (const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR");
      xdg_runtime != nullptr && xdg_runtime[0] == '/') {
    return std::filesystem::path(common::DefaultRuntimeDir()) / "audio_restore.json";
  }
  if (const char* xdg_state = std::getenv("XDG_STATE_HOME");
      xdg_state != nullptr && xdg_state[0] == '/') {
    return std::filesystem::path(xdg_state) / "openpicoconnect" / "audio_restore.json";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
    return std::filesystem::path(home) / ".local" / "state" / "openpicoconnect" /
           "audio_restore.json";
  }
  // UID-scoped /tmp fallback (/tmp/openpicoconnect_<uid>/audio_restore.json).
  return std::filesystem::path(common::DefaultRuntimeDir()) / "audio_restore.json";
}

AudioOutputRoute AudioDeviceManager::ParseOutputRoute(std::string_view output_str) noexcept {
  // Exact mapping verified at StreamingSessionExternal::ConvertConfig (0x10015d6d0).
  if (output_str == "hmd") {
    return AudioOutputRoute::kHmd;
  }
  if (output_str == "pc") {
    return AudioOutputRoute::kPc;
  }
  if (output_str == "both") {
    return AudioOutputRoute::kBoth;
  }
  return AudioOutputRoute::kHmd;
}

AudioDeviceManager::AudioDeviceManager(std::shared_ptr<IAudioBackend> backend,
                                       AudioDeviceManagerOptions options)
    : backend_(std::move(backend)),
      restore_state_path_(options.restore_state_path.empty()
                              ? DefaultRestoreStatePath()
                              : std::move(options.restore_state_path)),
      clock_fn_(std::move(options.clock_fn)),
      is_pid_alive_fn_(options.is_pid_alive_fn ? std::move(options.is_pid_alive_fn)
                                               : std::function<bool(int64_t)>(DefaultIsPidAlive)),
      current_pid_(options.current_pid > 0 ? options.current_pid
                                           : static_cast<int64_t>(::getpid())) {}

AudioDeviceManager::~AudioDeviceManager() {
  Reset();
}

common::Result AudioDeviceManager::Init() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!backend_) {
    return common::errors::service::kAudioDeviceModuleNotInited;
  }
  const common::Result init_res = backend_->Initialize();
  if (!init_res) {
    return init_res;
  }

  initialized_ = true;
  UpdateHistoryAvailabilityLocked(/*force=*/true);

  // Layer-3 crash safety (PIT-AUDIO-01): check & recover stale audio_restore.json from dead PID.
  const bool owned_by_other_live_pid = RecoverStaleRestoreFileLocked();

  // Refresh availability after any recovery switch and snapshot initial default speaker & mic.
  UpdateHistoryAvailabilityLocked(/*force=*/true);

  // Reboot/tmpfs crash safety: if audio_restore.json vanished on reboot while WirePlumber
  // persisted default.configured.audio.{sink,source} = pico_virtual_*, recover immediately.
  std::string def_spk = backend_->GetDefaultSpeakerId();
  if (!owned_by_other_live_pid && IsPicoDeviceId(def_spk)) {
    if (const auto fb = PickFallbackLocked(AudioDeviceRole::kSpeaker); fb.has_value()) {
      OPENPICO_LOG_WARN(
          "AudioDeviceManager::Init recovering orphaned PICO default speaker '{}' -> '{}'",
          def_spk, fb->id);
      if (backend_->SetDefaultSpeaker(fb->id).ok()) {
        recovered_from_stale_restore_ = true;
        def_spk = fb->id;
      }
    }
  }
  if (!def_spk.empty() && !IsPicoDeviceId(def_spk)) {
    const auto found = FindDeviceInSnapshotLocked(def_spk, AudioDeviceRole::kSpeaker);
    PushDefaultHistoryLocked(def_spk, found ? found->name : def_spk, AudioDeviceRole::kSpeaker);
  }

  std::string def_mic = backend_->GetDefaultMicrophoneId();
  if (!owned_by_other_live_pid && IsPicoDeviceId(def_mic)) {
    if (const auto fb = PickFallbackLocked(AudioDeviceRole::kMicrophone); fb.has_value()) {
      OPENPICO_LOG_WARN(
          "AudioDeviceManager::Init recovering orphaned PICO default mic '{}' -> '{}'",
          def_mic, fb->id);
      if (backend_->SetDefaultMicrophone(fb->id).ok()) {
        recovered_from_stale_restore_ = true;
        def_mic = fb->id;
      }
    }
  }
  if (!def_mic.empty() && !IsPicoDeviceId(def_mic)) {
    const auto found = FindDeviceInSnapshotLocked(def_mic, AudioDeviceRole::kMicrophone);
    PushDefaultHistoryLocked(def_mic, found ? found->name : def_mic, AudioDeviceRole::kMicrophone);
  }

  return common::Result::Ok();
}

void AudioDeviceManager::Reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || !backend_) {
    return;
  }

  // Layer-1 clean teardown: restore defaults BEFORE destroying virtual nodes!
  // Only delete audio_restore.json if this instance owns it AND both restores succeeded.
  (void)RestoreRoleLocked(AudioDeviceRole::kMicrophone, &need_reset_mic_);
  (void)RestoreRoleLocked(AudioDeviceRole::kSpeaker, &need_reset_speaker_);
  if (owns_restore_file_ && !need_reset_mic_ && !need_reset_speaker_) {
    RemoveRestoreFileLocked();
  }

  history_.clear();
  speaker_snapshot_.clear();
  mic_snapshot_.clear();
  saved_prev_speaker_id_.clear();
  saved_prev_mic_id_.clear();
  backend_->Shutdown();
  initialized_ = false;
}

common::AudioCodecConfig AudioDeviceManager::GetSpeakerPreferredAudioFormat() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_) {
    for (const auto& fmt : kPreferredAudioFormats) {
      if (backend_->IsFormatSupported(fmt)) {
        return fmt;
      }
    }
  }
  return DefaultPcmCodecConfig();
}

void AudioDeviceManager::PushDefaultHistory(std::string_view device_id,
                                            std::string_view device_name, AudioDeviceRole role) {
  std::lock_guard<std::mutex> lock(mutex_);
  PushDefaultHistoryLocked(device_id, device_name, role);
}

void AudioDeviceManager::PushDefaultHistoryLocked(std::string_view device_id,
                                                  std::string_view device_name,
                                                  AudioDeviceRole role) {
  if (device_id.empty() || IsPicoDeviceId(device_id)) {
    return;
  }
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  // Deduplicate by (device_id, role), moving the latest entry to back (most recent).
  std::erase_if(history_, [&](const AudioDeviceHistoryEntry& entry) {
    return entry.device_id == device_id && entry.role == role;
  });

  AudioDeviceHistoryEntry entry{};
  entry.device_id = std::string(device_id);
  entry.device_name = device_name.empty() ? std::string(device_id) : std::string(device_name);
  entry.role = role;
  entry.timestamp_ms = now_ms;
  entry.available = true;
  history_.push_back(std::move(entry));
}

void AudioDeviceManager::UpdateHistoryAvailability(bool force) {
  std::lock_guard<std::mutex> lock(mutex_);
  UpdateHistoryAvailabilityLocked(force);
}

void AudioDeviceManager::UpdateHistoryAvailabilityLocked(bool force) {
  if (!backend_) {
    return;
  }
  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  if (!force && last_availability_update_ms_ > 0 &&
      (now_ms - last_availability_update_ms_) < kAvailabilityThrottleMs) {
    return;
  }
  last_availability_update_ms_ = now_ms;

  speaker_snapshot_ = backend_->GetSpeakers();
  if (speaker_snapshot_.size() > kMaxSnapshotDevices) {
    speaker_snapshot_.resize(kMaxSnapshotDevices);
  }
  mic_snapshot_ = backend_->GetMicrophones();
  if (mic_snapshot_.size() > kMaxSnapshotDevices) {
    mic_snapshot_.resize(kMaxSnapshotDevices);
  }

  for (auto& entry : history_) {
    entry.available = FindDeviceInSnapshotLocked(entry.device_id, entry.role).has_value();
  }
}

std::optional<AudioDeviceInfo> AudioDeviceManager::FindDeviceInSnapshotLocked(
    std::string_view id, AudioDeviceRole role) const {
  const auto& list = (role == AudioDeviceRole::kSpeaker) ? speaker_snapshot_ : mic_snapshot_;
  for (const auto& dev : list) {
    if (dev.id == id) {
      return dev;
    }
  }
  return std::nullopt;
}

bool AudioDeviceManager::IsExternalTier1(const AudioDeviceInfo& dev) noexcept {
  if (dev.is_headphone) {
    return true;
  }
  if (dev.id.starts_with("BuiltInHeadphoneOutputDevice") ||
      dev.id.starts_with("BuiltInHeadphoneInputDevice")) {
    return true;
  }
  return dev.transport_type == AudioDeviceTransportType::kUsb ||
         dev.transport_type == AudioDeviceTransportType::kBluetooth;
}

bool AudioDeviceManager::IsBuiltInTier2(const AudioDeviceInfo& dev) noexcept {
  if (dev.is_virtual || IsExternalTier1(dev)) {
    return false;
  }
  if (dev.id.starts_with("BuiltInSpeakerDevice") ||
      dev.id.starts_with("BuiltInMicrophoneDevice")) {
    return dev.transport_type == AudioDeviceTransportType::kUnknown ||
           dev.transport_type == AudioDeviceTransportType::kBuiltIn;
  }
  return dev.transport_type == AudioDeviceTransportType::kBuiltIn;
}

std::optional<AudioDeviceInfo> AudioDeviceManager::PickRestoreCandidate(
    AudioDeviceRole role) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return PickRestoreCandidateLocked(role);
}

std::optional<AudioDeviceInfo> AudioDeviceManager::PickRestoreCandidateLocked(
    AudioDeviceRole role) const {
  for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
    if (it->role != role || !it->available || IsPicoDeviceId(it->device_id)) {
      continue;
    }
    if (auto found = FindDeviceInSnapshotLocked(it->device_id, role); found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

std::optional<AudioDeviceInfo> AudioDeviceManager::PickFallbackSpeakerFromSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return PickFallbackLocked(AudioDeviceRole::kSpeaker);
}

std::optional<AudioDeviceInfo> AudioDeviceManager::PickFallbackMicrophoneFromSnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return PickFallbackLocked(AudioDeviceRole::kMicrophone);
}

std::optional<AudioDeviceInfo> AudioDeviceManager::PickFallbackLocked(AudioDeviceRole role) const {
  const auto& list = (role == AudioDeviceRole::kSpeaker) ? speaker_snapshot_ : mic_snapshot_;

  // Tier 1: External / Headphone / USB / Bluetooth.
  for (const auto& dev : list) {
    if (!IsPicoDeviceId(dev.id) && IsExternalTier1(dev)) {
      return dev;
    }
  }
  // Tier 2: Built-in analog speaker / microphone.
  for (const auto& dev : list) {
    if (!IsPicoDeviceId(dev.id) && IsBuiltInTier2(dev)) {
      return dev;
    }
  }
  // Tier 3: First remaining non-PICO device (e.g., HDMI/DP).
  for (const auto& dev : list) {
    if (!IsPicoDeviceId(dev.id)) {
      return dev;
    }
  }
  return std::nullopt;
}

common::Result AudioDeviceManager::SetVirtualSpeakerDefault() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || !backend_) {
    return common::errors::service::kAudioDeviceModuleNotInited;
  }

  UpdateHistoryAvailabilityLocked(/*force=*/true);
  const bool prev_need_reset = need_reset_speaker_;
  const std::string prev_saved_id = saved_prev_speaker_id_;
  const bool prev_owned = owns_restore_file_;

  const std::string cur_spk = backend_->GetDefaultSpeakerId();
  if (!cur_spk.empty() && !IsPicoDeviceId(cur_spk)) {
    const auto found = FindDeviceInSnapshotLocked(cur_spk, AudioDeviceRole::kSpeaker);
    PushDefaultHistoryLocked(cur_spk, found ? found->name : cur_spk, AudioDeviceRole::kSpeaker);
    saved_prev_speaker_id_ = cur_spk;
  }

  need_reset_speaker_ = true;
  PersistRestoreFileLocked();
  const common::Result res = backend_->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName);
  if (!res) {
    OPENPICO_LOG_WARN("AudioDeviceManager failed to set virtual speaker default: {}",
                      res.ToString());
    need_reset_speaker_ = prev_need_reset;
    saved_prev_speaker_id_ = prev_saved_id;
    if (!need_reset_speaker_ && !need_reset_mic_) {
      if (!prev_owned) {
        RemoveRestoreFileLocked();
      }
    } else if (owns_restore_file_) {
      PersistRestoreFileLocked();
    }
  } else {
    OPENPICO_LOG_INFO("AudioDeviceManager switched default speaker '{}' -> '{}'", cur_spk,
                      kPicoVirtualSpeakerNodeName);
  }
  return res;
}

common::Result AudioDeviceManager::SetVirtualMicrophoneDefault() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || !backend_) {
    return common::errors::service::kAudioDeviceModuleNotInited;
  }

  UpdateHistoryAvailabilityLocked(/*force=*/true);
  const bool prev_need_reset = need_reset_mic_;
  const std::string prev_saved_id = saved_prev_mic_id_;
  const bool prev_owned = owns_restore_file_;

  const std::string cur_mic = backend_->GetDefaultMicrophoneId();
  if (!cur_mic.empty() && !IsPicoDeviceId(cur_mic)) {
    const auto found = FindDeviceInSnapshotLocked(cur_mic, AudioDeviceRole::kMicrophone);
    PushDefaultHistoryLocked(cur_mic, found ? found->name : cur_mic, AudioDeviceRole::kMicrophone);
    saved_prev_mic_id_ = cur_mic;
  }

  need_reset_mic_ = true;
  PersistRestoreFileLocked();
  const common::Result res = backend_->SetDefaultMicrophone(kPicoVirtualMicNodeName);
  if (!res) {
    OPENPICO_LOG_WARN("AudioDeviceManager failed to set virtual mic default: {}", res.ToString());
    need_reset_mic_ = prev_need_reset;
    saved_prev_mic_id_ = prev_saved_id;
    if (!need_reset_speaker_ && !need_reset_mic_) {
      if (!prev_owned) {
        RemoveRestoreFileLocked();
      }
    } else if (owns_restore_file_) {
      PersistRestoreFileLocked();
    }
  } else {
    OPENPICO_LOG_INFO("AudioDeviceManager switched default mic '{}' -> '{}'", cur_mic,
                      kPicoVirtualMicNodeName);
  }
  return res;
}

common::Result AudioDeviceManager::RestoreRoleLocked(AudioDeviceRole role, bool* need_reset_flag) {
  if (need_reset_flag == nullptr || !(*need_reset_flag)) {
    return common::Result::Ok();
  }
  if (!backend_) {
    return common::errors::service::kAudioDeviceModuleNotInited;
  }

  UpdateHistoryAvailabilityLocked(/*force=*/true);
  auto target = PickRestoreCandidateLocked(role);
  if (!target.has_value()) {
    target = PickFallbackLocked(role);
  }

  if (!target.has_value()) {
    *need_reset_flag = false;
    return common::Result::Ok();
  }

  if (role == AudioDeviceRole::kSpeaker) {
    const common::Result res = backend_->SetDefaultSpeaker(target->id);
    if (!res) {
      OPENPICO_LOG_WARN("AudioDeviceManager failed to restore default speaker '{}': {}",
                        target->id, res.ToString());
      return res;
    }
    OPENPICO_LOG_INFO("AudioDeviceManager restored default speaker -> '{}'", target->id);
    *need_reset_flag = false;
    saved_prev_speaker_id_.clear();
    if (!need_reset_mic_) {
      if (owns_restore_file_) {
        RemoveRestoreFileLocked();
      }
    } else if (owns_restore_file_) {
      PersistRestoreFileLocked();
    }
    return res;
  }

  const common::Result res = backend_->SetDefaultMicrophone(target->id);
  if (!res) {
    OPENPICO_LOG_WARN("AudioDeviceManager failed to restore default mic '{}': {}", target->id,
                      res.ToString());
    return res;
  }
  OPENPICO_LOG_INFO("AudioDeviceManager restored default mic -> '{}'", target->id);
  *need_reset_flag = false;
  saved_prev_mic_id_.clear();
  if (!need_reset_speaker_) {
    if (owns_restore_file_) {
      RemoveRestoreFileLocked();
    }
  } else if (owns_restore_file_) {
    PersistRestoreFileLocked();
  }
  return res;
}

common::Result AudioDeviceManager::ResetSpeakerDeviceSelect() {
  std::lock_guard<std::mutex> lock(mutex_);
  return RestoreRoleLocked(AudioDeviceRole::kSpeaker, &need_reset_speaker_);
}

common::Result AudioDeviceManager::ResetMicrophoneDeviceSelect() {
  std::lock_guard<std::mutex> lock(mutex_);
  return RestoreRoleLocked(AudioDeviceRole::kMicrophone, &need_reset_mic_);
}

common::Result AudioDeviceManager::SetMicrophoneVolume(float volume_0_to_1) {
  if (!std::isfinite(volume_0_to_1) || volume_0_to_1 < 0.0F || volume_0_to_1 > 1.0F) {
    return common::errors::engine::kAudioDeviceInvalidParam;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  cached_mic_vol_ = volume_0_to_1;
  config_state_.mic_volume = volume_0_to_1;

  // Exact upstream deferred volume semantics (WP-6 §3.2): defer if muted or not yet rendering.
  if (!backend_ || cached_mic_mute_ || !backend_->IsRendering()) {
    return common::Result::Ok();
  }
  backend_->SetMicVolume(cached_mic_vol_);
  return common::Result::Ok();
}

common::Result AudioDeviceManager::SetMicrophoneMute(bool muted) {
  std::lock_guard<std::mutex> lock(mutex_);
  cached_mic_mute_ = muted;
  config_state_.mic_enabled = !muted;

  if (!backend_ || !backend_->IsRendering()) {
    return common::Result::Ok();
  }
  backend_->SetMicMute(cached_mic_mute_);
  // On unmute, immediately flush cached volume to backend (WP-6 §3.2).
  if (!cached_mic_mute_) {
    backend_->SetMicVolume(cached_mic_vol_);
  }
  return common::Result::Ok();
}

void AudioDeviceManager::ApplyCachedMicrophoneVolumeAndMute() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!backend_ || !backend_->IsRendering()) {
    return;
  }
  backend_->SetMicMute(cached_mic_mute_);
  if (!cached_mic_mute_) {
    backend_->SetMicVolume(cached_mic_vol_);
  }
}

common::Result AudioDeviceManager::ApplyChangeAudioConfigJson(std::string_view json_text) {
  const auto doc = nlohmann::json::parse(json_text.begin(), json_text.end(), nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    return common::errors::service::kInvalidPICOConnectConfig;
  }

  std::optional<AudioOutputRoute> new_output;
  std::optional<bool> new_bypass;
  std::optional<int32_t> new_latency_ms;

  if (const auto it = doc.find("mic"); it != doc.end() && it->is_boolean()) {
    const common::Result r = SetMicrophoneMute(!it->get<bool>());
    if (!r) {
      return r;
    }
  }

  if (const auto it = doc.find("micVolume"); it != doc.end() && it->is_number()) {
    // Upstream ps_server (0x10015c524..0x10015c530) divides JSON micVolume [0, 100] by 100.0f
    // before passing [0.0, 1.0] into AudioDeviceManager::SetMicrophoneVolume.
    // Parse as double first so out-of-range JSON exponents never trigger float-cast-overflow UB.
    const double vol_pct = it->get<double>();
    if (!std::isfinite(vol_pct) || vol_pct < 0.0 || vol_pct > 100.0) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }
    const common::Result r = SetMicrophoneVolume(static_cast<float>(vol_pct / 100.0));
    if (!r) {
      return r;
    }
  }

  if (const auto it = doc.find("changeDefaultMic"); it != doc.end() && it->is_boolean()) {
    const bool change_default = it->get<bool>();
    const common::Result r =
        change_default ? SetVirtualMicrophoneDefault() : ResetMicrophoneDeviceSelect();
    if (!r) {
      return r;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.change_default_mic = change_default;
    }
  }

  if (const auto it = doc.find("output"); it != doc.end() && it->is_string()) {
    const AudioOutputRoute route = ParseOutputRoute(it->get<std::string>());
    const common::Result r =
        (route == AudioOutputRoute::kHmd) ? SetVirtualSpeakerDefault() : ResetSpeakerDeviceSelect();
    if (!r) {
      return r;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.output = route;
    }
    new_output = route;
  }

  if (const auto it = doc.find("bypass"); it != doc.end() && it->is_boolean()) {
    const bool bypass = it->get<bool>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.bypass = bypass;
    }
    new_bypass = bypass;
  }

  if (const auto it = doc.find("latency"); it != doc.end() && it->is_number()) {
    const double raw_ms = it->get<double>();
    if (!std::isfinite(raw_ms)) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }
    const double clamped_d =
        std::clamp(raw_ms, static_cast<double>(kMinAudioLatencyMs),
                   static_cast<double>(kMaxAudioLatencyMs));
    const auto clamped_ms = static_cast<int32_t>(std::lround(clamped_d));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.latency_ms = clamped_ms;
    }
    OPENPICO_LOG_INFO("AudioDeviceManager updated audio latency={}ms (raw={})", clamped_ms, raw_ms);
    new_latency_ms = clamped_ms;
  }

  if (const auto it = doc.find("micDenoise"); it != doc.end() && it->is_boolean()) {
    const bool denoise = it->get<bool>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.mic_denoise = denoise;
    }
    OPENPICO_LOG_INFO("AudioDeviceManager updated micDenoise={} (HMD-side processing)", denoise);
  }

  if (const auto it = doc.find("desktopSpatialAudioEnabled");
      it != doc.end() && it->is_boolean()) {
    const bool spatial = it->get<bool>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_state_.desktop_spatial_audio_enabled = spatial;
    }
    OPENPICO_LOG_INFO("AudioDeviceManager updated desktopSpatialAudioEnabled={}", spatial);
  }

  OutputRouteChangedCallback output_cb;
  BypassChangedCallback bypass_cb;
  LatencyChangedCallback latency_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    output_cb = on_output_route_changed_;
    bypass_cb = on_bypass_changed_;
    latency_cb = on_latency_changed_;
  }
  if (new_output.has_value() && output_cb) {
    output_cb(*new_output);
  }
  if (new_bypass.has_value() && bypass_cb) {
    bypass_cb(*new_bypass);
  }
  if (new_latency_ms.has_value() && latency_cb) {
    latency_cb(*new_latency_ms);
  }
  return common::Result::Ok();
}

void AudioDeviceManager::SetOutputRouteChangedCallback(OutputRouteChangedCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_output_route_changed_ = std::move(cb);
}

void AudioDeviceManager::SetBypassChangedCallback(BypassChangedCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_bypass_changed_ = std::move(cb);
}

void AudioDeviceManager::SetLatencyChangedCallback(LatencyChangedCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_latency_changed_ = std::move(cb);
}

AudioConfigState AudioDeviceManager::ConfigState() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_state_;
}

int32_t AudioDeviceManager::AudioLatencyMs() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_state_.latency_ms;
}

bool AudioDeviceManager::MicDenoiseEnabled() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_state_.mic_denoise;
}

bool AudioDeviceManager::DesktopSpatialAudioEnabled() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_state_.desktop_spatial_audio_enabled;
}

std::vector<AudioDeviceHistoryEntry> AudioDeviceManager::HistorySnapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return history_;
}

std::optional<AudioRestoreState> AudioDeviceManager::ReadRestoreFileLocked() const {
  // Open with O_NOFOLLOW | O_NONBLOCK to prevent symlink traversal and FIFO hangs.
  const int fd =
      ::open(restore_state_path_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return std::nullopt;
  }
  FdGuard guard(fd);

  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxRestoreFileBytes) {
    return std::nullopt;
  }

  std::string content;
  content.reserve(static_cast<size_t>(st.st_size));
  char buf[4096];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      if (content.size() + static_cast<size_t>(n) > kMaxRestoreFileBytes) {
        return std::nullopt;
      }
      content.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    return std::nullopt;
  }

  const auto doc = nlohmann::json::parse(content.begin(), content.end(), nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    return std::nullopt;
  }
  AudioRestoreState state{};
  if (const auto it = doc.find("pid"); it != doc.end() && it->is_number_integer()) {
    state.pid = it->get<int64_t>();
  }
  if (const auto it = doc.find("prev_sink"); it != doc.end() && it->is_string()) {
    state.prev_sink = it->get<std::string>();
  }
  if (const auto it = doc.find("prev_source"); it != doc.end() && it->is_string()) {
    state.prev_source = it->get<std::string>();
  }
  if (const auto it = doc.find("timestamp_ms"); it != doc.end() && it->is_number_integer()) {
    state.timestamp_ms = it->get<int64_t>();
  }
  return state;
}

void AudioDeviceManager::PersistRestoreFileLocked() {
  const auto parent = restore_state_path_.parent_path();
  if (!EnsureSecureParentDir(parent)) {
    OPENPICO_LOG_WARN("Refusing to write audio restore file into insecure parent: {}",
                      parent.string());
    return;
  }

  // Refuse to clobber a non-regular target (e.g. symlink or FIFO placed at restore_state_path_).
  struct stat dst_st{};
  if (::lstat(restore_state_path_.c_str(), &dst_st) == 0 && !S_ISREG(dst_st.st_mode)) {
    OPENPICO_LOG_WARN("Refusing to overwrite non-regular audio restore path: {}",
                      restore_state_path_.string());
    return;
  }

  const int64_t now_ms = clock_fn_ ? clock_fn_() : base::TimestampMs();
  const nlohmann::json doc = {
      {"pid", current_pid_},
      {"prev_sink", saved_prev_speaker_id_},
      {"prev_source", saved_prev_mic_id_},
      {"timestamp_ms", now_ms},
  };
  const std::string payload =
      doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + '\n';

  // Open an exclusive, non-symlink 0600 temp file in the same directory for atomic replace.
  std::filesystem::path tmp_path;
  int fd = -1;
  for (int attempt = 0; attempt < 8; ++attempt) {
    const uint64_t nonce = NextTempNonce();
    const std::string tmp_name = "." + restore_state_path_.filename().string() + "." +
                                 std::to_string(static_cast<long long>(::getpid())) + "." +
                                 std::to_string(nonce) + ".tmp";
    tmp_path = parent.empty() ? std::filesystem::path(tmp_name) : (parent / tmp_name);
    fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
      break;
    }
    if (errno != EEXIST) {
      break;
    }
  }
  if (fd < 0) {
    OPENPICO_LOG_WARN("Failed to create temp audio restore file: {}", tmp_path.string());
    return;
  }

  FdGuard guard(fd);
  (void)::fchmod(fd, 0600);
  if (!WriteAllFd(fd, payload) || !FsyncFd(fd) || guard.Close() != 0) {
    OPENPICO_LOG_WARN("Failed to write/fsync audio restore temp file: {}", tmp_path.string());
    (void)::unlink(tmp_path.c_str());
    return;
  }

  std::error_code ec;
  std::filesystem::rename(tmp_path, restore_state_path_, ec);
  if (ec) {
    OPENPICO_LOG_WARN("Failed to atomically rename audio restore file: {}", ec.message());
    (void)::unlink(tmp_path.c_str());
    return;
  }
  owns_restore_file_ = true;
}

void AudioDeviceManager::RemoveRestoreFileLocked() {
  std::error_code ec;
  std::filesystem::remove(restore_state_path_, ec);
  owns_restore_file_ = false;
}

bool AudioDeviceManager::RecoverStaleRestoreFileLocked() {
  const auto stale = ReadRestoreFileLocked();
  if (!stale.has_value()) {
    return false;
  }
  if (stale->pid != current_pid_ && is_pid_alive_fn_ && is_pid_alive_fn_(stale->pid)) {
    return true;  // Another live OpenPICOConnect instance owns this file.
  }

  OPENPICO_LOG_WARN("Recovering stale audio_restore.json from crashed pid={}", stale->pid);

  bool all_restores_ok = true;

  const std::string cur_spk = backend_->GetDefaultSpeakerId();
  std::string target_spk;
  if (!stale->prev_sink.empty() && !IsPicoDeviceId(stale->prev_sink)) {
    if (FindDeviceInSnapshotLocked(stale->prev_sink, AudioDeviceRole::kSpeaker).has_value()) {
      target_spk = stale->prev_sink;
    } else if (IsPicoDeviceId(cur_spk)) {
      if (const auto fb = PickFallbackLocked(AudioDeviceRole::kSpeaker); fb.has_value()) {
        target_spk = fb->id;
      }
    }
  } else if (IsPicoDeviceId(cur_spk)) {
    if (const auto fb = PickFallbackLocked(AudioDeviceRole::kSpeaker); fb.has_value()) {
      target_spk = fb->id;
    }
  }
  if (!target_spk.empty()) {
    if (backend_->SetDefaultSpeaker(target_spk).ok()) {
      recovered_from_stale_restore_ = true;
    } else {
      OPENPICO_LOG_WARN("AudioDeviceManager failed stale speaker restore -> '{}'", target_spk);
      all_restores_ok = false;
    }
  }

  const std::string cur_mic = backend_->GetDefaultMicrophoneId();
  std::string target_mic;
  if (!stale->prev_source.empty() && !IsPicoDeviceId(stale->prev_source)) {
    if (FindDeviceInSnapshotLocked(stale->prev_source, AudioDeviceRole::kMicrophone).has_value()) {
      target_mic = stale->prev_source;
    } else if (IsPicoDeviceId(cur_mic)) {
      if (const auto fb = PickFallbackLocked(AudioDeviceRole::kMicrophone); fb.has_value()) {
        target_mic = fb->id;
      }
    }
  } else if (IsPicoDeviceId(cur_mic)) {
    if (const auto fb = PickFallbackLocked(AudioDeviceRole::kMicrophone); fb.has_value()) {
      target_mic = fb->id;
    }
  }
  if (!target_mic.empty()) {
    if (backend_->SetDefaultMicrophone(target_mic).ok()) {
      recovered_from_stale_restore_ = true;
    } else {
      OPENPICO_LOG_WARN("AudioDeviceManager failed stale mic restore -> '{}'", target_mic);
      all_restores_ok = false;
    }
  }

  if (all_restores_ok) {
    RemoveRestoreFileLocked();
  }
  return false;
}

}  // namespace openpico::media::audio
