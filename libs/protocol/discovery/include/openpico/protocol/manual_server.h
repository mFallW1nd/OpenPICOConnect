#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/task_queue.h"
#include "openpico/protocol/discovery.h"

namespace openpico::protocol {

// Exact upstream ManualServer constants (WP-3 §2.2, manual_server.cpp).
inline constexpr uint32_t kDefaultManualReadTimeoutMs = 1000U;
inline constexpr uint32_t kManualAcceptErrorBackoffMs = 50U;
inline constexpr int kManualListenBacklog = 128;  // 0x80
inline constexpr size_t kMaxManualLineBytes = 512U;
inline constexpr size_t kMaxManualPendingPeers = 64U;
inline constexpr size_t kMaxManualInflightSockets = 64U;

struct ManualDetectLine {
  std::string service_id;
  uint16_t tcp_port = 0;

  friend bool operator==(const ManualDetectLine&, const ManualDetectLine&) noexcept = default;
};

struct ManualServerConfig {
  std::string bind_host = "0.0.0.0";
  uint16_t bind_port = 0;  // Ephemeral port by default
  uint32_t read_timeout_ms = kDefaultManualReadTimeoutMs;
  size_t max_pending_peers = kMaxManualPendingPeers;
  size_t max_inflight_sockets = kMaxManualInflightSockets;
};

// Parses "<service_id> <tcp_port>\n" (optional trailing "\r\n" or "\n").
[[nodiscard]] std::optional<ManualDetectLine> ParseManualDetectLine(std::string_view line);

// TCP manual-IP discovery acceptor matching upstream ps_service::ManualServer.
class ManualServer : public IDiscoveryBackend,
                     public std::enable_shared_from_this<ManualServer> {
 public:
  explicit ManualServer(ManualServerConfig config = {},
                        std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~ManualServer() override;

  [[nodiscard]] std::string_view MethodName() const override { return "manual"; }

  bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) override;
  void Stop() override;
  [[nodiscard]] std::vector<DiscoveredPeer> SnapshotPeers() const override;

  // Drains and returns pending manually discovered peers (upstream ServiceList() semantics).
  [[nodiscard]] std::vector<DiscoveredPeer> DrainPendingPeers();

  // Bound ephemeral TCP port exported via ManualDetectInfoEvent (GetManualDetectPort 0x10016e780).
  [[nodiscard]] uint16_t GetManualDetectPort() const noexcept;

  // Deterministic helper for unit testing pending_peers_ cap without spinning 64+ TCP sockets.
  void RecordManualPeerForTest(const ManualDetectLine& parsed, const std::string& remote_ip,
                               int64_t now_ms);

 private:
  void StartAccept();
  void HandleAcceptedSocket(std::shared_ptr<boost::asio::ip::tcp::socket> socket);
  void RecordManualPeer(const ManualDetectLine& parsed, const std::string& remote_ip,
                        int64_t now_ms);

  ManualServerConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::steady_timer accept_backoff_timer_;

  mutable std::mutex mutex_;
  std::string local_service_id_;
  PeerCallback peer_callback_;
  std::map<std::string, DiscoveredPeer> pending_peers_;

  std::atomic<size_t> inflight_sockets_{0};
  std::atomic<uint16_t> bound_port_{0};
  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
