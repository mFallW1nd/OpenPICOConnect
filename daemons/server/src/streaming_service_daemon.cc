#include "openpico/server/streaming_service_daemon.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>
#include <google/protobuf/unknown_field_set.h>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"

namespace openpico::server {

namespace {

constexpr size_t kDefaultDeviceIdLen = 16U;
constexpr size_t kDefaultServiceSuffixLen = 8U;
constexpr size_t kDefaultSessionIdLen = 8U;
constexpr uint32_t kLocalIpcBufBytes = 1U * 1024U * 1024U;
constexpr auto kDisconnectClientTimeout = std::chrono::milliseconds{120};
constexpr auto kDisconnectClientWaitLimit = std::chrono::milliseconds{200};

std::string DetectHostname() {
  char buf[256]{};
  if (::gethostname(buf, sizeof(buf) - 1U) == 0 && buf[0] != '\0') {
    buf[sizeof(buf) - 1U] = '\0';
    return std::string(buf);
  }
  return "openpico-linux";
}

std::vector<std::byte> StringToBytes(const std::string& str) {
  std::vector<std::byte> out(str.size());
  if (!str.empty()) {
    std::memcpy(out.data(), str.data(), str.size());
  }
  return out;
}

void ReplyProto(const protocol::RpcReplyFn& reply, const google::protobuf::MessageLite& msg) {
  if (!reply) {
    return;
  }
  std::string wire;
  if (!msg.SerializeToString(&wire)) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  reply(0, StringToBytes(wire));
}

void ReplyResultEvent(const protocol::RpcReplyFn& reply, const common::Result& res) {
  if (!reply) {
    return;
  }
  ps_rpc::Result proto_res;
  common::cvt::ToProto(res, &proto_res);
  auto ev = protocol::MakeEventMessage(proto_res);
  if (!ev) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  ReplyProto(reply, *ev);
}

std::filesystem::path ResolveLockFilePath() {
  const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR");
  if (xdg_runtime != nullptr && xdg_runtime[0] != '\0') {
    std::filesystem::path dir = std::filesystem::path(xdg_runtime) / "openpicoconnect";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!ec) {
      return dir / "server.lock";
    }
  }
  return std::filesystem::path("/tmp") /
         ("openpico-server-" + std::to_string(::getuid()) + ".lock");
}

std::vector<VideoDisplayRequest> BuildDisplayRequests(
    const google::protobuf::RepeatedPtrField<ps_rpc::pico_connect::DisplayStreamingParam>& params) {
  std::vector<VideoDisplayRequest> displays;
  displays.reserve(static_cast<size_t>(params.size()));
  for (const auto& p : params) {
    VideoDisplayRequest req{};
    req.display_id = p.display_id().empty() ? "display_0" : p.display_id();
    if (p.has_resolution()) {
      if (p.resolution().width() >= 64.0F) {
        req.width = static_cast<uint32_t>(p.resolution().width());
      }
      if (p.resolution().height() >= 64.0F) {
        req.height = static_cast<uint32_t>(p.resolution().height());
      }
    }
    if (p.frame_rate() > 0) {
      req.fps = static_cast<uint32_t>(p.frame_rate());
    }
    if (p.bitrate_kbps() > 0) {
      req.bitrate_kbps = static_cast<uint32_t>(p.bitrate_kbps());
    }
    displays.push_back(std::move(req));
  }
  if (displays.empty()) {
    displays.push_back(VideoDisplayRequest{.display_id = "display_0"});
  }
  return displays;
}

bool TryExtractDynamicCommand(const ps_rpc::EventMessage& event, std::string* out_cmd_name,
                              nlohmann::json* out_json) {
  if (event.event_type() != protocol::switch_types::kEventDynamicCommand) {
    return false;
  }
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  if (!dyn.ParseFromString(event.contents())) {
    return false;
  }
  nlohmann::json parsed = nlohmann::json::parse(dyn.command(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  auto it = parsed.find("command");
  if (it == parsed.end() || !it->is_string()) {
    return false;
  }
  if (out_cmd_name != nullptr) {
    *out_cmd_name = it->get<std::string>();
  }
  if (out_json != nullptr) {
    *out_json = std::move(parsed);
  }
  return true;
}

void MergeJsonObjects(nlohmann::json& dst, const nlohmann::json& patch) {
  if (!patch.is_object()) {
    return;
  }
  if (!dst.is_object()) {
    dst = nlohmann::json::object();
  }
  for (auto it = patch.begin(); it != patch.end(); ++it) {
    if (it.value().is_object() && dst.contains(it.key()) && dst[it.key()].is_object()) {
      MergeJsonObjects(dst[it.key()], it.value());
    } else {
      dst[it.key()] = it.value();
    }
  }
}

std::string MergeConfigJsonString(std::string_view base_json, std::string_view patch_json) {
  nlohmann::json base = nlohmann::json::parse(base_json, nullptr, false);
  if (base.is_discarded() || !base.is_object()) {
    base = nlohmann::json::object();
  }
  const nlohmann::json patch = nlohmann::json::parse(patch_json, nullptr, false);
  if (patch.is_discarded() || !patch.is_object()) {
    return base.empty() ? std::string(patch_json) : base.dump();
  }
  MergeJsonObjects(base, patch);
  return base.dump();
}

class LocalSessionObserverBridge final : public base::ITransportSessionObserver {
 public:
  LocalSessionObserverBridge(std::shared_ptr<base::TaskQueue> queue,
                             std::shared_ptr<protocol::ChannelMultiplexer> mux)
      : queue_(std::move(queue)), mux_(std::move(mux)) {}

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    auto mux = mux_;
    queue_->Post([mux = std::move(mux), channel_id, payload = std::move(payload)]() mutable {
      mux->DispatchIncomingFrame(channel_id, std::move(payload));
    });
  }

  void OnClosed(int32_t error_code, std::string_view reason) override {
    auto mux = mux_;
    std::string reason_copy(reason);
    queue_->Post([mux = std::move(mux), error_code, reason = std::move(reason_copy)]() {
      mux->NotifyTransportClosed(error_code, reason);
    });
  }

 private:
  std::shared_ptr<base::TaskQueue> queue_;
  std::shared_ptr<protocol::ChannelMultiplexer> mux_;
};

}  // namespace

// -----------------------------------------------------------------------------
// Observer Adapters
// -----------------------------------------------------------------------------

class StreamingServiceDaemon::LocalAcceptObserver final : public base::ITransportServerObserver {
 public:
  explicit LocalAcceptObserver(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto st = weak_state_.lock();
    bool should_close = !st;
    if (st) {
      std::lock_guard<std::mutex> lock(st->mutex);
      should_close = st->stopping;
    }
    if (should_close) {
      if (session) {
        session->Close();
      }
      return;
    }
    owner_->HandleAcceptedLocalTransport(std::move(session));
  }

  void OnServerError(int32_t error_code, std::string_view reason) override {
    OPENPICO_LOG_WARN("Local IPC server error {}: {}", error_code, reason);
  }

 private:
  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

class StreamingServiceDaemon::PeerObserverAdapter final
    : public protocol::IPeerServiceManagerObserver {
 public:
  explicit PeerObserverAdapter(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnPeerConnected(
      const std::shared_ptr<protocol::PeerServiceConnection>& connection) override {
    if (!IsAlive()) return;
    owner_->HandlePeerConnected(connection);
  }

  void OnPeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& connection,
                          const common::Result& reason) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnected(connection, reason);
  }

  void OnUsbFaultEventJson(const std::string& json_payload) override {
    if (!IsAlive()) return;
    owner_->HandleUsbFaultJson(json_payload);
  }

  void OnWirelessConnectConfirmRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmRequested(connection_id, request);
  }

  void OnWirelessConnectConfirmCancelled(
      const std::string& connection_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmCancelled(connection_id, request);
  }

  void OnPeerDisconnectRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnectRequested(connection_id, request);
  }

  void OnServiceDiscoveryTrack(const protocol::ServiceDiscoveryTrackEvent& track) override {
    if (!IsAlive()) return;
    owner_->HandleServiceDiscoveryTrack(track);
  }

 private:
  bool IsAlive() const {
    auto st = weak_state_.lock();
    if (!st) {
      return false;
    }
    std::lock_guard<std::mutex> lock(st->mutex);
    return !st->stopping;
  }

  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

// -----------------------------------------------------------------------------
// Config & Lifecycle
// -----------------------------------------------------------------------------

StreamingServiceDaemonConfig StreamingServiceDaemonConfig::FromCliOptions(
    const ServerCliOptions& opts) {
  StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = opts.pipe_path;
  cfg.tcp_ipc_port = opts.tcp_ipc_port;
  cfg.enable_tcp_ipc = (opts.tcp_ipc_port != 0U);
  cfg.tcp_ipc_host = std::string(protocol::ipc_constants::kLocalTcpHost);
  cfg.control_shim_path = opts.control_shim_path;
  const std::string norm_region = NormalizeRegion(opts.region);
  cfg.region = norm_region.empty() ? "CN" : norm_region;

  cfg.peer_config.detector_config.enable_usb_server = opts.enable_usb;
  cfg.peer_config.detector_config.enable_mdns = opts.enable_mdns;
  cfg.peer_config.detector_config.enable_broadcast = opts.enable_broadcast;
  cfg.peer_config.detector_config.enable_manual = opts.enable_manual;

  cfg.remote_config.region = cfg.region;
  cfg.remote_config.opt_in_network_fetch = false;

  cfg.session_config.enable_pipewire = opts.enable_pipewire;
  return cfg;
}

StreamingServiceDaemon::StreamingServiceDaemon(StreamingServiceDaemonConfig config)
    : config_(std::move(config)), state_(std::make_shared<SharedState>()) {
  if (config_.peer_config.local_service_info.service_id.empty()) {
    config_.peer_config.local_service_info.service_id =
        "xre_" + protocol::GenerateRandomId(kDefaultServiceSuffixLen);
  }
  config_.peer_config.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  if (config_.peer_config.local_service_info.service_name.empty()) {
    config_.peer_config.local_service_info.service_name = "ps_server";
  }
  if (config_.peer_config.local_service_info.service_version.empty()) {
    config_.peer_config.local_service_info.service_version =
        std::string(protocol::ipc_constants::kServiceVersion);
  }
  config_.peer_config.detector_config.local_service_id =
      config_.peer_config.local_service_info.service_id;

  if (config_.peer_config.local_device_info.device_id.empty()) {
    config_.peer_config.local_device_info.device_id =
        protocol::GenerateRandomId(kDefaultDeviceIdLen);
  }
  if (config_.peer_config.local_device_info.device_name.empty()) {
    config_.peer_config.local_device_info.device_name = DetectHostname();
  }
  if (config_.peer_config.local_device_info.device_os_type.empty()) {
    config_.peer_config.local_device_info.device_os_type = "Linux";
  }
  if (config_.remote_config.pc_device_id.empty()) {
    config_.remote_config.pc_device_id = config_.peer_config.local_device_info.device_id;
  }

  task_queue_ = std::make_shared<base::TaskQueue>("server-main");
  remote_config_manager_ =
      std::make_shared<protocol::RemoteConfigManager>(config_.remote_config);
  peer_manager_ = std::make_shared<protocol::PeerServiceManager>(
      config_.peer_config, task_queue_, remote_config_manager_.get());
  session_runtime_ =
      std::make_shared<StreamingSessionRuntime>(config_.session_config, task_queue_);
}

StreamingServiceDaemon::~StreamingServiceDaemon() {
  Stop();
}

void StreamingServiceDaemon::AddDiscoveryBackend(
    std::shared_ptr<protocol::IDiscoveryBackend> backend) {
  if (peer_manager_) {
    peer_manager_->AddDiscoveryBackend(std::move(backend));
  }
}

common::Result StreamingServiceDaemon::AcquireInstanceLock() {
  if (!config_.acquire_instance_lock) {
    return common::Result::Ok();
  }
  const std::filesystem::path lock_path = ResolveLockFilePath();
  const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) {
    OPENPICO_LOG_ERROR("Failed to open instance lock '{}': errno={}", lock_path.string(), errno);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    ::close(fd);
    OPENPICO_LOG_ERROR("Another openpico-server instance holds lock '{}' (errno={})",
                       lock_path.string(), err);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  lock_fd_.Reset(fd);
  return common::Result::Ok();
}

void StreamingServiceDaemon::ReleaseInstanceLock() {
  if (lock_fd_.Valid()) {
    (void)::flock(lock_fd_.Get(), LOCK_UN);
    lock_fd_.Reset();
  }
}

common::Result StreamingServiceDaemon::Start() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return common::Result::Ok();
  }

  if (const auto lock_res = AcquireInstanceLock(); !lock_res.ok()) {
    return lock_res;
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = false;
    state_->active_target_conn_id.clear();
  }

  if (!task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  if (const auto rc_res = remote_config_manager_->Initialize(); !rc_res.ok()) {
    OPENPICO_LOG_WARN("RemoteConfigManager init returned {}; continuing offline",
                      rc_res.ToString());
  }
  std::weak_ptr<SharedState> weak_state = state_;
  remote_config_manager_->SetUpdatedCallback([this, weak_state](const std::filesystem::path& path) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    ps_rpc::pico_connect::RemoteConfigChangedEvent ev;
    ev.set_file_path(path.string());
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
  });

  if (const auto rt_res = session_runtime_->Init(); !rt_res.ok()) {
    OPENPICO_LOG_ERROR("StreamingSessionRuntime Init failed: {}", rt_res.ToString());
    StopLocked();
    return rt_res;
  }
  session_runtime_->SetEventStreamNotifyCallback(
      [this, weak_state](const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleEventStreamNotifyFromHmd(event);
      });

  peer_observer_adapter_ = std::make_shared<PeerObserverAdapter>(this, state_);
  peer_manager_->SetObserver(peer_observer_adapter_);
  WireSwitchHandlers();

  local_accept_observer_ = std::make_shared<LocalAcceptObserver>(this, state_);

  if (!config_.pipe_path.empty()) {
    base::TransportServerConfig srv_cfg{};
    srv_cfg.type = base::TransportType::kLocalStream;
    srv_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    srv_cfg.local_addr = base::NetworkEndpoint{.host = config_.pipe_path, .port = 0U};
    srv_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    srv_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    local_stream_server_ = std::make_shared<base::TransportServerLocalStream>(srv_cfg, task_queue_);
    if (!local_stream_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start LocalStream IPC server on '{}'", config_.pipe_path);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->resolved_pipe_path = local_stream_server_->BoundEndpoint().host;
  }

  if (config_.enable_tcp_ipc || config_.tcp_ipc_port != 0U) {
    base::TransportServerConfig tcp_cfg{};
    tcp_cfg.type = base::TransportType::kTcp;
    tcp_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    tcp_cfg.local_addr = base::NetworkEndpoint{
        .host = config_.tcp_ipc_host.empty() ? std::string(protocol::ipc_constants::kLocalTcpHost)
                                             : config_.tcp_ipc_host,
        .port = config_.tcp_ipc_port,
    };
    tcp_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    tcp_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    base::Tcp3TimingConfig timing{};
    timing.recovery_window_ms = 0U;
    tcp_ipc_server_ = std::make_shared<base::TransportServerTcp3>(tcp_cfg, task_queue_, timing);
    if (!tcp_ipc_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start TCP IPC server on {}:{}", tcp_cfg.local_addr.host,
                         tcp_cfg.local_addr.port);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    bound_tcp_ipc_port_.store(tcp_ipc_server_->BoundEndpoint().port, std::memory_order_release);
  }

  if (!config_.control_shim_path.empty()) {
    control_shim_ = std::make_shared<ControlShimServer>(
        config_.control_shim_path, task_queue_, [this, weak_state]() -> std::string {
          auto st = weak_state.lock();
          if (!st) return "{}";
          {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stopping) return "{}";
          }
          return StatusJson();
        });
    if (!control_shim_->Start()) {
      OPENPICO_LOG_WARN("ControlShimServer failed on '{}'; continuing without shim",
                        config_.control_shim_path);
      control_shim_.reset();
    }
  }

  running_.store(true, std::memory_order_release);
  return common::Result::Ok();
}

void StreamingServiceDaemon::Stop() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  StopLocked();
}

void StreamingServiceDaemon::StopLocked() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  bound_tcp_ipc_port_.store(0U, std::memory_order_release);

  struct ClientStopSnapshot {
    std::shared_ptr<LocalClientSession> client;
    bool registered = false;
    std::string client_id;
  };
  std::vector<ClientStopSnapshot> active_clients;
  std::string pipe_to_unlink;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping && !was_running && state_->clients.empty() && !local_stream_server_ &&
        !tcp_ipc_server_ && !control_shim_) {
      ReleaseInstanceLock();
      return;
    }
    state_->stopping = true;
    state_->active_target_conn_id.clear();
    pipe_to_unlink = std::move(state_->resolved_pipe_path);
    state_->resolved_pipe_path.clear();
    active_clients.reserve(state_->clients.size());
    for (auto& [id, cli] : state_->clients) {
      (void)id;
      if (cli) {
        active_clients.push_back(ClientStopSnapshot{
            .client = cli,
            .registered = cli->registered,
            .client_id = cli->client_id,
        });
        cli->registered = false;
      }
    }
    state_->clients.clear();
  }

  // Send graceful DisconnectClient (cmd_id = 0xBB9) to every registered local IPC client.
  std::vector<ClientStopSnapshot> to_notify;
  for (const auto& snap : active_clients) {
    if (snap.client && snap.registered && snap.client->rpc && snap.client->rpc->IsRunning()) {
      to_notify.push_back(snap);
    }
  }
  if (!to_notify.empty() && task_queue_ && !task_queue_->IsCurrentThread()) {
    auto remaining = std::make_shared<std::atomic<size_t>>(to_notify.size());
    auto prom = std::make_shared<std::promise<void>>();
    auto fut = prom->get_future();
    const std::string svc_id = LocalServiceId();
    for (const auto& snap : to_notify) {
      ps_rpc::DisconnectClientReq req;
      req.set_reason("service_shutdown");
      req.set_service_id(svc_id);
      req.set_client_id(snap.client_id);
      snap.client->rpc->SendRequest(
          protocol::streaming_client_cmd::kDisconnectClient, req, kDisconnectClientTimeout,
          [remaining, prom](protocol::RpcError /*err*/, std::span<const std::byte> /*body*/) {
            if (remaining->fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
              prom->set_value();
            }
          });
    }
    (void)fut.wait_for(kDisconnectClientWaitLimit);
  }

  if (control_shim_) {
    control_shim_->Stop();
    control_shim_.reset();
  }
  if (local_stream_server_) {
    local_stream_server_->Stop();
    local_stream_server_.reset();
  }
  if (tcp_ipc_server_) {
    tcp_ipc_server_->Stop();
    tcp_ipc_server_.reset();
  }
  local_accept_observer_.reset();

  for (auto& snap : active_clients) {
    auto& cli = snap.client;
    if (!cli) continue;
    if (snap.registered && !snap.client_id.empty()) {
      if (peer_manager_) {
        peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->PdcSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->NotifyLocalClientDisconnected(snap.client_id);
      }
    }
    if (cli->rpc) {
      cli->rpc->Stop();
    }
    if (cli->mux) {
      cli->mux->SetControlReceiveCallback(nullptr);
      cli->mux->SetClosedCallback(nullptr);
      cli->mux->DetachSession();
    }
    if (cli->transport) {
      cli->transport->SetObserver({});
      cli->transport->Close();
    }
    cli->transport_observer.reset();
  }
  active_clients.clear();

  if (remote_config_manager_) {
    remote_config_manager_->SetUpdatedCallback(nullptr);
  }

  if (session_runtime_) {
    session_runtime_->SetEventStreamNotifyCallback(nullptr);
    session_runtime_->Shutdown();
  }

  if (peer_manager_) {
    peer_manager_->SetObserver({});
    peer_manager_->PicoConnectSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetDynamicCommandHandlers({});
    peer_manager_->PdcSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PdcSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->Stop();
  }
  peer_observer_adapter_.reset();

  if (task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }

  if (!pipe_to_unlink.empty()) {
    (void)::unlink(pipe_to_unlink.c_str());
  }
  ReleaseInstanceLock();
}

// -----------------------------------------------------------------------------
// Diagnostics & Accessors
// -----------------------------------------------------------------------------

std::string StreamingServiceDaemon::ResolvedPipePath() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->resolved_pipe_path;
}

uint16_t StreamingServiceDaemon::BoundTcpIpcPort() const noexcept {
  return bound_tcp_ipc_port_.load(std::memory_order_acquire);
}

uint16_t StreamingServiceDaemon::MajorServicePort() const noexcept {
  return peer_manager_ ? peer_manager_->GetMajorServicePort() : 0U;
}

uint16_t StreamingServiceDaemon::ManualDetectPort() const noexcept {
  return peer_manager_ ? peer_manager_->GetManualDetectPort() : 0U;
}

std::string StreamingServiceDaemon::LocalServiceId() const {
  return peer_manager_ ? peer_manager_->LocalServiceId() : "";
}

size_t StreamingServiceDaemon::ConnectedLocalClientCount() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  size_t count = 0U;
  for (const auto& [id, cli] : state_->clients) {
    (void)id;
    if (cli && cli->registered) {
      ++count;
    }
  }
  return count;
}

std::string StreamingServiceDaemon::StatusJson() const {
  nlohmann::json j;
  j["service_version"] = std::string(protocol::ipc_constants::kServiceVersion);
  j["server_version"] = std::string(kServerVersion);
  j["region"] = config_.region;
  j["service_id"] = LocalServiceId();
  j["pipe_path"] = ResolvedPipePath();
  j["tcp_ipc_port"] = BoundTcpIpcPort();
  j["major_service_port"] = MajorServicePort();
  j["manual_detect_port"] = ManualDetectPort();
  j["running"] = IsRunning();
  j["local_clients"] = ConnectedLocalClientCount();
  j["connected_peers"] = peer_manager_ ? peer_manager_->ConnectedPeers().size() : 0U;
  j["session_active"] = session_runtime_ && session_runtime_->IsActive();
  return j.dump();
}

// -----------------------------------------------------------------------------
// Switch Wiring & Local Client Routing Helpers
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::WireSwitchHandlers() {
  if (!peer_manager_) {
    return;
  }
  auto pico_sw = peer_manager_->PicoConnectSwitch();
  auto pdc_sw = peer_manager_->PdcSwitch();
  std::weak_ptr<SharedState> weak_state = state_;

  pico_sw->SetAutoRoutingEnabled(false);
  pico_sw->SetPeerEventCallback(
      [this, weak_state](const std::string& conn_id, const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleHmdPicoConnectEvent(conn_id, event);
      });
  pico_sw->SetLocalClientEventCallback([this, weak_state](const std::string& client_id,
                                                          protocol::ClientRole role,
                                                          const ps_rpc::EventMessage& event) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleLocalPicoConnectEvent(client_id, role, event);
  });

  protocol::DynamicCommandHandlers dyn_handlers{};
  dyn_handlers.on_qos_sample = [this, weak_state](std::string_view raw_json) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(raw_json);
    }
  };
  dyn_handlers.on_hmd_screen_state = [this, weak_state](bool screen_on,
                                                        std::string_view /*raw_json*/) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->HandleHmdScreenState(screen_on);
    }
  };
  pico_sw->SetDynamicCommandHandlers(std::move(dyn_handlers));

  pdc_sw->SetAutoRoutingEnabled(true);
}

void StreamingServiceDaemon::SendEventToLocalSession(
    const std::shared_ptr<LocalClientSession>& client, std::string_view switch_type,
    const ps_rpc::EventMessage& event) {
  if (!client) {
    return;
  }
  uint8_t remote_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping || !client->registered) {
      return;
    }
    auto it = client->remote_switch_channels.find(std::string(switch_type));
    if (it != client->remote_switch_channels.end()) {
      remote_ch = it->second;
    }
  }
  if (protocol::IsDynamicChannelId(remote_ch) && client->mux) {
    std::string wire;
    if (event.SerializeToString(&wire)) {
      (void)client->mux->SendOnChannel(remote_ch, StringToBytes(wire));
      return;
    }
  }
  if (client->rpc) {
    (void)client->rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, event);
  }
}

void StreamingServiceDaemon::SendEventToPrimaryLocalClient(std::string_view switch_type,
                                                           const ps_rpc::EventMessage& event) {
  const protocol::ClientRole primary_role =
      (switch_type == protocol::switch_types::kPdc) ? protocol::ClientRole::kStreamingControl
                                                    : protocol::ClientRole::kPicoConnectExternal;
  std::shared_ptr<LocalClientSession> target;
  uint64_t best_id = 0U;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& [id, cli] : state_->clients) {
      if (cli && cli->registered && cli->role == primary_role && id >= best_id) {
        best_id = id;
        target = cli;
      }
    }
  }
  if (target) {
    SendEventToLocalSession(target, switch_type, event);
  }
}

void StreamingServiceDaemon::SendProtoToPrimaryLocalClient(std::string_view switch_type,
                                                           const google::protobuf::Message& msg) {
  auto ev = protocol::MakeEventMessage(msg);
  if (!ev) {
    return;
  }
  SendEventToPrimaryLocalClient(switch_type, *ev);
}

// -----------------------------------------------------------------------------
// Local IPC Client Handling
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleAcceptedLocalTransport(
    std::shared_ptr<base::ITransportSession> session) {
  if (!session) {
    return;
  }

  uint64_t internal_id = 0U;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    stopping = state_->stopping;
    if (!stopping) {
      internal_id = state_->next_internal_id++;
    }
  }
  if (stopping) {
    session->Close();
    return;
  }

  // Fully initialize LocalClientSession BEFORE publishing into state_->clients.
  auto client = std::make_shared<LocalClientSession>();
  client->internal_id = internal_id;
  client->transport = session;
  client->mux = std::make_shared<protocol::ChannelMultiplexer>();

  std::weak_ptr<protocol::ChannelMultiplexer> weak_mux = client->mux;
  client->rpc = std::make_shared<protocol::RpcEndpoint>(
      task_queue_->Executor(), [weak_mux](std::vector<std::byte> bytes) {
        auto mux = weak_mux.lock();
        return mux && mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
      });

  std::weak_ptr<protocol::RpcEndpoint> weak_rpc = client->rpc;
  client->mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceiveChannelPayload(ch, payload);
    }
  });

  std::weak_ptr<SharedState> weak_state = state_;
  client->mux->SetClosedCallback(
      [this, weak_state, internal_id](int32_t error_code, std::string_view reason) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientClosed(internal_id, error_code, reason);
      });

  SetupLocalClientRpcHandlers(client);

  const common::ConnectionType conn_type =
      (session->Type() == base::TransportType::kTcp) ? common::ConnectionType::kTcp
                                                     : common::ConnectionType::kUndefined;
  client->mux->AttachSession(session, conn_type);
  client->transport_observer =
      std::make_shared<LocalSessionObserverBridge>(task_queue_, client->mux);
  session->SetObserver(client->transport_observer);
  client->rpc->Start();

  bool published = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->stopping) {
      state_->clients[internal_id] = client;
      published = true;
    }
  }
  if (!published) {
    client->rpc->Stop();
    client->mux->SetControlReceiveCallback(nullptr);
    client->mux->SetClosedCallback(nullptr);
    client->mux->DetachSession();
    session->SetObserver({});
    session->Close();
    client->transport_observer.reset();
    return;
  }

  if (!session->Start()) {
    OPENPICO_LOG_WARN("Failed to start accepted local client session {}", internal_id);
    HandleLocalClientClosed(internal_id, -1, "start_failed");
    return;
  }
}

void StreamingServiceDaemon::SetupLocalClientRpcHandlers(
    const std::shared_ptr<LocalClientSession>& client) {
  std::weak_ptr<SharedState> weak_state = state_;
  std::weak_ptr<LocalClientSession> weak_client = client;

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kConnectToService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientConnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kDisconnectFromService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientDisconnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kProcessServiceRequest,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientServiceRequest(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleCreateSession,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalCreateSession(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalUpdateSessionState(cli, body, std::move(reply));
      });
}

void StreamingServiceDaemon::HandleLocalClientConnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::ConnectToServiceReq req;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ps_rpc::ConnectToServiceResp resp;
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const auto role = protocol::ParseClientRole(req.client_description());
  ps_rpc::ConnectToServiceResp resp;
  resp.set_service_id(LocalServiceId());
  resp.set_service_version(std::string(protocol::ipc_constants::kServiceVersion));

  if (!role.has_value()) {
    OPENPICO_LOG_WARN("Rejected local IPC client with unknown role '{}'", req.client_description());
    common::cvt::ToProto(common::errors::service::kInvalidClientType.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  std::string cid = req.client_id().empty() ? protocol::GenerateRandomId(8U) : req.client_id();
  bool duplicate_client = false;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      stopping = true;
    } else {
      for (const auto& [id, existing] : state_->clients) {
        if (id != client->internal_id && existing && existing->registered &&
            existing->client_id == cid) {
          duplicate_client = true;
          break;
        }
      }
      if (!duplicate_client) {
        client->client_id = cid;
        client->client_name = req.client_name().empty() ? cid : req.client_name();
        client->client_version = req.client_version();
        client->role = *role;
        client->registered = true;
      }
    }
  }
  if (stopping) {
    common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }
  if (duplicate_client) {
    common::cvt::ToProto(common::errors::service::kClientExisted.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  if (peer_manager_) {
    const bool was_running = peer_manager_->IsRunning();
    const bool started_ok = peer_manager_->NotifyLocalClientConnected(cid);
    if (!started_ok || !peer_manager_->IsRunning()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      OPENPICO_LOG_ERROR("PeerServiceManager failed to start for client {}", cid);
      common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                           resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
    if (!was_running) {
      WireSwitchHandlers();
    }

    const std::string_view sw_type = protocol::SwitchTypeForRole(*role);
    auto sw = (sw_type == protocol::switch_types::kPdc) ? peer_manager_->PdcSwitch()
                                                        : peer_manager_->PicoConnectSwitch();
    const auto reg_res = sw->RegisterLocalClient(protocol::SwitchLocalClient{
        .client_id = cid,
        .role = *role,
        .rpc = client->rpc,
    });
    if (!reg_res.ok()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      common::cvt::ToProto(reg_res, resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
  }

  resp.set_client_id(cid);
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  ReplyProto(reply, resp);

  OPENPICO_LOG_INFO("Local IPC client connected: id={} role={}", cid, protocol::ToString(*role));

  if (*role == protocol::ClientRole::kPicoConnectExternal) {
    const uint16_t manual_port = ManualDetectPort();
    if (manual_port != 0U) {
      ps_rpc::pico_connect::ManualDetectInfoEvent info;
      info.set_host(std::string(protocol::ipc_constants::kLocalTcpHost));
      info.set_port(manual_port);
      if (auto ev = protocol::MakeEventMessage(info)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
    if (remote_config_manager_ && !remote_config_manager_->CacheFilePath().empty() &&
        std::filesystem::exists(remote_config_manager_->CacheFilePath())) {
      ps_rpc::pico_connect::RemoteConfigChangedEvent rc_ev;
      rc_ev.set_file_path(remote_config_manager_->CacheFilePath().string());
      if (auto ev = protocol::MakeEventMessage(rc_ev)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
  }
}

void StreamingServiceDaemon::HandleLocalClientDisconnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::DisconnectFromServiceReq req;
  if (body.size() <= static_cast<size_t>(std::numeric_limits<int>::max())) {
    (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));
  }

  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool another_primary_exists = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    cid = client->client_id;
    role = client->role;
    client->registered = false;
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
    }
  }

  ps_rpc::DisconnectFromServiceResp resp;
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_client_id(cid.empty() ? req.client_id() : cid);
  ReplyProto(reply, resp);

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
    }
  }
  if (peer_manager_ && !cid.empty()) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

void StreamingServiceDaemon::HandleLocalClientSwitchPayload(uint64_t internal_id,
                                                            std::string_view switch_type,
                                                            uint8_t channel_id,
                                                            std::vector<std::byte> payload) {
  std::string client_id;
  std::optional<protocol::ClientRole> role;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) return;
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end() || !it->second || !it->second->registered) {
      return;
    }
    auto ch_it = it->second->local_switch_channels.find(std::string(switch_type));
    if (ch_it == it->second->local_switch_channels.end() || ch_it->second != channel_id) {
      return;
    }
    client_id = it->second->client_id;
    role = it->second->role;
  }

  if (payload.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return;
  }
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(payload.data(), static_cast<int>(payload.size())) ||
      !protocol::IsUnqualifiedEventTypeName(event.event_type())) {
    return;
  }

  if (switch_type == protocol::switch_types::kPicoConnect && role.has_value()) {
    HandleLocalPicoConnectEvent(client_id, *role, event);
  } else if (switch_type == protocol::switch_types::kPdc && peer_manager_) {
    const std::string active_peer = peer_manager_->PdcSwitch()->ActivePeerId();
    if (!active_peer.empty()) {
      (void)peer_manager_->PdcSwitch()->SendEventToPeer(active_peer, event);
    }
  }
}

void StreamingServiceDaemon::HandleLocalClientServiceRequest(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::EventMessage req_event;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req_event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ReplyResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventAllocateSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    const std::string sw_type = parsed->switch_type();
    if (sw_type != protocol::switch_types::kPicoConnect &&
        sw_type != protocol::switch_types::kPdc) {
      ReplyResultEvent(reply, common::errors::service::kInvalidSwitchType.ToResult());
      return;
    }
    const int32_t remote_ch = parsed->channel_id();
    if (remote_ch < static_cast<int32_t>(protocol::kMinDynamicChannel) ||
        remote_ch > static_cast<int32_t>(protocol::kMaxDynamicChannel)) {
      ReplyResultEvent(reply, common::errors::service::kInvalidChannelId.ToResult());
      return;
    }

    uint8_t local_ch = protocol::kInvalidChannelId;
    bool need_send_alloc = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels[sw_type] = static_cast<uint8_t>(remote_ch);
      auto it = client->local_switch_channels.find(sw_type);
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
      }
    }

    if (!protocol::IsDynamicChannelId(local_ch) && client->mux) {
      std::weak_ptr<SharedState> weak_state = state_;
      const uint64_t internal_id = client->internal_id;
      auto alloc = client->mux->AllocateChannel(
          [this, weak_state, internal_id, sw_type](uint8_t ch, std::vector<std::byte> payload) {
            auto st = weak_state.lock();
            if (!st) return;
            HandleLocalClientSwitchPayload(internal_id, sw_type, ch, std::move(payload));
          });
      if (!alloc) {
        ReplyResultEvent(reply, alloc.error());
        return;
      }
      const uint8_t allocated_ch = *alloc;
      bool release_allocated = false;
      bool aborted_stopping = false;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stopping || !client->registered) {
          release_allocated = true;
          aborted_stopping = true;
        } else if (auto it = client->local_switch_channels.find(sw_type);
                   it != client->local_switch_channels.end()) {
          local_ch = it->second;
          release_allocated = true;
        } else {
          client->local_switch_channels[sw_type] = allocated_ch;
          local_ch = allocated_ch;
          need_send_alloc = true;
        }
      }
      if (release_allocated) {
        (void)client->mux->ReleaseChannel(allocated_ch);
      }
      if (aborted_stopping) {
        ReplyResultEvent(reply, common::errors::service::kServiceManagerError.ToResult());
        return;
      }
    }

    ReplyResultEvent(reply, common::Result::Ok());

    if (need_send_alloc && client->rpc) {
      ps_rpc::AllocateSwitchChannelEvent back_alloc;
      back_alloc.set_switch_type(sw_type);
      back_alloc.set_channel_id(static_cast<int32_t>(local_ch));
      if (auto ev = protocol::MakeEventMessage(back_alloc)) {
        client->rpc->SendRequest(
            protocol::streaming_server_cmd::kProcessServiceRequest, *ev,
            protocol::rpc_timeouts::kProcessServiceRequest,
            [](protocol::RpcError /*err*/, std::span<const std::byte> /*resp*/) {});
      }
    }
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventReleaseSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::ReleaseSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    uint8_t local_ch = protocol::kInvalidChannelId;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels.erase(parsed->switch_type());
      auto it = client->local_switch_channels.find(parsed->switch_type());
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
        client->local_switch_channels.erase(it);
      }
    }
    if (protocol::IsDynamicChannelId(local_ch) && client->mux) {
      (void)client->mux->ReleaseChannel(local_ch);
    }
    ReplyResultEvent(reply, common::Result::Ok());
    return;
  }

  ReplyResultEvent(reply, common::errors::service::kNotSupported.ToResult());
}

void StreamingServiceDaemon::HandleLocalCreateSession(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::CreateSessionReq req;
  ps_rpc::CreateSessionResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size())) ||
      (!body.empty() && (!req.has_session_param() ||
                         !req.GetReflection()->GetUnknownFields(req).empty()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  common::SessionParam param = common::cvt::FromProto(req.session_param());
  if (param.session_id.empty()) {
    param.session_id = protocol::GenerateRandomId(kDefaultSessionIdLen);
  }
  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      client->managed_sessions[param.session_id] = param;
    }
  }
  if (status.ok()) {
    resp.set_session_id(param.session_id);
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalUpdateSessionState(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::UpdateSessionStateReq req;
  ps_rpc::UpdateSessionStateResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const common::SessionStateType st = common::cvt::FromProto(req.session_state());
  common::SessionParam param = common::cvt::FromProto(req.session_param());
  resp.set_session_id(param.session_id);

  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      auto it = client->managed_sessions.find(param.session_id);
      if (it == client->managed_sessions.end()) {
        status = common::errors::service::kInvalidStreamingSession.ToResult();
      } else if (st == common::SessionStateType::kFinished ||
                 st == common::SessionStateType::kError) {
        client->managed_sessions.erase(it);
      } else {
        it->second = std::move(param);
      }
    }
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalClientClosed(uint64_t internal_id, int32_t error_code,
                                                     std::string_view reason) {
  std::shared_ptr<LocalClientSession> removed;
  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool was_registered = false;
  bool another_primary_exists = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end()) {
      return;
    }
    removed = std::move(it->second);
    state_->clients.erase(it);
    if (removed) {
      cid = removed->client_id;
      role = removed->role;
      was_registered = removed->registered;
      removed->registered = false;
    }
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
    }
  }

  OPENPICO_LOG_INFO("Local IPC client {} closed (err={}, reason='{}')",
                    cid.empty() ? std::to_string(internal_id) : cid, error_code, reason);

  if (removed) {
    if (removed->rpc) {
      removed->rpc->Stop();
    }
    if (removed->mux) {
      removed->mux->SetControlReceiveCallback(nullptr);
      removed->mux->SetClosedCallback(nullptr);
      removed->mux->DetachSession();
    }
    if (removed->transport) {
      removed->transport->SetObserver({});
      removed->transport->Close();
    }
    removed->transport_observer.reset();
  }

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
    }
  }
  if (was_registered && !cid.empty() && peer_manager_) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

// -----------------------------------------------------------------------------
// HMD <-> Daemon <-> Local App PICOConnect Event Dispatch
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleHmdPicoConnectEvent(const std::string& connection_id,
                                                       const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  // 1. Pairing & lifecycle events delegated to PeerServiceManager.
  if (type == "ApplyConnectPermissionRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionRequest>(event);
    if (parsed.has_value()) {
      const auto resp = peer_manager_->HandleApplyConnectPermissionRequest(connection_id, *parsed);
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    }
    return;
  }
  if (type == "ConnectToExternalDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceRequest>(event);
    if (parsed.has_value()) {
      const common::Result res =
          peer_manager_->HandleConnectToExternalDeviceRequest(connection_id, *parsed);
      if (!res.ok()) {
        ps_rpc::pico_connect::ConnectToExternalDeviceResponse err_resp;
        common::cvt::ToProto(res, err_resp.mutable_result());
        err_resp.set_state_type(peer_manager_->ConnectState());
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, err_resp);
      }
    }
    return;
  }
  if (type == "CancelWifiConnectConfirmRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::CancelWifiConnectConfirmRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandleCancelWifiConnectConfirmRequest(connection_id, *parsed);
    }
    return;
  }
  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandlePeerDisconnectRequest(connection_id, *parsed);
    }
    return;
  }

  // 2. Streaming session parameter response from HMD.
  if (type == "SetStreamingSessionParamResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::SetStreamingSessionParamResponse>(event);
    if (parsed.has_value()) {
      const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                      : common::Result::Ok();
      if (res.ok() && parsed->has_session_param() && session_runtime_) {
        const common::SessionParam remote_param = common::cvt::FromProto(parsed->session_param());
        const auto apply_res = session_runtime_->ApplyRemoteSessionParam(remote_param);
        if (apply_res.ok()) {
          peer_manager_->SetConnectionStreaming(connection_id, true);
        } else {
          OPENPICO_LOG_WARN("ApplyRemoteSessionParam failed: {}", apply_res.ToString());
        }
      }
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  // 3. HMD requests stopping desktop streaming.
  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    if (parsed.has_value()) {
      if (session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id) {
        session_runtime_->Reset();
      }
      peer_manager_->SetConnectionStreaming(connection_id, false);
      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "ChangeAudioPauseStateEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeAudioPauseStateEvent>(event);
    if (parsed.has_value() && session_runtime_) {
      session_runtime_->HandleHmdScreenState(!parsed->pause_flag());
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  // 4. Forward all other HMD events (StartDisplayStreamingRequest, InputDeviceEvent,
  //    ClipboardUpdateEvent, MotionEvent, XRShellInputButtonEvent, etc.) to local app.
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

void StreamingServiceDaemon::HandleLocalPicoConnectEvent(const std::string& /*client_id*/,
                                                         protocol::ClientRole /*role*/,
                                                         const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  if (type == "InitializePICOConnectInfoEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::InitializePICOConnectInfoEvent>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->InitializeConnectClient(parsed->app_info(),
                                                   parsed->config_json_string());
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json = parsed->config_json_string();
      }
      if (session_runtime_ && !parsed->config_json_string().empty()) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->config_json_string());
      }
    }
    return;
  }

  if (type == "ChangeConfigEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeConfigEvent>(event);
    if (parsed.has_value()) {
      std::string merged_json;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json =
            MergeConfigJsonString(state_->cached_connect_config_json, parsed->contents());
        merged_json = state_->cached_connect_config_json;
      }
      (void)peer_manager_->UpdateConnectConfig(merged_json);
      if (session_runtime_) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->contents());
      }
      const std::string active_peer = peer_manager_->ActiveTargetConnectionId();
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
    }
    return;
  }

  if (type == "ConnectToExternalDeviceResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>(event);
    if (parsed.has_value()) {
      const std::string target_id = peer_manager_->ActiveTargetConnectionId();
      if (!target_id.empty()) {
        const common::Result decision = parsed->has_result()
                                            ? common::cvt::FromProto(parsed->result())
                                            : common::Result::Ok();
        const auto resp = peer_manager_->RespondConnectToExternalDevice(target_id, decision,
                                                                        parsed->state_type());
        {
          std::lock_guard<std::mutex> lock(state_->mutex);
          if (resp.state_type() == ps_rpc::pico_connect::kPICOConnectStateConnected) {
            state_->active_target_conn_id = target_id;
          } else if (state_->active_target_conn_id == target_id) {
            state_->active_target_conn_id.clear();
          }
        }
        // Mirror updated device state to local PICOConnectExternal so on_peer_connected fires.
        ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
        *state_ev.mutable_hmd_device_info() = resp.hmd_device_info();
        *state_ev.mutable_external_device_info() = resp.external_device_info();
        state_ev.set_connection_type(resp.connection_type());
        state_ev.set_state_type(resp.state_type());
        state_ev.set_config_json_string(resp.config_json_str());
        SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
      }
    }
    return;
  }

  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->active_target_conn_id.clear();
      }
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      const common::Result reason =
          parsed->has_reason() ? common::cvt::FromProto(parsed->reason())
                               : common::errors::service::kDisconnectByPeer.ToResult();
      (void)peer_manager_->DisconnectActivePeerByLocalUser(reason);

      ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
      *state_ev.mutable_hmd_device_info() = parsed->hmd_device_info();
      *state_ev.mutable_external_device_info() = parsed->external_device_info();
      state_ev.set_connection_type(parsed->connection_type());
      state_ev.set_state_type(ps_rpc::pico_connect::kPICOConnectStateIdle);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
    }
    return;
  }

  if (type == "StartDisplayStreamingRequest" || type == "StartDisplayStreamingResponse") {
    std::string req_id;
    std::vector<VideoDisplayRequest> displays;
    bool start_allowed = true;
    if (type == "StartDisplayStreamingRequest") {
      auto parsed =
          protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(event);
      if (!parsed.has_value()) return;
      req_id = parsed->request_id();
      displays = BuildDisplayRequests(parsed->streaming_params());
    } else {
      auto parsed =
          protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingResponse>(event);
      if (!parsed.has_value()) return;
      req_id = parsed->request_id();
      const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                      : common::Result::Ok();
      start_allowed = res.ok();
      displays = BuildDisplayRequests(parsed->streaming_params());
    }

    const std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);
    if (!active_peer.empty()) {
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }

    if (start_allowed && conn && session_runtime_) {
      SessionStartOptions start_opts{};
      start_opts.description = "desktop";
      start_opts.displays = std::move(displays);
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        start_opts.config_json = state_->cached_connect_config_json;
        state_->pending_start_request_id = req_id;
      }
      auto local_param = session_runtime_->StartSession(conn, start_opts);
      if (local_param.has_value()) {
        ps_rpc::pico_connect::SetStreamingSessionParamRequest set_req;
        set_req.set_request_id(req_id.empty() ? protocol::GenerateRandomId(8U) : req_id);
        set_req.set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
        common::cvt::ToProto(*local_param, set_req.mutable_session_param());
        set_req.set_config_json(start_opts.config_json);
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
      } else {
        OPENPICO_LOG_ERROR("StartSession failed: {}", local_param.error().ToString());
      }
    }
    return;
  }

  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    const std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (!active_peer.empty()) {
      peer_manager_->SetConnectionStreaming(active_peer, false);
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }
    if (parsed.has_value()) {
      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, resp);
    }
    return;
  }

  if (type == "RemoteConfigUserIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigUserIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateUserId(parsed->user_id());
    }
    return;
  }
  if (type == "RemoteConfigDeviceIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigDeviceIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateHmdDeviceId(parsed->device_id());
    }
    return;
  }
  if (type == "RemoteConfigPublishVersionUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigPublishVersionUpdateRequest>(
            event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdatePublishVersion(parsed->publish_version());
    }
    return;
  }
  if (type == "RemoteConfigUpdateRequest") {
    if (remote_config_manager_) {
      (void)remote_config_manager_->FetchRemoteConfig(false, base::TimestampMs());
    }
    return;
  }

  if (type == "SubmitVideoFramesEvent") {
    // Local-only video frame ingress (never forwarded verbatim over the HMD Switch channel).
    return;
  }

  if (type == "ControllerVibrationEvent" && session_runtime_ && session_runtime_->IsActive()) {
    (void)session_runtime_->SendEventStreamNotify(event);
    return;
  }

  // Forward all other events (InputDeviceEvent, ClipboardUpdateEvent, MouseCursorStyleEvent,
  // PCHRequestEvent, PCHActiveEvent, UnConnectJsonCommandEvent, etc.) to active HMD peer.
  std::string target_peer = peer_manager_->ActiveTargetConnectionId();
  if (target_peer.empty()) {
    target_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
  }
  if (!target_peer.empty()) {
    (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(target_peer, event);
  }
}

void StreamingServiceDaemon::HandleEventStreamNotifyFromHmd(const ps_rpc::EventMessage& event) {
  std::string cmd_name;
  nlohmann::json dyn_json;
  if (TryExtractDynamicCommand(event, &cmd_name, &dyn_json)) {
    if (cmd_name == protocol::dynamic_commands::kStreamingQosSample && session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(dyn_json.dump());
      return;
    }
    if (cmd_name == protocol::dynamic_commands::kHmdScreenState && session_runtime_) {
      bool screen_on = false;
      if (auto it = dyn_json.find("screen_on"); it != dyn_json.end() && it->is_boolean()) {
        screen_on = it->get<bool>();
      }
      session_runtime_->HandleHmdScreenState(screen_on);
      return;
    }
  }
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

// -----------------------------------------------------------------------------
// PeerServiceManager Observer Callbacks
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandlePeerConnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn) {
  if (!conn) {
    return;
  }
  OPENPICO_LOG_INFO("Peer connected: conn_id={} service_id={} type={}", conn->ConnectionId(),
                    conn->RemoteServiceInfo().service_id,
                    static_cast<int>(conn->ConnectionType()));
}

void StreamingServiceDaemon::HandlePeerDisconnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn, const common::Result& reason) {
  if (!conn) {
    return;
  }
  const std::string conn_id = conn->ConnectionId();
  OPENPICO_LOG_INFO("Peer disconnected: conn_id={} reason={}", conn_id, reason.ToString());

  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == conn_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == conn_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    session_runtime_->Reset();
  }
  if (!was_target_peer && !was_streaming_peer) {
    return;
  }

  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest notify;
  common::cvt::ToProto(conn->RemoteDeviceInfo(), notify.mutable_hmd_device_info());
  common::cvt::ToProto(config_.peer_config.local_device_info,
                       notify.mutable_external_device_info());
  notify.set_connection_type(common::cvt::ToProto(conn->ConnectionType()));
  common::cvt::ToProto(reason, notify.mutable_reason());
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, notify);
}

void StreamingServiceDaemon::HandleWirelessConfirmRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->active_target_conn_id = connection_id;
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandleWirelessConfirmCancelled(
    const std::string& connection_id,
    const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      state_->active_target_conn_id.clear();
    }
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandlePeerDisconnectRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req) {
  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    session_runtime_->Reset();
  }
  if (was_target_peer || was_streaming_peer) {
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
  }
}

void StreamingServiceDaemon::HandleServiceDiscoveryTrack(
    const protocol::ServiceDiscoveryTrackEvent& track) {
  ps_rpc::pico_connect::ServiceDiscoveryTrack proto;
  proto.set_method(track.method);
  proto.set_local_service_id(track.local_service_id);
  proto.set_remote_service_id(track.remote_service_id);
  proto.set_remote_ip(track.remote_ip);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, proto);
}

void StreamingServiceDaemon::HandleUsbFaultJson(const std::string& json_payload) {
  ps_rpc::pico_connect::UsbFaultEvent ev;
  ev.set_payload(json_payload);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
}

}  // namespace openpico::server
