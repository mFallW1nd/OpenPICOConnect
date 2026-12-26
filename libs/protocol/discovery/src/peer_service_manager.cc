#include "openpico/protocol/peer_service_manager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/discovery.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"

namespace openpico::protocol {
namespace {

[[nodiscard]] std::string FormatEndpoint(const base::NetworkEndpoint& ep) {
  if (ep.host.empty()) {
    return {};
  }
  if (ep.port == 0U) {
    return ep.host;
  }
  return ep.host + ":" + std::to_string(ep.port);
}

}  // namespace

class PeerServiceManager::DetectorObserverAdapter : public IServiceDetectorObserver {
 public:
  explicit DetectorObserverAdapter(std::weak_ptr<PeerServiceManager> owner)
      : owner_(std::move(owner)) {}

  void OnTransportSessionEstablished(std::shared_ptr<base::ITransportSession> session,
                                     bool outbound,
                                     std::string_view remote_service_id) override {
    if (auto self = owner_.lock()) {
      self->HandleDetectorSession(std::move(session), outbound, remote_service_id);
    }
  }

  void OnServiceDiscoveryTrack(const ServiceDiscoveryTrackEvent& track) override {
    if (auto self = owner_.lock()) {
      self->HandleDetectorTrack(track);
    }
  }

 private:
  std::weak_ptr<PeerServiceManager> owner_;
};

class PeerServiceManager::ConnectionObserverAdapter : public IPeerServiceConnectionObserver {
 public:
  explicit ConnectionObserverAdapter(std::weak_ptr<PeerServiceManager> owner)
      : owner_(std::move(owner)) {}

  void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& connection) override {
    if (auto self = owner_.lock()) {
      self->HandlePeerConnectedInternal(connection);
    }
  }

  void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& connection,
                          const common::Result& reason) override {
    if (auto self = owner_.lock()) {
      self->HandlePeerDisconnectedInternal(connection, reason);
    }
  }

  void OnServiceRequest(const std::shared_ptr<PeerServiceConnection>& connection,
                        const ps_rpc::EventMessage& request, RpcReplyFn reply) override {
    if (auto self = owner_.lock()) {
      self->HandlePeerServiceRequestInternal(connection, request, std::move(reply));
      return;
    }
    if (reply) {
      reply(0, {});
    }
  }

 private:
  std::weak_ptr<PeerServiceManager> owner_;
};

PeerServiceManager::PeerServiceManager(PeerServiceManagerConfig config,
                                       std::shared_ptr<base::TaskQueue> task_queue,
                                       RemoteConfigManager* remote_config_manager)
    : config_(std::move(config)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("peer-mgr-io")),
      remote_config_manager_(remote_config_manager),
      pico_connect_switch_(
          std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPicoConnect))),
      pdc_switch_(std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPdc))) {
  if (config_.local_service_info.service_id.empty()) {
    if (!config_.detector_config.local_service_id.empty()) {
      config_.local_service_info.service_id = config_.detector_config.local_service_id;
    } else {
      config_.local_service_info.service_id =
          GenerateServiceId(config_.local_service_info.service_type);
    }
  }
  config_.detector_config.local_service_id = config_.local_service_info.service_id;

  if (config_.local_service_info.service_version.empty() &&
      config_.local_service_info.service_type == common::StreamingServiceType::kMrExternal) {
    config_.local_service_info.service_version = std::string(ipc_constants::kServiceVersion);
  }
}

PeerServiceManager::~PeerServiceManager() {
  Stop();
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

void PeerServiceManager::SetObserver(std::weak_ptr<IPeerServiceManagerObserver> observer) {
  std::lock_guard<std::mutex> lock(mutex_);
  observer_ = std::move(observer);
}

void PeerServiceManager::AddDiscoveryBackend(std::shared_ptr<IDiscoveryBackend> backend) {
  if (!backend) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  extra_backends_.push_back(std::move(backend));
}

bool PeerServiceManager::Start() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  return StartLocked();
}

void PeerServiceManager::Stop() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  StopLocked();
}

bool PeerServiceManager::StartLocked() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  auto weak_self = weak_from_this();
  pico_connect_switch_->SetPeerEventCallback(
      [weak_self](const std::string& conn_id, const ps_rpc::EventMessage& event) {
        if (auto self = weak_self.lock()) {
          self->HandlePicoConnectSwitchPeerEvent(conn_id, event);
        }
      });
  pico_connect_switch_->SetPeerPreparedCallback(
      [weak_self](const SwitchPeerChannelState& state) {
        if (auto self = weak_self.lock()) {
          self->HandlePicoConnectPeerPrepared(state);
        }
      });

  std::shared_ptr<ServiceDetector> det;
  std::shared_ptr<DetectorObserverAdapter> det_obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    detector_observer_ = std::make_shared<DetectorObserverAdapter>(weak_from_this());
    connection_observer_ = std::make_shared<ConnectionObserverAdapter>(weak_from_this());
    det_obs = detector_observer_;
    det = std::make_shared<ServiceDetector>(config_.detector_config, task_queue_);
    for (const auto& backend : extra_backends_) {
      det->AddBackend(backend);
    }
    detector_ = det;
  }

  if (!det->Start(det_obs)) {
    OPENPICO_LOG_ERROR("PeerServiceManager failed to start ServiceDetector");
    StopLocked();
    return false;
  }
  return true;
}

void PeerServiceManager::StopLocked() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  std::shared_ptr<ServiceDetector> det;
  std::vector<std::shared_ptr<PeerServiceConnection>> to_stop;
  std::vector<std::string> switch_peer_ids;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    det = std::move(detector_);
    detector_observer_.reset();
    connection_observer_.reset();

    for (auto& rec : pending_connections_) {
      if (rec.connection) {
        to_stop.push_back(std::move(rec.connection));
      }
    }
    pending_connections_.clear();

    for (auto& [conn_id, rec] : active_connections_) {
      rec.pico_switch_alloc_retry_timer.Cancel();
      rec.pdc_switch_alloc_retry_timer.Cancel();
      switch_peer_ids.push_back(conn_id);
      if (rec.connection) {
        to_stop.push_back(std::move(rec.connection));
      }
    }
    active_connections_.clear();

    for (auto& [dev_id, grace] : pending_usb_grace_) {
      (void)dev_id;
      grace.timeout_timer.Cancel();
      grace.record.pico_switch_alloc_retry_timer.Cancel();
      grace.record.pdc_switch_alloc_retry_timer.Cancel();
      switch_peer_ids.push_back(grace.connection_id);
      if (grace.record.connection) {
        to_stop.push_back(std::move(grace.record.connection));
      }
    }
    pending_usb_grace_.clear();

    for (auto& [dev_id, budget] : usb_budgets_) {
      (void)dev_id;
      budget.stability_timer.Cancel();
    }
    usb_budgets_.clear();

    target_connection_id_.clear();
    target_connection_type_ = common::ConnectionType::kUndefined;
    target_hmd_device_info_.Clear();
    target_app_info_.Clear();
    connect_client_inited_ = false;
    connect_state_ = ps_rpc::pico_connect::kPICOConnectStateUndef;
    local_app_info_.Clear();
    config_json_string_ = "{}";
    connect_config_ = ConnectConfigFields{};
  }

  pico_connect_switch_->SetPeerEventCallback(nullptr);
  pico_connect_switch_->SetPeerPreparedCallback(nullptr);
  {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    for (const auto& peer_id : switch_peer_ids) {
      pico_connect_switch_->RemovePeerConnection(peer_id);
      pdc_switch_->RemovePeerConnection(peer_id);
    }
  }

  for (auto& conn : to_stop) {
    conn->Stop(common::errors::service::kDisconnectByPeer);
  }
  to_stop.clear();
  if (det != nullptr) {
    det->Stop();
  }

  // Drain any in-flight USB grace rebind handoff so no live TransportSessionUsb2 remains open
  // after Stop() returns.
  {
    std::lock_guard<std::mutex> rec_lock(usb_recovery_mutex_);
  }

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool PeerServiceManager::IsRunning() const noexcept {
  return running_.load(std::memory_order_acquire);
}

bool PeerServiceManager::NotifyLocalClientConnected(std::string_view client_id) {
  if (client_id.empty()) {
    return false;
  }
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  bool inserted = false;
  bool should_start = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool was_empty = local_client_ids_.empty();
    inserted = local_client_ids_.insert(std::string(client_id)).second;
    should_start = was_empty && !running_.load(std::memory_order_acquire);
  }
  if (should_start) {
    if (!StartLocked()) {
      if (inserted) {
        std::lock_guard<std::mutex> lock(mutex_);
        local_client_ids_.erase(std::string(client_id));
      }
      return false;
    }
  }
  return true;
}

void PeerServiceManager::NotifyLocalClientDisconnected(std::string_view client_id) {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  bool should_stop = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_client_ids_.erase(std::string(client_id));
    should_stop = local_client_ids_.empty() && running_.load(std::memory_order_acquire);
  }
  if (should_stop) {
    StopLocked();
  }
}

size_t PeerServiceManager::LocalClientCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return local_client_ids_.size();
}

std::shared_ptr<PeerServiceConnection> PeerServiceManager::AttachTransportSession(
    std::shared_ptr<base::ITransportSession> session, bool outbound,
    std::string_view remote_service_id) {
  if (!session || !running_.load(std::memory_order_acquire)) {
    return nullptr;
  }

  PeerServiceConnectionConfig conn_cfg{};
  conn_cfg.local_device_info = config_.local_device_info;
  conn_cfg.local_service_info = config_.local_service_info;
  conn_cfg.keepalive_interval_ms = config_.keepalive_interval_ms;
  conn_cfg.keepalive_rpc_timeout_ms = config_.keepalive_rpc_timeout_ms;
  conn_cfg.inactivity_watchdog_interval_ms = config_.inactivity_watchdog_interval_ms;
  conn_cfg.inactivity_timeout_ms = config_.inactivity_timeout_ms;
  conn_cfg.handshake_timeout_ms = config_.handshake_timeout_ms;
  conn_cfg.connect_rpc_timeout_ms = config_.connect_rpc_timeout_ms;
  conn_cfg.clock_sync_initial_delay_ms = config_.clock_sync_initial_delay_ms;
  conn_cfg.clock_sync_interval_ms = config_.clock_sync_interval_ms;
  conn_cfg.clock_sync_rpc_timeout_ms = config_.clock_sync_rpc_timeout_ms;
  conn_cfg.auto_start_clock_sync = config_.auto_start_clock_sync;

  auto weak_self = weak_from_this();
  conn_cfg.resolve_usb_grace_identity =
      [weak_self](std::string_view device_id)
      -> std::optional<std::pair<std::string, std::string>> {
    auto self = weak_self.lock();
    if (!self || device_id.empty()) {
      return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(self->mutex_);
    auto it = self->pending_usb_grace_.find(std::string(device_id));
    if (it == self->pending_usb_grace_.end()) {
      return std::nullopt;
    }
    return std::make_pair(it->second.connection_id, it->second.trace_id);
  };

  const bool is_usb = (session->Type() == base::TransportType::kUsb);
  const size_t max_pending = (config_.max_pending_connections > 0U)
                                 ? config_.max_pending_connections
                                 : kMaxPendingConnections;
  auto conn =
      std::make_shared<PeerServiceConnection>(session, std::move(conn_cfg), task_queue_);
  std::shared_ptr<ConnectionObserverAdapter> conn_obs;
  std::shared_ptr<PeerServiceConnection> evicted_conn;
  bool rejected_cap = false;
  bool rejected_stopped = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire)) {
      rejected_stopped = true;
    } else {
      if (pending_connections_.size() >= max_pending) {
        if (is_usb) {
          for (auto it = pending_connections_.begin(); it != pending_connections_.end(); ++it) {
            if (it->connection != nullptr &&
                it->connection->ConnectionType() != common::ConnectionType::kUsb) {
              evicted_conn = std::move(it->connection);
              pending_connections_.erase(it);
              break;
            }
          }
        }
        if (pending_connections_.size() >= max_pending) {
          rejected_cap = true;
        }
      }
      if (!rejected_cap) {
        if (connection_observer_ == nullptr) {
          connection_observer_ = std::make_shared<ConnectionObserverAdapter>(weak_from_this());
        }
        conn_obs = connection_observer_;
        pending_connections_.push_back(PendingConnectionRecord{
            .connection = conn,
            .outbound = outbound,
            .remote_service_id = std::string(remote_service_id),
        });
      }
    }
  }

  if (evicted_conn != nullptr) {
    evicted_conn->Stop(common::errors::service::kTransportInactiveTimeout);
  }
  if (rejected_stopped || rejected_cap) {
    if (rejected_cap) {
      OPENPICO_LOG_WARN(
          "PeerServiceManager pending connections cap ({}) reached; rejecting incoming session",
          max_pending);
    }
    session->Close();
    return nullptr;
  }

  if (!conn->Start(conn_obs)) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      std::erase_if(pending_connections_,
                    [&](const PendingConnectionRecord& rec) { return rec.connection == conn; });
    }
    conn->Stop(common::errors::service::kDisconnectByPeer);
    return nullptr;
  }
  return conn;
}

void PeerServiceManager::SetConnectionStreaming(std::string_view connection_id, bool streaming) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = active_connections_.find(std::string(connection_id));
  if (it != active_connections_.end()) {
    it->second.is_streaming = streaming;
  }
}

std::shared_ptr<PeerServiceConnection> PeerServiceManager::TryRecoverUsbSession(
    std::string_view device_id, std::shared_ptr<base::ITransportSession> new_session) {
  if (device_id.empty() || !new_session || !running_.load(std::memory_order_acquire)) {
    return nullptr;
  }

  const std::string dev_key(device_id);
  UsbRecoveryOutcome outcome{};
  {
    std::lock_guard<std::mutex> rec_lock(usb_recovery_mutex_);
    std::optional<PendingUsbGrace> extracted;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = pending_usb_grace_.find(dev_key);
      if (it == pending_usb_grace_.end()) {
        return nullptr;
      }
      it->second.timeout_timer.Cancel();
      extracted = std::move(it->second);
      pending_usb_grace_.erase(it);
    }
    outcome =
        CompleteUsbGraceRecoveryLocked(dev_key, std::move(*extracted), std::move(new_session));
  }
  DispatchUsbRecoveryOutcome(outcome);
  return outcome.recovered_conn;
}

PeerServiceManager::UsbRecoveryOutcome PeerServiceManager::CompleteUsbGraceRecoveryLocked(
    const std::string& dev_key, PendingUsbGrace grace,
    std::shared_ptr<base::ITransportSession> new_session) {
  if (!new_session || !grace.record.connection || !running_.load(std::memory_order_acquire)) {
    return AbortExtractedUsbGraceLocked(dev_key, std::move(grace), "rebind_aborted");
  }

  const int64_t now_ms = base::TimestampMs();
  const int64_t elapsed_ms = std::max<int64_t>(0, now_ms - grace.started_ms);
  const std::string conn_id = grace.connection_id;
  const std::string trace_id = grace.trace_id;
  std::shared_ptr<PeerServiceConnection> conn = grace.record.connection;

  // Rebind BEFORE publishing grace.record back into active_connections_ so callers never observe
  // an un-rebound connection (and Stop() drains usb_recovery_mutex_ before returning).
  const bool rebound = conn->RebindTransportSession(new_session, conn_id, trace_id);
  if (!rebound || !running_.load(std::memory_order_acquire)) {
    if (rebound) {
      conn->Stop(common::errors::service::kDisconnectByPeer);
    }
    return AbortExtractedUsbGraceLocked(
        dev_key, std::move(grace), rebound ? "manager_stopped" : "rebind_failed");
  }

  int64_t remaining_budget_ms = 0;
  std::shared_ptr<UsbFaultTelemetry> usb_telemetry = grace.record.usb_telemetry;
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  bool stopped_during_rebind = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire)) {
      stopped_during_rebind = true;
    } else {
      auto& budget = usb_budgets_[dev_key];
      budget.spent_ms += elapsed_ms;
      remaining_budget_ms = std::max<int64_t>(0, config_.usb_grace_budget_ms - budget.spent_ms);
      budget.stability_timer.Cancel();

      if (task_queue_ != nullptr && task_queue_->IsRunning()) {
        auto weak_self = weak_from_this();
        budget.stability_timer = task_queue_->PostDelayed(
            std::chrono::milliseconds(config_.usb_grace_stability_reset_ms),
            [weak_self, dev_key]() {
              if (auto self = weak_self.lock()) {
                std::lock_guard<std::mutex> lk(self->mutex_);
                auto b_it = self->usb_budgets_.find(dev_key);
                if (b_it != self->usb_budgets_.end()) {
                  b_it->second.spent_ms = 0;
                }
              }
            });
      }

      grace.record.is_streaming = true;
      active_connections_[conn_id] = std::move(grace.record);
      obs = observer_.lock();
    }
  }
  if (stopped_during_rebind) {
    conn->Stop(common::errors::service::kDisconnectByPeer);
    return AbortExtractedUsbGraceLocked(dev_key, std::move(grace), "manager_stopped");
  }

  UsbRecoveryOutcome out{};
  out.recovered_conn = std::move(conn);
  out.usb_telemetry = std::move(usb_telemetry);
  out.observer = std::move(obs);
  out.fallback_event = UsbFallbackTelemetryEvent{
      .stage = "fallback_success",
      .device_id = dev_key,
      .connection_id = conn_id,
      .trace_id = trace_id,
      .remaining_budget_ms = remaining_budget_ms,
      .elapsed_ms = elapsed_ms,
  };
  out.stream_outcome = "recovered";
  out.stop_origin = "usb_grace_recovery";
  out.now_ms = now_ms;
  out.emit_success = true;
  return out;
}

PeerServiceManager::UsbRecoveryOutcome PeerServiceManager::AbortExtractedUsbGraceLocked(
    const std::string& dev_key, PendingUsbGrace grace, std::string_view outcome) {
  const int64_t now_ms = base::TimestampMs();
  const int64_t elapsed_ms = std::max<int64_t>(0, now_ms - grace.started_ms);
  grace.timeout_timer.Cancel();
  grace.record.pico_switch_alloc_retry_timer.Cancel();
  grace.record.pdc_switch_alloc_retry_timer.Cancel();

  std::shared_ptr<PeerServiceConnection> conn = std::move(grace.record.connection);
  std::shared_ptr<UsbFaultTelemetry> usb_telemetry = std::move(grace.record.usb_telemetry);
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    bool remove_from_switches = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      usb_budgets_.erase(dev_key);
      obs = observer_.lock();
      if (target_connection_id_ == grace.connection_id) {
        target_connection_id_.clear();
        target_connection_type_ = common::ConnectionType::kUndefined;
        if (connect_client_inited_) {
          connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
        }
      }
      remove_from_switches = !active_connections_.contains(grace.connection_id);
    }
    if (remove_from_switches && !grace.connection_id.empty()) {
      pico_connect_switch_->RemovePeerConnection(grace.connection_id);
      pdc_switch_->RemovePeerConnection(grace.connection_id);
    }
  }

  UsbRecoveryOutcome out{};
  if (!running_.load(std::memory_order_acquire)) {
    if (conn != nullptr) {
      conn->Stop(common::errors::service::kDisconnectByPeer);
    }
    return out;
  }

  out.failed_conn = std::move(conn);
  out.usb_telemetry = std::move(usb_telemetry);
  out.observer = std::move(obs);
  out.fallback_event = UsbFallbackTelemetryEvent{
      .stage = "fallback_fail",
      .device_id = dev_key,
      .connection_id = grace.connection_id,
      .trace_id = grace.trace_id,
      .remaining_budget_ms = 0,
      .elapsed_ms = elapsed_ms,
  };
  out.stream_outcome = std::string(outcome);
  out.stop_origin = "usb_grace_aborted";
  out.now_ms = now_ms;
  out.emit_failure = true;
  return out;
}

void PeerServiceManager::DispatchUsbRecoveryOutcome(const UsbRecoveryOutcome& result) {
  if (result.emit_success) {
    if (result.usb_telemetry != nullptr) {
      result.usb_telemetry->RecordLayerSuccess(UsbFaultLayer::kTransport, result.now_ms);
      (void)result.usb_telemetry->ReportStreamOutcome(result.stream_outcome,
                                                      result.fallback_event.elapsed_ms,
                                                      result.fallback_event.elapsed_ms,
                                                      result.now_ms, result.stop_origin, "");
    }
    OPENPICO_LOG_INFO(
        "[SLARDAR][USB_EVENT] stage=fallback_success device_id={} conn_id={} elapsed_ms={}",
        result.fallback_event.device_id, result.fallback_event.connection_id,
        result.fallback_event.elapsed_ms);
    if (result.observer != nullptr && result.recovered_conn != nullptr) {
      result.observer->OnUsbFallbackEvent(result.fallback_event);
      result.observer->OnUsbGraceRecovered(result.recovered_conn);
    }
    return;
  }

  if (result.emit_failure) {
    if (result.usb_telemetry != nullptr) {
      (void)result.usb_telemetry->ReportStreamOutcome(result.stream_outcome,
                                                      result.fallback_event.elapsed_ms,
                                                      result.fallback_event.elapsed_ms,
                                                      result.now_ms, result.stop_origin, "");
    }
    OPENPICO_LOG_ERROR(
        "[SLARDAR][USB_EVENT] stage=fallback_fail device_id={} conn_id={} elapsed_ms={}",
        result.fallback_event.device_id, result.fallback_event.connection_id,
        result.fallback_event.elapsed_ms);
    if (result.observer != nullptr) {
      result.observer->OnUsbFallbackEvent(result.fallback_event);
      if (result.failed_conn != nullptr) {
        result.observer->OnPeerDisconnected(result.failed_conn,
                                            common::errors::service::kUsbSessionOffline);
      }
    }
  }
}

common::Result PeerServiceManager::InitializeConnectClient(
    const ps_rpc::pico_connect::PICOConnectAppInfo& app_info, std::string_view config_json_string) {
  std::string discovery_mode;
  bool verification = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connect_client_inited_ = true;
    connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
    local_app_info_ = app_info;
    config_json_string_ = config_json_string.empty() ? "{}" : std::string(config_json_string);
    connect_config_ = ParseConnectConfigFields(config_json_string_);
    discovery_mode = connect_config_.discovery_mode;
    verification = connect_config_.verification;
  }

  OPENPICO_LOG_INFO("PeerServiceManager connect client initialized (verification={}, discovery={})",
                    verification, discovery_mode);
  BroadcastResetConnectPermission(common::errors::service::kConnectPermissionInited.ToResult());
  return common::Result::Ok();
}

common::Result PeerServiceManager::UpdateConnectConfig(std::string_view config_json_string) {
  bool reset_permission = false;
  bool broadcast_state = false;
  std::string prev_discovery_mode;
  std::string next_discovery_mode;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const ConnectConfigFields next = ParseConnectConfigFields(config_json_string);
    const bool verif_changed = (next.verification != connect_config_.verification);
    const bool token_changed = (next.token != connect_config_.token);
    const bool discovery_changed = (next.discovery_mode != connect_config_.discovery_mode);
    reset_permission = verif_changed || discovery_changed ||
                       ((next.verification || next.discovery_mode == "private") && token_changed);
    broadcast_state = discovery_changed || (next.auto_connect != connect_config_.auto_connect) ||
                      (next.confirm_wireless_connect != connect_config_.confirm_wireless_connect) ||
                      (next.auto_km_reverse_control != connect_config_.auto_km_reverse_control);

    prev_discovery_mode = connect_config_.discovery_mode;
    next_discovery_mode = next.discovery_mode;
    config_json_string_ = config_json_string.empty() ? "{}" : std::string(config_json_string);
    connect_config_ = next;
  }

  if (prev_discovery_mode != next_discovery_mode) {
    OPENPICO_LOG_INFO("PeerServiceManager discoveryMode changed: {} -> {}", prev_discovery_mode,
                      next_discovery_mode);
  }
  if (reset_permission) {
    BroadcastResetConnectPermission(common::errors::service::kConnectPermissionReset.ToResult());
  }
  if (broadcast_state) {
    BroadcastUpdateDeviceState();
  }
  return common::Result::Ok();
}

void PeerServiceManager::ResetConnectClient() {
  bool was_inited = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    was_inited = connect_client_inited_;
    connect_client_inited_ = false;
    connect_state_ = ps_rpc::pico_connect::kPICOConnectStateUndef;
    local_app_info_.Clear();
    config_json_string_ = "{}";
    connect_config_ = ConnectConfigFields{};
    target_connection_id_.clear();
    target_connection_type_ = common::ConnectionType::kUndefined;
    target_hmd_device_info_.Clear();
    target_app_info_.Clear();
  }

  if (was_inited && running_.load(std::memory_order_acquire)) {
    BroadcastResetConnectPermission(common::errors::service::kConnectPermissionReset.ToResult());
  }
}

ps_rpc::pico_connect::ApplyConnectPermissionResponse
PeerServiceManager::HandleApplyConnectPermissionRequest(
    const std::string& connection_id,
    const ps_rpc::pico_connect::ApplyConnectPermissionRequest& req) {
  ps_rpc::pico_connect::ApplyConnectPermissionResponse resp;
  std::lock_guard<std::mutex> lock(mutex_);

  // Exact upstream ProcessPeerApplyConnectPermissionRequest (0x1000bbdd8):
  // Derive connection type from authoritative server-side ConnectionInfo (never trust peer's
  // request field, so a TCP peer cannot spoof kConnectionUsb to bypass verification) and populate
  // device_info / connection_type on all responses including error paths.
  ps_rpc::ConnectionType authoritative_type = req.connection_type();
  if (auto act_it = active_connections_.find(connection_id);
      act_it != active_connections_.end() && act_it->second.connection != nullptr) {
    authoritative_type = common::cvt::ToProto(act_it->second.connection->ConnectionType());
  }
  common::cvt::ToProto(config_.local_device_info, resp.mutable_device_info());
  resp.set_connection_type(authoritative_type);

  if (!connect_client_inited_) {
    common::cvt::ToProto(common::errors::service::kConnectClientNotInited.ToResult(),
                         resp.mutable_result());
    return resp;
  }

  const bool is_usb = (authoritative_type == ps_rpc::kConnectionUsb);
  const bool is_private_discovery = (connect_config_.discovery_mode == "private");
  const bool require_token = connect_config_.verification || is_private_discovery;
  const bool missing_private_token = is_private_discovery && connect_config_.token.empty();
  if (!is_usb && require_token &&
      (missing_private_token || req.token() != connect_config_.token)) {
    common::cvt::ToProto(common::errors::service::kAccessDenied.ToResult(), resp.mutable_result());
    return resp;
  }

  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_state_type(connect_state_);
  *resp.mutable_app_info() = local_app_info_;
  resp.set_config_json_string(config_json_string_);
  return resp;
}

common::Result PeerServiceManager::HandleConnectToExternalDeviceRequest(
    const std::string& connection_id,
    const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req) {
  if (remote_config_manager_ != nullptr && !req.hmd_device_info().device_id().empty()) {
    remote_config_manager_->UpdateHmdDeviceId(req.hmd_device_info().device_id());
  }

  ps_rpc::pico_connect::ConnectToExternalDeviceRequest filled = req;
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connect_client_inited_) {
      return common::errors::service::kConnectClientNotInited.ToResult();
    }
    if (connect_state_ != ps_rpc::pico_connect::kPICOConnectStateIdle) {
      return common::errors::service::kInvalidPICOConnectStateType.ToResult();
    }

    auto conn_it = active_connections_.find(connection_id);
    if (conn_it != active_connections_.end() && conn_it->second.connection != nullptr) {
      const auto& conn = conn_it->second.connection;
      const common::ConnectionType authoritative_type = conn->ConnectionType();
      filled.set_connection_type(common::cvt::ToProto(authoritative_type));
      if (authoritative_type == common::ConnectionType::kTcp) {
        if (filled.local_address().empty()) {
          filled.set_local_address(FormatEndpoint(conn->LocalEndpoint()));
        }
        if (filled.peer_address().empty()) {
          filled.set_peer_address(FormatEndpoint(conn->RemoteEndpoint()));
        }
      }
      target_connection_type_ = authoritative_type;
    } else {
      target_connection_type_ = common::cvt::FromProto(req.connection_type());
    }

    connect_state_ = ps_rpc::pico_connect::kPICOConnectStateConnecting;
    target_connection_id_ = connection_id;
    target_hmd_device_info_ = filled.hmd_device_info();
    target_app_info_ = filled.app_info();
    obs = observer_.lock();
  }

  BroadcastUpdateDeviceState();
  if (obs != nullptr) {
    obs->OnWirelessConnectConfirmRequested(connection_id, filled);
  }
  return common::Result::Ok();
}

ps_rpc::pico_connect::ConnectToExternalDeviceResponse
PeerServiceManager::RespondConnectToExternalDevice(
    const std::string& connection_id, const common::Result& decision,
    ps_rpc::pico_connect::PICOConnectStateType next_state) {
  ps_rpc::pico_connect::ConnectToExternalDeviceResponse resp;
  bool set_active = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (connect_state_ != ps_rpc::pico_connect::kPICOConnectStateConnecting ||
        target_connection_id_ != connection_id) {
      common::cvt::ToProto(common::errors::service::kInvalidPICOConnectStateType.ToResult(),
                           resp.mutable_result());
      return resp;
    }

    common::cvt::ToProto(decision, resp.mutable_result());
    *resp.mutable_hmd_device_info() = target_hmd_device_info_;
    common::cvt::ToProto(config_.local_device_info, resp.mutable_external_device_info());
    resp.set_connection_type(common::cvt::ToProto(target_connection_type_));

    if (decision.ok()) {
      const auto final_state = (next_state == ps_rpc::pico_connect::kPICOConnectStateUndef)
                                   ? ps_rpc::pico_connect::kPICOConnectStateConnected
                                   : next_state;
      connect_state_ = final_state;
      resp.set_state_type(final_state);
      resp.set_config_json_str(BuildConfigJsonWithAudioBypassFalse(config_json_string_));
      set_active = (final_state == ps_rpc::pico_connect::kPICOConnectStateConnected);
      if (!set_active) {
        target_connection_id_.clear();
        target_connection_type_ = common::ConnectionType::kUndefined;
      }
    } else {
      connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
      resp.set_state_type(connect_state_);
      target_connection_id_.clear();
      target_connection_type_ = common::ConnectionType::kUndefined;
    }
  }

  if (set_active) {
    (void)pico_connect_switch_->SetActivePeer(connection_id);
  }
  (void)pico_connect_switch_->SendProtoToPeer(connection_id, resp);
  BroadcastUpdateDeviceState();
  return resp;
}

common::Result PeerServiceManager::HandleCancelWifiConnectConfirmRequest(
    const std::string& connection_id,
    const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req) {
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (connect_state_ != ps_rpc::pico_connect::kPICOConnectStateConnecting ||
        target_connection_id_ != connection_id) {
      return common::errors::service::kInvalidPICOConnectStateType.ToResult();
    }
    connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
    target_connection_id_.clear();
    target_connection_type_ = common::ConnectionType::kUndefined;
    obs = observer_.lock();
  }

  BroadcastUpdateDeviceState();
  if (obs != nullptr) {
    obs->OnWirelessConnectConfirmCancelled(connection_id, req);
  }
  return common::Result::Ok();
}

common::Result PeerServiceManager::DisconnectActivePeerByLocalUser(const common::Result& reason) {
  std::string target_id;
  common::ConnectionType target_type = common::ConnectionType::kUndefined;
  std::shared_ptr<PeerServiceConnection> conn_to_stop;
  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest req;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_connection_id_.empty()) {
      return common::errors::service::kConnectionNotConnected.ToResult();
    }
    target_id = target_connection_id_;
    target_type = target_connection_type_;

    *req.mutable_hmd_device_info() = target_hmd_device_info_;
    common::cvt::ToProto(config_.local_device_info, req.mutable_external_device_info());
    req.set_connection_type(common::cvt::ToProto(target_type));
    common::cvt::ToProto(reason, req.mutable_reason());

    auto it = active_connections_.find(target_id);
    if (it != active_connections_.end()) {
      it->second.is_streaming = false;
      // Exact WP-3 §3.7: Keep USB (type==3) transport alive on active user disconnect;
      // stop Wi-Fi/TCP transport via StopByLocalUser().
      if (target_type != common::ConnectionType::kUsb) {
        conn_to_stop = it->second.connection;
      }
    }

    target_connection_id_.clear();
    target_connection_type_ = common::ConnectionType::kUndefined;
    if (connect_client_inited_) {
      connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
    }
  }

  (void)pico_connect_switch_->SendProtoToPeer(target_id, req);
  BroadcastUpdateDeviceState();

  if (conn_to_stop != nullptr) {
    conn_to_stop->StopByLocalUser();
  } else if (target_type == common::ConnectionType::kUsb) {
    OPENPICO_LOG_INFO(
        "[disconnect-diag] keep USB transport alive after user actively disconnect (conn_id={})",
        target_id);
  }
  return common::Result::Ok();
}

ps_rpc::pico_connect::DisconnectFromPeerDeviceResponse
PeerServiceManager::HandlePeerDisconnectRequest(
    const std::string& connection_id,
    const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req) {
  ps_rpc::pico_connect::DisconnectFromPeerDeviceResponse resp;
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  *resp.mutable_hmd_device_info() = req.hmd_device_info();
  *resp.mutable_external_device_info() = req.external_device_info();
  resp.set_connection_type(req.connection_type());

  std::shared_ptr<IPeerServiceManagerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_connections_.find(connection_id);
    if (it != active_connections_.end()) {
      it->second.is_streaming = false;
    }
    if (target_connection_id_ == connection_id) {
      target_connection_id_.clear();
      target_connection_type_ = common::ConnectionType::kUndefined;
      if (connect_client_inited_) {
        connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
      }
    }
    obs = observer_.lock();
  }

  (void)pico_connect_switch_->SendProtoToPeer(connection_id, resp);
  (void)pico_connect_switch_->SendPeerDisconnectingCommand();
  BroadcastUpdateDeviceState();
  if (obs != nullptr) {
    obs->OnPeerDisconnectRequested(connection_id, req);
  }
  return resp;
}

ps_rpc::pico_connect::PICOConnectStateType PeerServiceManager::ConnectState() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return connect_state_;
}

bool PeerServiceManager::IsConnectClientInitialized() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return connect_client_inited_;
}

std::string PeerServiceManager::DiscoveryMode() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connect_config_.discovery_mode;
}

std::string PeerServiceManager::ActiveTargetConnectionId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return target_connection_id_;
}

std::string PeerServiceManager::LocalServiceId() const {
  return config_.local_service_info.service_id;
}

uint16_t PeerServiceManager::GetMajorServicePort() const noexcept {
  std::shared_ptr<ServiceDetector> det;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    det = detector_;
  }
  return det ? det->GetMajorServicePort() : 0U;
}

uint16_t PeerServiceManager::GetManualDetectPort() const noexcept {
  std::shared_ptr<ServiceDetector> det;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    det = detector_;
  }
  return det ? det->GetManualDetectPort() : 0U;
}

std::shared_ptr<PeerServiceConnection> PeerServiceManager::FindConnection(
    std::string_view connection_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = active_connections_.find(std::string(connection_id));
  if (it != active_connections_.end()) {
    return it->second.connection;
  }
  for (const auto& [dev_id, grace] : pending_usb_grace_) {
    (void)dev_id;
    if (grace.connection_id == connection_id) {
      return grace.record.connection;
    }
  }
  return nullptr;
}

std::vector<std::shared_ptr<PeerServiceConnection>> PeerServiceManager::ConnectedPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::shared_ptr<PeerServiceConnection>> out;
  out.reserve(active_connections_.size());
  for (const auto& [id, rec] : active_connections_) {
    (void)id;
    if (rec.connection) {
      out.push_back(rec.connection);
    }
  }
  return out;
}

std::optional<PeerDeviceInfo> PeerServiceManager::GetPeerDeviceInfo(
    std::string_view connection_id) const {
  auto conn = FindConnection(connection_id);
  if (conn == nullptr) {
    return std::nullopt;
  }
  return conn->GetPeerDeviceInfo();
}

HeadsetProtocolGeneration PeerServiceManager::PeerProtocolGeneration(
    std::string_view connection_id) const {
  auto conn = FindConnection(connection_id);
  if (conn == nullptr) {
    return HeadsetProtocolGeneration::kAuto;
  }
  return conn->ProtocolGeneration();
}

size_t PeerServiceManager::PendingConnectionCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_connections_.size();
}

std::shared_ptr<UsbFaultTelemetry> PeerServiceManager::GetUsbFaultTelemetry(
    std::string_view connection_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = active_connections_.find(std::string(connection_id));
  if (it != active_connections_.end()) {
    return it->second.usb_telemetry;
  }
  for (const auto& [dev_id, grace] : pending_usb_grace_) {
    (void)dev_id;
    if (grace.connection_id == connection_id) {
      return grace.record.usb_telemetry;
    }
  }
  return nullptr;
}

bool PeerServiceManager::HasPendingUsbGraceRecovery(std::string_view device_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_usb_grace_.find(std::string(device_id)) != pending_usb_grace_.end();
}

PeerServiceManager::ConnectConfigFields PeerServiceManager::ParseConnectConfigFields(
    std::string_view json_text) noexcept {
  ConnectConfigFields out{};
  if (json_text.empty()) {
    return out;
  }
  const nlohmann::json j = nlohmann::json::parse(json_text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return out;
  }

  auto extract_discovery_mode = [](const nlohmann::json& obj, std::string& dst) -> bool {
    if (!obj.is_object()) {
      return false;
    }
    auto it = obj.find("discoveryMode");
    if (it == obj.end() || !it->is_string()) {
      return false;
    }
    std::string normalized = it->get<std::string>();
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (normalized == "private" || normalized == "public") {
      dst = std::move(normalized);
      return true;
    }
    return false;
  };

  bool got_discovery_mode = false;
  if (const auto connect_it = j.find("connect");
      connect_it != j.end() && connect_it->is_object()) {
    const auto& c = *connect_it;
    if (auto it = c.find("verification"); it != c.end() && it->is_boolean()) {
      out.verification = it->get<bool>();
    }
    if (auto it = c.find("token"); it != c.end() && it->is_string()) {
      out.token = it->get<std::string>();
    }
    if (auto it = c.find("autoConnect"); it != c.end() && it->is_boolean()) {
      out.auto_connect = it->get<bool>();
    }
    if (auto it = c.find("confirmWirelessConnect"); it != c.end() && it->is_boolean()) {
      out.confirm_wireless_connect = it->get<bool>();
    }
    if (auto it = c.find("autoKmReverseControl"); it != c.end() && it->is_boolean()) {
      out.auto_km_reverse_control = it->get<bool>();
    }
    got_discovery_mode = extract_discovery_mode(c, out.discovery_mode);
  }

  if (!got_discovery_mode) {
    if (const auto general_it = j.find("general");
        general_it != j.end() && general_it->is_object()) {
      got_discovery_mode = extract_discovery_mode(*general_it, out.discovery_mode);
    }
  }
  if (!got_discovery_mode) {
    (void)extract_discovery_mode(j, out.discovery_mode);
  }
  return out;
}

std::string PeerServiceManager::BuildConfigJsonWithAudioBypassFalse(std::string_view json_text) {
  nlohmann::json j = nlohmann::json::parse(json_text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    j = nlohmann::json::object();
  }
  if (!j.contains("audio") || !j["audio"].is_object()) {
    j["audio"] = nlohmann::json::object();
  }
  j["audio"]["bypass"] = false;
  return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void PeerServiceManager::HandleDetectorSession(std::shared_ptr<base::ITransportSession> session,
                                               bool outbound, std::string_view remote_service_id) {
  (void)AttachTransportSession(std::move(session), outbound, remote_service_id);
}

void PeerServiceManager::HandleDetectorTrack(const ServiceDiscoveryTrackEvent& track) {
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnServiceDiscoveryTrack(track);
  }
}

void PeerServiceManager::HandlePeerConnectedInternal(
    const std::shared_ptr<PeerServiceConnection>& conn) {
  if (!conn || !running_.load(std::memory_order_acquire)) {
    return;
  }

  const std::string device_id = conn->RemoteDeviceInfo().device_id;
  std::string remote_svc_id = conn->RemoteServiceInfo().service_id;

  // Automatic USB2 replug recovery: atomically extract & cancel any matching 5,000 ms USB grace
  // window under usb_recovery_mutex_ + mutex_ BEFORE detaching conn so HandleUsbGraceTimeout
  // cannot race between match and recovery, and Stop() drains any in-flight handoff cleanly.
  if (conn->ConnectionType() == common::ConnectionType::kUsb) {
    bool handled_as_grace = false;
    UsbRecoveryOutcome outcome{};
    {
      std::lock_guard<std::mutex> rec_lock(usb_recovery_mutex_);
      std::optional<PendingUsbGrace> matched_grace;
      std::string matched_grace_key;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.load(std::memory_order_acquire)) {
          return;
        }
        auto grace_it = pending_usb_grace_.end();
        if (!device_id.empty()) {
          grace_it = pending_usb_grace_.find(device_id);
        }
        if (grace_it == pending_usb_grace_.end() && !remote_svc_id.empty()) {
          for (auto it = pending_usb_grace_.begin(); it != pending_usb_grace_.end(); ++it) {
            if (it->second.record.remote_service_id == remote_svc_id) {
              grace_it = it;
              break;
            }
          }
        }
        if (grace_it != pending_usb_grace_.end()) {
          matched_grace_key = grace_it->first;
          grace_it->second.timeout_timer.Cancel();
          matched_grace = std::move(grace_it->second);
          pending_usb_grace_.erase(grace_it);
          std::erase_if(pending_connections_,
                        [&](const PendingConnectionRecord& rec) { return rec.connection == conn; });
        }
      }

      if (matched_grace.has_value()) {
        handled_as_grace = true;
        auto live_session = conn->DetachTransportSession();
        if (live_session == nullptr) {
          outcome = AbortExtractedUsbGraceLocked(matched_grace_key, std::move(*matched_grace),
                                                 "detach_failed");
        } else {
          outcome = CompleteUsbGraceRecoveryLocked(matched_grace_key, std::move(*matched_grace),
                                                   live_session);
          if (outcome.recovered_conn == nullptr) {
            live_session->Close();
          }
        }
      }
    }

    if (handled_as_grace) {
      DispatchUsbRecoveryOutcome(outcome);
      return;
    }
  }

  std::string conn_id = conn->ConnectionId();
  if (conn_id.empty()) {
    conn_id = GenerateRandomId(kPeerConnectionIdLength);
  }
  const int64_t now_ms = base::TimestampMs();

  bool outbound = false;
  std::shared_ptr<UsbFaultTelemetry> usb_telemetry;
  std::shared_ptr<IPeerServiceManagerObserver> obs;

  if (conn->ConnectionType() == common::ConnectionType::kUsb) {
    const std::string side =
        (config_.local_service_info.service_type == common::StreamingServiceType::kMr) ? "hmd"
                                                                                       : "pc";
    auto weak_self = weak_from_this();
    usb_telemetry = std::make_shared<UsbFaultTelemetry>(
        side,
        [weak_self](const std::string& json_payload) {
          if (auto self = weak_self.lock()) {
            std::shared_ptr<IPeerServiceManagerObserver> locked_obs;
            {
              std::lock_guard<std::mutex> lk(self->mutex_);
              locked_obs = self->observer_.lock();
            }
            if (locked_obs != nullptr) {
              locked_obs->OnUsbFaultEventJson(json_payload);
            }
          }
        },
        conn->TelemetryTraceId());
    usb_telemetry->RecordLayerSuccess(UsbFaultLayer::kTransport, now_ms);
    usb_telemetry->RecordLayerSuccess(UsbFaultLayer::kRpc, now_ms);
    usb_telemetry->RecordLayerSuccess(UsbFaultLayer::kSession, now_ms);
  }

  {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    bool registered = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (running_.load(std::memory_order_acquire)) {
        for (auto it = pending_connections_.begin(); it != pending_connections_.end(); ++it) {
          if (it->connection == conn) {
            outbound = it->outbound;
            if (remote_svc_id.empty()) {
              remote_svc_id = it->remote_service_id;
            }
            pending_connections_.erase(it);
            break;
          }
        }
        active_connections_[conn_id] = ActiveConnectionRecord{
            .connection = conn,
            .usb_telemetry = usb_telemetry,
            .outbound = outbound,
            .remote_service_id = remote_svc_id,
            .is_streaming = false,
        };
        obs = observer_.lock();
        registered = true;
      }
    }
    if (!registered) {
      return;
    }
    (void)pico_connect_switch_->AddPeerConnection(conn_id, conn->ControlRpc(), conn->Multiplexer());
    (void)pdc_switch_->AddPeerConnection(conn_id, conn->ControlRpc(), conn->Multiplexer());
  }

  if (!running_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    pico_connect_switch_->RemovePeerConnection(conn_id);
    pdc_switch_->RemovePeerConnection(conn_id);
    return;
  }
  AllocateSwitchLocalChannelWithRetry(pico_connect_switch_, conn_id, kSwitchAllocMaxRetries);
  AllocateSwitchLocalChannelWithRetry(pdc_switch_, conn_id, kSwitchAllocMaxRetries);

  OPENPICO_LOG_INFO(
      "PeerServiceManager peer connected: conn_id={} device='{}' service_version='{}' gen={}",
      conn_id, conn->RemoteDeviceInfo().device_name, conn->RemoteServiceInfo().service_version,
      ToString(conn->ProtocolGeneration()));

  if (obs != nullptr) {
    obs->OnPeerConnected(conn);
  }
}

void PeerServiceManager::HandlePeerDisconnectedInternal(
    const std::shared_ptr<PeerServiceConnection>& conn, const common::Result& reason) {
  if (!conn) {
    return;
  }

  const int64_t now_ms = base::TimestampMs();
  const std::string conn_id = conn->ConnectionId();
  const std::string device_id = conn->RemoteDeviceInfo().device_id;

  bool was_pending_outbound = false;
  std::string pending_remote_svc_id;
  bool armed_usb_grace = false;
  std::shared_ptr<UsbFaultTelemetry> grace_telemetry;
  UsbFallbackTelemetryEvent grace_event{};
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  std::shared_ptr<ServiceDetector> det;
  bool remove_from_switches = false;
  bool notify_observer_disconnect = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
    det = detector_;

    for (auto it = pending_connections_.begin(); it != pending_connections_.end(); ++it) {
      if (it->connection == conn) {
        was_pending_outbound = it->outbound;
        pending_remote_svc_id = it->remote_service_id;
        pending_connections_.erase(it);
        break;
      }
    }

    auto act_it = active_connections_.find(conn_id);
    if (act_it != active_connections_.end() && act_it->second.connection == conn) {
      const bool cond_usb = (conn->ConnectionType() == common::ConnectionType::kUsb);
      const bool cond_offline = (reason == common::errors::service::kUsbSessionOffline);
      const bool cond_connected = conn->WasConnectedBeforeStop();
      const bool cond_streaming = act_it->second.is_streaming;
      const bool cond_ka_fresh =
          (now_ms - conn->LastKeepAliveMs()) <= config_.usb_grace_ka_fresh_ms;
      const bool cond_not_user_stopped = !conn->IsStoppedByLocalUser();

      const std::string grace_key = device_id.empty() ? conn_id : device_id;
      int64_t remaining_budget = 0;
      if (cond_usb && cond_offline && cond_connected && cond_streaming && cond_ka_fresh &&
          cond_not_user_stopped && running_.load(std::memory_order_acquire)) {
        const auto budget_it = usb_budgets_.find(grace_key);
        const int64_t spent = (budget_it != usb_budgets_.end()) ? budget_it->second.spent_ms : 0;
        remaining_budget = config_.usb_grace_budget_ms - spent;
      }

      if (remaining_budget > 0 && task_queue_ != nullptr && task_queue_->IsRunning()) {
        if (auto budget_it = usb_budgets_.find(grace_key); budget_it != usb_budgets_.end()) {
          budget_it->second.stability_timer.Cancel();
        }

        act_it->second.pico_switch_alloc_retry_timer.Cancel();
        act_it->second.pdc_switch_alloc_retry_timer.Cancel();

        PendingUsbGrace grace{};
        grace.record = std::move(act_it->second);
        grace.device_id = grace_key;
        grace.connection_id = conn_id;
        grace.trace_id = conn->TelemetryTraceId();
        grace.started_ms = now_ms;
        grace.remaining_budget_ms = remaining_budget;
        grace_telemetry = grace.record.usb_telemetry;

        auto weak_self = weak_from_this();
        grace.timeout_timer = task_queue_->PostDelayed(
            std::chrono::milliseconds(remaining_budget), [weak_self, grace_key, conn_id]() {
              if (auto self = weak_self.lock()) {
                self->HandleUsbGraceTimeout(grace_key, conn_id);
              }
            });

        active_connections_.erase(act_it);
        pending_usb_grace_[grace_key] = std::move(grace);
        armed_usb_grace = true;
        grace_event = UsbFallbackTelemetryEvent{
            .stage = "fallback_occur",
            .device_id = grace_key,
            .connection_id = conn_id,
            .trace_id = conn->TelemetryTraceId(),
            .remaining_budget_ms = remaining_budget,
            .elapsed_ms = 0,
        };
      } else {
        act_it->second.pico_switch_alloc_retry_timer.Cancel();
        act_it->second.pdc_switch_alloc_retry_timer.Cancel();
        was_pending_outbound = act_it->second.outbound;
        pending_remote_svc_id = act_it->second.remote_service_id;
        grace_telemetry = act_it->second.usb_telemetry;
        active_connections_.erase(act_it);
        remove_from_switches = true;
        notify_observer_disconnect = true;
        if (target_connection_id_ == conn_id) {
          target_connection_id_.clear();
          target_connection_type_ = common::ConnectionType::kUndefined;
          if (connect_client_inited_) {
            connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
          }
        }
      }
    }
  }

  if (armed_usb_grace) {
    if (grace_telemetry != nullptr) {
      UsbFaultDescriptor desc{};
      desc.root_layer = UsbFaultLayer::kTransport;
      desc.phase = UsbFaultPhase::kStreaming;
      desc.correlation_scope = "cross_side";
      desc.fault_code = std::string(ClassifyUsbTransportFaultCode(kUsbSessionOfflineSubcode));
      desc.native_domain = "usb2";
      desc.native_code = kUsbSessionOfflineSubcode;
      desc.operation = "grace_recovery";
      (void)grace_telemetry->ReportFault(desc, now_ms);
    }
    OPENPICO_LOG_WARN(
        "[SLARDAR][USB_EVENT] stage=fallback_occur device_id={} conn_id={} budget_ms={}",
        grace_event.device_id, grace_event.connection_id, grace_event.remaining_budget_ms);
    if (obs != nullptr) {
      obs->OnUsbFallbackEvent(grace_event);
    }
    return;
  }

  if (remove_from_switches) {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    bool still_inactive = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      still_inactive = !active_connections_.contains(conn_id);
    }
    if (still_inactive) {
      pico_connect_switch_->RemovePeerConnection(conn_id);
      pdc_switch_->RemovePeerConnection(conn_id);
    }
  }
  if (was_pending_outbound && !pending_remote_svc_id.empty() && det != nullptr &&
      conn->ConnectionType() == common::ConnectionType::kTcp) {
    det->NotifyOutboundClientDisconnected(pending_remote_svc_id);
  }
  if (notify_observer_disconnect && obs != nullptr) {
    obs->OnPeerDisconnected(conn, reason);
  }
}

void PeerServiceManager::HandlePeerServiceRequestInternal(
    const std::shared_ptr<PeerServiceConnection>& conn, const ps_rpc::EventMessage& req,
    RpcReplyFn reply) {
  const std::string conn_id = conn ? conn->ConnectionId() : "";
  if (pico_connect_switch_->HandleChannel0ServiceRequest(conn_id, req, reply)) {
    return;
  }
  if (pdc_switch_->HandleChannel0ServiceRequest(conn_id, req, reply)) {
    return;
  }
  if (reply) {
    reply(0, {});
  }
}

void PeerServiceManager::HandlePicoConnectSwitchPeerEvent(const std::string& connection_id,
                                                          const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();
  if (type == "ApplyConnectPermissionRequest") {
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionRequest>(event);
    if (parsed.has_value()) {
      const auto resp = HandleApplyConnectPermissionRequest(connection_id, *parsed);
      (void)pico_connect_switch_->SendProtoToPeer(connection_id, resp);
    }
  } else if (type == "ConnectToExternalDeviceRequest") {
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceRequest>(event);
    if (parsed.has_value()) {
      const common::Result res = HandleConnectToExternalDeviceRequest(connection_id, *parsed);
      if (!res.ok()) {
        ps_rpc::pico_connect::ConnectToExternalDeviceResponse err_resp;
        common::cvt::ToProto(res, err_resp.mutable_result());
        err_resp.set_state_type(ConnectState());
        (void)pico_connect_switch_->SendProtoToPeer(connection_id, err_resp);
      }
    }
  } else if (type == "CancelWifiConnectConfirmRequest") {
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::CancelWifiConnectConfirmRequest>(event);
    if (parsed.has_value()) {
      (void)HandleCancelWifiConnectConfirmRequest(connection_id, *parsed);
    }
  } else if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      (void)HandlePeerDisconnectRequest(connection_id, *parsed);
    }
  }
}

void PeerServiceManager::HandlePicoConnectPeerPrepared(const SwitchPeerChannelState& state) {
  if (!running_.load(std::memory_order_acquire) || state.peer_id.empty()) {
    return;
  }

  bool client_inited = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client_inited = connect_client_inited_;
  }
  if (!client_inited) {
    return;
  }

  // Post onto task_queue_ so any in-progress HandleChannel0ServiceRequest finishes replying
  // to the peer's AllocateSwitchChannelEvent on ch=0 BEFORE we transmit
  // ResetConnectPermissionEvent on the peer's dynamic "PICOConnect" channel.
  const std::string peer_id = state.peer_id;
  if (task_queue_ != nullptr && task_queue_->IsRunning()) {
    auto weak_self = weak_from_this();
    task_queue_->Post([weak_self, peer_id]() {
      if (auto self = weak_self.lock()) {
        self->SendPeerResetConnectPermission(
            peer_id, common::errors::service::kConnectPermissionInited.ToResult());
      }
    });
    return;
  }
  SendPeerResetConnectPermission(peer_id,
                                 common::errors::service::kConnectPermissionInited.ToResult());
}

void PeerServiceManager::AllocateSwitchLocalChannelWithRetry(
    const std::shared_ptr<SwitchConnectionManager>& sw, const std::string& connection_id,
    uint32_t remaining_retries) {
  if (!sw || connection_id.empty() || !running_.load(std::memory_order_acquire)) {
    return;
  }

  auto weak_self = weak_from_this();
  const auto timeout = std::chrono::milliseconds(config_.switch_alloc_rpc_timeout_ms);
  sw->AllocateLocalChannel(
      connection_id,
      [weak_self, sw, remaining_retries](const std::string& peer_id, const common::Result& result) {
        if (result.ok() || remaining_retries == 0U ||
            result == common::errors::service::kLocalChannelExisted ||
            result == common::errors::service::kConnectionNotExisted) {
          return;
        }
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire)) {
          return;
        }
        self->ScheduleSwitchAllocRetry(sw, peer_id, remaining_retries - 1U, result);
      },
      timeout);
}

void PeerServiceManager::ScheduleSwitchAllocRetry(
    const std::shared_ptr<SwitchConnectionManager>& sw, const std::string& connection_id,
    uint32_t next_retries, const common::Result& last_error) {
  if (!sw || connection_id.empty() || !running_.load(std::memory_order_acquire) ||
      task_queue_ == nullptr || !task_queue_->IsRunning()) {
    return;
  }

  const uint32_t delay_ms = config_.switch_alloc_retry_delay_ms;
  OPENPICO_LOG_WARN(
      "AllocateLocalChannel({}) for peer {} failed ({}); scheduling 1-shot retry in {} ms",
      sw->SwitchType(), connection_id, last_error.ToString(), delay_ms);

  auto weak_self = weak_from_this();
  auto timer = task_queue_->PostDelayed(
      std::chrono::milliseconds(delay_ms), [weak_self, sw, connection_id, next_retries]() {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire)) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(self->mutex_);
          if (!self->active_connections_.contains(connection_id)) {
            return;
          }
        }
        if (const auto st = sw->GetPeerState(connection_id);
            !st.has_value() || st->local_allocated) {
          return;
        }
        self->AllocateSwitchLocalChannelWithRetry(sw, connection_id, next_retries);
      });

  std::lock_guard<std::mutex> lock(mutex_);
  auto it = active_connections_.find(connection_id);
  if (!running_.load(std::memory_order_acquire) || it == active_connections_.end()) {
    timer.Cancel();
    return;
  }
  if (sw == pico_connect_switch_) {
    it->second.pico_switch_alloc_retry_timer.Cancel();
    it->second.pico_switch_alloc_retry_timer = std::move(timer);
  } else if (sw == pdc_switch_) {
    it->second.pdc_switch_alloc_retry_timer.Cancel();
    it->second.pdc_switch_alloc_retry_timer = std::move(timer);
  } else {
    timer.Cancel();
  }
}

void PeerServiceManager::HandleUsbGraceTimeout(const std::string& device_id,
                                               const std::string& connection_id) {
  const int64_t now_ms = base::TimestampMs();
  std::shared_ptr<PeerServiceConnection> conn;
  std::shared_ptr<UsbFaultTelemetry> usb_telemetry;
  std::shared_ptr<IPeerServiceManagerObserver> obs;
  UsbFallbackTelemetryEvent fail_event{};

  {
    std::lock_guard<std::mutex> sw_lock(switch_reg_mutex_);
    bool remove_from_switches = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = pending_usb_grace_.find(device_id);
      if (it == pending_usb_grace_.end() || it->second.connection_id != connection_id) {
        return;
      }
      PendingUsbGrace grace = std::move(it->second);
      pending_usb_grace_.erase(it);

      const int64_t elapsed_ms = std::max<int64_t>(0, now_ms - grace.started_ms);
      usb_budgets_.erase(device_id);
      conn = grace.record.connection;
      usb_telemetry = grace.record.usb_telemetry;
      obs = observer_.lock();

      if (target_connection_id_ == connection_id) {
        target_connection_id_.clear();
        target_connection_type_ = common::ConnectionType::kUndefined;
        if (connect_client_inited_) {
          connect_state_ = ps_rpc::pico_connect::kPICOConnectStateIdle;
        }
      }

      fail_event = UsbFallbackTelemetryEvent{
          .stage = "fallback_fail",
          .device_id = device_id,
          .connection_id = connection_id,
          .trace_id = grace.trace_id,
          .remaining_budget_ms = 0,
          .elapsed_ms = elapsed_ms,
      };
      remove_from_switches = !active_connections_.contains(connection_id);
    }
    if (remove_from_switches) {
      pico_connect_switch_->RemovePeerConnection(connection_id);
      pdc_switch_->RemovePeerConnection(connection_id);
    }
  }

  if (usb_telemetry != nullptr) {
    (void)usb_telemetry->ReportStreamOutcome("grace_timeout", fail_event.elapsed_ms,
                                             fail_event.elapsed_ms, now_ms, "usb_grace_timeout",
                                             "");
  }
  OPENPICO_LOG_ERROR(
      "[SLARDAR][USB_EVENT] stage=fallback_fail device_id={} conn_id={} elapsed_ms={}",
      device_id, connection_id, fail_event.elapsed_ms);

  if (obs != nullptr) {
    obs->OnUsbFallbackEvent(fail_event);
    if (conn != nullptr) {
      obs->OnPeerDisconnected(conn, common::errors::service::kUsbSessionOffline);
    }
  }
}

void PeerServiceManager::SendPeerResetConnectPermission(const std::string& connection_id,
                                                        const common::Result& reason) {
  if (!running_.load(std::memory_order_acquire) || connection_id.empty()) {
    return;
  }

  ps_rpc::pico_connect::ResetConnectPermissionEvent evt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connect_client_inited_) {
      return;
    }
    common::cvt::ToProto(reason, evt.mutable_reason());
    evt.set_state_type(connect_state_);
  }

  const common::Result send_res = pico_connect_switch_->SendProtoToPeer(connection_id, evt);
  if (!send_res.ok()) {
    OPENPICO_LOG_WARN("SendPeerResetConnectPermission(peer={}, code=0x{:x}) failed: {}",
                      connection_id, reason.code(), send_res.ToString());
  }
}

void PeerServiceManager::BroadcastResetConnectPermission(const common::Result& reason) {
  ps_rpc::pico_connect::ResetConnectPermissionEvent evt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    common::cvt::ToProto(reason, evt.mutable_reason());
    evt.set_state_type(connect_state_);
  }

  const auto prepared = pico_connect_switch_->PreparedPeers();
  for (const auto& peer : prepared) {
    (void)pico_connect_switch_->SendProtoToPeer(peer.peer_id, evt);
  }
}

void PeerServiceManager::BroadcastUpdateDeviceState() {
  ps_rpc::pico_connect::UpdateDeviceStateEvent evt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    *evt.mutable_hmd_device_info() = target_hmd_device_info_;
    common::cvt::ToProto(config_.local_device_info, evt.mutable_external_device_info());
    evt.set_connection_type(common::cvt::ToProto(target_connection_type_));
    evt.set_state_type(connect_state_);
    evt.set_config_json_string(config_json_string_);
  }

  const auto prepared = pico_connect_switch_->PreparedPeers();
  for (const auto& peer : prepared) {
    (void)pico_connect_switch_->SendProtoToPeer(peer.peer_id, evt);
  }
}

}  // namespace openpico::protocol
