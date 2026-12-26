#include "openpico/protocol/manual_server.h"

#include <charconv>
#include <chrono>
#include <future>
#include <istream>
#include <limits>
#include <utility>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/streambuf.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::protocol {

std::optional<ManualDetectLine> ParseManualDetectLine(std::string_view line) {
  if (line.size() > kMaxManualLineBytes) {
    return std::nullopt;
  }
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    return std::nullopt;
  }

  const size_t sep = line.find(' ');
  if (sep == std::string_view::npos || sep == 0U) {
    return std::nullopt;
  }

  size_t port_pos = sep + 1U;
  while (port_pos < line.size() && line[port_pos] == ' ') {
    ++port_pos;
  }
  if (port_pos >= line.size()) {
    return std::nullopt;
  }

  const std::string_view id_part = line.substr(0, sep);
  const std::string_view port_part = line.substr(port_pos);

  for (char ch : id_part) {
    if (ch <= ' ' || ch == '\x7f') {
      return std::nullopt;
    }
  }

  uint32_t port_val = 0;
  const char* begin = port_part.data();
  const char* end = port_part.data() + port_part.size();
  const auto [ptr, ec] = std::from_chars(begin, end, port_val);
  if (ec != std::errc{} || ptr != end || port_val == 0U ||
      port_val > std::numeric_limits<uint16_t>::max()) {
    return std::nullopt;
  }

  return ManualDetectLine{
      .service_id = std::string(id_part),
      .tcp_port = static_cast<uint16_t>(port_val),
  };
}

ManualServer::ManualServer(ManualServerConfig config, std::shared_ptr<base::TaskQueue> task_queue)
    : config_(std::move(config)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("manual-io")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      acceptor_(strand_) {}

ManualServer::~ManualServer() {
  Stop();
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool ManualServer::Start(std::string local_service_id, uint16_t /*local_tcp_port*/,
                         PeerCallback cb) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_service_id_ = std::move(local_service_id);
    peer_callback_ = std::move(cb);
    pending_peers_.clear();
  }

  boost::system::error_code ec;
  acceptor_.open(boost::asio::ip::tcp::v4(), ec);
  if (ec) {
    OPENPICO_LOG_ERROR("ManualServer open failed: {}", ec.message());
    running_.store(false, std::memory_order_release);
    if (owns_task_queue_ && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return false;
  }

  acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  if (ec) {
    ec.clear();
  }

  boost::asio::ip::address_v4 bind_addr = boost::asio::ip::address_v4::any();
  if (!config_.bind_host.empty() && config_.bind_host != "0.0.0.0") {
    auto parsed = boost::asio::ip::make_address_v4(config_.bind_host, ec);
    if (!ec) {
      bind_addr = parsed;
    } else {
      OPENPICO_LOG_WARN("ManualServer invalid bind host '{}', falling back to 0.0.0.0",
                        config_.bind_host);
      ec.clear();
    }
  }

  const boost::asio::ip::tcp::endpoint local_ep(bind_addr, config_.bind_port);
  acceptor_.bind(local_ep, ec);
  if (ec) {
    OPENPICO_LOG_ERROR("ManualServer bind {}:{} failed: {}", bind_addr.to_string(),
                       config_.bind_port, ec.message());
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    if (owns_task_queue_ && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return false;
  }

  acceptor_.listen(kManualListenBacklog, ec);
  if (ec) {
    OPENPICO_LOG_ERROR("ManualServer listen failed: {}", ec.message());
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    if (owns_task_queue_ && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return false;
  }

  const auto bound = acceptor_.local_endpoint(ec);
  if (!ec) {
    bound_port_.store(bound.port(), std::memory_order_release);
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAccept();
    }
  });
  return true;
}

void ManualServer::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  bound_port_.store(0U, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    peer_callback_ = nullptr;
    pending_peers_.clear();
  }

  if (task_queue_ != nullptr && task_queue_->IsRunning()) {
    if (!task_queue_->IsCurrentThread()) {
      std::promise<void> done;
      auto fut = done.get_future();
      boost::asio::post(strand_, [this, done = std::move(done)]() mutable {
        boost::system::error_code ec;
        acceptor_.cancel(ec);
        acceptor_.close(ec);
        done.set_value();
      });
      try {
        fut.get();
      } catch (const std::future_error&) {
        boost::system::error_code ec;
        acceptor_.close(ec);
      }
    } else {
      boost::system::error_code ec;
      acceptor_.cancel(ec);
      acceptor_.close(ec);
    }
  } else {
    boost::system::error_code ec;
    acceptor_.close(ec);
  }

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

std::vector<DiscoveredPeer> ManualServer::SnapshotPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> result;
  result.reserve(pending_peers_.size());
  for (const auto& [id, peer] : pending_peers_) {
    (void)id;
    result.push_back(peer);
  }
  return result;
}

std::vector<DiscoveredPeer> ManualServer::DrainPendingPeers() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> result;
  result.reserve(pending_peers_.size());
  for (auto& [id, peer] : pending_peers_) {
    (void)id;
    result.push_back(std::move(peer));
  }
  pending_peers_.clear();
  return result;
}

uint16_t ManualServer::GetManualDetectPort() const noexcept {
  return bound_port_.load(std::memory_order_acquire);
}

void ManualServer::StartAccept() {
  if (!running_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
    return;
  }

  auto socket = std::make_shared<boost::asio::ip::tcp::socket>(strand_);
  auto weak_self = weak_from_this();
  acceptor_.async_accept(*socket, [weak_self, socket](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire)) {
      return;
    }
    if (!ec) {
      self->HandleAcceptedSocket(socket);
    } else if (ec != boost::asio::error::operation_aborted) {
      OPENPICO_LOG_DEBUG("ManualServer accept error: {}", ec.message());
    }
    self->StartAccept();
  });
}

void ManualServer::HandleAcceptedSocket(std::shared_ptr<boost::asio::ip::tcp::socket> socket) {
  auto buf = std::make_shared<boost::asio::streambuf>(kMaxManualLineBytes);
  auto timer = std::make_shared<boost::asio::steady_timer>(strand_);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  auto weak_self = weak_from_this();

  timer->expires_after(std::chrono::milliseconds(config_.read_timeout_ms));
  timer->async_wait([socket, finished](const boost::system::error_code& ec) {
    if (ec == boost::asio::error::operation_aborted) {
      return;
    }
    if (!finished->exchange(true, std::memory_order_acq_rel)) {
      boost::system::error_code close_ec;
      socket->cancel(close_ec);
      socket->close(close_ec);
    }
  });

  boost::asio::async_read_until(
      *socket, *buf, '\n',
      [weak_self, socket, buf, timer, finished](const boost::system::error_code& ec,
                                                size_t /*bytes_transferred*/) {
        if (finished->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        timer->cancel();

        std::string remote_ip;
        boost::system::error_code ep_ec;
        const auto remote_ep = socket->remote_endpoint(ep_ec);
        if (!ep_ec && remote_ep.address().is_v4()) {
          remote_ip = remote_ep.address().to_v4().to_string();
        }

        boost::system::error_code close_ec;
        socket->close(close_ec);

        if (ec || remote_ip.empty()) {
          return;
        }

        std::istream is(buf.get());
        std::string line;
        std::getline(is, line);
        auto parsed = ParseManualDetectLine(line);
        if (!parsed.has_value()) {
          return;
        }

        if (auto self = weak_self.lock()) {
          if (self->running_.load(std::memory_order_acquire)) {
            self->RecordManualPeer(*parsed, remote_ip);
          }
        }
      });
}

void ManualServer::RecordManualPeer(const ManualDetectLine& parsed, const std::string& remote_ip) {
  if (!IsValidIpv4Address(remote_ip)) {
    return;
  }

  DiscoveredPeer peer{
      .method = "manual",
      .remote_id = parsed.service_id,
      .ipv4 = remote_ip,
      .tcp_port = parsed.tcp_port,
      .last_seen_ms = base::TimestampMs(),
  };

  PeerCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!local_service_id_.empty() && parsed.service_id == local_service_id_) {
      return;
    }
    pending_peers_[peer.remote_id] = peer;
    cb = peer_callback_;
  }

  if (cb != nullptr) {
    cb(peer, true);
  }
}

}  // namespace openpico::protocol
