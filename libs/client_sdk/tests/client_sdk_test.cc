#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/client/streaming_client.h"
#include "openpico/client_sdk/module_info.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/common.pb.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/common.pb.h"

namespace openpico::client {
namespace {

using namespace std::chrono_literals;

std::atomic<uint64_t> g_test_socket_seq{0};

std::string MakeTempSocketPath(std::string_view tag) {
  const uint64_t id = g_test_socket_seq.fetch_add(1U, std::memory_order_relaxed);
  return "/tmp/openpico_test_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" +
         std::to_string(id) + ".sock";
}

std::vector<std::byte> StringToBytes(const std::string& text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 2000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

// Loopback server fixture supporting both TransportServerLocalStream and TransportServerTcp3.
class MockIpcServer : public base::ITransportServerObserver,
                      public std::enable_shared_from_this<MockIpcServer> {
 public:
  explicit MockIpcServer(StreamingClientMode mode, std::string socket_path = {})
      : mode_(mode),
        socket_path_(std::move(socket_path)),
        task_queue_(std::make_shared<base::TaskQueue>("mock-ipc-srv")) {
    task_queue_->Start();
  }

  ~MockIpcServer() override {
    Stop();
    task_queue_->Stop();
    if (!socket_path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(socket_path_, ec);
    }
  }

  bool Start() {
    base::TransportServerConfig cfg{};
    cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    if (mode_ == StreamingClientMode::kLocalStream) {
      if (socket_path_.empty()) {
        socket_path_ = MakeTempSocketPath("ipc");
      }
      cfg.type = base::TransportType::kLocalStream;
      cfg.local_addr = base::NetworkEndpoint{.host = socket_path_, .port = 0U};
      server_ = std::make_shared<base::TransportServerLocalStream>(cfg, nullptr);
    } else {
      cfg.type = base::TransportType::kTcp;
      cfg.local_addr = base::NetworkEndpoint{.host = "127.0.0.1", .port = 0U};
      base::Tcp3TimingConfig timing{};
      timing.recovery_window_ms = 0U;
      server_ = std::make_shared<base::TransportServerTcp3>(cfg, nullptr, timing);
    }
    return server_->Start(weak_from_this());
  }

  void Stop() {
    if (server_) {
      server_->Stop();
    }
    CloseAllSessions();
  }

  void CloseAllSessions() {
    std::vector<std::shared_ptr<SessionState>> sessions;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sessions = std::move(sessions_);
      sessions_.clear();
    }
    for (auto& s : sessions) {
      if (s->event_stream) {
        s->event_stream->Stop();
      }
      if (s->rpc) {
        s->rpc->Stop();
      }
      if (s->mux) {
        s->mux->DetachSession();
      }
      if (s->transport) {
        s->transport->Close();
      }
    }
  }

  [[nodiscard]] StreamingClientConfig ClientConfigForServer() const {
    StreamingClientConfig cfg;
    cfg.mode = mode_;
    if (mode_ == StreamingClientMode::kLocalStream) {
      cfg.endpoint_host = socket_path_;
    } else {
      const auto ep = server_->BoundEndpoint();
      cfg.endpoint_host = ep.host;
      cfg.endpoint_port = ep.port;
    }
    return cfg;
  }

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto s = std::make_shared<SessionState>();
    s->transport = session;
    s->mux = std::make_shared<protocol::ChannelMultiplexer>();
    s->rpc = std::make_shared<protocol::RpcEndpoint>(
        task_queue_->Executor(), [mux = s->mux](std::vector<std::byte> bytes) {
          return mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
        });

    std::weak_ptr<protocol::RpcEndpoint> weak_rpc = s->rpc;
    s->mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
      if (auto r = weak_rpc.lock()) {
        r->OnReceiveChannelPayload(ch, payload);
      }
    });

    std::weak_ptr<MockIpcServer> weak_self = weak_from_this();
    std::weak_ptr<SessionState> weak_sess = s;

    // 0x3E9 ConnectToService
    s->rpc->RegisterRequestHandler(
        protocol::streaming_client_cmd::kConnectToService,
        [weak_self](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
          auto self = weak_self.lock();
          if (!self) return;
          ps_rpc::ConnectToServiceReq req;
          ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
          bool drop = false;
          common::Result forced_result = common::Result::Ok();
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->connect_reqs.push_back(req);
            drop = self->drop_connect_requests;
            forced_result = self->forced_connect_result;
          }
          if (drop) {
            return;
          }
          ps_rpc::ConnectToServiceResp resp;
          common::cvt::ToProto(forced_result, resp.mutable_result());
          resp.set_client_id(req.client_id());
          resp.set_service_id("xre_mock01");
          resp.set_service_version(std::string(protocol::ipc_constants::kServiceVersion));
          std::string out;
          ASSERT_TRUE(resp.SerializeToString(&out));
          reply(0, StringToBytes(out));
        });

    // 0x3EA DisconnectFromService
    s->rpc->RegisterRequestHandler(
        protocol::streaming_client_cmd::kDisconnectFromService,
        [weak_self](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
          auto self = weak_self.lock();
          if (!self) return;
          ps_rpc::DisconnectFromServiceReq req;
          ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
          bool drop = false;
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->disconnect_reqs.push_back(req);
            drop = self->drop_disconnect_requests;
          }
          if (drop) {
            return;
          }
          ps_rpc::DisconnectFromServiceResp resp;
          common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
          resp.set_client_id(req.client_id());
          std::string out;
          ASSERT_TRUE(resp.SerializeToString(&out));
          reply(0, StringToBytes(out));
        });

    // 0x7D3 ProcessNotifyEvent (C->S)
    s->rpc->RegisterNotifyHandler(
        protocol::streaming_client_cmd::kProcessNotifyEvent,
        [weak_self](uint16_t /*cmd*/, std::span<const std::byte> body) {
          auto self = weak_self.lock();
          if (!self) return;
          ps_rpc::EventMessage ev;
          if (!ev.ParseFromArray(body.data(), static_cast<int>(body.size()))) return;
          std::lock_guard<std::mutex> lock(self->mutex_);
          self->received_notifies.push_back(std::move(ev));
        });

    // 0x7D1: Handles either EventMessage (ProcessClientRequest) or CreateSessionReq depending on
    // test mode flag `session_mode`.
    s->rpc->RegisterRequestHandler(
        protocol::streaming_client_cmd::kProcessClientRequestToServer,
        [weak_self](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
          auto self = weak_self.lock();
          if (!self) return;
          bool is_session_mode = false;
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            is_session_mode = self->session_rpc_mode;
          }
          if (is_session_mode) {
            ps_rpc::CreateSessionReq req;
            ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
            {
              std::lock_guard<std::mutex> lock(self->mutex_);
              self->create_session_reqs.push_back(req);
            }
            ps_rpc::CreateSessionResp resp;
            common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
            resp.set_session_id(req.session_param().session_id());
            std::string out;
            ASSERT_TRUE(resp.SerializeToString(&out));
            reply(0, StringToBytes(out));
            return;
          }
          ps_rpc::EventMessage req;
          ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->received_client_requests.push_back(req);
          }
          ps_rpc::EventMessage resp;
          resp.set_event_id(req.event_id());
          resp.set_event_type(req.event_type());
          resp.set_contents("echo:" + req.contents());
          std::string out;
          ASSERT_TRUE(resp.SerializeToString(&out));
          reply(0, StringToBytes(out));
        });

    // 0x7D2 UpdateSessionState
    s->rpc->RegisterRequestHandler(
        protocol::streaming_server_cmd::kCompatibleUpdateSessionState,
        [weak_self](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
          auto self = weak_self.lock();
          if (!self) return;
          ps_rpc::UpdateSessionStateReq req;
          ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
          common::Result forced_res = common::Result::Ok();
          bool hold_reply = false;
          {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->update_session_reqs.push_back(req);
            forced_res = self->forced_update_session_result;
            hold_reply = self->hold_next_update_session_reply;
            if (hold_reply) {
              self->hold_next_update_session_reply = false;
            }
          }
          ps_rpc::UpdateSessionStateResp resp;
          common::cvt::ToProto(forced_res, resp.mutable_result());
          resp.set_session_id(req.session_param().session_id());
          std::string out;
          ASSERT_TRUE(resp.SerializeToString(&out));
          auto bytes = StringToBytes(out);
          if (hold_reply) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->held_update_session_reply = [reply = std::move(reply),
                                               bytes = std::move(bytes)]() { reply(0, bytes); };
            return;
          }
          reply(0, std::move(bytes));
        });

    // 0x0C9 ProcessServiceRequest (AllocateSwitchChannelEvent / ReleaseSwitchChannelEvent)
    s->rpc->RegisterRequestHandler(
        protocol::streaming_server_cmd::kProcessServiceRequest,
        [weak_self, weak_sess](uint32_t /*cmd*/, std::span<const std::byte> body,
                               protocol::RpcReplyFn reply) {
          auto self = weak_self.lock();
          auto sess = weak_sess.lock();
          if (!self || !sess) return;
          ps_rpc::EventMessage req_ev;
          ASSERT_TRUE(req_ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
          if (req_ev.event_type() == protocol::switch_types::kEventAllocateSwitchChannel) {
            auto alloc = protocol::ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req_ev);
            ASSERT_TRUE(alloc.has_value());
            {
              std::lock_guard<std::mutex> lock(self->mutex_);
              self->client_switch_channel = static_cast<uint8_t>(alloc->channel_id());
              self->allocated_switch_types.push_back(alloc->switch_type());
            }
            ps_rpc::Result ok;
            common::cvt::ToProto(common::Result::Ok(), &ok);
            auto resp_ev = protocol::MakeEventMessage(ok);
            ASSERT_TRUE(resp_ev.has_value());
            std::string out;
            ASSERT_TRUE(resp_ev->SerializeToString(&out));
            reply(0, StringToBytes(out));

            // Allocate server-side switch channel back to client for bidirectional test.
            if (self->auto_allocate_server_switch_channel) {
              self->AllocateServerSwitchChannel(sess, alloc->switch_type());
            }
            return;
          }
          if (req_ev.event_type() == protocol::switch_types::kEventReleaseSwitchChannel) {
            auto rel = protocol::ParseEventMessage<ps_rpc::ReleaseSwitchChannelEvent>(req_ev);
            ASSERT_TRUE(rel.has_value());
            {
              std::lock_guard<std::mutex> lock(self->mutex_);
              self->released_switch_types.push_back(rel->switch_type());
            }
            ps_rpc::Result ok;
            common::cvt::ToProto(common::Result::Ok(), &ok);
            auto resp_ev = protocol::MakeEventMessage(ok);
            ASSERT_TRUE(resp_ev.has_value());
            std::string out;
            ASSERT_TRUE(resp_ev->SerializeToString(&out));
            reply(0, StringToBytes(out));
          }
        });

    s->mux->AttachSession(session, common::ConnectionType::kTcp);
    s->rpc->Start();
    ASSERT_TRUE(session->Start());

    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.push_back(std::move(s));
  }

  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  struct SessionState {
    std::shared_ptr<base::ITransportSession> transport;
    std::shared_ptr<protocol::ChannelMultiplexer> mux;
    std::shared_ptr<protocol::RpcEndpoint> rpc;
    std::shared_ptr<protocol::EventStream> event_stream;
    uint8_t server_switch_channel = protocol::kInvalidChannelId;
  };

  std::shared_ptr<SessionState> LatestSession() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.empty() ? nullptr : sessions_.back();
  }

  void AllocateServerSwitchChannel(const std::shared_ptr<SessionState>& sess,
                                   const std::string& switch_type) {
    std::weak_ptr<MockIpcServer> weak_self = weak_from_this();
    auto ch = sess->mux->AllocateChannel([weak_self](uint8_t ch_id,
                                                     std::vector<std::byte> payload) {
      auto self = weak_self.lock();
      if (!self) return;
      ps_rpc::EventMessage ev;
      const bool parsed_bare = ev.ParseFromArray(payload.data(), static_cast<int>(payload.size()));
      std::lock_guard<std::mutex> lock(self->mutex_);
      self->received_switch_raw_frames.push_back(std::move(payload));
      self->received_switch_channels.push_back(ch_id);
      if (parsed_bare) {
        self->received_switch_events.push_back(std::move(ev));
      }
    });
    ASSERT_TRUE(ch.has_value());
    sess->server_switch_channel = *ch;

    ps_rpc::AllocateSwitchChannelEvent req;
    req.set_switch_type(switch_type);
    req.set_channel_id(static_cast<int32_t>(*ch));
    auto ev = protocol::MakeEventMessage(req);
    ASSERT_TRUE(ev.has_value());
    sess->rpc->SendRequest(protocol::streaming_server_cmd::kProcessServiceRequest, *ev, 500ms,
                           [](protocol::RpcError, std::span<const std::byte>) {});
  }

  bool SendServerNotifyEvent(const ps_rpc::EventMessage& event) {
    auto sess = LatestSession();
    if (!sess || !sess->rpc) return false;
    return sess->rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, event) ==
           protocol::RpcError::kOk;
  }

  bool SendServerNotifyProto(const google::protobuf::Message& msg) {
    auto ev = protocol::MakeEventMessage(msg);
    if (!ev) return false;
    return SendServerNotifyEvent(*ev);
  }

  bool SendServerBareSwitchProto(const google::protobuf::Message& msg) {
    auto sess = LatestSession();
    uint8_t ch = protocol::kInvalidChannelId;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ch = client_switch_channel;
    }
    if (!sess || !sess->mux || !protocol::IsDynamicChannelId(ch)) return false;
    auto ev = protocol::MakeEventMessage(msg);
    if (!ev) return false;
    std::string serialized;
    if (!ev->SerializeToString(&serialized)) return false;
    return sess->mux->SendOnChannel(ch, StringToBytes(serialized));
  }

  void SendServerKickDisconnectClient(
      std::function<void(protocol::RpcError, ps_rpc::DisconnectClientResp)> cb) {
    auto sess = LatestSession();
    ASSERT_NE(sess, nullptr);
    ps_rpc::DisconnectClientReq req;
    req.set_reason("replaced_by_new_client");
    req.set_service_id("xre_mock01");
    sess->rpc->SendTypedRequest<ps_rpc::DisconnectClientResp>(
        protocol::streaming_client_cmd::kDisconnectClient, req, 500ms, std::move(cb));
  }

  uint8_t OpenServerEventStream(uint8_t client_event_ch) {
    auto sess = LatestSession();
    EXPECT_NE(sess, nullptr);
    auto ch = sess->mux->OpenMediaChannel(client_event_ch);
    EXPECT_TRUE(ch.has_value());
    // Also spy raw wire bytes on a separate observer or via EventStream callback.
    sess->event_stream =
        std::make_shared<protocol::EventStream>(task_queue_, *ch, "srv_es_01");
    std::weak_ptr<MockIpcServer> weak_self = weak_from_this();
    sess->event_stream->SetNotifyEventCallback([weak_self](const ps_rpc::EventMessage& ev) {
      if (auto self = weak_self.lock()) {
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->received_event_stream_events.push_back(ev);
      }
    });
    EXPECT_TRUE(sess->event_stream->Start().ok());
    return (*ch)->LocalChannelId();
  }

  uint8_t OpenRawWireSpyChannel() {
    auto sess = LatestSession();
    EXPECT_NE(sess, nullptr);
    std::weak_ptr<MockIpcServer> weak_self = weak_from_this();
    auto ch = sess->mux->AllocateChannel([weak_self](uint8_t, std::vector<std::byte> payload) {
      if (auto self = weak_self.lock()) {
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->raw_spy_frames.push_back(std::move(payload));
      }
    });
    EXPECT_TRUE(ch.has_value());
    return *ch;
  }

  mutable std::mutex mutex_;
  bool drop_connect_requests = false;
  bool drop_disconnect_requests = false;
  bool hold_next_update_session_reply = false;
  std::function<void()> held_update_session_reply;
  common::Result forced_connect_result = common::Result::Ok();
  common::Result forced_update_session_result = common::Result::Ok();
  bool session_rpc_mode = false;
  bool auto_allocate_server_switch_channel = true;

  std::vector<ps_rpc::ConnectToServiceReq> connect_reqs;
  std::vector<ps_rpc::DisconnectFromServiceReq> disconnect_reqs;
  std::vector<ps_rpc::EventMessage> received_notifies;
  std::vector<ps_rpc::EventMessage> received_client_requests;
  std::vector<ps_rpc::CreateSessionReq> create_session_reqs;
  std::vector<ps_rpc::UpdateSessionStateReq> update_session_reqs;
  std::vector<std::string> allocated_switch_types;
  std::vector<std::string> released_switch_types;
  std::vector<std::vector<std::byte>> received_switch_raw_frames;
  std::vector<uint8_t> received_switch_channels;
  std::vector<ps_rpc::EventMessage> received_switch_events;
  std::vector<ps_rpc::EventMessage> received_event_stream_events;
  std::vector<std::vector<std::byte>> raw_spy_frames;
  uint8_t client_switch_channel = protocol::kInvalidChannelId;

 private:
  StreamingClientMode mode_;
  std::string socket_path_;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::ITransportServer> server_;
  std::vector<std::shared_ptr<SessionState>> sessions_;
};

TEST(ClientSdkTest, ModuleNamePreserved) {
  EXPECT_EQ(openpico::client_sdk::ModuleName(), "openpico_client_sdk");
}

TEST(ClientSdkTest, LocalStreamHandshakeAndAllSixRoles) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  const protocol::ClientRole roles[] = {
      protocol::ClientRole::kPicoConnectExternal,
      protocol::ClientRole::kSteamVrDriver,
      protocol::ClientRole::kOpenXrRuntimeApp,
      protocol::ClientRole::kStreamingControl,
      protocol::ClientRole::kStreamingSceneRender,
      protocol::ClientRole::kOpenXrRuntimeEngine,
  };

  for (const auto role : roles) {
    StreamingClientConfig cfg = server->ClientConfigForServer();
    cfg.client_description = std::string(protocol::ToString(role));
    StreamingClient client(cfg);

    const std::string cid = client.GetClientId();
    EXPECT_EQ(cid.size(), 8U);
    for (char c : cid) {
      EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'));
    }

    ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());
    EXPECT_EQ(client.State(), StreamingClientState::kConnected);
    EXPECT_EQ(client.GetServiceId(), "xre_mock01");
    EXPECT_EQ(client.GetServiceVersion(), "2.5.6.7");

    // Duplicate connect while already connected must return kInvalidClientState (0x20:3).
    EXPECT_EQ(client.ConnectToService(), common::errors::client::kInvalidClientState);

    ASSERT_TRUE(client.DisconnectFromService(42).ok());
    EXPECT_EQ(client.State(), StreamingClientState::kIdle);
  }

  std::lock_guard<std::mutex> lock(server->mutex_);
  ASSERT_EQ(server->connect_reqs.size(), 6U);
  ASSERT_EQ(server->disconnect_reqs.size(), 6U);
  for (size_t i = 0; i < 6U; ++i) {
    EXPECT_EQ(server->connect_reqs[i].client_id().size(), 8U);
    EXPECT_EQ(server->connect_reqs[i].client_version(), "2.5.6.7");
    EXPECT_EQ(server->connect_reqs[i].client_description(), protocol::ToString(roles[i]));
    EXPECT_EQ(server->disconnect_reqs[i].reason_code(), 42);
  }
}

TEST(ClientSdkTest, LocalStreamEofFiresNetworkDisconnectAndReconnects) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::atomic<int> disconnect_count{0};
  std::atomic<uint32_t> disconnect_code{0};
  StreamingClientCallbacks cbs;
  cbs.on_disconnect = [&](const common::Result& reason) {
    disconnect_code.store(reason.code(), std::memory_order_release);
    disconnect_count.fetch_add(1, std::memory_order_acq_rel);
  };

  StreamingClient client(server->ClientConfigForServer(), std::move(cbs));
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());
  EXPECT_TRUE(client.IsConnected());

  // Force abrupt server EOF without DisconnectClient RPC.
  server->CloseAllSessions();
  ASSERT_TRUE(WaitUntil([&]() { return disconnect_count.load() == 1; }));
  EXPECT_EQ(disconnect_code.load(), common::errors::client::kNetworkDisconnect.Packed());
  EXPECT_EQ(client.State(), StreamingClientState::kIdle);

  // Clean reconnect on the exact same StreamingClient instance.
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());
  EXPECT_TRUE(client.IsConnected());
  ASSERT_TRUE(client.DisconnectFromService().ok());
  // Voluntary local disconnect must NOT fire spurious kNetworkDisconnect.
  std::this_thread::sleep_for(40ms);
  EXPECT_EQ(disconnect_count.load(), 1);
}

TEST(ClientSdkTest, TcpClientHandshakeEofAndReconnect) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kTcp);
  ASSERT_TRUE(server->Start());

  std::atomic<int> disconnect_count{0};
  std::atomic<uint32_t> disconnect_code{0};
  StreamingClientCallbacks cbs;
  cbs.on_disconnect = [&](const common::Result& reason) {
    disconnect_code.store(reason.code(), std::memory_order_release);
    disconnect_count.fetch_add(1, std::memory_order_acq_rel);
  };

  const auto cfg = server->ClientConfigForServer();
  StreamingTcpClient client(cfg.endpoint_host, cfg.endpoint_port, std::move(cbs));
  EXPECT_EQ(client.Mode(), StreamingClientMode::kTcp);
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());
  EXPECT_EQ(client.GetServiceVersion(), "2.5.6.7");

  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    ASSERT_EQ(server->connect_reqs.size(), 1U);
    EXPECT_EQ(server->connect_reqs[0].client_id(), client.GetClientId());
    EXPECT_EQ(server->connect_reqs[0].client_version(), "2.5.6.7");
  }

  // Server closes TCP session -> immediate kNetworkDisconnect (0x20:7), no 5s stall.
  server->CloseAllSessions();
  ASSERT_TRUE(WaitUntil([&]() { return disconnect_count.load() == 1; }, 1000ms));
  EXPECT_EQ(disconnect_code.load(), common::errors::client::kNetworkDisconnect.Packed());
  EXPECT_EQ(client.State(), StreamingClientState::kIdle);

  // Reconnect cleanly on same StreamingTcpClient instance.
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());
  EXPECT_TRUE(client.IsConnected());
  ASSERT_TRUE(client.DisconnectFromService().ok());
}

TEST(ClientSdkTest, ServerInitiatedDisconnectClientKick) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::atomic<int> disconnect_count{0};
  std::atomic<uint32_t> disconnect_code{999U};
  StreamingClientCallbacks cbs;
  cbs.on_disconnect = [&](const common::Result& reason) {
    disconnect_code.store(reason.code(), std::memory_order_release);
    disconnect_count.fetch_add(1, std::memory_order_acq_rel);
  };

  StreamingClient client(server->ClientConfigForServer(), std::move(cbs));
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  std::promise<std::pair<protocol::RpcError, ps_rpc::DisconnectClientResp>> kick_prom;
  auto kick_fut = kick_prom.get_future();
  server->SendServerKickDisconnectClient(
      [&kick_prom](protocol::RpcError err, ps_rpc::DisconnectClientResp resp) {
        kick_prom.set_value({err, std::move(resp)});
      });

  ASSERT_EQ(kick_fut.wait_for(1500ms), std::future_status::ready);
  auto [err, resp] = kick_fut.get();
  EXPECT_EQ(err, protocol::RpcError::kOk);
  EXPECT_EQ(resp.client_id(), client.GetClientId());
  EXPECT_EQ(resp.service_id(), "xre_mock01");

  ASSERT_TRUE(WaitUntil([&]() { return disconnect_count.load() == 1; }));
  EXPECT_EQ(disconnect_code.load(), 0U);
  EXPECT_EQ(client.State(), StreamingClientState::kIdle);
}

TEST(ClientSdkTest, ConnectErrorTimeoutAndServerReject) {
  // 1. Missing socket -> kNetworkError (0x20:5)
  {
    StreamingClientConfig cfg;
    cfg.mode = StreamingClientMode::kLocalStream;
    cfg.endpoint_host = MakeTempSocketPath("nonexistent");
    StreamingClient client(cfg);
    const auto res = client.ConnectToServiceSync(1000ms);
    EXPECT_EQ(res, common::errors::client::kNetworkError);
    EXPECT_EQ(client.State(), StreamingClientState::kIdle);
  }

  // 2. Server drops 0x3E9 -> RPC timeout -> kRpcError (0x20:6)
  {
    auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
    server->drop_connect_requests = true;
    ASSERT_TRUE(server->Start());

    StreamingClientConfig cfg = server->ClientConfigForServer();
    cfg.connect_timeout = 120ms;
    StreamingClient client(cfg);
    const auto res = client.ConnectToServiceSync(1000ms);
    EXPECT_EQ(res, common::errors::client::kRpcError);
    EXPECT_EQ(client.State(), StreamingClientState::kIdle);
  }

  // 3. Server rejects ConnectToServiceResp -> propagates server error
  {
    auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
    server->forced_connect_result = common::errors::service::kClientExisted.ToResult();
    ASSERT_TRUE(server->Start());

    StreamingClient client(server->ClientConfigForServer());
    const auto res = client.ConnectToServiceSync(1000ms);
    EXPECT_EQ(res, common::errors::service::kClientExisted);
    EXPECT_EQ(client.State(), StreamingClientState::kIdle);
  }
}

TEST(ClientSdkTest, BidirectionalNotifyAndClientRequestRpc) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::mutex rec_mtx;
  std::vector<ps_rpc::EventMessage> client_notifies;

  StreamingClientCallbacks cbs;
  cbs.on_receive_notify_event = [&](const ps_rpc::EventMessage& ev) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    client_notifies.push_back(ev);
  };
  cbs.on_receive_client_request = [&](const ps_rpc::EventMessage& req,
                                      StreamingClientCallbacks::ClientRequestReplyFn reply) {
    ps_rpc::EventMessage resp;
    resp.set_event_type(req.event_type());
    resp.set_contents("client_ack:" + req.contents());
    reply(0, resp);
  };

  StreamingClient client(server->ClientConfigForServer(), std::move(cbs));
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  // C->S Notify (0x7D3)
  ps_rpc::pico_connect::ManualDetectInfoEvent info;
  info.set_host("192.168.1.50");
  info.set_port(54321U);
  ASSERT_TRUE(client.SendNotifyProto(info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->received_notifies.size() == 1U;
  }));
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    EXPECT_EQ(server->received_notifies[0].event_type(), "ManualDetectInfoEvent");
  }

  // S->C Notify (0x7D3)
  ASSERT_TRUE(server->SendServerNotifyProto(info));
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(rec_mtx);
    return client_notifies.size() == 1U;
  }));

  // C->S Sync Request (0x7D1)
  ps_rpc::EventMessage creq;
  creq.set_event_type("PICOConnectRequest");
  creq.set_contents("ping");
  std::promise<std::pair<protocol::RpcError, ps_rpc::EventMessage>> req_prom;
  auto req_fut = req_prom.get_future();
  EXPECT_GT(client.SendClientRequest(creq, 500ms,
                                     [&req_prom](protocol::RpcError err,
                                                 const ps_rpc::EventMessage& resp) {
                                       req_prom.set_value({err, resp});
                                     }),
            0U);
  ASSERT_EQ(req_fut.wait_for(1000ms), std::future_status::ready);
  auto [err1, resp1] = req_fut.get();
  EXPECT_EQ(err1, protocol::RpcError::kOk);
  EXPECT_EQ(resp1.contents(), "echo:ping");

  // S->C Sync Request (0xBBA)
  auto sess = server->LatestSession();
  ASSERT_NE(sess, nullptr);
  ps_rpc::EventMessage sreq;
  sreq.set_event_type("QueryClientStatus");
  sreq.set_contents("check");
  std::promise<std::pair<protocol::RpcError, ps_rpc::EventMessage>> sreq_prom;
  auto sreq_fut = sreq_prom.get_future();
  sess->rpc->SendTypedRequest<ps_rpc::EventMessage>(
      protocol::streaming_client_cmd::kProcessClientRequestToClient, sreq, 500ms,
      [&sreq_prom](protocol::RpcError err, ps_rpc::EventMessage resp) {
        sreq_prom.set_value({err, std::move(resp)});
      });
  ASSERT_EQ(sreq_fut.wait_for(1000ms), std::future_status::ready);
  auto [err2, resp2] = sreq_fut.get();
  EXPECT_EQ(err2, protocol::RpcError::kOk);
  EXPECT_EQ(resp2.contents(), "client_ack:check");
}

TEST(ClientSdkTest, SwitchChannelAllocationAndBareEventMessageRoundTrip) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::atomic<bool> prepared{false};
  std::mutex sw_mtx;
  std::vector<ps_rpc::EventMessage> client_sw_events;

  StreamingClientCallbacks cbs;
  cbs.on_switch_channel_prepared = [&](const SwitchChannelInfo& info) {
    EXPECT_EQ(info.switch_type, "PICOConnect");
    EXPECT_TRUE(info.IsPrepared());
    prepared.store(true, std::memory_order_release);
  };

  StreamingClient client(server->ClientConfigForServer(), std::move(cbs));
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  std::promise<std::pair<common::Result, uint8_t>> alloc_prom;
  auto alloc_fut = alloc_prom.get_future();
  client.RegisterSwitchChannel(
      protocol::switch_types::kPicoConnect,
      [&](std::string_view sw_type, const ps_rpc::EventMessage& ev) {
        EXPECT_EQ(sw_type, "PICOConnect");
        std::lock_guard<std::mutex> lock(sw_mtx);
        client_sw_events.push_back(ev);
      },
      [&alloc_prom](const common::Result& res, uint8_t ch) { alloc_prom.set_value({res, ch}); });

  ASSERT_EQ(alloc_fut.wait_for(1000ms), std::future_status::ready);
  auto [alloc_res, local_ch] = alloc_fut.get();
  ASSERT_TRUE(alloc_res.ok());
  EXPECT_TRUE(protocol::IsDynamicChannelId(local_ch));
  ASSERT_TRUE(WaitUntil([&]() { return prepared.load(std::memory_order_acquire); }));

  // Client -> Server bare Switch EventMessage (ZERO ps_rpc::Rpc header bytes!).
  ps_rpc::pico_connect::ChangeConfigEvent cfg_ev;
  cfg_ev.set_contents(R"({"fps":90})");
  ASSERT_TRUE(client.SendSwitchProto(protocol::switch_types::kPicoConnect, cfg_ev).ok());

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->received_switch_events.size() == 1U;
  }));
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    ASSERT_EQ(server->received_switch_raw_frames.size(), 1U);
    // Verify wire bytes match raw serialized EventMessage directly (no 0x20/0x30 RPC prefix).
    auto expected_ev = protocol::MakeEventMessage(cfg_ev);
    ASSERT_TRUE(expected_ev.has_value());
    std::string expected_bytes;
    ASSERT_TRUE(expected_ev->SerializeToString(&expected_bytes));
    EXPECT_EQ(server->received_switch_raw_frames[0].size(), expected_bytes.size());
    EXPECT_EQ(std::memcmp(server->received_switch_raw_frames[0].data(), expected_bytes.data(),
                          expected_bytes.size()),
              0);
    EXPECT_EQ(server->received_switch_events[0].event_type(), "ChangeConfigEvent");
  }

  // Server -> Client bare Switch EventMessage.
  ps_rpc::pico_connect::ManualDetectInfoEvent detect;
  detect.set_host("10.0.0.2");
  detect.set_port(12345U);
  ASSERT_TRUE(server->SendServerBareSwitchProto(detect));
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(sw_mtx);
    return client_sw_events.size() == 1U;
  }));
  {
    std::lock_guard<std::mutex> lock(sw_mtx);
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ManualDetectInfoEvent>(
            client_sw_events[0]);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->host(), "10.0.0.2");
    EXPECT_EQ(parsed->port(), 12345U);
  }

  // Unregister sends ReleaseSwitchChannelEvent (0xC9).
  ASSERT_TRUE(client.UnregisterSwitchChannel(protocol::switch_types::kPicoConnect).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->released_switch_types.size() == 1U;
  }));
  EXPECT_EQ(server->released_switch_types[0], "PICOConnect");
}

TEST(ClientSdkTest, EventStreamClientBindingAnd0x20C9RoundTrip) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  StreamingClient client(server->ClientConfigForServer());
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  // 1. Verify raw wire prefix on EventStream is exact 0x20 0xC9 (Notify cmd_id = 201).
  const uint8_t spy_ch = server->OpenRawWireSpyChannel();
  auto es_spy = client.BindEventStream("es_wire", spy_ch);
  ASSERT_TRUE(es_spy.has_value());

  ps_rpc::ControllerVibrationEvent vib;
  vib.set_side_type(ps_rpc::kSideLeft);
  vib.set_amplitude(0.75F);
  vib.set_duration(0.2F);
  vib.set_frequency(160.0F);
  ASSERT_TRUE((*es_spy)->SendNotifyProto(vib).ok());

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->raw_spy_frames.size() == 1U;
  }));
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    const auto& frame = server->raw_spy_frames[0];
    ASSERT_GT(frame.size(), 2U);
    EXPECT_EQ(static_cast<uint8_t>(frame[0]), 0x20U);
    EXPECT_EQ(static_cast<uint8_t>(frame[1]), 0xC9U);
  }
  ASSERT_TRUE(client.UnbindEventStream("es_wire").ok());

  // 2. Full bidirectional EventStream round-trip.
  auto es_res = client.BindEventStream("es_main");
  ASSERT_TRUE(es_res.has_value());
  auto es = *es_res;
  std::mutex ev_mtx;
  std::vector<ps_rpc::EventMessage> client_es_events;
  es->SetNotifyEventCallback([&](const ps_rpc::EventMessage& ev) {
    std::lock_guard<std::mutex> lock(ev_mtx);
    client_es_events.push_back(ev);
  });

  const uint8_t srv_ch = server->OpenServerEventStream(es->LocalChannelId());
  ASSERT_TRUE(client.UpdateEventStreamRemoteChannel("es_main", srv_ch).ok());

  ASSERT_TRUE(es->SendNotifyProto(vib).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->received_event_stream_events.size() == 1U;
  }));
  EXPECT_EQ(server->received_event_stream_events[0].event_type(), "ControllerVibrationEvent");

  ps_rpc::IpdChangedEvent ipd;
  ipd.set_ipd(0.064F);
  ASSERT_TRUE(server->LatestSession()->event_stream->SendNotifyProto(ipd).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(ev_mtx);
    return client_es_events.size() == 1U;
  }));
  EXPECT_EQ(client_es_events[0].event_type(), "IpdChangedEvent");
  ASSERT_TRUE(client.UnbindEventStream("es_main").ok());
}

TEST(ClientSdkTest, SessionMediaControlRpcsAndRollback) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  server->session_rpc_mode = true;
  ASSERT_TRUE(server->Start());

  StreamingClient client(server->ClientConfigForServer());
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  // StartSession (0x7D1 CreateSessionReq)
  common::SessionParam sp;
  sp.session_id = "sess_001";
  sp.description = "desktop_streaming";
  sp.connection_type = common::ConnectionType::kTcp;
  std::promise<std::pair<common::Result, std::string>> start_prom;
  client.StartSession(sp, [&](const common::Result& res, std::string_view sid) {
    start_prom.set_value({res, std::string(sid)});
  });
  auto [start_res, sid] = start_prom.get_future().get();
  ASSERT_TRUE(start_res.ok());
  EXPECT_EQ(sid, "sess_001");

  // CreateStream (VideoStream) -> allocates dynamic channel & sends UpdateSessionStateReq (0x7D2)
  common::VideoStream vs;
  vs.stream_id = "vid_0";
  vs.video_codec_config.codec_type = common::VideoCodecType::kH265;
  vs.video_codec_config.width = 1920;
  vs.video_codec_config.height = 1080;
  vs.video_codec_config.fps = 90;
  vs.connection_config.connection_type = common::ConnectionType::kTcp;
  vs.connection_config.direction = common::Direction::kSend;

  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> vs_prom;
  client.CreateStream("sess_001", vs,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        vs_prom.set_value({res, std::move(ch)});
                      });
  auto [vs_res, vid_ch] = vs_prom.get_future().get();
  ASSERT_TRUE(vs_res.ok());
  ASSERT_NE(vid_ch, nullptr);
  EXPECT_TRUE(protocol::IsDynamicChannelId(vid_ch->LocalChannelId()));

  // CreateStream (AudioStream)
  common::AudioStream as;
  as.stream_id = "aud_0";
  as.audio_codec_config.codec_type = common::AudioCodecType::kPcm;
  as.audio_codec_config.sample_rate = 48000U;
  as.audio_codec_config.channels = 2U;
  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> as_prom;
  client.CreateStream("sess_001", as,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        as_prom.set_value({res, std::move(ch)});
                      });
  auto [as_res, aud_ch] = as_prom.get_future().get();
  ASSERT_TRUE(as_res.ok());
  ASSERT_NE(aud_ch, nullptr);
  EXPECT_NE(aud_ch->LocalChannelId(), vid_ch->LocalChannelId());

  auto cur_param = client.GetSessionParam("sess_001");
  ASSERT_TRUE(cur_param.has_value());
  EXPECT_EQ(cur_param->video_streams.size(), 1U);
  EXPECT_EQ(cur_param->audio_streams.size(), 1U);

  // Forced failure on CreateStream rolls back cleanly.
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    server->forced_update_session_result = common::errors::service::kInvalidStreamID.ToResult();
  }
  common::EventStreamConfig es_cfg;
  es_cfg.stream_id = "ev_fail";
  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> es_prom;
  client.CreateStream("sess_001", es_cfg,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        es_prom.set_value({res, std::move(ch)});
                      });
  auto [es_res, es_ch] = es_prom.get_future().get();
  EXPECT_EQ(es_res, common::errors::service::kInvalidStreamID);
  EXPECT_EQ(es_ch, nullptr);
  EXPECT_TRUE(client.GetSessionParam("sess_001")->event_streams.empty());

  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    server->forced_update_session_result = common::Result::Ok();
  }

  // DestroyStream
  std::promise<common::Result> destroy_prom;
  client.DestroyStream("sess_001", "vid_0", [&](const common::Result& res, std::string_view) {
    destroy_prom.set_value(res);
  });
  ASSERT_TRUE(destroy_prom.get_future().get().ok());
  EXPECT_TRUE(client.GetSessionParam("sess_001")->video_streams.empty());

  // UpdateSession (+1 shifted SessionStateType::kTrying -> ps_rpc::kSessionStateTrying (2))
  auto updated = *client.GetSessionParam("sess_001");
  updated.description = "reconfigured";
  std::promise<common::Result> upd_prom;
  client.UpdateSession(updated, common::SessionStateType::kTrying,
                       [&](const common::Result& res, std::string_view) {
                         upd_prom.set_value(res);
                       });
  ASSERT_TRUE(upd_prom.get_future().get().ok());

  // StopSession -> sends kSessionStateFinished (4)
  std::promise<common::Result> stop_prom;
  client.StopSession("sess_001", [&](const common::Result& res, std::string_view) {
    stop_prom.set_value(res);
  });
  ASSERT_TRUE(stop_prom.get_future().get().ok());
  EXPECT_FALSE(client.GetSessionParam("sess_001").has_value());

  std::lock_guard<std::mutex> lock(server->mutex_);
  ASSERT_EQ(server->create_session_reqs.size(), 1U);
  ASSERT_GE(server->update_session_reqs.size(), 5U);
  EXPECT_EQ(server->update_session_reqs[server->update_session_reqs.size() - 2].session_state(),
            ps_rpc::kSessionStateTrying);
  EXPECT_EQ(server->update_session_reqs.back().session_state(), ps_rpc::kSessionStateFinished);
}

TEST(ClientSdkTest, PicoConnectExternalJsonBridgeAndOutboundFastPaths) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::mutex rec_mtx;
  std::vector<std::pair<std::string, std::string>> json_events;
  std::vector<std::string> remote_cfg_paths;
  std::vector<StreamingClientState> service_states;

  PicoConnectExternalConfig cfg;
  cfg.client_config = server->ClientConfigForServer();
  PicoConnectExternalCallbacks cbs;
  cbs.on_service_state_changed = [&](StreamingClientState st, const common::Result&) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    service_states.push_back(st);
  };
  cbs.on_json_event = [&](std::string_view type, std::string_view json) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    json_events.emplace_back(type, json);
  };
  cbs.on_remote_config_changed = [&](std::string_view path) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    remote_cfg_paths.emplace_back(path);
  };

  PICOConnectExternal ext(std::move(cfg), std::move(cbs));
  ASSERT_TRUE(ext.ConnectToServiceSync(2000ms).ok());
  EXPECT_TRUE(ext.IsConnected());
  EXPECT_EQ(ext.GetClientId().size(), 8U);

  // Verify role on wire is exact "PICOConnectExternal".
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    ASSERT_EQ(server->connect_reqs.size(), 1U);
    EXPECT_EQ(server->connect_reqs[0].client_description(), "PICOConnectExternal");
  }

  // 1. SendJsonEvent special case: UnConnectJsonCommandEvent passes verbatim string into
  // command_msg without JSON-to-protobuf parsing.
  ASSERT_TRUE(ext.SendJsonEvent("UnConnectJsonCommandEvent", R"({"custom":"raw", "n":7})").ok());

  // 2. SendJsonEvent general case: ChangeConfigEvent parsed via JsonStringToMessage.
  ASSERT_TRUE(ext.SendJsonEvent("ChangeConfigEvent", R"({"contents":"{\"bitrate\":80}"})").ok());

  // 3. Invalid event types & malformed JSON errors.
  EXPECT_EQ(ext.SendJsonEvent("DoesNotExistEvent", "{}"),
            common::errors::pico_connect::kInvalidEventType);
  EXPECT_EQ(ext.SendJsonEvent("ps_rpc.pico_connect.ChangeConfigEvent", "{}"),
            common::errors::pico_connect::kInvalidEventType);
  EXPECT_EQ(ext.SendJsonEvent("ChangeConfigEvent", "{not-valid-json"),
            common::errors::pico_connect::kParseJsonToMessageFailed);

  // 4. Outbound binary fast paths: InputDeviceEvent, SubmitDesktopFrame (kVulkanMemoryFd=20002),
  // MouseCursorStyle, ClipboardUpdate, PCHRequest, PCHActive.
  common::InputDeviceEvent key_ev{};
  key_ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
  key_ev.keycode = 30;
  key_ev.SetDown(true);
  key_ev.rel_x = 1.5F;
  ASSERT_TRUE(ext.SendInputDeviceEvent(key_ev).ok());

  common::VideoFrameExtensionList extra_ext;
  auto ts_ext = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  ts_ext->capture_start_timestamp_ns = 987654321LL;
  extra_ext.Set(std::move(ts_ext));
  const common::GraphicsImage dmabuf_img{
      .type = common::GraphicsImageType::kVulkanMemoryFd,
      .handle = 42ULL,
  };
  ASSERT_TRUE(ext.SubmitDesktopFrame(123456, "disp_0", dmabuf_img, 7U, &extra_ext).ok());
  ASSERT_TRUE(ext.SendMouseCursorStyle(MouseCursorStyle::kHand).ok());
  const std::vector<uint8_t> clip_bytes = {0xDE, 0xAD, 0xBE, 0xEF};
  ASSERT_TRUE(ext.SendClipboardUpdate("text/plain", "hello", clip_bytes, 3).ok());
  ASSERT_TRUE(ext.SendPchRequest(99ULL, 0.25F, 0.75F, true).ok());
  ASSERT_TRUE(ext.SendPchActive(true, false).ok());

  // 5. High-level control helpers.
  ASSERT_TRUE(ext.SetConnectConfig(R"({"codec":"hevc"})").ok());
  common::DeviceInfo hmd{
      .device_id = "hmd_1",
      .device_name = "PICO 4 Ultra",
      .device_os_type = "Android",
      .device_version = "5.12.0",
  };
  common::DeviceInfo pc{
      .device_id = "pc_1",
      .device_name = "LinuxHost",
      .device_os_type = "Linux",
      .device_version = "20.6.7.8",
  };
  ASSERT_TRUE(
      ext.RespondWirelessConfirm(hmd, pc, common::ConnectionType::kTcp, true, R"({"ok":1})").ok());
  ASSERT_TRUE(ext.DisconnectPeerDevice(hmd, pc, common::ConnectionType::kTcp).ok());
  const std::vector<DesktopDisplayStreamParam> dparams = {{
      .display_id = "disp_0",
      .width = 2560.0F,
      .height = 1440.0F,
      .scale = 1.0,
      .frame_rate = 90,
      .bitrate_kbps = 60000,
  }};
  ASSERT_TRUE(ext.StartDesktopStreaming("req_start_1", dparams).ok());
  const std::vector<std::string> stop_ids = {"disp_0"};
  ASSERT_TRUE(ext.StopDesktopStreaming("req_stop_1", false, stop_ids).ok());
  ASSERT_TRUE(ext.ApplyRemoteConfig(RemoteConfigUpdate{
                                        .user_id = "u_1",
                                        .device_id = "d_1",
                                        .publish_version = "20.6.7.8",
                                        .trigger_refresh = true,
                                    })
                  .ok());

  // Expect 17 outbound events total (2 JSON + 6 fast paths + 5 controls + 4 remote config).
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->received_notifies.size() == 17U;
  }));

  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    // Verify UnConnectJsonCommandEvent raw passthrough.
    auto unconn = protocol::ParseEventMessage<ps_rpc::pico_connect::UnConnectJsonCommandEvent>(
        server->received_notifies[0]);
    ASSERT_TRUE(unconn.has_value());
    EXPECT_EQ(unconn->command_msg(), R"({"custom":"raw", "n":7})");

    // Verify SubmitVideoFramesEvent carries kVulkanMemoryFd = 20002 + DisplayInfo + TimeStatics.
    auto submit =
        protocol::ParseEventMessage<ps_rpc::SubmitVideoFramesEvent>(server->received_notifies[3]);
    ASSERT_TRUE(submit.has_value());
    ASSERT_EQ(submit->video_frames_size(), 1);
    const auto& vf = submit->video_frames(0);
    EXPECT_EQ(vf.timestamp_ms(), 123456);
    EXPECT_EQ(vf.frame_index(), 7U);
    EXPECT_EQ(vf.image().image_type(), ps_rpc::kVulkanMemoryFd);
    EXPECT_EQ(vf.image().vulkan_memory_fd(), 42);
    ASSERT_EQ(vf.extensions_size(), 2);
    bool saw_display = false;
    bool saw_time = false;
    for (const auto& ex : vf.extensions()) {
      if (ex.has_display_info()) {
        saw_display = (ex.display_info().display_id() == "disp_0");
      }
      if (ex.has_time_statics()) {
        saw_time = (ex.time_statics().capture_start_timestamp_ns() == 987654321LL);
      }
    }
    EXPECT_TRUE(saw_display);
    EXPECT_TRUE(saw_time);

    // Verify ConnectToExternalDeviceResponse accept state.
    auto wresp = protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>(
        server->received_notifies[9]);
    ASSERT_TRUE(wresp.has_value());
    EXPECT_EQ(wresp->result().result_code(), 0);
    EXPECT_EQ(wresp->state_type(), ps_rpc::pico_connect::kPICOConnectStateConnected);
  }

  // Inbound generic JSON event with snake_case field names (preserve_proto_field_names = true).
  ps_rpc::pico_connect::RemoteConfigChangedEvent rcfg;
  rcfg.set_file_path("/tmp/remote_settings.json");
  ASSERT_TRUE(server->SendServerNotifyProto(rcfg));

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(rec_mtx);
    return json_events.size() == 1U && remote_cfg_paths.size() == 1U;
  }));
  {
    std::lock_guard<std::mutex> lock(rec_mtx);
    EXPECT_EQ(remote_cfg_paths[0], "/tmp/remote_settings.json");
    EXPECT_EQ(json_events[0].first, "RemoteConfigChangedEvent");
    const auto parsed = nlohmann::json::parse(json_events[0].second);
    ASSERT_TRUE(parsed.contains("file_path"));
    EXPECT_EQ(parsed["file_path"], "/tmp/remote_settings.json");
  }
}

TEST(ClientSdkTest, PicoConnectExternalInboundFastPathsBypassJsonAndPeerLifecycle) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::mutex rec_mtx;
  std::atomic<int> json_count{0};
  std::optional<MotionEventData> got_motion;
  std::optional<XrShellInputButtonData> got_shell;
  std::optional<common::InputDeviceEvent> got_input;
  std::optional<common::ControllerButton> got_ctrl;
  std::optional<bool> got_pch_enable;
  std::optional<PchActiveData> got_pch_active;
  std::optional<ClipboardData> got_clip;
  std::optional<std::string> got_usb_fault;
  std::optional<int32_t> got_vkbd;
  std::optional<WirelessConfirmRequest> got_confirm;
  std::optional<PeerDeviceState> got_peer_conn;
  std::optional<common::DeviceInfo> got_peer_disc;

  PicoConnectExternalConfig cfg;
  cfg.client_config = server->ClientConfigForServer();
  PicoConnectExternalCallbacks cbs;
  cbs.on_json_event = [&](std::string_view, std::string_view) { json_count.fetch_add(1); };
  cbs.on_motion_event = [&](const MotionEventData& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_motion = d;
  };
  cbs.on_xr_shell_input_button = [&](const XrShellInputButtonData& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_shell = d;
  };
  cbs.on_input_device_event = [&](const common::InputDeviceEvent& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_input = d;
  };
  cbs.on_controller_button_event = [&](const common::ControllerButton& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_ctrl = d;
  };
  cbs.on_pch_enable_event = [&](bool en) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_pch_enable = en;
  };
  cbs.on_pch_active_event = [&](const PchActiveData& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_pch_active = d;
  };
  cbs.on_clipboard_update = [&](const ClipboardData& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_clip = d;
  };
  cbs.on_usb_fault_event = [&](std::string_view p) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_usb_fault = std::string(p);
  };
  cbs.on_toggle_virtual_keyboard = [&](int32_t st) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_vkbd = st;
  };
  cbs.on_wireless_confirm_request = [&](const WirelessConfirmRequest& r) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_confirm = r;
  };
  cbs.on_peer_connected = [&](const PeerDeviceState& p) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_peer_conn = p;
  };
  cbs.on_peer_disconnected = [&](const common::DeviceInfo& hmd, const common::Result&) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_peer_disc = hmd;
  };

  PICOConnectExternal ext(std::move(cfg), std::move(cbs));
  ASSERT_TRUE(ext.ConnectToServiceSync(2000ms).ok());

  // Send ALL 9 verified binary fast-path events.
  {
    ps_rpc::pico_connect::MotionEvent m;
    m.set_timestamp_ms(111);
    m.set_display_id("disp_1");
    m.set_action_event(2);
    m.set_normalized_x(0.4F);
    m.set_normalized_y(0.6F);
    ASSERT_TRUE(server->SendServerNotifyProto(m));

    ps_rpc::pico_connect::XRShellInputButtonEvent sh;
    sh.set_timestamp_ms(222);
    sh.set_source_type(99);
    sh.set_button_id(10000);
    sh.set_active(true);
    ASSERT_TRUE(server->SendServerNotifyProto(sh));

    ps_rpc::pico_connect::InputDeviceEvent in;
    in.set_type(ps_rpc::pico_connect::kInputDeviceMouse);
    in.set_keycode(1);
    in.set_down(true);
    ASSERT_TRUE(server->SendServerNotifyProto(in));

    ps_rpc::ControllerButtonEvent cb;
    cb.set_timestamp_ms(333);
    cb.set_hand_side(ps_rpc::kSideRight);
    cb.set_active(true);
    cb.set_state(0x04U);
    cb.set_trigger_value(0.9F);
    ASSERT_TRUE(server->SendServerNotifyProto(cb));

    ps_rpc::pico_connect::PCHEnableEvent pe;
    pe.set_enable(true);
    ASSERT_TRUE(server->SendServerNotifyProto(pe));

    ps_rpc::pico_connect::PCHActiveEvent pa;
    pa.set_active(true);
    pa.set_show_cursor(true);
    ASSERT_TRUE(server->SendServerNotifyProto(pa));

    ps_rpc::pico_connect::ClipboardUpdateEvent cl;
    cl.set_index(5);
    cl.set_mime_type("text/plain");
    cl.set_text("copied");
    cl.set_data("raw");
    ASSERT_TRUE(server->SendServerNotifyProto(cl));

    ps_rpc::pico_connect::UsbFaultEvent uf;
    uf.set_payload(R"({"fault":"EPIPE"})");
    ASSERT_TRUE(server->SendServerNotifyProto(uf));

    ps_rpc::pico_connect::ToggleVirtualKeyboardEvent vk;
    vk.set_state(1);
    ASSERT_TRUE(server->SendServerNotifyProto(vk));
  }

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> l(rec_mtx);
    return got_motion && got_shell && got_input && got_ctrl && got_pch_enable && got_pch_active &&
           got_clip && got_usb_fault && got_vkbd;
  }));

  // None of the 9 fast-path events may be converted to JSON!
  EXPECT_EQ(json_count.load(), 0);
  EXPECT_EQ(got_motion->display_id, "disp_1");
  EXPECT_EQ(got_shell->button_id, 10000);
  EXPECT_EQ(got_input->DeviceTypeEnum(), common::InputDeviceType::kMouse);
  EXPECT_EQ(got_ctrl->side_type, common::SideType::kRight);
  EXPECT_TRUE(*got_pch_enable);
  EXPECT_TRUE(got_pch_active->active && got_pch_active->show_cursor);
  EXPECT_EQ(got_clip->text, "copied");
  EXPECT_EQ(*got_usb_fault, R"({"fault":"EPIPE"})");
  EXPECT_EQ(*got_vkbd, 1);

  // Now send peer lifecycle events -> MUST fire BOTH typed callbacks AND on_json_event.
  ps_rpc::pico_connect::ConnectToExternalDeviceRequest wreq;
  wreq.mutable_hmd_device_info()->set_device_id("hmd_42");
  wreq.set_connection_type(ps_rpc::kConnectionTcp);
  wreq.set_peer_address("192.168.1.99");
  ASSERT_TRUE(server->SendServerNotifyProto(wreq));

  ps_rpc::pico_connect::UpdateDeviceStateEvent upd;
  upd.mutable_hmd_device_info()->set_device_id("hmd_42");
  upd.set_connection_type(ps_rpc::kConnectionTcp);
  upd.set_state_type(ps_rpc::pico_connect::kPICOConnectStateConnected);
  ASSERT_TRUE(server->SendServerNotifyProto(upd));

  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest dreq;
  dreq.mutable_hmd_device_info()->set_device_id("hmd_42");
  dreq.set_connection_type(ps_rpc::kConnectionTcp);
  ASSERT_TRUE(server->SendServerNotifyProto(dreq));

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> l(rec_mtx);
    return got_confirm && got_peer_conn && got_peer_disc && json_count.load() == 3;
  }));
  EXPECT_EQ(got_confirm->peer_address, "192.168.1.99");
  EXPECT_EQ(got_peer_conn->hmd_device_info.device_id, "hmd_42");
  EXPECT_EQ(got_peer_disc->device_id, "hmd_42");
}

TEST(ClientSdkTest, PicoConnectExternalBareSwitchChannelMode) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::mutex rec_mtx;
  std::vector<std::string> got_json_types;

  PicoConnectExternalConfig cfg;
  cfg.client_config = server->ClientConfigForServer();
  cfg.use_switch_channel = true;
  PicoConnectExternalCallbacks cbs;
  cbs.on_json_event = [&](std::string_view type, std::string_view) {
    std::lock_guard<std::mutex> l(rec_mtx);
    got_json_types.emplace_back(type);
  };

  PICOConnectExternal ext(std::move(cfg), std::move(cbs));
  ASSERT_TRUE(ext.ConnectToServiceSync(2000ms).ok());
  ASSERT_TRUE(WaitUntil([&]() { return ext.IsSwitchChannelPrepared(); }));

  ASSERT_TRUE(ext.SendJsonEvent("ChangeConfigEvent", R"({"contents":"{\"switch\":true}"})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->received_switch_events.size() == 1U;
  }));
  EXPECT_EQ(server->received_switch_events[0].event_type(), "ChangeConfigEvent");

  ps_rpc::pico_connect::ManualDetectInfoEvent detect;
  detect.set_host("127.0.0.1");
  detect.set_port(54000U);
  ASSERT_TRUE(server->SendServerBareSwitchProto(detect));
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> l(rec_mtx);
    return got_json_types.size() == 1U;
  }));
  EXPECT_EQ(got_json_types[0], "ManualDetectInfoEvent");
}

TEST(ClientSdkTest, SafeTeardownWithoutExplicitDisconnectStress) {
  for (const auto mode : {StreamingClientMode::kLocalStream, StreamingClientMode::kTcp}) {
    auto server = std::make_shared<MockIpcServer>(mode);
    ASSERT_TRUE(server->Start());

    for (int i = 0; i < 4; ++i) {
      PicoConnectExternalConfig cfg;
      cfg.client_config = server->ClientConfigForServer();
      cfg.use_switch_channel = (i % 2 == 0);
      auto ext = PICOConnectExternal::Create(std::move(cfg));
      ASSERT_TRUE(ext->ConnectToServiceSync(2000ms).ok());

      // Bind an EventStream and fire an in-flight RPC right before destroying WITHOUT disconnect.
      auto es = ext->Client()->BindEventStream("es_teardown");
      ASSERT_TRUE(es.has_value());
      ps_rpc::EventMessage req;
      req.set_event_type("PendingReq");
      req.set_contents("body");
      ext->Client()->SendClientRequest(req, 500ms,
                                       [](protocol::RpcError, const ps_rpc::EventMessage&) {});
      (void)ext->SendJsonEvent("ChangeConfigEvent", R"({"contents":"{}"})");
      // Intentionally destroy ext without calling DisconnectFromService().
      ext.reset();
    }
  }
}

TEST(ClientSdkTest, TaskQueueThreadDisconnectAndImmediateDestroyNoLeak) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  server->drop_disconnect_requests = true;
  ASSERT_TRUE(server->Start());

  std::atomic<bool> disconnect_invoked{false};
  std::shared_ptr<StreamingClient> client;
  StreamingClientCallbacks cbs;
  cbs.on_receive_notify_event = [&](const ps_rpc::EventMessage&) {
    // Runs directly on StreamingClient's TaskQueue thread; initiates deferred 0x3EA RPC.
    EXPECT_TRUE(client->DisconnectFromService().ok());
    disconnect_invoked.store(true, std::memory_order_release);
  };

  StreamingClientConfig cfg = server->ClientConfigForServer();
  cfg.disconnect_timeout = 2000ms;  // Long timeout so 0x3EA stays in flight during destroy.
  client = StreamingClient::Create(std::move(cfg), std::move(cbs));
  ASSERT_TRUE(client->ConnectToServiceSync(2000ms).ok());

  ps_rpc::pico_connect::ManualDetectInfoEvent trigger;
  trigger.set_host("127.0.0.1");
  trigger.set_port(54000U);
  ASSERT_TRUE(server->SendServerNotifyProto(trigger));
  ASSERT_TRUE(WaitUntil([&]() { return disconnect_invoked.load(std::memory_order_acquire); }));

  // Destroy immediately while 0x3EA is still pending: must complete quickly with zero leaks.
  const auto t0 = std::chrono::steady_clock::now();
  client.reset();
  const auto elapsed = std::chrono::steady_clock::now() - t0;
  EXPECT_LT(elapsed, 500ms);
}

TEST(ClientSdkTest, ConcurrentConnectSyncAndDisconnectAndAlignName) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  server->drop_connect_requests = true;
  ASSERT_TRUE(server->Start());

  StreamingClientConfig cfg = server->ClientConfigForServer();
  cfg.connect_timeout = 4000ms;
  StreamingClient client(std::move(cfg));

  // Thread A blocks in ConnectToServiceSync while server drops 0x3E9.
  auto fut_a = std::async(std::launch::async,
                          [&]() { return client.ConnectToServiceSync(4000ms); });

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return !server->connect_reqs.empty();
  }));

  // Concurrent second ConnectToServiceSync must fail immediately without clobbering A's hook.
  EXPECT_EQ(client.ConnectToServiceSync(500ms), common::errors::client::kInvalidClientState);

  // Concurrent DisconnectFromService must wake Thread A immediately (no 4s stall).
  const auto t0 = std::chrono::steady_clock::now();
  ASSERT_TRUE(client.DisconnectFromService().ok());
  ASSERT_EQ(fut_a.wait_for(1000ms), std::future_status::ready);
  const auto res_a = fut_a.get();
  EXPECT_FALSE(res_a.ok());
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1000ms);
  EXPECT_EQ(client.State(), StreamingClientState::kIdle);

  // Verify PICOConnectExternal::ConnectToServiceSync sends client_name == client_id
  // and role == "PICOConnectExternal" (matching ConnectToService()).
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    server->drop_connect_requests = false;
    server->connect_reqs.clear();
  }
  PicoConnectExternalConfig ext_cfg;
  ext_cfg.client_config = server->ClientConfigForServer();
  ext_cfg.client_config.client_name = "custom_ignored_by_external";
  PICOConnectExternal ext(std::move(ext_cfg));
  ASSERT_TRUE(ext.ConnectToServiceSync(2000ms).ok());
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    ASSERT_EQ(server->connect_reqs.size(), 1U);
    EXPECT_EQ(server->connect_reqs[0].client_name(), ext.GetClientId());
    EXPECT_EQ(server->connect_reqs[0].client_description(), "PICOConnectExternal");
  }
}

TEST(ClientSdkTest, CreateStreamDuplicateSpecificChannelAndUpdateAfterStop) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  server->session_rpc_mode = true;
  ASSERT_TRUE(server->Start());

  StreamingClient client(server->ClientConfigForServer());
  ASSERT_TRUE(client.ConnectToServiceSync(2000ms).ok());

  common::SessionParam sp;
  sp.session_id = "sess_dup";
  sp.connection_type = common::ConnectionType::kTcp;
  std::promise<common::Result> start_prom;
  client.StartSession(sp, [&](const common::Result& res, std::string_view) {
    start_prom.set_value(res);
  });
  ASSERT_TRUE(start_prom.get_future().get().ok());

  // 1. Create vid_0 with auto-allocated channel.
  common::VideoStream vs;
  vs.stream_id = "vid_0";
  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> p1;
  client.CreateStream("sess_dup", vs,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        p1.set_value({res, std::move(ch)});
                      });
  auto [r1, ch1] = p1.get_future().get();
  ASSERT_TRUE(r1.ok());
  ASSERT_NE(ch1, nullptr);

  // 2. Duplicate stream_id "vid_0" must be rejected with kInvalidStreamID and zero channel leak.
  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> p_dup;
  client.CreateStream("sess_dup", vs,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        p_dup.set_value({res, std::move(ch)});
                      });
  auto [r_dup, ch_dup] = p_dup.get_future().get();
  EXPECT_EQ(r_dup, common::errors::service::kInvalidStreamID);
  EXPECT_EQ(ch_dup, nullptr);
  EXPECT_EQ(client.GetSessionParam("sess_dup")->video_streams.size(), 1U);

  // 3. Explicit non-zero channel=17 allocates exact channel 17 and keeps SessionParam consistent.
  common::AudioStream as_fixed;
  as_fixed.stream_id = "aud_17";
  as_fixed.connection_config.channel = 17U;
  std::promise<std::pair<common::Result, std::shared_ptr<protocol::BoundMediaChannel>>> p_ch17;
  client.CreateStream("sess_dup", as_fixed,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel> ch) {
                        p_ch17.set_value({res, std::move(ch)});
                      });
  auto [r_ch17, ch17] = p_ch17.get_future().get();
  ASSERT_TRUE(r_ch17.ok());
  ASSERT_NE(ch17, nullptr);
  EXPECT_EQ(ch17->LocalChannelId(), 17U);
  ASSERT_EQ(client.GetSessionParam("sess_dup")->audio_streams.size(), 1U);
  EXPECT_EQ(client.GetSessionParam("sess_dup")->audio_streams[0].connection_config.channel, 17U);

  // Requesting channel 17 again for a new stream must fail with kLocalChannelExisted.
  common::EventStreamConfig es_conflict;
  es_conflict.stream_id = "es_17";
  es_conflict.connection_config.channel = 17U;
  std::promise<common::Result> p_conflict;
  client.CreateStream("sess_dup", es_conflict,
                      [&](const common::Result& res,
                          std::shared_ptr<protocol::BoundMediaChannel>) {
                        p_conflict.set_value(res);
                      });
  EXPECT_EQ(p_conflict.get_future().get(), common::errors::service::kLocalChannelExisted);

  // 4. In-flight UpdateSession completing AFTER StopSession must NOT resurrect erased session.
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    server->hold_next_update_session_reply = true;
  }
  auto updated = *client.GetSessionParam("sess_dup");
  updated.description = "stale_update";
  std::promise<common::Result> upd_prom;
  client.UpdateSession(updated, common::SessionStateType::kTrying,
                       [&](const common::Result& res, std::string_view) {
                         upd_prom.set_value(res);
                       });

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(server->mutex_);
    return static_cast<bool>(server->held_update_session_reply);
  }));

  std::promise<common::Result> stop_prom;
  client.StopSession("sess_dup", [&](const common::Result& res, std::string_view) {
    stop_prom.set_value(res);
  });
  ASSERT_TRUE(stop_prom.get_future().get().ok());
  EXPECT_FALSE(client.GetSessionParam("sess_dup").has_value());

  // Release the held UpdateSession reply now that session is already stopped.
  std::function<void()> release_reply;
  {
    std::lock_guard<std::mutex> lock(server->mutex_);
    release_reply = std::move(server->held_update_session_reply);
  }
  release_reply();
  ASSERT_TRUE(upd_prom.get_future().get().ok());
  EXPECT_FALSE(client.GetSessionParam("sess_dup").has_value());
}

TEST(ClientSdkTest, MultiMotionAndMultipleTouchFastPathDispatchToOnMotionEvent) {
  auto server = std::make_shared<MockIpcServer>(StreamingClientMode::kLocalStream);
  ASSERT_TRUE(server->Start());

  std::mutex rec_mtx;
  std::atomic<int> json_count{0};
  std::vector<MotionEventData> motions;

  PicoConnectExternalConfig cfg;
  cfg.client_config = server->ClientConfigForServer();
  PicoConnectExternalCallbacks cbs;
  cbs.on_json_event = [&](std::string_view, std::string_view) { json_count.fetch_add(1); };
  cbs.on_motion_event = [&](const MotionEventData& d) {
    std::lock_guard<std::mutex> l(rec_mtx);
    motions.push_back(d);
  };

  PICOConnectExternal ext(std::move(cfg), std::move(cbs));
  ASSERT_TRUE(ext.ConnectToServiceSync(2000ms).ok());

  // 1. MultiMotionEvent selects pointers[action_index] and forwards buttons in axis_value.
  {
    ps_rpc::pico_connect::MultiMotionEvent mm;
    mm.set_display_id("281474976710657");
    mm.set_timestamp_ms(5001);
    mm.set_action_masked(ps_rpc::pico_connect::kMultiMotionActionPointerDown);
    mm.set_action_index(1);
    mm.set_pointer_count(2);
    mm.set_buttons(1);
    auto* p0 = mm.add_pointers();
    p0->set_pointer_id(10);
    p0->set_x_norm(0.10F);
    p0->set_y_norm(0.20F);
    auto* p1 = mm.add_pointers();
    p1->set_pointer_id(42);
    p1->set_x_norm(0.72F);
    p1->set_y_norm(0.28F);
    ASSERT_TRUE(server->SendServerNotifyProto(mm));
  }

  // 2. Out-of-range action_index falls back to pointers[0]; Undef action is ignored.
  {
    ps_rpc::pico_connect::MultiMotionEvent undef_mm;
    undef_mm.set_action_masked(ps_rpc::pico_connect::kMultiMotionActionUndef);
    auto* p = undef_mm.add_pointers();
    p->set_pointer_id(99);
    p->set_x_norm(0.99F);
    p->set_y_norm(0.99F);
    ASSERT_TRUE(server->SendServerNotifyProto(undef_mm));

    ps_rpc::pico_connect::MultiMotionEvent oob_mm;
    oob_mm.set_display_id("disp_2");
    oob_mm.set_timestamp_ms(5002);
    oob_mm.set_action_masked(ps_rpc::pico_connect::kMultiMotionActionMove);
    oob_mm.set_action_index(99);
    auto* p0 = oob_mm.add_pointers();
    p0->set_pointer_id(7);
    p0->set_x_norm(0.55F);
    p0->set_y_norm(0.45F);
    ASSERT_TRUE(server->SendServerNotifyProto(oob_mm));
  }

  // 3. MultipleTouchEvent dispatches each non-Undef touch sample in order.
  {
    ps_rpc::pico_connect::MultipleTouchEvent mt;
    mt.set_display_id("disp_touch");
    auto* t0 = mt.add_events();
    t0->set_timestamp(6001U);
    t0->set_event_type(ps_rpc::pico_connect::kTouchEventTypeDown);
    t0->set_pos_x(0.20F);
    t0->set_pos_y(0.30F);
    auto* t_skip = mt.add_events();
    t_skip->set_timestamp(6002U);
    t_skip->set_event_type(ps_rpc::pico_connect::kTouchEventTypeUndef);
    t_skip->set_pos_x(0.0F);
    t_skip->set_pos_y(0.0F);
    auto* t1 = mt.add_events();
    t1->set_timestamp(6003U);
    t1->set_event_type(ps_rpc::pico_connect::kTouchEventTypeMove);
    t1->set_pos_x(0.25F);
    t1->set_pos_y(0.35F);
    ASSERT_TRUE(server->SendServerNotifyProto(mt));
  }

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> l(rec_mtx);
    return motions.size() == 4U;
  }));

  {
    std::lock_guard<std::mutex> l(rec_mtx);
    ASSERT_EQ(motions.size(), 4U);
    EXPECT_EQ(motions[0].display_id, "281474976710657");
    EXPECT_EQ(motions[0].timestamp_ms, 5001);
    EXPECT_EQ(motions[0].device_id, 42);
    EXPECT_EQ(motions[0].action_event,
              static_cast<int32_t>(ps_rpc::pico_connect::kMultiMotionActionPointerDown));
    EXPECT_NEAR(motions[0].normalized_x, 0.72F, 1e-4F);
    EXPECT_NEAR(motions[0].normalized_y, 0.28F, 1e-4F);
    EXPECT_EQ(motions[0].axis_value, 1);

    EXPECT_EQ(motions[1].display_id, "disp_2");
    EXPECT_EQ(motions[1].device_id, 7);
    EXPECT_NEAR(motions[1].normalized_x, 0.55F, 1e-4F);
    EXPECT_NEAR(motions[1].normalized_y, 0.45F, 1e-4F);

    EXPECT_EQ(motions[2].display_id, "disp_touch");
    EXPECT_EQ(motions[2].timestamp_ms, 6001);
    EXPECT_EQ(motions[2].action_event,
              static_cast<int32_t>(ps_rpc::pico_connect::kTouchEventTypeDown));
    EXPECT_NEAR(motions[2].normalized_x, 0.20F, 1e-4F);
    EXPECT_NEAR(motions[2].normalized_y, 0.30F, 1e-4F);

    EXPECT_EQ(motions[3].display_id, "disp_touch");
    EXPECT_EQ(motions[3].timestamp_ms, 6003);
    EXPECT_EQ(motions[3].action_event,
              static_cast<int32_t>(ps_rpc::pico_connect::kTouchEventTypeMove));
    EXPECT_NEAR(motions[3].normalized_x, 0.25F, 1e-4F);
    EXPECT_NEAR(motions[3].normalized_y, 0.35F, 1e-4F);
  }
  EXPECT_EQ(json_count.load(), 0);
}

}  // namespace
}  // namespace openpico::client
