#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/transport.h"
#include "openpico/base/unique_handle.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/protocol/discovery.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/peer_service_manager.h"
#include "openpico/protocol/remote_config_manager.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/server/control_shim_server.h"
#include "openpico/server/server_cli.h"
#include "openpico/server/streaming_session_runtime.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::server {

struct StreamingServiceDaemonConfig {
  std::string pipe_path = std::string(protocol::ipc_constants::kLocalStreamPath);
  bool enable_tcp_ipc = false;
  uint16_t tcp_ipc_port = 0U;  // Disabled by default for local security (ADR-0002)
  std::string tcp_ipc_host = std::string(protocol::ipc_constants::kLocalTcpHost);
  std::string control_shim_path = std::string(kDefaultControlShimPath);
  std::string frame_socket_path = common::DefaultFrameSocketPath();
  std::string region = "CN";
  bool acquire_instance_lock = false;
  uint32_t desktop_stats_interval_ms = 1000U;

  protocol::PeerServiceManagerConfig peer_config{};
  protocol::RemoteConfigManagerConfig remote_config{};
  SessionRuntimeConfig session_config{};

  [[nodiscard]] static StreamingServiceDaemonConfig FromCliOptions(
      const ServerCliOptions& opts);
};

// Core Linux daemon replacing upstream PICO ps_server (DESIGN-0001 §3.1 & ADR-0002):
// - Exposes LocalStream IPC (/tmp/pico_connect_pipe) + optional 127.0.0.1 TCP IPC
// - Exposes /tmp/ps_server_control_swan compatibility shim
// - Accepts all 6 verified client roles & triggers PeerServiceManager lazy start/stop
// - Routes "PICOConnect" & "PDC" Switch events, pairing/auth, and streaming session control
// - Runs StreamingSessionRuntime (VideoSendStream + ABR + Audio + EventStream 0x20C9)
// - Gracefully sends DisconnectClient (0xBB9), restores audio defaults, and unlinks sockets
class StreamingServiceDaemon {
 public:
  explicit StreamingServiceDaemon(StreamingServiceDaemonConfig config = {});
  ~StreamingServiceDaemon();

  StreamingServiceDaemon(const StreamingServiceDaemon&) = delete;
  StreamingServiceDaemon& operator=(const StreamingServiceDaemon&) = delete;

  // Injects an extra discovery backend (e.g., MockDiscoveryBackend) before Start().
  void AddDiscoveryBackend(std::shared_ptr<protocol::IDiscoveryBackend> backend);

  [[nodiscard]] common::Result Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

  // Runtime endpoints & status inspection.
  [[nodiscard]] std::string ResolvedPipePath() const;
  [[nodiscard]] std::string ResolvedFrameSocketPath() const;
  [[nodiscard]] uint16_t BoundTcpIpcPort() const noexcept;
  [[nodiscard]] uint16_t MajorServicePort() const noexcept;
  [[nodiscard]] uint16_t ManualDetectPort() const noexcept;
  [[nodiscard]] std::string LocalServiceId() const;
  [[nodiscard]] size_t ConnectedLocalClientCount() const;
  [[nodiscard]] std::string StatusJson() const;
  [[nodiscard]] const StreamingServiceDaemonConfig& ResolvedConfig() const noexcept {
    return config_;
  }

  [[nodiscard]] std::shared_ptr<protocol::PeerServiceManager> PeerManager() const noexcept {
    return peer_manager_;
  }
  [[nodiscard]] std::shared_ptr<StreamingSessionRuntime> SessionRuntime() const noexcept {
    return session_runtime_;
  }
  [[nodiscard]] std::shared_ptr<protocol::RemoteConfigManager> RemoteConfig() const noexcept {
    return remote_config_manager_;
  }

 private:
  struct LocalClientSession {
    uint64_t internal_id = 0U;
    std::string client_id;
    std::string client_name;
    std::string client_version;
    std::optional<protocol::ClientRole> role;
    bool registered = false;

    std::shared_ptr<base::ITransportSession> transport;
    std::shared_ptr<base::ITransportSessionObserver> transport_observer;
    std::shared_ptr<protocol::ChannelMultiplexer> mux;
    std::shared_ptr<protocol::RpcEndpoint> rpc;

    // Compatible client-managed sessions (StartSession/UpdateSession/StopSession/CreateStream).
    std::unordered_map<std::string, common::SessionParam> managed_sessions;
    std::unordered_map<std::string, uint8_t> local_switch_channels;
    std::unordered_map<std::string, uint8_t> remote_switch_channels;
  };

  class LocalAcceptObserver;
  class PeerObserverAdapter;

  struct SharedState {
    mutable std::mutex mutex;
    bool stopping = false;
    uint64_t next_internal_id = 1U;
    std::string resolved_pipe_path;
    std::string resolved_frame_socket_path;
    std::unordered_map<uint64_t, std::shared_ptr<LocalClientSession>> clients;
    std::string active_target_conn_id;
    std::string pending_start_request_id;
    std::string cached_connect_config_json;
    base::TaskQueue::TimerHandle desktop_stats_timer;
    bool desktop_stats_running = false;
  };

  common::Result AcquireInstanceLock();
  void ReleaseInstanceLock();
  void StopLocked();

  void StartDesktopStatsTimer();
  void StopDesktopStatsTimer();
  void ScheduleDesktopStatsTick();
  void SendStopAllToPrimaryLocalClient();
  void EmitExternalDeviceListItem(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                                  ps_rpc::pico_connect::ListOperationType op);
  void SendConnectedPeersSnapshot(const std::shared_ptr<LocalClientSession>& client);
  bool HandleLocalDynamicCommandAction(const ps_rpc::EventMessage& event);
  void SendUnicastDiscoveryProbe(std::string_view target_ip) const;
  bool HasPrimaryLocalClient() const;

  void SendEventToPrimaryLocalClient(std::string_view switch_type,
                                     const ps_rpc::EventMessage& event);
  void SendProtoToPrimaryLocalClient(std::string_view switch_type,
                                     const google::protobuf::Message& msg);
  void SendEventToLocalSession(const std::shared_ptr<LocalClientSession>& client,
                               std::string_view switch_type,
                               const ps_rpc::EventMessage& event);
  void HandleLocalClientSwitchPayload(uint64_t internal_id, std::string_view switch_type,
                                      uint8_t channel_id, std::vector<std::byte> payload);

  void WireSwitchHandlers();
  void HandleAcceptedLocalTransport(std::shared_ptr<base::ITransportSession> session);
  void SetupLocalClientRpcHandlers(const std::shared_ptr<LocalClientSession>& client);
  void HandleLocalClientConnect(const std::shared_ptr<LocalClientSession>& client,
                                std::span<const std::byte> body, protocol::RpcReplyFn reply);
  void HandleLocalClientDisconnect(const std::shared_ptr<LocalClientSession>& client,
                                   std::span<const std::byte> body, protocol::RpcReplyFn reply);
  void HandleLocalClientServiceRequest(const std::shared_ptr<LocalClientSession>& client,
                                       std::span<const std::byte> body,
                                       protocol::RpcReplyFn reply);
  void HandleLocalCreateSession(const std::shared_ptr<LocalClientSession>& client,
                                std::span<const std::byte> body, protocol::RpcReplyFn reply);
  void HandleLocalUpdateSessionState(const std::shared_ptr<LocalClientSession>& client,
                                     std::span<const std::byte> body,
                                     protocol::RpcReplyFn reply);
  void HandleLocalClientClosed(uint64_t internal_id, int32_t error_code, std::string_view reason);

  void HandleHmdPicoConnectEvent(const std::string& connection_id,
                                 const ps_rpc::EventMessage& event);
  void HandleLocalPicoConnectEvent(const std::string& client_id, protocol::ClientRole role,
                                   const ps_rpc::EventMessage& event);
  void HandleEventStreamNotifyFromHmd(const ps_rpc::EventMessage& event);
  void HandleIncomingDesktopFrame(const common::ReceivedDesktopFrame& frame);
  [[nodiscard]] ps_rpc::pico_connect::SetStreamingSessionParamRequest
  BuildDesktopSessionParamRequest(const common::SessionParam& local_param,
                                  std::string_view cached_config_json) const;

  void HandlePeerConnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn);
  void HandlePeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                              const common::Result& reason);
  void HandleWirelessConfirmRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req);
  void HandleWirelessConfirmCancelled(
      const std::string& connection_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req);
  void HandlePeerDisconnectRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req);
  void HandleServiceDiscoveryTrack(const protocol::ServiceDiscoveryTrackEvent& track);
  void HandleUsbFaultJson(const std::string& json_payload);

  StreamingServiceDaemonConfig config_;
  mutable std::mutex lifecycle_mutex_;
  std::atomic<uint16_t> bound_tcp_ipc_port_{0U};
  base::UniqueFd lock_fd_;

  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<protocol::RemoteConfigManager> remote_config_manager_;
  std::shared_ptr<protocol::PeerServiceManager> peer_manager_;
  std::shared_ptr<StreamingSessionRuntime> session_runtime_;
  std::shared_ptr<ControlShimServer> control_shim_;
  std::unique_ptr<common::DesktopFrameIpcServer> frame_ipc_server_;

  std::shared_ptr<base::TransportServerLocalStream> local_stream_server_;
  std::shared_ptr<base::TransportServerTcp3> tcp_ipc_server_;
  std::shared_ptr<LocalAcceptObserver> local_accept_observer_;
  std::shared_ptr<PeerObserverAdapter> peer_observer_adapter_;

  std::shared_ptr<SharedState> state_;
  std::atomic<bool> running_{false};
  std::atomic<uint64_t> frame_ipc_rx_count_{0U};
  std::atomic<uint64_t> frame_ipc_not_ready_count_{0U};
  std::atomic<uint64_t> frame_ipc_err_count_{0U};
  std::atomic<uint64_t> input_switch_rx_count_{0U};
  std::atomic<uint64_t> input_eventstream_rx_count_{0U};
  std::atomic<uint64_t> input_no_client_warn_count_{0U};
};

}  // namespace openpico::server
