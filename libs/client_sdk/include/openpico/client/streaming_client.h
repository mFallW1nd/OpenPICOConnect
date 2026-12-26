#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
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

#include <boost/asio/steady_timer.hpp>
#include <google/protobuf/message.h>

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/event/event.pb.h"

namespace openpico::client {

// Transport mode matching ps_client::StreamingClient::Create(..., mode) (WP-4 §3.1):
//   0 -> StreamingClientImpl    (TransportType::kLocalStream = 7, /tmp/pico_connect_pipe)
//   1 -> StreamingTcpClientImpl (TransportType::kTcp = 0,         127.0.0.1:54000)
enum class StreamingClientMode : uint8_t {
  kLocalStream = 0,
  kTcp = 1,
};

// Exact upstream StreamingClientImpl state machine (WP-4 §3.2).
enum class StreamingClientState : uint8_t {
  kIdle = 0,
  kConnecting = 1,
  kTransportConnected = 2,
  kRpcConnecting = 3,
  kConnected = 4,
};

[[nodiscard]] constexpr std::string_view ToString(StreamingClientMode mode) noexcept {
  switch (mode) {
    case StreamingClientMode::kLocalStream:
      return "LocalStream";
    case StreamingClientMode::kTcp:
      return "Tcp";
  }
  return "Unknown";
}

[[nodiscard]] constexpr std::string_view ToString(StreamingClientState state) noexcept {
  switch (state) {
    case StreamingClientState::kIdle:
      return "Idle";
    case StreamingClientState::kConnecting:
      return "Connecting";
    case StreamingClientState::kTransportConnected:
      return "TransportConnected";
    case StreamingClientState::kRpcConnecting:
      return "RpcConnecting";
    case StreamingClientState::kConnected:
      return "Connected";
  }
  return "Unknown";
}

inline constexpr size_t kClientIdLength = 8U;

struct StreamingClientConfig {
  StreamingClientMode mode = StreamingClientMode::kLocalStream;

  // Endpoint overrides (empty/0 uses upstream defaults:
  // "pico_connect_pipe" -> "/tmp/pico_connect_pipe" for LocalStream;
  // "127.0.0.1:54000" for Tcp).
  std::string endpoint_host;
  uint16_t endpoint_port = 0U;

  // Identity metadata sent in ConnectToServiceReq (cmd_id = 0x3E9).
  // Empty client_id auto-generates an 8-char CSPRNG alphanumeric ID.
  // Empty client_name defaults to client_id.
  std::string client_id;
  std::string client_name;
  std::string client_version = std::string(protocol::ipc_constants::kServiceVersion);
  std::string client_description = std::string(protocol::client_roles::kPicoConnectExternal);
  std::string service_id;

  // Exact upstream RPC call timeouts (WP-4 §2.3 & §3.2).
  std::chrono::milliseconds connect_timeout = protocol::rpc_timeouts::kConnectToService;
  std::chrono::milliseconds disconnect_timeout = protocol::rpc_timeouts::kDisconnectFromService;
  std::chrono::milliseconds request_timeout = protocol::rpc_timeouts::kProcessServiceRequest;

  // Local IPC uses OS EOF detection with zero recovery stall (0 ms by default).
  uint32_t tcp_recovery_window_ms = 0U;
  uint32_t send_buffer_bytes = 1U * 1024U * 1024U;
  uint32_t recv_buffer_bytes = 1U * 1024U * 1024U;
};

struct SwitchChannelInfo {
  std::string switch_type;
  uint8_t local_channel_id = protocol::kInvalidChannelId;
  uint8_t remote_channel_id = protocol::kInvalidChannelId;
  bool local_allocated = false;
  bool remote_allocated = false;

  [[nodiscard]] bool IsPrepared() const noexcept {
    return local_allocated && remote_allocated &&
           protocol::IsDynamicChannelId(local_channel_id) &&
           protocol::IsDynamicChannelId(remote_channel_id);
  }
};

struct StreamingClientCallbacks {
  using ConnectResultCallback = std::function<void(const common::Result& result)>;
  using DisconnectCallback = std::function<void(const common::Result& reason)>;
  using NotifyEventCallback = std::function<void(const ps_rpc::EventMessage& event)>;
  using ClientRequestReplyFn =
      std::function<void(int32_t error_code, const ps_rpc::EventMessage& resp)>;
  using ClientRequestCallback =
      std::function<void(const ps_rpc::EventMessage& req, ClientRequestReplyFn reply)>;
  using SwitchEventCallback =
      std::function<void(std::string_view switch_type, const ps_rpc::EventMessage& event)>;
  using SwitchPreparedCallback = std::function<void(const SwitchChannelInfo& info)>;

  ConnectResultCallback on_connect_result;
  DisconnectCallback on_disconnect;
  NotifyEventCallback on_receive_notify_event;
  ClientRequestCallback on_receive_client_request;
  SwitchEventCallback on_receive_switch_event;
  SwitchPreparedCallback on_switch_channel_prepared;
};

// Local IPC & multiplexed session client mirroring upstream ps_client::StreamingClientImpl
// and ps_client::StreamingTcpClientImpl (WP-4 §3-5 & DESIGN-0001 §4.5).
// Uses an internal shared state so destruction never calls shared_from_this() and tearing
// down without explicit DisconnectFromService() is always race- and deadlock-free.
class StreamingClient {
 public:
  using ClientEventResponseCallback =
      std::function<void(protocol::RpcError err, const ps_rpc::EventMessage& resp)>;
  using SwitchEventCallback = StreamingClientCallbacks::SwitchEventCallback;
  using SwitchAllocateCallback =
      std::function<void(const common::Result& result, uint8_t local_channel_id)>;
  using SessionRpcCallback =
      std::function<void(const common::Result& result, std::string_view session_id)>;
  using CreateStreamCallback = std::function<void(
      const common::Result& result, std::shared_ptr<protocol::BoundMediaChannel> channel)>;

  explicit StreamingClient(StreamingClientConfig config = {},
                           StreamingClientCallbacks callbacks = {},
                           std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  virtual ~StreamingClient();

  StreamingClient(const StreamingClient&) = delete;
  StreamingClient& operator=(const StreamingClient&) = delete;

  [[nodiscard]] static std::shared_ptr<StreamingClient> Create(
      StreamingClientConfig config, StreamingClientCallbacks callbacks = {},
      std::shared_ptr<base::TaskQueue> task_queue = nullptr);

  [[nodiscard]] static std::shared_ptr<StreamingClient> Create(
      StreamingClientMode mode, StreamingClientCallbacks callbacks = {},
      std::shared_ptr<base::TaskQueue> task_queue = nullptr);

  // ---------------------------------------------------------------------------
  // Identity & State Inspection
  // ---------------------------------------------------------------------------
  [[nodiscard]] StreamingClientMode Mode() const noexcept;
  [[nodiscard]] StreamingClientState State() const noexcept;
  [[nodiscard]] bool IsConnected() const noexcept {
    return State() == StreamingClientState::kConnected;
  }

  [[nodiscard]] std::string GetClientId() const;
  [[nodiscard]] std::string GetClientName() const;
  [[nodiscard]] std::string GetClientVersion() const;
  [[nodiscard]] std::string GetClientDescription() const;
  [[nodiscard]] std::string GetServiceId() const;
  [[nodiscard]] std::string GetServiceVersion() const;
  [[nodiscard]] std::shared_ptr<base::TaskQueue> GetTaskQueue() const;

  void SetCallbacks(StreamingClientCallbacks callbacks);

  // ---------------------------------------------------------------------------
  // Connection Lifecycle (ConnectToService 0x3E9, DisconnectFromService 0x3EA)
  // ---------------------------------------------------------------------------
  common::Result ConnectToService();
  common::Result ConnectToService(std::string_view client_name,
                                  std::string_view client_description);
  common::Result ConnectToService(std::string_view client_name, protocol::ClientRole role);

  // Blocking convenience wrappers for CLI/tests (must not be called on TaskQueue thread).
  common::Result ConnectToServiceSync(
      std::chrono::milliseconds wait_timeout = std::chrono::milliseconds{2000});
  common::Result ConnectToServiceSync(
      std::string_view client_name, std::string_view client_description,
      std::chrono::milliseconds wait_timeout = std::chrono::milliseconds{2000});
  common::Result ConnectToServiceSync(
      std::string_view client_name, protocol::ClientRole role,
      std::chrono::milliseconds wait_timeout = std::chrono::milliseconds{2000});

  // Graceful disconnect (0x3EA, 100 ms timeout) + transport teardown.
  // Safe to call from any thread (non-blocking if called on TaskQueue thread).
  common::Result DisconnectFromService(int32_t reason_code = 0);

  // ---------------------------------------------------------------------------
  // Local IPC Messaging on Channel 0 (0x7D3 Notify / 0x7D1 Request)
  // ---------------------------------------------------------------------------
  common::Result SendNotifyEvent(const ps_rpc::EventMessage& event);
  common::Result SendNotifyProto(const google::protobuf::Message& msg, int32_t event_id = 0);

  uint32_t SendClientRequest(const ps_rpc::EventMessage& req, std::chrono::milliseconds timeout,
                             ClientEventResponseCallback cb);
  uint32_t SendClientRequest(const ps_rpc::EventMessage& req, ClientEventResponseCallback cb);

  // ---------------------------------------------------------------------------
  // Switch Channel Registration (cmd_id = 0xC9) & Bare EventMessage Transport
  // ---------------------------------------------------------------------------
  void RegisterSwitchChannel(
      std::string_view switch_type, SwitchEventCallback on_event = {},
      SwitchAllocateCallback on_done = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  common::Result UnregisterSwitchChannel(std::string_view switch_type);
  common::Result SetRemoteSwitchChannel(std::string_view switch_type, uint8_t remote_channel_id);

  // Sends raw serialized EventMessage (ZERO ps_rpc::Rpc header bytes) on remote Switch channel.
  common::Result SendSwitchEvent(std::string_view switch_type, const ps_rpc::EventMessage& event);
  common::Result SendSwitchProto(std::string_view switch_type, const google::protobuf::Message& msg,
                                 int32_t event_id = 0);

  [[nodiscard]] std::optional<SwitchChannelInfo> GetSwitchChannelInfo(
      std::string_view switch_type) const;

  // ---------------------------------------------------------------------------
  // Session EventStream (0x20C9) Client Binding
  // ---------------------------------------------------------------------------
  [[nodiscard]] std::expected<std::shared_ptr<protocol::EventStream>, common::Result>
  BindEventStream(std::string stream_id = {},
                  uint8_t remote_channel_id = protocol::kInvalidChannelId);

  common::Result UpdateEventStreamRemoteChannel(std::string_view stream_id,
                                                uint8_t remote_channel_id);
  common::Result UnbindEventStream(std::string_view stream_id);
  [[nodiscard]] std::shared_ptr<protocol::EventStream> GetEventStream(
      std::string_view stream_id) const;

  // ---------------------------------------------------------------------------
  // Session Media Control RPCs (CreateSession 0x7D1 / UpdateSessionState 0x7D2)
  // ---------------------------------------------------------------------------
  void StartSession(
      common::SessionParam param, SessionRpcCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void UpdateSession(
      common::SessionParam param, common::SessionStateType state, SessionRpcCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void StopSession(
      std::string_view session_id, SessionRpcCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void CreateStream(
      std::string_view session_id, common::VideoStream stream, CreateStreamCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void CreateStream(
      std::string_view session_id, common::AudioStream stream, CreateStreamCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void CreateStream(
      std::string_view session_id, common::EventStreamConfig stream, CreateStreamCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  void DestroyStream(
      std::string_view session_id, std::string_view stream_id, SessionRpcCallback cb = {},
      std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest);

  [[nodiscard]] std::optional<common::SessionParam> GetSessionParam(
      std::string_view session_id) const;

 private:
  struct SwitchChannelEntry {
    SwitchChannelInfo info;
    SwitchEventCallback event_callback;
    bool prepared_notified = false;
  };

  struct BoundEventStreamEntry {
    std::string stream_id;
    uint8_t local_channel_id = protocol::kInvalidChannelId;
    std::shared_ptr<protocol::BoundMediaChannel> channel;
    std::shared_ptr<protocol::EventStream> stream;
  };

  struct ManagedSessionEntry {
    common::SessionParam param;
    common::SessionStateType state = common::SessionStateType::kIdle;
    std::unordered_map<std::string, std::shared_ptr<protocol::BoundMediaChannel>> stream_channels;
  };

  struct TeardownResources {
    std::shared_ptr<base::ITransportSessionObserver> transport_observer;
    std::shared_ptr<base::ITransportClient> transport;
    std::shared_ptr<protocol::ChannelMultiplexer> mux;
    std::shared_ptr<protocol::RpcEndpoint> rpc;
    std::vector<std::shared_ptr<protocol::EventStream>> event_streams;
  };

  struct DeferredTeardownEntry {
    std::mutex mutex;
    bool released = false;
    TeardownResources resources;
    std::shared_ptr<boost::asio::steady_timer> timer;

    void ReleaseOnce();
  };

  struct SharedState {
    StreamingClientConfig config;
    std::shared_ptr<base::TaskQueue> task_queue;
    bool owns_task_queue = false;

    mutable std::mutex mutex;
    bool destroyed = false;
    StreamingClientState state = StreamingClientState::kIdle;
    uint64_t connection_gen = 0;

    std::string client_id;
    std::string client_name;
    std::string client_description;
    std::string service_id;
    std::string service_version;

    StreamingClientCallbacks callbacks;
    StreamingClientCallbacks::ConnectResultCallback sync_connect_hook;
    uint64_t sync_connect_gen = 0;

    std::shared_ptr<base::ITransportSessionObserver> transport_observer;
    std::shared_ptr<base::ITransportClient> transport;
    std::shared_ptr<protocol::ChannelMultiplexer> mux;
    std::shared_ptr<protocol::RpcEndpoint> rpc;

    std::unordered_map<std::string, SwitchChannelEntry> switch_channels;
    std::unordered_map<std::string, BoundEventStreamEntry> event_streams;
    std::unordered_map<std::string, ManagedSessionEntry> sessions;

    // Deferred teardown bundles (0xBB9 reply flush & TaskQueue-thread 0x3EA disconnect).
    // Callbacks hold only weak_ptr to break all strong reference cycles.
    std::vector<std::shared_ptr<DeferredTeardownEntry>> deferred_teardowns;
  };

  static TeardownResources DetachActiveResourcesLocked(SharedState& state);
  static void ReleaseResources(TeardownResources resources);
  static bool SessionHasStreamIdLocked(const ManagedSessionEntry& entry,
                                       std::string_view stream_id);
  static std::expected<std::shared_ptr<protocol::BoundMediaChannel>, common::Result>
  AllocateStreamChannel(const std::shared_ptr<protocol::ChannelMultiplexer>& mux,
                        uint32_t requested_channel);
  common::Result ConnectToServiceInternal(
      std::string_view client_name, std::string_view client_description,
      StreamingClientCallbacks::ConnectResultCallback sync_hook, uint64_t* out_gen);
  static void BeginConnectOnQueue(const std::shared_ptr<SharedState>& state, uint64_t gen);
  static void HandleConnectResponse(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                    protocol::RpcError err,
                                    std::span<const std::byte> resp_body);
  static void HandleTransportClosed(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                    int32_t error_code, std::string_view reason);
  static void HandleDisconnectClientRequest(const std::shared_ptr<SharedState>& state,
                                            uint64_t gen, std::span<const std::byte> req_body,
                                            protocol::RpcReplyFn reply);
  static void HandleIncomingNotifyEvent(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                        std::span<const std::byte> body);
  static void HandleIncomingClientRequest(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                          std::span<const std::byte> req_body,
                                          protocol::RpcReplyFn reply);
  static void HandleIncomingServiceRequest(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                           std::span<const std::byte> req_body,
                                           protocol::RpcReplyFn reply);
  static void HandleIncomingSwitchPayload(const std::weak_ptr<SharedState>& weak_state,
                                          uint64_t gen, const std::string& switch_type,
                                          uint8_t channel_id, std::vector<std::byte> payload);
  static void FireConnectResult(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                const common::Result& result);

  void SendUpdateSessionAfterStreamMutation(
      const std::string& session_id, std::string stream_id,
      std::shared_ptr<protocol::BoundMediaChannel> new_channel, bool rollback_on_failure,
      CreateStreamCallback cb, std::chrono::milliseconds timeout);

  std::shared_ptr<SharedState> state_;
};

// Localhost TCP variant mirroring upstream ps_client::StreamingTcpClientImpl
// (TransportType::kTcp = 0, default endpoint 127.0.0.1:54000).
class StreamingTcpClient : public StreamingClient {
 public:
  explicit StreamingTcpClient(StreamingClientConfig config = {},
                              StreamingClientCallbacks callbacks = {},
                              std::shared_ptr<base::TaskQueue> task_queue = nullptr);

  StreamingTcpClient(std::string host, uint16_t port, StreamingClientCallbacks callbacks = {},
                     std::shared_ptr<base::TaskQueue> task_queue = nullptr);

  ~StreamingTcpClient() override = default;

 private:
  static StreamingClientConfig NormalizeTcpConfig(StreamingClientConfig config);
};

}  // namespace openpico::client
