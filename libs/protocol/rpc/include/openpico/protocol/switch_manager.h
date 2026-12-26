#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <google/protobuf/message.h>

#include "openpico/common/result.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/service.pb.h"

namespace openpico::protocol {

// Snapshot of one peer connection's bidirectional switch channel allocation state.
struct SwitchPeerChannelState {
  std::string peer_id;
  uint8_t local_channel_id = kInvalidChannelId;
  uint8_t remote_channel_id = kInvalidChannelId;
  bool local_allocated = false;
  bool remote_allocated = false;

  [[nodiscard]] bool IsPrepared() const noexcept {
    return local_allocated && remote_allocated && IsDynamicChannelId(local_channel_id) &&
           IsDynamicChannelId(remote_channel_id);
  }
};

// Local IPC client attachment metadata (registered via ConnectToServiceReq).
struct SwitchLocalClient {
  std::string client_id;
  ClientRole role = ClientRole::kPicoConnectExternal;
  std::shared_ptr<RpcEndpoint> rpc;  // Local IPC ch=0 endpoint (cmd_id 0x7D3 / 0x7D1)
};

// Local handler hooks for verified DynamicCommandEvent commands (WP-4 §4.2.1 & §4.2.2).
struct DynamicCommandHandlers {
  // Client -> Server: "pc_admin_registry", "pc_capture_server", "pc_steamvr".
  // Return a JSON response string to send back to the client (or std::nullopt if no reply).
  std::function<std::optional<std::string>(std::string_view raw_json)> on_admin_registry;
  std::function<std::optional<std::string>(std::string_view raw_json)> on_capture_server;
  std::function<std::optional<std::string>(std::string_view raw_json)> on_steamvr_command;

  // HMD -> Server: "streaming_qos_sample" (ABR/QoS) and "hmd_screen_state" (screen_on -> bypass).
  std::function<void(std::string_view raw_json)> on_qos_sample;
  std::function<void(bool screen_on, std::string_view raw_json)> on_hmd_screen_state;
};

// Manages Switch channel allocation (via ch=0 cmd_id=0xC9 Allocate/ReleaseSwitchChannelEvent),
// bare EventMessage transport (ZERO ps_rpc::Rpc header bytes on switch channel ch=S!),
// all 6 local IPC client roles ("PICOConnect" & "PDC"), OpenXR sync RPC forwarding
// ("PICOConnectRequest" / "PDCRequest"), and verified DynamicCommandEvent interception.
class SwitchConnectionManager {
 public:
  using PeerEventCallback =
      std::function<void(const std::string& peer_id, const ps_rpc::EventMessage& event)>;
  using PeerPreparedCallback = std::function<void(const SwitchPeerChannelState& state)>;
  using AllocateResultCallback =
      std::function<void(const std::string& peer_id, const common::Result& result)>;
  using LocalClientEventCallback =
      std::function<void(const std::string& client_id, ClientRole role,
                         const ps_rpc::EventMessage& event)>;
  using OpenXrPeerRequestHandler = std::function<void(
      const std::string& peer_id, const ps_rpc::EventMessage& inner_request,
      std::function<void(int32_t error_code, ps_rpc::EventMessage inner_response)> reply)>;

  explicit SwitchConnectionManager(std::string switch_type);
  ~SwitchConnectionManager();

  SwitchConnectionManager(const SwitchConnectionManager&) = delete;
  SwitchConnectionManager& operator=(const SwitchConnectionManager&) = delete;

  [[nodiscard]] const std::string& SwitchType() const noexcept { return switch_type_; }

  // ---------------------------------------------------------------------------
  // Peer Connection Lifecycle & Bidirectional Switch Channel Allocation
  // ---------------------------------------------------------------------------
  common::Result AddPeerConnection(const std::string& peer_id,
                                   std::shared_ptr<RpcEndpoint> control_rpc,
                                   std::shared_ptr<ChannelMultiplexer> mux);
  void RemovePeerConnection(const std::string& peer_id);

  // Sets which connected peer receives routed events from local IPC clients.
  common::Result SetActivePeer(const std::string& peer_id);
  [[nodiscard]] std::string ActivePeerId() const;

  // Allocates a local dynamic channel in [1..254] on peer's ChannelMultiplexer and sends
  // AllocateSwitchChannelEvent on ch=0 (cmd_id=0xC9, timeout=500ms).
  void AllocateLocalChannel(
      const std::string& peer_id, AllocateResultCallback cb = {},
      std::chrono::milliseconds timeout = rpc_timeouts::kProcessServiceRequest);

  // Sends ReleaseSwitchChannelEvent on ch=0 (cmd_id=0xC9) and releases local channel slot.
  void ReleaseLocalChannel(const std::string& peer_id);
  void ClearLocalChannels();

  // Handles incoming ch=0 cmd_id=0xC9 ProcessServiceRequest EventMessage from a peer:
  // routes "AllocateSwitchChannelEvent", "ReleaseSwitchChannelEvent",
  // "PICOConnectRequest", and "PDCRequest". Returns true if handled for this switch_type.
  bool HandleChannel0ServiceRequest(const std::string& peer_id,
                                    const ps_rpc::EventMessage& req_event,
                                    RpcReplyFn reply);

  // Direct handlers for Allocate/ReleaseSwitchChannelEvent.
  common::Result HandleRemoteAllocateSwitchChannel(
      const std::string& peer_id, const ps_rpc::AllocateSwitchChannelEvent& req);
  common::Result HandleRemoteReleaseSwitchChannel(
      const std::string& peer_id, const ps_rpc::ReleaseSwitchChannelEvent& req);

  [[nodiscard]] std::optional<SwitchPeerChannelState> GetPeerState(
      const std::string& peer_id) const;
  [[nodiscard]] std::vector<SwitchPeerChannelState> PreparedPeers() const;

  // ---------------------------------------------------------------------------
  // Bare Switch Channel Send (ZERO ps_rpc::Rpc header bytes! WP-4 §4.1)
  // ---------------------------------------------------------------------------
  common::Result SendEventToPeer(const std::string& peer_id, const ps_rpc::EventMessage& event);
  common::Result SendProtoToPeer(const std::string& peer_id,
                                 const google::protobuf::Message& msg);

  // Synchronous ch=0 cmd_id=0xC9 OpenXR wrapper request ("PICOConnectRequest" / "PDCRequest").
  void SendOpenXrSyncRequestToPeer(
      const std::string& peer_id, const ps_rpc::EventMessage& inner_event,
      std::chrono::milliseconds timeout,
      std::function<void(RpcError err, ps_rpc::EventMessage inner_resp)> cb);

  // ---------------------------------------------------------------------------
  // Local IPC Client Role Registration & Routing (All 6 Verified Roles)
  // ---------------------------------------------------------------------------
  // Validates client_description belongs to this switch_type ("PICOConnect" vs "PDC").
  // Registers local IPC handlers on client.rpc (0x7D3 notify + 0x7D1 OpenXR sync request).
  // Rejects a second live primary occupant (PICOConnectExternal / StreamingControl) with
  // kClientExisted (matching upstream SwitchPicoConnectExternal::AddConnectClient 0x10007ed18);
  // driver/OpenXR runtime slot still allows replacing the previous occupant.
  common::Result RegisterLocalClient(SwitchLocalClient client);
  void UnregisterLocalClient(const std::string& client_id);
  [[nodiscard]] std::optional<ClientRole> GetLocalClientRole(const std::string& client_id) const;

  // Sends an EventMessage to a local IPC client by role via cmd_id=0x7D3 (Notify 0x27D3).
  common::Result SendEventToLocalRole(ClientRole role, const ps_rpc::EventMessage& event);
  common::Result SendProtoToLocalRole(ClientRole role, const google::protobuf::Message& msg);

  // Emits DynamicCommandEvent{"command":"pc_peer_disconnecting"} to the primary app/control role.
  common::Result SendPeerDisconnectingCommand();

  // ---------------------------------------------------------------------------
  // Routing & Interception Callbacks
  // ---------------------------------------------------------------------------
  void SetPeerEventCallback(PeerEventCallback cb);
  void SetPeerPreparedCallback(PeerPreparedCallback cb);
  void SetLocalClientEventCallback(LocalClientEventCallback cb);
  void SetOpenXrPeerRequestHandler(OpenXrPeerRequestHandler handler);
  void SetDynamicCommandHandlers(DynamicCommandHandlers handlers);

  // Controls whether unhandled local<->peer events auto-route between active peer & local clients.
  void SetAutoRoutingEnabled(bool enabled);

 private:
  struct PeerEntry {
    std::string peer_id;
    std::shared_ptr<RpcEndpoint> control_rpc;
    std::shared_ptr<ChannelMultiplexer> mux;
    uint8_t local_channel_id = kInvalidChannelId;
    uint8_t remote_channel_id = kInvalidChannelId;
    bool local_allocated = false;
    bool remote_allocated = false;
    bool prepared_notified = false;
  };

  struct SharedState {
    explicit SharedState(std::string sw_type) : switch_type(std::move(sw_type)) {}

    const std::string switch_type;
    mutable std::mutex mutex;
    std::unordered_map<std::string, PeerEntry> peers;
    std::string active_peer_id;

    // Singleton slots matching upstream SwitchPicoConnectExternal / SwitchPDCExternal:
    // primary_client_  : "PICOConnectExternal" or "StreamingControl"
    // driver_client_   : "SteamVRDriver" / "OpenXRRuntimeApp" or
    //                    "StreamingSceneRender" / "OpenXRRuntimeEngine"
    std::optional<SwitchLocalClient> primary_client;
    std::optional<SwitchLocalClient> driver_client;

    bool auto_routing_enabled = true;
    PeerEventCallback peer_event_callback;
    PeerPreparedCallback peer_prepared_callback;
    LocalClientEventCallback local_client_event_callback;
    OpenXrPeerRequestHandler openxr_peer_request_handler;
    DynamicCommandHandlers dynamic_command_handlers;
  };

  static bool IsPrimaryRole(ClientRole role) noexcept;
  static std::string_view OpenXrWrapperNameForSwitch(std::string_view switch_type) noexcept;
  static void HandleIncomingSwitchPayload(const std::weak_ptr<SharedState>& weak_state,
                                          const std::string& peer_id,
                                          uint8_t channel_id,
                                          std::vector<std::byte> payload);
  static void HandleIncomingLocalNotify(const std::weak_ptr<SharedState>& weak_state,
                                        const std::string& client_id,
                                        ClientRole role,
                                        std::span<const std::byte> body);
  static void HandleIncomingLocalSyncRequest(const std::weak_ptr<SharedState>& weak_state,
                                             const std::string& client_id,
                                             ClientRole role,
                                             std::span<const std::byte> body,
                                             RpcReplyFn reply);
  static bool TryHandleClientDynamicCommand(const std::shared_ptr<SharedState>& state,
                                            ClientRole source_role,
                                            const ps_rpc::EventMessage& event);
  static bool TryHandlePeerDynamicCommand(const std::shared_ptr<SharedState>& state,
                                          const ps_rpc::EventMessage& event);
  static common::Result SendEventToPeerInternal(const std::shared_ptr<SharedState>& state,
                                                const std::string& peer_id,
                                                const ps_rpc::EventMessage& event);
  static common::Result SendEventToClientRpc(const std::shared_ptr<RpcEndpoint>& rpc,
                                             const ps_rpc::EventMessage& event);
  static void ReplyWithResultEvent(const RpcReplyFn& reply, const common::Result& res);

  common::Result HandleRemoteAllocateSwitchChannelInternal(
      const std::string& peer_id, const ps_rpc::AllocateSwitchChannelEvent& req,
      PeerPreparedCallback* out_prepared_cb,
      std::optional<SwitchPeerChannelState>* out_prepared_snapshot);

  std::string switch_type_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::protocol
