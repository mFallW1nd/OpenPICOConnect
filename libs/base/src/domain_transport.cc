#include "openpico/base/domain_transport.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <future>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/socket_base.hpp>

#include "openpico/base/log.h"

namespace openpico::base {
namespace {

constexpr size_t kDomainRecvChunkBytes = 64U * 1024U;
constexpr int kDomainListenBacklog = 128;
constexpr int kDomainPollTimeoutMs = 100;
constexpr int kDomainAcceptBackoffMs = 50;

bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 64U) == 0U;
}

bool SafeUnlinkStaleDomainSocket(const std::string& path) noexcept {
  if (path.empty()) {
    return false;
  }
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) {
    return errno == ENOENT;
  }
  if (!S_ISSOCK(st.st_mode)) {
    OPENPICO_LOG_ERROR("Domain transport refusing to unlink non-socket path '{}'", path);
    return false;
  }
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    OPENPICO_LOG_WARN("Domain transport failed to unlink stale socket '{}' (errno={})", path,
                      errno);
    return false;
  }
  return true;
}

bool VerifyDomainPeerSameUid(int fd) noexcept {
  if (fd < 0) {
    return false;
  }
  ucred cred{};
  socklen_t cred_len = sizeof(cred);
  if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
      cred_len != sizeof(cred)) {
    OPENPICO_LOG_WARN("Domain transport SO_PEERCRED query failed (errno={})", errno);
    return false;
  }
  const uid_t expected_uid = ::geteuid();
  if (cred.uid != expected_uid) {
    OPENPICO_LOG_WARN("Domain transport rejected peer uid={} (expected uid={})", cred.uid,
                      expected_uid);
    return false;
  }
  return true;
}

UniqueFd DupSocketForRecv(int fd) noexcept {
  if (fd < 0) {
    return UniqueFd{};
  }
  return UniqueFd(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
}

void ApplyDomainBufOptions(int fd, uint32_t sndbuf, uint32_t rcvbuf) noexcept {
  if (fd < 0) {
    return;
  }
  const int snd = static_cast<int>(sndbuf);
  const int rcv = static_cast<int>(rcvbuf);
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
}

bool SendRawChunked(int sock_fd, std::span<const std::byte> data) noexcept {
  if (sock_fd < 0 || data.empty()) {
    return false;
  }
  size_t offset = 0;
  while (offset < data.size()) {
    const size_t chunk = std::min(TransportSessionDomain::kRawSendChunkBytes, data.size() - offset);
    const ssize_t sent = ::send(sock_fd, data.data() + offset, chunk, MSG_NOSIGNAL);
    if (sent > 0) {
      offset += static_cast<size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd pfd{.fd = sock_fd, .events = POLLOUT, .revents = 0};
      const int pr = ::poll(&pfd, 1, 1000);
      if (pr > 0) {
        continue;
      }
    }
    return false;
  }
  return true;
}

bool SendScmRights(int sock_fd, int pass_fd, std::span<const std::byte> payload) noexcept {
  if (sock_fd < 0 || pass_fd < 0) {
    return false;
  }

  std::byte fallback_byte{0};
  iovec iov{};
  if (payload.empty()) {
    iov.iov_base = &fallback_byte;
    iov.iov_len = 1U;
  } else {
    iov.iov_base = const_cast<std::byte*>(payload.data());
    iov.iov_len = payload.size();
  }

  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);

  cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
  msg.msg_controllen = cmsg->cmsg_len;

  while (true) {
    const ssize_t sent = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
    if (sent > 0) {
      return true;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd pfd{.fd = sock_fd, .events = POLLOUT, .revents = 0};
      if (::poll(&pfd, 1, 1000) > 0) {
        continue;
      }
    }
    return false;
  }
}

// Returns >0 on message received, 0 on EOF, -1 on error (errno set).
ssize_t RecvScmRights(int sock_fd, UniqueFd* out_fd, std::vector<std::byte>* out_payload) {
  std::vector<std::byte> buf(kDomainRecvChunkBytes);
  iovec iov{.iov_base = buf.data(), .iov_len = buf.size()};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4U)] = {};

  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);

  const ssize_t n = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
  if (n <= 0) {
    return n;
  }

  buf.resize(static_cast<size_t>(n));
  if (out_payload != nullptr) {
    *out_payload = std::move(buf);
  }

  UniqueFd received_fd;
  for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
      const size_t data_bytes = static_cast<size_t>(cmsg->cmsg_len) - CMSG_LEN(0);
      const size_t fd_count = data_bytes / sizeof(int);
      const unsigned char* data_ptr = CMSG_DATA(cmsg);
      for (size_t i = 0; i < fd_count; ++i) {
        int fd = -1;
        std::memcpy(&fd, data_ptr + (i * sizeof(int)), sizeof(int));
        if (!received_fd.Valid()) {
          received_fd.Reset(fd);
        } else if (fd >= 0) {
          ::close(fd);
        }
      }
    }
  }
  if (out_fd != nullptr) {
    *out_fd = std::move(received_fd);
  }
  return n;
}

}  // namespace

// -----------------------------------------------------------------------------
// TransportSessionDomain
// -----------------------------------------------------------------------------

TransportSessionDomain::TransportSessionDomain(
    std::shared_ptr<TaskQueue> task_queue,
    boost::asio::local::stream_protocol::socket socket,
    const TransportSessionConfig& config,
    std::string socket_path)
    : task_queue_(std::move(task_queue)),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(std::move(socket)),
      config_(config),
      socket_path_(std::move(socket_path)),
      parser_(config.framing, kDefaultReceiverInitialCapacity),
      recv_chunk_(kDomainRecvChunkBytes) {}

TransportSessionDomain::~TransportSessionDomain() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (socket_.is_open()) {
      boost::system::error_code ec;
      socket_.shutdown(boost::asio::local::stream_protocol::socket::shutdown_both, ec);
    }
  }
  if (fd_recv_thread_.joinable()) {
    fd_recv_thread_.request_stop();
    if (fd_recv_thread_.get_id() == std::this_thread::get_id()) {
      fd_recv_thread_.detach();
    } else {
      fd_recv_thread_.join();
    }
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  boost::system::error_code ec;
  if (socket_.is_open()) {
    socket_.close(ec);
  }
}

NetworkEndpoint TransportSessionDomain::LocalEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

NetworkEndpoint TransportSessionDomain::RemoteEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

void TransportSessionDomain::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionDomain::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (socket_.is_open()) {
    ApplyDomainBufOptions(socket_.native_handle(), config_.send_buffer_bytes,
                          config_.recv_buffer_bytes);
  }

  if (config_.fd_sharing_flag) {
    UniqueFd recv_fd;
    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (!socket_.is_open()) {
        running_.store(false, std::memory_order_release);
        return false;
      }
      recv_fd = DupSocketForRecv(socket_.native_handle());
    }
    if (!recv_fd.Valid()) {
      running_.store(false, std::memory_order_release);
      return false;
    }
    auto weak_self = weak_from_this();
    fd_recv_thread_ = std::jthread([weak_self, recv_fd = std::move(recv_fd)](
                                       std::stop_token st) mutable {
      FdRecvLoop(weak_self, std::move(recv_fd), std::move(st));
    });
  } else {
    auto weak_self = weak_from_this();
    boost::asio::post(strand_, [weak_self]() {
      if (auto self = weak_self.lock()) {
        self->StartRawAsyncRecv();
      }
    });
  }
  return true;
}

void TransportSessionDomain::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);

  if (fd_recv_thread_.joinable()) {
    fd_recv_thread_.request_stop();
    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (socket_.is_open()) {
        boost::system::error_code ec;
        socket_.shutdown(boost::asio::local::stream_protocol::socket::shutdown_both, ec);
      }
    }
    if (fd_recv_thread_.get_id() == std::this_thread::get_id()) {
      fd_recv_thread_.detach();
    } else {
      fd_recv_thread_.join();
    }
  }

  if (!config_.fd_sharing_flag && !task_queue_->IsCurrentThread()) {
    if (task_queue_->IsRunning()) {
      auto self = weak_from_this().lock();
      bool closed_on_strand = false;
      if (self != nullptr) {
        auto weak_self = weak_from_this();
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        boost::asio::post(strand_, [weak_self, done]() {
          if (auto locked = weak_self.lock()) {
            std::lock_guard<std::mutex> lock(locked->send_mutex_);
            boost::system::error_code ec;
            if (locked->socket_.is_open()) {
              locked->socket_.cancel(ec);
              locked->socket_.close(ec);
            }
          }
          done->set_value();
        });
        closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
      }
      if (closed_on_strand) {
        return;
      }
    } else {
      (void)task_queue_->WaitUntilStopped();
    }
  }

  std::lock_guard<std::mutex> lock(send_mutex_);
  boost::system::error_code ec;
  if (socket_.is_open()) {
    socket_.cancel(ec);
    socket_.close(ec);
  }
}

bool TransportSessionDomain::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                      const TransportMediaMetadata& /*meta*/) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }
  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  if (closed_.load(std::memory_order_acquire) || !socket_.is_open()) {
    return false;
  }
  return SendRawChunked(socket_.native_handle(), framed);
}

bool TransportSessionDomain::SendFd(int fd, std::span<const std::byte> payload) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !config_.fd_sharing_flag) {
    return false;
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  if (closed_.load(std::memory_order_acquire) || !socket_.is_open()) {
    return false;
  }
  return SendScmRights(socket_.native_handle(), fd, payload);
}

void TransportSessionDomain::StartRawAsyncRecv() {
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
                  [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
                    if (obs != nullptr) {
                      std::vector<std::byte> copy(payload.begin(), payload.end());
                      obs->OnReceiveData(ch, std::move(copy), peer);
                    }
                  });
              if (!ok) {
                self->FailAndClose(EINVAL, "Domain framing parse error");
                return;
              }
            }
            self->StartRawAsyncRecv();
          }));
}

void TransportSessionDomain::FdRecvLoop(std::weak_ptr<TransportSessionDomain> weak_self,
                                        UniqueFd recv_fd, std::stop_token stop_token) {
  if (!recv_fd.Valid()) {
    return;
  }
  while (!stop_token.stop_requested()) {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }

    pollfd pfd{
        .fd = recv_fd.Get(),
        .events = POLLIN | POLLERR | POLLHUP | POLLNVAL,
        .revents = 0,
    };
    const int pr = ::poll(&pfd, 1, kDomainPollTimeoutMs);
    if (pr == 0) {
      continue;
    }
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      self->FailAndClose(errno, "Domain poll error");
      return;
    }
    if ((pfd.revents & POLLIN) != 0) {
      UniqueFd fd;
      std::vector<std::byte> payload;
      const ssize_t n = RecvScmRights(pfd.fd, &fd, &payload);
      if (n == 0) {
        self->FailAndClose(0, "Domain peer EOF");
        return;
      }
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        self->FailAndClose(errno, "Domain recvmsg error");
        return;
      }

      std::shared_ptr<ITransportSessionObserver> obs;
      {
        std::lock_guard<std::mutex> lock(self->observer_mutex_);
        obs = self->observer_.lock();
      }
      if (obs != nullptr) {
        if (fd.Valid()) {
          obs->OnReceiveFd(std::move(fd), std::move(payload));
        } else {
          obs->OnReceiveData(kChannelInvalid, std::move(payload), self->RemoteEndpoint());
        }
      }
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      self->FailAndClose(ECONNRESET, "Domain socket hangup/error");
      return;
    }
  }
}

void TransportSessionDomain::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    boost::system::error_code ec;
    if (socket_.is_open()) {
      socket_.close(ec);
    }
  }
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
// TransportServerDomain
// -----------------------------------------------------------------------------

TransportServerDomain::TransportServerDomain(const TransportServerConfig& config,
                                             std::shared_ptr<TaskQueue> task_queue)
    : config_(config),
      socket_path_(config.local_addr.host),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("domain-srv")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      acceptor_(strand_),
      accept_backoff_timer_(strand_) {
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportServerDomain::~TransportServerDomain() {
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  accept_backoff_timer_.cancel();
  boost::system::error_code ec;
  acceptor_.close(ec);
  if (!socket_path_.empty()) {
    (void)SafeUnlinkStaleDomainSocket(socket_path_);
  }
}

bool TransportServerDomain::Start(std::weak_ptr<ITransportServerObserver> observer) {
  if (socket_path_.empty()) {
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

  if (!SafeUnlinkStaleDomainSocket(socket_path_)) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  boost::system::error_code ec;
  const boost::asio::local::stream_protocol::endpoint ep(socket_path_);
  acceptor_.open(ep.protocol(), ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  ec.clear();
  ApplyDomainBufOptions(acceptor_.native_handle(), config_.accept_buffer_bytes,
                        config_.accept_buffer_bytes);
  const mode_t mode = config_.socket_mode != 0U ? static_cast<mode_t>(config_.socket_mode)
                                                : static_cast<mode_t>(0600U);
  (void)::fchmod(acceptor_.native_handle(), mode);

  acceptor_.bind(ep, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  (void)::chmod(socket_path_.c_str(), mode);

  acceptor_.listen(kDomainListenBacklog, ec);
  if (ec) {
    acceptor_.close(ec);
    (void)SafeUnlinkStaleDomainSocket(socket_path_);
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

void TransportServerDomain::Stop() {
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
    if (!socket_path_.empty()) {
      (void)SafeUnlinkStaleDomainSocket(socket_path_);
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

NetworkEndpoint TransportServerDomain::BoundEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

void TransportServerDomain::StartAccept() {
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
      if (!VerifyDomainPeerSameUid(sock->native_handle())) {
        boost::system::error_code close_ec;
        sock->close(close_ec);
        self->StartAccept();
        return;
      }
      TransportSessionConfig sess_cfg{};
      sess_cfg.type = TransportType::kDomain;
      sess_cfg.framing = self->config_.session_framing;
      sess_cfg.fd_sharing_flag = self->config_.fd_sharing_flag;
      sess_cfg.send_buffer_bytes = self->config_.accept_buffer_bytes;
      sess_cfg.recv_buffer_bytes = self->config_.accept_buffer_bytes;
      auto session = std::make_shared<TransportSessionDomain>(
          self->task_queue_, std::move(*sock), sess_cfg, self->socket_path_);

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
      OPENPICO_LOG_WARN("Domain accept error (backing off {} ms, count={}): {}",
                        kDomainAcceptBackoffMs, err_n, ec.message());
    }
    self->accept_backoff_timer_.expires_after(std::chrono::milliseconds(kDomainAcceptBackoffMs));
    self->accept_backoff_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
      auto locked = weak_self.lock();
      if (locked && !timer_ec && locked->running_.load(std::memory_order_acquire)) {
        locked->StartAccept();
      }
    });
  });
}

// -----------------------------------------------------------------------------
// TransportClientDomain
// -----------------------------------------------------------------------------

TransportClientDomain::TransportClientDomain(const TransportClientConfig& config,
                                             std::shared_ptr<TaskQueue> task_queue)
    : config_(config),
      socket_path_(config.remote_addr.host),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("domain-cli")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(strand_),
      parser_(config.framing, kDefaultReceiverInitialCapacity),
      recv_chunk_(kDomainRecvChunkBytes) {
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportClientDomain::~TransportClientDomain() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (socket_.is_open()) {
      boost::system::error_code ec;
      socket_.shutdown(boost::asio::local::stream_protocol::socket::shutdown_both, ec);
    }
  }
  if (fd_recv_thread_.joinable()) {
    fd_recv_thread_.request_stop();
    if (fd_recv_thread_.get_id() == std::this_thread::get_id()) {
      fd_recv_thread_.detach();
    } else {
      fd_recv_thread_.join();
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  boost::system::error_code ec;
  if (socket_.is_open()) {
    socket_.close(ec);
  }
}

NetworkEndpoint TransportClientDomain::LocalEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

NetworkEndpoint TransportClientDomain::RemoteEndpoint() const {
  return NetworkEndpoint{.host = socket_path_, .port = 0U};
}

void TransportClientDomain::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportClientDomain::Start() {
  if (socket_path_.empty()) {
    return false;
  }
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  boost::system::error_code ec;
  const boost::asio::local::stream_protocol::endpoint ep(socket_path_);
  socket_.connect(ep, ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  ApplyDomainBufOptions(socket_.native_handle(), config_.send_buffer_bytes,
                        config_.recv_buffer_bytes);

  if (config_.fd_sharing_flag) {
    UniqueFd recv_fd;
    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (!socket_.is_open()) {
        running_.store(false, std::memory_order_release);
        return false;
      }
      recv_fd = DupSocketForRecv(socket_.native_handle());
    }
    if (!recv_fd.Valid()) {
      boost::system::error_code close_ec;
      socket_.close(close_ec);
      running_.store(false, std::memory_order_release);
      return false;
    }
    auto weak_self = weak_from_this();
    fd_recv_thread_ = std::jthread([weak_self, recv_fd = std::move(recv_fd)](
                                       std::stop_token st) mutable {
      FdRecvLoop(weak_self, std::move(recv_fd), std::move(st));
    });
  } else {
    auto weak_self = weak_from_this();
    boost::asio::post(strand_, [weak_self]() {
      if (auto self = weak_self.lock()) {
        self->StartRawAsyncRecv();
      }
    });
  }
  return true;
}

void TransportClientDomain::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);

  if (fd_recv_thread_.joinable()) {
    fd_recv_thread_.request_stop();
    {
      std::lock_guard<std::mutex> lock(send_mutex_);
      if (socket_.is_open()) {
        boost::system::error_code ec;
        socket_.shutdown(boost::asio::local::stream_protocol::socket::shutdown_both, ec);
      }
    }
    if (fd_recv_thread_.get_id() == std::this_thread::get_id()) {
      fd_recv_thread_.detach();
    } else {
      fd_recv_thread_.join();
    }
  }

  if (!config_.fd_sharing_flag && !task_queue_->IsCurrentThread()) {
    if (task_queue_->IsRunning()) {
      auto self = weak_from_this().lock();
      bool closed_on_strand = false;
      if (self != nullptr) {
        auto weak_self = weak_from_this();
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        boost::asio::post(strand_, [weak_self, done]() {
          if (auto locked = weak_self.lock()) {
            std::lock_guard<std::mutex> lock(locked->send_mutex_);
            boost::system::error_code ec;
            if (locked->socket_.is_open()) {
              locked->socket_.cancel(ec);
              locked->socket_.close(ec);
            }
          }
          done->set_value();
        });
        closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
      }
      if (!closed_on_strand) {
        std::lock_guard<std::mutex> lock(send_mutex_);
        boost::system::error_code ec;
        if (socket_.is_open()) {
          socket_.cancel(ec);
          socket_.close(ec);
        }
      }
      if (owns_task_queue_ && task_queue_ != nullptr) {
        task_queue_->Stop();
      }
      return;
    }
    (void)task_queue_->WaitUntilStopped();
  }

  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    boost::system::error_code ec;
    if (socket_.is_open()) {
      socket_.cancel(ec);
      socket_.close(ec);
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool TransportClientDomain::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                     const TransportMediaMetadata& /*meta*/) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }
  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  if (closed_.load(std::memory_order_acquire) || !socket_.is_open()) {
    return false;
  }
  return SendRawChunked(socket_.native_handle(), framed);
}

bool TransportClientDomain::SendFd(int fd, std::span<const std::byte> payload) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !config_.fd_sharing_flag) {
    return false;
  }
  std::lock_guard<std::mutex> lock(send_mutex_);
  if (closed_.load(std::memory_order_acquire) || !socket_.is_open()) {
    return false;
  }
  return SendScmRights(socket_.native_handle(), fd, payload);
}

void TransportClientDomain::StartRawAsyncRecv() {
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
            self->FailAndClose(EINVAL, "Domain client framing parse error");
            return;
          }
        }
        self->StartRawAsyncRecv();
      });
}

void TransportClientDomain::FdRecvLoop(std::weak_ptr<TransportClientDomain> weak_self,
                                       UniqueFd recv_fd, std::stop_token stop_token) {
  if (!recv_fd.Valid()) {
    return;
  }
  while (!stop_token.stop_requested()) {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }

    pollfd pfd{
        .fd = recv_fd.Get(),
        .events = POLLIN | POLLERR | POLLHUP | POLLNVAL,
        .revents = 0,
    };
    const int pr = ::poll(&pfd, 1, kDomainPollTimeoutMs);
    if (pr == 0) {
      continue;
    }
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      self->FailAndClose(errno, "Domain client poll error");
      return;
    }
    if ((pfd.revents & POLLIN) != 0) {
      UniqueFd fd;
      std::vector<std::byte> payload;
      const ssize_t n = RecvScmRights(pfd.fd, &fd, &payload);
      if (n == 0) {
        self->FailAndClose(0, "Domain client peer EOF");
        return;
      }
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        self->FailAndClose(errno, "Domain client recvmsg error");
        return;
      }

      std::shared_ptr<ITransportSessionObserver> obs;
      {
        std::lock_guard<std::mutex> lock(self->observer_mutex_);
        obs = self->observer_.lock();
      }
      if (obs != nullptr) {
        if (fd.Valid()) {
          obs->OnReceiveFd(std::move(fd), std::move(payload));
        } else {
          obs->OnReceiveData(kChannelInvalid, std::move(payload), self->RemoteEndpoint());
        }
      }
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      self->FailAndClose(ECONNRESET, "Domain client hangup/error");
      return;
    }
  }
}

void TransportClientDomain::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    boost::system::error_code ec;
    if (socket_.is_open()) {
      socket_.close(ec);
    }
  }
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
