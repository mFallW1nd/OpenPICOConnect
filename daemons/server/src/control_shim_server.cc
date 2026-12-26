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
constexpr auto kControlReadTimeout = std::chrono::milliseconds(1000);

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
                                            bool owns_tq, StatusProviderFn provider)
    : socket_path(std::move(path)),
      owns_task_queue(owns_tq),
      task_queue(std::move(tq)),
      strand(boost::asio::make_strand(task_queue->Executor())),
      acceptor(task_queue->IoContext()),
      status_provider(std::move(provider)) {}

ControlShimServer::ControlShimServer(std::string socket_path,
                                     std::shared_ptr<base::TaskQueue> task_queue,
                                     StatusProviderFn status_provider)
    : socket_path_(socket_path) {
  const bool owns_tq = (task_queue == nullptr);
  auto tq = owns_tq ? std::make_shared<base::TaskQueue>("ctrl-shim-io") : std::move(task_queue);
  state_ = std::make_shared<SharedState>(std::move(socket_path), std::move(tq), owns_tq,
                                         std::move(status_provider));
}

ControlShimServer::~ControlShimServer() {
  Stop();
}

bool ControlShimServer::IsRunning() const noexcept {
  return state_ && state_->running.load(std::memory_order_acquire);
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
  const boost::asio::local::stream_protocol::endpoint ep(state_->socket_path);
  state_->acceptor.open(ep.protocol(), ec);
  if (!ec) {
    (void)::fchmod(state_->acceptor.native_handle(), 0600);
    state_->acceptor.bind(ep, ec);
  }
  if (!ec) {
    (void)::chmod(state_->socket_path.c_str(), 0600);
    state_->acceptor.listen(128, ec);
  }
  if (ec) {
    OPENPICO_LOG_ERROR("ControlShimServer failed to bind {}: {}", state_->socket_path,
                       ec.message());
    state_->running.store(false, std::memory_order_release);
    boost::system::error_code close_ec;
    state_->acceptor.close(close_ec);
    return false;
  }

  StartAccept(state_);
  return true;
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
  auto* raw_state = self_state.get();
  if (self_state->task_queue->IsRunning() && !self_state->task_queue->IsCurrentThread()) {
    auto done = std::make_shared<std::promise<void>>();
    auto fut = done->get_future();
    boost::asio::post(self_state->strand, [raw_state, done]() {
      boost::system::error_code ec;
      if (raw_state->acceptor.is_open()) {
        raw_state->acceptor.cancel(ec);
        raw_state->acceptor.close(ec);
      }
      done->set_value();
    });
    try {
      fut.get();
    } catch (const std::future_error&) {
    }
  } else {
    boost::system::error_code ec;
    if (state_->acceptor.is_open()) {
      state_->acceptor.cancel(ec);
      state_->acceptor.close(ec);
    }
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
  auto socket = std::make_shared<boost::asio::local::stream_protocol::socket>(
      state->task_queue->IoContext());
  std::weak_ptr<SharedState> weak_state = state;
  state->acceptor.async_accept(
      *socket,
      boost::asio::bind_executor(
          state->strand, [weak_state, socket](const boost::system::error_code& ec) {
            auto st = weak_state.lock();
            if (!st || !st->running.load(std::memory_order_acquire)) {
              return;
            }
            if (!ec) {
              HandleClientSocket(st, socket);
            }
            if (ec != boost::asio::error::operation_aborted) {
              StartAccept(st);
            }
          }));
}

void ControlShimServer::HandleClientSocket(
    const std::shared_ptr<SharedState>& state,
    std::shared_ptr<boost::asio::local::stream_protocol::socket> socket) {
  if (!VerifyPeerSameUid(socket->native_handle())) {
    boost::system::error_code close_ec;
    socket->close(close_ec);
    return;
  }
  auto buf = std::make_shared<boost::asio::streambuf>(kMaxControlLineBytes);
  auto timer = std::make_shared<boost::asio::steady_timer>(state->strand, kControlReadTimeout);
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::weak_ptr<SharedState> weak_state = state;

  timer->async_wait([socket, done](const boost::system::error_code& ec) {
    if (ec || done->exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    boost::system::error_code close_ec;
    socket->close(close_ec);
  });

  boost::asio::async_read_until(
      *socket, *buf, '\n',
      boost::asio::bind_executor(
          state->strand,
          [weak_state, socket, buf, timer, done](const boost::system::error_code& ec,
                                                 size_t /*bytes_transferred*/) {
            timer->cancel();
            if (done->exchange(true, std::memory_order_acq_rel)) {
              return;
            }
            auto st = weak_state.lock();
            if (!st || ec || !st->running.load(std::memory_order_acquire)) {
              boost::system::error_code close_ec;
              socket->close(close_ec);
              return;
            }
            std::istream is(buf.get());
            std::string line;
            std::getline(is, line);
            auto reply = std::make_shared<std::string>(EvaluateCommand(st->status_provider, line));
            boost::asio::async_write(
                *socket, boost::asio::buffer(*reply),
                boost::asio::bind_executor(
                    st->strand, [socket, reply](const boost::system::error_code& /*wec*/,
                                                size_t /*written*/) {
                      boost::system::error_code shut_ec;
                      socket->shutdown(boost::asio::local::stream_protocol::socket::shutdown_send,
                                       shut_ec);
                      socket->close(shut_ec);
                    }));
          }));
}

}  // namespace openpico::server
