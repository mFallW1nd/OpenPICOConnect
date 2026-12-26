#pragma once

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace openpico::shell {

// Pure decision helper for the NVIDIA + Wayland + WebKitGTK DMA-BUF blank-window /
// EGL_BAD_ALLOC mitigation. Never overrides an explicit user WEBKIT_DISABLE_DMABUF_RENDERER
// setting or OPENPICO_WEBKIT_ALLOW_DMABUF=1.
[[nodiscard]] inline bool ShouldDisableWebkitDmabufRenderer(
    std::string_view wayland_display,
    bool has_nvidia_driver,
    std::optional<std::string_view> existing_webkit_env,
    std::optional<std::string_view> allow_dmabuf_env) noexcept {
  if (wayland_display.empty() || !has_nvidia_driver) {
    return false;
  }
  if (existing_webkit_env.has_value() && !existing_webkit_env->empty()) {
    return false;
  }
  if (allow_dmabuf_env.has_value() && *allow_dmabuf_env == "1") {
    return false;
  }
  return true;
}

[[nodiscard]] inline bool HasNvidiaDriverAtPaths(
    const std::filesystem::path& sys_module_path = "/sys/module/nvidia",
    const std::filesystem::path& proc_version_path = "/proc/driver/nvidia/version") noexcept {
  std::error_code ec;
  if (!sys_module_path.empty() && std::filesystem::exists(sys_module_path, ec) && !ec) {
    return true;
  }
  ec.clear();
  if (!proc_version_path.empty() && std::filesystem::exists(proc_version_path, ec) && !ec) {
    return true;
  }
  return false;
}

// Applies WEBKIT_DISABLE_DMABUF_RENDERER=1 before gtk_init() on NVIDIA + Wayland hosts.
// Returns true iff this call set the environment variable.
[[nodiscard]] inline bool ApplyWebkitNvidiaWaylandMitigation() {
  const char* wayland = std::getenv("WAYLAND_DISPLAY");
  const char* existing = std::getenv("WEBKIT_DISABLE_DMABUF_RENDERER");
  const char* allow = std::getenv("OPENPICO_WEBKIT_ALLOW_DMABUF");

  const std::string_view wayland_sv = (wayland != nullptr) ? std::string_view(wayland) : "";
  const std::optional<std::string_view> existing_opt =
      (existing != nullptr) ? std::optional<std::string_view>(existing) : std::nullopt;
  const std::optional<std::string_view> allow_opt =
      (allow != nullptr) ? std::optional<std::string_view>(allow) : std::nullopt;

  if (!ShouldDisableWebkitDmabufRenderer(wayland_sv, HasNvidiaDriverAtPaths(), existing_opt,
                                         allow_opt)) {
    return false;
  }
  return ::setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0) == 0;
}

// Searches a colon-delimited PATH string for an executable regular file named `exe_name`.
[[nodiscard]] inline std::optional<std::filesystem::path> FindExecutableInPath(
    std::string_view exe_name, std::string_view path_env) {
  if (exe_name.empty() || path_env.empty()) {
    return std::nullopt;
  }
  size_t pos = 0;
  while (pos <= path_env.size()) {
    const size_t colon = path_env.find(':', pos);
    const std::string_view dir_sv = (colon == std::string_view::npos)
                                        ? path_env.substr(pos)
                                        : path_env.substr(pos, colon - pos);
    if (!dir_sv.empty()) {
      std::error_code ec;
      const std::filesystem::path candidate = std::filesystem::path(dir_sv) / exe_name;
      if (std::filesystem::is_regular_file(candidate, ec) && !ec &&
          ::access(candidate.c_str(), X_OK) == 0) {
        return candidate;
      }
    }
    if (colon == std::string_view::npos) {
      break;
    }
    pos = colon + 1U;
  }
  return std::nullopt;
}

[[nodiscard]] inline bool HasSystemdUserRuntime(
    const std::filesystem::path& systemd_marker = "/run/systemd/system",
    std::optional<std::string_view> path_env_override = std::nullopt) noexcept {
  std::error_code ec;
  if (systemd_marker.empty() || !std::filesystem::is_directory(systemd_marker, ec) || ec) {
    return false;
  }
  std::string_view path_sv;
  if (path_env_override.has_value()) {
    path_sv = *path_env_override;
  } else if (const char* env_path = std::getenv("PATH"); env_path != nullptr) {
    path_sv = env_path;
  }
  try {
    return FindExecutableInPath("systemctl", path_sv).has_value();
  } catch (...) {
    return false;
  }
}

[[nodiscard]] inline bool HasJournalctlRuntime(
    const std::filesystem::path& systemd_marker = "/run/systemd/system",
    std::optional<std::string_view> path_env_override = std::nullopt) noexcept {
  std::error_code ec;
  if (systemd_marker.empty() || !std::filesystem::is_directory(systemd_marker, ec) || ec) {
    return false;
  }
  std::string_view path_sv;
  if (path_env_override.has_value()) {
    path_sv = *path_env_override;
  } else if (const char* env_path = std::getenv("PATH"); env_path != nullptr) {
    path_sv = env_path;
  }
  try {
    return FindExecutableInPath("journalctl", path_sv).has_value();
  } catch (...) {
    return false;
  }
}

}  // namespace openpico::shell
