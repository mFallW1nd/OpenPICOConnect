#include "openpico/protocol/rpc_endpoint.h"

#include <sys/random.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <random>
#include <utility>
#include <vector>

#include "openpico/base/log.h"

namespace openpico::protocol {

RpcEndpoint::SharedState::SharedState(boost::asio::any_io_executor exec, RpcSendBytesFn send_fn_in,
                                      uint8_t ch_id)
    : executor(std::move(exec)), send_fn(std::move(send_fn_in)), channel_id(ch_id) {}

class RpcEndpoint::SessionObserverBridge : public base::ITransportSessionObserver {
 public:
  explicit SessionObserverBridge(std::weak_ptr<SharedState> state, uint8_t ch_id)
      : state_(std::move(state)), channel_id_(ch_id) {}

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
    if (channel_id != channel_id_) {
      // Allow first-packet guard to reject non-ch0 first frames when enabled.
      bool guard_active = false;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        guard_active = state->first_packet_guard_enabled && !state->first_packet_verified;
      }
      if (!guard_active) {
        return;
      }
    }
    RpcEndpoint::HandleIncomingPayload(state, channel_id, payload);
  }

  void OnClosed(int32_t transport_error_code, std::string_view reason) override {
    if (detached_.load(std::memory_order_acquire)) {
      return;
    }
    auto state = state_.lock();
    if (!state) {
      return;
    }
    RpcClosedCallback closed_cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      closed_cb = state->closed_callback;
    }
    RpcEndpoint::StopState(state);
    if (closed_cb) {
      closed_cb(transport_error_code, reason);
    }
  }

 private:
  std::weak_ptr<SharedState> state_;
  uint8_t channel_id_ = base::kChannelControlRpc;
  std::atomic<bool> detached_{false};
};

RpcEndpoint::RpcEndpoint(boost::asio::any_io_executor executor, RpcSendBytesFn send_fn)
    : channel_id_(base::kChannelControlRpc),
      state_(std::make_shared<SharedState>(std::move(executor), std::move(send_fn),
                                           base::kChannelControlRpc)) {}

RpcEndpoint::RpcEndpoint(std::shared_ptr<base::TaskQueue> task_queue,
                         std::shared_ptr<base::ITransportSession> session,
                         uint8_t channel_id)
    : task_queue_(std::move(task_queue)),
      session_(std::move(session)),
      channel_id_(channel_id) {
  boost::asio::any_io_executor exec = task_queue_ ? task_queue_->Executor()
                                                  : boost::asio::any_io_executor{};
  std::weak_ptr<base::ITransportSession> weak_session = session_;
  RpcSendBytesFn send_fn = [weak_session, channel_id](std::vector<std::byte> bytes) -> bool {
    auto sess = weak_session.lock();
    if (!sess) {
      return false;
    }
    return sess->SendData(channel_id, std::move(bytes));
  };
  state_ = std::make_shared<SharedState>(std::move(exec), std::move(send_fn), channel_id_);
}

RpcEndpoint::~RpcEndpoint() {
  DetachFromSession();
  StopState(state_);
}

void RpcEndpoint::AttachToSession() {
  if (!session_) {
    return;
  }
  std::shared_ptr<SessionObserverBridge> old_bridge;
  auto new_bridge = std::make_shared<SessionObserverBridge>(state_, channel_id_);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    old_bridge = std::move(observer_bridge_);
    observer_bridge_ = new_bridge;
  }
  if (old_bridge) {
    old_bridge->Detach();
  }
  session_->SetObserver(new_bridge);
}

void RpcEndpoint::DetachFromSession() {
  std::shared_ptr<SessionObserverBridge> old_bridge;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    old_bridge = std::move(observer_bridge_);
  }
  if (old_bridge) {
    old_bridge->Detach();
  }
}

uint32_t RpcEndpoint::SeedInitialRequestId() {
  uint32_t seed = 0U;
  bool ok = false;
  while (!ok) {
    const ssize_t n = ::getrandom(&seed, sizeof(seed), 0);
    if (n == static_cast<ssize_t>(sizeof(seed))) {
      ok = true;
      break;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (!ok) {
    std::random_device rd;
    seed = rd();
  }
  std::minstd_rand rng(seed);
  std::uniform_int_distribution<uint32_t> dist(kRequestIdSeedMin, kRequestIdSeedMax);
  return dist(rng);
}

void RpcEndpoint::Start() {
  const uint32_t initial_id = SeedInitialRequestId();
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->next_request_id = initial_id;
  state_->first_packet_verified = false;
  state_->running = true;
}

void RpcEndpoint::Stop() {
  StopState(state_);
}

void RpcEndpoint::StopState(const std::shared_ptr<SharedState>& state) {
  if (!state) {
    return;
  }
  std::unordered_map<uint32_t, PendingRequest> cancelled;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->running = false;
    cancelled.swap(state->pending_requests);
  }
  for (auto& [req_id, pending] : cancelled) {
    (void)req_id;
    if (pending.timer) {
      pending.timer->cancel();
    }
    if (pending.callback) {
      pending.callback(RpcError::kStoppedInFlight, {});
    }
  }
}

bool RpcEndpoint::IsRunning() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->running;
}

size_t RpcEndpoint::PendingRequestCount() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->pending_requests.size();
}

void RpcEndpoint::EnableFirstPacketGuard(bool enabled) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->first_packet_guard_enabled = enabled;
  if (!enabled) {
    state_->first_packet_verified = false;
  }
}

void RpcEndpoint::SetFirstPacketRejectedCallback(RpcFirstPacketRejectedCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->first_packet_rejected_callback = std::move(cb);
}

void RpcEndpoint::RegisterRequestHandler(uint32_t cmd_id, RpcRequestHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->request_handlers[cmd_id] = std::move(handler);
}

void RpcEndpoint::UnregisterRequestHandler(uint32_t cmd_id) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->request_handlers.erase(cmd_id);
}

void RpcEndpoint::RegisterNotifyHandler(uint16_t cmd_id, RpcNotifyHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->notify_handlers[cmd_id] = std::move(handler);
}

void RpcEndpoint::UnregisterNotifyHandler(uint16_t cmd_id) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->notify_handlers.erase(cmd_id);
}

void RpcEndpoint::SetRequestHandler(RpcRequestHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->default_request_handler = std::move(handler);
}

void RpcEndpoint::SetNotifyHandler(RpcNotifyHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->default_notify_handler = std::move(handler);
}

void RpcEndpoint::SetRawHandler(RpcRawHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->raw_handler = std::move(handler);
}

void RpcEndpoint::SetClosedCallback(RpcClosedCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->closed_callback = std::move(cb);
}

void RpcEndpoint::OnReceivePayload(std::span<const std::byte> payload) {
  HandleIncomingPayload(state_, channel_id_, payload);
}

void RpcEndpoint::OnReceiveChannelPayload(uint8_t channel_id,
                                          std::span<const std::byte> payload) {
  HandleIncomingPayload(state_, channel_id, payload);
}

void RpcEndpoint::OnTransportClosed(int32_t transport_error_code, std::string_view reason) {
  RpcClosedCallback closed_cb;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    closed_cb = state_->closed_callback;
  }
  StopState(state_);
  if (closed_cb) {
    closed_cb(transport_error_code, reason);
  }
}

RpcError RpcEndpoint::SendRaw(std::span<const std::byte> data) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->running) {
      return RpcError::kNotRunning;
    }
  }
  if (!state_->send_fn) {
    return RpcError::kSendFailed;
  }
  auto frame = EncodeRpcRawFrame(data);
  return state_->send_fn(std::move(frame)) ? RpcError::kOk : RpcError::kSendFailed;
}

RpcError RpcEndpoint::SendNotify(uint16_t cmd_id, std::span<const std::byte> body) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->running) {
      return RpcError::kNotRunning;
    }
  }
  if (!state_->send_fn) {
    return RpcError::kSendFailed;
  }
  auto encoded = EncodeRpcNotifyFrame(cmd_id, body);
  if (!encoded) {
    return encoded.error();
  }
  return state_->send_fn(std::move(*encoded)) ? RpcError::kOk : RpcError::kSendFailed;
}

RpcError RpcEndpoint::SendNotify(uint16_t cmd_id, const google::protobuf::MessageLite& msg) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->running) {
      return RpcError::kNotRunning;
    }
  }
  if (!state_->send_fn) {
    return RpcError::kSendFailed;
  }
  auto encoded = EncodeRpcNotifyFrame(cmd_id, msg);
  if (!encoded) {
    return encoded.error();
  }
  return state_->send_fn(std::move(*encoded)) ? RpcError::kOk : RpcError::kSendFailed;
}

uint32_t RpcEndpoint::SendRequest(uint32_t cmd_id, std::span<const std::byte> req_body,
                                  std::chrono::milliseconds timeout,
                                  RpcResponseCallback cb) {
  // Hold a local SharedState reference so this is never touched after unlocking.
  const auto state = state_;
  uint32_t req_id = 0U;
  RpcError immediate_err = RpcError::kOk;

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->running) {
      immediate_err = RpcError::kNotRunning;
    } else {
      const uint32_t candidate = state->next_request_id++;
      if (state->next_request_id == 0U) {
        state->next_request_id = 1U;
      }
      if (state->pending_requests.contains(candidate)) {
        immediate_err = RpcError::kDuplicateRequestId;
      } else {
        req_id = candidate;
        state->pending_requests.emplace(req_id, PendingRequest{std::move(cb), nullptr});
      }
    }
  }

  if (immediate_err != RpcError::kOk) {
    if (cb) {
      cb(immediate_err, {});
    }
    return 0U;
  }

  auto encoded = EncodeRpcRequestFrame(cmd_id, req_id, req_body);
  const bool send_ok = encoded.has_value() && state->send_fn &&
                       state->send_fn(std::move(*encoded));
  if (!send_ok) {
    PendingRequest failed_req;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      auto it = state->pending_requests.find(req_id);
      if (it != state->pending_requests.end()) {
        failed_req = std::move(it->second);
        state->pending_requests.erase(it);
        found = true;
      }
    }
    if (found && failed_req.callback) {
      failed_req.callback(encoded.has_value() ? RpcError::kSendFailed : encoded.error(), {});
    }
    return 0U;
  }

  if (timeout.count() > 0 && state->executor) {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->pending_requests.find(req_id);
    if (it != state->pending_requests.end() && state->running) {
      auto timer = std::make_shared<boost::asio::steady_timer>(state->executor, timeout);
      it->second.timer = timer;
      std::weak_ptr<SharedState> weak_state = state;
      timer->async_wait([weak_state, req_id](const boost::system::error_code& ec) {
        if (ec) {
          return;
        }
        RpcEndpoint::HandleRequestTimeout(weak_state, req_id);
      });
    }
  }

  return req_id;
}

uint32_t RpcEndpoint::SendRequest(uint32_t cmd_id, const google::protobuf::MessageLite& req,
                                  std::chrono::milliseconds timeout,
                                  RpcResponseCallback cb) {
  std::string body_bytes;
  if (!req.SerializeToString(&body_bytes)) {
    if (cb) {
      cb(RpcError::kParseRequestFailed, {});
    }
    return 0U;
  }
  const auto span = std::as_bytes(std::span<const char>(body_bytes.data(), body_bytes.size()));
  return SendRequest(cmd_id, span, timeout, std::move(cb));
}

void RpcEndpoint::HandleRequestTimeout(const std::weak_ptr<SharedState>& weak_state,
                                       uint32_t request_id) {
  auto state = weak_state.lock();
  if (!state) {
    return;
  }
  PendingRequest expired;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->pending_requests.find(request_id);
    if (it != state->pending_requests.end()) {
      expired = std::move(it->second);
      state->pending_requests.erase(it);
      found = true;
    }
  }
  if (found) {
    OPENPICO_LOG_WARN("RPC response timeout, request_id={}", request_id);
    if (expired.callback) {
      expired.callback(RpcError::kTimeout, {});
    }
  }
}

void RpcEndpoint::HandleIncomingPayload(const std::shared_ptr<SharedState>& state,
                                        uint8_t channel_id,
                                        std::span<const std::byte> payload) {
  if (!state) {
    return;
  }

  // Optional peer TCP first-packet guard (PeerServiceConnection::CheckFirstReceiveData).
  {
    RpcFirstPacketRejectedCallback rejected_cb;
    bool should_reject = false;
    bool should_ignore = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->running) {
        return;
      }
      if (state->first_packet_guard_enabled && !state->first_packet_verified) {
        const auto verdict = CheckFirstReceiveData(channel_id, payload);
        if (verdict == FirstPacketVerdict::kAccept) {
          state->first_packet_verified = true;
        } else if (verdict == FirstPacketVerdict::kIgnoreStaleResponse) {
          should_ignore = true;
        } else {
          should_reject = true;
          rejected_cb = state->first_packet_rejected_callback;
        }
      }
    }
    if (should_ignore) {
      return;
    }
    if (should_reject) {
      OPENPICO_LOG_WARN("RPC first-packet guard rejected frame on ch={}", channel_id);
      if (rejected_cb) {
        rejected_cb(channel_id);
      }
      return;
    }
  }

  if (channel_id != state->channel_id) {
    return;
  }

  auto decoded = DecodeRpcFrame(payload);
  if (!decoded) {
    OPENPICO_LOG_WARN("RPC decode failed on ch={}: {}", channel_id, ToString(decoded.error()));
    return;
  }

  switch (decoded->type) {
    case RpcFrameType::kRaw: {
      RpcRawHandler handler;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->running) {
          return;
        }
        handler = state->raw_handler;
      }
      if (handler) {
        handler(decoded->body);
      }
      break;
    }
    case RpcFrameType::kNotify: {
      RpcNotifyHandler handler;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->running) {
          return;
        }
        auto it = state->notify_handlers.find(decoded->notify_cmd_id);
        if (it != state->notify_handlers.end()) {
          handler = it->second;
        } else {
          handler = state->default_notify_handler;
        }
      }
      if (handler) {
        handler(decoded->notify_cmd_id, decoded->body);
      }
      break;
    }
    case RpcFrameType::kRequest: {
      RpcRequestHandler handler;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->running) {
          return;
        }
        auto it = state->request_handlers.find(decoded->cmd_id);
        if (it != state->request_handlers.end()) {
          handler = it->second;
        } else {
          handler = state->default_request_handler;
        }
      }
      const uint32_t req_id = decoded->request_id;
      std::weak_ptr<SharedState> weak_state = state;
      auto replied = std::make_shared<std::atomic<bool>>(false);
      RpcReplyFn reply_fn = [weak_state, req_id, replied](
                                int32_t error_code, std::vector<std::byte> resp_body) {
        if (replied->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        auto st = weak_state.lock();
        if (!st) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (!st->running) {
            return;
          }
        }
        auto encoded_resp = EncodeRpcResponseFrame(req_id, error_code, resp_body);
        if (encoded_resp && st->send_fn) {
          (void)st->send_fn(std::move(*encoded_resp));
        }
      };

      if (handler) {
        handler(decoded->cmd_id, decoded->body, std::move(reply_fn));
      } else {
        reply_fn(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
      }
      break;
    }
    case RpcFrameType::kResponse: {
      PendingRequest pending;
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        auto it = state->pending_requests.find(decoded->request_id);
        if (it != state->pending_requests.end()) {
          pending = std::move(it->second);
          state->pending_requests.erase(it);
          found = true;
        }
      }
      if (found) {
        if (pending.timer) {
          pending.timer->cancel();
        }
        if (pending.callback) {
          pending.callback(RpcErrorFromInt(decoded->error_code), decoded->body);
        }
      }
      break;
    }
  }
}

}  // namespace openpico::protocol
