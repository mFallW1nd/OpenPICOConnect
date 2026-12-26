#include "openpico/server/control_shim_server.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <future>
#include <sstream>
#include <utility>
#include <vector>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>

#include "openpico/base/log.h"

namespace openpico::server {

namespace {

constexpr size_t kMaxControlLineBytes = 512U;
constexpr auto kControlStopWaitTimeout = std::chrono::milliseconds(500);

bool SafeUnlinkSocketIfStale(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return true;  // Does not exist
    }
    OPENPICO_LOG_ERROR("ControlShimServer failed to lstat '{}': errno={}", path, errno);
    return false;
  }
  if (!S_ISSOCK(st.st_mode)) {
    OPENPICO_LOG_ERROR("ControlShimServer refusing to unlink non-socket path '{}'", path);
    return false;
  }
  if (::unlink(path.c_str()) != 0) {
    OPENPICO_LOG_ERROR("ControlShimServer failed to unlink stale socket '{}'", path);
    return false;
  }
  return true;
}

bool VerifyPeerSameUid(int fd) {
  struct ucred cred {};
  socklen_t len = sizeof(cred);
  if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) {
    OPENPICO_LOG_WARN("ControlShimServer failed to read SO_PEERCRED");
    return false;
  }
  if (cred.uid != ::geteuid()) {
    OPENPICO_LOG_WARN("ControlShimServer rejected peer uid={} (expected uid={})", cred.uid,
                      ::geteuid());
    return false;
  }
  return true;
}

std::vector<std::string> SplitWhitespace(std::string_view line) {
  std::vector<std::string> tokens;
  size_t i = 0U;
  while (i < line.size()) {
    while (i < line.size() &&
           (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) {
      ++i;
    }
    const size_t start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' &&
           line[i] != '\n') {
      ++i;
    }
    if (i > start) {
      tokens.emplace_back(line.substr(start, i - start));
    }
  }
  return tokens;
}

}  // namespace

ControlShimServer::SharedState::SharedState(std::string path, std::shared_ptr<base::TaskQueue> tq,
                                            bool owns_tq, StatusProviderFn provider,
                                            std::chrono::milliseconds io_timeout)
    : socket_path(std::move(path)),
      owns_task_queue(owns_tq),
      task_queue(std::move(tq)),
      strand(boost::asio::make_strand(task_queue->Executor())),
      acceptor(task_queue->IoContext()),
      accept_retry_timer(strand),
      status_provider(std::move(provider)),
      client_io_timeout(io_timeout.count() > 0 ? io_timeout : kDefaultControlShimIoTimeout) {}

ControlShimServer::ControlShimServer(std::string socket_path,
                                     std::shared_ptr<base::TaskQueue> task_queue,
                                     StatusProviderFn status_provider,
                                     std::chrono::milliseconds client_io_timeout)
    : socket_path_(socket_path) {
  const bool owns_tq = (task_queue == nullptr);
  auto tq = owns_tq ? std::make_shared<base::TaskQueue>("ctrl-shim-io") : std::move(task_queue);
  state_ = std::make_shared<SharedState>(std::move(socket_path), std::move(tq), owns_tq,
                                         std::move(status_provider), client_io_timeout);
}

ControlShimServer::~ControlShimServer() {
  Stop();
}

bool ControlShimServer::IsRunning() const noexcept {
  return state_ && state_->running.load(std::memory_order_acquire);
}

size_t ControlShimServer::ActiveClientCount() const noexcept {
  if (!state_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(state_->io_mutex);
  return state_->active_clients.size();
}

std::string ControlShimServer::EvaluateCommand(const StatusProviderFn& provider,
                                               std::string_view line) {
  const auto tokens = SplitWhitespace(line);
  if (tokens.empty()) {
    return "failed command-not-implement\n";
  }
  if (tokens[0] == "check_permission" && tokens.size() >= 2U && tokens[1] == "microphone") {
    return "authorized\n";
  }
  if (tokens[0] == "request_permission" && tokens.size() >= 2U && tokens[1] == "microphone") {
    return "success\n";
  }
  if (tokens[0] == "status") {
    if (provider) {
      std::string s = provider();
      if (s.empty() || s.back() != '\n') {
        s.push_back('\n');
      }
      return s;
    }
    return R"({"running":true})" "\n";
  }
  return "failed command-not-implement\n";
}

std::string ControlShimServer::HandleCommandLine(std::string_view line) const {
  return EvaluateCommand(state_->status_provider, line);
}

bool ControlShimServer::Start() {
  if (socket_path_.empty()) {
    return false;
  }
  bool expected = false;
  if (!state_->running.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  if (state_->owns_task_queue && !state_->task_queue->IsRunning()) {
    state_->task_queue->Start();
  }

  if (!SafeUnlinkSocketIfStale(state_->socket_path)) {
    state_->running.store(false, std::memory_order_release);
    return false;
  }

  boost::system::error_code ec;
  bool bound = false;
  {
    std::lock_guard<std::mutex> lock(state_->io_mutex);
    const boost::asio::local::stream_protocol::endpoint ep(state_->socket_path);
    state_->acceptor.open(ep.protocol(), ec);
    if (!ec) {
      (void)::fchmod(state_->acceptor.native_handle(), 0600);
      state_->acceptor.bind(ep, ec);
    }
    if (!ec) {
      bound = true;
      (void)::chmod(state_->socket_path.c_str(), 0600);
      state_->acceptor.listen(128, ec);
    }
    if (ec) {
      boost::system::error_code close_ec;
      state_->acceptor.close(close_ec);
    }
  }
  if (ec) {
    if (bound) {
      (void)SafeUnlinkSocketIfStale(state_->socket_path);
    }
    OPENPICO_LOG_ERROR("ControlShimServer failed to bind {}: {}", state_->socket_path,
                       ec.message());
    state_->running.store(false, std::memory_order_release);
    return false;
  }

  StartAccept(state_);
  return true;
}

void ControlShimServer::CloseAll(const std::shared_ptr<SharedState>& state) {
  if (!state) {
    return;
  }
  std::vector<std::shared_ptr<UnixSocket>> clients;
  {
    std::lock_guard<std::mutex> lock(state->io_mutex);
    boost::system::error_code ec;
    state->accept_retry_timer.cancel();
    if (state->acceptor.is_open()) {
      state->acceptor.cancel(ec);
      state->acceptor.close(ec);
    }
    clients.reserve(state->active_clients.size());
    for (const auto& sock : state->active_clients) {
      clients.push_back(sock);
    }
    state->active_clients.clear();
  }
  for (const auto& sock : clients) {
    if (sock) {
      boost::system::error_code close_ec;
      sock->cancel(close_ec);
      sock->close(close_ec);
    }
  }
}

void ControlShimServer::Stop() {
  if (!state_) {
    return;
  }
  bool expected = true;
  if (!state_->running.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    if (state_->owns_task_queue && state_->task_queue && state_->task_queue->IsRunning() &&
        !state_->task_queue->IsCurrentThread()) {
      state_->task_queue->Stop();
    }
    return;
  }

  auto self_state = state_;
  if (self_state->task_queue->IsRunning() && !self_state->task_queue->IsCurrentThread()) {
    auto done = std::make_shared<std::promise<void>>();
    auto fut = done->get_future();
    boost::asio::post(self_state->strand, [self_state, done]() {
      CloseAll(self_state);
      done->set_value();
    });
    if (fut.wait_for(kControlStopWaitTimeout) != std::future_status::ready) {
      // Fallback close if TaskQueue stopped before the strand handler executed.
      CloseAll(self_state);
    }
  } else {
    CloseAll(self_state);
  }

  if (!state_->socket_path.empty()) {
    (void)SafeUnlinkSocketIfStale(state_->socket_path);
  }

  if (state_->owns_task_queue && state_->task_queue && !state_->task_queue->IsCurrentThread()) {
    state_->task_queue->Stop();
  }
}

void ControlShimServer::StartAccept(const std::shared_ptr<SharedState>& state) {
  if (!state || !state->running.load(std::memory_order_acquire)) {
    return;
  }
  auto socket = std::make_shared<UnixSocket>(state->task_queue->IoContext());
  std::weak_ptr<SharedState> weak_state = state;
  std::lock_guard<std::mutex> lock(state->io_mutex);
  if (!state->running.load(std::memory_order_acquire) || !state->acceptor.is_open()) {
    return;
  }
  state->acceptor.async_accept(
      *socket,
      boost::asio::bind_executor(
          state->strand, [weak_state, socket](const boost::system::error_code& ec) {
            auto st = weak_state.lock();
            if (!st || !st->running.load(std::memory_order_acquire)) {
              boost::system::error_code close_ec;
              socket->close(close_ec);
              return;
            }
            if (!ec) {
              if (!VerifyPeerSameUid(socket->native_handle())) {
                boost::system::error_code close_ec;
                socket->close(close_ec);
              } else {
                bool accepted = false;
                {
                  std::lock_guard<std::mutex> io_lock(st->io_mutex);
                  if (st->running.load(std::memory_order_acquire) &&
                      st->active_clients.size() < kMaxControlShimClients) {
                    st->active_clients.insert(socket);
                    accepted = true;
                  }
                }
                if (accepted) {
                  HandleClientSocket(st, socket);
                } else {
                  const uint64_t n = st->cap_reject_count.fetch_add(1U, std::memory_order_relaxed);
                  if (n < 5U || (n % 50U) == 0U) {
                    OPENPICO_LOG_WARN(
                        "ControlShimServer active client cap ({}) reached; rejecting client #{}",
                        kMaxControlShimClients, n + 1U);
                  }
                  boost::system::error_code close_ec;
                  socket->close(close_ec);
                }
              }
              StartAccept(st);
              return;
            }
            if (ec != boost::asio::error::operation_aborted) {
              OPENPICO_LOG_WARN("ControlShimServer accept error ({}); retrying after {} ms",
                                ec.message(), kControlShimAcceptBackoff.count());
              std::lock_guard<std::mutex> io_lock(st->io_mutex);
              if (st->running.load(std::memory_order_acquire)) {
                st->accept_retry_timer.expires_after(kControlShimAcceptBackoff);
                st->accept_retry_timer.async_wait(
                    [weak_state](const boost::system::error_code& tec) {
                      if (tec) {
                        return;
                      }
                      if (auto locked = weak_state.lock()) {
                        StartAccept(locked);
                      }
                    });
              }
            }
          }));
}

void ControlShimServer::HandleClientSocket(const std::shared_ptr<SharedState>& state,
                                           std::shared_ptr<UnixSocket> socket) {
  auto buf = std::make_shared<boost::asio::streambuf>(kMaxControlLineBytes);
  auto timer = std::make_shared<boost::asio::steady_timer>(state->strand, state->client_io_timeout);
  auto closed = std::make_shared<std::atomic<bool>>(false);
  std::weak_ptr<SharedState> weak_state = state;

  auto finish_client = [weak_state, socket, timer, closed](bool graceful_shutdown) {
    if (closed->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    timer->cancel();
    if (auto st = weak_state.lock()) {
      std::lock_guard<std::mutex> lock(st->io_mutex);
      st->active_clients.erase(socket);
    }
    boost::system::error_code ec;
    if (graceful_shutdown && socket->is_open()) {
      socket->shutdown(UnixSocket::shutdown_send, ec);
    }
    if (socket->is_open()) {
      socket->close(ec);
    }
  };

  timer->async_wait([finish_client](const boost::system::error_code& ec) {
    if (!ec) {
      finish_client(false);
    }
  });

  boost::asio::async_read_until(
      *socket, *buf, '\n',
      boost::asio::bind_executor(
          state->strand,
          [weak_state, socket, buf, timer, closed, finish_client](
              const boost::system::error_code& ec, size_t /*bytes_transferred*/) {
            auto st = weak_state.lock();
            if (!st || ec || closed->load(std::memory_order_acquire) ||
                !st->running.load(std::memory_order_acquire)) {
              finish_client(false);
              return;
            }
            std::istream is(buf.get());
            std::string line;
            std::getline(is, line);
            auto reply = std::make_shared<std::string>(EvaluateCommand(st->status_provider, line));

            // Re-arm deadline timer across async_write to prevent slow-loris FD/buffer leaks.
            timer->expires_after(st->client_io_timeout);
            timer->async_wait([finish_client](const boost::system::error_code& tec) {
              if (!tec) {
                finish_client(false);
              }
            });

            boost::asio::async_write(
                *socket, boost::asio::buffer(*reply),
                boost::asio::bind_executor(
                    st->strand, [reply, finish_client](const boost::system::error_code& wec,
                                                       size_t /*written*/) {
                      finish_client(!wec);
                    }));
          }));
}

}  // namespace openpico::server
