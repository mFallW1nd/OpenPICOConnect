#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace openpico::protocol {

// -----------------------------------------------------------------------------
// ps_rpc::StreamingServer Command IDs (Peer Link ch = 0: ps_server <-> HMD)
// Verified in ps_server (0x1002cd398-0x1002d02b4) and WP-4 §2.4A.
// -----------------------------------------------------------------------------
namespace streaming_server_cmd {

inline constexpr uint32_t kConnectToPeerService = 0x065U;            // 101 (Request)
inline constexpr uint32_t kDisconnectFromPeerService = 0x066U;       // 102 (Request)
inline constexpr uint32_t kProcessServiceRequest = 0x0C9U;           // 201 (Request)
inline constexpr uint16_t kProcessServiceNotify = 0x0CAU;            // 202 (Notify 0x20CA)
inline constexpr uint32_t kCompatibleConnectToPeerService = 0x3E9U;  // 1001 (Request)
inline constexpr uint32_t kCompatibleCreateSession = 0x7D1U;         // 2001 (Request)
inline constexpr uint32_t kCompatibleUpdateSessionState = 0x7D2U;    // 2002 (Request)
inline constexpr uint16_t kCompatibleUpdateClientInfo = 0x7D3U;      // 2003 (Notify 0x27D3)
inline constexpr uint16_t kCompatibleProcessServiceEvent = 0x7D4U;   // 2004 (Notify 0x27D4)
inline constexpr uint32_t kKeepAlive = 0xBB9U;                       // 3001 (Request)
inline constexpr uint32_t kClockSync = 0xBBAU;                       // 3002 (Request)

}  // namespace streaming_server_cmd

// -----------------------------------------------------------------------------
// ps_rpc::StreamingPeerClient / ps_rpc::StreamingClient Command IDs
// (Local IPC ch = 0: Client <-> ps_server). Verified in WP-4 §2.4B.
// -----------------------------------------------------------------------------
namespace streaming_client_cmd {

inline constexpr uint32_t kConnectToService = 0x3E9U;              // 1001 (C->S Request)
inline constexpr uint32_t kDisconnectFromService = 0x3EAU;         // 1002 (C->S Request)
inline constexpr uint32_t kProcessClientRequestToServer = 0x7D1U;  // 2001 (C->S Request)
inline constexpr uint16_t kProcessNotifyEvent = 0x7D3U;            // 2003 (Bidir Notify 0x27D3)
inline constexpr uint32_t kDisconnectClient = 0xBB9U;              // 3001 (S->C Request)
inline constexpr uint32_t kProcessClientRequestToClient = 0xBBAU;  // 3002 (S->C Request)

}  // namespace streaming_client_cmd

// -----------------------------------------------------------------------------
// ps_rpc::EventServer Command IDs (Session EventStream ch = E). WP-4 §2.4C.
// -----------------------------------------------------------------------------
namespace event_server_cmd {

inline constexpr uint32_t kProcessRequestEvent = 0x065U;  // 101 (Bidir Request)
inline constexpr uint16_t kProcessNotifyEvent = 0x0C9U;   // 201 (Bidir Notify 0x20C9)

}  // namespace event_server_cmd

// -----------------------------------------------------------------------------
// Verified RPC Call Timeouts & KeepAlive Period (WP-4 §2.3 & WP-3 §3.4)
// -----------------------------------------------------------------------------
namespace rpc_timeouts {

inline constexpr std::chrono::milliseconds kConnectToService{500};
inline constexpr std::chrono::milliseconds kDisconnectFromService{100};
inline constexpr std::chrono::milliseconds kConnectToPeerService{100};
inline constexpr std::chrono::milliseconds kKeepAliveTimeout{5000};
inline constexpr std::chrono::milliseconds kKeepAlivePeriod{1000};
inline constexpr std::chrono::milliseconds kProcessServiceRequest{500};
inline constexpr std::chrono::milliseconds kClockSyncTimeout{500};

}  // namespace rpc_timeouts

// -----------------------------------------------------------------------------
// Local IPC Endpoints, Protocol Version & Switch / Event Constants (WP-4 §3-4)
// -----------------------------------------------------------------------------
namespace ipc_constants {

inline constexpr std::string_view kLocalStreamDomain = "pico_connect_pipe";
inline constexpr std::string_view kLocalStreamPath = "/tmp/pico_connect_pipe";
inline constexpr std::string_view kLocalTcpHost = "127.0.0.1";
inline constexpr uint16_t kLocalTcpPort = 54000U;  // 0xD2F0
inline constexpr std::string_view kServiceVersion = "2.5.6.7";

}  // namespace ipc_constants

namespace switch_types {

inline constexpr std::string_view kPicoConnect = "PICOConnect";
inline constexpr std::string_view kPdc = "PDC";

// Channel-0 ProcessServiceRequest EventMessage.event_type routing strings.
inline constexpr std::string_view kEventAllocateSwitchChannel = "AllocateSwitchChannelEvent";
inline constexpr std::string_view kEventReleaseSwitchChannel = "ReleaseSwitchChannelEvent";
inline constexpr std::string_view kEventDynamicCommand = "DynamicCommandEvent";

// Non-proto OpenXR sync RPC wrapper event_type strings (WP-4 §2.5 & §4.2.3/4.3).
inline constexpr std::string_view kOpenXrPicoConnectRequest = "PICOConnectRequest";
inline constexpr std::string_view kOpenXrPdcRequest = "PDCRequest";

}  // namespace switch_types

// -----------------------------------------------------------------------------
// All 6 Verified Local IPC Client Roles (client_description, WP-4 §3.3)
// -----------------------------------------------------------------------------
namespace client_roles {

inline constexpr std::string_view kPicoConnectExternal = "PICOConnectExternal";
inline constexpr std::string_view kSteamVrDriver = "SteamVRDriver";
inline constexpr std::string_view kOpenXrRuntimeApp = "OpenXRRuntimeApp";
inline constexpr std::string_view kStreamingControl = "StreamingControl";
inline constexpr std::string_view kStreamingSceneRender = "StreamingSceneRender";
inline constexpr std::string_view kOpenXrRuntimeEngine = "OpenXRRuntimeEngine";

}  // namespace client_roles

enum class ClientRole : uint8_t {
  kPicoConnectExternal = 0,  // SwitchPicoConnectExternal connect slot
  kSteamVrDriver = 1,        // SwitchPicoConnectExternal driver slot
  kOpenXrRuntimeApp = 2,     // SwitchPicoConnectExternal driver/OpenXR slot
  kStreamingControl = 3,     // SwitchPDCExternal control slot
  kStreamingSceneRender = 4,  // SwitchPDCExternal driver slot
  kOpenXrRuntimeEngine = 5,  // SwitchPDCExternal driver/OpenXR slot
};

[[nodiscard]] constexpr std::string_view ToString(ClientRole role) noexcept {
  switch (role) {
    case ClientRole::kPicoConnectExternal:
      return client_roles::kPicoConnectExternal;
    case ClientRole::kSteamVrDriver:
      return client_roles::kSteamVrDriver;
    case ClientRole::kOpenXrRuntimeApp:
      return client_roles::kOpenXrRuntimeApp;
    case ClientRole::kStreamingControl:
      return client_roles::kStreamingControl;
    case ClientRole::kStreamingSceneRender:
      return client_roles::kStreamingSceneRender;
    case ClientRole::kOpenXrRuntimeEngine:
      return client_roles::kOpenXrRuntimeEngine;
  }
  return "";
}

[[nodiscard]] constexpr std::optional<ClientRole> ParseClientRole(
    std::string_view client_description) noexcept {
  if (client_description == client_roles::kPicoConnectExternal) {
    return ClientRole::kPicoConnectExternal;
  }
  if (client_description == client_roles::kSteamVrDriver) {
    return ClientRole::kSteamVrDriver;
  }
  if (client_description == client_roles::kOpenXrRuntimeApp) {
    return ClientRole::kOpenXrRuntimeApp;
  }
  if (client_description == client_roles::kStreamingControl) {
    return ClientRole::kStreamingControl;
  }
  if (client_description == client_roles::kStreamingSceneRender) {
    return ClientRole::kStreamingSceneRender;
  }
  if (client_description == client_roles::kOpenXrRuntimeEngine) {
    return ClientRole::kOpenXrRuntimeEngine;
  }
  return std::nullopt;
}

[[nodiscard]] constexpr std::string_view SwitchTypeForRole(ClientRole role) noexcept {
  switch (role) {
    case ClientRole::kPicoConnectExternal:
    case ClientRole::kSteamVrDriver:
    case ClientRole::kOpenXrRuntimeApp:
      return switch_types::kPicoConnect;
    case ClientRole::kStreamingControl:
    case ClientRole::kStreamingSceneRender:
    case ClientRole::kOpenXrRuntimeEngine:
      return switch_types::kPdc;
  }
  return "";
}

[[nodiscard]] constexpr bool IsOpenXrRole(ClientRole role) noexcept {
  return role == ClientRole::kOpenXrRuntimeApp || role == ClientRole::kOpenXrRuntimeEngine;
}

// -----------------------------------------------------------------------------
// Verified DynamicCommandEvent JSON "command" Identifiers (WP-4 §4.2.1 & §4.2.2)
// -----------------------------------------------------------------------------
namespace dynamic_commands {

inline constexpr std::string_view kPcAdminRegistry = "pc_admin_registry";
inline constexpr std::string_view kPcCaptureServer = "pc_capture_server";
inline constexpr std::string_view kPcSteamVr = "pc_steamvr";
inline constexpr std::string_view kStreamingQosSample = "streaming_qos_sample";
inline constexpr std::string_view kHmdScreenState = "hmd_screen_state";
inline constexpr std::string_view kPcPeerDisconnecting = "pc_peer_disconnecting";

}  // namespace dynamic_commands

}  // namespace openpico::protocol
