#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/framing.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/base/unique_handle.h"

namespace openpico::base {

// Verbatim-path Unix domain stream transport (TransportType::kDomain = 5).
// Supports configurable 0/1/4/5-byte raw framing (64 KiB chunked writes) AND
// bidirectional Linux SCM_RIGHTS file descriptor passing (sendmsg + MSG_NOSIGNAL,
// recvmsg + MSG_CMSG_CLOEXEC — fixing upstream macOS recvmsg omission, PIT-WIRE-05).
class TransportSessionDomain : public ITransportSession,
                               public std::enable_shared_from_this<TransportSessionDomain> {
 public:
  static constexpr size_t kRawSendChunkBytes = 64U * 1024U;

  TransportSessionDomain(std::shared_ptr<TaskQueue> task_queue,
                         boost::asio::local::stream_protocol::socket socket,
                         const TransportSessionConfig& config,
                         std::string socket_path);
  ~TransportSessionDomain() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kDomain; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;

  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;
  bool SendFd(int fd, std::span<const std::byte> payload) override;

 private:
  void StartRawAsyncRecv();
  static void FdRecvLoop(std::weak_ptr<TransportSessionDomain> weak_self, UniqueFd recv_fd,
                         std::stop_token stop_token);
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
  std::mutex send_mutex_;

  std::jthread fd_recv_thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
};

class TransportServerDomain : public ITransportServer,
                              public std::enable_shared_from_this<TransportServerDomain> {
 public:
  TransportServerDomain(const TransportServerConfig& config,
                        std::shared_ptr<TaskQueue> task_queue = nullptr);
  ~TransportServerDomain() override;

  bool Start(std::weak_ptr<ITransportServerObserver> observer) override;
  void Stop() override;
  [[nodiscard]] NetworkEndpoint BoundEndpoint() const override;

 private:
  void StartAccept();

  TransportServerConfig config_;
  std::string socket_path_;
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

class TransportClientDomain : public ITransportClient,
                              public std::enable_shared_from_this<TransportClientDomain> {
 public:
  TransportClientDomain(const TransportClientConfig& config,
                        std::shared_ptr<TaskQueue> task_queue = nullptr);
  ~TransportClientDomain() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kDomain; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;

  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;
  bool SendFd(int fd, std::span<const std::byte> payload) override;

 private:
  void StartRawAsyncRecv();
  static void FdRecvLoop(std::weak_ptr<TransportClientDomain> weak_self, UniqueFd recv_fd,
                         std::stop_token stop_token);
  void FailAndClose(int32_t error_code, std::string_view reason);

  TransportClientConfig config_;
  std::string socket_path_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::local::stream_protocol::socket socket_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  PacketParser parser_;
  std::vector<std::byte> recv_chunk_;
  std::mutex send_mutex_;

  std::jthread fd_recv_thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
};

}  // namespace openpico::base
