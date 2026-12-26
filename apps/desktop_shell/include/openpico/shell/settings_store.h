#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openpico::shell {

struct ControllerPose {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  double pitch = 0.0;
  double yaw = 0.0;
  double roll = 0.0;
};

struct ControllerPosePair {
  ControllerPose left;
  ControllerPose right;
};

struct VirtualDisplayCacheEntry {
  std::string display_id;
  int32_t width = 2560;
  int32_t height = 1440;
  int32_t frame_rate = 60;
  int32_t position_x = 0;
  int32_t position_y = 0;
  int32_t rotation = 0;
};

struct BodyJointDescriptor {
  std::string_view key;
  int32_t joint_type;
  int32_t default_enabled;
};

// Exact 14 Swift body-tracking joints & jointType enum IDs (WP-8 §8.2 & §8.3 `pp`).
inline constexpr std::array<BodyJointDescriptor, 14> kBodyJointDescriptors = {{
    {"Waist", 0, 1},
    {"LeftHip", 1, 0},
    {"RightHip", 2, 0},
    {"LeftKnee", 4, 1},
    {"RightKnee", 5, 1},
    {"Chest", 9, 1},
    {"LeftFoot", 10, 1},
    {"RightFoot", 11, 1},
    {"LeftShoulder", 16, 0},
    {"RightShoulder", 17, 0},
    {"LeftElbow", 18, 1},
    {"RightElbow", 19, 1},
    {"LeftWrist", 20, 0},
    {"RightWrist", 21, 0},
}};

// XDG config persistence & exact WP-8 wire serialization store.
class SettingsStore {
 public:
  explicit SettingsStore(std::filesystem::path config_dir = DefaultConfigDir());

  [[nodiscard]] static std::filesystem::path DefaultConfigDir();
  [[nodiscard]] static std::filesystem::path DefaultLogDir();

  [[nodiscard]] const std::filesystem::path& ConfigDir() const noexcept { return config_dir_; }

  // Atomically writes a file via <path>.tmp.<pid>.<seq> + fsync() + rename().
  [[nodiscard]] static bool WriteFileAtomic(const std::filesystem::path& path,
                                            std::string_view content);

  // Settings (settings.json) with full WP-8 validation, clamping, and legacy migration.
  [[nodiscard]] static nlohmann::json DefaultSettings();
  [[nodiscard]] static nlohmann::json ValidateAndNormalizeSettings(nlohmann::json raw);
  [[nodiscard]] nlohmann::json LoadSettings();
  bool SaveSettings(const nlohmann::json& settings);

  // Applies single-key or paired-key UI mutation matching ui/src/domain/settings.ts.
  [[nodiscard]] static nlohmann::json ApplyMutation(const nlohmann::json& current,
                                                    std::string_view section,
                                                    const std::vector<std::string>& key_path,
                                                    const nlohmann::json& value);

  // discovery.json ("public" | "private").
  [[nodiscard]] std::string LoadDiscoveryMode();
  bool SaveDiscoveryMode(std::string_view mode);

  // security.json (defaults to guestMode: true for offline-first Linux).
  [[nodiscard]] bool LoadGuestMode();
  bool SaveGuestMode(bool guest_mode);

  // version.txt (controls first-install flag).
  [[nodiscard]] std::string LoadVersion();
  bool SaveVersion(std::string_view version);

  // detect_results.json.
  [[nodiscard]] nlohmann::json LoadDetectResults();
  bool SaveDetectResults(const nlohmann::json& results);

  // swift.ini (14-joint [tracker] INI file).
  [[nodiscard]] static nlohmann::json DefaultBoneSettings();
  [[nodiscard]] nlohmann::json LoadBoneSettings();
  bool SaveBoneSettings(const nlohmann::json& bones);

  // user_virtual_displays.json (per-UID virtual display layout cache).
  [[nodiscard]] std::vector<VirtualDisplayCacheEntry> LoadVirtualDisplays(
      std::string_view uid = "0");
  bool SaveVirtualDisplays(std::string_view uid,
                           const std::vector<VirtualDisplayCacheEntry>& displays);
  bool UpsertVirtualDisplay(std::string_view uid, const VirtualDisplayCacheEntry& entry);
  bool RemoveVirtualDisplay(std::string_view uid, std::string_view display_id);
  bool ClearVirtualDisplays(std::string_view uid = "0");

  // controller_pose.json + 5 built-in presets ("tr", "rr", "nr", "ir", "sr").
  [[nodiscard]] static ControllerPosePair BuiltinPosePreset(std::string_view preset_id,
                                                            std::string_view device_family);
  [[nodiscard]] ControllerPosePair LoadControllerPose(std::string_view app_id = "default",
                                                      std::string_view device_family = "pico4");
  bool SaveControllerPose(std::string_view app_id, const ControllerPosePair& pose);

  // ---------------------------------------------------------------------------
  // Exact WP-8 Wire Transforms & Config Serializers (§6.1 & §8.3)
  // ---------------------------------------------------------------------------

  // WP-8 §8.3 `E(codec)`: AVC non-smooth/sd up to 1000 Mbps; others 600 Mbps.
  [[nodiscard]] static int32_t MaxBitrateMbps(std::string_view codec,
                                              std::string_view resolution = "ultra") noexcept;

  // WP-8 §8.3 `dp(resolution)`: 1728, 1920, 2208, 2592, 3120, 3480, 4320, 5184.
  [[nodiscard]] static int32_t ResolutionToPerEyePixels(std::string_view resolution) noexcept;

  // WP-8 §8.3 `hp(dpvrClarityMode)`: 1->2800x2588, 2->4200x3882, 3->5600x5176.
  [[nodiscard]] static std::pair<int32_t, int32_t> DpvrClarityToDimensions(
      int32_t clarity_mode) noexcept;

  // WP-8 §8.3: Both game and desktop sharpenRate cap at 0.95 when >= 95.
  [[nodiscard]] static double NormalizeSharpenRateForWire(double percent) noexcept;

  // WP-8 §8.3: Non-DPVR gamma scales by 0.9; DPVR sends raw dpvrGamma.
  [[nodiscard]] static double NormalizeGammaForWire(const nlohmann::json& settings);

  // WP-8 §8.3: controllerSensitivity sends round(0.5 * val).
  [[nodiscard]] static int32_t NormalizeControllerSensitivityForWire(double percent) noexcept;

  // WP-8 §8.3 `lp()` — serializes `game` + `lab` fields into `ChangeConfigEvent.contents.game`.
  [[nodiscard]] static nlohmann::json BuildGameConfigWire(const nlohmann::json& settings,
                                                          bool perf_panel_enabled);

  // WP-8 §6.1 — serializes `desktop` fields with normalized `sharpenRate`.
  [[nodiscard]] static nlohmann::json BuildDesktopConfigWire(const nlohmann::json& settings);

  // WP-8 §8.3 `up()` — serializes `audio` fields (`volume` -> `micVolume`).
  [[nodiscard]] static nlohmann::json BuildAudioConfigWire(const nlohmann::json& settings);

  // OpenPICOConnect Linux extension settings (`vrcftOscEnabled`, `vrcftOscPort`,
  // `hdr10Enabled`, `pchEdge`).
  [[nodiscard]] static nlohmann::json BuildLinuxConfigWire(const nlohmann::json& settings);

  // WP-8 §6.1 `lc()` — FLAT `connect` payload (`verification: bool`, `token: string`).
  [[nodiscard]] static nlohmann::json BuildConnectConfigWire(
      const nlohmann::json& settings,
      bool guest_mode,
      std::string_view token = "",
      std::string_view discovery_mode = "public");

  // WP-8 §8.3 `pp()` — serializes 14-element `{jointType, enableFlag}` array.
  [[nodiscard]] static nlohmann::json BuildBodyTrackerWire(const nlohmann::json& bones);

  // WP-8 §6.1 `SFI#87694` — full `InitializePICOConnectInfoEvent` payload.
  [[nodiscard]] static nlohmann::json BuildInitializeInfoEvent(
      const nlohmann::json& settings,
      const nlohmann::json& bones,
      const std::vector<VirtualDisplayCacheEntry>& virtual_displays,
      bool guest_mode,
      std::string_view token,
      std::string_view os_version,
      std::string_view cpu_model,
      int32_t memory_gb,
      std::string_view gpu_model,
      std::string_view discovery_mode = "public");

 private:
  [[nodiscard]] std::optional<std::string> ReadFileString(const std::filesystem::path& path) const;
  [[nodiscard]] static int32_t DefaultBitrateForTier(std::string_view tier) noexcept;
  [[nodiscard]] static double ClampOrDefault(double val, double min_val, double max_val,
                                             double def_val) noexcept;

  std::filesystem::path config_dir_;
};

}  // namespace openpico::shell
