// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/cli/cli_types.h"
#include "openpico/cli/ipc_commands.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/steamvr_manager.h"

namespace openpico::cli {

// Snapshot of Wayland/X11 Virtual Display & PCH (InputCapture + libei) capabilities.
struct PortalCapabilitiesSnapshot {
  std::string session_type;
  std::string desktop_env;
  bool has_wayland = false;
  bool has_x11 = false;
  bool has_dbus_session = false;
  bool has_hyprland_sig = false;
  bool has_hyprctl = false;
  bool has_swaysock = false;
  bool has_swaymsg = false;
  bool has_x11_support = false;
  uint32_t screencast_source_types = 0U;
  std::string virtual_display_backend = "headless";
  bool virtual_display_supported = false;
  bool input_capture_compiled = false;
  bool input_capture_portal_available = false;
  uint32_t input_capture_portal_version = 0U;
  uint32_t input_capture_supported_caps = 0U;
};

// Snapshot of DP-VR Direct Mode connectors, Wayland DRM lease, and Vulkan direct-display support.
struct DpVrProbeSnapshot {
  std::vector<vr::DpVrConnectorInfo> connectors;
  bool drm_lease_compiled = false;
  bool drm_lease_available = false;
  std::vector<vr::LeasableConnectorInfo> leasable_connectors;
  std::string drm_lease_diagnostic;
  vr::VulkanDirectDisplayProbeResult vulkan_probe{};
  uint32_t connected_dp_count = 0U;
  uint32_t pico_hmd_count = 0U;
};

// Snapshot of SteamVR installation and OpenPICO driver registration state.
struct SteamVrStatusSnapshot {
  vr::SteamVrInstallation installation{};
  bool openvrpaths_exists = false;
  std::vector<std::string> registered_drivers;
  bool driver_registered = false;
  std::string registered_driver_dir;
  bool registered_driver_exists = false;
  std::optional<std::string> registered_driver_version;
  bool driver_source_found = false;
  std::filesystem::path driver_source_dir;
};

[[nodiscard]] std::string_view SteamVrInstallKindToString(vr::SteamVrInstallKind kind) noexcept;

// Probes Wayland/X11 virtual display and PCH InputCapture portal capabilities with fast bounded
// timeouts (respects skip_hw_probe and runtime.portal_probe_override).
[[nodiscard]] PortalCapabilitiesSnapshot ProbePortalCapabilities(
    bool skip_hw_probe, const CliRuntimeConfig& runtime = {});

// Probes DRM DisplayPort connectors/EDID, Wayland wp_drm_lease_v1, and Vulkan VK_KHR_display
// (respects skip_hw_probe, runtime.sysfs_drm_root_override, and runtime.dpvr_probe_override).
[[nodiscard]] DpVrProbeSnapshot ProbeDpVrState(bool skip_hw_probe,
                                                 const CliRuntimeConfig& runtime = {});

// Locates the installed `driver_openpico_linux` bundle directory (honoring explicit_driver_dir,
// paths relative to argv0 / /proc/self/exe, /usr/share, /usr/local/share, and user data dirs).
[[nodiscard]] std::filesystem::path LocateSteamVrDriverSourceDir(
    std::string_view explicit_driver_dir, std::string_view argv0 = {});

// Returns true iff dir contains driver.vrdrivermanifest and bin/linux64/driver_openpico_linux.so.
[[nodiscard]] bool IsValidSteamVrDriverBundleDir(const std::filesystem::path& dir);

// Inspects SteamVR installation (native + Flatpak), openvrpaths.vrpath, and driver registration.
[[nodiscard]] SteamVrStatusSnapshot ProbeSteamVrStatus(
    std::string_view custom_steamvr_dir, std::string_view explicit_driver_dir,
    const CliRuntimeConfig& runtime = {}, std::string* out_error = nullptr);

// Subcommand runners for `steamvr`, `vrcft`, `dpvr`, and `pch`.
[[nodiscard]] CommandResult RunSteamVrCommand(const CliOptions& opts,
                                              const CliRuntimeConfig& runtime = {});
[[nodiscard]] CommandResult RunVrcftCommand(const CliOptions& opts,
                                            const CliRuntimeConfig& runtime = {});
[[nodiscard]] CommandResult RunDpVrCommand(const CliOptions& opts,
                                           const CliRuntimeConfig& runtime = {});
[[nodiscard]] CommandResult RunPchCommand(const CliOptions& opts,
                                          const CliRuntimeConfig& runtime = {});

}  // namespace openpico::cli
