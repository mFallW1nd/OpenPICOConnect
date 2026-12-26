#include "openpico/protocol/event_stream.h"

#include <cstring>
#include <limits>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"

namespace openpico::protocol {

namespace {

constexpr size_t kDefaultEventStreamIdLength = 8U;

std::vector<std::byte> StringToBytes(const std::string& text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

}  // namespace

EventStream::EventStream(std::shared_ptr<base::TaskQueue> task_queue,
                         std::shared_ptr<IMediaChannel> channel,
                         std::string stream_id)
    : task_queue_(std::move(task_queue)),
      channel_(std::move(channel)),
      stream_id_(stream_id.empty() ? GenerateRandomId(kDefaultEventStreamIdLength)
                                   : std::move(stream_id)),
      callbacks_(std::make_shared<CallbackState>()) {
  boost::asio::any_io_executor exec = task_queue_ ? task_queue_->Executor()
                                                  : boost::asio::any_io_executor{};
  std::weak_ptr<IMediaChannel> weak_channel = channel_;
  rpc_ = std::make_shared<RpcEndpoint>(
      std::move(exec),
      [weak_channel](std::vector<std::byte> bytes) -> bool {
        auto ch = weak_channel.lock();
        if (!ch) {
          return false;
        }
        // WP-4 §5.2: Zero RTP/media header — EventServer bytes go straight onto ch=E.
        return ch->SendMedia(std::move(bytes));
      });
}

EventStream::~EventStream() {
  Stop();
}

common::Result EventStream::Start() {
  if (!channel_) {
    return common::errors::engine::kExternalTransportNotExisted.ToResult();
  }
  if (channel_->ConnectionType() == common::ConnectionType::kUdp) {
    // WP-4 §5.1: EventStream rides reliable TCP3 or USB2 (never UDP).
    return common::errors::engine::kNotSupported.ToResult();
  }

  std::weak_ptr<CallbackState> weak_cbs = callbacks_;
  rpc_->RegisterNotifyHandler(
      event_server_cmd::kProcessNotifyEvent,  // 0x0C9 -> wire header 0x20 0xC9
      [weak_cbs](uint16_t /*cmd_id*/, std::span<const std::byte> body) {
        auto cbs = weak_cbs.lock();
        if (!cbs || body.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
          return;
        }
        ps_rpc::EventMessage event;
        if (!event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
          OPENPICO_LOG_WARN("EventStream failed to parse ProcessNotifyEvent payload");
          return;
        }
        if (!IsUnqualifiedEventTypeName(event.event_type())) {
          OPENPICO_LOG_WARN("EventStream rejected invalid event_type='{}'", event.event_type());
          return;
        }
        NotifyEventCallback cb;
        {
          std::lock_guard<std::mutex> lock(cbs->mutex);
          cb = cbs->notify_cb;
        }
        if (cb) {
          cb(event);
        }
      });

  rpc_->RegisterRequestHandler(
      event_server_cmd::kProcessRequestEvent,  // 0x065
      [weak_cbs](uint32_t /*cmd_id*/, std::span<const std::byte> body, RpcReplyFn reply) {
        auto cbs = weak_cbs.lock();
        if (!cbs || body.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
          if (reply) {
            reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
          }
          return;
        }
        ps_rpc::EventMessage req_event;
        if (!req_event.ParseFromArray(body.data(), static_cast<int>(body.size())) ||
            !IsUnqualifiedEventTypeName(req_event.event_type())) {
          if (reply) {
            reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
          }
          return;
        }
        RequestEventCallback cb;
        {
          std::lock_guard<std::mutex> lock(cbs->mutex);
          cb = cbs->request_cb;
        }
        if (!cb) {
          if (reply) {
            reply(0, {});
          }
          return;
        }
        cb(req_event, [reply = std::move(reply)](int32_t error_code,
                                                 const ps_rpc::EventMessage& resp_event) {
          if (!reply) {
            return;
          }
          std::string wire;
          if (error_code == 0 && !resp_event.SerializeToString(&wire)) {
            reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
            return;
          }
          reply(error_code, StringToBytes(wire));
        });
      });

  rpc_->Start();

  std::weak_ptr<RpcEndpoint> weak_rpc = rpc_;
  channel_->SetReceiveCallback([weak_rpc](std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceivePayload(payload);
    }
  });
  return common::Result::Ok();
}

void EventStream::Stop() {
  if (channel_) {
    channel_->SetReceiveCallback(nullptr);
  }
  if (rpc_) {
    rpc_->Stop();
  }
}

bool EventStream::IsRunning() const noexcept {
  return rpc_ && rpc_->IsRunning();
}

uint8_t EventStream::LocalChannelId() const {
  return channel_ ? channel_->LocalChannelId() : kInvalidChannelId;
}

uint8_t EventStream::RemoteChannelId() const {
  return channel_ ? channel_->RemoteChannelId() : kInvalidChannelId;
}

common::EventStreamConfig EventStream::LocalConfig() const {
  const auto conn_type = channel_ ? channel_->ConnectionType() : common::ConnectionType::kUndefined;
  return BuildLocalConfig(stream_id_, conn_type, LocalChannelId());
}

void EventStream::SetNotifyEventCallback(NotifyEventCallback cb) {
  std::lock_guard<std::mutex> lock(callbacks_->mutex);
  callbacks_->notify_cb = std::move(cb);
}

void EventStream::SetRequestEventCallback(RequestEventCallback cb) {
  std::lock_guard<std::mutex> lock(callbacks_->mutex);
  callbacks_->request_cb = std::move(cb);
}

common::Result EventStream::SendNotifyEvent(const ps_rpc::EventMessage& event) {
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    return common::errors::pico_connect::kInvalidEventType.ToResult();
  }
  const auto err = rpc_->SendNotify(event_server_cmd::kProcessNotifyEvent, event);
  return err == RpcError::kOk ? common::Result::Ok()
                              : common::errors::service::kRpcError.ToResult();
}

common::Result EventStream::SendNotifyProto(const google::protobuf::Message& msg,
                                            int32_t event_id) {
  auto event = MakeEventMessage(msg, event_id);
  if (!event) {
    return event.error();
  }
  return SendNotifyEvent(*event);
}

uint32_t EventStream::SendRequestEvent(const ps_rpc::EventMessage& event,
                                       std::chrono::milliseconds timeout,
                                       EventResponseCallback cb) {
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    if (cb) {
      cb(RpcError::kParseRequestFailed, {});
    }
    return 0U;
  }
  return rpc_->SendRequest(
      event_server_cmd::kProcessRequestEvent, event, timeout,
      [cb = std::move(cb)](RpcError err, std::span<const std::byte> resp_body) {
        if (!cb) {
          return;
        }
        if (err != RpcError::kOk) {
          cb(err, {});
          return;
        }
        ps_rpc::EventMessage resp_event;
        if (resp_body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
            (!resp_body.empty() &&
             !resp_event.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size())))) {
          cb(RpcError::kParseResponseFailed, {});
          return;
        }
        cb(RpcError::kOk, resp_event);
      });
}

common::EventStreamConfig EventStream::BuildLocalConfig(std::string_view stream_id,
                                                        common::ConnectionType conn_type,
                                                        uint8_t local_channel_id) {
  common::EventStreamConfig cfg{};
  cfg.stream_id = std::string(stream_id);
  cfg.connection_config.connection_type = conn_type;
  cfg.connection_config.direction = common::Direction::kSendAndReceive;
  cfg.connection_config.channel = static_cast<uint32_t>(local_channel_id);
  return cfg;
}

}  // namespace openpico::protocol
