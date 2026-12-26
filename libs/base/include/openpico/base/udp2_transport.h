#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>

#include <boost/asio/ip/udp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"

namespace openpico::base {

// Raw IPv4 UDP transport matching upstream ps_base::TransportSessionUdp2 (WP-2 §3).
// Zero wire framing header; 1500-byte per-datagram recv buffer; SO_REUSEADDR & optional
// SO_BROADCAST (replaces empty/0.0.0.0/255.255.255.255 with global broadcast while preserving
// explicit directed subnet broadcast IPs such as 192.168.1.255).
class TransportSessionUdp2 : public ITransportSession,
                             public std::enable_shared_from_this<TransportSessionUdp2> {
 public:
  static constexpr size_t kMaxDatagramRecvBytes = 1500U;  // 0x5dc

  TransportSessionUdp2(const TransportSessionConfig& config,
                       std::shared_ptr<TaskQueue> task_queue = nullptr);
  ~TransportSessionUdp2() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kUdp; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;

  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;
  bool SendTo(const NetworkEndpoint& dest, std::span<const std::byte> payload) override;

 private:
  void StartAsyncRecv();

  TransportSessionConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::ip::udp::socket socket_;
  boost::asio::steady_timer recv_backoff_timer_;
  boost::asio::ip::udp::endpoint sender_endpoint_;
  std::array<std::byte, kMaxDatagramRecvBytes> recv_buf_{};

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  mutable std::mutex endpoint_mutex_;
  NetworkEndpoint local_endpoint_;
  NetworkEndpoint remote_endpoint_;

  std::atomic<bool> running_{false};
};

}  // namespace openpico::base
