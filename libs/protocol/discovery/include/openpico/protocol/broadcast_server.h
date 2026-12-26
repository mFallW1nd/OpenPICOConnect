#pragma once

#include <array>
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

// Exact upstream BroadcastServer wire constants (WP-3 §2.1, broadcast_server.cpp) plus legacy
// PICO Connect v10.6 / companion discovery ports for seamless multi-generation headset discovery.
inline constexpr uint16_t kDefaultBroadcastPort = 61537U;          // 0xF061 (PICO Connect v20.6.7)
inline constexpr uint16_t kLegacyV106BroadcastPort = 61375U;       // PICO Connect v10.6 legacy
inline constexpr uint16_t kLegacyCompanionBroadcastPort = 61735U;  // PICO Connect v10.6 companion
inline constexpr std::array<uint16_t, 3> kDefaultBroadcastPorts = {
    kDefaultBroadcastPort,
    kLegacyV106BroadcastPort,
    kLegacyCompanionBroadcastPort,
};
inline constexpr std::string_view kBroadcastPassword =
    "PicoStreamingServiceDiscoveryBroadcast000";  // 41 ASCII bytes
inline constexpr uint32_t kDefaultBroadcastIntervalMs = 500U;
inline constexpr int64_t kDefaultBroadcastPeerExpiryMs = 1500;  // Expires at >= 1501 ms (0x5DD)
inline constexpr size_t kBroadcastRolePrefixLength = 3U;        // "xre" vs "hmd"
inline constexpr size_t kMaxBroadcastPeers = 128U;
inline constexpr size_t kMaxBroadcastDatagramBytes = 2048U;
inline constexpr size_t kMaxBroadcastServiceIdLength = 128U;

struct BroadcastServerConfig {
  uint16_t port = kDefaultBroadcastPort;
  // Multi-port discovery list (primary port first, secondary legacy ports bound best-effort).
  // Defaults to {61537, 61375, 61735}. When `port` is explicitly overridden away from 61537
  // (e.g. ephemeral 0 in tests) without modifying `ports`, only `port` is used.
  std::vector<uint16_t> ports{kDefaultBroadcastPorts.begin(), kDefaultBroadcastPorts.end()};
  std::string bind_host = "0.0.0.0";
  std::string target_host = "broadcast";
  uint16_t target_port = 0;            // 0 = use target_ports / configured/bound ports
  std::vector<uint16_t> target_ports;  // Optional explicit multi-port TX destinations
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

// Resolves ordered, deduplicated listen ports (index 0 = required primary, index >= 1 = secondary).
[[nodiscard]] std::vector<uint16_t> ResolveBroadcastListenPorts(
    const BroadcastServerConfig& config);

// Resolves ordered, deduplicated non-zero TX destination ports for one broadcast tick.
[[nodiscard]] std::vector<uint16_t> ResolveBroadcastTargetPorts(
    const BroadcastServerConfig& config, std::span<const uint16_t> bound_ports);

// Resolves the complete host x port destination endpoint list for one multi-port broadcast tick.
[[nodiscard]] std::vector<base::NetworkEndpoint> ResolveBroadcastEndpoints(
    bool enable_broadcast, std::string_view target_host,
    std::span<const std::string> local_directed_broadcasts, std::span<const uint16_t> target_ports);

// UDP2 multi-port broadcast discovery backend matching upstream ps_service::BroadcastServer
// with best-effort legacy PICO Connect v10.6 companion port compatibility.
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
  [[nodiscard]] std::vector<uint16_t> BoundPorts() const;
  bool SendBroadcastNow();

  // Deterministic helpers for unit tests (bypassing wall-clock sleeps).
  void ProcessDatagramAt(std::span<const std::byte> datagram, std::string_view sender_ip,
                         int64_t now_ms);
  void ExpirePeersAt(int64_t now_ms);

 private:
  struct BoundSession {
    uint16_t configured_port = 0U;
    uint16_t bound_port = 0U;
    std::shared_ptr<base::TransportSessionUdp2> session;
  };

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& peer) override;
  void OnClosed(int32_t transport_error_code, std::string_view reason) override;

  void ScheduleRepeatTask();
  void RunRepeatTask();

  BroadcastServerConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::vector<BoundSession> udp_sessions_;

  mutable std::mutex mutex_;
  std::string local_service_id_;
  uint16_t local_tcp_port_ = 0;
  PeerCallback peer_callback_;
  std::map<std::string, DiscoveredPeer> peers_;
  base::TaskQueue::TimerHandle repeat_timer_;

  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
