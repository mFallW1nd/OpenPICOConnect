#include "openpico/protocol/media_channel.h"

#include <atomic>
#include <utility>

#include "openpico/common/error_codes.h"

namespace openpico::protocol {

// -----------------------------------------------------------------------------
// BoundMediaChannel
// -----------------------------------------------------------------------------

BoundMediaChannel::BoundMediaChannel(uint8_t local_channel_id, uint8_t remote_channel_id,
                                     common::ConnectionType conn_type,
                                     std::shared_ptr<base::ITransportSession> session)
    : local_channel_id_(local_channel_id),
      conn_type_(conn_type),
      remote_channel_id_(remote_channel_id),
      session_(std::move(session)) {}

uint8_t BoundMediaChannel::RemoteChannelId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return remote_channel_id_;
}

void BoundMediaChannel::SetRemoteChannelId(uint8_t remote_channel_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  remote_channel_id_ = remote_channel_id;
}

void BoundMediaChannel::RebindSession(std::shared_ptr<base::ITransportSession> session) {
  std::lock_guard<std::mutex> lock(mutex_);
  session_ = std::move(session);
}

bool BoundMediaChannel::SendMedia(std::vector<std::byte> data,
                                  const base::TransportMediaMetadata& meta) {
  uint8_t remote_ch = kInvalidChannelId;
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    remote_ch = remote_channel_id_;
    sess = session_;
  }
  if (!sess || !IsDynamicChannelId(remote_ch)) {
    return false;
  }
  return sess->SendData(remote_ch, std::move(data), meta);
}

size_t BoundMediaChannel::QueuedBytes() const {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->QueuedBytes() : 0U;
}

uint64_t BoundMediaChannel::OldestQueuedAgeMs() const {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->OldestQueuedAgeMs() : 0U;
}

size_t BoundMediaChannel::DropQueuedMedia(bool skip_front) {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->DropQueuedMedia(skip_front) : 0U;
}

bool BoundMediaChannel::PollTcpInfo(base::TcpInfoSnapshot* out) const {
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = session_;
  }
  return sess ? sess->PollTcpInfo(out) : false;
}

void BoundMediaChannel::SetReceiveCallback(std::function<void(std::vector<std::byte>)> cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  receive_callback_ = std::move(cb);
}

void BoundMediaChannel::DeliverIncoming(std::vector<std::byte> payload) {
  std::function<void(std::vector<std::byte>)> cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cb = receive_callback_;
  }
  if (cb) {
    cb(std::move(payload));
  }
}

// -----------------------------------------------------------------------------
// ChannelMultiplexer
// -----------------------------------------------------------------------------

class ChannelMultiplexer::ObserverBridge : public base::ITransportSessionObserver {
 public:
  explicit ObserverBridge(std::weak_ptr<SharedState> state) : state_(std::move(state)) {}

  void Detach() noexcept { detached_.store(true, std::memory_order_release); }

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    auto state = state_.lock();
    if (!state) {
      return;
    }
    ChannelMultiplexer::DispatchFrame(state, channel_id, std::move(payload));
  }

  void OnClosed(int32_t transport_error_code, std::string_view reason) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    auto state = state_.lock();
    if (!state) {
      return;
    }
    ChannelMultiplexer::HandleClosed(state, transport_error_code, reason);
  }

 private:
  std::weak_ptr<SharedState> state_;
  std::atomic<bool> detached_{false};
};

ChannelMultiplexer::ChannelMultiplexer(std::shared_ptr<base::ITransportSession> session,
                                       common::ConnectionType conn_type)
    : state_(std::make_shared<SharedState>()) {
  // Channel 0 is permanently reserved for ps_rpc::Rpc control channel (WP-4 §2.1).
  state_->slots[kChannelRpcControl].allocated = true;
  state_->session = std::move(session);
  state_->conn_type = conn_type;
  if (state_->conn_type == common::ConnectionType::kUndefined && state_->session) {
    if (state_->session->Type() == base::TransportType::kTcp) {
      state_->conn_type = common::ConnectionType::kTcp;
    } else if (state_->session->Type() == base::TransportType::kUsb) {
      state_->conn_type = common::ConnectionType::kUsb;
    } else if (state_->session->Type() == base::TransportType::kUdp) {
      state_->conn_type = common::ConnectionType::kUdp;
    }
  }
}

ChannelMultiplexer::~ChannelMultiplexer() {
  DetachSession();
}

void ChannelMultiplexer::AttachSession(std::shared_ptr<base::ITransportSession> session,
                                       common::ConnectionType conn_type) {
  std::shared_ptr<ObserverBridge> old_bridge;
  std::shared_ptr<ObserverBridge> new_bridge =
      session ? std::make_shared<ObserverBridge>(state_) : nullptr;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    old_bridge = std::move(observer_bridge_);
    observer_bridge_ = new_bridge;
    state_->session = session;
    if (conn_type != common::ConnectionType::kUndefined) {
      state_->conn_type = conn_type;
    } else if (session) {
      if (session->Type() == base::TransportType::kTcp) {
        state_->conn_type = common::ConnectionType::kTcp;
      } else if (session->Type() == base::TransportType::kUsb) {
        state_->conn_type = common::ConnectionType::kUsb;
      } else if (session->Type() == base::TransportType::kUdp) {
        state_->conn_type = common::ConnectionType::kUdp;
      }
    }
  }
  if (old_bridge) {
    old_bridge->Detach();
  }
  if (session && new_bridge) {
    session->SetObserver(new_bridge);
  }
}

void ChannelMultiplexer::DetachSession() {
  std::shared_ptr<ObserverBridge> old_bridge;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    old_bridge = std::move(observer_bridge_);
  }
  if (old_bridge) {
    old_bridge->Detach();
  }
}

void ChannelMultiplexer::RebindSession(std::shared_ptr<base::ITransportSession> session) {
  std::vector<std::shared_ptr<BoundMediaChannel>> live_channels;
  std::shared_ptr<ObserverBridge> old_bridge;
  std::shared_ptr<ObserverBridge> new_bridge =
      session ? std::make_shared<ObserverBridge>(state_) : nullptr;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    old_bridge = std::move(observer_bridge_);
    observer_bridge_ = new_bridge;
    state_->session = session;
    for (uint8_t ch = kMinDynamicChannel; ch <= kMaxDynamicChannel; ++ch) {
      if (auto mc = state_->slots[ch].media_channel.lock()) {
        live_channels.push_back(std::move(mc));
      }
    }
  }
  if (old_bridge) {
    old_bridge->Detach();
  }
  for (auto& mc : live_channels) {
    mc->RebindSession(session);
  }
  if (session && new_bridge) {
    session->SetObserver(new_bridge);
  }
}

std::shared_ptr<base::ITransportSession> ChannelMultiplexer::Session() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->session;
}

common::ConnectionType ChannelMultiplexer::ConnectionType() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->conn_type;
}

void ChannelMultiplexer::SetControlReceiveCallback(ChannelReceiveCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->slots[kChannelRpcControl].callback = std::move(cb);
}

void ChannelMultiplexer::SetClosedCallback(ClosedCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->closed_callback = std::move(cb);
}

std::expected<uint8_t, common::Result> ChannelMultiplexer::AllocateChannel(
    ChannelReceiveCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  for (uint16_t ch = kMinDynamicChannel; ch <= kMaxDynamicChannel; ++ch) {
    if (!state_->slots[ch].allocated) {
      state_->slots[ch].allocated = true;
      state_->slots[ch].callback = std::move(cb);
      state_->slots[ch].media_channel.reset();
      return static_cast<uint8_t>(ch);
    }
  }
  return std::unexpected(common::errors::service::kNoIdleChannel.ToResult());
}

common::Result ChannelMultiplexer::AllocateSpecificChannel(uint8_t channel_id,
                                                           ChannelReceiveCallback cb) {
  if (!IsDynamicChannelId(channel_id)) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->slots[channel_id].allocated) {
    return common::errors::service::kLocalChannelExisted.ToResult();
  }
  state_->slots[channel_id].allocated = true;
  state_->slots[channel_id].callback = std::move(cb);
  state_->slots[channel_id].media_channel.reset();
  return common::Result::Ok();
}

common::Result ChannelMultiplexer::RebindChannelCallback(uint8_t channel_id,
                                                         ChannelReceiveCallback cb) {
  if (!IsDynamicChannelId(channel_id)) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->slots[channel_id].allocated) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  state_->slots[channel_id].callback = std::move(cb);
  return common::Result::Ok();
}

common::Result ChannelMultiplexer::ReleaseChannel(uint8_t channel_id) {
  if (!IsDynamicChannelId(channel_id)) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->slots[channel_id].allocated) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  state_->slots[channel_id].allocated = false;
  state_->slots[channel_id].callback = nullptr;
  state_->slots[channel_id].media_channel.reset();
  return common::Result::Ok();
}

std::expected<std::shared_ptr<BoundMediaChannel>, common::Result>
ChannelMultiplexer::OpenMediaChannel(uint8_t remote_channel_id) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  for (uint16_t ch = kMinDynamicChannel; ch <= kMaxDynamicChannel; ++ch) {
    if (!state_->slots[ch].allocated) {
      const auto local_ch = static_cast<uint8_t>(ch);
      auto channel = std::make_shared<BoundMediaChannel>(
          local_ch, remote_channel_id, state_->conn_type, state_->session);
      std::weak_ptr<BoundMediaChannel> weak_channel = channel;
      state_->slots[ch].allocated = true;
      state_->slots[ch].media_channel = weak_channel;
      state_->slots[ch].callback = [weak_channel](uint8_t /*ch_id*/,
                                                  std::vector<std::byte> payload) {
        if (auto mc = weak_channel.lock()) {
          mc->DeliverIncoming(std::move(payload));
        }
      };
      return channel;
    }
  }
  return std::unexpected(common::errors::service::kNoIdleChannel.ToResult());
}

bool ChannelMultiplexer::IsChannelAllocated(uint8_t channel_id) const {
  if (channel_id >= kTotalChannelSlots) {
    return false;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->slots[channel_id].allocated;
}

size_t ChannelMultiplexer::AllocatedDynamicChannelCount() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  size_t count = 0U;
  for (uint16_t ch = kMinDynamicChannel; ch <= kMaxDynamicChannel; ++ch) {
    if (state_->slots[ch].allocated) {
      ++count;
    }
  }
  return count;
}

bool ChannelMultiplexer::SendOnChannel(uint8_t channel_id, std::vector<std::byte> payload,
                                       const base::TransportMediaMetadata& meta) {
  if (channel_id >= kTotalChannelSlots) {
    return false;
  }
  std::shared_ptr<base::ITransportSession> sess;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    sess = state_->session;
  }
  if (!sess) {
    return false;
  }
  return sess->SendData(channel_id, std::move(payload), meta);
}

void ChannelMultiplexer::DispatchIncomingFrame(uint8_t channel_id,
                                               std::vector<std::byte> payload) {
  DispatchFrame(state_, channel_id, std::move(payload));
}

void ChannelMultiplexer::NotifyTransportClosed(int32_t error_code, std::string_view reason) {
  HandleClosed(state_, error_code, reason);
}

void ChannelMultiplexer::DispatchFrame(const std::shared_ptr<SharedState>& state,
                                       uint8_t channel_id, std::vector<std::byte> payload) {
  if (!state || channel_id >= kTotalChannelSlots) {
    return;
  }
  ChannelReceiveCallback cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->slots[channel_id].allocated) {
      cb = state->slots[channel_id].callback;
    }
  }
  if (cb) {
    cb(channel_id, std::move(payload));
  }
}

void ChannelMultiplexer::HandleClosed(const std::shared_ptr<SharedState>& state,
                                      int32_t error_code, std::string_view reason) {
  if (!state) {
    return;
  }
  ClosedCallback cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    cb = state->closed_callback;
  }
  if (cb) {
    cb(error_code, reason);
  }
}

}  // namespace openpico::protocol
