#include "openpico/base/tcp3_transport.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <limits>
#include <random>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/socket_base.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::base {
namespace {

constexpr size_t kTcpRecvChunkBytes = 64U * 1024U;
constexpr size_t kReconnectNoChannelMaxPayloadBytes = 256U;
constexpr int kTcpListenBacklog = 128;
constexpr int kTcpAcceptBackoffMs = 50;

bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 64U) == 0U;
}

uint32_t ClampTcp3SendBufferBytes(uint32_t requested) noexcept {
  if (requested == 0U) {
    return kTcp3DefaultSendBufferBytes;
  }
  return std::clamp(requested, kTcp3MinSendBufferBytes, kTcp3MaxSendBufferBytes);
}

size_t QueryLinuxTcpOutQueueBytes(int fd) noexcept {
  if (fd < 0) {
    return 0U;
  }
#ifdef TIOCOUTQ
  int unsent = 0;
  if (::ioctl(fd, TIOCOUTQ, &unsent) == 0 && unsent > 0) {
    return static_cast<size_t>(unsent);
  }
#endif
  return 0U;
}

void PruneCompletedFrontLocked(std::deque<TcpPendingSend>& queue) {
  while (!queue.empty()) {
    const auto& front = queue.front();
    if (front.wire_bytes == nullptr || front.sent_offset >= front.wire_bytes->size()) {
      queue.pop_front();
      continue;
    }
    break;
  }
}

NetworkEndpoint FromAsioEndpoint(const boost::asio::ip::tcp::endpoint& ep) {
  return NetworkEndpoint{
      .host = ep.address().to_string(),
      .port = ep.port(),
  };
}

}  // namespace

void ApplyTcp3SocketOptions(int fd, bool is_ipv6, uint32_t send_buffer_bytes,
                            uint32_t recv_buffer_bytes, uint8_t dscp_tos,
                            const Tcp3TimingConfig& timing) {
  if (fd < 0) {
    return;
  }

  const int one = 1;
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  const int clamped_snd = static_cast<int>(ClampTcp3SendBufferBytes(send_buffer_bytes));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &clamped_snd, sizeof(clamped_snd));

#ifdef TCP_NOTSENT_LOWAT
  const int notsent_lowat = static_cast<int>(kTcp3NotSentLowatBytes);
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &notsent_lowat, sizeof(notsent_lowat));
#endif

  if (recv_buffer_bytes > 0) {
    const uint32_t max_int = static_cast<uint32_t>(std::numeric_limits<int>::max());
    const int clamped = static_cast<int>(std::min<uint32_t>(recv_buffer_bytes, max_int));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &clamped, sizeof(clamped));
  }

  (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  const int idle = timing.keepalive_idle_sec;
  const int intvl = timing.keepalive_intvl_sec;
  const int cnt = timing.keepalive_cnt;
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));

  const int tos = static_cast<int>(dscp_tos);
  if (is_ipv6) {
    (void)::setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof(tos));
  } else {
    (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
  }
}

bool PollLinuxTcpInfo(int fd, TcpInfoSnapshot* out_snapshot) noexcept {
  if (out_snapshot == nullptr) {
    return false;
  }
  *out_snapshot = TcpInfoSnapshot{};
  if (fd < 0) {
    return false;
  }
  struct tcp_info info{};
  socklen_t len = sizeof(info);
  if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) != 0) {
    return false;
  }
  out_snapshot->valid = 1U;
  out_snapshot->rtt_us = info.tcpi_rtt;
  const uint64_t mss = info.tcpi_snd_mss > 0 ? static_cast<uint64_t>(info.tcpi_snd_mss) : 1460ULL;
  const uint64_t inflight = static_cast<uint64_t>(info.tcpi_unacked) * mss;
  out_snapshot->bytes_in_flight = static_cast<uint32_t>(
      std::min<uint64_t>(inflight, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  out_snapshot->bytes_sent = info.tcpi_bytes_sent;
  const uint64_t cwnd = static_cast<uint64_t>(info.tcpi_snd_cwnd) * mss;
  out_snapshot->cwnd_bytes = static_cast<uint32_t>(
      std::min<uint64_t>(cwnd, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  out_snapshot->snd_wnd_bytes = info.tcpi_snd_wnd;
  out_snapshot->bytes_retrans = static_cast<uint32_t>(
      std::min<uint64_t>(info.tcpi_bytes_retrans,
                         static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  out_snapshot->retrans_timeouts = static_cast<uint32_t>(info.tcpi_retransmits);
  return true;
}

// -----------------------------------------------------------------------------
// TransportSessionTcp3
// -----------------------------------------------------------------------------

TransportSessionTcp3::TransportSessionTcp3(std::shared_ptr<TaskQueue> task_queue,
                                           boost::asio::ip::tcp::socket socket,
                                           const TransportSessionConfig& config,
                                           uint64_t reconnect_token,
                                           const Tcp3TimingConfig& timing)
    : task_queue_(std::move(task_queue)),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(std::move(socket)),
      config_(config),
      timing_(timing),
      reconnect_token_(reconnect_token),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kTcpRecvChunkBytes),
      first_byte_timer_(strand_),
      recovery_deadline_timer_(strand_),
      rebind_confirm_timer_(strand_),
      remaining_recovery_budget_ms_(timing.recovery_window_ms) {
  config_.framing.enable_packet = true;
  boost::system::error_code ec;
  if (socket_.is_open()) {
    native_fd_.store(socket_.native_handle(), std::memory_order_release);
    const auto loc = socket_.local_endpoint(ec);
    if (!ec) {
      local_endpoint_ = FromAsioEndpoint(loc);
    }
    ec.clear();
    const auto rem = socket_.remote_endpoint(ec);
    if (!ec) {
      remote_endpoint_ = FromAsioEndpoint(rem);
    }
  }
}

TransportSessionTcp3::~TransportSessionTcp3() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  CloseSocketQuietly();
}

NetworkEndpoint TransportSessionTcp3::LocalEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return local_endpoint_;
}

NetworkEndpoint TransportSessionTcp3::RemoteEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return remote_endpoint_;
}

void TransportSessionTcp3::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionTcp3::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (closed_.load(std::memory_order_acquire)) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    self->ApplySocketOptionsLocked();
    self->ArmFirstByteWatchdog();
    const uint64_t gen = self->socket_generation_.load(std::memory_order_acquire);
    self->StartAsyncRecv(gen);
    self->StartAsyncSend(gen);
  });
  return true;
}

void TransportSessionTcp3::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    first_byte_timer_.cancel();
    recovery_deadline_timer_.cancel();
    rebind_confirm_timer_.cancel();
    CloseSocketQuietly();
    return;
  }
  if (!task_queue_->IsCurrentThread()) {
    auto self = weak_from_this().lock();
    bool closed_on_strand = false;
    if (self != nullptr) {
      auto weak_self = weak_from_this();
      auto done = std::make_shared<std::promise<void>>();
      auto fut = done->get_future();
      boost::asio::post(strand_, [weak_self, done]() {
        if (auto locked = weak_self.lock()) {
          locked->first_byte_timer_.cancel();
          locked->recovery_deadline_timer_.cancel();
          locked->rebind_confirm_timer_.cancel();
          locked->CloseSocketQuietly();
          std::lock_guard<std::mutex> lock(locked->queue_mutex_);
          locked->control_send_queue_.clear();
          locked->video_send_queue_.clear();
          locked->sending_ = false;
          locked->active_send_lane_ = ActiveSendLane::kNone;
          locked->UpdateQueuedStatsLocked();
        }
        done->set_value();
      });
      closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
    }
    if (!closed_on_strand) {
      first_byte_timer_.cancel();
      recovery_deadline_timer_.cancel();
      rebind_confirm_timer_.cancel();
      CloseSocketQuietly();
      std::lock_guard<std::mutex> lock(queue_mutex_);
      control_send_queue_.clear();
      video_send_queue_.clear();
      sending_ = false;
      active_send_lane_ = ActiveSendLane::kNone;
      UpdateQueuedStatsLocked();
    }
    return;
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->first_byte_timer_.cancel();
    self->recovery_deadline_timer_.cancel();
    self->rebind_confirm_timer_.cancel();
    self->CloseSocketQuietly();
    std::lock_guard<std::mutex> lock(self->queue_mutex_);
    self->control_send_queue_.clear();
    self->video_send_queue_.clear();
    self->sending_ = false;
    self->active_send_lane_ = ActiveSendLane::kNone;
    self->UpdateQueuedStatsLocked();
  });
}

bool TransportSessionTcp3::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                    const TransportMediaMetadata& meta) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }

  // Drop droppable video while waiting for PRC1 socket recovery so rebind never blasts stale video.
  if (recovering_.load(std::memory_order_acquire) && meta.media_type == 2U && meta.droppable &&
      !meta.is_closed_rap) {
    return false;
  }

  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  const size_t framed_len = framed.size();

  TcpPendingSend pending{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(std::move(framed)),
      .sent_offset = 0,
      .enqueue_ts_ms = TimestampMs(),
      .channel = channel_id,
      .media_metadata = meta,
  };

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (meta.media_type == 2U) {
      if (framed_len > kTcp3MaxVideoQueueBytes ||
          video_queued_bytes_ > kTcp3MaxVideoQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 session video queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              video_queued_bytes_, framed_len, kTcp3MaxVideoQueueBytes, drop_n);
        }
        return false;
      }
      video_send_queue_.push_back(std::move(pending));
    } else {
      if (framed_len > kTcp3MaxControlQueueBytes ||
          control_queued_bytes_ > kTcp3MaxControlQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 session control queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              control_queued_bytes_, framed_len, kTcp3MaxControlQueueBytes, drop_n);
        }
        return false;
      }
      control_send_queue_.push_back(std::move(pending));
    }
    UpdateQueuedStatsLocked();
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->recovering_.load(std::memory_order_acquire)) {
      return;
    }
    self->StartAsyncSend(self->socket_generation_.load(std::memory_order_acquire));
  });
  return true;
}

size_t TransportSessionTcp3::QueuedBytes() const {
  const size_t userspace_bytes = queued_bytes_.load(std::memory_order_acquire);
  if (closed_.load(std::memory_order_acquire)) {
    return userspace_bytes;
  }
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  const int fd = native_fd_.load(std::memory_order_acquire);
  return userspace_bytes + QueryLinuxTcpOutQueueBytes(fd);
}

uint64_t TransportSessionTcp3::OldestQueuedAgeMs() const {
  const int64_t oldest = oldest_queued_ts_ms_.load(std::memory_order_acquire);
  if (oldest <= 0) {
    return 0;
  }
  const int64_t diff = TimestampMs() - oldest;
  return diff > 0 ? static_cast<uint64_t>(diff) : 0U;
}

size_t TransportSessionTcp3::DropQueuedMedia(bool skip_front) {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  const bool video_front_active =
      (sending_ && active_send_lane_ == ActiveSendLane::kVideo) ||
      (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0);
  const bool effective_skip = skip_front || video_front_active;
  const auto res =
      ::openpico::base::DropQueuedMedia(video_send_queue_, effective_skip, TimestampMs());
  UpdateQueuedStatsLocked();
  return static_cast<size_t>(res.dropped_packets);
}

bool TransportSessionTcp3::PollTcpInfo(TcpInfoSnapshot* out_snapshot) const {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  return PollLinuxTcpInfo(native_fd_.load(std::memory_order_acquire), out_snapshot);
}

void TransportSessionTcp3::SetTcpSendBufferSize(uint32_t bytes) {
  if (bytes == 0 || bytes > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return;
  }
  const uint32_t clamped = ClampTcp3SendBufferBytes(bytes);
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clamped]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->config_.send_buffer_bytes = clamped;
    std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
    const int fd = self->native_fd_.load(std::memory_order_acquire);
    if (fd >= 0) {
      const int val = static_cast<int>(clamped);
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
#ifdef TCP_NOTSENT_LOWAT
      const int lowat = static_cast<int>(kTcp3NotSentLowatBytes);
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif
    }
  });
}

void TransportSessionTcp3::RebindSocket(boost::asio::ip::tcp::socket new_socket) {
  auto sock_holder = std::make_shared<boost::asio::ip::tcp::socket>(std::move(new_socket));
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, sock_holder]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      boost::system::error_code ec;
      sock_holder->close(ec);
      return;
    }

    const uint64_t new_gen = self->socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    {
      std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
      self->CloseSocketQuietlyLocked();
      self->socket_ = std::move(*sock_holder);
      self->native_fd_.store(self->socket_.is_open() ? self->socket_.native_handle() : -1,
                             std::memory_order_release);
    }

    boost::system::error_code ec;
    const auto loc = self->socket_.local_endpoint(ec);
    if (!ec) {
      std::lock_guard<std::mutex> lock(self->endpoint_mutex_);
      self->local_endpoint_ = FromAsioEndpoint(loc);
    }
    ec.clear();
    const auto rem = self->socket_.remote_endpoint(ec);
    if (!ec) {
      std::lock_guard<std::mutex> lock(self->endpoint_mutex_);
      self->remote_endpoint_ = FromAsioEndpoint(rem);
    }

    self->ApplySocketOptionsLocked();
    self->parser_.Reset();

    {
      std::lock_guard<std::mutex> lock(self->queue_mutex_);
      // Drop any torn front frame so wire boundaries remain clean after rebind.
      if (!self->control_send_queue_.empty() &&
          self->control_send_queue_.front().sent_offset > 0) {
        self->control_send_queue_.pop_front();
      }
      if (!self->video_send_queue_.empty() && self->video_send_queue_.front().sent_offset > 0) {
        self->video_send_queue_.pop_front();
      }
      self->sending_ = false;
      self->active_send_lane_ = ActiveSendLane::kNone;
      self->UpdateQueuedStatsLocked();
    }

    const bool was_recovering = self->recovering_.exchange(false, std::memory_order_acq_rel);
    self->recovery_deadline_timer_.cancel();
    self->rebind_confirm_timer_.cancel();

    if (was_recovering) {
      const int64_t now_ms = TimestampMs();
      const int64_t elapsed = std::max<int64_t>(0, now_ms - self->recovery_started_ms_);
      if (elapsed >= static_cast<int64_t>(self->remaining_recovery_budget_ms_)) {
        self->remaining_recovery_budget_ms_ = 0U;
      } else {
        self->remaining_recovery_budget_ms_ -= static_cast<uint32_t>(elapsed);
      }
      self->last_recovery_confirm_ms_ = now_ms;
      std::shared_ptr<ITransportSessionObserver> obs;
      {
        std::lock_guard<std::mutex> lock(self->observer_mutex_);
        obs = self->observer_.lock();
      }
      if (obs != nullptr) {
        obs->OnRecovered();
      }
    }

    self->StartAsyncRecv(new_gen);
    self->StartAsyncSend(new_gen);
  });
}

void TransportSessionTcp3::ApplySocketOptionsLocked() {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  if (!socket_.is_open()) {
    return;
  }
  boost::system::error_code ec;
  const auto ep = socket_.local_endpoint(ec);
  const bool is_ipv6 = !ec && ep.address().is_v6();
  ApplyTcp3SocketOptions(socket_.native_handle(), is_ipv6, config_.send_buffer_bytes,
                         config_.recv_buffer_bytes, config_.dscp_tos, timing_);
}

void TransportSessionTcp3::ArmFirstByteWatchdog() {
  const uint32_t watchdog_ms = config_.first_data_watchdog_ms > 0
                                   ? config_.first_data_watchdog_ms
                                   : timing_.first_byte_watchdog_ms;
  if (watchdog_ms == 0) {
    return;
  }
  first_byte_timer_.expires_after(std::chrono::milliseconds(watchdog_ms));
  auto weak_self = weak_from_this();
  first_byte_timer_.async_wait([weak_self](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || ec || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    if (self->total_recv_bytes_ == 0) {
      OPENPICO_LOG_WARN("TCP3 session receive no byte after {} ms",
                        self->timing_.first_byte_watchdog_ms);
      self->FailAndClose(kWatchdogNoDataErrorCode, "receive no byte after 3.5 seconds");
    }
  });
}

void TransportSessionTcp3::StartAsyncRecv(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open() || gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      boost::asio::bind_executor(
          strand_, [weak_self, gen](const boost::system::error_code& ec, size_t bytes_recvd) {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire) ||
                gen != self->socket_generation_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              self->TryRecoverFromNetworkError(ec, gen);
              return;
            }
            if (bytes_recvd > 0) {
              if (self->total_recv_bytes_ == 0) {
                self->first_byte_timer_.cancel();
              }
              self->total_recv_bytes_ += bytes_recvd;

              std::shared_ptr<ITransportSessionObserver> obs;
              {
                std::lock_guard<std::mutex> lock(self->observer_mutex_);
                obs = self->observer_.lock();
              }
              const NetworkEndpoint peer = self->RemoteEndpoint();
              const bool ok = self->parser_.Feed(
                  std::span<const std::byte>(self->recv_chunk_.data(), bytes_recvd),
                  [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
                    if (obs != nullptr) {
                      std::vector<std::byte> copy(payload.begin(), payload.end());
                      obs->OnReceiveData(ch, std::move(copy), peer);
                    }
                  });
              if (!ok) {
                self->FailAndClose(EINVAL, "TCP3 framing parse error");
                return;
              }
            }
            self->StartAsyncRecv(gen);
          }));
}

void TransportSessionTcp3::StartAsyncSend(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      recovering_.load(std::memory_order_acquire) || !socket_.is_open() ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  std::shared_ptr<std::vector<std::byte>> buf;
  size_t offset = 0;
  size_t remaining = 0;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (sending_) {
      return;
    }
    PruneCompletedFrontLocked(control_send_queue_);
    PruneCompletedFrontLocked(video_send_queue_);

    ActiveSendLane chosen_lane = ActiveSendLane::kNone;
    if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0) {
      chosen_lane = ActiveSendLane::kControl;
    } else if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0) {
      chosen_lane = ActiveSendLane::kVideo;
    } else if (!control_send_queue_.empty()) {
      chosen_lane = ActiveSendLane::kControl;
    } else if (!video_send_queue_.empty()) {
      chosen_lane = ActiveSendLane::kVideo;
    }

    UpdateQueuedStatsLocked();
    if (chosen_lane == ActiveSendLane::kNone) {
      return;
    }
    const auto& front = (chosen_lane == ActiveSendLane::kControl) ? control_send_queue_.front()
                                                                  : video_send_queue_.front();
    sending_ = true;
    active_send_lane_ = chosen_lane;
    buf = front.wire_bytes;
    offset = front.sent_offset;
    remaining = buf->size() - offset;
  }

  auto weak_self = weak_from_this();
  socket_.async_write_some(
      boost::asio::buffer(buf->data() + offset, remaining),
      boost::asio::bind_executor(
          strand_, [weak_self, buf, gen](const boost::system::error_code& ec, size_t bytes_sent) {
            auto self = weak_self.lock();
            if (!self || gen != self->socket_generation_.load(std::memory_order_acquire)) {
              return;
            }
            if (!self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              {
                std::lock_guard<std::mutex> lock(self->queue_mutex_);
                self->sending_ = false;
                self->active_send_lane_ = ActiveSendLane::kNone;
              }
              self->TryRecoverFromNetworkError(ec, gen);
              return;
            }

            {
              std::lock_guard<std::mutex> lock(self->queue_mutex_);
              auto& lane = (self->active_send_lane_ == ActiveSendLane::kControl)
                               ? self->control_send_queue_
                               : self->video_send_queue_;
              self->sending_ = false;
              self->active_send_lane_ = ActiveSendLane::kNone;
              if (!lane.empty() && lane.front().wire_bytes == buf) {
                auto& front = lane.front();
                front.sent_offset += bytes_sent;
                if (front.sent_offset >= front.wire_bytes->size()) {
                  lane.pop_front();
                }
              }
              self->UpdateQueuedStatsLocked();
            }
            self->StartAsyncSend(gen);
          }));
}

void TransportSessionTcp3::TryRecoverFromNetworkError(const boost::system::error_code& ec,
                                                      uint64_t gen) {
  if (gen != socket_generation_.load(std::memory_order_acquire) ||
      closed_.load(std::memory_order_acquire)) {
    return;
  }
  if (reconnect_token_ == 0 || !IsTransientNetworkError(ec, /*is_client=*/false)) {
    FailAndClose(ec.value(), ec.message());
    return;
  }
  if (recovering_.load(std::memory_order_acquire)) {
    return;
  }

  const int64_t now_ms = TimestampMs();
  if (last_recovery_confirm_ms_ == 0 ||
      (now_ms - last_recovery_confirm_ms_) >= static_cast<int64_t>(timing_.anti_flap_cooldown_ms)) {
    remaining_recovery_budget_ms_ = timing_.recovery_window_ms;
  }
  if (remaining_recovery_budget_ms_ == 0U) {
    FailAndClose(ec.value(), "TCP3 recovery budget exhausted");
    return;
  }

  recovering_.store(true, std::memory_order_release);
  recovery_started_ms_ = now_ms;
  CloseSocketQuietly();

  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    if (auto obs = observer_.lock()) {
      obs->OnRecovering(remaining_recovery_budget_ms_);
    }
  }

  recovery_deadline_timer_.expires_after(std::chrono::milliseconds(remaining_recovery_budget_ms_));
  auto weak_self = weak_from_this();
  recovery_deadline_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
    auto self = weak_self.lock();
    if (!self || timer_ec || !self->recovering_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    self->FailAndClose(ETIMEDOUT, "TCP3 server recovery window expired");
  });
}

void TransportSessionTcp3::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  first_byte_timer_.cancel();
  recovery_deadline_timer_.cancel();
  rebind_confirm_timer_.cancel();
  CloseSocketQuietly();

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

void TransportSessionTcp3::UpdateQueuedStatsLocked() {
  size_t control_total = 0;
  for (const auto& entry : control_send_queue_) {
    if (entry.wire_bytes != nullptr && entry.wire_bytes->size() > entry.sent_offset) {
      control_total += (entry.wire_bytes->size() - entry.sent_offset);
    }
  }
  size_t video_total = 0;
  for (const auto& entry : video_send_queue_) {
    if (entry.wire_bytes != nullptr && entry.wire_bytes->size() > entry.sent_offset) {
      video_total += (entry.wire_bytes->size() - entry.sent_offset);
    }
  }
  control_queued_bytes_ = control_total;
  video_queued_bytes_ = video_total;
  queued_bytes_.store(control_total + video_total, std::memory_order_release);
  const int64_t oldest_video_ts =
      video_send_queue_.empty() ? 0 : video_send_queue_.front().enqueue_ts_ms;
  oldest_queued_ts_ms_.store(oldest_video_ts, std::memory_order_release);
}

void TransportSessionTcp3::CloseSocketQuietlyLocked() {
  native_fd_.store(-1, std::memory_order_release);
  if (socket_.is_open()) {
    boost::system::error_code ec;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }
}

void TransportSessionTcp3::CloseSocketQuietly() {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  CloseSocketQuietlyLocked();
}

// -----------------------------------------------------------------------------
// TransportServerTcp3
// -----------------------------------------------------------------------------

struct TransportServerTcp3::PendingSocketGuard {
  explicit PendingSocketGuard(std::atomic<size_t>* counter) noexcept : counter_(counter) {
    if (counter_ != nullptr) {
      counter_->fetch_add(1U, std::memory_order_acq_rel);
    }
  }
  ~PendingSocketGuard() {
    if (counter_ != nullptr) {
      counter_->fetch_sub(1U, std::memory_order_acq_rel);
    }
  }
  PendingSocketGuard(const PendingSocketGuard&) = delete;
  PendingSocketGuard& operator=(const PendingSocketGuard&) = delete;

 private:
  std::atomic<size_t>* counter_ = nullptr;
};

TransportServerTcp3::TransportServerTcp3(const TransportServerConfig& config,
                                         std::shared_ptr<TaskQueue> task_queue,
                                         const Tcp3TimingConfig& timing)
    : config_(config),
      timing_(timing),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("tcp3-srv")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      acceptor_(strand_),
      accept_backoff_timer_(strand_) {
  config_.session_framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportServerTcp3::~TransportServerTcp3() {
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  accept_backoff_timer_.cancel();
  boost::system::error_code ec;
  acceptor_.close(ec);
}

bool TransportServerTcp3::Start(std::weak_ptr<ITransportServerObserver> observer) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observer_ = std::move(observer);
  }

  boost::system::error_code ec;
  boost::asio::ip::address bind_addr = boost::asio::ip::address_v4::any();
  if (!config_.local_addr.host.empty() && config_.local_addr.host != "0.0.0.0") {
    auto parsed = boost::asio::ip::make_address(config_.local_addr.host, ec);
    if (!ec) {
      bind_addr = parsed;
    } else {
      running_.store(false, std::memory_order_release);
      return false;
    }
  }

  const boost::asio::ip::tcp::endpoint ep(bind_addr, config_.local_addr.port);
  acceptor_.open(ep.protocol(), ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  ec.clear();
  const int acc_snd_buf = static_cast<int>(ClampTcp3SendBufferBytes(
      config_.session_send_buffer_bytes));
  const int acc_rcv_buf = static_cast<int>(config_.accept_buffer_bytes);
  (void)::setsockopt(acceptor_.native_handle(), SOL_SOCKET, SO_SNDBUF, &acc_snd_buf,
                     sizeof(acc_snd_buf));
  (void)::setsockopt(acceptor_.native_handle(), SOL_SOCKET, SO_RCVBUF, &acc_rcv_buf,
                     sizeof(acc_rcv_buf));

  acceptor_.bind(ep, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.listen(kTcpListenBacklog, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  const auto bound = acceptor_.local_endpoint(ec);
  if (!ec) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    bound_endpoint_ = FromAsioEndpoint(bound);
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAccept();
    }
  });
  return true;
}

void TransportServerTcp3::Stop() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (was_running) {
    if (!task_queue_->IsRunning()) {
      (void)task_queue_->WaitUntilStopped();
      accept_backoff_timer_.cancel();
      boost::system::error_code ec;
      acceptor_.close(ec);
    } else if (!task_queue_->IsCurrentThread()) {
      auto self = weak_from_this().lock();
      bool closed_on_strand = false;
      if (self != nullptr) {
        auto weak_self = weak_from_this();
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        boost::asio::post(strand_, [weak_self, done]() {
          if (auto locked = weak_self.lock()) {
            locked->accept_backoff_timer_.cancel();
            boost::system::error_code ec;
            locked->acceptor_.cancel(ec);
            locked->acceptor_.close(ec);
          }
          done->set_value();
        });
        closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
      }
      if (!closed_on_strand) {
        accept_backoff_timer_.cancel();
        boost::system::error_code ec;
        acceptor_.cancel(ec);
        acceptor_.close(ec);
      }
    } else {
      auto weak_self = weak_from_this();
      boost::asio::post(strand_, [weak_self]() {
        if (auto self = weak_self.lock()) {
          self->accept_backoff_timer_.cancel();
          boost::system::error_code ec;
          self->acceptor_.cancel(ec);
          self->acceptor_.close(ec);
        }
      });
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

NetworkEndpoint TransportServerTcp3::BoundEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return bound_endpoint_;
}

void TransportServerTcp3::StartAccept() {
  if (!running_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
    return;
  }
  auto client_sock = std::make_shared<boost::asio::ip::tcp::socket>(task_queue_->Executor());
  auto weak_self = weak_from_this();
  acceptor_.async_accept(*client_sock,
                         [weak_self, client_sock](const boost::system::error_code& ec) {
                           auto self = weak_self.lock();
                           if (!self || !self->running_.load(std::memory_order_acquire)) {
                             return;
                           }
                           if (!ec) {
                             if (self->pending_sockets_.load(std::memory_order_acquire) >=
                                 kTcp3MaxPendingSockets) {
                               const uint64_t rej_n = ++self->pending_reject_count_;
                               if (ShouldLogRateLimited(rej_n)) {
                                 OPENPICO_LOG_WARN(
                                     "TCP3 pending socket cap ({}) reached; rejecting client "
                                     "(count={})",
                                     kTcp3MaxPendingSockets, rej_n);
                               }
                               boost::system::error_code close_ec;
                               client_sock->close(close_ec);
                               self->StartAccept();
                               return;
                             }
                             auto guard =
                                 std::make_shared<PendingSocketGuard>(&self->pending_sockets_);
                             self->HandleAcceptedSocket(client_sock, std::move(guard));
                             self->StartAccept();
                             return;
                           }
                           if (ec == boost::asio::error::operation_aborted) {
                             return;
                           }
                           const uint64_t err_n = ++self->accept_error_count_;
                           if (ShouldLogRateLimited(err_n)) {
                             OPENPICO_LOG_WARN(
                                 "TCP3 accept error (backing off {} ms, count={}): {}",
                                 kTcpAcceptBackoffMs, err_n, ec.message());
                           }
                           self->accept_backoff_timer_.expires_after(
                               std::chrono::milliseconds(kTcpAcceptBackoffMs));
                           self->accept_backoff_timer_.async_wait(
                               [weak_self](const boost::system::error_code& timer_ec) {
                                 auto locked = weak_self.lock();
                                 if (locked && !timer_ec &&
                                     locked->running_.load(std::memory_order_acquire)) {
                                   locked->StartAccept();
                                 }
                               });
                         });
}

void TransportServerTcp3::HandleAcceptedSocket(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  auto peek_buf = std::make_shared<std::array<std::byte, 17>>();
  auto deadline_timer = std::make_shared<boost::asio::steady_timer>(strand_);
  auto retry_timer = std::make_shared<boost::asio::steady_timer>(strand_);
  auto finished = std::make_shared<std::atomic<bool>>(false);

  deadline_timer->expires_after(std::chrono::milliseconds(timing_.hello_peek_timeout_ms));
  auto weak_self = weak_from_this();
  deadline_timer->async_wait(
      [weak_self, socket, retry_timer, finished,
       pending_guard](const boost::system::error_code& ec) mutable {
        auto self = weak_self.lock();
        if (!self || ec || !self->running_.load(std::memory_order_acquire)) {
          return;
        }
        bool expected = false;
        if (finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
          retry_timer->cancel();
          boost::system::error_code cancel_ec;
          socket->cancel(cancel_ec);
          pending_guard.reset();
          self->CreateTransportSession(socket, 0U);
        }
      });

  PeekReconnectHello(std::move(socket), std::move(peek_buf), std::move(deadline_timer),
                     std::move(retry_timer), std::move(finished), std::move(pending_guard));
}

void TransportServerTcp3::PeekReconnectHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket,
    std::shared_ptr<std::array<std::byte, 17>> peek_buf,
    std::shared_ptr<boost::asio::steady_timer> deadline_timer,
    std::shared_ptr<boost::asio::steady_timer> retry_timer,
    std::shared_ptr<std::atomic<bool>> finished,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  if (!running_.load(std::memory_order_acquire) || finished->load(std::memory_order_acquire)) {
    return;
  }
  auto weak_self = weak_from_this();
  socket->async_receive(
      boost::asio::buffer(*peek_buf), boost::asio::socket_base::message_peek,
      boost::asio::bind_executor(
          strand_,
          [weak_self, socket, peek_buf, deadline_timer, retry_timer, finished,
           pending_guard](const boost::system::error_code& ec, size_t n) mutable {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                finished->load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              bool expected = false;
              if (finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                deadline_timer->cancel();
                retry_timer->cancel();
                boost::system::error_code close_ec;
                socket->close(close_ec);
              }
              return;
            }

            uint64_t token = 0;
            size_t prefix_len = 0;
            const auto cls = ClassifyHelloPrefix(std::span<const std::byte>(peek_buf->data(), n),
                                                 &token, &prefix_len);
            if (cls == HelloClassification::kIncomplete) {
              const auto retry_delay = std::chrono::milliseconds(self->timing_.hello_peek_retry_ms);
              retry_timer->expires_after(retry_delay);
              retry_timer->async_wait(
                  [weak_self, socket, peek_buf, deadline_timer, retry_timer, finished,
                   pending_guard](const boost::system::error_code& wait_ec) mutable {
                    auto locked = weak_self.lock();
                    if (locked && !wait_ec && !finished->load(std::memory_order_acquire)) {
                      locked->PeekReconnectHello(socket, peek_buf, deadline_timer, retry_timer,
                                                 finished, std::move(pending_guard));
                    }
                  });
              return;
            }

            bool expected = false;
            if (!finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
              return;
            }
            deadline_timer->cancel();
            retry_timer->cancel();

            if (cls == HelloClassification::kMatched) {
              self->DrainReconnectHello(socket, token, prefix_len, std::move(pending_guard));
            } else {
              pending_guard.reset();
              self->CreateTransportSession(socket, 0U);
            }
          }));
}

void TransportServerTcp3::DrainReconnectHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token, size_t prefix_len,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  auto drain_buf = std::make_shared<std::vector<std::byte>>(prefix_len);
  auto weak_self = weak_from_this();
  boost::asio::async_read(
      *socket, boost::asio::buffer(*drain_buf), boost::asio::transfer_all(),
      boost::asio::bind_executor(
          strand_, [weak_self, socket, drain_buf, token,
                    pending_guard](const boost::system::error_code& ec, size_t) mutable {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              OPENPICO_LOG_WARN("TCP3 drain reconnect hello failed (closing socket): {}",
                                ec.message());
              boost::system::error_code close_ec;
              socket->close(close_ec);
              return;
            }
            pending_guard.reset();
            self->DispatchAfterHello(socket, token);
          }));
}

void TransportServerTcp3::PruneExpiredSessionsLocked() {
  for (auto it = sessions_by_token_.begin(); it != sessions_by_token_.end();) {
    if (it->second.expired()) {
      it = sessions_by_token_.erase(it);
    } else {
      ++it;
    }
  }
}

void TransportServerTcp3::DispatchAfterHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token) {
  std::shared_ptr<TransportSessionTcp3> existing;
  if (token != 0U) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    PruneExpiredSessionsLocked();
    auto it = sessions_by_token_.find(token);
    if (it != sessions_by_token_.end()) {
      auto locked = it->second.lock();
      if (locked != nullptr && locked->IsRunning()) {
        existing = std::move(locked);
      } else {
        sessions_by_token_.erase(it);
      }
    }
  }

  if (existing != nullptr) {
    existing->RebindSocket(std::move(*socket));
  } else {
    CreateTransportSession(std::move(socket), token);
  }
}

void TransportServerTcp3::CreateTransportSession(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token) {
  TransportSessionConfig sess_cfg{};
  sess_cfg.type = TransportType::kTcp;
  sess_cfg.framing = config_.session_framing;
  sess_cfg.framing.enable_packet = true;
  sess_cfg.send_buffer_bytes = config_.session_send_buffer_bytes;
  sess_cfg.recv_buffer_bytes = config_.session_recv_buffer_bytes;
  sess_cfg.dscp_tos = config_.dscp_tos;

  auto session = std::make_shared<TransportSessionTcp3>(task_queue_, std::move(*socket), sess_cfg,
                                                        token, timing_);
  if (token != 0U) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    PruneExpiredSessionsLocked();
    sessions_by_token_[token] = session;
  }

  std::shared_ptr<ITransportServerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnSessionAccepted(std::move(session));
  } else {
    session->Close();
  }
}

// -----------------------------------------------------------------------------
// TransportClientTcp3
// -----------------------------------------------------------------------------

TransportClientTcp3::TransportClientTcp3(const TransportClientConfig& config,
                                         std::shared_ptr<TaskQueue> task_queue,
                                         const Tcp3TimingConfig& timing)
    : config_(config),
      timing_(timing),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("tcp3-cli")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(strand_),
      remote_endpoint_(config.remote_addr),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kTcpRecvChunkBytes),
      connect_timer_(strand_),
      recovery_deadline_timer_(strand_),
      reconnect_attempt_timer_(strand_),
      reconnect_confirm_timer_(strand_),
      remaining_recovery_budget_ms_(timing.recovery_window_ms) {
  config_.framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportClientTcp3::~TransportClientTcp3() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  CloseSocketQuietly();
}

NetworkEndpoint TransportClientTcp3::LocalEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return local_endpoint_;
}

NetworkEndpoint TransportClientTcp3::RemoteEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return remote_endpoint_;
}

void TransportClientTcp3::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

uint64_t TransportClientTcp3::GenerateNonZeroToken() {
  std::random_device rd;
  const uint64_t seed =
      (static_cast<uint64_t>(rd()) << 32U) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(TimestampMs());
  std::mt19937_64 rng(seed);
  uint64_t tok = 0;
  while (tok == 0U) {
    tok = rng();
  }
  return tok;
}

bool TransportClientTcp3::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (!config_.remote_addr.IsValid()) {
    running_.store(false, std::memory_order_release);
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  boost::system::error_code ec;
  const auto addr = boost::asio::ip::make_address(config_.remote_addr.host, ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }
  remote_asio_endpoint_ = boost::asio::ip::tcp::endpoint(addr, config_.remote_addr.port);
  reconnect_token_ = GenerateNonZeroToken();

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    const uint64_t gen = self->socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    boost::system::error_code open_ec;
    self->socket_.open(self->remote_asio_endpoint_.protocol(), open_ec);
    if (open_ec) {
      self->FailAndClose(open_ec.value(), open_ec.message());
      return;
    }

    if (!self->config_.local_addr.host.empty()) {
      boost::system::error_code bind_ec;
      const auto local_ip = boost::asio::ip::make_address(self->config_.local_addr.host, bind_ec);
      if (!bind_ec) {
        self->socket_.bind(boost::asio::ip::tcp::endpoint(local_ip, self->config_.local_addr.port),
                           bind_ec);
      }
    }

    self->connect_timer_.expires_after(std::chrono::milliseconds(self->timing_.connect_timeout_ms));
    self->connect_timer_.async_wait([weak_self, gen](const boost::system::error_code& timer_ec) {
      auto locked = weak_self.lock();
      if (!locked || timer_ec ||
          gen != locked->socket_generation_.load(std::memory_order_acquire) ||
          locked->connected_once_ || locked->closed_.load(std::memory_order_acquire)) {
        return;
      }
      locked->FailAndClose(ETIMEDOUT, "TCP3 initial connect timeout");
    });

    self->socket_.async_connect(
        self->remote_asio_endpoint_,
        [weak_self, gen](const boost::system::error_code& conn_ec) {
          if (auto locked = weak_self.lock()) {
            locked->HandleInitialConnect(conn_ec, gen);
          }
        });
  });
  return true;
}

void TransportClientTcp3::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    connect_timer_.cancel();
    recovery_deadline_timer_.cancel();
    reconnect_attempt_timer_.cancel();
    reconnect_confirm_timer_.cancel();
    CloseSocketQuietly();
    if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return;
  }
  if (!task_queue_->IsCurrentThread()) {
    auto self = weak_from_this().lock();
    bool closed_on_strand = false;
    if (self != nullptr) {
      auto weak_self = weak_from_this();
      auto done = std::make_shared<std::promise<void>>();
      auto fut = done->get_future();
      boost::asio::post(strand_, [weak_self, done]() {
        if (auto locked = weak_self.lock()) {
          locked->connect_timer_.cancel();
          locked->recovery_deadline_timer_.cancel();
          locked->reconnect_attempt_timer_.cancel();
          locked->reconnect_confirm_timer_.cancel();
          locked->CloseSocketQuietly();
          std::lock_guard<std::mutex> lock(locked->queue_mutex_);
          locked->control_send_queue_.clear();
          locked->video_send_queue_.clear();
          locked->sending_ = false;
          locked->active_send_lane_ = ActiveSendLane::kNone;
          locked->UpdateQueuedStatsLocked();
        }
        done->set_value();
      });
      closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
    }
    if (!closed_on_strand) {
      connect_timer_.cancel();
      recovery_deadline_timer_.cancel();
      reconnect_attempt_timer_.cancel();
      reconnect_confirm_timer_.cancel();
      CloseSocketQuietly();
      std::lock_guard<std::mutex> lock(queue_mutex_);
      control_send_queue_.clear();
      video_send_queue_.clear();
      sending_ = false;
      active_send_lane_ = ActiveSendLane::kNone;
      UpdateQueuedStatsLocked();
    }
    if (owns_task_queue_ && task_queue_ != nullptr) {
      task_queue_->Stop();
    }
    return;
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->connect_timer_.cancel();
    self->recovery_deadline_timer_.cancel();
    self->reconnect_attempt_timer_.cancel();
    self->reconnect_confirm_timer_.cancel();
    self->CloseSocketQuietly();
    std::lock_guard<std::mutex> lock(self->queue_mutex_);
    self->control_send_queue_.clear();
    self->video_send_queue_.clear();
    self->sending_ = false;
    self->active_send_lane_ = ActiveSendLane::kNone;
    self->UpdateQueuedStatsLocked();
  });
}

bool TransportClientTcp3::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                   const TransportMediaMetadata& meta) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }

  // Upstream client reconnect send-filter (WP-2 §2.4): while reconnecting, drop all non-control
  // frames (keep only ch == 0 when channel_flag, or payload_size <= 256 when !channel_flag).
  if (reconnecting_.load(std::memory_order_acquire)) {
    const bool keep = config_.framing.enable_channel
                          ? (channel_id == kChannelControlRpc)
                          : (payload.size() <= kReconnectNoChannelMaxPayloadBytes);
    if (!keep) {
      return false;
    }
  }

  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  const size_t framed_len = framed.size();

  TcpPendingSend pending{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(std::move(framed)),
      .sent_offset = 0,
      .enqueue_ts_ms = TimestampMs(),
      .channel = channel_id,
      .media_metadata = meta,
  };

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (meta.media_type == 2U) {
      if (framed_len > kTcp3MaxVideoQueueBytes ||
          video_queued_bytes_ > kTcp3MaxVideoQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 client video queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              video_queued_bytes_, framed_len, kTcp3MaxVideoQueueBytes, drop_n);
        }
        return false;
      }
      video_send_queue_.push_back(std::move(pending));
    } else {
      if (framed_len > kTcp3MaxControlQueueBytes ||
          control_queued_bytes_ > kTcp3MaxControlQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 client control queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              control_queued_bytes_, framed_len, kTcp3MaxControlQueueBytes, drop_n);
        }
        return false;
      }
      control_send_queue_.push_back(std::move(pending));
    }
    UpdateQueuedStatsLocked();
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        !self->socket_connected_.load(std::memory_order_acquire)) {
      return;
    }
    self->StartAsyncSend(self->socket_generation_.load(std::memory_order_acquire));
  });
  return true;
}

size_t TransportClientTcp3::QueuedBytes() const {
  const size_t userspace_bytes = queued_bytes_.load(std::memory_order_acquire);
  if (closed_.load(std::memory_order_acquire)) {
    return userspace_bytes;
  }
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  const int fd = native_fd_.load(std::memory_order_acquire);
  return userspace_bytes + QueryLinuxTcpOutQueueBytes(fd);
}

uint64_t TransportClientTcp3::OldestQueuedAgeMs() const {
  const int64_t oldest = oldest_queued_ts_ms_.load(std::memory_order_acquire);
  if (oldest <= 0) {
    return 0;
  }
  const int64_t diff = TimestampMs() - oldest;
  return diff > 0 ? static_cast<uint64_t>(diff) : 0U;
}

size_t TransportClientTcp3::DropQueuedMedia(bool skip_front) {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  const bool video_front_active =
      (sending_ && active_send_lane_ == ActiveSendLane::kVideo) ||
      (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0);
  const bool effective_skip = skip_front || video_front_active;
  const auto res =
      ::openpico::base::DropQueuedMedia(video_send_queue_, effective_skip, TimestampMs());
  UpdateQueuedStatsLocked();
  return static_cast<size_t>(res.dropped_packets);
}

bool TransportClientTcp3::PollTcpInfo(TcpInfoSnapshot* out_snapshot) const {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  return PollLinuxTcpInfo(native_fd_.load(std::memory_order_acquire), out_snapshot);
}

void TransportClientTcp3::SetTcpSendBufferSize(uint32_t bytes) {
  if (bytes == 0 || bytes > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return;
  }
  const uint32_t clamped = ClampTcp3SendBufferBytes(bytes);
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clamped]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->config_.send_buffer_bytes = clamped;
    std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
    const int fd = self->native_fd_.load(std::memory_order_acquire);
    if (fd >= 0) {
      const int val = static_cast<int>(clamped);
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
#ifdef TCP_NOTSENT_LOWAT
      const int lowat = static_cast<int>(kTcp3NotSentLowatBytes);
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif
    }
  });
}

void TransportClientTcp3::SimulateSocketDropForTest() {
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    const uint64_t gen = self->socket_generation_.load(std::memory_order_acquire);
    self->CloseSocketQuietly();
    self->TryRecoverFromNetworkError(
        boost::system::error_code(ECONNRESET, boost::system::system_category()), gen);
  });
}

void TransportClientTcp3::EnqueueReconnectHelloLocked() {
  // Strip any unsent leading PRC1 hello from a prior retry so we never emit duplicate PRC1 frames.
  while (!control_send_queue_.empty() &&
         control_send_queue_.front().channel == kChannelPrc1Hello) {
    control_send_queue_.pop_front();
  }
  TcpPendingSend hello{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(
          BuildPrc1Hello(config_.framing.enable_channel, reconnect_token_)),
      .sent_offset = 0,
      .enqueue_ts_ms = TimestampMs(),
      .channel = kChannelPrc1Hello,
      .media_metadata = {},
  };
  control_send_queue_.push_front(std::move(hello));
  UpdateQueuedStatsLocked();
}

void TransportClientTcp3::ApplySocketOptionsLocked() {
  int fd = -1;
  {
    std::lock_guard<std::mutex> fd_lock(fd_mutex_);
    if (!socket_.is_open()) {
      return;
    }
    fd = socket_.native_handle();
    native_fd_.store(fd, std::memory_order_release);
    const bool is_ipv6 = remote_asio_endpoint_.address().is_v6();
    ApplyTcp3SocketOptions(fd, is_ipv6, config_.send_buffer_bytes, config_.recv_buffer_bytes,
                           config_.dscp_tos, timing_);
  }
  boost::system::error_code ec;
  const auto loc = socket_.local_endpoint(ec);
  if (!ec) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    local_endpoint_ = FromAsioEndpoint(loc);
  }
}

void TransportClientTcp3::HandleInitialConnect(const boost::system::error_code& ec, uint64_t gen) {
  connect_timer_.cancel();
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }
  if (ec) {
    FailAndClose(ec.value(), ec.message());
    return;
  }

  connected_once_ = true;
  ApplySocketOptionsLocked();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    EnqueueReconnectHelloLocked();
  }
  socket_connected_.store(true, std::memory_order_release);
  StartAsyncRecv(gen);
  StartAsyncSend(gen);
}

void TransportClientTcp3::StartAsyncRecv(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open() || gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      [weak_self, gen](const boost::system::error_code& ec, size_t bytes_recvd) {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire) ||
            self->closed_.load(std::memory_order_acquire) ||
            gen != self->socket_generation_.load(std::memory_order_acquire)) {
          return;
        }
        if (ec) {
          self->TryRecoverFromNetworkError(ec, gen);
          return;
        }

        if (bytes_recvd > 0) {
          if (self->reconnecting_.exchange(false, std::memory_order_acq_rel)) {
            self->recovery_deadline_timer_.cancel();
            self->reconnect_attempt_timer_.cancel();
            self->reconnect_confirm_timer_.cancel();
            const int64_t now_ms = TimestampMs();
            const int64_t elapsed = std::max<int64_t>(0, now_ms - self->recovery_started_ms_);
            if (elapsed >= static_cast<int64_t>(self->remaining_recovery_budget_ms_)) {
              self->remaining_recovery_budget_ms_ = 0U;
            } else {
              self->remaining_recovery_budget_ms_ -= static_cast<uint32_t>(elapsed);
            }
            self->last_recovery_confirm_ms_ = now_ms;
            std::shared_ptr<ITransportSessionObserver> obs;
            {
              std::lock_guard<std::mutex> lock(self->observer_mutex_);
              obs = self->observer_.lock();
            }
            if (obs != nullptr) {
              obs->OnRecovered();
            }
          }

          std::shared_ptr<ITransportSessionObserver> obs;
          {
            std::lock_guard<std::mutex> lock(self->observer_mutex_);
            obs = self->observer_.lock();
          }
          const NetworkEndpoint peer = self->RemoteEndpoint();
          const bool ok = self->parser_.Feed(
              std::span<const std::byte>(self->recv_chunk_.data(), bytes_recvd),
              [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
                if (obs != nullptr) {
                  std::vector<std::byte> copy(payload.begin(), payload.end());
                  obs->OnReceiveData(ch, std::move(copy), peer);
                }
              });
          if (!ok) {
            self->FailAndClose(EINVAL, "TCP3 client framing parse error");
            return;
          }
        }
        self->StartAsyncRecv(gen);
      });
}

void TransportClientTcp3::StartAsyncSend(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_connected_.load(std::memory_order_acquire) || !socket_.is_open() ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  std::shared_ptr<std::vector<std::byte>> buf;
  size_t offset = 0;
  size_t remaining = 0;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (sending_) {
      return;
    }
    PruneCompletedFrontLocked(control_send_queue_);
    PruneCompletedFrontLocked(video_send_queue_);

    ActiveSendLane chosen_lane = ActiveSendLane::kNone;
    if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0) {
      chosen_lane = ActiveSendLane::kControl;
    } else if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0) {
      chosen_lane = ActiveSendLane::kVideo;
    } else if (!control_send_queue_.empty()) {
      chosen_lane = ActiveSendLane::kControl;
    } else if (!video_send_queue_.empty()) {
      chosen_lane = ActiveSendLane::kVideo;
    }

    UpdateQueuedStatsLocked();
    if (chosen_lane == ActiveSendLane::kNone) {
      return;
    }
    const auto& front = (chosen_lane == ActiveSendLane::kControl) ? control_send_queue_.front()
                                                                  : video_send_queue_.front();
    sending_ = true;
    active_send_lane_ = chosen_lane;
    buf = front.wire_bytes;
    offset = front.sent_offset;
    remaining = buf->size() - offset;
  }

  auto weak_self = weak_from_this();
  socket_.async_write_some(
      boost::asio::buffer(buf->data() + offset, remaining),
      [weak_self, buf, gen](const boost::system::error_code& ec, size_t bytes_sent) {
        auto self = weak_self.lock();
        if (!self || gen != self->socket_generation_.load(std::memory_order_acquire)) {
          return;
        }
        if (!self->running_.load(std::memory_order_acquire) ||
            self->closed_.load(std::memory_order_acquire)) {
          return;
        }
        if (ec) {
          {
            std::lock_guard<std::mutex> lock(self->queue_mutex_);
            self->sending_ = false;
            self->active_send_lane_ = ActiveSendLane::kNone;
          }
          self->TryRecoverFromNetworkError(ec, gen);
          return;
        }

        {
          std::lock_guard<std::mutex> lock(self->queue_mutex_);
          auto& lane = (self->active_send_lane_ == ActiveSendLane::kControl)
                           ? self->control_send_queue_
                           : self->video_send_queue_;
          self->sending_ = false;
          self->active_send_lane_ = ActiveSendLane::kNone;
          if (!lane.empty() && lane.front().wire_bytes == buf) {
            auto& front = lane.front();
            front.sent_offset += bytes_sent;
            if (front.sent_offset >= front.wire_bytes->size()) {
              lane.pop_front();
            }
          }
          self->UpdateQueuedStatsLocked();
        }
        self->StartAsyncSend(gen);
      });
}

void TransportClientTcp3::TryRecoverFromNetworkError(const boost::system::error_code& ec,
                                                     uint64_t gen) {
  if (gen != socket_generation_.load(std::memory_order_acquire) ||
      closed_.load(std::memory_order_acquire)) {
    return;
  }
  if (!connected_once_ || !IsTransientNetworkError(ec, /*is_client=*/true)) {
    FailAndClose(ec.value(), ec.message());
    return;
  }

  const bool already_recovering = reconnecting_.exchange(true, std::memory_order_acq_rel);
  if (!already_recovering) {
    const int64_t now_ms = TimestampMs();
    if (last_recovery_confirm_ms_ == 0 ||
        (now_ms - last_recovery_confirm_ms_) >=
            static_cast<int64_t>(timing_.anti_flap_cooldown_ms)) {
      remaining_recovery_budget_ms_ = timing_.recovery_window_ms;
    }
    if (remaining_recovery_budget_ms_ == 0U) {
      FailAndClose(ec.value(), "TCP3 client recovery budget exhausted");
      return;
    }
    recovery_started_ms_ = now_ms;

    {
      std::lock_guard<std::mutex> lock(observer_mutex_);
      if (auto obs = observer_.lock()) {
        obs->OnRecovering(remaining_recovery_budget_ms_);
      }
    }

    recovery_deadline_timer_.expires_after(
        std::chrono::milliseconds(remaining_recovery_budget_ms_));
    auto weak_self = weak_from_this();
    recovery_deadline_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
      auto self = weak_self.lock();
      if (!self || timer_ec || !self->reconnecting_.load(std::memory_order_acquire) ||
          self->closed_.load(std::memory_order_acquire)) {
        return;
      }
      self->FailAndClose(ETIMEDOUT, "TCP3 client recovery window expired");
    });
  }

  AttemptReconnect();
}

void TransportClientTcp3::AttemptReconnect() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !reconnecting_.load(std::memory_order_acquire)) {
    return;
  }

  reconnect_attempt_timer_.cancel();
  reconnect_confirm_timer_.cancel();
  const uint64_t gen = socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
  CloseSocketQuietly();

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    sending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
  }

  auto weak_self = weak_from_this();
  boost::system::error_code open_ec;
  socket_.open(remote_asio_endpoint_.protocol(), open_ec);
  if (open_ec) {
    reconnect_attempt_timer_.expires_after(
        std::chrono::milliseconds(timing_.reconnect_attempt_timeout_ms));
    reconnect_attempt_timer_.async_wait([weak_self](const boost::system::error_code& ec) {
      if (auto self = weak_self.lock(); self && !ec) {
        self->AttemptReconnect();
      }
    });
    return;
  }

  reconnect_attempt_timer_.expires_after(
      std::chrono::milliseconds(timing_.reconnect_attempt_timeout_ms));
  reconnect_attempt_timer_.async_wait([weak_self, gen](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || ec || gen != self->socket_generation_.load(std::memory_order_acquire) ||
        !self->reconnecting_.load(std::memory_order_acquire)) {
      return;
    }
    self->AttemptReconnect();
  });

  socket_.async_connect(
      remote_asio_endpoint_,
      [weak_self, gen](const boost::system::error_code& conn_ec) {
        if (auto self = weak_self.lock()) {
          self->HandleReconnectConnect(conn_ec, gen);
        }
      });
}

void TransportClientTcp3::HandleReconnectConnect(const boost::system::error_code& ec,
                                                 uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }
  reconnect_attempt_timer_.cancel();

  if (ec) {
    auto weak_self = weak_from_this();
    reconnect_attempt_timer_.expires_after(std::chrono::milliseconds(50));
    reconnect_attempt_timer_.async_wait([weak_self, gen](const boost::system::error_code& wait_ec) {
      auto self = weak_self.lock();
      if (self && !wait_ec && gen == self->socket_generation_.load(std::memory_order_acquire)) {
        self->AttemptReconnect();
      }
    });
    return;
  }

  ApplySocketOptionsLocked();
  parser_.Reset();

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0) {
      control_send_queue_.pop_front();
    }
    if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0) {
      video_send_queue_.pop_front();
    }
    sending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
    EnqueueReconnectHelloLocked();
  }
  socket_connected_.store(true, std::memory_order_release);

  // Arm 2,000 ms post-reconnect data-confirmation timer (WP-2 §2.4).
  auto weak_self = weak_from_this();
  reconnect_confirm_timer_.expires_after(
      std::chrono::milliseconds(timing_.reconnect_confirm_timeout_ms));
  reconnect_confirm_timer_.async_wait([weak_self, gen](const boost::system::error_code& timer_ec) {
    auto self = weak_self.lock();
    if (!self || timer_ec || gen != self->socket_generation_.load(std::memory_order_acquire) ||
        !self->reconnecting_.load(std::memory_order_acquire)) {
      return;
    }
    self->AttemptReconnect();
  });

  StartAsyncRecv(gen);
  StartAsyncSend(gen);
}

void TransportClientTcp3::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  reconnecting_.store(false, std::memory_order_release);
  connect_timer_.cancel();
  recovery_deadline_timer_.cancel();
  reconnect_attempt_timer_.cancel();
  reconnect_confirm_timer_.cancel();
  CloseSocketQuietly();

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

void TransportClientTcp3::UpdateQueuedStatsLocked() {
  size_t control_total = 0;
  for (const auto& entry : control_send_queue_) {
    if (entry.wire_bytes != nullptr && entry.wire_bytes->size() > entry.sent_offset) {
      control_total += (entry.wire_bytes->size() - entry.sent_offset);
    }
  }
  size_t video_total = 0;
  for (const auto& entry : video_send_queue_) {
    if (entry.wire_bytes != nullptr && entry.wire_bytes->size() > entry.sent_offset) {
      video_total += (entry.wire_bytes->size() - entry.sent_offset);
    }
  }
  control_queued_bytes_ = control_total;
  video_queued_bytes_ = video_total;
  queued_bytes_.store(control_total + video_total, std::memory_order_release);
  const int64_t oldest_video_ts =
      video_send_queue_.empty() ? 0 : video_send_queue_.front().enqueue_ts_ms;
  oldest_queued_ts_ms_.store(oldest_video_ts, std::memory_order_release);
}

void TransportClientTcp3::CloseSocketQuietly() {
  socket_connected_.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  native_fd_.store(-1, std::memory_order_release);
  if (socket_.is_open()) {
    boost::system::error_code ec;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }
}

}  // namespace openpico::base
