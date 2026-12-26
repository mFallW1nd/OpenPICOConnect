#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include <google/protobuf/message.h>

#include "openpico/base/task_queue.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/event/event.pb.h"

namespace openpico::protocol {

// Reliable session EventStream matching upstream ps_engine::EventStreamImpl (WP-4 §5).
// Rides on a dynamically allocated channel ch=E over TCP3/USB2 (NOT UDP, zero RTP header),
// carrying ps_rpc::EventServer envelopes (Notify 0x20C9 / Request 0x30 cmd_id=0x65).
class EventStream {
 public:
  using NotifyEventCallback = std::function<void(const ps_rpc::EventMessage& event)>;
  using EventReplyFn = std::function<void(int32_t error_code, const ps_rpc::EventMessage& resp)>;
  using RequestEventCallback =
      std::function<void(const ps_rpc::EventMessage& req, EventReplyFn reply)>;
  using EventResponseCallback =
      std::function<void(RpcError err, const ps_rpc::EventMessage& resp)>;

  EventStream(std::shared_ptr<base::TaskQueue> task_queue,
              std::shared_ptr<IMediaChannel> channel,
              std::string stream_id = {});
  ~EventStream();

  EventStream(const EventStream&) = delete;
  EventStream& operator=(const EventStream&) = delete;

  // Starts the internal EventServer RpcEndpoint and binds the channel receive callback.
  common::Result Start();

  // Unbinds receive callback and stops the internal RpcEndpoint (cancelling in-flight requests).
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] const std::string& StreamId() const noexcept { return stream_id_; }
  [[nodiscard]] uint8_t LocalChannelId() const;
  [[nodiscard]] uint8_t RemoteChannelId() const;
  [[nodiscard]] common::EventStreamConfig LocalConfig() const;

  void SetNotifyEventCallback(NotifyEventCallback cb);
  void SetRequestEventCallback(RequestEventCallback cb);

  // Sends one-way EventServer::ProcessNotifyEvent (0x20 0xC9 + serialized EventMessage).
  [[nodiscard]] common::Result SendNotifyEvent(const ps_rpc::EventMessage& event);
  [[nodiscard]] common::Result SendNotifyProto(const google::protobuf::Message& msg,
                                               int32_t event_id = 0);

  // Sends EventServer::ProcessRequestEvent (0x30 + Request{cmd_id=0x65, body=EventMessage}).
  uint32_t SendRequestEvent(const ps_rpc::EventMessage& event,
                            std::chrono::milliseconds timeout,
                            EventResponseCallback cb);

  // Helper building SessionParam.event_streams[0] local config (direction = kSendAndReceive).
  [[nodiscard]] static common::EventStreamConfig BuildLocalConfig(
      std::string_view stream_id, common::ConnectionType conn_type, uint8_t local_channel_id);

 private:
  struct CallbackState {
    mutable std::mutex mutex;
    NotifyEventCallback notify_cb;
    RequestEventCallback request_cb;
  };

  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<IMediaChannel> channel_;
  std::string stream_id_;
  std::shared_ptr<CallbackState> callbacks_;
  std::shared_ptr<RpcEndpoint> rpc_;
};

}  // namespace openpico::protocol
