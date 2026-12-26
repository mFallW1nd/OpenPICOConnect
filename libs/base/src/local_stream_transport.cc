#include "openpico/base/local_stream_transport.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <future>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/write.hpp>

#include "openpico/base/log.h"

namespace openpico::base {
namespace {

constexpr size_t kLocalStreamRecvChunkBytes = 64U * 1024U;
constexpr size_t kLocalStreamMaxSendQueueBytes = 16U * 1024U * 1024U;
constexpr int kLocalStreamListenBacklog = 128;
constexpr int kAcceptErrorBackoffMs = 50;

bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 64U) == 0U;
}

void ApplyUnixBufOptions(int fd, uint32_t sndbuf, uint32_t rcvbuf) noexcept {
  if (fd < 0) {
    return;
  }
  const int snd = static_cast<int>(sndbuf);
  const int rcv = static_cast<int>(rcvbuf);
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
}

bool SafeUnlinkStaleSocket(const std::string& path) noexcept {
  if (path.empty()) {
    return false;
  }
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) {
    return errno == ENOENT;
  }
  if (!S_ISSOCK(st.st_mode)) {
    OPENPICO_LOG_ERROR("LocalStream refusing to unlink non-socket path '{}'", path);
    return false;
  }
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    OPENPICO_LOG_WARN("LocalStream failed to unlink stale socket '{}' (errno={})", path, errno);
    return false;
  }
  return true;
}

bool VerifyPeerSameUid(int fd) noexcept {
  if (fd < 0) {
    return false;
  }
  ucred cred{};
  socklen_t cred_len = sizeof(cred);
  if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
      cred_len != sizeof(cred)) {
    OPENPICO_LOG_WARN("LocalStream SO_PEERCRED query failed (errno={})", errno);
    return false;
  }
  const uid_t expected_uid = ::geteuid();
  if (cred.uid != expected_uid) {
    OPENPICO_LOG_WARN("LocalStream rejected peer uid={} (expected uid={})", cred.uid,
                      expected_uid);
    return false;
  }
  return true;
}

}  // namespace

std::string ResolveLocalStreamPath(std::string_view endpoint_name) {
  if (endpoint_name.empty()) {
    return {};
  }
  if (endpoint_name.front() == '/') {
    return std::string(endpoint_name);
  }
  std::string out("/tmp/");
  out.append(endpoint_name);
  return out;
}

// -----------------------------------------------------------------------------
// TransportSessionLocalStream
// -----------------------------------------------------------------------------

TransportSessionLocalStream::TransportSessionLocalStream(
    std::shared_ptr<TaskQueue> task_queue,
    boost::asio::local::stream_protocol::socket socket,
    const TransportSessionConfig& config,
    std::string socket_path)
    : task_queue_(std::move(task_queue)),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(std::move(socket)),
      config_(config),
      socket_path_(std::move(socket_path)),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kLocalStreamRecvChunkBytes),
      watchdog_timer_(strand_) {
  config_.framing.enable_packet = true;
}

TransportSessionLocalStream::~TransportSessionLocalStream() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  boost::system::error_code ec;
  socket_.close(ec);
}

NetworkEndpoint TransportSessionLocalStream::LocalEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

NetworkEndpoint TransportSessionLocalStream::RemoteEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

void TransportSessionLocalStream::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionLocalStream::Start() {
  if (closed_.load(std::memory_order_acquire)) {
    return false;
  }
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
    if (self->socket_.is_open()) {
      ApplyUnixBufOptions(self->socket_.native_handle(), self->config_.send_buffer_bytes,
                          self->config_.recv_buffer_bytes);
    }
    self->ArmFirstPacketWatchdog();
    self->StartAsyncRecv();
    self->StartAsyncSend();
  });
  return true;
}

void TransportSessionLocalStream::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    watchdog_timer_.cancel();
    boost::system::error_code ec;
    socket_.close(ec);
    return;
  }
  if (!task_queue_->IsCurrentThread()) {
    auto self = weak_from_this().lock();
    if (self != nullptr) {
      auto weak_self = weak_from_this();
      auto done = std::make_shared<std::promise<void>>();
      auto fut = done->get_future();
      boost::asio::post(strand_, [weak_self, done]() {
        if (auto locked = weak_self.lock()) {
          locked->watchdog_timer_.cancel();
          boost::system::error_code ec;
          locked->socket_.cancel(ec);
          locked->socket_.close(ec);
          std::lock_guard<std::mutex> lock(locked->queue_mutex_);
          locked->send_queue_.clear();
          locked->queued_send_bytes_ = 0U;
          locked->sending_ = false;
        }
        done->set_value();
      });
      if (WaitForTaskQueueFuture(*task_queue_, fut)) {
        return;
      }
    }
    watchdog_timer_.cancel();
    boost::system::error_code ec;
    socket_.cancel(ec);
    socket_.close(ec);
    std::lock_guard<std::mutex> lock(queue_mutex_);
    send_queue_.clear();
    queued_send_bytes_ = 0U;
    sending_ = false;
    return;
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->watchdog_timer_.cancel();
    boost::system::error_code ec;
    self->socket_.cancel(ec);
    self->socket_.close(ec);
    std::lock_guard<std::mutex> lock(self->queue_mutex_);
    self->send_queue_.clear();
    self->queued_send_bytes_ = 0U;
    self->sending_ = false;
  });
}

bool TransportSessionLocalStream::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                           const TransportMediaMetadata& /*meta*/) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }
  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  const size_t framed_len = framed.size();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (framed_len > kLocalStreamMaxSendQueueBytes ||
        queued_send_bytes_ > kLocalStreamMaxSendQueueBytes - framed_len) {
      const uint64_t drop_n = ++send_drop_count_;
      if (ShouldLogRateLimited(drop_n)) {
        OPENPICO_LOG_WARN(
            "LocalStream session send queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
            queued_send_bytes_, framed_len, kLocalStreamMaxSendQueueBytes, drop_n);
      }
      return false;
    }
    queued_send_bytes_ += framed_len;
    send_queue_.push_back(std::move(framed));
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAsyncSend();
    }
  });
  return true;
}

void TransportSessionLocalStream::ArmFirstPacketWatchdog() {
  const uint32_t timeout_ms = config_.first_data_watchdog_ms > 0U
                                  ? config_.first_data_watchdog_ms
                                  : kDefaultFirstPacketWatchdogMs;
  watchdog_timer_.expires_after(std::chrono::milliseconds(timeout_ms));
  auto weak_self = weak_from_this();
  watchdog_timer_.async_wait([weak_self](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || ec || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    if (self->received_packets_ == 0U) {
      self->FailAndClose(kWatchdogNoDataErrorCode, "receive no packet after 2 seconds");
    }
  });
}

void TransportSessionLocalStream::StartAsyncRecv() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open()) {
    return;
  }
  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      boost::asio::bind_executor(
          strand_, [weak_self](const boost::system::error_code& ec, size_t bytes_recvd) {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              self->FailAndClose(ec.value(), ec.message());
              return;
            }
            if (bytes_recvd > 0) {
              std::shared_ptr<ITransportSessionObserver> obs;
              {
                std::lock_guard<std::mutex> lock(self->observer_mutex_);
                obs = self->observer_.lock();
              }
              const NetworkEndpoint peer = self->RemoteEndpoint();
              const bool ok = self->parser_.Feed(
                  std::span<const std::byte>(self->recv_chunk_.data(), bytes_recvd),
                  [self, &obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
                    if (self->received_packets_ == 0U) {
                      self->watchdog_timer_.cancel();
                    }
                    ++self->received_packets_;
                    if (obs != nullptr) {
                      std::vector<std::byte> copy(payload.begin(), payload.end());
                      obs->OnReceiveData(ch, std::move(copy), peer);
                    }
                  });
              if (!ok) {
                self->FailAndClose(EINVAL, "LocalStream framing parse error");
                return;
              }
            }
            self->StartAsyncRecv();
          }));
}

void TransportSessionLocalStream::StartAsyncSend() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open()) {
    return;
  }

  std::shared_ptr<std::vector<std::byte>> next;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (sending_ || send_queue_.empty()) {
      return;
    }
    sending_ = true;
    next = std::make_shared<std::vector<std::byte>>(std::move(send_queue_.front()));
    send_queue_.pop_front();
    if (queued_send_bytes_ >= next->size()) {
      queued_send_bytes_ -= next->size();
    } else {
      queued_send_bytes_ = 0U;
    }
  }

  auto weak_self = weak_from_this();
  boost::asio::async_write(
      socket_, boost::asio::buffer(*next),
      boost::asio::bind_executor(
          strand_, [weak_self, next](const boost::system::error_code& ec, size_t) {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              self->FailAndClose(ec.value(), ec.message());
              return;
            }
            {
              std::lock_guard<std::mutex> lock(self->queue_mutex_);
              self->sending_ = false;
            }
            self->StartAsyncSend();
          }));
}

void TransportSessionLocalStream::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  watchdog_timer_.cancel();
  boost::system::error_code ec;
  socket_.close(ec);

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

// -----------------------------------------------------------------------------
// TransportServerLocalStream
// -----------------------------------------------------------------------------

TransportServerLocalStream::TransportServerLocalStream(const TransportServerConfig& config,
                                                       std::shared_ptr<TaskQueue> task_queue)
    : config_(config),
      resolved_path_(ResolveLocalStreamPath(config.local_addr.host)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("lstream-srv")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      acceptor_(strand_),
      accept_backoff_timer_(strand_) {
  config_.session_framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportServerLocalStream::~TransportServerLocalStream() {
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  accept_backoff_timer_.cancel();
  boost::system::error_code ec;
  acceptor_.close(ec);
  if (!resolved_path_.empty()) {
    (void)SafeUnlinkStaleSocket(resolved_path_);
  }
}

bool TransportServerLocalStream::Start(std::weak_ptr<ITransportServerObserver> observer) {
  if (resolved_path_.empty()) {
    return false;
  }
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

  // Only unlink existing Unix sockets (never delete a non-socket file at resolved_path_).
  if (!SafeUnlinkStaleSocket(resolved_path_)) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  boost::system::error_code ec;
  const boost::asio::local::stream_protocol::endpoint ep(resolved_path_);
  acceptor_.open(ep.protocol(), ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  ec.clear();
  ApplyUnixBufOptions(acceptor_.native_handle(), config_.accept_buffer_bytes,
                      config_.accept_buffer_bytes);
  // Set socket mode atomically on the unbound socket FD before bind() (eliminates bind/chmod race).
  const mode_t mode = (config_.socket_mode != 0U) ? static_cast<mode_t>(config_.socket_mode)
                                                  : static_cast<mode_t>(0600);
  (void)::fchmod(acceptor_.native_handle(), mode);

  acceptor_.bind(ep, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  (void)::chmod(resolved_path_.c_str(), mode);

  acceptor_.listen(kLocalStreamListenBacklog, ec);
  if (ec) {
    acceptor_.close(ec);
    (void)SafeUnlinkStaleSocket(resolved_path_);
    running_.store(false, std::memory_order_release);
    return false;
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAccept();
    }
  });
  return true;
}

void TransportServerLocalStream::Stop() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (was_running) {
    if (task_queue_->IsRunning()) {
      if (!task_queue_->IsCurrentThread()) {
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
    } else {
      (void)task_queue_->WaitUntilStopped();
      accept_backoff_timer_.cancel();
      boost::system::error_code ec;
      acceptor_.close(ec);
    }
    if (!resolved_path_.empty()) {
      (void)SafeUnlinkStaleSocket(resolved_path_);
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

NetworkEndpoint TransportServerLocalStream::BoundEndpoint() const {
  return NetworkEndpoint{.host = resolved_path_, .port = 0U};
}

void TransportServerLocalStream::StartAccept() {
  if (!running_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
    return;
  }
  auto sock =
      std::make_shared<boost::asio::local::stream_protocol::socket>(task_queue_->Executor());
  auto weak_self = weak_from_this();
  acceptor_.async_accept(*sock, [weak_self, sock](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire)) {
      return;
    }
    if (!ec) {
      if (!VerifyPeerSameUid(sock->native_handle())) {
        boost::system::error_code close_ec;
        sock->close(close_ec);
        self->StartAccept();
        return;
      }
      TransportSessionConfig sess_cfg{};
      sess_cfg.type = TransportType::kLocalStream;
      sess_cfg.framing = self->config_.session_framing;
      sess_cfg.framing.enable_packet = true;
      sess_cfg.send_buffer_bytes = self->config_.accept_buffer_bytes;
      sess_cfg.recv_buffer_bytes = self->config_.accept_buffer_bytes;
      auto session = std::make_shared<TransportSessionLocalStream>(
          self->task_queue_, std::move(*sock), sess_cfg, self->resolved_path_);

      std::shared_ptr<ITransportServerObserver> obs;
      {
        std::lock_guard<std::mutex> lock(self->observer_mutex_);
        obs = self->observer_.lock();
      }
      if (obs != nullptr) {
        obs->OnSessionAccepted(std::move(session));
      } else {
        session->Close();
      }
      self->StartAccept();
      return;
    }
    if (ec == boost::asio::error::operation_aborted) {
      return;
    }
    const uint64_t err_n = ++self->accept_error_count_;
    if (ShouldLogRateLimited(err_n)) {
      OPENPICO_LOG_WARN("LocalStream accept error (backing off {} ms, count={}): {}",
                        kAcceptErrorBackoffMs, err_n, ec.message());
    }
    self->accept_backoff_timer_.expires_after(std::chrono::milliseconds(kAcceptErrorBackoffMs));
    self->accept_backoff_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
      auto locked = weak_self.lock();
      if (locked && !timer_ec && locked->running_.load(std::memory_order_acquire)) {
        locked->StartAccept();
      }
    });
  });
}

// -----------------------------------------------------------------------------
// TransportClientLocalStream
// -----------------------------------------------------------------------------

TransportClientLocalStream::TransportClientLocalStream(const TransportClientConfig& config,
                                                       std::shared_ptr<TaskQueue> task_queue)
    : config_(config),
      resolved_path_(ResolveLocalStreamPath(config.remote_addr.host)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("lstream-cli")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(strand_),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kLocalStreamRecvChunkBytes) {
  config_.framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportClientLocalStream::~TransportClientLocalStream() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  boost::system::error_code ec;
  socket_.close(ec);
}

NetworkEndpoint TransportClientLocalStream::LocalEndpoint() const {
  return NetworkEndpoint{.host = resolved_path_, .port = 0U};
}

NetworkEndpoint TransportClientLocalStream::RemoteEndpoint() const {
  return NetworkEndpoint{.host = resolved_path_, .port = 0U};
}

void TransportClientLocalStream::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportClientLocalStream::Start() {
  if (resolved_path_.empty() || closed_.load(std::memory_order_acquire)) {
    return false;
  }
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (closed_.load(std::memory_order_acquire)) {
    running_.store(false, std::memory_order_release);
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  boost::system::error_code ec;
  const boost::asio::local::stream_protocol::endpoint ep(resolved_path_);
  socket_.connect(ep, ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  ApplyUnixBufOptions(socket_.native_handle(), config_.send_buffer_bytes,
                      config_.recv_buffer_bytes);
  connected_ = true;

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAsyncRecv();
      self->StartAsyncSend();
    }
  });
  return true;
}

void TransportClientLocalStream::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    boost::system::error_code ec;
    socket_.close(ec);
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
          boost::system::error_code ec;
          locked->socket_.cancel(ec);
          locked->socket_.close(ec);
          std::lock_guard<std::mutex> lock(locked->queue_mutex_);
          locked->send_queue_.clear();
          locked->queued_send_bytes_ = 0U;
          locked->sending_ = false;
        }
        done->set_value();
      });
      closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
    }
    if (!closed_on_strand) {
      boost::system::error_code ec;
      socket_.cancel(ec);
      socket_.close(ec);
      std::lock_guard<std::mutex> lock(queue_mutex_);
      send_queue_.clear();
      queued_send_bytes_ = 0U;
      sending_ = false;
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
    boost::system::error_code ec;
    self->socket_.cancel(ec);
    self->socket_.close(ec);
    std::lock_guard<std::mutex> lock(self->queue_mutex_);
    self->send_queue_.clear();
    self->queued_send_bytes_ = 0U;
    self->sending_ = false;
  });
}

bool TransportClientLocalStream::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                          const TransportMediaMetadata& /*meta*/) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }
  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  const size_t framed_len = framed.size();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (framed_len > kLocalStreamMaxSendQueueBytes ||
        queued_send_bytes_ > kLocalStreamMaxSendQueueBytes - framed_len) {
      const uint64_t drop_n = ++send_drop_count_;
      if (ShouldLogRateLimited(drop_n)) {
        OPENPICO_LOG_WARN(
            "LocalStream client send queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
            queued_send_bytes_, framed_len, kLocalStreamMaxSendQueueBytes, drop_n);
      }
      return false;
    }
    queued_send_bytes_ += framed_len;
    send_queue_.push_back(std::move(framed));
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAsyncSend();
    }
  });
  return true;
}

void TransportClientLocalStream::StartAsyncRecv() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open()) {
    return;
  }
  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      [weak_self](const boost::system::error_code& ec, size_t bytes_recvd) {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire) ||
            self->closed_.load(std::memory_order_acquire)) {
          return;
        }
        if (ec) {
          self->FailAndClose(ec.value(), ec.message());
          return;
        }
        if (bytes_recvd > 0) {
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
            self->FailAndClose(EINVAL, "LocalStream client framing parse error");
            return;
          }
        }
        self->StartAsyncRecv();
      });
}

void TransportClientLocalStream::StartAsyncSend() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !connected_ || !socket_.is_open()) {
    return;
  }
  std::shared_ptr<std::vector<std::byte>> next;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (sending_ || send_queue_.empty()) {
      return;
    }
    sending_ = true;
    next = std::make_shared<std::vector<std::byte>>(std::move(send_queue_.front()));
    send_queue_.pop_front();
    if (queued_send_bytes_ >= next->size()) {
      queued_send_bytes_ -= next->size();
    } else {
      queued_send_bytes_ = 0U;
    }
  }

  auto weak_self = weak_from_this();
  boost::asio::async_write(
      socket_, boost::asio::buffer(*next),
      [weak_self, next](const boost::system::error_code& ec, size_t /*bytes_written*/) {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire) ||
            self->closed_.load(std::memory_order_acquire)) {
          return;
        }
        if (ec) {
          self->FailAndClose(ec.value(), ec.message());
          return;
        }
        {
          std::lock_guard<std::mutex> lock(self->queue_mutex_);
          self->sending_ = false;
        }
        self->StartAsyncSend();
      });
}

void TransportClientLocalStream::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  boost::system::error_code ec;
  socket_.close(ec);

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

}  // namespace openpico::base
