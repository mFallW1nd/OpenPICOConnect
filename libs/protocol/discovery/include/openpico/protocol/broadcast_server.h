#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "service_detector/broadcast_message.pb.h"

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/base/udp2_transport.h"
#include "openpico/protocol/discovery.h"

namespace openpico::protocol {

// Exact upstream BroadcastServer wire constants (WP-3 §2.1, broadcast_server.cpp).
inline constexpr uint16_t kDefaultBroadcastPort = 61537U;  // 0xF061
inline constexpr std::string_view kBroadcastPassword =
    "PicoStreamingServiceDiscoveryBroadcast000";  // 41 ASCII bytes
inline constexpr uint32_t kDefaultBroadcastIntervalMs = 500U;
inline constexpr int64_t kDefaultBroadcastPeerExpiryMs = 1500;  // Expires at >= 1501 ms (0x5DD)
inline constexpr size_t kBroadcastRolePrefixLength = 3U;        // "xre" vs "hmd"
inline constexpr size_t kMaxBroadcastPeers = 128U;

struct BroadcastServerConfig {
  uint16_t port = kDefaultBroadcastPort;
  std::string bind_host = "0.0.0.0";
  std::string target_host = "broadcast";
  uint16_t target_port = 0;  // 0 = use bound/configured port
  bool enable_broadcast = true;
  uint32_t tx_interval_ms = kDefaultBroadcastIntervalMs;
  int64_t peer_expiry_ms = kDefaultBroadcastPeerExpiryMs;
  size_t max_peers = kMaxBroadcastPeers;
  std::string password = std::string(kBroadcastPassword);
};

// Encodes RAW serialized ps_service::BroadcastMessage (zero magic/header bytes).
[[nodiscard]] std::vector<std::byte> EncodeBroadcastMessage(
    std::string_view service_id, uint16_t tcp_port,
    std::string_view password = kBroadcastPassword);

// Parses and validates a raw UDP datagram per BroadcastServer::NotifyReceiveData (0x10016c488):
//   1. Valid protobuf ps_service::BroadcastMessage
//   2. password == expected_password
//   3. port != 0 && port <= 65535
//   4. 3-character prefix role filter: remote_id.substr(0, 3) != local_service_id.substr(0, 3)
[[nodiscard]] std::optional<ps_service::BroadcastMessage> DecodeAndValidateBroadcastMessage(
    std::span<const std::byte> datagram, std::string_view local_service_id,
    std::string_view expected_password = kBroadcastPassword);

// Resolves the deduplicated list of UDP destination hosts for one broadcast tick.
// In broadcast mode (enable_broadcast && target_host is empty/"broadcast"/"0.0.0.0"/
// "255.255.255.255"), returns every unique valid directed IPv4 broadcast address from
// local_directed_broadcasts followed by "255.255.255.255" so LAN broadcasts bypass TUN VPNs.
// Otherwise returns {target_host} when non-empty.
[[nodiscard]] std::vector<std::string> ResolveBroadcastDestinations(
    bool enable_broadcast, std::string_view target_host,
    std::span<const std::string> local_directed_broadcasts);

// UDP2 broadcast discovery backend matching upstream ps_service::BroadcastServer.
class BroadcastServer : public IDiscoveryBackend,
                        public base::ITransportSessionObserver,
                        public std::enable_shared_from_this<BroadcastServer> {
 public:
  explicit BroadcastServer(BroadcastServerConfig config = {},
                           std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~BroadcastServer() override;

  [[nodiscard]] std::string_view MethodName() const override { return "broadcast"; }

  bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) override;
  void Stop() override;
  [[nodiscard]] std::vector<DiscoveredPeer> SnapshotPeers() const override;

  [[nodiscard]] uint16_t BoundPort() const noexcept;
  bool SendBroadcastNow();

  // Deterministic helpers for unit tests (bypassing wall-clock sleeps).
  void ProcessDatagramAt(std::span<const std::byte> datagram, std::string_view sender_ip,
                         int64_t now_ms);
  void ExpirePeersAt(int64_t now_ms);

 private:
  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& peer) override;
  void OnClosed(int32_t transport_error_code, std::string_view reason) override;

  void ScheduleRepeatTask();
  void RunRepeatTask();

  BroadcastServerConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::TransportSessionUdp2> udp_session_;

  mutable std::mutex mutex_;
  std::string local_service_id_;
  uint16_t local_tcp_port_ = 0;
  PeerCallback peer_callback_;
  std::map<std::string, DiscoveredPeer> peers_;
  base::TaskQueue::TimerHandle repeat_timer_;

  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
