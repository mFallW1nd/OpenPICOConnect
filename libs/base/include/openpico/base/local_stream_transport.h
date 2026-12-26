#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/framing.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"

namespace openpico::base {

// Resolves LocalStream endpoint name -> "/tmp/<name>" (matching upstream 0x4d5b8/0x45218).
// Preserves paths already starting with '/' to avoid double "/tmp//tmp/..." prefixing.
[[nodiscard]] std::string ResolveLocalStreamPath(std::string_view endpoint_name);

class TransportSessionLocalStream
    : public ITransportSession,
      public std::enable_shared_from_this<TransportSessionLocalStream> {
 public:
  static constexpr uint32_t kDefaultFirstPacketWatchdogMs = 2000U;

  TransportSessionLocalStream(std::shared_ptr<TaskQueue> task_queue,
                              boost::asio::local::stream_protocol::socket socket,
                              const TransportSessionConfig& config,
                              std::string socket_path);
  ~TransportSessionLocalStream() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kLocalStream; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;
  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;

 private:
  void ArmFirstPacketWatchdog();
  void StartAsyncRecv();
  void StartAsyncSend();
  void FailAndClose(int32_t error_code, std::string_view reason);

  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::local::stream_protocol::socket socket_;
  TransportSessionConfig config_;
  std::string socket_path_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  PacketParser parser_;
  std::vector<std::byte> recv_chunk_;

  std::mutex queue_mutex_;
  std::deque<std::vector<std::byte>> send_queue_;
  size_t queued_send_bytes_ = 0U;
  uint64_t send_drop_count_ = 0U;
  bool sending_ = false;

  boost::asio::steady_timer watchdog_timer_;
  uint64_t received_packets_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
};

class TransportServerLocalStream
    : public ITransportServer,
      public std::enable_shared_from_this<TransportServerLocalStream> {
 public:
  TransportServerLocalStream(const TransportServerConfig& config,
                             std::shared_ptr<TaskQueue> task_queue = nullptr);
  ~TransportServerLocalStream() override;

  bool Start(std::weak_ptr<ITransportServerObserver> observer) override;
  void Stop() override;
  [[nodiscard]] NetworkEndpoint BoundEndpoint() const override;

 private:
  void StartAccept();

  TransportServerConfig config_;
  std::string resolved_path_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::local::stream_protocol::acceptor acceptor_;
  boost::asio::steady_timer accept_backoff_timer_;
  uint64_t accept_error_count_ = 0U;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportServerObserver> observer_;
  std::atomic<bool> running_{false};
};

class TransportClientLocalStream
    : public ITransportClient,
      public std::enable_shared_from_this<TransportClientLocalStream> {
 public:
  TransportClientLocalStream(const TransportClientConfig& config,
                             std::shared_ptr<TaskQueue> task_queue = nullptr);
  ~TransportClientLocalStream() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kLocalStream; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;
  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;

 private:
  void StartAsyncRecv();
  void StartAsyncSend();
  void FailAndClose(int32_t error_code, std::string_view reason);

  TransportClientConfig config_;
  std::string resolved_path_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::local::stream_protocol::socket socket_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  PacketParser parser_;
  std::vector<std::byte> recv_chunk_;

  std::mutex queue_mutex_;
  std::deque<std::vector<std::byte>> send_queue_;
  size_t queued_send_bytes_ = 0U;
  uint64_t send_drop_count_ = 0U;
  bool sending_ = false;
  bool connected_ = false;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
};

}  // namespace openpico::base
