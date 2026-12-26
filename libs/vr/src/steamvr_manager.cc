// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/steamvr_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/unique_handle.h"
#include "openpico/common/error_codes.h"

namespace openpico::vr {

namespace {

using Json = nlohmann::json;

constexpr uint64_t kMaxVrPathFileBytes = 4ULL * 1024ULL * 1024ULL;  // 4 MiB hard cap
constexpr uint64_t kMaxVersionStampBytes = 4096ULL;

std::atomic<uint64_t> g_tmp_seq{1ULL};

bool ReadRegularFileNoFollow(const std::filesystem::path& path, uint64_t max_bytes,
                             std::string* out_content, bool* out_not_found,
                             common::Result* out_error) {
  if (out_not_found != nullptr) {
    *out_not_found = false;
  }
  base::UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd) {
    if (errno == ENOENT) {
      if (out_not_found != nullptr) {
        *out_not_found = true;
      }
      return false;
    }
    if (out_error != nullptr) {
      const char* msg = (errno == ELOOP) ? "Refusing to open symlink file"
                                         : "Failed to open regular file safely";
      *out_error = common::Result(common::kDomainEngine, 0x03EEU, msg);
    }
    return false;
  }

  struct stat st {};
  if (::fstat(fd.Get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    if (out_error != nullptr) {
      *out_error =
          common::Result(common::kDomainEngine, 0x03EEU, "Refusing non-regular file target");
    }
    return false;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
    if (out_error != nullptr) {
      *out_error = common::Result(common::kDomainEngine, 0x03EEU, "File exceeds maximum size cap");
    }
    return false;
  }

  std::string content;
  content.reserve(static_cast<size_t>(st.st_size));
  std::array<char, 8192> buf{};
  for (;;) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      if (content.size() + static_cast<size_t>(n) > max_bytes) {
        if (out_error != nullptr) {
          *out_error =
              common::Result(common::kDomainEngine, 0x03EEU, "File grew past maximum size cap");
        }
        return false;
      }
      content.append(buf.data(), static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (out_error != nullptr) {
      *out_error = common::Result(common::kDomainEngine, 0x03EEU, "Failed reading file");
    }
    return false;
  }
  if (out_content != nullptr) {
    *out_content = std::move(content);
  }
  return true;
}

bool RejectIfSymlinkOrNonRegular(const std::filesystem::path& path,
                                 common::Result* out_error) noexcept {
  struct stat st {};
  if (::lstat(path.c_str(), &st) == 0) {
    if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
      if (out_error != nullptr) {
        *out_error = common::Result(common::kDomainEngine, 0x03EEU,
                                    "Refusing symlink or non-regular target file");
      }
      return false;
    }
  } else if (errno != ENOENT) {
    if (out_error != nullptr) {
      *out_error = common::Result(common::kDomainEngine, 0x03EEU, "Failed lstat on target file");
    }
    return false;
  }
  return true;
}

std::filesystem::path ResolveHome(const SteamVrDiscoveryOptions& options) {
  if (!options.home_dir.empty()) {
    return options.home_dir;
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return std::filesystem::path(home);
  }
  return {};
}

bool LooksLikeSteamVrRoot(const std::filesystem::path& dir) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
    return false;
  }
  return std::filesystem::exists(dir / "bin" / "vrstartup.sh", ec) ||
         std::filesystem::exists(dir / "bin" / "linux64" / "vrserver", ec) ||
         std::filesystem::is_directory(dir / "drivers", ec) ||
         std::filesystem::is_directory(dir / "resources", ec);
}

std::string NormalizePathString(const std::filesystem::path& p) {
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
  if (!ec && !canon.empty()) {
    return canon.string();
  }
  return p.lexically_normal().string();
}

bool IsSameOrOpenPicoDriverEntry(std::string_view existing, std::string_view target_norm) {
  if (existing == target_norm) {
    return true;
  }
  const std::filesystem::path p(existing);
  if (NormalizePathString(p) == target_norm) {
    return true;
  }
  const std::string fname = p.filename().string();
  return fname == "driver_openpico_linux" || fname == "openpico";
}

Json LoadOrInitVrPathJson(const std::filesystem::path& path, common::Result* out_error) {
  std::string content;
  bool not_found = false;
  common::Result read_err = common::Result::Ok();
  if (!ReadRegularFileNoFollow(path, kMaxVrPathFileBytes, &content, &not_found, &read_err)) {
    if (not_found) {
      return Json{
          {"config", Json::array()},
          {"external_drivers", Json::array()},
          {"jsonid", "vrpathreg"},
          {"log", Json::array()},
          {"runtime", Json::array()},
          {"version", 1},
      };
    }
    if (out_error != nullptr) {
      *out_error = read_err;
    }
    return Json{};
  }
  Json doc = Json::parse(content, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    if (out_error != nullptr) {
      *out_error =
          common::Result(common::kDomainEngine, 0x03EEU, "Malformed JSON in openvrpaths.vrpath");
    }
    return Json{};
  }
  if (!doc.contains("external_drivers") || !doc["external_drivers"].is_array()) {
    doc["external_drivers"] = Json::array();
  }
  if (!doc.contains("jsonid")) {
    doc["jsonid"] = "vrpathreg";
  }
  if (!doc.contains("version")) {
    doc["version"] = 1;
  }
  return doc;
}

}  // namespace

std::filesystem::path SteamVrManager::ResolveOpenVrPathsFile(
    const SteamVrDiscoveryOptions& options, SteamVrInstallKind install_kind) {
  if (!options.openvrpaths_override.empty()) {
    return options.openvrpaths_override;
  }
  const std::filesystem::path home = ResolveHome(options);
  if (install_kind == SteamVrInstallKind::kFlatpakSteam && !home.empty()) {
    return home / ".var" / "app" / "com.valvesoftware.Steam" / "config" / "openvr" /
           "openvrpaths.vrpath";
  }
  if (!options.xdg_config_home.empty()) {
    return options.xdg_config_home / "openvr" / "openvrpaths.vrpath";
  }
  if (options.allow_env_overrides) {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
      return std::filesystem::path(xdg) / "openvr" / "openvrpaths.vrpath";
    }
  }
  if (!home.empty()) {
    return home / ".config" / "openvr" / "openvrpaths.vrpath";
  }
  return std::filesystem::path("/tmp/openvrpaths.vrpath");
}

SteamVrInstallation SteamVrManager::DiscoverInstallation(const SteamVrDiscoveryOptions& options) {
  SteamVrInstallation result{};

  auto try_candidate = [&](const std::filesystem::path& candidate,
                           SteamVrInstallKind kind) -> bool {
    if (candidate.empty() || !LooksLikeSteamVrRoot(candidate)) {
      return false;
    }
    result.found = true;
    result.kind = kind;
    result.steamvr_root = candidate;
    result.openvrpaths_file = ResolveOpenVrPathsFile(options, kind);
    return true;
  };

  if (!options.custom_steamvr_path.empty() &&
      try_candidate(options.custom_steamvr_path, SteamVrInstallKind::kCustom)) {
    return result;
  }

  if (options.allow_env_overrides) {
    if (const char* env_path = std::getenv("STEAMVR_PATH");
        env_path != nullptr && env_path[0] != '\0') {
      if (try_candidate(std::filesystem::path(env_path), SteamVrInstallKind::kCustom)) {
        return result;
      }
    }
  }

  const std::filesystem::path home = ResolveHome(options);
  if (!home.empty()) {
    const std::vector<std::pair<std::filesystem::path, SteamVrInstallKind>> candidates{
        {home / ".local" / "share" / "Steam" / "steamapps" / "common" / "SteamVR",
         SteamVrInstallKind::kNativeSteam},
        {home / ".steam" / "steam" / "steamapps" / "common" / "SteamVR",
         SteamVrInstallKind::kNativeSteam},
        {home / ".steam" / "root" / "steamapps" / "common" / "SteamVR",
         SteamVrInstallKind::kNativeSteam},
        {home / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" / "Steam" /
             "steamapps" / "common" / "SteamVR",
         SteamVrInstallKind::kFlatpakSteam},
    };
    for (const auto& [cand, kind] : candidates) {
      if (try_candidate(cand, kind)) {
        return result;
      }
    }
  }

  result.openvrpaths_file = ResolveOpenVrPathsFile(options, SteamVrInstallKind::kNativeSteam);
  return result;
}

common::Result SteamVrManager::AtomicWriteFile(const std::filesystem::path& target_path,
                                               std::string_view content) {
  if (target_path.empty()) {
    return common::Result(common::kDomainEngine, 0x03EEU, "Target path for atomic write is empty");
  }
  common::Result target_check = common::Result::Ok();
  if (!RejectIfSymlinkOrNonRegular(target_path, &target_check)) {
    return target_check;
  }
  const std::filesystem::path parent = target_path.parent_path();
  std::error_code ec;
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return common::Result(common::kDomainEngine, 0x03EEU,
                            "Failed to create parent directory for atomic write");
    }
  }

  const pid_t pid = ::getpid();
  std::filesystem::path tmp_path;
  base::UniqueFd fd;
  for (int attempt = 0; attempt < 64; ++attempt) {
    const uint64_t seq = g_tmp_seq.fetch_add(1ULL, std::memory_order_relaxed);
    tmp_path = target_path;
    tmp_path += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    const int raw_fd = ::open(
        tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw_fd >= 0) {
      fd.Reset(raw_fd);
      break;
    }
    if (errno != EEXIST) {
      OPENPICO_LOG_ERROR("AtomicWriteFile open('{}') failed: {}", tmp_path.string(),
                         std::strerror(errno));
      return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create atomic temp file");
    }
  }

  if (!fd) {
    return common::Result(common::kDomainEngine, 0x03EEU,
                          "Exhausted unique temp file names for atomic write");
  }
  if (::fchmod(fd.Get(), 0600) != 0) {
    fd.Reset();
    (void)::unlink(tmp_path.c_str());
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed fchmod(0600) on temp file");
  }

  size_t written = 0U;
  while (written < content.size()) {
    const ssize_t n = ::write(fd.Get(), content.data() + written, content.size() - written);
    if (n > 0) {
      written += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    fd.Reset();
    (void)::unlink(tmp_path.c_str());
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed writing atomic temp file");
  }

  if (::fsync(fd.Get()) != 0) {
    fd.Reset();
    (void)::unlink(tmp_path.c_str());
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed fsync on atomic temp file");
  }
  if (::close(fd.Release()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed close on atomic temp file");
  }

  if (!RejectIfSymlinkOrNonRegular(target_path, &target_check)) {
    (void)::unlink(tmp_path.c_str());
    return target_check;
  }

  if (::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed atomic rename onto target file");
  }
  return common::Result::Ok();
}

common::StatusOr<std::vector<std::string>> SteamVrManager::ListRegisteredDrivers(
    const std::filesystem::path& openvrpaths_file) {
  common::Result err = common::Result::Ok();
  const Json doc = LoadOrInitVrPathJson(openvrpaths_file, &err);
  if (!err.ok()) {
    return std::unexpected(err);
  }
  std::vector<std::string> drivers;
  const auto it = doc.find("external_drivers");
  if (it != doc.end() && it->is_array()) {
    for (const auto& entry : *it) {
      if (entry.is_string()) {
        drivers.push_back(entry.get<std::string>());
      }
    }
  }
  return drivers;
}

common::Result SteamVrManager::RegisterDriver(const std::filesystem::path& driver_dir,
                                              std::string_view driver_version,
                                              const SteamVrDiscoveryOptions& options) {
  if (driver_dir.empty()) {
    return common::Result(common::kDomainEngine, 0x03EEU, "SteamVR driver directory is empty");
  }

  const SteamVrInstallation install = DiscoverInstallation(options);
  const std::filesystem::path vrpath_file = install.openvrpaths_file;

  common::Result load_err = common::Result::Ok();
  Json doc = LoadOrInitVrPathJson(vrpath_file, &load_err);
  if (!load_err.ok()) {
    return load_err;
  }

  const std::string target_norm = NormalizePathString(driver_dir);
  Json new_drivers = Json::array();
  const auto it = doc.find("external_drivers");
  if (it != doc.end() && it->is_array()) {
    for (const auto& entry : *it) {
      if (!entry.is_string()) {
        new_drivers.push_back(entry);
        continue;
      }
      const std::string existing = entry.get<std::string>();
      if (!IsSameOrOpenPicoDriverEntry(existing, target_norm)) {
        new_drivers.push_back(existing);
      }
    }
  }
  new_drivers.push_back(target_norm);
  doc["external_drivers"] = std::move(new_drivers);

  const std::string serialized = doc.dump(2) + "\n";
  const common::Result write_res = AtomicWriteFile(vrpath_file, serialized);
  if (!write_res.ok()) {
    return write_res;
  }

  if (!driver_version.empty()) {
    const std::filesystem::path stamp_file = driver_dir / kDriverVersionStampFilename;
    const common::Result stamp_res =
        AtomicWriteFile(stamp_file, std::string(driver_version) + "\n");
    if (!stamp_res.ok()) {
      return stamp_res;
    }
  }

  OPENPICO_LOG_INFO("Registered OpenPICO SteamVR driver '{}' (v{}) in '{}'", target_norm,
                    driver_version, vrpath_file.string());
  return common::Result::Ok();
}

common::Result SteamVrManager::UnregisterDriver(const std::filesystem::path& driver_dir,
                                                const SteamVrDiscoveryOptions& options) {
  const SteamVrInstallation install = DiscoverInstallation(options);
  const std::filesystem::path vrpath_file = install.openvrpaths_file;

  struct stat st {};
  if (::lstat(vrpath_file.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return common::Result::Ok();
    }
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed inspecting openvrpaths.vrpath");
  }
  if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
    return common::Result(common::kDomainEngine, 0x03EEU,
                          "Refusing symlink or non-regular openvrpaths.vrpath");
  }

  common::Result load_err = common::Result::Ok();
  Json doc = LoadOrInitVrPathJson(vrpath_file, &load_err);
  if (!load_err.ok()) {
    return load_err;
  }

  const std::string target_norm =
      driver_dir.empty() ? std::string{} : NormalizePathString(driver_dir);
  Json new_drivers = Json::array();
  const auto it = doc.find("external_drivers");
  if (it != doc.end() && it->is_array()) {
    for (const auto& entry : *it) {
      if (!entry.is_string()) {
        new_drivers.push_back(entry);
        continue;
      }
      const std::string existing = entry.get<std::string>();
      if (!IsSameOrOpenPicoDriverEntry(existing, target_norm)) {
        new_drivers.push_back(existing);
      }
    }
  }
  doc["external_drivers"] = std::move(new_drivers);
  return AtomicWriteFile(vrpath_file, doc.dump(2) + "\n");
}

std::optional<std::string> SteamVrManager::ReadDriverVersionStamp(
    const std::filesystem::path& driver_dir) {
  const std::filesystem::path stamp_file = driver_dir / kDriverVersionStampFilename;
  std::string content;
  if (!ReadRegularFileNoFollow(stamp_file, kMaxVersionStampBytes, &content, nullptr, nullptr)) {
    return std::nullopt;
  }
  const size_t nl = content.find('\n');
  std::string line = (nl == std::string::npos) ? std::move(content) : content.substr(0U, nl);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
    line.pop_back();
  }
  if (line.empty()) {
    return std::nullopt;
  }
  return line;
}

bool SteamVrManager::IsDriverVersionCurrent(const std::filesystem::path& driver_dir,
                                            std::string_view expected_version) {
  if (expected_version.empty()) {
    return false;
  }
  const auto stamped = ReadDriverVersionStamp(driver_dir);
  return stamped.has_value() && (*stamped == expected_version);
}

common::StatusOr<DriverInstallResult> SteamVrManager::InstallOrRefreshDriver(
    const std::filesystem::path& source_driver_dir,
    const std::filesystem::path& install_driver_dir, std::string_view expected_version,
    const SteamVrDiscoveryOptions& options) {
  if (source_driver_dir.empty() || install_driver_dir.empty() || expected_version.empty()) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "Invalid SteamVR driver install arguments"));
  }

  std::error_code ec;
  const auto src_status = std::filesystem::symlink_status(source_driver_dir, ec);
  if (ec || src_status.type() == std::filesystem::file_type::symlink ||
      src_status.type() != std::filesystem::file_type::directory) {
    return std::unexpected(common::Result(
        common::kDomainEngine, 0x03EEU, "Source SteamVR driver directory is missing or a symlink"));
  }
  const auto dst_status = std::filesystem::symlink_status(install_driver_dir, ec);
  if (!ec && dst_status.type() == std::filesystem::file_type::symlink) {
    return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                          "Refusing symlink SteamVR driver install directory"));
  }

  DriverInstallResult res{};
  res.installed_driver_dir = install_driver_dir;
  res.installed_version = std::string(expected_version);

  const bool version_ok = IsDriverVersionCurrent(install_driver_dir, expected_version) &&
                          std::filesystem::exists(install_driver_dir / "driver.vrdrivermanifest",
                                                  ec);
  if (!version_ok) {
    std::filesystem::create_directories(install_driver_dir, ec);
    if (ec) {
      return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                            "Failed to create SteamVR driver install directory"));
    }
    std::filesystem::copy(
        source_driver_dir, install_driver_dir,
        std::filesystem::copy_options::recursive |
            std::filesystem::copy_options::overwrite_existing,
        ec);
    if (ec) {
      return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                            "Failed to copy SteamVR driver files"));
    }
    res.refreshed_files = true;
  }

  const common::Result reg_res = RegisterDriver(install_driver_dir, expected_version, options);
  if (!reg_res.ok()) {
    return std::unexpected(reg_res);
  }
  res.updated_vrpath = true;
  res.openvrpaths_file = DiscoverInstallation(options).openvrpaths_file;
  return res;
}

}  // namespace openpico::vr
