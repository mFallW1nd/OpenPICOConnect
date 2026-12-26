#include "openpico/client/streaming_client.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <utility>

#include <boost/asio/post.hpp>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/log.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/common.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"

namespace openpico::client {

namespace {

constexpr std::chrono::milliseconds kDisconnectReplyFlushDelay{20};
constexpr std::chrono::milliseconds kDisconnectWaitMargin{150};

std::vector<std::byte> StringToBytes(const std::string& text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

void ReplyWithResultEvent(const protocol::RpcReplyFn& reply, const common::Result& res) {
  if (!reply) {
    return;
  }
  ps_rpc::Result proto_res;
  common::cvt::ToProto(res, &proto_res);
  auto ev = protocol::MakeEventMessage(proto_res);
  if (!ev) {
    reply(static_cast<int32_t>(res.code()), {});
    return;
  }
  std::string serialized;
  if (!ev->SerializeToString(&serialized)) {
    reply(static_cast<int32_t>(res.code()), {});
    return;
  }
  reply(0, StringToBytes(serialized));
}

bool ValidateEndpointConfig(const StreamingClientConfig& config) {
  if (config.mode == StreamingClientMode::kLocalStream) {
    const std::string host = config.endpoint_host.empty()
                                 ? std::string(protocol::ipc_constants::kLocalStreamDomain)
                                 : config.endpoint_host;
    return !host.empty();
  }
  const std::string host = config.endpoint_host.empty()
                               ? std::string(protocol::ipc_constants::kLocalTcpHost)
                               : config.endpoint_host;
  const uint16_t port = config.endpoint_port == 0U ? protocol::ipc_constants::kLocalTcpPort
                                                   : config.endpoint_port;
  return !host.empty() && port != 0U;
}

std::string ResolveHost(const StreamingClientConfig& config) {
  if (!config.endpoint_host.empty()) {
    return config.endpoint_host;
  }
  if (config.mode == StreamingClientMode::kTcp) {
    return std::string(protocol::ipc_constants::kLocalTcpHost);
  }
  return std::string(protocol::ipc_constants::kLocalStreamDomain);
}

uint16_t ResolvePort(const StreamingClientConfig& config) {
  if (config.mode != StreamingClientMode::kTcp) {
    return 0U;
  }
  return config.endpoint_port == 0U ? protocol::ipc_constants::kLocalTcpPort
                                    : config.endpoint_port;
}

// Bridges ITransportClient callbacks from the transport's private I/O thread onto
// StreamingClient's TaskQueue in FIFO order, ensuring transport teardown never runs on
// the transport's own worker thread.
class QueuedTransportObserver final : public base::ITransportSessionObserver {
 public:
  QueuedTransportObserver(std::shared_ptr<base::TaskQueue> target_queue,
                          std::weak_ptr<protocol::ChannelMultiplexer> weak_mux)
      : target_queue_(std::move(target_queue)), weak_mux_(std::move(weak_mux)) {}

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    if (!target_queue_ || !target_queue_->IsRunning()) {
      return;
    }
    target_queue_->Post(
        [weak_mux = weak_mux_, channel_id, data = std::move(payload)]() mutable {
          if (auto mux = weak_mux.lock()) {
            mux->DispatchIncomingFrame(channel_id, std::move(data));
          }
        });
  }

  void OnClosed(int32_t transport_error_code, std::string_view reason) override {
    if (!target_queue_ || !target_queue_->IsRunning()) {
      return;
    }
    target_queue_->Post(
        [weak_mux = weak_mux_, transport_error_code, reason_str = std::string(reason)]() {
          if (auto mux = weak_mux.lock()) {
            mux->NotifyTransportClosed(transport_error_code, reason_str);
          }
        });
  }

 private:
  std::shared_ptr<base::TaskQueue> target_queue_;
  std::weak_ptr<protocol::ChannelMultiplexer> weak_mux_;
};

}  // namespace

StreamingClient::StreamingClient(StreamingClientConfig config, StreamingClientCallbacks callbacks,
                                 std::shared_ptr<base::TaskQueue> task_queue)
    : state_(std::make_shared<SharedState>()) {
  state_->config = std::move(config);
  if (state_->config.client_version.empty()) {
    state_->config.client_version = std::string(protocol::ipc_constants::kServiceVersion);
  }
  if (state_->config.client_description.empty()) {
    state_->config.client_description = std::string(protocol::client_roles::kPicoConnectExternal);
  }
  state_->client_id = state_->config.client_id.empty()
                          ? protocol::GenerateRandomId(kClientIdLength)
                          : state_->config.client_id;
  state_->client_name = state_->config.client_name.empty() ? state_->client_id
                                                           : state_->config.client_name;
  state_->client_description = state_->config.client_description;
  state_->callbacks = std::move(callbacks);

  if (task_queue) {
    state_->task_queue = std::move(task_queue);
    state_->owns_task_queue = false;
  } else {
    state_->task_queue = std::make_shared<base::TaskQueue>("streaming-cli");
    state_->owns_task_queue = true;
    state_->task_queue->Start();
  }
}

void StreamingClient::DeferredTeardownEntry::ReleaseOnce() {
  TeardownResources local_res;
  std::shared_ptr<boost::asio::steady_timer> local_timer;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (released) {
      return;
    }
    released = true;
    local_res = std::move(resources);
    local_timer = std::move(timer);
  }
  if (local_timer) {
    local_timer->cancel();
  }
  StreamingClient::ReleaseResources(std::move(local_res));
}

StreamingClient::~StreamingClient() {
  TeardownResources resources;
  std::vector<std::shared_ptr<DeferredTeardownEntry>> deferred;
  StreamingClientCallbacks::ConnectResultCallback pending_sync_hook;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->destroyed = true;
    ++state_->connection_gen;
    state_->state = StreamingClientState::kIdle;
    state_->service_id.clear();
    state_->service_version.clear();
    state_->callbacks = {};
    pending_sync_hook = std::move(state_->sync_connect_hook);
    state_->sync_connect_hook = {};
    state_->sync_connect_gen = 0;
    resources = DetachActiveResourcesLocked(*state_);
    deferred = std::move(state_->deferred_teardowns);
    state_->deferred_teardowns.clear();
  }
  if (pending_sync_hook) {
    pending_sync_hook(common::errors::client::kInvalidClientState.ToResult());
  }
  ReleaseResources(std::move(resources));
  for (auto& entry : deferred) {
    if (entry) {
      entry->ReleaseOnce();
    }
  }
  deferred.clear();

  if (state_->owns_task_queue && state_->task_queue) {
    state_->task_queue->Stop();
  }
}

std::shared_ptr<StreamingClient> StreamingClient::Create(
    StreamingClientConfig config, StreamingClientCallbacks callbacks,
    std::shared_ptr<base::TaskQueue> task_queue) {
  if (config.mode == StreamingClientMode::kTcp) {
    return std::make_shared<StreamingTcpClient>(std::move(config), std::move(callbacks),
                                                std::move(task_queue));
  }
  return std::make_shared<StreamingClient>(std::move(config), std::move(callbacks),
                                           std::move(task_queue));
}

std::shared_ptr<StreamingClient> StreamingClient::Create(
    StreamingClientMode mode, StreamingClientCallbacks callbacks,
    std::shared_ptr<base::TaskQueue> task_queue) {
  StreamingClientConfig cfg;
  cfg.mode = mode;
  return Create(std::move(cfg), std::move(callbacks), std::move(task_queue));
}

StreamingClientMode StreamingClient::Mode() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->config.mode;
}

StreamingClientState StreamingClient::State() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->state;
}

std::string StreamingClient::GetClientId() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->client_id;
}

std::string StreamingClient::GetClientName() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->client_name;
}

std::string StreamingClient::GetClientVersion() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->config.client_version;
}

std::string StreamingClient::GetClientDescription() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->client_description;
}

std::string StreamingClient::GetServiceId() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->service_id;
}

std::string StreamingClient::GetServiceVersion() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->service_version;
}

std::shared_ptr<base::TaskQueue> StreamingClient::GetTaskQueue() const {
  return state_->task_queue;
}

void StreamingClient::SetCallbacks(StreamingClientCallbacks callbacks) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->destroyed) {
    return;
  }
  state_->callbacks = std::move(callbacks);
}

StreamingClient::TeardownResources StreamingClient::DetachActiveResourcesLocked(
    SharedState& state) {
  TeardownResources out;
  out.transport_observer = std::move(state.transport_observer);
  out.transport = std::move(state.transport);
  out.mux = std::move(state.mux);
  out.rpc = std::move(state.rpc);
  for (auto& [_, entry] : state.event_streams) {
    if (entry.stream) {
      out.event_streams.push_back(std::move(entry.stream));
    }
  }
  state.event_streams.clear();
  state.switch_channels.clear();
  state.sessions.clear();
  return out;
}

void StreamingClient::ReleaseResources(TeardownResources resources) {
  for (auto& es : resources.event_streams) {
    if (es) {
      es->Stop();
    }
  }
  if (resources.rpc) {
    resources.rpc->Stop();
  }
  if (resources.mux) {
    resources.mux->DetachSession();
  }
  if (resources.transport) {
    resources.transport->SetObserver({});
    resources.transport->Close();
  }
  resources.transport_observer.reset();
}

bool StreamingClient::SessionHasStreamIdLocked(const ManagedSessionEntry& entry,
                                               std::string_view stream_id) {
  if (entry.stream_channels.contains(std::string(stream_id))) {
    return true;
  }
  const auto match = [stream_id](const auto& s) { return s.stream_id == stream_id; };
  return std::any_of(entry.param.video_streams.begin(), entry.param.video_streams.end(), match) ||
         std::any_of(entry.param.audio_streams.begin(), entry.param.audio_streams.end(), match) ||
         std::any_of(entry.param.event_streams.begin(), entry.param.event_streams.end(), match);
}

std::expected<std::shared_ptr<protocol::BoundMediaChannel>, common::Result>
StreamingClient::AllocateStreamChannel(const std::shared_ptr<protocol::ChannelMultiplexer>& mux,
                                       uint32_t requested_channel) {
  if (requested_channel == 0U) {
    return mux->OpenMediaChannel();
  }
  if (requested_channel > static_cast<uint32_t>(protocol::kMaxDynamicChannel)) {
    return std::unexpected(common::errors::service::kInvalidChannelId.ToResult());
  }
  const uint8_t ch_id = static_cast<uint8_t>(requested_channel);
  auto bound_ch = std::make_shared<protocol::BoundMediaChannel>(
      ch_id, protocol::kInvalidChannelId, mux->ConnectionType(), mux->Session());
  std::weak_ptr<protocol::BoundMediaChannel> weak_ch = bound_ch;
  const common::Result alloc_res = mux->AllocateSpecificChannel(
      ch_id, [weak_ch](uint8_t /*ch*/, std::vector<std::byte> payload) {
        if (auto ch = weak_ch.lock()) {
          ch->DeliverIncoming(std::move(payload));
        }
      });
  if (!alloc_res.ok()) {
    return std::unexpected(alloc_res);
  }
  return bound_ch;
}

void StreamingClient::FireConnectResult(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                        const common::Result& result) {
  StreamingClientCallbacks::ConnectResultCallback user_cb;
  StreamingClientCallbacks::ConnectResultCallback sync_hook;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed) {
      return;
    }
    user_cb = state->callbacks.on_connect_result;
    if (state->sync_connect_gen == gen) {
      sync_hook = std::move(state->sync_connect_hook);
      state->sync_connect_hook = {};
      state->sync_connect_gen = 0;
    }
  }
  if (user_cb) {
    user_cb(result);
  }
  if (sync_hook) {
    sync_hook(result);
  }
}

common::Result StreamingClient::ConnectToServiceInternal(
    std::string_view client_name, std::string_view client_description,
    StreamingClientCallbacks::ConnectResultCallback sync_hook, uint64_t* out_gen) {
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kIdle) {
      return common::errors::client::kInvalidClientState.ToResult();
    }
    if (!ValidateEndpointConfig(state_->config) || state_->client_id.empty()) {
      return common::errors::client::kInvalidParam.ToResult();
    }
    if (!client_name.empty()) {
      state_->client_name.assign(client_name);
    } else if (state_->client_name.empty()) {
      state_->client_name = state_->client_id;
    }
    if (!client_description.empty()) {
      state_->client_description.assign(client_description);
    }
    state_->service_id.clear();
    state_->service_version.clear();
    state_->state = StreamingClientState::kConnecting;
    gen = ++state_->connection_gen;
    if (sync_hook) {
      state_->sync_connect_hook = std::move(sync_hook);
      state_->sync_connect_gen = gen;
    }
  }
  if (out_gen != nullptr) {
    *out_gen = gen;
  }

  std::weak_ptr<SharedState> weak_state = state_;
  state_->task_queue->Post([weak_state, gen]() {
    if (auto state = weak_state.lock()) {
      BeginConnectOnQueue(state, gen);
    }
  });
  return common::Result::Ok();
}

common::Result StreamingClient::ConnectToService() {
  return ConnectToServiceInternal({}, {}, {}, nullptr);
}

common::Result StreamingClient::ConnectToService(std::string_view client_name,
                                                 protocol::ClientRole role) {
  return ConnectToServiceInternal(client_name, protocol::ToString(role), {}, nullptr);
}

common::Result StreamingClient::ConnectToService(std::string_view client_name,
                                                 std::string_view client_description) {
  return ConnectToServiceInternal(client_name, client_description, {}, nullptr);
}

common::Result StreamingClient::ConnectToServiceSync(std::chrono::milliseconds wait_timeout) {
  return ConnectToServiceSync({}, std::string_view{}, wait_timeout);
}

common::Result StreamingClient::ConnectToServiceSync(std::string_view client_name,
                                                     protocol::ClientRole role,
                                                     std::chrono::milliseconds wait_timeout) {
  return ConnectToServiceSync(client_name, protocol::ToString(role), wait_timeout);
}

common::Result StreamingClient::ConnectToServiceSync(std::string_view client_name,
                                                     std::string_view client_description,
                                                     std::chrono::milliseconds wait_timeout) {
  if (state_->task_queue->IsCurrentThread()) {
    return common::errors::client::kInvalidClientState.ToResult();
  }

  auto prom = std::make_shared<std::promise<common::Result>>();
  auto fut = prom->get_future();
  auto fulfilled = std::make_shared<std::atomic<bool>>(false);
  auto hook = [prom, fulfilled](const common::Result& res) {
    if (!fulfilled->exchange(true, std::memory_order_acq_rel)) {
      prom->set_value(res);
    }
  };

  uint64_t gen = 0;
  const common::Result init_res =
      ConnectToServiceInternal(client_name, client_description, std::move(hook), &gen);
  if (!init_res.ok()) {
    return init_res;
  }

  if (fut.wait_for(wait_timeout) == std::future_status::ready) {
    return fut.get();
  }

  TeardownResources resources;
  bool already_connected = false;
  bool still_same_gen = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->sync_connect_gen == gen) {
      state_->sync_connect_hook = {};
      state_->sync_connect_gen = 0;
    }
    if (state_->connection_gen == gen) {
      still_same_gen = true;
      if (state_->state == StreamingClientState::kConnected) {
        already_connected = true;
      } else if (state_->state != StreamingClientState::kIdle) {
        ++state_->connection_gen;
        state_->state = StreamingClientState::kIdle;
        resources = DetachActiveResourcesLocked(*state_);
      }
    }
  }
  ReleaseResources(std::move(resources));

  if (already_connected) {
    return common::Result::Ok();
  }
  if (!still_same_gen && fut.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready) {
    return fut.get();
  }
  return common::errors::client::kRpcError.ToResult();
}

void StreamingClient::BeginConnectOnQueue(const std::shared_ptr<SharedState>& state,
                                          uint64_t gen) {
  StreamingClientConfig cfg;
  std::string client_id;
  std::string client_name;
  std::string client_desc;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnecting) {
      return;
    }
    cfg = state->config;
    client_id = state->client_id;
    client_name = state->client_name;
    client_desc = state->client_description;
  }

  base::TransportClientConfig tcfg{};
  tcfg.type = (cfg.mode == StreamingClientMode::kTcp) ? base::TransportType::kTcp
                                                      : base::TransportType::kLocalStream;
  tcfg.framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
  tcfg.remote_addr = base::NetworkEndpoint{
      .host = ResolveHost(cfg),
      .port = ResolvePort(cfg),
  };
  tcfg.send_buffer_bytes = cfg.send_buffer_bytes;
  tcfg.recv_buffer_bytes = cfg.recv_buffer_bytes;

  std::shared_ptr<base::ITransportClient> transport;
  common::ConnectionType conn_type = common::ConnectionType::kTcp;
  if (cfg.mode == StreamingClientMode::kTcp) {
    base::Tcp3TimingConfig timing{};
    const auto timeout_ms = std::max<int64_t>(500, cfg.connect_timeout.count());
    timing.connect_timeout_ms = static_cast<uint32_t>(timeout_ms);
    timing.recovery_window_ms = cfg.tcp_recovery_window_ms;
    transport = std::make_shared<base::TransportClientTcp3>(tcfg, nullptr, timing);
  } else {
    transport = std::make_shared<base::TransportClientLocalStream>(tcfg, nullptr);
  }

  auto mux = std::make_shared<protocol::ChannelMultiplexer>();
  auto transport_observer = std::make_shared<QueuedTransportObserver>(state->task_queue, mux);
  auto rpc = std::make_shared<protocol::RpcEndpoint>(
      state->task_queue->Executor(),
      [mux](std::vector<std::byte> bytes) {
        return mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
      });

  std::weak_ptr<SharedState> weak_state = state;
  std::weak_ptr<protocol::RpcEndpoint> weak_rpc = rpc;
  mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto locked_rpc = weak_rpc.lock()) {
      locked_rpc->OnReceiveChannelPayload(ch, payload);
    }
  });
  mux->SetClosedCallback([weak_state, gen](int32_t error_code, std::string_view reason) {
    if (auto locked = weak_state.lock()) {
      HandleTransportClosed(locked, gen, error_code, reason);
    }
  });

  rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kDisconnectClient,
      [weak_state, gen](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                        protocol::RpcReplyFn reply) {
        if (auto locked = weak_state.lock()) {
          HandleDisconnectClientRequest(locked, gen, body, std::move(reply));
        }
      });

  rpc->RegisterNotifyHandler(
      protocol::streaming_client_cmd::kProcessNotifyEvent,
      [weak_state, gen](uint16_t /*cmd_id*/, std::span<const std::byte> body) {
        if (auto locked = weak_state.lock()) {
          HandleIncomingNotifyEvent(locked, gen, body);
        }
      });

  rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kProcessClientRequestToClient,
      [weak_state, gen](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                        protocol::RpcReplyFn reply) {
        if (auto locked = weak_state.lock()) {
          HandleIncomingClientRequest(locked, gen, body, std::move(reply));
        }
      });

  rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kProcessServiceRequest,
      [weak_state, gen](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                        protocol::RpcReplyFn reply) {
        if (auto locked = weak_state.lock()) {
          HandleIncomingServiceRequest(locked, gen, body, std::move(reply));
        }
      });

  mux->AttachSession(transport, conn_type);
  transport->SetObserver(transport_observer);
  rpc->Start();

  bool aborted = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnecting) {
      aborted = true;
    } else {
      state->transport_observer = transport_observer;
      state->transport = transport;
      state->mux = mux;
      state->rpc = rpc;
    }
  }
  if (aborted) {
    TeardownResources res;
    res.transport_observer = std::move(transport_observer);
    res.rpc = std::move(rpc);
    res.mux = std::move(mux);
    res.transport = std::move(transport);
    ReleaseResources(std::move(res));
    return;
  }

  if (!transport->Start()) {
    TeardownResources resources;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->destroyed && state->connection_gen == gen &&
          state->state == StreamingClientState::kConnecting) {
        ++state->connection_gen;
        state->state = StreamingClientState::kIdle;
        resources = DetachActiveResourcesLocked(*state);
        should_notify = true;
      }
    }
    ReleaseResources(std::move(resources));
    if (should_notify) {
      FireConnectResult(state, gen, common::errors::client::kNetworkError.ToResult());
    }
    return;
  }

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnecting) {
      return;
    }
    state->state = StreamingClientState::kTransportConnected;
    state->state = StreamingClientState::kRpcConnecting;
  }

  ps_rpc::ConnectToServiceReq req;
  req.set_service_id(cfg.service_id);
  req.set_client_id(client_id);
  req.set_client_name(client_name);
  req.set_client_version(cfg.client_version);
  req.set_client_description(client_desc);

  rpc->SendRequest(protocol::streaming_client_cmd::kConnectToService, req, cfg.connect_timeout,
                   [weak_state, gen](protocol::RpcError err,
                                     std::span<const std::byte> resp_body) {
                     if (auto locked = weak_state.lock()) {
                       HandleConnectResponse(locked, gen, err, resp_body);
                     }
                   });
}

void StreamingClient::HandleConnectResponse(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                            protocol::RpcError err,
                                            std::span<const std::byte> resp_body) {
  if (err != protocol::RpcError::kOk) {
    TeardownResources resources;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->destroyed && state->connection_gen == gen &&
          state->state == StreamingClientState::kRpcConnecting) {
        ++state->connection_gen;
        state->state = StreamingClientState::kIdle;
        resources = DetachActiveResourcesLocked(*state);
        should_notify = true;
      }
    }
    ReleaseResources(std::move(resources));
    if (should_notify) {
      FireConnectResult(state, gen, common::errors::client::kRpcError.ToResult());
    }
    return;
  }

  ps_rpc::ConnectToServiceResp resp;
  if (!resp.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
    TeardownResources resources;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->destroyed && state->connection_gen == gen &&
          state->state == StreamingClientState::kRpcConnecting) {
        ++state->connection_gen;
        state->state = StreamingClientState::kIdle;
        resources = DetachActiveResourcesLocked(*state);
        should_notify = true;
      }
    }
    ReleaseResources(std::move(resources));
    if (should_notify) {
      FireConnectResult(state, gen, common::errors::client::kRpcError.ToResult());
    }
    return;
  }

  const common::Result server_result =
      resp.has_result() ? common::cvt::FromProto(resp.result()) : common::Result::Ok();
  if (!server_result.ok()) {
    TeardownResources resources;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->destroyed && state->connection_gen == gen &&
          state->state == StreamingClientState::kRpcConnecting) {
        ++state->connection_gen;
        state->state = StreamingClientState::kIdle;
        resources = DetachActiveResourcesLocked(*state);
        should_notify = true;
      }
    }
    ReleaseResources(std::move(resources));
    if (should_notify) {
      FireConnectResult(state, gen, server_result);
    }
    return;
  }

  bool became_connected = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->destroyed && state->connection_gen == gen &&
        state->state == StreamingClientState::kRpcConnecting) {
      if (!resp.client_id().empty()) {
        state->client_id = resp.client_id();
      }
      state->service_id = resp.service_id();
      state->service_version = resp.service_version();
      state->state = StreamingClientState::kConnected;
      became_connected = true;
    }
  }
  if (became_connected) {
    FireConnectResult(state, gen, common::Result::Ok());
  }
}

void StreamingClient::HandleTransportClosed(const std::shared_ptr<SharedState>& state, uint64_t gen,
                                            int32_t /*error_code*/, std::string_view /*reason*/) {
  TeardownResources resources;
  StreamingClientState prev_state = StreamingClientState::kIdle;
  StreamingClientCallbacks::DisconnectCallback disconnect_cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state == StreamingClientState::kIdle) {
      return;
    }
    prev_state = state->state;
    ++state->connection_gen;
    state->state = StreamingClientState::kIdle;
    state->service_id.clear();
    state->service_version.clear();
    resources = DetachActiveResourcesLocked(*state);
    disconnect_cb = state->callbacks.on_disconnect;
  }

  ReleaseResources(std::move(resources));

  if (prev_state == StreamingClientState::kConnected) {
    if (disconnect_cb) {
      disconnect_cb(common::errors::client::kNetworkDisconnect.ToResult());
    }
  } else {
    FireConnectResult(state, gen, common::errors::client::kNetworkError.ToResult());
  }
}

void StreamingClient::HandleDisconnectClientRequest(const std::shared_ptr<SharedState>& state,
                                                    uint64_t gen,
                                                    std::span<const std::byte> req_body,
                                                    protocol::RpcReplyFn reply) {
  ps_rpc::DisconnectClientReq req;
  (void)req.ParseFromArray(req_body.data(), static_cast<int>(req_body.size()));

  std::string resp_service_id;
  std::string resp_client_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen) {
      return;
    }
    resp_service_id = req.service_id().empty() ? state->service_id : req.service_id();
    resp_client_id = state->client_id;
  }

  if (reply) {
    ps_rpc::DisconnectClientResp resp;
    resp.set_service_id(resp_service_id);
    resp.set_client_id(resp_client_id);
    std::string serialized;
    if (resp.SerializeToString(&serialized)) {
      reply(0, StringToBytes(serialized));
    } else {
      reply(0, {});
    }
  }

  TeardownResources immediate;
  std::shared_ptr<DeferredTeardownEntry> deferred;
  std::shared_ptr<boost::asio::steady_timer> flush_timer;
  StreamingClientCallbacks::DisconnectCallback disconnect_cb;
  bool was_connected = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state == StreamingClientState::kIdle) {
      return;
    }
    was_connected = (state->state == StreamingClientState::kConnected);
    ++state->connection_gen;
    state->state = StreamingClientState::kIdle;
    state->service_id.clear();
    state->service_version.clear();
    immediate = DetachActiveResourcesLocked(*state);
    disconnect_cb = state->callbacks.on_disconnect;

    // Keep the old transport open briefly so DisconnectClientResp flushes cleanly to server.
    if (immediate.transport) {
      deferred = std::make_shared<DeferredTeardownEntry>();
      deferred->resources.transport = std::move(immediate.transport);
      flush_timer = std::make_shared<boost::asio::steady_timer>(state->task_queue->Executor());
      deferred->timer = flush_timer;
      state->deferred_teardowns.push_back(deferred);
    }
  }

  ReleaseResources(std::move(immediate));

  if (deferred && flush_timer) {
    std::weak_ptr<SharedState> weak_state = state;
    std::weak_ptr<DeferredTeardownEntry> weak_entry = deferred;
    flush_timer->expires_after(kDisconnectReplyFlushDelay);
    flush_timer->async_wait([weak_state, weak_entry](const boost::system::error_code& ec) {
      if (ec) {
        return;
      }
      if (auto entry = weak_entry.lock()) {
        entry->ReleaseOnce();
        if (auto locked = weak_state.lock()) {
          std::lock_guard<std::mutex> lock(locked->mutex);
          std::erase(locked->deferred_teardowns, entry);
        }
      }
    });
  }

  if (was_connected && disconnect_cb) {
    disconnect_cb(common::Result::Ok());
  }
}

common::Result StreamingClient::DisconnectFromService(int32_t reason_code) {
  TeardownResources resources;
  StreamingClientCallbacks::ConnectResultCallback pending_sync_hook;
  std::string client_id;
  std::chrono::milliseconds timeout = protocol::rpc_timeouts::kDisconnectFromService;
  bool send_rpc = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state == StreamingClientState::kIdle) {
      return common::Result::Ok();
    }
    send_rpc = (state_->state == StreamingClientState::kConnected && state_->rpc != nullptr);
    ++state_->connection_gen;
    state_->state = StreamingClientState::kIdle;
    state_->service_id.clear();
    state_->service_version.clear();
    pending_sync_hook = std::move(state_->sync_connect_hook);
    state_->sync_connect_hook = {};
    state_->sync_connect_gen = 0;
    client_id = state_->client_id;
    timeout = state_->config.disconnect_timeout;
    resources = DetachActiveResourcesLocked(*state_);
  }

  if (pending_sync_hook) {
    pending_sync_hook(common::errors::client::kInvalidClientState.ToResult());
  }

  if (!send_rpc) {
    ReleaseResources(std::move(resources));
    return common::Result::Ok();
  }

  ps_rpc::DisconnectFromServiceReq req;
  req.set_reason_code(reason_code);
  req.set_client_id(client_id);

  if (state_->task_queue->IsCurrentThread()) {
    auto deferred = std::make_shared<DeferredTeardownEntry>();
    std::shared_ptr<protocol::RpcEndpoint> local_rpc = resources.rpc;
    deferred->resources = std::move(resources);
    bool registered = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (!state_->destroyed) {
        state_->deferred_teardowns.push_back(deferred);
        registered = true;
      }
    }
    if (!registered) {
      deferred->ReleaseOnce();
      return common::Result::Ok();
    }

    std::weak_ptr<SharedState> weak_state = state_;
    std::weak_ptr<DeferredTeardownEntry> weak_entry = deferred;
    local_rpc->SendRequest(
        protocol::streaming_client_cmd::kDisconnectFromService, req, timeout,
        [weak_state, weak_entry](protocol::RpcError /*err*/, std::span<const std::byte> /*body*/) {
          if (auto entry = weak_entry.lock()) {
            entry->ReleaseOnce();
            if (auto locked = weak_state.lock()) {
              std::lock_guard<std::mutex> lock(locked->mutex);
              std::erase(locked->deferred_teardowns, entry);
            }
          }
        });
    return common::Result::Ok();
  }

  auto prom = std::make_shared<std::promise<common::Result>>();
  auto fut = prom->get_future();
  auto done = std::make_shared<std::atomic<bool>>(false);

  resources.rpc->SendRequest(
      protocol::streaming_client_cmd::kDisconnectFromService, req, timeout,
      [prom, done](protocol::RpcError err, std::span<const std::byte> resp_body) {
        if (done->exchange(true, std::memory_order_acq_rel)) {
          return;
        }
        if (err != protocol::RpcError::kOk) {
          prom->set_value(common::errors::client::kRpcError.ToResult());
          return;
        }
        ps_rpc::DisconnectFromServiceResp resp;
        if (!resp.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
          prom->set_value(common::errors::client::kRpcError.ToResult());
          return;
        }
        prom->set_value(resp.has_result() ? common::cvt::FromProto(resp.result())
                                          : common::Result::Ok());
      });

  common::Result out = common::errors::client::kRpcError.ToResult();
  if (fut.wait_for(timeout + kDisconnectWaitMargin) == std::future_status::ready) {
    out = fut.get();
  }
  ReleaseResources(std::move(resources));
  return out;
}

common::Result StreamingClient::SendNotifyEvent(const ps_rpc::EventMessage& event) {
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      return common::errors::client::kInvalidClientState.ToResult();
    }
    rpc = state_->rpc;
  }
  const protocol::RpcError err =
      rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, event);
  if (err != protocol::RpcError::kOk) {
    return common::errors::client::kRpcError.ToResult();
  }
  return common::Result::Ok();
}

common::Result StreamingClient::SendNotifyProto(const google::protobuf::Message& msg,
                                                int32_t event_id) {
  auto ev = protocol::MakeEventMessage(msg, event_id);
  if (!ev) {
    return ev.error();
  }
  return SendNotifyEvent(*ev);
}

uint32_t StreamingClient::SendClientRequest(const ps_rpc::EventMessage& req,
                                            ClientEventResponseCallback cb) {
  std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    timeout = state_->config.request_timeout;
  }
  return SendClientRequest(req, timeout, std::move(cb));
}

uint32_t StreamingClient::SendClientRequest(const ps_rpc::EventMessage& req,
                                            std::chrono::milliseconds timeout,
                                            ClientEventResponseCallback cb) {
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      rpc = nullptr;
    } else {
      rpc = state_->rpc;
    }
  }
  if (!rpc) {
    if (cb) {
      cb(protocol::RpcError::kNotRunning, ps_rpc::EventMessage{});
    }
    return 0U;
  }

  return rpc->SendRequest(
      protocol::streaming_client_cmd::kProcessClientRequestToServer, req, timeout,
      [cb = std::move(cb)](protocol::RpcError err, std::span<const std::byte> body) {
        ps_rpc::EventMessage resp;
        if (err != protocol::RpcError::kOk) {
          if (cb) {
            cb(err, std::move(resp));
          }
          return;
        }
        if (!body.empty() && !resp.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
          if (cb) {
            cb(protocol::RpcError::kParseResponseFailed, ps_rpc::EventMessage{});
          }
          return;
        }
        if (cb) {
          cb(protocol::RpcError::kOk, std::move(resp));
        }
      });
}

void StreamingClient::HandleIncomingNotifyEvent(const std::shared_ptr<SharedState>& state,
                                                uint64_t gen, std::span<const std::byte> body) {
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    return;
  }
  StreamingClientCallbacks::NotifyEventCallback cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnected) {
      return;
    }
    cb = state->callbacks.on_receive_notify_event;
  }
  if (cb) {
    cb(event);
  }
}

void StreamingClient::HandleIncomingClientRequest(const std::shared_ptr<SharedState>& state,
                                                  uint64_t gen,
                                                  std::span<const std::byte> req_body,
                                                  protocol::RpcReplyFn reply) {
  ps_rpc::EventMessage req_event;
  if (!req_event.ParseFromArray(req_body.data(), static_cast<int>(req_body.size()))) {
    if (reply) {
      reply(static_cast<int32_t>(protocol::RpcError::kParseRequestFailed), {});
    }
    return;
  }

  StreamingClientCallbacks::ClientRequestCallback cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnected) {
      return;
    }
    cb = state->callbacks.on_receive_client_request;
  }

  if (!cb) {
    ReplyWithResultEvent(reply, common::errors::client::kNotSupported.ToResult());
    return;
  }

  cb(req_event, [reply = std::move(reply)](int32_t err_code, const ps_rpc::EventMessage& resp) {
    if (!reply) {
      return;
    }
    std::string serialized;
    if (!resp.SerializeToString(&serialized)) {
      reply(static_cast<int32_t>(common::errors::client::kInternalError.Packed()), {});
      return;
    }
    reply(err_code, StringToBytes(serialized));
  });
}

void StreamingClient::HandleIncomingServiceRequest(const std::shared_ptr<SharedState>& state,
                                                   uint64_t gen,
                                                   std::span<const std::byte> req_body,
                                                   protocol::RpcReplyFn reply) {
  ps_rpc::EventMessage req_event;
  if (!req_event.ParseFromArray(req_body.data(), static_cast<int>(req_body.size()))) {
    ReplyWithResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventAllocateSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyWithResultEvent(reply, parsed.error());
      return;
    }
    const std::string& sw_type = parsed->switch_type();
    const int32_t ch = parsed->channel_id();
    if (sw_type.empty() || ch < static_cast<int32_t>(protocol::kMinDynamicChannel) ||
        ch > static_cast<int32_t>(protocol::kMaxDynamicChannel)) {
      ReplyWithResultEvent(reply, common::errors::service::kInvalidChannelId.ToResult());
      return;
    }

    SwitchChannelInfo prepared_info;
    StreamingClientCallbacks::SwitchPreparedCallback prepared_cb;
    bool notify_prepared = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed || state->connection_gen != gen) {
        return;
      }
      auto& entry = state->switch_channels[sw_type];
      entry.info.switch_type = sw_type;
      entry.info.remote_channel_id = static_cast<uint8_t>(ch);
      entry.info.remote_allocated = true;
      if (entry.info.IsPrepared() && !entry.prepared_notified) {
        entry.prepared_notified = true;
        prepared_info = entry.info;
        prepared_cb = state->callbacks.on_switch_channel_prepared;
        notify_prepared = true;
      }
    }
    ReplyWithResultEvent(reply, common::Result::Ok());
    if (notify_prepared && prepared_cb) {
      prepared_cb(prepared_info);
    }
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventReleaseSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::ReleaseSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyWithResultEvent(reply, parsed.error());
      return;
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed || state->connection_gen != gen) {
        return;
      }
      auto it = state->switch_channels.find(parsed->switch_type());
      if (it != state->switch_channels.end()) {
        it->second.info.remote_channel_id = protocol::kInvalidChannelId;
        it->second.info.remote_allocated = false;
        it->second.prepared_notified = false;
      }
    }
    ReplyWithResultEvent(reply, common::Result::Ok());
    return;
  }

  ReplyWithResultEvent(reply, common::errors::client::kNotSupported.ToResult());
}

void StreamingClient::HandleIncomingSwitchPayload(const std::weak_ptr<SharedState>& weak_state,
                                                  uint64_t gen, const std::string& switch_type,
                                                  uint8_t channel_id,
                                                  std::vector<std::byte> payload) {
  auto state = weak_state.lock();
  if (!state) {
    return;
  }
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
    return;
  }

  SwitchEventCallback per_switch_cb;
  SwitchEventCallback global_cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed || state->connection_gen != gen ||
        state->state != StreamingClientState::kConnected) {
      return;
    }
    auto it = state->switch_channels.find(switch_type);
    if (it == state->switch_channels.end() || it->second.info.local_channel_id != channel_id) {
      return;
    }
    per_switch_cb = it->second.event_callback;
    global_cb = state->callbacks.on_receive_switch_event;
  }
  if (per_switch_cb) {
    per_switch_cb(switch_type, event);
  }
  if (global_cb) {
    global_cb(switch_type, event);
  }
}

void StreamingClient::RegisterSwitchChannel(std::string_view switch_type,
                                            SwitchEventCallback on_event,
                                            SwitchAllocateCallback on_done,
                                            std::chrono::milliseconds timeout) {
  if (switch_type.empty()) {
    if (on_done) {
      on_done(common::errors::client::kInvalidParam.ToResult(), protocol::kInvalidChannelId);
    }
    return;
  }

  const std::string sw_key(switch_type);
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  uint8_t existing_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc ||
        !state_->mux) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->switch_channels.find(sw_key);
      if (it != state_->switch_channels.end() &&
          protocol::IsDynamicChannelId(it->second.info.local_channel_id)) {
        if (on_event) {
          it->second.event_callback = std::move(on_event);
        }
        existing_ch = it->second.info.local_channel_id;
        early_err = common::errors::service::kLocalChannelExisted.ToResult();
      } else {
        rpc = state_->rpc;
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (on_done) {
      on_done(early_err, existing_ch);
    }
    return;
  }

  std::weak_ptr<SharedState> weak_state = state_;
  auto alloc = mux->AllocateChannel(
      [weak_state, gen, sw_key](uint8_t ch, std::vector<std::byte> payload) {
        HandleIncomingSwitchPayload(weak_state, gen, sw_key, ch, std::move(payload));
      });
  if (!alloc) {
    if (on_done) {
      on_done(alloc.error(), protocol::kInvalidChannelId);
    }
    return;
  }
  const uint8_t local_ch = *alloc;

  bool commit_ok = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->destroyed && state_->connection_gen == gen &&
        state_->state == StreamingClientState::kConnected) {
      auto& entry = state_->switch_channels[sw_key];
      if (!protocol::IsDynamicChannelId(entry.info.local_channel_id)) {
        entry.info.switch_type = sw_key;
        entry.info.local_channel_id = local_ch;
        entry.info.local_allocated = false;
        entry.event_callback = std::move(on_event);
        commit_ok = true;
      }
    }
  }
  if (!commit_ok) {
    (void)mux->ReleaseChannel(local_ch);
    if (on_done) {
      on_done(common::errors::service::kLocalChannelExisted.ToResult(),
              protocol::kInvalidChannelId);
    }
    return;
  }

  ps_rpc::AllocateSwitchChannelEvent req_body;
  req_body.set_switch_type(sw_key);
  req_body.set_channel_id(static_cast<int32_t>(local_ch));
  auto req_event = protocol::MakeEventMessage(req_body);
  if (!req_event) {
    (void)mux->ReleaseChannel(local_ch);
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      auto it = state_->switch_channels.find(sw_key);
      if (it != state_->switch_channels.end() && it->second.info.local_channel_id == local_ch) {
        it->second.info.local_channel_id = protocol::kInvalidChannelId;
      }
    }
    if (on_done) {
      on_done(req_event.error(), protocol::kInvalidChannelId);
    }
    return;
  }

  rpc->SendRequest(
      protocol::streaming_server_cmd::kProcessServiceRequest, *req_event, timeout,
      [weak_state, gen, sw_key, local_ch, mux, on_done = std::move(on_done)](
          protocol::RpcError rpc_err, std::span<const std::byte> resp_bytes) {
        common::Result res = common::Result::Ok();
        if (rpc_err != protocol::RpcError::kOk) {
          res = common::errors::client::kRpcError.ToResult();
        } else if (!resp_bytes.empty()) {
          ps_rpc::EventMessage resp_ev;
          if (!resp_ev.ParseFromArray(resp_bytes.data(), static_cast<int>(resp_bytes.size()))) {
            res = common::errors::client::kRpcError.ToResult();
          } else if (!resp_ev.contents().empty()) {
            ps_rpc::Result proto_res;
            if (proto_res.ParseFromString(resp_ev.contents())) {
              res = common::cvt::FromProto(proto_res);
            }
          }
        }

        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }

        SwitchChannelInfo prepared_info;
        StreamingClientCallbacks::SwitchPreparedCallback prepared_cb;
        bool notify_prepared = false;
        bool release_local = false;
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (locked->destroyed || locked->connection_gen != gen) {
            return;
          }
          auto it = locked->switch_channels.find(sw_key);
          if (it != locked->switch_channels.end() &&
              it->second.info.local_channel_id == local_ch) {
            if (res.ok()) {
              it->second.info.local_allocated = true;
              if (it->second.info.IsPrepared() && !it->second.prepared_notified) {
                it->second.prepared_notified = true;
                prepared_info = it->second.info;
                prepared_cb = locked->callbacks.on_switch_channel_prepared;
                notify_prepared = true;
              }
            } else {
              it->second.info.local_channel_id = protocol::kInvalidChannelId;
              it->second.info.local_allocated = false;
              release_local = true;
            }
          }
        }
        if (release_local) {
          (void)mux->ReleaseChannel(local_ch);
        }
        if (on_done) {
          on_done(res, res.ok() ? local_ch : protocol::kInvalidChannelId);
        }
        if (notify_prepared && prepared_cb) {
          prepared_cb(prepared_info);
        }
      });
}

common::Result StreamingClient::UnregisterSwitchChannel(std::string_view switch_type) {
  const std::string sw_key(switch_type);
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint8_t local_ch = protocol::kInvalidChannelId;
  std::chrono::milliseconds timeout = protocol::rpc_timeouts::kProcessServiceRequest;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed) {
      return common::errors::client::kInvalidClientState.ToResult();
    }
    auto it = state_->switch_channels.find(sw_key);
    if (it == state_->switch_channels.end() ||
        !protocol::IsDynamicChannelId(it->second.info.local_channel_id)) {
      return common::errors::service::kInvalidSwitchType.ToResult();
    }
    local_ch = it->second.info.local_channel_id;
    it->second.info.local_channel_id = protocol::kInvalidChannelId;
    it->second.info.local_allocated = false;
    it->second.prepared_notified = false;
    it->second.event_callback = {};
    rpc = state_->rpc;
    mux = state_->mux;
    timeout = state_->config.request_timeout;
  }

  if (mux) {
    (void)mux->ReleaseChannel(local_ch);
  }
  if (rpc && rpc->IsRunning()) {
    ps_rpc::ReleaseSwitchChannelEvent rel;
    rel.set_switch_type(sw_key);
    rel.set_channel_id(static_cast<int32_t>(local_ch));
    if (auto ev = protocol::MakeEventMessage(rel)) {
      rpc->SendRequest(protocol::streaming_server_cmd::kProcessServiceRequest, *ev, timeout,
                       [](protocol::RpcError, std::span<const std::byte>) {});
    }
  }
  return common::Result::Ok();
}

common::Result StreamingClient::SetRemoteSwitchChannel(std::string_view switch_type,
                                                       uint8_t remote_channel_id) {
  if (switch_type.empty() || !protocol::IsDynamicChannelId(remote_channel_id)) {
    return common::errors::client::kInvalidParam.ToResult();
  }
  SwitchChannelInfo prepared_info;
  StreamingClientCallbacks::SwitchPreparedCallback prepared_cb;
  bool notify_prepared = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed) {
      return common::errors::client::kInvalidClientState.ToResult();
    }
    const std::string sw_key(switch_type);
    auto& entry = state_->switch_channels[sw_key];
    entry.info.switch_type = sw_key;
    entry.info.remote_channel_id = remote_channel_id;
    entry.info.remote_allocated = true;
    if (entry.info.IsPrepared() && !entry.prepared_notified) {
      entry.prepared_notified = true;
      prepared_info = entry.info;
      prepared_cb = state_->callbacks.on_switch_channel_prepared;
      notify_prepared = true;
    }
  }
  if (notify_prepared && prepared_cb) {
    prepared_cb(prepared_info);
  }
  return common::Result::Ok();
}

common::Result StreamingClient::SendSwitchEvent(std::string_view switch_type,
                                                const ps_rpc::EventMessage& event) {
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint8_t remote_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->mux) {
      return common::errors::client::kInvalidClientState.ToResult();
    }
    auto it = state_->switch_channels.find(std::string(switch_type));
    if (it == state_->switch_channels.end() || !it->second.info.remote_allocated ||
        !protocol::IsDynamicChannelId(it->second.info.remote_channel_id)) {
      return common::errors::service::kInvalidChannelId.ToResult();
    }
    mux = state_->mux;
    remote_ch = it->second.info.remote_channel_id;
  }

  // Bare EventMessage on Switch channel: ZERO ps_rpc::Rpc framing header bytes (WP-4 §4.1).
  std::string serialized;
  if (!event.SerializeToString(&serialized) || serialized.empty()) {
    return common::errors::pico_connect::kProtobufError.ToResult();
  }
  if (!mux->SendOnChannel(remote_ch, StringToBytes(serialized))) {
    return common::errors::client::kNetworkError.ToResult();
  }
  return common::Result::Ok();
}

common::Result StreamingClient::SendSwitchProto(std::string_view switch_type,
                                                const google::protobuf::Message& msg,
                                                int32_t event_id) {
  auto ev = protocol::MakeEventMessage(msg, event_id);
  if (!ev) {
    return ev.error();
  }
  return SendSwitchEvent(switch_type, *ev);
}

std::optional<SwitchChannelInfo> StreamingClient::GetSwitchChannelInfo(
    std::string_view switch_type) const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->switch_channels.find(std::string(switch_type));
  if (it == state_->switch_channels.end()) {
    return std::nullopt;
  }
  return it->second.info;
}

std::expected<std::shared_ptr<protocol::EventStream>, common::Result>
StreamingClient::BindEventStream(std::string stream_id, uint8_t remote_channel_id) {
  if (stream_id.empty()) {
    stream_id = protocol::GenerateRandomId(kClientIdLength);
  }
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->mux) {
      return std::unexpected(common::errors::client::kInvalidClientState.ToResult());
    }
    if (state_->event_streams.contains(stream_id)) {
      return std::unexpected(common::errors::service::kLocalChannelExisted.ToResult());
    }
    mux = state_->mux;
    gen = state_->connection_gen;
  }

  auto ch_res = mux->OpenMediaChannel(remote_channel_id);
  if (!ch_res) {
    return std::unexpected(ch_res.error());
  }
  auto bound_ch = *ch_res;
  auto es = std::make_shared<protocol::EventStream>(state_->task_queue, bound_ch, stream_id);
  const common::Result start_res = es->Start();
  if (!start_res.ok()) {
    (void)mux->ReleaseChannel(bound_ch->LocalChannelId());
    return std::unexpected(start_res);
  }

  bool committed = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->destroyed && state_->connection_gen == gen &&
        state_->state == StreamingClientState::kConnected &&
        !state_->event_streams.contains(stream_id)) {
      state_->event_streams.emplace(
          stream_id, BoundEventStreamEntry{
                         .stream_id = stream_id,
                         .local_channel_id = bound_ch->LocalChannelId(),
                         .channel = bound_ch,
                         .stream = es,
                     });
      committed = true;
    }
  }
  if (!committed) {
    es->Stop();
    (void)mux->ReleaseChannel(bound_ch->LocalChannelId());
    return std::unexpected(common::errors::client::kInvalidClientState.ToResult());
  }
  return es;
}

common::Result StreamingClient::UpdateEventStreamRemoteChannel(std::string_view stream_id,
                                                               uint8_t remote_channel_id) {
  if (!protocol::IsDynamicChannelId(remote_channel_id)) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  std::shared_ptr<protocol::BoundMediaChannel> ch;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->event_streams.find(std::string(stream_id));
    if (it == state_->event_streams.end()) {
      return common::errors::service::kInvalidStreamID.ToResult();
    }
    ch = it->second.channel;
  }
  if (ch) {
    ch->SetRemoteChannelId(remote_channel_id);
  }
  return common::Result::Ok();
}

common::Result StreamingClient::UnbindEventStream(std::string_view stream_id) {
  std::shared_ptr<protocol::EventStream> es;
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint8_t local_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->event_streams.find(std::string(stream_id));
    if (it == state_->event_streams.end()) {
      return common::errors::service::kInvalidStreamID.ToResult();
    }
    es = std::move(it->second.stream);
    local_ch = it->second.local_channel_id;
    state_->event_streams.erase(it);
    mux = state_->mux;
  }
  if (es) {
    es->Stop();
  }
  if (mux && protocol::IsDynamicChannelId(local_ch)) {
    (void)mux->ReleaseChannel(local_ch);
  }
  return common::Result::Ok();
}

std::shared_ptr<protocol::EventStream> StreamingClient::GetEventStream(
    std::string_view stream_id) const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->event_streams.find(std::string(stream_id));
  if (it == state_->event_streams.end()) {
    return nullptr;
  }
  return it->second.stream;
}

void StreamingClient::StartSession(common::SessionParam param, SessionRpcCallback cb,
                                   std::chrono::milliseconds timeout) {
  if (param.session_id.empty()) {
    param.session_id = protocol::GenerateRandomId(kClientIdLength);
  }
  const std::string session_id = param.session_id;
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  uint64_t gen = 0;
  bool not_connected = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      not_connected = true;
    } else {
      rpc = state_->rpc;
      gen = state_->connection_gen;
    }
  }
  if (not_connected) {
    if (cb) {
      cb(common::errors::client::kInvalidClientState.ToResult(), session_id);
    }
    return;
  }

  ps_rpc::CreateSessionReq req;
  common::cvt::ToProto(param, req.mutable_session_param());

  std::weak_ptr<SharedState> weak_state = state_;
  rpc->SendTypedRequest<ps_rpc::CreateSessionResp>(
      protocol::streaming_server_cmd::kCompatibleCreateSession, req, timeout,
      [weak_state, gen, param = std::move(param), cb = std::move(cb)](
          protocol::RpcError rpc_err, ps_rpc::CreateSessionResp resp) {
        common::Result res = common::Result::Ok();
        std::string sid = param.session_id;
        if (rpc_err != protocol::RpcError::kOk) {
          res = common::errors::client::kRpcError.ToResult();
        } else {
          if (!resp.session_id().empty()) {
            sid = resp.session_id();
          }
          if (resp.has_result()) {
            res = common::cvt::FromProto(resp.result());
          }
        }
        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }
        if (res.ok()) {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (!locked->destroyed && locked->connection_gen == gen) {
            ManagedSessionEntry entry;
            entry.param = param;
            entry.param.session_id = sid;
            entry.state = common::SessionStateType::kReady;
            locked->sessions[sid] = std::move(entry);
          }
        }
        if (cb) {
          cb(res, sid);
        }
      });
}

void StreamingClient::UpdateSession(common::SessionParam param, common::SessionStateType state_val,
                                    SessionRpcCallback cb, std::chrono::milliseconds timeout) {
  const std::string session_id = param.session_id;
  if (session_id.empty()) {
    if (cb) {
      cb(common::errors::client::kInvalidParam.ToResult(), {});
    }
    return;
  }

  std::shared_ptr<protocol::RpcEndpoint> rpc;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else if (!state_->sessions.contains(session_id)) {
      early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
    } else {
      rpc = state_->rpc;
      gen = state_->connection_gen;
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, session_id);
    }
    return;
  }

  ps_rpc::UpdateSessionStateReq req;
  req.set_session_state(common::cvt::ToProto(state_val));
  common::cvt::ToProto(param, req.mutable_session_param());

  std::weak_ptr<SharedState> weak_state = state_;
  rpc->SendTypedRequest<ps_rpc::UpdateSessionStateResp>(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState, req, timeout,
      [weak_state, gen, param = std::move(param), state_val, cb = std::move(cb)](
          protocol::RpcError rpc_err, ps_rpc::UpdateSessionStateResp resp) {
        common::Result res = common::Result::Ok();
        std::string sid = param.session_id;
        if (rpc_err != protocol::RpcError::kOk) {
          res = common::errors::client::kRpcError.ToResult();
        } else {
          if (!resp.session_id().empty()) {
            sid = resp.session_id();
          }
          if (resp.has_result()) {
            res = common::cvt::FromProto(resp.result());
          }
        }
        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }
        if (res.ok()) {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (!locked->destroyed && locked->connection_gen == gen) {
            auto it = locked->sessions.find(sid);
            if (it != locked->sessions.end()) {
              it->second.param = param;
              it->second.param.session_id = sid;
              it->second.state = state_val;
            }
          }
        }
        if (cb) {
          cb(res, sid);
        }
      });
}

void StreamingClient::StopSession(std::string_view session_id, SessionRpcCallback cb,
                                  std::chrono::milliseconds timeout) {
  const std::string sid(session_id);
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  common::SessionParam param;
  std::vector<uint8_t> channels_to_release;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else {
        param = it->second.param;
        for (const auto& [_, ch] : it->second.stream_channels) {
          if (ch && protocol::IsDynamicChannelId(ch->LocalChannelId())) {
            channels_to_release.push_back(ch->LocalChannelId());
          }
        }
        state_->sessions.erase(it);
        rpc = state_->rpc;
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, sid);
    }
    return;
  }

  if (mux) {
    for (uint8_t ch : channels_to_release) {
      (void)mux->ReleaseChannel(ch);
    }
  }

  ps_rpc::UpdateSessionStateReq req;
  req.set_session_state(common::cvt::ToProto(common::SessionStateType::kFinished));
  common::cvt::ToProto(param, req.mutable_session_param());

  std::weak_ptr<SharedState> weak_state = state_;
  rpc->SendTypedRequest<ps_rpc::UpdateSessionStateResp>(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState, req, timeout,
      [weak_state, gen, sid, cb = std::move(cb)](protocol::RpcError rpc_err,
                                                 ps_rpc::UpdateSessionStateResp resp) {
        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (locked->destroyed || locked->connection_gen != gen) {
            return;
          }
        }
        common::Result res = common::Result::Ok();
        if (rpc_err != protocol::RpcError::kOk) {
          res = common::errors::client::kRpcError.ToResult();
        } else if (resp.has_result()) {
          res = common::cvt::FromProto(resp.result());
        }
        if (cb) {
          cb(res, sid);
        }
      });
}

void StreamingClient::SendUpdateSessionAfterStreamMutation(
    const std::string& session_id, std::string stream_id,
    std::shared_ptr<protocol::BoundMediaChannel> new_channel, bool rollback_on_failure,
    CreateStreamCallback cb, std::chrono::milliseconds timeout) {
  std::shared_ptr<protocol::RpcEndpoint> rpc;
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  common::SessionParam snapshot;
  common::SessionStateType cur_state = common::SessionStateType::kReady;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->rpc) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(session_id);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else {
        snapshot = it->second.param;
        cur_state = it->second.state;
        rpc = state_->rpc;
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, nullptr);
    }
    return;
  }

  ps_rpc::UpdateSessionStateReq req;
  req.set_session_state(common::cvt::ToProto(cur_state));
  common::cvt::ToProto(snapshot, req.mutable_session_param());

  std::weak_ptr<SharedState> weak_state = state_;
  rpc->SendTypedRequest<ps_rpc::UpdateSessionStateResp>(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState, req, timeout,
      [weak_state, gen, session_id, stream_id = std::move(stream_id),
       new_channel = std::move(new_channel), rollback_on_failure, mux, cb = std::move(cb)](
          protocol::RpcError rpc_err, ps_rpc::UpdateSessionStateResp resp) {
        common::Result res = common::Result::Ok();
        if (rpc_err != protocol::RpcError::kOk) {
          res = common::errors::client::kRpcError.ToResult();
        } else if (resp.has_result()) {
          res = common::cvt::FromProto(resp.result());
        }

        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }
        bool should_release = false;
        uint8_t ch_id = protocol::kInvalidChannelId;
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (locked->destroyed || locked->connection_gen != gen) {
            return;
          }
          if (!res.ok() && rollback_on_failure) {
            auto it = locked->sessions.find(session_id);
            if (it != locked->sessions.end()) {
              std::erase_if(it->second.param.video_streams,
                            [&stream_id](const auto& s) { return s.stream_id == stream_id; });
              std::erase_if(it->second.param.audio_streams,
                            [&stream_id](const auto& s) { return s.stream_id == stream_id; });
              std::erase_if(it->second.param.event_streams,
                            [&stream_id](const auto& s) { return s.stream_id == stream_id; });
              auto ch_it = it->second.stream_channels.find(stream_id);
              if (ch_it != it->second.stream_channels.end()) {
                if (ch_it->second) {
                  ch_id = ch_it->second->LocalChannelId();
                  should_release = protocol::IsDynamicChannelId(ch_id);
                }
                it->second.stream_channels.erase(ch_it);
              }
            }
          }
        }
        if (should_release && mux) {
          (void)mux->ReleaseChannel(ch_id);
        }
        if (cb) {
          cb(res, res.ok() ? new_channel : nullptr);
        }
      });
}

void StreamingClient::CreateStream(std::string_view session_id, common::VideoStream stream,
                                   CreateStreamCallback cb, std::chrono::milliseconds timeout) {
  if (stream.stream_id.empty()) {
    stream.stream_id = protocol::GenerateRandomId(kClientIdLength);
  }
  const std::string sid(session_id);
  const std::string stream_id = stream.stream_id;

  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->mux) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        early_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, nullptr);
    }
    return;
  }

  auto ch_res = AllocateStreamChannel(mux, stream.connection_config.channel);
  if (!ch_res) {
    if (cb) {
      cb(ch_res.error(), nullptr);
    }
    return;
  }
  auto bound_ch = *ch_res;
  stream.connection_config.channel = bound_ch->LocalChannelId();

  common::Result commit_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->connection_gen != gen ||
        state_->state != StreamingClientState::kConnected) {
      commit_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        commit_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        commit_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        it->second.param.video_streams.push_back(std::move(stream));
        it->second.stream_channels[stream_id] = bound_ch;
      }
    }
  }
  if (!commit_err.ok()) {
    (void)mux->ReleaseChannel(bound_ch->LocalChannelId());
    if (cb) {
      cb(commit_err, nullptr);
    }
    return;
  }

  SendUpdateSessionAfterStreamMutation(sid, stream_id, std::move(bound_ch),
                                       /*rollback_on_failure=*/true, std::move(cb), timeout);
}

void StreamingClient::CreateStream(std::string_view session_id, common::AudioStream stream,
                                   CreateStreamCallback cb, std::chrono::milliseconds timeout) {
  if (stream.stream_id.empty()) {
    stream.stream_id = protocol::GenerateRandomId(kClientIdLength);
  }
  const std::string sid(session_id);
  const std::string stream_id = stream.stream_id;

  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->mux) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        early_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, nullptr);
    }
    return;
  }

  auto ch_res = AllocateStreamChannel(mux, stream.connection_config.channel);
  if (!ch_res) {
    if (cb) {
      cb(ch_res.error(), nullptr);
    }
    return;
  }
  auto bound_ch = *ch_res;
  stream.connection_config.channel = bound_ch->LocalChannelId();

  common::Result commit_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->connection_gen != gen ||
        state_->state != StreamingClientState::kConnected) {
      commit_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        commit_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        commit_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        it->second.param.audio_streams.push_back(std::move(stream));
        it->second.stream_channels[stream_id] = bound_ch;
      }
    }
  }
  if (!commit_err.ok()) {
    (void)mux->ReleaseChannel(bound_ch->LocalChannelId());
    if (cb) {
      cb(commit_err, nullptr);
    }
    return;
  }

  SendUpdateSessionAfterStreamMutation(sid, stream_id, std::move(bound_ch),
                                       /*rollback_on_failure=*/true, std::move(cb), timeout);
}

void StreamingClient::CreateStream(std::string_view session_id, common::EventStreamConfig stream,
                                   CreateStreamCallback cb, std::chrono::milliseconds timeout) {
  if (stream.stream_id.empty()) {
    stream.stream_id = protocol::GenerateRandomId(kClientIdLength);
  }
  const std::string sid(session_id);
  const std::string stream_id = stream.stream_id;

  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint64_t gen = 0;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected || !state_->mux) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        early_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        mux = state_->mux;
        gen = state_->connection_gen;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, nullptr);
    }
    return;
  }

  auto ch_res = AllocateStreamChannel(mux, stream.connection_config.channel);
  if (!ch_res) {
    if (cb) {
      cb(ch_res.error(), nullptr);
    }
    return;
  }
  auto bound_ch = *ch_res;
  stream.connection_config.channel = bound_ch->LocalChannelId();

  common::Result commit_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->connection_gen != gen ||
        state_->state != StreamingClientState::kConnected) {
      commit_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        commit_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else if (SessionHasStreamIdLocked(it->second, stream_id)) {
        commit_err = common::errors::service::kInvalidStreamID.ToResult();
      } else {
        it->second.param.event_streams.push_back(std::move(stream));
        it->second.stream_channels[stream_id] = bound_ch;
      }
    }
  }
  if (!commit_err.ok()) {
    (void)mux->ReleaseChannel(bound_ch->LocalChannelId());
    if (cb) {
      cb(commit_err, nullptr);
    }
    return;
  }

  SendUpdateSessionAfterStreamMutation(sid, stream_id, std::move(bound_ch),
                                       /*rollback_on_failure=*/true, std::move(cb), timeout);
}

void StreamingClient::DestroyStream(std::string_view session_id, std::string_view stream_id,
                                    SessionRpcCallback cb, std::chrono::milliseconds timeout) {
  const std::string sid(session_id);
  const std::string stid(stream_id);
  std::shared_ptr<protocol::ChannelMultiplexer> mux;
  uint8_t ch_to_release = protocol::kInvalidChannelId;
  bool found = false;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->destroyed || state_->state != StreamingClientState::kConnected) {
      early_err = common::errors::client::kInvalidClientState.ToResult();
    } else {
      auto it = state_->sessions.find(sid);
      if (it == state_->sessions.end()) {
        early_err = common::errors::service::kMediaSessionNotExisted.ToResult();
      } else {
        const size_t removed =
            std::erase_if(it->second.param.video_streams,
                          [&stid](const auto& s) { return s.stream_id == stid; }) +
            std::erase_if(it->second.param.audio_streams,
                          [&stid](const auto& s) { return s.stream_id == stid; }) +
            std::erase_if(it->second.param.event_streams,
                          [&stid](const auto& s) { return s.stream_id == stid; });
        found = (removed > 0U);
        auto ch_it = it->second.stream_channels.find(stid);
        if (ch_it != it->second.stream_channels.end()) {
          if (ch_it->second) {
            ch_to_release = ch_it->second->LocalChannelId();
          }
          it->second.stream_channels.erase(ch_it);
          found = true;
        }
        mux = state_->mux;
      }
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(early_err, sid);
    }
    return;
  }

  if (!found) {
    if (cb) {
      cb(common::errors::service::kInvalidStreamID.ToResult(), sid);
    }
    return;
  }

  if (mux && protocol::IsDynamicChannelId(ch_to_release)) {
    (void)mux->ReleaseChannel(ch_to_release);
  }

  SendUpdateSessionAfterStreamMutation(
      sid, stid, nullptr, /*rollback_on_failure=*/false,
      [sid, cb = std::move(cb)](const common::Result& res,
                                std::shared_ptr<protocol::BoundMediaChannel>) {
        if (cb) {
          cb(res, sid);
        }
      },
      timeout);
}

std::optional<common::SessionParam> StreamingClient::GetSessionParam(
    std::string_view session_id) const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->sessions.find(std::string(session_id));
  if (it == state_->sessions.end()) {
    return std::nullopt;
  }
  return it->second.param;
}

// -----------------------------------------------------------------------------
// StreamingTcpClient
// -----------------------------------------------------------------------------

StreamingClientConfig StreamingTcpClient::NormalizeTcpConfig(StreamingClientConfig config) {
  config.mode = StreamingClientMode::kTcp;
  if (config.endpoint_host.empty()) {
    config.endpoint_host = std::string(protocol::ipc_constants::kLocalTcpHost);
  }
  if (config.endpoint_port == 0U) {
    config.endpoint_port = protocol::ipc_constants::kLocalTcpPort;
  }
  return config;
}

StreamingTcpClient::StreamingTcpClient(StreamingClientConfig config,
                                       StreamingClientCallbacks callbacks,
                                       std::shared_ptr<base::TaskQueue> task_queue)
    : StreamingClient(NormalizeTcpConfig(std::move(config)), std::move(callbacks),
                      std::move(task_queue)) {}

StreamingTcpClient::StreamingTcpClient(std::string host, uint16_t port,
                                       StreamingClientCallbacks callbacks,
                                       std::shared_ptr<base::TaskQueue> task_queue)
    : StreamingClient(
          [&]() {
            StreamingClientConfig cfg;
            cfg.mode = StreamingClientMode::kTcp;
            cfg.endpoint_host = std::move(host);
            cfg.endpoint_port = port;
            return NormalizeTcpConfig(std::move(cfg));
          }(),
          std::move(callbacks), std::move(task_queue)) {}

}  // namespace openpico::client
