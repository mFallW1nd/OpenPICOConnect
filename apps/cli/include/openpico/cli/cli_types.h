#pragma once

#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/hardware_auto_tune.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/steamvr_manager.h"

namespace openpico::cli {

inline constexpr int kExitOk = 0;
inline constexpr int kExitError = 1;
inline constexpr int kExitUsage = 2;

inline constexpr std::string_view kProtocolTarget =
    "PICO Connect v20.6.7.8 / Streaming Service v2.5.6.7";

enum class CommandKind : uint8_t {
  kHelp = 0,
  kVersion = 1,
  kDoctor = 2,
  kStatus = 3,
  kConnect = 4,
  kDisconnect = 5,
  kPair = 6,
  kStream = 7,
  kAudio = 8,
  kSendEvent = 9,
  kLogs = 10,
  kOptimize = 11,
  kSteamVr = 12,
  kVrcft = 13,
  kDpVr = 14,
  kPch = 15,
};

enum class PairAction : uint8_t {
  kConfirm = 0,
  kReject = 1,
};

enum class StreamAction : uint8_t {
  kStart = 0,
  kStop = 1,
};

enum class SteamVrAction : uint8_t {
  kStatus = 0,
  kInstall = 1,
  kUninstall = 2,
};

enum class VrcftAction : uint8_t {
  kStatus = 0,
  kTest = 1,
};

enum class DpVrAction : uint8_t {
  kStatus = 0,
  kProbe = 1,
};

enum class PchAction : uint8_t {
  kStatus = 0,
};

struct BuildFeatures {
  std::string version = "2.0.0";
  bool has_nvenc_runtime = true;
  bool has_vaapi = false;
  bool has_vulkan = false;
  bool has_drm = false;
  bool has_pipewire = false;
  bool has_wayland = false;
  bool has_wayland_drm_lease = false;
  bool has_portal_gio = false;
  bool has_libei = false;
  bool has_uinput = true;
  bool has_x11 = false;
  bool has_desktop_shell = false;
  bool has_libusb_runtime = true;
};

[[nodiscard]] BuildFeatures GetCompiledBuildFeatures();

struct CliOptions {
  CommandKind command = CommandKind::kHelp;
  std::string help_topic;

  // Global / shared IPC & output options.
  bool json = false;
  std::string pipe_path;          // Empty -> default "/tmp/pico_connect_pipe"
  std::string tcp_endpoint;       // Optional "host:port" (forces TCP IPC mode)
  std::string tcp_host;           // Parsed host from tcp_endpoint
  uint16_t tcp_port = 54000U;     // Parsed port from tcp_endpoint
  uint32_t timeout_ms = 500U;     // Upstream ConnectToService default 500 ms

  // doctor options.
  bool skip_hw_probe = false;
  bool deep = false;

  // status options.
  bool require_online = false;

  // connect / disconnect options.
  std::string ip;
  uint16_t port = 0U;
  std::string token;
  std::string device_id;
  std::string reason = "CLI disconnect";

  // pair options.
  PairAction pair_action = PairAction::kConfirm;
  std::string request_id;
  std::string connection_type = "tcp";  // "tcp" | "usb"

  // stream options.
  StreamAction stream_action = StreamAction::kStart;
  std::string display_id;
  std::string codec;               // "avc" | "hevc" | "hevc10" | "av1"
  std::optional<int32_t> bitrate_mbps;
  std::optional<int32_t> fps;
  std::optional<int32_t> width;
  std::optional<int32_t> height;

  // audio options.
  std::optional<std::string> audio_output;  // "hmd" | "pc" | "both"
  std::optional<bool> audio_mic;
  std::optional<int32_t> audio_mic_volume;  // 0..100 (wire ChangeAudioConfig scale)
  std::optional<bool> audio_change_default_mic;

  // send-event options.
  std::string event_type;
  std::string event_payload;

  // logs export options.
  std::string logs_out_path;
  std::string logs_source_dir;  // Optional override (useful for tests/custom paths)

  // optimize options.
  bool optimize_dry_run = false;
  bool optimize_usb = false;
  std::string optimize_hmd_model;
  std::string optimize_config_path;

  // steamvr options.
  SteamVrAction steamvr_action = SteamVrAction::kStatus;
  std::string steamvr_dir;
  std::string steamvr_driver_dir;

  // vrcft options.
  VrcftAction vrcft_action = VrcftAction::kStatus;
  std::string vrcft_host = "127.0.0.1";
  uint16_t vrcft_port = 9000U;
  uint16_t vrcft_query_port = 9001U;

  // dpvr options.
  DpVrAction dpvr_action = DpVrAction::kStatus;

  // pch options.
  PchAction pch_action = PchAction::kStatus;
};

struct CliIo {
  std::ostream* out = &std::cout;
  std::ostream* err = &std::cerr;
};

struct DpVrProbeOverride {
  std::vector<vr::DpVrConnectorInfo> connectors;
  bool drm_lease_compiled = false;
  bool drm_lease_available = false;
  std::vector<vr::LeasableConnectorInfo> leasable_connectors;
  std::string drm_lease_diagnostic;
  vr::VulkanDirectDisplayProbeResult vulkan_probe{};
};

struct PortalProbeOverride {
  std::string session_type;
  std::string desktop_env;
  bool has_dbus_session = false;
  uint32_t screencast_source_types = 0U;
  bool has_hyprland_sig = false;
  bool has_hyprctl = false;
  bool has_swaysock = false;
  bool has_swaymsg = false;
  bool has_x11_support = false;
  bool input_capture_compiled = false;
  bool input_capture_portal_available = false;
  uint32_t input_capture_portal_version = 0U;
  uint32_t input_capture_supported_caps = 0U;
};

struct CliRuntimeConfig {
  std::string argv0;                  // Executable path for resolving relative packaged assets
  std::string udev_rules_override;    // Optional override path for tests
  std::string control_shim_override;  // Optional ControlShimServer socket override for tests
  std::string frame_socket_override;  // Optional frames.sock override for tests
  std::string journalctl_override;    // Optional journalctl binary override for tests
  std::optional<common::HardwareProfileInput> hardware_profile_override;
  std::optional<vr::SteamVrDiscoveryOptions> steamvr_discovery_override;
  std::string steamvr_install_dir_override;  // Optional target install dir override for tests
  std::string sysfs_drm_root_override;       // Optional sysfs DRM root override for DP-VR tests
  std::optional<DpVrProbeOverride> dpvr_probe_override;
  std::optional<PortalProbeOverride> portal_probe_override;
  uint32_t subprocess_timeout_ms_override = 0U;  // Optional subprocess timeout cap for tests
  uint32_t logs_max_files_override = 0U;         // Optional logs export file cap for tests
  uint64_t logs_max_bytes_override = 0U;         // Optional logs export byte cap for tests
};

}  // namespace openpico::cli
