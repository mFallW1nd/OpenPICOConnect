#include "openpico/protocol/service_detector.h"

#include <chrono>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/protocol/mdns_browser.h"

namespace openpico::protocol {

class ServiceDetector::ServerObserverAdapter : public base::ITransportServerObserver {
 public:
  explicit ServerObserverAdapter(std::weak_ptr<ServiceDetector> owner) : owner_(std::move(owner)) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    if (auto self = owner_.lock()) {
      self->HandleAcceptedSession(std::move(session));
    }
  }

  void OnServerError(int32_t error_code, std::string_view reason) override {
    OPENPICO_LOG_WARN("ServiceDetector transport server error {}: {}", error_code, reason);
  }

 private:
  std::weak_ptr<ServiceDetector> owner_;
};

ServiceDetector::ServiceDetector(ServiceDetectorConfig config,
                                 std::shared_ptr<base::TaskQueue> task_queue)
    : config_(std::move(config)),
      local_service_id_(
          config_.local_service_id.empty()
              ? GenerateServiceId(common::StreamingServiceType::kMrExternal)
              : config_.local_service_id),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("detector-io")) {}

ServiceDetector::~ServiceDetector() {
  Stop();
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

void ServiceDetector::AddBackend(std::shared_ptr<IDiscoveryBackend> backend) {
  if (backend == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  backends_.push_back(std::move(backend));
}

bool ServiceDetector::Start(std::weak_ptr<IServiceDetectorObserver> observer) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = std::move(observer);
    discovered_peers_.clear();
    outbound_clients_.clear();
  }

  server_observer_adapter_ = std::make_shared<ServerObserverAdapter>(weak_from_this());

  // 1. Inbound TCP3 server (ephemeral port 0 -> GetMajorServicePort()).
  if (config_.enable_tcp_server) {
    base::TransportServerConfig tcp_cfg{};
    tcp_cfg.type = base::TransportType::kTcp;
    tcp_cfg.local_addr =
        base::NetworkEndpoint{.host = config_.tcp_bind_host, .port = config_.tcp_bind_port};
    tcp_cfg.session_framing.enable_packet = true;
    tcp_cfg.session_framing.enable_channel = true;
    // Dedicated TaskQueue isolates libs/base TransportServerTcp3's destructor (which always
    // calls task_queue_->Stop()) from our caller's TaskQueue and lets Stop() join cleanly.
    auto tcp_srv_tq = std::make_shared<base::TaskQueue>("tcp3-srv-io");
    tcp_srv_tq->Start();
    auto srv =
        std::make_shared<base::TransportServerTcp3>(tcp_cfg, tcp_srv_tq, config_.tcp3_timing);
    if (!srv->Start(server_observer_adapter_)) {
      OPENPICO_LOG_ERROR("ServiceDetector failed to start TCP3 server");
      srv->Stop();
      tcp_srv_tq->Stop();
      srv.reset();
      tcp_srv_tq.reset();
      Stop();
      return false;
    }
    major_service_port_.store(srv->BoundEndpoint().port, std::memory_order_release);
    tcp_server_io_queue_ = std::move(tcp_srv_tq);
    tcp_server_ = std::move(srv);
  }

  // 2. Inbound USB2 bulk server with all 30 VID/PID descriptors (graceful if libusb unavailable).
  if (config_.enable_usb_server) {
    base::TransportServerConfig usb_cfg{};
    usb_cfg.type = base::TransportType::kUsb;
    usb_cfg.session_framing.enable_packet = true;
    usb_cfg.session_framing.enable_channel = true;
    usb_cfg.usb_allowlist = config_.usb_allowlist;
    usb_server_ = std::make_shared<base::TransportServerUsb2>(usb_cfg);
    if (!usb_server_->Start(server_observer_adapter_)) {
      OPENPICO_LOG_INFO("ServiceDetector USB2 server unavailable; continuing with network only");
      usb_server_.reset();
    }
  }

  // 3. Built-in discovery backends in upstream order: manual (5), mdns (4), broadcast (3).
  std::vector<std::shared_ptr<IDiscoveryBackend>> to_start;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_.enable_manual) {
      manual_server_ = std::make_shared<ManualServer>(config_.manual_config, task_queue_);
      backends_.push_back(manual_server_);
    }
    if (config_.enable_mdns) {
      backends_.push_back(std::make_shared<AvahiMdnsBrowser>());
    }
    if (config_.enable_broadcast) {
      backends_.push_back(std::make_shared<BroadcastServer>(config_.broadcast_config, task_queue_));
    }
    to_start = backends_;
  }

  const uint16_t major_port = major_service_port_.load(std::memory_order_acquire);
  auto weak_self = weak_from_this();
  for (const auto& backend : to_start) {
    const bool ok = backend->Start(
        local_service_id_, major_port, [weak_self](const DiscoveredPeer& peer, bool added) {
          if (auto self = weak_self.lock()) {
            self->HandlePeerDiscovered(peer, added);
          }
        });
    if (!ok) {
      OPENPICO_LOG_WARN("ServiceDetector backend '{}' failed to start; continuing",
                        backend->MethodName());
    }
  }

  return true;
}

void ServiceDetector::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  struct ClientHandle {
    std::shared_ptr<base::TaskQueue> io_queue;
    std::shared_ptr<base::TransportClientTcp3> client;
  };

  std::vector<std::shared_ptr<IDiscoveryBackend>> backends_to_stop;
  std::vector<ClientHandle> clients_to_close;
  std::shared_ptr<base::TaskQueue> tcp_srv_tq;
  std::shared_ptr<base::TransportServerTcp3> tcp_srv;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    backends_to_stop = std::move(backends_);
    backends_.clear();
    manual_server_.reset();
    discovered_peers_.clear();
    for (auto& [id, entry] : outbound_clients_) {
      (void)id;
      entry.retry_timer.Cancel();
      if (entry.client != nullptr || entry.io_queue != nullptr) {
        clients_to_close.push_back(ClientHandle{
            .io_queue = std::move(entry.io_queue),
            .client = std::move(entry.client),
        });
      }
    }
    outbound_clients_.clear();
    observer_.reset();
    tcp_srv = std::move(tcp_server_);
    tcp_srv_tq = std::move(tcp_server_io_queue_);
  }

  for (auto& backend : backends_to_stop) {
    backend->Stop();
  }
  for (auto& handle : clients_to_close) {
    if (handle.client != nullptr) {
      handle.client->Close();
    }
    if (handle.io_queue != nullptr) {
      if (!handle.io_queue->IsCurrentThread()) {
        handle.io_queue->Stop();
      } else if (task_queue_ != nullptr && task_queue_->IsRunning()) {
        task_queue_->Post([tq = std::move(handle.io_queue),
                           cli = std::move(handle.client)]() mutable {
          tq->Stop();
          cli.reset();
          tq.reset();
        });
      }
    }
    handle.client.reset();
    handle.io_queue.reset();
  }
  if (tcp_srv != nullptr) {
    tcp_srv->Stop();
  }
  if (tcp_srv_tq != nullptr) {
    if (!tcp_srv_tq->IsCurrentThread()) {
      tcp_srv_tq->Stop();
    } else if (task_queue_ != nullptr && task_queue_->IsRunning()) {
      task_queue_->Post(
          [tq = std::move(tcp_srv_tq), srv = std::move(tcp_srv)]() mutable {
            tq->Stop();
            srv.reset();
            tq.reset();
          });
    }
  }
  tcp_srv.reset();
  tcp_srv_tq.reset();
  if (usb_server_ != nullptr) {
    usb_server_->Stop();
    usb_server_.reset();
  }
  server_observer_adapter_.reset();
  major_service_port_.store(0U, std::memory_order_release);

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

uint16_t ServiceDetector::GetManualDetectPort() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  if (manual_server_ == nullptr) {
    return 0U;
  }
  return manual_server_->GetManualDetectPort();
}

std::vector<DiscoveredPeer> ServiceDetector::SnapshotDiscoveredPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> peers;
  peers.reserve(discovered_peers_.size());
  for (const auto& [id, peer] : discovered_peers_) {
    (void)id;
    peers.push_back(peer);
  }
  return peers;
}

void ServiceDetector::NotifyOutboundClientDisconnected(std::string_view remote_service_id,
                                                       uint64_t attempt_id) {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }

  std::string key(remote_service_id);
  std::shared_ptr<base::TaskQueue> stale_tq;
  std::shared_ptr<base::TransportClientTcp3> stale_client;
  auto weak_self = weak_from_this();

  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto out_it = outbound_clients_.find(key);
    if (out_it != outbound_clients_.end()) {
      if (attempt_id != 0U && out_it->second.attempt_id != attempt_id) {
        return;
      }
      stale_client = std::move(out_it->second.client);
      stale_tq = std::move(out_it->second.io_queue);
      out_it->second.retry_timer.Cancel();
    }

    if (discovered_peers_.find(key) == discovered_peers_.end()) {
      outbound_clients_.erase(key);
    } else if (task_queue_ != nullptr && task_queue_->IsRunning()) {
      auto& entry = outbound_clients_[key];
      entry.retry_timer = task_queue_->PostDelayed(
          std::chrono::milliseconds(config_.tcp_reconnect_delay_ms), [weak_self, key]() {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire)) {
              return;
            }
            std::shared_ptr<base::TransportClientTcp3> started_client;
            std::shared_ptr<IServiceDetectorObserver> obs;
            {
              std::lock_guard<std::mutex> retry_lock(self->mutex_);
              auto peer_it = self->discovered_peers_.find(key);
              if (peer_it == self->discovered_peers_.end()) {
                self->outbound_clients_.erase(key);
                return;
              }
              auto existing_it = self->outbound_clients_.find(key);
              if (existing_it != self->outbound_clients_.end() &&
                  existing_it->second.client != nullptr) {
                return;
              }
              self->CheckInTcpClientLocked(peer_it->second);
              auto out_retry_it = self->outbound_clients_.find(key);
              if (out_retry_it != self->outbound_clients_.end()) {
                started_client = out_retry_it->second.client;
              }
              obs = self->observer_.lock();
            }
            if (started_client != nullptr) {
              if (obs != nullptr) {
                obs->OnTransportSessionEstablished(started_client, /*outbound=*/true, key);
              }
              (void)started_client->Start();
            }
          });
    }
  }

  if (stale_client != nullptr) {
    stale_client->Close();
  }
  if (stale_tq != nullptr) {
    if (!stale_tq->IsCurrentThread()) {
      stale_tq->Stop();
    } else if (task_queue_ != nullptr && task_queue_->IsRunning()) {
      task_queue_->Post([tq = std::move(stale_tq), cli = std::move(stale_client)]() mutable {
        tq->Stop();
        cli.reset();
        tq.reset();
      });
    }
  }
  stale_client.reset();
  stale_tq.reset();
}

void ServiceDetector::HandlePeerDiscovered(const DiscoveredPeer& peer, bool added) {
  if (!running_.load(std::memory_order_acquire) || peer.remote_id.empty()) {
    return;
  }

  std::shared_ptr<IServiceDetectorObserver> obs;
  std::shared_ptr<base::TransportClientTcp3> new_client;
  bool emit_track = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
    if (!added) {
      discovered_peers_.erase(peer.remote_id);
      auto out_it = outbound_clients_.find(peer.remote_id);
      if (out_it != outbound_clients_.end()) {
        out_it->second.retry_timer.Cancel();
      }
      return;
    }

    discovered_peers_[peer.remote_id] = peer;
    emit_track = true;

    if (!ShouldInitiateOutboundTcp(local_service_id_, peer.remote_id)) {
      OPENPICO_LOG_DEBUG("ServiceDetector skip outbound TCP to {} (reason=id_order, local={})",
                         peer.remote_id, local_service_id_);
    } else if (outbound_clients_.find(peer.remote_id) == outbound_clients_.end() ||
               outbound_clients_[peer.remote_id].client == nullptr) {
      CheckInTcpClientLocked(peer);
      auto out_it = outbound_clients_.find(peer.remote_id);
      if (out_it != outbound_clients_.end()) {
        new_client = out_it->second.client;
      }
    }
  }

  if (emit_track && obs != nullptr) {
    obs->OnServiceDiscoveryTrack(ServiceDiscoveryTrackEvent{
        .method = peer.method,
        .local_service_id = local_service_id_,
        .remote_service_id = peer.remote_id,
        .remote_ip = peer.ipv4,
    });
  }

  if (new_client != nullptr) {
    if (obs != nullptr) {
      obs->OnTransportSessionEstablished(new_client, /*outbound=*/true, peer.remote_id);
    }
    // Idempotent if observer already started client after attaching its ITransportSessionObserver.
    (void)new_client->Start();
  }
}

void ServiceDetector::CheckInTcpClientLocked(const DiscoveredPeer& peer) {
  if (!ShouldInitiateOutboundTcp(local_service_id_, peer.remote_id) ||
      !IsValidIpv4Address(peer.ipv4) || peer.tcp_port == 0U) {
    return;
  }

  base::TransportClientConfig cfg{};
  cfg.type = base::TransportType::kTcp;
  cfg.framing.enable_packet = true;
  cfg.framing.enable_channel = true;
  cfg.remote_addr = base::NetworkEndpoint{.host = peer.ipv4, .port = peer.tcp_port};

  // Dedicated TaskQueue per outbound client isolates libs/base TransportClientTcp3's destructor
  // from ServiceDetector::task_queue_ and allows safe worker-thread join before destruction.
  auto client_tq = std::make_shared<base::TaskQueue>("tcp3-cli-io");
  client_tq->Start();
  auto client = std::make_shared<base::TransportClientTcp3>(cfg, client_tq, config_.tcp3_timing);
  auto& entry = outbound_clients_[peer.remote_id];
  entry.retry_timer.Cancel();
  entry.attempt_id = next_attempt_id_++;
  entry.io_queue = std::move(client_tq);
  entry.client = std::move(client);
}

void ServiceDetector::HandleAcceptedSession(std::shared_ptr<base::ITransportSession> session) {
  if (!running_.load(std::memory_order_acquire) || session == nullptr) {
    return;
  }

  std::shared_ptr<IServiceDetectorObserver> obs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnTransportSessionEstablished(std::move(session), /*outbound=*/false, "");
  }
}

}  // namespace openpico::protocol
