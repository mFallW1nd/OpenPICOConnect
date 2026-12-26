#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace openpico::cli {

// Default read-only control shim Unix socket hosted by openpico-server (WP-2/WP-8).
inline constexpr std::string_view kDefaultControlShimPath = "/tmp/ps_server_control_swan";

struct ControlShimStatus {
  bool running = false;
  std::string service_id;
  std::string service_version;
  std::string server_version;
  std::string region;
  std::string pipe_path;
  std::string frame_socket_path;
  uint32_t manual_detect_port = 0U;
  uint32_t major_service_port = 0U;
  uint32_t local_clients = 0U;
  uint32_t connected_peers = 0U;
  bool session_active = false;
  bool primary_client_attached = false;
  std::string connect_state;
  std::string encoder_backend;
  nlohmann::json peers = nlohmann::json::array();
  nlohmann::json raw_json = nlohmann::json::object();
};

// Queries openpico-server's non-intrusive read-only ControlShimServer ("status\n").
// Returns std::nullopt if socket_path is unreachable, times out, or returns invalid JSON.
[[nodiscard]] std::optional<ControlShimStatus> QueryControlShimStatus(
    std::string_view socket_path, std::chrono::milliseconds timeout);

}  // namespace openpico::cli
