// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/result.h"

namespace openpico::vr {

inline constexpr std::string_view kOpenPicoDriverName = "openpico";
inline constexpr std::string_view kDriverVersionStampFilename = ".openpico_driver_version";

enum class SteamVrInstallKind : uint8_t {
  kNone = 0,
  kCustom = 1,
  kNativeSteam = 2,
  kFlatpakSteam = 3,
};

struct SteamVrInstallation {
  bool found = false;
  SteamVrInstallKind kind = SteamVrInstallKind::kNone;
  std::filesystem::path steamvr_root;
  std::filesystem::path openvrpaths_file;
};

struct SteamVrDiscoveryOptions {
  std::filesystem::path home_dir;             // Empty -> $HOME
  std::filesystem::path xdg_config_home;      // Empty -> $XDG_CONFIG_HOME
  std::filesystem::path custom_steamvr_path;  // Highest-priority SteamVR install override
  std::filesystem::path openvrpaths_override; // Explicit openvrpaths.vrpath file path override
  bool allow_env_overrides = true;
};

struct DriverInstallResult {
  bool refreshed_files = false;
  bool updated_vrpath = false;
  std::filesystem::path installed_driver_dir;
  std::filesystem::path openvrpaths_file;
  std::string installed_version;
};

// Discovers Linux SteamVR installations (~/.local/share/Steam, ~/.steam/steam, Flatpak Steam,
// custom override) and manages atomic, version-stamped driver registration in openvrpaths.vrpath.
class SteamVrManager {
 public:
  [[nodiscard]] static SteamVrInstallation DiscoverInstallation(
      const SteamVrDiscoveryOptions& options = {});

  [[nodiscard]] static std::filesystem::path ResolveOpenVrPathsFile(
      const SteamVrDiscoveryOptions& options = {},
      SteamVrInstallKind install_kind = SteamVrInstallKind::kNativeSteam);

  // Atomically writes UTF-8 content using O_CREAT | O_EXCL | O_NOFOLLOW + fsync + rename.
  [[nodiscard]] static common::Result AtomicWriteFile(const std::filesystem::path& target_path,
                                                      std::string_view content);

  // Reads all currently registered external_drivers from openvrpaths.vrpath.
  [[nodiscard]] static common::StatusOr<std::vector<std::string>> ListRegisteredDrivers(
      const std::filesystem::path& openvrpaths_file);

  // Registers driver_dir inside openvrpaths.vrpath while preserving all other external drivers
  // and unrelated JSON keys, and writes the driver version stamp inside driver_dir.
  [[nodiscard]] static common::Result RegisterDriver(
      const std::filesystem::path& driver_dir, std::string_view driver_version,
      const SteamVrDiscoveryOptions& options = {});

  // Removes driver_dir (and any previous openpico driver entries) from openvrpaths.vrpath while
  // preserving all other external drivers and JSON keys.
  [[nodiscard]] static common::Result UnregisterDriver(
      const std::filesystem::path& driver_dir, const SteamVrDiscoveryOptions& options = {});

  // Reads/checks driver version stamp file inside driver_dir.
  [[nodiscard]] static std::optional<std::string> ReadDriverVersionStamp(
      const std::filesystem::path& driver_dir);
  [[nodiscard]] static bool IsDriverVersionCurrent(const std::filesystem::path& driver_dir,
                                                   std::string_view expected_version);

  // Installs or refreshes driver files from source_driver_dir into install_driver_dir whenever
  // the version stamp mismatches or is absent, then registers install_driver_dir atomically.
  [[nodiscard]] static common::StatusOr<DriverInstallResult> InstallOrRefreshDriver(
      const std::filesystem::path& source_driver_dir,
      const std::filesystem::path& install_driver_dir, std::string_view expected_version,
      const SteamVrDiscoveryOptions& options = {});
};

}  // namespace openpico::vr
