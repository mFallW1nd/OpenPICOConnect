#include "openpico/protocol/broadcast_server.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/time_util.h"

namespace openpico::protocol {
namespace {

[[nodiscard]] bool IsGlobalBroadcastTarget(std::string_view target_host) noexcept {
  return target_host.empty() || target_host == "broadcast" || target_host == "0.0.0.0" ||
         target_host == "255.255.255.255";
}

[[nodiscard]] bool IsDefaultPortList(std::span<const uint16_t> ports) noexcept {
  return ports.size() == kDefaultBroadcastPorts.size() &&
         std::equal(ports.begin(), ports.end(), kDefaultBroadcastPorts.begin());
}

void AppendUniqueNonZeroPort(uint16_t port, std::unordered_set<uint16_t>& seen,
                             std::vector<uint16_t>& out) {
  if (port != 0U && seen.insert(port).second) {
    out.push_back(port);
  }
}

}  // namespace

std::vector<std::byte> EncodeBroadcastMessage(std::string_view service_id, uint16_t tcp_port,
                                              std::string_view password) {
  ps_service::BroadcastMessage msg;
  msg.set_password(std::string(password));
  msg.set_id(std::string(service_id));
  msg.set_port(static_cast<uint32_t>(tcp_port));

  std::string serialized;
  if (!msg.SerializeToString(&serialized) || serialized.empty()) {
    return {};
  }

  std::vector<std::byte> bytes(serialized.size());
  std::memcpy(bytes.data(), serialized.data(), serialized.size());
  return bytes;
}

std::optional<ps_service::BroadcastMessage> DecodeAndValidateBroadcastMessage(
    std::span<const std::byte> datagram, std::string_view local_service_id,
    std::string_view expected_password) {
  if (datagram.empty() || datagram.size() > kMaxBroadcastDatagramBytes) {
    return std::nullopt;
  }

  ps_service::BroadcastMessage msg;
  if (!msg.ParseFromArray(datagram.data(), static_cast<int>(datagram.size()))) {
    return std::nullopt;
  }

  if (msg.password() != expected_password) {
    return std::nullopt;
  }

  if (msg.port() == 0U || msg.port() > std::numeric_limits<uint16_t>::max()) {
    return std::nullopt;
  }

  const std::string& remote_id = msg.id();
  if (remote_id.size() < kBroadcastRolePrefixLength ||
      remote_id.size() > kMaxBroadcastServiceIdLength ||
      local_service_id.size() < kBroadcastRolePrefixLength) {
    return std::nullopt;
  }
  for (const char raw_ch : remote_id) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    if (ch < 0x21U || ch > 0x7EU) {
      return std::nullopt;
    }
  }

  // Exact upstream 3-character prefix role filter (BroadcastServer::NotifyReceiveData 0x10016c488):
  // Drops own broadcasts and peers sharing the same 3-char prefix ("xre" vs "hmd").
  if (remote_id.compare(0, kBroadcastRolePrefixLength, local_service_id.data(),
                        kBroadcastRolePrefixLength) == 0) {
    return std::nullopt;
  }

  return msg;
}

std::vector<std::string> ResolveBroadcastDestinations(
    bool enable_broadcast, std::string_view target_host,
    std::span<const std::string> local_directed_broadcasts) {
  std::vector<std::string> targets;
  if (!enable_broadcast || !IsGlobalBroadcastTarget(target_host)) {
    if (!target_host.empty()) {
      targets.emplace_back(target_host);
    }
    return targets;
  }

  std::unordered_set<std::string> seen;
  targets.reserve(local_directed_broadcasts.size() + 1U);
  for (const std::string& addr : local_directed_broadcasts) {
    if (addr.empty() || addr == "255.255.255.255" || !IsValidIpv4Address(addr)) {
      continue;
    }
    if (seen.insert(addr).second) {
      targets.push_back(addr);
    }
  }
  targets.emplace_back("255.255.255.255");
  return targets;
}

std::vector<uint16_t> ResolveBroadcastListenPorts(const BroadcastServerConfig& config) {
  std::vector<uint16_t> result;
  if (config.ports.empty()) {
    result.push_back(config.port);
    return result;
  }

  // If the caller overrode `port` away from the default 61537 (e.g. ephemeral 0 in tests) without
  // customizing `ports`, honor the single overridden `port` rather than binding legacy ports.
  if (config.port != kDefaultBroadcastPort && IsDefaultPortList(config.ports)) {
    result.push_back(config.port);
    return result;
  }

  std::unordered_set<uint16_t> seen_nonzero;
  result.reserve(config.ports.size() + 1U);

  // If caller explicitly set both a custom `port` and a custom `ports` list that omitted `port`,
  // keep `port` as the primary listener at index 0.
  const bool has_explicit_primary =
      (config.port != kDefaultBroadcastPort) &&
      (std::find(config.ports.begin(), config.ports.end(), config.port) == config.ports.end());
  if (has_explicit_primary) {
    result.push_back(config.port);
    if (config.port != 0U) {
      seen_nonzero.insert(config.port);
    }
  }

  for (const uint16_t p : config.ports) {
    if (p == 0U) {
      result.push_back(0U);
    } else if (seen_nonzero.insert(p).second) {
      result.push_back(p);
    }
  }
  if (result.empty()) {
    result.push_back(config.port);
  }
  return result;
}

std::vector<uint16_t> ResolveBroadcastTargetPorts(const BroadcastServerConfig& config,
                                                  std::span<const uint16_t> bound_ports) {
  std::vector<uint16_t> targets;
  std::unordered_set<uint16_t> seen;

  if (!config.target_ports.empty()) {
    targets.reserve(config.target_ports.size());
    for (const uint16_t p : config.target_ports) {
      AppendUniqueNonZeroPort(p, seen, targets);
    }
    return targets;
  }

  if (config.target_port != 0U) {
    targets.push_back(config.target_port);
    return targets;
  }

  const std::vector<uint16_t> listen_ports = ResolveBroadcastListenPorts(config);
  targets.reserve(listen_ports.size() + bound_ports.size());
  for (const uint16_t p : listen_ports) {
    AppendUniqueNonZeroPort(p, seen, targets);
  }
  for (const uint16_t p : bound_ports) {
    AppendUniqueNonZeroPort(p, seen, targets);
  }
  return targets;
}

std::vector<base::NetworkEndpoint> ResolveBroadcastEndpoints(
    bool enable_broadcast, std::string_view target_host,
    std::span<const std::string> local_directed_broadcasts,
    std::span<const uint16_t> target_ports) {
  const std::vector<std::string> hosts =
      ResolveBroadcastDestinations(enable_broadcast, target_host, local_directed_broadcasts);
  std::vector<uint16_t> unique_ports;
  std::unordered_set<uint16_t> seen_ports;
  unique_ports.reserve(target_ports.size());
  for (const uint16_t p : target_ports) {
    AppendUniqueNonZeroPort(p, seen_ports, unique_ports);
  }

  std::vector<base::NetworkEndpoint> endpoints;
  endpoints.reserve(hosts.size() * unique_ports.size());
  for (const uint16_t port : unique_ports) {
    for (const std::string& host : hosts) {
      endpoints.push_back(base::NetworkEndpoint{.host = host, .port = port});
    }
  }
  return endpoints;
}

BroadcastServer::BroadcastServer(BroadcastServerConfig config,
                                 std::shared_ptr<base::TaskQueue> task_queue)
    : config_(std::move(config)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("broadcast-io")) {}

BroadcastServer::~BroadcastServer() {
  Stop();
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool BroadcastServer::Start(std::string local_service_id, uint16_t local_tcp_port,
                            PeerCallback cb) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_service_id_ = std::move(local_service_id);
    local_tcp_port_ = local_tcp_port;
    peer_callback_ = std::move(cb);
    peers_.clear();
  }

  const std::vector<uint16_t> listen_ports = ResolveBroadcastListenPorts(config_);
  std::vector<BoundSession> bound_sessions;
  bound_sessions.reserve(listen_ports.size());

  for (size_t idx = 0U; idx < listen_ports.size(); ++idx) {
    const uint16_t listen_port = listen_ports[idx];
    const uint16_t remote_port = (config_.target_port != 0U) ? config_.target_port : listen_port;

    base::TransportSessionConfig udp_cfg{};
    udp_cfg.type = base::TransportType::kUdp;
    udp_cfg.framing.enable_packet = false;
    udp_cfg.framing.enable_channel = false;
    udp_cfg.broadcast_flag = config_.enable_broadcast;
    udp_cfg.local_addr = base::NetworkEndpoint{.host = config_.bind_host, .port = listen_port};
    udp_cfg.remote_addr = base::NetworkEndpoint{.host = config_.target_host, .port = remote_port};

    auto session = std::make_shared<base::TransportSessionUdp2>(udp_cfg, task_queue_);
    session->SetObserver(weak_from_this());
    if (!session->Start()) {
      session->Close();
      session.reset();
      if (idx == 0U) {
        OPENPICO_LOG_ERROR("BroadcastServer failed to start primary UDP2 on {}:{}",
                           config_.bind_host, listen_port);
        for (auto& bound : bound_sessions) {
          if (bound.session != nullptr) {
            bound.session->Close();
          }
        }
        bound_sessions.clear();
        running_.store(false, std::memory_order_release);
        if (owns_task_queue_ && !task_queue_->IsCurrentThread()) {
          task_queue_->Stop();
        }
        return false;
      }

      OPENPICO_LOG_WARN(
          "BroadcastServer secondary UDP2 port {}:{} busy/unavailable; continuing with primary {}",
          config_.bind_host, listen_port, bound_sessions.front().bound_port);
      continue;
    }

    const uint16_t actual_port = session->LocalEndpoint().port;
    bound_sessions.push_back(BoundSession{
        .configured_port = listen_port,
        .bound_port = actual_port,
        .session = std::move(session),
    });
  }

  bool stopped_concurrently = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire)) {
      stopped_concurrently = true;
    } else {
      udp_sessions_ = std::move(bound_sessions);
    }
  }
  if (stopped_concurrently) {
    for (auto& bound : bound_sessions) {
      if (bound.session != nullptr) {
        bound.session->SetObserver({});
        bound.session->Close();
      }
    }
    return false;
  }

  SendBroadcastNow();
  ScheduleRepeatTask();
  return true;
}

void BroadcastServer::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  std::vector<BoundSession> sessions;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    repeat_timer_.Cancel();
    peers_.clear();
    peer_callback_ = nullptr;
    sessions = std::move(udp_sessions_);
    udp_sessions_.clear();
  }

  for (auto& entry : sessions) {
    if (entry.session != nullptr) {
      entry.session->Close();
      entry.session.reset();
    }
  }
  sessions.clear();

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

std::vector<DiscoveredPeer> BroadcastServer::SnapshotPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> result;
  result.reserve(peers_.size());
  for (const auto& [id, peer] : peers_) {
    (void)id;
    result.push_back(peer);
  }
  return result;
}

uint16_t BroadcastServer::BoundPort() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  if (udp_sessions_.empty() || udp_sessions_.front().session == nullptr) {
    return 0U;
  }
  return udp_sessions_.front().bound_port;
}

std::vector<uint16_t> BroadcastServer::BoundPorts() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<uint16_t> ports;
  ports.reserve(udp_sessions_.size());
  for (const auto& entry : udp_sessions_) {
    if (entry.session != nullptr && entry.bound_port != 0U) {
      ports.push_back(entry.bound_port);
    }
  }
  return ports;
}

bool BroadcastServer::SendBroadcastNow() {
  if (!running_.load(std::memory_order_acquire)) {
    return false;
  }

  std::string local_id;
  uint16_t local_port = 0;
  std::vector<BoundSession> sessions;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_id = local_service_id_;
    local_port = local_tcp_port_;
    sessions = udp_sessions_;
  }

  if (sessions.empty() || sessions.front().session == nullptr || local_id.empty() ||
      local_port == 0U) {
    return false;
  }

  std::vector<std::byte> wire = EncodeBroadcastMessage(local_id, local_port, config_.password);
  if (wire.empty()) {
    return false;
  }

  std::vector<uint16_t> bound_ports;
  bound_ports.reserve(sessions.size());
  for (const auto& entry : sessions) {
    if (entry.bound_port != 0U) {
      bound_ports.push_back(entry.bound_port);
    }
  }

  const std::vector<uint16_t> target_ports = ResolveBroadcastTargetPorts(config_, bound_ports);
  if (target_ports.empty()) {
    return false;
  }

  const bool use_multi_iface =
      config_.enable_broadcast && IsGlobalBroadcastTarget(config_.target_host);
  const std::vector<std::string> local_directed =
      use_multi_iface ? base::GetLocalBroadcastAddresses() : std::vector<std::string>{};
  const std::vector<base::NetworkEndpoint> endpoints = ResolveBroadcastEndpoints(
      config_.enable_broadcast, config_.target_host, local_directed, target_ports);

  const auto& primary_session = sessions.front().session;
  bool any_sent = false;
  for (const base::NetworkEndpoint& dest : endpoints) {
    std::shared_ptr<base::TransportSessionUdp2> tx_session = primary_session;
    for (const auto& entry : sessions) {
      if (entry.bound_port == dest.port && entry.session != nullptr) {
        tx_session = entry.session;
        break;
      }
    }
    if (tx_session != nullptr && tx_session->SendTo(dest, wire)) {
      any_sent = true;
    }
  }
  return any_sent;
}

void BroadcastServer::ProcessDatagramAt(std::span<const std::byte> datagram,
                                        std::string_view sender_ip, int64_t now_ms) {
  if (!IsValidIpv4Address(sender_ip)) {
    return;
  }

  std::string local_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_id = local_service_id_;
  }

  auto decoded = DecodeAndValidateBroadcastMessage(datagram, local_id, config_.password);
  if (!decoded.has_value()) {
    return;
  }

  DiscoveredPeer updated_peer{
      .method = "broadcast",
      .remote_id = decoded->id(),
      .ipv4 = std::string(sender_ip),
      .tcp_port = static_cast<uint16_t>(decoded->port()),
      .last_seen_ms = now_ms,
  };

  PeerCallback cb;
  std::vector<DiscoveredPeer> expired;
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(updated_peer.remote_id);
    if (it == peers_.end()) {
      const size_t max_peers =
          (config_.max_peers > 0U) ? config_.max_peers : kMaxBroadcastPeers;
      if (peers_.size() >= max_peers) {
        for (auto exp_it = peers_.begin(); exp_it != peers_.end();) {
          if (now_ms - exp_it->second.last_seen_ms > config_.peer_expiry_ms) {
            expired.push_back(exp_it->second);
            exp_it = peers_.erase(exp_it);
          } else {
            ++exp_it;
          }
        }
      }
      if (peers_.size() < max_peers) {
        peers_.emplace(updated_peer.remote_id, updated_peer);
        should_notify = true;
      } else {
        OPENPICO_LOG_DEBUG("BroadcastServer peer table full ({}); ignoring new peer {}",
                           max_peers, updated_peer.remote_id);
      }
    } else {
      const bool endpoint_changed =
          (it->second.ipv4 != updated_peer.ipv4 || it->second.tcp_port != updated_peer.tcp_port);
      it->second = updated_peer;
      should_notify = endpoint_changed;
    }
    if (should_notify || !expired.empty()) {
      cb = peer_callback_;
    }
  }

  if (cb != nullptr) {
    for (const DiscoveredPeer& peer : expired) {
      cb(peer, false);
    }
    if (should_notify) {
      cb(updated_peer, true);
    }
  }
}

void BroadcastServer::ExpirePeersAt(int64_t now_ms) {
  std::vector<DiscoveredPeer> expired;
  PeerCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = peers_.begin(); it != peers_.end();) {
      // Upstream ServiceListCheck (0x10016d8f8): expires when elapsed > 1500 (>= 1501 ms).
      if (now_ms - it->second.last_seen_ms > config_.peer_expiry_ms) {
        expired.push_back(it->second);
        it = peers_.erase(it);
      } else {
        ++it;
      }
    }
    if (!expired.empty()) {
      cb = peer_callback_;
    }
  }

  if (cb != nullptr) {
    for (const DiscoveredPeer& peer : expired) {
      cb(peer, false);
    }
  }
}

void BroadcastServer::OnReceiveData(uint8_t /*channel_id*/, std::vector<std::byte> payload,
                                    const base::NetworkEndpoint& peer) {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }
  ProcessDatagramAt(payload, peer.host, base::TimestampMs());
}

void BroadcastServer::OnClosed(int32_t /*transport_error_code*/, std::string_view /*reason*/) {}

void BroadcastServer::ScheduleRepeatTask() {
  if (!running_.load(std::memory_order_acquire) || task_queue_ == nullptr ||
      !task_queue_->IsRunning()) {
    return;
  }

  auto weak_self = weak_from_this();
  auto timer = task_queue_->PostDelayed(std::chrono::milliseconds(config_.tx_interval_ms),
                                        [weak_self]() {
                                          if (auto self = weak_self.lock()) {
                                            self->RunRepeatTask();
                                          }
                                        });
  std::lock_guard<std::mutex> lock(mutex_);
  if (running_.load(std::memory_order_acquire)) {
    repeat_timer_ = std::move(timer);
  } else {
    timer.Cancel();
  }
}

void BroadcastServer::RunRepeatTask() {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }
  SendBroadcastNow();
  ExpirePeersAt(base::TimestampMs());
  ScheduleRepeatTask();
}

}  // namespace openpico::protocol
