#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/framing.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"

namespace openpico::base {

// Exact upstream TCP3 timer defaults (WP-2 §2.4), overridable for deterministic unit tests.
struct Tcp3TimingConfig {
  uint32_t connect_timeout_ms = 5000U;
  uint32_t hello_peek_timeout_ms = 3000U;
  uint32_t hello_peek_retry_ms = 4U;
  uint32_t first_byte_watchdog_ms = 3500U;
  uint32_t recovery_window_ms = 5000U;
  uint32_t anti_flap_cooldown_ms = 3000U;
  uint32_t reconnect_attempt_timeout_ms = 500U;
  uint32_t reconnect_confirm_timeout_ms = 2000U;
  uint32_t server_rebind_poll_ms = 50U;
  uint32_t stats_flush_interval_ms = 1000U;
  int keepalive_idle_sec = 2;
  int keepalive_intvl_sec = 1;
  int keepalive_cnt = 3;
};

// Bounded TCP3 kernel send buffering to prevent multi-second Wi-Fi bufferbloat while
// preserving full RX buffering and responsive KeepAlive/RPC/Input delivery.
inline constexpr uint32_t kTcp3NotSentLowatBytes = 65536U;
inline constexpr uint32_t kTcp3DefaultSendBufferBytes = 262144U;
inline constexpr uint32_t kTcp3MinSendBufferBytes = 65536U;
inline constexpr uint32_t kTcp3MaxSendBufferBytes = 524288U;
inline constexpr size_t kTcp3MaxPendingSockets = 64U;
inline constexpr size_t kTcp3MaxControlQueueBytes = 4U * 1024U * 1024U;
inline constexpr size_t kTcp3MaxVideoQueueBytes = 16U * 1024U * 1024U;
inline constexpr size_t kTcp3MaxBatchFrames = 16U;
inline constexpr size_t kTcp3MaxBatchBuffers = kTcp3MaxBatchFrames * 2U;
inline constexpr size_t kTcp3MaxVideoBatchBytes = 256U * 1024U;
inline constexpr size_t kTcp3MaxControlBatchBytes = 256U * 1024U;

// Applies TCP_NODELAY, TCP_NOTSENT_LOWAT, bounded SO_SNDBUF, SO_RCVBUF, SO_KEEPALIVE, and DSCP.
void ApplyTcp3SocketOptions(int fd, bool is_ipv6, uint32_t send_buffer_bytes,
                            uint32_t recv_buffer_bytes, uint8_t dscp_tos,
                            const Tcp3TimingConfig& timing = {});

// Populates exact 40-byte TcpInfoSnapshot from Linux getsockopt(IPPROTO_TCP, TCP_INFO).
[[nodiscard]] bool PollLinuxTcpInfo(int fd, TcpInfoSnapshot* out_snapshot) noexcept;

class TransportSessionTcp3 : public ITransportSession,
                             public std::enable_shared_from_this<TransportSessionTcp3> {
 public:
  TransportSessionTcp3(std::shared_ptr<TaskQueue> task_queue,
                       boost::asio::ip::tcp::socket socket,
                       const TransportSessionConfig& config,
                       uint64_t reconnect_token,
                       const Tcp3TimingConfig& timing = {});
  ~TransportSessionTcp3() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kTcp; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;
  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;

  [[nodiscard]] size_t QueuedBytes() const override;
  [[nodiscard]] uint64_t OldestQueuedAgeMs() const override;
  size_t DropQueuedMedia(bool skip_front) override;
  bool PollTcpInfo(TcpInfoSnapshot* out_snapshot) const override;

  void SetTcpSendBufferSize(uint32_t bytes);
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t ReconnectToken() const noexcept { return reconnect_token_; }
  [[nodiscard]] uint64_t SocketGeneration() const noexcept {
    return socket_generation_.load(std::memory_order_acquire);
  }

  // Called by TransportServerTcp3 on PRC1 reconnect hello matching this session's token.
  void RebindSocket(boost::asio::ip::tcp::socket new_socket);

 private:
  void ApplySocketOptionsLocked();
  void StartAsyncRecv(uint64_t gen);
  void StartAsyncSend(uint64_t gen);
  void ArmFirstByteWatchdog();
  void TryRecoverFromNetworkError(const boost::system::error_code& ec, uint64_t gen);
  void FailAndClose(int32_t error_code, std::string_view reason);
  void PublishQueuedAtomicsLocked() noexcept;
  void RecalculateQueuedStatsLocked();
  void CloseSocketQuietly();
  void CloseSocketQuietlyLocked();

  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::ip::tcp::socket socket_;
  TransportSessionConfig config_;
  Tcp3TimingConfig timing_;
  uint64_t reconnect_token_ = 0;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  mutable std::mutex endpoint_mutex_;
  NetworkEndpoint local_endpoint_;
  NetworkEndpoint remote_endpoint_;

  PacketParser parser_;
  std::vector<std::byte> recv_chunk_;

  enum class ActiveSendLane : uint8_t {
    kNone = 0,
    kControl = 1,
    kVideo = 2,
  };

  struct InflightSendBatch {
    std::array<TcpPendingSend, kTcp3MaxBatchFrames> entries{};
    size_t count = 0U;
    size_t total_bytes = 0U;
    ActiveSendLane lane = ActiveSendLane::kNone;

    void Clear() noexcept {
      for (size_t i = 0U; i < count; ++i) {
        entries[i] = TcpPendingSend{};
      }
      count = 0U;
      total_bytes = 0U;
      lane = ActiveSendLane::kNone;
    }
  };

  mutable std::mutex queue_mutex_;
  std::deque<TcpPendingSend> control_send_queue_;
  std::deque<TcpPendingSend> video_send_queue_;
  size_t control_queued_bytes_ = 0U;
  size_t video_queued_bytes_ = 0U;
  size_t inflight_queued_bytes_ = 0U;
  int64_t inflight_oldest_video_ts_ms_ = 0;
  std::shared_ptr<InflightSendBatch> inflight_batch_pool_;
  std::shared_ptr<InflightSendBatch> active_inflight_batch_;
  uint64_t send_drop_count_ = 0U;
  bool sending_ = false;
  bool send_kick_pending_ = false;
  ActiveSendLane active_send_lane_ = ActiveSendLane::kNone;
  std::atomic<size_t> queued_bytes_{0};
  std::atomic<int64_t> oldest_queued_ts_ms_{0};

  boost::asio::steady_timer first_byte_timer_;
  boost::asio::steady_timer recovery_deadline_timer_;
  boost::asio::steady_timer rebind_confirm_timer_;

  mutable std::mutex fd_mutex_;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
  std::atomic<uint64_t> socket_generation_{1};
  std::atomic<int> native_fd_{-1};
  uint64_t total_recv_bytes_ = 0;
  std::atomic<bool> recovering_{false};
  int64_t recovery_started_ms_ = 0;
  int64_t last_recovery_confirm_ms_ = 0;
  uint32_t remaining_recovery_budget_ms_ = 0;
};

class TransportServerTcp3 : public ITransportServer,
                            public std::enable_shared_from_this<TransportServerTcp3> {
 public:
  TransportServerTcp3(const TransportServerConfig& config,
                      std::shared_ptr<TaskQueue> task_queue = nullptr,
                      const Tcp3TimingConfig& timing = {});
  ~TransportServerTcp3() override;

  bool Start(std::weak_ptr<ITransportServerObserver> observer) override;
  void Stop() override;
  [[nodiscard]] NetworkEndpoint BoundEndpoint() const override;

 private:
  struct PendingSocketGuard;
  void StartAccept();
  void HandleAcceptedSocket(std::shared_ptr<boost::asio::ip::tcp::socket> socket,
                            std::shared_ptr<PendingSocketGuard> pending_guard);
  void PeekReconnectHello(std::shared_ptr<boost::asio::ip::tcp::socket> socket,
                          std::shared_ptr<std::array<std::byte, 17>> peek_buf,
                          std::shared_ptr<boost::asio::steady_timer> deadline_timer,
                          std::shared_ptr<boost::asio::steady_timer> retry_timer,
                          std::shared_ptr<std::atomic<bool>> finished,
                          std::shared_ptr<PendingSocketGuard> pending_guard);
  void DrainReconnectHello(std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token,
                           size_t prefix_len, std::shared_ptr<PendingSocketGuard> pending_guard);
  void DispatchAfterHello(std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token);
  void CreateTransportSession(std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token);
  void PruneExpiredSessionsLocked();

  TransportServerConfig config_;
  Tcp3TimingConfig timing_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::steady_timer accept_backoff_timer_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportServerObserver> observer_;

  mutable std::mutex endpoint_mutex_;
  NetworkEndpoint bound_endpoint_;

  std::mutex sessions_mutex_;
  std::map<uint64_t, std::weak_ptr<TransportSessionTcp3>> sessions_by_token_;
  std::atomic<size_t> pending_sockets_{0};
  uint64_t accept_error_count_ = 0U;
  uint64_t pending_reject_count_ = 0U;
  std::atomic<bool> running_{false};
};

class TransportClientTcp3 : public ITransportClient,
                            public std::enable_shared_from_this<TransportClientTcp3> {
 public:
  TransportClientTcp3(const TransportClientConfig& config,
                      std::shared_ptr<TaskQueue> task_queue = nullptr,
                      const Tcp3TimingConfig& timing = {});
  ~TransportClientTcp3() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kTcp; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;
  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;

  [[nodiscard]] size_t QueuedBytes() const override;
  [[nodiscard]] uint64_t OldestQueuedAgeMs() const override;
  size_t DropQueuedMedia(bool skip_front) override;
  bool PollTcpInfo(TcpInfoSnapshot* out_snapshot) const override;

  void SetTcpSendBufferSize(uint32_t bytes);
  [[nodiscard]] uint64_t ReconnectToken() const noexcept { return reconnect_token_; }
  [[nodiscard]] bool IsReconnecting() const noexcept {
    return reconnecting_.load(std::memory_order_acquire);
  }

  // Deterministic fault injection for loopback PRC1 reconnect verification tests.
  void SimulateSocketDropForTest();

 private:
  static uint64_t GenerateNonZeroToken();
  void EnqueueReconnectHelloLocked();
  void ApplySocketOptionsLocked();
  void HandleInitialConnect(const boost::system::error_code& ec, uint64_t gen);
  void StartAsyncRecv(uint64_t gen);
  void StartAsyncSend(uint64_t gen);
  void TryRecoverFromNetworkError(const boost::system::error_code& ec, uint64_t gen);
  void AttemptReconnect();
  void HandleReconnectConnect(const boost::system::error_code& ec, uint64_t gen);
  void FailAndClose(int32_t error_code, std::string_view reason);
  void PublishQueuedAtomicsLocked() noexcept;
  void RecalculateQueuedStatsLocked();
  void CloseSocketQuietly();
  void CloseSocketQuietlyLocked();

  TransportClientConfig config_;
  Tcp3TimingConfig timing_;
  bool owns_task_queue_ = false;
  std::shared_ptr<TaskQueue> task_queue_;
  boost::asio::strand<boost::asio::any_io_executor> strand_;
  boost::asio::ip::tcp::socket socket_;
  boost::asio::ip::tcp::endpoint remote_asio_endpoint_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  mutable std::mutex endpoint_mutex_;
  NetworkEndpoint local_endpoint_;
  NetworkEndpoint remote_endpoint_;

  PacketParser parser_;
  std::vector<std::byte> recv_chunk_;

  enum class ActiveSendLane : uint8_t {
    kNone = 0,
    kControl = 1,
    kVideo = 2,
  };

  struct InflightSendBatch {
    std::array<TcpPendingSend, kTcp3MaxBatchFrames> entries{};
    size_t count = 0U;
    size_t total_bytes = 0U;
    ActiveSendLane lane = ActiveSendLane::kNone;

    void Clear() noexcept {
      for (size_t i = 0U; i < count; ++i) {
        entries[i] = TcpPendingSend{};
      }
      count = 0U;
      total_bytes = 0U;
      lane = ActiveSendLane::kNone;
    }
  };

  mutable std::mutex queue_mutex_;
  std::deque<TcpPendingSend> control_send_queue_;
  std::deque<TcpPendingSend> video_send_queue_;
  size_t control_queued_bytes_ = 0U;
  size_t video_queued_bytes_ = 0U;
  size_t inflight_queued_bytes_ = 0U;
  int64_t inflight_oldest_video_ts_ms_ = 0;
  std::shared_ptr<InflightSendBatch> inflight_batch_pool_;
  std::shared_ptr<InflightSendBatch> active_inflight_batch_;
  uint64_t send_drop_count_ = 0U;
  bool sending_ = false;
  bool send_kick_pending_ = false;
  ActiveSendLane active_send_lane_ = ActiveSendLane::kNone;
  std::atomic<size_t> queued_bytes_{0};
  std::atomic<int64_t> oldest_queued_ts_ms_{0};

  boost::asio::steady_timer connect_timer_;
  boost::asio::steady_timer recovery_deadline_timer_;
  boost::asio::steady_timer reconnect_attempt_timer_;
  boost::asio::steady_timer reconnect_confirm_timer_;

  mutable std::mutex fd_mutex_;
  uint64_t reconnect_token_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
  std::atomic<bool> reconnecting_{false};
  bool connected_once_ = false;
  std::atomic<bool> socket_connected_{false};
  std::atomic<uint64_t> socket_generation_{0};
  std::atomic<int> native_fd_{-1};
  int64_t recovery_started_ms_ = 0;
  int64_t last_recovery_confirm_ms_ = 0;
  uint32_t remaining_recovery_budget_ms_ = 0;
};

}  // namespace openpico::base
