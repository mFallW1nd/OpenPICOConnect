#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <spdlog/spdlog.h>

#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/vr/steamvr_ipc.h"

namespace openpico::server {

inline constexpr std::string_view kServerVersion = "2.0.0";
inline constexpr std::string_view kProtocolTargetVersion = "20.6.7.8";
inline constexpr std::string_view kDefaultControlShimPath = "/tmp/ps_server_control_swan";

struct ServerCliOptions {
  std::string pipe_path = std::string(protocol::ipc_constants::kLocalStreamPath);
  uint16_t tcp_ipc_port = 0U;  // Disabled by default; pass --tcp-ipc-port 54000 to enable
  std::string control_shim_path = std::string(kDefaultControlShimPath);
  std::string frame_socket_path = common::DefaultFrameSocketPath();
  std::string region;  // Defaults to $PICO_REGION or "CN"
  bool enable_usb = true;
  bool enable_mdns = true;
  bool enable_broadcast = true;
  bool enable_manual = true;
  bool enable_pipewire = true;
  bool allow_software_fallback = false;
  bool enable_steamvr_ipc = true;
  std::string steamvr_socket_path = vr::DefaultSteamVrSocketPath();
  bool enable_vrcft_osc = false;
  uint16_t vrcft_osc_port = 9000U;
  bool dpvr_direct_mode = false;
  spdlog::level::level_enum log_level = spdlog::level::info;
  bool show_help = false;
  bool show_version = false;
};

// Parses CLI arguments cleanly. Returns error string on invalid/unknown flags.
[[nodiscard]] std::expected<ServerCliOptions, std::string> ParseServerCliArgs(
    int argc, const char* const* argv, std::string_view env_pico_region = {});

[[nodiscard]] std::string FormatServerHelpText();
[[nodiscard]] std::string FormatServerVersionText();

// Normalizes region string ("CN" | "OVERSEA" | "TTP"); returns empty on invalid region.
[[nodiscard]] std::string NormalizeRegion(std::string_view raw);

}  // namespace openpico::server
