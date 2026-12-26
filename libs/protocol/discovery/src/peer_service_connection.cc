#include "openpico/protocol/peer_service_connection.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/service.pb.h"

namespace openpico::protocol {
namespace {

[[nodiscard]] common::ConnectionType InferConnectionType(
    common::ConnectionType configured, const std::shared_ptr<base::ITransportSession>& session) {
  if (configured != common::ConnectionType::kUndefined) {
    return configured;
  }
  if (!session) {
    return common::ConnectionType::kUndefined;
  }
  switch (session->Type()) {
    case base::TransportType::kTcp:
      return common::ConnectionType::kTcp;
    case base::TransportType::kUsb:
      return common::ConnectionType::kUsb;
    case base::TransportType::kUdp:
      return common::ConnectionType::kUdp;
    default:
      return common::ConnectionType::kUndefined;
  }
}

[[nodiscard]] std::vector<std::byte> SerializeMessage(const google::protobuf::MessageLite& msg) {
  std::string s;
  if (!msg.SerializeToString(&s)) {
    return {};
  }
  std::vector<std::byte> out(s.size());
  if (!s.empty()) {
    std::memcpy(out.data(), s.data(), s.size());
  }
  return out;
}

template <typename ProtoT>
[[nodiscard]] bool ParseMessage(std::span<const std::byte> body, ProtoT* out) {
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return false;
  }
  const char* ptr = body.empty() ? "" : reinterpret_cast<const char*>(body.data());
  return out->ParseFromArray(ptr, static_cast<int>(body.size()));
}

}  // namespace

std::string_view ToString(PeerConnectionState state) noexcept {
  switch (state) {
    case PeerConnectionState::kIdle:
      return "kIdle";
    case PeerConnectionState::kStarted:
      return "kStarted";
    case PeerConnectionState::kConnecting:
      return "kConnecting";
    case PeerConnectionState::kConnected:
      return "kConnected";
    case PeerConnectionState::kStopped:
      return "kStopped";
  }
  return "kUnknown";
}

class PeerServiceConnection::TransportObserverBridge : public base::ITransportSessionObserver {
 public:
  explicit TransportObserverBridge(std::weak_ptr<PeerServiceConnection> owner)
      : owner_(std::move(owner)) {}

  void Detach() noexcept { detached_.store(true, std::memory_order_release); }

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    if (auto owner = owner_.lock()) {
      owner->OnTransportReceiveData(channel_id, std::move(payload));
    }
  }

  void OnClosed(int32_t transport_error_code, std::string_view reason) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    if (auto owner = owner_.lock()) {
      owner->OnTransportClosedInternal(transport_error_code, reason);
    }
  }

  void OnRecovering(uint32_t remaining_budget_ms) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    if (auto owner = owner_.lock()) {
      owner->OnTransportRecoveringInternal(remaining_budget_ms);
    }
  }

  void OnRecovered() override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    if (auto owner = owner_.lock()) {
      owner->OnTransportRecoveredInternal();
    }
  }

 private:
  std::weak_ptr<PeerServiceConnection> owner_;
  std::atomic<bool> detached_{false};
};

PeerServiceConnection::PeerServiceConnection(std::shared_ptr<base::ITransportSession> session,
                                             PeerServiceConnectionConfig config,
                                             std::shared_ptr<base::TaskQueue> task_queue)
    : config_(std::move(config)),
      conn_type_(InferConnectionType(config_.connection_type, session)),
      first_packet_guard_active_(config_.enable_first_packet_guard &&
                                 conn_type_ == common::ConnectionType::kTcp),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("peer-conn-io")),
      mux_(std::make_shared<ChannelMultiplexer>(session, conn_type_)),
      session_(std::move(session)),
      connection_id_(config_.initial_connection_id),
      telemetry_trace_id_(config_.initial_telemetry_trace_id) {
  if (config_.local_service_info.service_version.empty() &&
      config_.local_service_info.service_type == common::StreamingServiceType::kMrExternal) {
    config_.local_service_info.service_version = std::string(ipc_constants::kServiceVersion);
  }

  std::weak_ptr<ChannelMultiplexer> weak_mux = mux_;
  rpc_ = std::make_shared<RpcEndpoint>(
      task_queue_->Executor(), [weak_mux](std::vector<std::byte> bytes) {
        if (auto mux = weak_mux.lock()) {
          return mux->SendOnChannel(kChannelRpcControl, std::move(bytes));
        }
        return false;
      });

  ClockSyncSessionConfig cs_cfg{};
  cs_cfg.role = (config_.local_service_info.service_type == common::StreamingServiceType::kMr)
                    ? ClockSyncRole::kHmd
                    : ClockSyncRole::kDevice;
  cs_cfg.initial_delay_ms = config_.clock_sync_initial_delay_ms;
  cs_cfg.sync_interval_ms = config_.clock_sync_interval_ms;
  cs_cfg.rpc_timeout_ms = config_.clock_sync_rpc_timeout_ms;
  clock_sync_ = std::make_shared<ClockSyncSession>(rpc_, task_queue_, cs_cfg);
}

PeerServiceConnection::~PeerServiceConnection() {
  Stop(common::errors::service::kDisconnectByPeer);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool PeerServiceConnection::Start(std::weak_ptr<IPeerServiceConnectionObserver> observer) {
  std::shared_ptr<base::ITransportSession> sess;
  std::shared_ptr<TransportObserverBridge> bridge;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != PeerConnectionState::kIdle || session_ == nullptr) {
      return false;
    }
    state_ = PeerConnectionState::kStarted;
    observer_ = std::move(observer);
    const int64_t now_ms = base::TimestampMs();
    started_ts_ms_ = now_ms;
    last_rx_ts_ms_ = now_ms;
    last_keepalive_ts_ms_ = now_ms;
    first_packet_verified_ = !first_packet_guard_active_;
    bridge = std::make_shared<TransportObserverBridge>(weak_from_this());
    observer_bridge_ = bridge;
    sess = session_;
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  std::weak_ptr<RpcEndpoint> weak_rpc = rpc_;
  mux_->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceiveChannelPayload(ch, payload);
    }
  });

  RegisterRpcHandlers();
  rpc_->Start();

  // Register passive ClockSync (cmd_id=3002) responder immediately for HMD role so it is ready
  // the instant the PC transitions to kConnected and starts sending ClockSyncReq.
  if (config_.auto_start_clock_sync && clock_sync_->Role() == ClockSyncRole::kHmd) {
    (void)clock_sync_->Start();
  }

  // Bind session on mux, then install our observer bridge before detaching mux's internal bridge.
  mux_->AttachSession(sess, conn_type_);
  sess->SetObserver(bridge);
  mux_->DetachSession();
  (void)sess->Start();

  ScheduleKeepAlive(0U);
  ScheduleWatchdog();
  return true;
}

void PeerServiceConnection::Stop(const common::Result& reason) {
  DisconnectWithReason(reason, false);
}

void PeerServiceConnection::StopByLocalUser() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_by_local_user_ = true;
  }
  DisconnectWithReason(common::errors::service::kDisconnectByPeer, true);
}

std::shared_ptr<base::ITransportSession> PeerServiceConnection::DetachTransportSession() {
  std::shared_ptr<TransportObserverBridge> bridge;
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped) {
      return nullptr;
    }
    state_ = PeerConnectionState::kStopped;
    disconnect_notified_ = true;
    keepalive_timer_.Cancel();
    watchdog_timer_.Cancel();
    bridge = std::move(observer_bridge_);
    sess = std::move(session_);
  }

  if (bridge != nullptr) {
    bridge->Detach();
  }
  if (clock_sync_ != nullptr) {
    clock_sync_->Stop();
  }
  if (rpc_ != nullptr) {
    UnregisterRpcHandlers();
    rpc_->Stop();
  }
  if (mux_ != nullptr) {
    mux_->SetControlReceiveCallback(nullptr);
    mux_->DetachSession();
  }
  return sess;
}

bool PeerServiceConnection::RebindTransportSession(
    std::shared_ptr<base::ITransportSession> new_session,
    std::string_view restored_connection_id, std::string_view restored_trace_id) {
  if (!new_session) {
    return false;
  }

  std::shared_ptr<TransportObserverBridge> old_bridge;
  std::shared_ptr<TransportObserverBridge> new_bridge;
  std::shared_ptr<base::ITransportSession> old_session;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    old_bridge = std::move(observer_bridge_);
    old_session = std::move(session_);
    new_bridge = std::make_shared<TransportObserverBridge>(weak_from_this());
    observer_bridge_ = new_bridge;
    session_ = new_session;

    if (!restored_connection_id.empty()) {
      connection_id_.assign(restored_connection_id);
    }
    if (!restored_trace_id.empty()) {
      telemetry_trace_id_.assign(restored_trace_id);
    }

    state_ = PeerConnectionState::kConnected;
    was_connected_ = true;
    disconnect_notified_ = false;
    recovering_ = false;
    first_packet_verified_ = true;
    const int64_t now_ms = base::TimestampMs();
    connected_ts_ms_ = now_ms;
    last_rx_ts_ms_ = now_ms;
    last_keepalive_ts_ms_ = now_ms;
    keepalive_timer_.Cancel();
    watchdog_timer_.Cancel();
  }

  if (old_bridge != nullptr) {
    old_bridge->Detach();
  }
  if (old_session != nullptr && old_session != new_session) {
    old_session->Close();
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  // Ensure control callback, RPC endpoint, and ClockSync are live BEFORE rebinding mux_ and
  // swapping new_session's observer so zero post-rebind USB2 RX packets can ever be dropped.
  std::weak_ptr<RpcEndpoint> weak_rpc = rpc_;
  mux_->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceiveChannelPayload(ch, payload);
    }
  });

  if (!rpc_->IsRunning()) {
    RegisterRpcHandlers();
    rpc_->Start();
  }
  if (config_.auto_start_clock_sync && !clock_sync_->IsRunning()) {
    (void)clock_sync_->Start();
  }

  // Rebind ChannelMultiplexer and every live BoundMediaChannel transparently to new_session.
  // Keep mux_'s observer live across the handoff and install new_bridge BEFORE detaching mux_.
  std::weak_ptr<PeerServiceConnection> weak_self = weak_from_this();
  mux_->SetClosedCallback([weak_self](int32_t err, std::string_view reason) {
    if (auto self = weak_self.lock()) {
      self->OnTransportClosedInternal(err, reason);
    }
  });
  mux_->RebindSession(new_session);
  new_session->SetObserver(new_bridge);
  mux_->DetachSession();
  mux_->SetClosedCallback(nullptr);
  (void)new_session->Start();

  ScheduleKeepAlive(config_.keepalive_interval_ms);
  ScheduleWatchdog();
  return true;
}

uint32_t PeerServiceConnection::SendServiceRequest(const ps_rpc::EventMessage& req_event,
                                                   std::chrono::milliseconds timeout,
                                                   RpcResponseCallback cb) {
  return rpc_->SendRequest(streaming_server_cmd::kProcessServiceRequest, req_event, timeout,
                           std::move(cb));
}

RpcError PeerServiceConnection::SendServiceNotify(const ps_rpc::EventMessage& notify_event) {
  return rpc_->SendNotify(streaming_server_cmd::kProcessServiceNotify, notify_event);
}

PeerConnectionState PeerServiceConnection::State() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

bool PeerServiceConnection::WasConnectedBeforeStop() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return was_connected_;
}

bool PeerServiceConnection::IsCompatibleMode() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return is_compatible_mode_;
}

bool PeerServiceConnection::IsStoppedByLocalUser() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return stopped_by_local_user_;
}

bool PeerServiceConnection::IsFirstPacketVerified() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return first_packet_verified_;
}

common::ConnectionType PeerServiceConnection::ConnectionType() const noexcept {
  return conn_type_;
}

common::ConnectionInfo PeerServiceConnection::GetConnectionInfo() const {
  std::lock_guard<std::mutex> lock(mutex_);
  common::ConnectionInfo info{};
  info.connection_id = connection_id_;
  info.type = conn_type_;
  info.device_info = remote_device_info_;
  info.service_info = remote_service_info_;
  info.compatible = is_compatible_mode_;
  return info;
}

std::string PeerServiceConnection::ConnectionId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connection_id_;
}

std::string PeerServiceConnection::TelemetryTraceId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return telemetry_trace_id_;
}

common::DeviceInfo PeerServiceConnection::RemoteDeviceInfo() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return remote_device_info_;
}

common::ServiceInfo PeerServiceConnection::RemoteServiceInfo() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return remote_service_info_;
}

HeadsetProtocolGeneration PeerServiceConnection::ProtocolGeneration() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return protocol_generation_;
}

PeerDeviceInfo PeerServiceConnection::GetPeerDeviceInfo() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return PeerDeviceInfo{
      .device_info = remote_device_info_,
      .service_info = remote_service_info_,
      .protocol_generation = protocol_generation_,
  };
}

base::NetworkEndpoint PeerServiceConnection::LocalEndpoint() const {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->LocalEndpoint() : base::NetworkEndpoint{};
}

base::NetworkEndpoint PeerServiceConnection::RemoteEndpoint() const {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->RemoteEndpoint() : base::NetworkEndpoint{};
}

int64_t PeerServiceConnection::LastKeepAliveMs() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return last_keepalive_ts_ms_;
}

int64_t PeerServiceConnection::LastRxMs() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return last_rx_ts_ms_;
}

uint16_t PeerServiceConnection::LatestKeepAliveRttMs() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_keepalive_rtt_ms_;
}

std::array<uint16_t, kKeepAliveRttRingSize> PeerServiceConnection::KeepAliveRttHistory()
    const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return keepalive_rtt_ring_;
}

void PeerServiceConnection::SetLastKeepAliveMsForTest(int64_t ts_ms) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  last_keepalive_ts_ms_ = ts_ms;
}

void PeerServiceConnection::RegisterRpcHandlers() {
  auto weak_self = weak_from_this();
  rpc_->RegisterRequestHandler(
      streaming_server_cmd::kKeepAlive,
      [weak_self](uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply) {
        if (auto self = weak_self.lock()) {
          self->HandleKeepAliveReq(cmd_id, body, std::move(reply));
        }
      });
  rpc_->RegisterRequestHandler(
      streaming_server_cmd::kConnectToPeerService,
      [weak_self](uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply) {
        if (auto self = weak_self.lock()) {
          self->HandleConnectPeerServiceReq(cmd_id, body, std::move(reply));
        }
      });
  rpc_->RegisterRequestHandler(
      streaming_server_cmd::kCompatibleConnectToPeerService,
      [weak_self](uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply) {
        if (auto self = weak_self.lock()) {
          self->HandleCompatibleConnectPeerServiceReq(cmd_id, body, std::move(reply));
        }
      });
  rpc_->RegisterRequestHandler(
      streaming_server_cmd::kDisconnectFromPeerService,
      [weak_self](uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply) {
        if (auto self = weak_self.lock()) {
          self->HandleDisconnectPeerServiceReq(cmd_id, body, std::move(reply));
        }
      });
  rpc_->RegisterRequestHandler(
      streaming_server_cmd::kProcessServiceRequest,
      [weak_self](uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply) {
        if (auto self = weak_self.lock()) {
          self->HandleProcessServiceRequest(cmd_id, body, std::move(reply));
        }
      });
  rpc_->RegisterNotifyHandler(
      streaming_server_cmd::kProcessServiceNotify,
      [weak_self](uint16_t cmd_id, std::span<const std::byte> body) {
        if (auto self = weak_self.lock()) {
          self->HandleProcessServiceNotify(cmd_id, body);
        }
      });
}

void PeerServiceConnection::UnregisterRpcHandlers() {
  rpc_->UnregisterRequestHandler(streaming_server_cmd::kKeepAlive);
  rpc_->UnregisterRequestHandler(streaming_server_cmd::kConnectToPeerService);
  rpc_->UnregisterRequestHandler(streaming_server_cmd::kCompatibleConnectToPeerService);
  rpc_->UnregisterRequestHandler(streaming_server_cmd::kDisconnectFromPeerService);
  rpc_->UnregisterRequestHandler(streaming_server_cmd::kProcessServiceRequest);
  rpc_->UnregisterNotifyHandler(streaming_server_cmd::kProcessServiceNotify);
}

void PeerServiceConnection::OnTransportReceiveData(uint8_t channel_id,
                                                   std::vector<std::byte> payload) {
  bool need_guard = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      return;
    }
    last_rx_ts_ms_ = base::TimestampMs();
    need_guard = first_packet_guard_active_ && !first_packet_verified_;
  }

  if (need_guard) {
    uint32_t cmd_id = 0U;
    const FirstPacketVerdict verdict = CheckFirstReceiveData(channel_id, payload, &cmd_id);
    if (verdict == FirstPacketVerdict::kIgnoreStaleResponse) {
      return;
    }
    if (verdict == FirstPacketVerdict::kReject) {
      OPENPICO_LOG_WARN("PeerServiceConnection rejected invalid first TCP frame on ch={}",
                        channel_id);
      DisconnectWithReason(common::errors::service::kInvalidRpcMsg, false);
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    first_packet_verified_ = true;
  }

  mux_->DispatchIncomingFrame(channel_id, std::move(payload));
}

void PeerServiceConnection::OnTransportClosedInternal(int32_t transport_error_code,
                                                      std::string_view /*reason*/) {
  const common::Result mapped = common::TransportErrorCodeToResult(transport_error_code);
  DisconnectWithReason(mapped, false);
}

void PeerServiceConnection::OnTransportRecoveringInternal(uint32_t remaining_budget_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  recovering_ = true;
  recovery_grace_until_ms_ =
      base::TimestampMs() + static_cast<int64_t>(remaining_budget_ms) + 100;
}

void PeerServiceConnection::OnTransportRecoveredInternal() {
  std::lock_guard<std::mutex> lock(mutex_);
  recovering_ = false;
  last_rx_ts_ms_ = base::TimestampMs();
}

void PeerServiceConnection::ScheduleKeepAlive(uint32_t delay_ms) {
  if (task_queue_ == nullptr || !task_queue_->IsRunning()) {
    return;
  }
  auto weak_self = weak_from_this();
  auto timer = task_queue_->PostDelayed(std::chrono::milliseconds(delay_ms), [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->RunKeepAliveTick();
    }
  });
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ != PeerConnectionState::kStopped && state_ != PeerConnectionState::kIdle) {
    keepalive_timer_ = std::move(timer);
  } else {
    timer.Cancel();
  }
}

void PeerServiceConnection::RunKeepAliveTick() {
  ps_rpc::KeepAliveReq req;
  int64_t sent_ms = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      return;
    }
    sent_ms = base::TimestampMs();
    req.set_timestamp(sent_ms);
    req.set_service_id(config_.local_service_info.service_id);
    req.set_connection_id(state_ == PeerConnectionState::kConnected ? connection_id_ : "");
    req.set_service_version(config_.local_service_info.service_version);
  }

  auto weak_self = weak_from_this();
  (void)rpc_->SendRequest(
      streaming_server_cmd::kKeepAlive, req,
      std::chrono::milliseconds(config_.keepalive_rpc_timeout_ms),
      [weak_self, sent_ms](RpcError err, std::span<const std::byte> resp_body) {
        if (auto self = weak_self.lock()) {
          self->HandleKeepAliveResp(err, resp_body, sent_ms);
        }
      });

  ScheduleKeepAlive(config_.keepalive_interval_ms);
}

void PeerServiceConnection::HandleKeepAliveReq(uint32_t /*cmd_id*/,
                                               std::span<const std::byte> body,
                                               RpcReplyFn reply) {
  ps_rpc::KeepAliveReq req;
  if (!ParseMessage(body, &req)) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  ps_rpc::KeepAliveResp resp;
  bool should_disconnect = false;
  bool try_connect = false;
  bool compat_mode = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      return;
    }
    const int64_t now_ms = base::TimestampMs();
    last_keepalive_ts_ms_ = now_ms;

    if (state_ == PeerConnectionState::kConnected) {
      const bool service_mismatch =
          !remote_service_info_.service_id.empty() &&
          req.service_id() != remote_service_info_.service_id;
      // Exact upstream KeepAlive (0x10003d128): tolerate empty pre-handshake connection_id.
      const bool conn_mismatch = !is_compatible_mode_ && !connection_id_.empty() &&
                                 !req.connection_id().empty() &&
                                 req.connection_id() != connection_id_;
      if (service_mismatch || conn_mismatch) {
        should_disconnect = true;
      }
    } else if (state_ == PeerConnectionState::kStarted) {
      compat_mode = req.service_version().empty();
      if (compat_mode) {
        is_compatible_mode_ = true;
      }
      try_connect = true;
    }

    resp.set_timestamp(now_ms);
    resp.set_service_id(config_.local_service_info.service_id);
    resp.set_connection_id(state_ == PeerConnectionState::kConnected ? connection_id_ : "");
    resp.set_service_version(config_.local_service_info.service_version);
  }

  if (reply) {
    reply(0, SerializeMessage(resp));
  }

  if (should_disconnect) {
    DisconnectWithReason(common::errors::service::kInvalidConnectionId, false);
    return;
  }
  if (try_connect) {
    MaybeInitiateConnectRequest(compat_mode);
  }
}

void PeerServiceConnection::HandleKeepAliveResp(RpcError err, std::span<const std::byte> body,
                                                int64_t sent_ms) {
  const int64_t now_ms = base::TimestampMs();
  if (err != RpcError::kOk) {
    bool should_timeout_disconnect = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
        return;
      }
      // Upstream WP-3 §3.4: In kConnected, KeepAlive timeouts are ignored (watchdog owns liveness).
      if (err == RpcError::kTimeout && state_ != PeerConnectionState::kConnected && !recovering_ &&
          now_ms >= recovery_grace_until_ms_) {
        should_timeout_disconnect = true;
      }
    }
    if (should_timeout_disconnect) {
      DisconnectWithReason(common::errors::service::kKeepAliveTimeout, false);
    }
    return;
  }

  ps_rpc::KeepAliveResp resp;
  if (!ParseMessage(body, &resp)) {
    return;
  }

  bool id_mismatch = false;
  uint16_t rtt_ms = 0U;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      return;
    }
    last_keepalive_ts_ms_ = now_ms;

    const int64_t raw_rtt = std::max<int64_t>(0, now_ms - sent_ms);
    rtt_ms = static_cast<uint16_t>(
        std::min<int64_t>(raw_rtt, std::numeric_limits<uint16_t>::max()));
    latest_keepalive_rtt_ms_ = rtt_ms;
    keepalive_rtt_ring_[keepalive_rtt_index_ % kKeepAliveRttRingSize] = rtt_ms;
    ++keepalive_rtt_index_;

    if (state_ == PeerConnectionState::kConnected) {
      const bool service_mismatch =
          !remote_service_info_.service_id.empty() &&
          resp.service_id() != remote_service_info_.service_id;
      // Exact upstream HandleKeepAliveResp: tolerate empty pre-handshake connection_id.
      const bool conn_mismatch = !is_compatible_mode_ && !connection_id_.empty() &&
                                 !resp.connection_id().empty() &&
                                 resp.connection_id() != connection_id_;
      if (service_mismatch || conn_mismatch) {
        id_mismatch = true;
      }
    }
  }

  if (rtt_ms > kKeepAliveRttWarnThresholdMs) {
    OPENPICO_LOG_WARN("PeerServiceConnection high KeepAlive RTT: {} ms", rtt_ms);
  }
  if (id_mismatch) {
    DisconnectWithReason(common::errors::service::kInvalidConnectionId, false);
  }
}

void PeerServiceConnection::MaybeInitiateConnectRequest(bool compatible_mode) {
  // Exact upstream asymmetric handshake gate (SendConnectRequest 0x10003e0d8):
  // ONLY HMD (service_type == kMr == 0) initiates ConnectToPeerService; PC (kMrExternal == 1)
  // remains passive in kStarted and responds in HandleConnectPeerServiceReq.
  if (config_.local_service_info.service_type != common::StreamingServiceType::kMr) {
    return;
  }

  std::string conn_id;
  std::string trace_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != PeerConnectionState::kStarted) {
      return;
    }
    state_ = PeerConnectionState::kConnecting;
    is_compatible_mode_ = compatible_mode;
    if (!compatible_mode) {
      if (connection_id_.empty()) {
        connection_id_ = GenerateRandomId(kPeerConnectionIdLength);
      }
      if (telemetry_trace_id_.empty()) {
        telemetry_trace_id_ = GenerateRandomId(kPeerTelemetryTraceIdLength);
      }
      conn_id = connection_id_;
      trace_id = telemetry_trace_id_;
    }
  }

  auto weak_self = weak_from_this();
  const auto timeout = std::chrono::milliseconds(config_.connect_rpc_timeout_ms);

  if (!compatible_mode) {
    ps_rpc::ConnectPeerServiceReq req;
    common::cvt::ToProto(config_.local_device_info, req.mutable_device_info());
    common::cvt::ToProto(config_.local_service_info, req.mutable_service_info());
    req.set_connection_id(conn_id);
    req.set_telemetry_trace_id(trace_id);

    (void)rpc_->SendTypedRequest<ps_rpc::ConnectPeerServiceResp>(
        streaming_server_cmd::kConnectToPeerService, req, timeout,
        [weak_self](RpcError err, ps_rpc::ConnectPeerServiceResp resp) {
          auto self = weak_self.lock();
          if (!self) {
            return;
          }
          if (err != RpcError::kOk || resp.result().result_code() != 0) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (self->state_ == PeerConnectionState::kConnecting) {
              self->state_ = PeerConnectionState::kStarted;
            }
            return;
          }

          std::shared_ptr<IPeerServiceConnectionObserver> obs;
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (self->state_ != PeerConnectionState::kConnecting) {
              return;
            }
            self->remote_device_info_ = common::cvt::FromProto(resp.device_info());
            self->remote_service_info_ = common::cvt::FromProto(resp.service_info());
            self->UpdateProtocolGenerationLocked();
            if (!resp.connection_id().empty()) {
              self->connection_id_ = resp.connection_id();
            }
            if (!resp.telemetry_trace_id().empty()) {
              self->telemetry_trace_id_ = resp.telemetry_trace_id();
            }
            self->TransitionToConnectedLocked(false);
            obs = self->observer_.lock();
          }

          self->StartClockSyncAfterConnected();
          if (obs != nullptr) {
            obs->OnPeerConnected(self);
          }
        });
  } else {
    ps_rpc::CompatibleConnectPeerServiceReq req;
    req.set_service_id(config_.local_service_info.service_id);
    req.set_service_name(config_.local_service_info.service_name);
    req.set_service_version(config_.local_service_info.service_version);
    req.set_device_id(config_.local_device_info.device_id);
    req.set_device_name(config_.local_device_info.device_name);
    req.set_device_os_type(config_.local_device_info.device_os_type);

    (void)rpc_->SendTypedRequest<ps_rpc::CompatibleConnectPeerServiceResp>(
        streaming_server_cmd::kCompatibleConnectToPeerService, req, timeout,
        [weak_self](RpcError err, ps_rpc::CompatibleConnectPeerServiceResp resp) {
          auto self = weak_self.lock();
          if (!self) {
            return;
          }
          if (err != RpcError::kOk || resp.result().result_code() != 0) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (self->state_ == PeerConnectionState::kConnecting) {
              self->state_ = PeerConnectionState::kStarted;
            }
            return;
          }

          std::shared_ptr<IPeerServiceConnectionObserver> obs;
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (self->state_ != PeerConnectionState::kConnecting) {
              return;
            }
            self->remote_service_info_.service_id = resp.service_id();
            self->remote_service_info_.service_name = resp.service_name();
            self->remote_service_info_.service_version = resp.service_version();
            self->remote_device_info_.device_id = resp.device_id();
            self->remote_device_info_.device_name = resp.device_name();
            self->remote_device_info_.device_os_type = resp.device_os_type();
            self->remote_device_info_.device_version = "invalid";
            self->UpdateProtocolGenerationLocked();
            self->connection_id_ =
                resp.service_id() + "_" + std::to_string(static_cast<int>(self->conn_type_));
            self->TransitionToConnectedLocked(false);
            obs = self->observer_.lock();
          }

          self->StartClockSyncAfterConnected();
          if (obs != nullptr) {
            obs->OnPeerConnected(self);
          }
        });
  }
}

void PeerServiceConnection::HandleConnectPeerServiceReq(uint32_t /*cmd_id*/,
                                                        std::span<const std::byte> body,
                                                        RpcReplyFn reply) {
  ps_rpc::ConnectPeerServiceReq req;
  if (!ParseMessage(body, &req)) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  ps_rpc::ConnectPeerServiceResp resp;
  std::shared_ptr<IPeerServiceConnectionObserver> obs;
  bool transitioned = false;

  std::optional<std::pair<std::string, std::string>> grace_identity;
  if (conn_type_ == common::ConnectionType::kUsb && config_.resolve_usb_grace_identity != nullptr) {
    grace_identity = config_.resolve_usb_grace_identity(req.device_info().device_id());
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kConnected) {
      common::cvt::ToProto(common::errors::service::kConnectionHasBeenConnected.ToResult(),
                           resp.mutable_result());
    } else if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      common::cvt::ToProto(common::errors::service::kConnectionHasBeenStopped.ToResult(),
                           resp.mutable_result());
    } else {
      is_compatible_mode_ = false;
      remote_device_info_ = common::cvt::FromProto(req.device_info());
      remote_service_info_ = common::cvt::FromProto(req.service_info());
      UpdateProtocolGenerationLocked();
      if (grace_identity.has_value() && !grace_identity->first.empty()) {
        connection_id_ = grace_identity->first;
        if (!grace_identity->second.empty()) {
          telemetry_trace_id_ = grace_identity->second;
        }
      } else {
        connection_id_ = req.connection_id().empty() ? GenerateRandomId(kPeerConnectionIdLength)
                                                     : req.connection_id();
        if (!req.telemetry_trace_id().empty()) {
          telemetry_trace_id_ = req.telemetry_trace_id();
        } else if (telemetry_trace_id_.empty()) {
          telemetry_trace_id_ = GenerateRandomId(kPeerTelemetryTraceIdLength);
        }
      }

      TransitionToConnectedLocked(false);
      transitioned = true;
      obs = observer_.lock();

      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      common::cvt::ToProto(config_.local_device_info, resp.mutable_device_info());
      common::cvt::ToProto(config_.local_service_info, resp.mutable_service_info());
      resp.set_connection_id(connection_id_);
      resp.set_telemetry_trace_id(telemetry_trace_id_);
    }
  }

  if (reply) {
    reply(0, SerializeMessage(resp));
  }

  if (transitioned) {
    StartClockSyncAfterConnected();
    if (obs != nullptr) {
      if (auto self = weak_from_this().lock()) {
        obs->OnPeerConnected(self);
      }
    }
  }
}

void PeerServiceConnection::HandleCompatibleConnectPeerServiceReq(uint32_t /*cmd_id*/,
                                                                  std::span<const std::byte> body,
                                                                  RpcReplyFn reply) {
  ps_rpc::CompatibleConnectPeerServiceReq req;
  if (!ParseMessage(body, &req)) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  ps_rpc::CompatibleConnectPeerServiceResp resp;
  std::shared_ptr<IPeerServiceConnectionObserver> obs;
  bool transitioned = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kConnected) {
      common::cvt::ToProto(common::errors::service::kConnectionHasBeenConnected.ToResult(),
                           resp.mutable_result());
    } else if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      common::cvt::ToProto(common::errors::service::kConnectionHasBeenStopped.ToResult(),
                           resp.mutable_result());
    } else {
      is_compatible_mode_ = true;
      remote_service_info_.service_id = req.service_id();
      remote_service_info_.service_name = req.service_name();
      remote_service_info_.service_version = req.service_version();
      remote_device_info_.device_id = req.device_id();
      remote_device_info_.device_name = req.device_name();
      remote_device_info_.device_os_type = req.device_os_type();
      remote_device_info_.device_version = "invalid";
      UpdateProtocolGenerationLocked();
      connection_id_ = req.service_id() + "_" + std::to_string(static_cast<int>(conn_type_));
      if (telemetry_trace_id_.empty()) {
        telemetry_trace_id_ = GenerateRandomId(kPeerTelemetryTraceIdLength);
      }

      TransitionToConnectedLocked(false);
      transitioned = true;
      obs = observer_.lock();

      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      resp.set_service_id(config_.local_service_info.service_id);
      resp.set_service_name(config_.local_service_info.service_name);
      resp.set_service_version(config_.local_service_info.service_version);
      resp.set_device_id(config_.local_device_info.device_id);
      resp.set_device_name(config_.local_device_info.device_name);
      resp.set_device_os_type(config_.local_device_info.device_os_type);
    }
  }

  if (reply) {
    reply(0, SerializeMessage(resp));
  }

  if (transitioned) {
    StartClockSyncAfterConnected();
    if (obs != nullptr) {
      if (auto self = weak_from_this().lock()) {
        obs->OnPeerConnected(self);
      }
    }
  }
}

void PeerServiceConnection::HandleDisconnectPeerServiceReq(uint32_t /*cmd_id*/,
                                                           std::span<const std::byte> body,
                                                           RpcReplyFn reply) {
  ps_rpc::DisconnectPeerServiceReq req;
  if (!ParseMessage(body, &req)) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  ps_rpc::DisconnectPeerServiceResp resp;
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_service_id(config_.local_service_info.service_id);
  resp.set_connection_id(ConnectionId());
  if (reply) {
    reply(0, SerializeMessage(resp));
  }

  DisconnectWithReason(common::errors::service::kDisconnectByPeer, false);
}

void PeerServiceConnection::HandleProcessServiceRequest(uint32_t /*cmd_id*/,
                                                        std::span<const std::byte> body,
                                                        RpcReplyFn reply) {
  ps_rpc::EventMessage req;
  if (!ParseMessage(body, &req)) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  std::shared_ptr<IPeerServiceConnectionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    if (auto self = weak_from_this().lock()) {
      obs->OnServiceRequest(self, req, std::move(reply));
      return;
    }
  }
  if (reply) {
    reply(0, {});
  }
}

void PeerServiceConnection::HandleProcessServiceNotify(uint16_t /*cmd_id*/,
                                                       std::span<const std::byte> body) {
  ps_rpc::EventMessage notify;
  if (!ParseMessage(body, &notify)) {
    return;
  }

  std::shared_ptr<IPeerServiceConnectionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    if (auto self = weak_from_this().lock()) {
      obs->OnServiceNotify(self, notify);
    }
  }
}

void PeerServiceConnection::ScheduleWatchdog() {
  if (task_queue_ == nullptr || !task_queue_->IsRunning()) {
    return;
  }
  auto weak_self = weak_from_this();
  auto timer = task_queue_->PostDelayed(
      std::chrono::milliseconds(config_.inactivity_watchdog_interval_ms), [weak_self]() {
        if (auto self = weak_self.lock()) {
          self->RunWatchdogTick();
        }
      });
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ != PeerConnectionState::kStopped && state_ != PeerConnectionState::kIdle) {
    watchdog_timer_ = std::move(timer);
  } else {
    timer.Cancel();
  }
}

void PeerServiceConnection::RunWatchdogTick() {
  bool inactive_timeout = false;
  bool handshake_timeout = false;
  PeerConnectionState state_snapshot = PeerConnectionState::kIdle;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    state_snapshot = state_;
    if (state_ == PeerConnectionState::kStopped || state_ == PeerConnectionState::kIdle) {
      return;
    }
    const int64_t now_ms = base::TimestampMs();
    if ((state_ == PeerConnectionState::kStarted ||
         state_ == PeerConnectionState::kConnecting) &&
        config_.handshake_timeout_ms > 0 &&
        (now_ms - started_ts_ms_) >= config_.handshake_timeout_ms) {
      handshake_timeout = true;
    } else if (state_ == PeerConnectionState::kConnected && !recovering_ &&
               now_ms >= recovery_grace_until_ms_) {
      const int64_t ref_ts = std::max(last_rx_ts_ms_, connected_ts_ms_);
      if (now_ms - ref_ts >= config_.inactivity_timeout_ms) {
        inactive_timeout = true;
      }
    }
  }

  if (handshake_timeout) {
    OPENPICO_LOG_WARN("PeerServiceConnection handshake timeout in state {} (limit={} ms)",
                      ToString(state_snapshot), config_.handshake_timeout_ms);
    DisconnectWithReason(common::errors::service::kTransportInactiveTimeout, false);
    return;
  }
  if (inactive_timeout) {
    OPENPICO_LOG_WARN("PeerServiceConnection transport inactive timeout (connection_id={})",
                      ConnectionId());
    DisconnectWithReason(common::errors::service::kTransportInactiveTimeout, false);
    return;
  }
  ScheduleWatchdog();
}

void PeerServiceConnection::TransitionToConnectedLocked(bool /*notify_clock_sync*/) {
  state_ = PeerConnectionState::kConnected;
  was_connected_ = true;
  const int64_t now_ms = base::TimestampMs();
  connected_ts_ms_ = now_ms;
  last_rx_ts_ms_ = now_ms;
  last_keepalive_ts_ms_ = now_ms;
}

void PeerServiceConnection::UpdateProtocolGenerationLocked() noexcept {
  const HeadsetProtocolGeneration detected = DetectHeadsetProtocolGeneration(
      remote_service_info_.service_version, remote_device_info_.device_name);
  if (detected != HeadsetProtocolGeneration::kAuto) {
    protocol_generation_ = detected;
  } else if (is_compatible_mode_) {
    protocol_generation_ = HeadsetProtocolGeneration::kV10_6;
  } else {
    protocol_generation_ = HeadsetProtocolGeneration::kAuto;
  }
}

void PeerServiceConnection::StartClockSyncAfterConnected() {
  if (config_.auto_start_clock_sync && clock_sync_ != nullptr && !clock_sync_->IsRunning()) {
    (void)clock_sync_->Start();
  }
}

void PeerServiceConnection::DisconnectWithReason(const common::Result& reason,
                                                 bool send_disconnect_rpc) {
  std::shared_ptr<TransportObserverBridge> bridge;
  std::shared_ptr<base::ITransportSession> sess;
  std::shared_ptr<IPeerServiceConnectionObserver> obs;
  bool should_notify = false;
  bool was_running = false;
  std::string conn_id;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PeerConnectionState::kStopped) {
      return;
    }
    was_running = (state_ != PeerConnectionState::kIdle);
    const bool send_rpc = send_disconnect_rpc && (state_ == PeerConnectionState::kConnected);
    conn_id = connection_id_;
    state_ = PeerConnectionState::kStopped;
    keepalive_timer_.Cancel();
    watchdog_timer_.Cancel();
    bridge = std::move(observer_bridge_);
    sess = std::move(session_);
    if (!disconnect_notified_ && was_running) {
      disconnect_notified_ = true;
      should_notify = true;
      obs = observer_.lock();
    }
    send_disconnect_rpc = send_rpc;
  }

  if (send_disconnect_rpc && rpc_ != nullptr && rpc_->IsRunning()) {
    ps_rpc::DisconnectPeerServiceReq req;
    req.set_reason_code(static_cast<int32_t>(reason.code()));
    req.set_service_id(config_.local_service_info.service_id);
    req.set_connection_id(conn_id);
    (void)rpc_->SendRequest(streaming_server_cmd::kDisconnectFromPeerService, req,
                            rpc_timeouts::kDisconnectFromService, nullptr);
  }

  if (bridge != nullptr) {
    bridge->Detach();
  }
  if (clock_sync_ != nullptr) {
    clock_sync_->Stop();
  }
  if (rpc_ != nullptr) {
    UnregisterRpcHandlers();
    rpc_->Stop();
  }
  if (mux_ != nullptr) {
    mux_->SetControlReceiveCallback(nullptr);
    mux_->DetachSession();
  }
  if (sess != nullptr) {
    sess->Close();
  }

  if (should_notify && obs != nullptr) {
    if (auto self = weak_from_this().lock()) {
      obs->OnPeerDisconnected(self, reason);
    }
  }

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

}  // namespace openpico::protocol
