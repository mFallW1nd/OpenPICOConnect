#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <google/protobuf/message_lite.h>

#include "openpico/base/framing.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/protocol/rpc_framing.h"

namespace openpico::protocol {

using RpcSendBytesFn = std::function<bool(std::vector<std::byte> bytes)>;
using RpcReplyFn = std::function<void(int32_t error_code, std::vector<std::byte> resp_body)>;
using RpcRequestHandler = std::function<void(
    uint32_t cmd_id, std::span<const std::byte> req_body, RpcReplyFn reply)>;
using RpcNotifyHandler = std::function<void(uint16_t cmd_id, std::span<const std::byte> body)>;
using RpcRawHandler = std::function<void(std::span<const std::byte> body)>;
using RpcResponseCallback =
    std::function<void(RpcError err, std::span<const std::byte> resp_body)>;
using RpcClosedCallback =
    std::function<void(int32_t transport_error_code, std::string_view reason)>;
using RpcFirstPacketRejectedCallback = std::function<void(uint8_t channel_id)>;

// Async request/response/notify/raw RPC endpoint matching upstream ps_rpc::Rpc.
// Uses an internal shared state so destruction never calls shared_from_this() and
// all in-flight timers/callbacks are cancelled safely without data races.
class RpcEndpoint {
 public:
  RpcEndpoint(boost::asio::any_io_executor executor, RpcSendBytesFn send_fn);

  // Convenience constructor binding Send calls to ITransportSession on channel_id (default ch=0).
  RpcEndpoint(std::shared_ptr<base::TaskQueue> task_queue,
              std::shared_ptr<base::ITransportSession> session,
              uint8_t channel_id = base::kChannelControlRpc);

  ~RpcEndpoint();

  RpcEndpoint(const RpcEndpoint&) = delete;
  RpcEndpoint& operator=(const RpcEndpoint&) = delete;

  // Attaches an internal ITransportSessionObserver bridge to the bound session (if any).
  // Incoming frames matching channel_id are dispatched to OnReceivePayload().
  void AttachToSession();
  void DetachFromSession();

  // Seeds request_id uniformly in [1, 10000] via CSPRNG and marks endpoint running.
  void Start();

  // Stops endpoint, cancels all in-flight timers, and completes pending requests
  // with RpcError::kStoppedInFlight (-2).
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] uint8_t ChannelId() const noexcept { return channel_id_; }
  [[nodiscard]] size_t PendingRequestCount() const;

  // Optional TCP peer first-packet validation (CheckFirstReceiveData).
  void EnableFirstPacketGuard(bool enabled);
  void SetFirstPacketRejectedCallback(RpcFirstPacketRejectedCallback cb);

  // Per-cmd_id handler registration (takes precedence over default handlers).
  void RegisterRequestHandler(uint32_t cmd_id, RpcRequestHandler handler);
  void UnregisterRequestHandler(uint32_t cmd_id);
  void RegisterNotifyHandler(uint16_t cmd_id, RpcNotifyHandler handler);
  void UnregisterNotifyHandler(uint16_t cmd_id);

  // Fallback handlers matching DESIGN-0001 §4.3.
  void SetRequestHandler(RpcRequestHandler handler);
  void SetNotifyHandler(RpcNotifyHandler handler);
  void SetRawHandler(RpcRawHandler handler);
  void SetClosedCallback(RpcClosedCallback cb);

  // Feeds one complete outer-framed payload from channel 0 (or EventStream ch=E).
  void OnReceivePayload(std::span<const std::byte> payload);

  // Feeds a payload together with its outer channel ID (checks first-packet guard if enabled).
  void OnReceiveChannelPayload(uint8_t channel_id, std::span<const std::byte> payload);

  // Notifies endpoint that underlying transport closed; stops RPC and fires closed callback.
  void OnTransportClosed(int32_t transport_error_code, std::string_view reason);

  // Outbound send APIs.
  [[nodiscard]] RpcError SendRaw(std::span<const std::byte> data);
  [[nodiscard]] RpcError SendNotify(uint16_t cmd_id, std::span<const std::byte> body);
  [[nodiscard]] RpcError SendNotify(uint16_t cmd_id, const google::protobuf::MessageLite& msg);

  // Returns assigned request_id (>0), or 0 if cb was already invoked synchronously with an error.
  uint32_t SendRequest(uint32_t cmd_id, std::span<const std::byte> req_body,
                       std::chrono::milliseconds timeout, RpcResponseCallback cb);

  uint32_t SendRequest(uint32_t cmd_id, const google::protobuf::MessageLite& req,
                       std::chrono::milliseconds timeout, RpcResponseCallback cb);

  // Typed protobuf request/response convenience helper: parses response into RespProto,
  // returning RpcError::kParseResponseFailed (-8) if response deserialization fails.
  template <typename RespProto>
  uint32_t SendTypedRequest(
      uint32_t cmd_id, const google::protobuf::MessageLite& req,
      std::chrono::milliseconds timeout,
      std::function<void(RpcError err, RespProto resp)> cb) {
    return SendRequest(
        cmd_id, req, timeout,
        [cb = std::move(cb)](RpcError err, std::span<const std::byte> resp_body) {
          RespProto parsed;
          if (err != RpcError::kOk) {
            if (cb) cb(err, std::move(parsed));
            return;
          }
          if (!parsed.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
            if (cb) cb(RpcError::kParseResponseFailed, RespProto{});
            return;
          }
          if (cb) cb(RpcError::kOk, std::move(parsed));
        });
  }

 private:
  struct PendingRequest {
    RpcResponseCallback callback;
    std::shared_ptr<boost::asio::steady_timer> timer;
  };

  struct SharedState {
    explicit SharedState(boost::asio::any_io_executor exec, RpcSendBytesFn send_fn_in,
                         uint8_t ch_id);

    boost::asio::any_io_executor executor;
    RpcSendBytesFn send_fn;
    uint8_t channel_id = base::kChannelControlRpc;

    mutable std::mutex mutex;
    bool running = false;
    bool first_packet_guard_enabled = false;
    bool first_packet_verified = false;
    uint32_t next_request_id = 1U;

    std::unordered_map<uint32_t, PendingRequest> pending_requests;
    std::unordered_map<uint32_t, RpcRequestHandler> request_handlers;
    std::unordered_map<uint16_t, RpcNotifyHandler> notify_handlers;
    RpcRequestHandler default_request_handler;
    RpcNotifyHandler default_notify_handler;
    RpcRawHandler raw_handler;
    RpcClosedCallback closed_callback;
    RpcFirstPacketRejectedCallback first_packet_rejected_callback;
  };

  class SessionObserverBridge;

  static void StopState(const std::shared_ptr<SharedState>& state);
  static void HandleIncomingPayload(const std::shared_ptr<SharedState>& state,
                                    uint8_t channel_id,
                                    std::span<const std::byte> payload);
  static void HandleRequestTimeout(const std::weak_ptr<SharedState>& weak_state,
                                   uint32_t request_id);
  static uint32_t SeedInitialRequestId();

  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::ITransportSession> session_;
  uint8_t channel_id_ = base::kChannelControlRpc;
  std::shared_ptr<SharedState> state_;
  std::shared_ptr<SessionObserverBridge> observer_bridge_;
};

}  // namespace openpico::protocol
