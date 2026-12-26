#include "openpico/base/udp2_transport.h"

#include <future>
#include <utility>

#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/socket_base.hpp>

#include "openpico/base/log.h"

namespace openpico::base {
namespace {
constexpr int kUdpRecvErrorBackoffMs = 50;
}  // namespace

TransportSessionUdp2::TransportSessionUdp2(const TransportSessionConfig& config,
                                           std::shared_ptr<TaskQueue> task_queue)
    : config_(config),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("udp2-io")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(strand_),
      recv_backoff_timer_(strand_),
      local_endpoint_(config.local_addr),
      remote_endpoint_(config.remote_addr) {
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportSessionUdp2::~TransportSessionUdp2() {
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  recv_backoff_timer_.cancel();
  boost::system::error_code ec;
  socket_.close(ec);
}

NetworkEndpoint TransportSessionUdp2::LocalEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return local_endpoint_;
}

NetworkEndpoint TransportSessionUdp2::RemoteEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return remote_endpoint_;
}

void TransportSessionUdp2::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionUdp2::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  boost::system::error_code ec;
  socket_.open(boost::asio::ip::udp::v4(), ec);
  if (ec) {
    OPENPICO_LOG_ERROR("UDP2 open failed: {}", ec.message());
    running_.store(false, std::memory_order_release);
    return false;
  }

  socket_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  if (ec) {
    OPENPICO_LOG_WARN("UDP2 SO_REUSEADDR failed: {}", ec.message());
    ec.clear();
  }

  if (config_.broadcast_flag) {
    socket_.set_option(boost::asio::socket_base::broadcast(true), ec);
    if (ec) {
      OPENPICO_LOG_WARN("UDP2 SO_BROADCAST failed: {}", ec.message());
      ec.clear();
    }
  }

  boost::asio::ip::address_v4 bind_addr = boost::asio::ip::address_v4::any();
  if (!config_.local_addr.host.empty() && config_.local_addr.host != "0.0.0.0") {
    auto parsed = boost::asio::ip::make_address_v4(config_.local_addr.host, ec);
    if (!ec) {
      bind_addr = parsed;
    } else {
      OPENPICO_LOG_WARN("UDP2 invalid bind host '{}', falling back to 0.0.0.0",
                        config_.local_addr.host);
      ec.clear();
    }
  }

  const boost::asio::ip::udp::endpoint local_ep(bind_addr, config_.local_addr.port);
  socket_.bind(local_ep, ec);
  if (ec) {
    OPENPICO_LOG_ERROR("UDP2 bind {}:{} failed: {}", bind_addr.to_string(),
                       config_.local_addr.port, ec.message());
    socket_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  const auto bound = socket_.local_endpoint(ec);
  if (!ec) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    local_endpoint_.host = bound.address().to_string();
    local_endpoint_.port = bound.port();
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAsyncRecv();
    }
  });
  return true;
}

void TransportSessionUdp2::Close() {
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
              locked->recv_backoff_timer_.cancel();
              boost::system::error_code ec;
              locked->socket_.cancel(ec);
              locked->socket_.close(ec);
            }
            done->set_value();
          });
          closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
        }
        if (!closed_on_strand) {
          recv_backoff_timer_.cancel();
          boost::system::error_code ec;
          socket_.cancel(ec);
          socket_.close(ec);
        }
      } else {
        auto weak_self = weak_from_this();
        boost::asio::post(strand_, [weak_self]() {
          if (auto self = weak_self.lock()) {
            self->recv_backoff_timer_.cancel();
            boost::system::error_code ec;
            self->socket_.cancel(ec);
            self->socket_.close(ec);
          }
        });
      }
    } else {
      (void)task_queue_->WaitUntilStopped();
      recv_backoff_timer_.cancel();
      boost::system::error_code ec;
      socket_.close(ec);
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool TransportSessionUdp2::SendData(uint8_t /*channel_id*/, std::vector<std::byte> payload,
                                    const TransportMediaMetadata& /*meta*/) {
  NetworkEndpoint target = RemoteEndpoint();
  return SendTo(target, payload);
}

bool TransportSessionUdp2::SendTo(const NetworkEndpoint& dest,
                                  std::span<const std::byte> payload) {
  if (!running_.load(std::memory_order_acquire) || payload.empty()) {
    return false;
  }

  NetworkEndpoint resolved = dest;
  if (resolved.port == 0) {
    const NetworkEndpoint fallback = RemoteEndpoint();
    resolved.port = fallback.port;
    if (resolved.host.empty()) {
      resolved.host = fallback.host;
    }
  } else if (resolved.host.empty() && !config_.broadcast_flag) {
    resolved.host = RemoteEndpoint().host;
  }
  if (resolved.port == 0) {
    return false;
  }

  boost::system::error_code ec;
  boost::asio::ip::address_v4 target_ip;
  if (config_.broadcast_flag &&
      (resolved.host.empty() || resolved.host == "0.0.0.0" ||
       resolved.host == "255.255.255.255" || resolved.host == "broadcast")) {
    target_ip = boost::asio::ip::address_v4::broadcast();
  } else {
    if (resolved.host.empty()) {
      return false;
    }
    target_ip = boost::asio::ip::make_address_v4(resolved.host, ec);
    if (ec) {
      return false;
    }
  }

  const boost::asio::ip::udp::endpoint target_ep(target_ip, resolved.port);
  auto buf = std::make_shared<std::vector<std::byte>>(payload.begin(), payload.end());
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, buf = std::move(buf), target_ep]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) || !self->socket_.is_open()) {
      return;
    }
    self->socket_.async_send_to(
        boost::asio::buffer(*buf), target_ep,
        [buf](const boost::system::error_code& send_ec, size_t /*bytes_sent*/) {
          if (send_ec && send_ec != boost::asio::error::operation_aborted) {
            OPENPICO_LOG_DEBUG("UDP2 async_send_to error: {}", send_ec.message());
          }
        });
  });
  return true;
}

void TransportSessionUdp2::StartAsyncRecv() {
  if (!running_.load(std::memory_order_acquire) || !socket_.is_open()) {
    return;
  }

  auto weak_self = weak_from_this();
  socket_.async_receive_from(
      boost::asio::buffer(recv_buf_), sender_endpoint_,
      [weak_self](const boost::system::error_code& ec, size_t bytes_recvd) {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire)) {
          return;
        }
        if (!ec && bytes_recvd > 0) {
          std::vector<std::byte> packet(self->recv_buf_.begin(),
                                        self->recv_buf_.begin() +
                                            static_cast<ptrdiff_t>(bytes_recvd));
          NetworkEndpoint peer{
              .host = self->sender_endpoint_.address().to_string(),
              .port = self->sender_endpoint_.port(),
          };
          std::shared_ptr<ITransportSessionObserver> obs;
          {
            std::lock_guard<std::mutex> lock(self->observer_mutex_);
            obs = self->observer_.lock();
          }
          if (obs != nullptr) {
            obs->OnReceiveData(kChannelInvalid, std::move(packet), peer);
          }
        } else if (ec == boost::asio::error::operation_aborted) {
          return;
        } else if (ec) {
          OPENPICO_LOG_DEBUG("UDP2 async_receive_from error (backing off {} ms): {}",
                             kUdpRecvErrorBackoffMs, ec.message());
          self->recv_backoff_timer_.expires_after(
              std::chrono::milliseconds(kUdpRecvErrorBackoffMs));
          self->recv_backoff_timer_.async_wait(
              [weak_self](const boost::system::error_code& timer_ec) {
                auto locked = weak_self.lock();
                if (locked && !timer_ec && locked->running_.load(std::memory_order_acquire)) {
                  locked->StartAsyncRecv();
                }
              });
          return;
        }
        // Re-arm immediately after normal packet delivery.
        self->StartAsyncRecv();
      });
}

}  // namespace openpico::base
