#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/cli/cli_types.h"

namespace openpico::cli {

enum class LinuxDistroFamily : uint8_t {
  kDebianUbuntu = 0,
  kFedoraRhel = 1,
  kArch = 2,
  kOpenSuse = 3,
  kNixOs = 4,
  kAlpine = 5,
  kUnknown = 6,
};

struct DistroInfo {
  LinuxDistroFamily family = LinuxDistroFamily::kUnknown;
  std::string id;
  std::string id_like;
  std::string pretty_name;
  std::string version_id;
};

struct ExpectedPortalBackend {
  std::string backend_name;
  std::string portal_file;
  std::string logical_pkg;
};

[[nodiscard]] std::string_view DistroFamilyToString(LinuxDistroFamily family) noexcept;
[[nodiscard]] DistroInfo ParseOsReleaseContent(std::string_view content);
[[nodiscard]] std::string FormatPackageInstallHint(LinuxDistroFamily family,
                                                   std::string_view logical_pkg);
[[nodiscard]] bool ParseUfwEnabledConfig(std::string_view ufw_conf_content);
[[nodiscard]] bool ParseUfwRulesAllowDiscovery(std::string_view ufw_rules_content);
[[nodiscard]] bool FirewalldPortsAllowDiscovery(std::string_view firewalld_ports_output);
[[nodiscard]] ExpectedPortalBackend SelectExpectedPortalBackend(
    std::string_view xdg_current_desktop);
[[nodiscard]] bool HasInstalledPortalBackend(
    std::string_view portal_filename,
    const std::vector<std::filesystem::path>& search_dirs);

struct DoctorCheck {
  std::string id;
  std::string category;
  std::string status;  // "ok" | "warn" | "error"
  std::string summary;
  std::string detail;
  std::string remediation;
};

struct DoctorEncoderEntry {
  std::string render_node;
  std::string gpu_name;
  std::string driver_name;
  std::string backend;
  bool implemented = false;
  std::string status;  // "active" | "scaffold (not enabled)" | "stub (test only)"
  bool h264 = false;
  bool hevc_8bit = false;
  bool hevc_10bit = false;
  bool av1 = false;
};

struct DoctorNetworkInterface {
  std::string name;
  std::string ipv4;
  bool wireless = false;
  bool default_route = false;
};

struct DoctorReport {
  std::string cli_version;
  std::string protocol_target;
  std::string os_name;
  std::string os_version;
  DistroInfo distro;
  std::string kernel_release;
  std::string architecture;
  std::string session_type;
  std::string desktop_env;

  std::vector<std::string> gpus;
  std::string gpu_driver_version;
  std::string gpu_monitor_backend;
  bool gpu_metrics_valid = false;
  double gpu_percent_3d = 0.0;
  double gpu_percent_encode = 0.0;
  double gpu_percent_memory = 0.0;

  std::vector<DoctorEncoderEntry> encoders;
  bool hw_hdr10_hevc10_available = false;
  bool hw_av1_available = false;
  std::vector<std::string> hdr10_hevc10_backends;
  std::vector<std::string> av1_backends;

  bool pipewire_compiled = false;
  bool pipewire_available = false;
  uint32_t pipewire_speakers = 0U;
  uint32_t pipewire_microphones = 0U;
  std::string default_speaker_id;
  std::string default_mic_id;

  bool uinput_rw = false;
  std::string uinput_status = "unknown";  // "ok" | "missing" | "permission_denied" | "error"
  std::vector<std::string> dri_nodes_rw;
  std::vector<std::string> dri_nodes_denied;

  bool libusb_loaded = false;
  bool udev_rules_installed = false;
  std::string udev_rules_path;
  uint32_t udev_rules_matched_count = 0U;

  std::vector<DoctorNetworkInterface> network_interfaces;
  bool vpn_broadcast_hijacked = false;
  std::string broadcast_route_interface;
  std::string broadcast_route_source_ip;
  std::vector<std::string> directed_broadcast_addresses;

  std::string frame_socket_path;
  bool frame_socket_ready = false;

  std::string firewall_backend = "none";  // "firewalld" | "ufw" | "none"
  bool firewall_active = false;
  bool firewall_discovery_allowed = true;

  std::string expected_portal_backend;
  bool portal_backend_installed = false;

  std::string virtual_display_backend = "headless";
  bool virtual_display_supported = false;
  uint32_t screencast_source_types = 0U;

  bool pch_compiled = false;
  bool pch_portal_available = false;
  uint32_t pch_portal_version = 0U;
  uint32_t pch_supported_caps = 0U;

  bool steamvr_found = false;
  std::string steamvr_kind = "none";
  std::string steamvr_root;
  std::string steamvr_openvrpaths_file;
  bool steamvr_driver_registered = false;
  std::string steamvr_registered_driver_dir;
  bool steamvr_driver_bundle_found = false;
  std::string steamvr_driver_bundle_dir;

  bool dpvr_drm_lease_compiled = false;
  bool dpvr_drm_lease_available = false;
  bool dpvr_vulkan_direct_mode = false;
  uint32_t dpvr_connector_count = 0U;
  uint32_t dpvr_connected_count = 0U;
  uint32_t dpvr_pico_hmd_count = 0U;
  uint32_t dpvr_leasable_count = 0U;

  bool clipboard_ready = false;
  std::string clipboard_backend;  // "wl-clipboard" | "xclip" | "none"
  std::vector<std::string> clipboard_missing_tools;

  std::string daemon_endpoint;
  bool daemon_online = false;
  bool daemon_primary_client_busy = false;
  std::string daemon_service_id;
  std::string daemon_service_version;
  uint32_t daemon_connected_peers = 0U;

  bool deep_encode_ran = false;
  bool deep_encode_ok = false;
  bool deep_decode_verified = false;
  std::string deep_encode_backend;
  double deep_encode_ms = 0.0;

  std::vector<DoctorCheck> checks;
  uint32_t ok_count = 0U;
  uint32_t warn_count = 0U;
  uint32_t error_count = 0U;
};

[[nodiscard]] DoctorReport RunDoctor(const CliOptions& opts,
                                     const CliRuntimeConfig& runtime = {});

[[nodiscard]] nlohmann::json DoctorReportToJson(const DoctorReport& report);
[[nodiscard]] std::string FormatDoctorReportHuman(const DoctorReport& report);

}  // namespace openpico::cli
