#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/udp2_transport.h"
#include "openpico/common/error_codes.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc.h"
#include "openpico/protocol/switch_manager.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/openxr_runtime/openxr_runtime.pb.h"
#include "ps_rpc/pdc/pdc.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/streaming/common.pb.h"

namespace openpico::protocol {
namespace {

constexpr std::span<const std::byte> kEmptyBytes{};

std::vector<std::byte> BytesFromString(std::string_view text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

std::string StringFromBytes(std::span<const std::byte> bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

class AcceptRecorder : public base::ITransportServerObserver {
 public:
  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      sessions_.push_back(std::move(session));
    }
    cv_.notify_all();
  }

  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  bool WaitForSessions(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() { return sessions_.size() >= count; });
  }

  std::shared_ptr<base::ITransportSession> SessionAt(size_t idx) {
    std::lock_guard<std::mutex> lock(mtx_);
    return sessions_.at(idx);
  }

 private:
  std::mutex mtx_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<base::ITransportSession>> sessions_;
};

std::string UniqueTestPipeName(std::string_view suffix) {
  static std::atomic<uint32_t> counter{0U};
  const uint32_t n = counter.fetch_add(1U, std::memory_order_relaxed);
  return "openpico_rpc_test_" + std::to_string(::getpid()) + "_" + std::to_string(n) + "_" +
         std::string(suffix);
}

struct TcpLoopbackPair {
  std::shared_ptr<base::TaskQueue> tq;
  std::shared_ptr<base::TransportServerTcp3> server;
  std::shared_ptr<AcceptRecorder> accept_obs;
  std::shared_ptr<base::ITransportSession> server_session;
  std::shared_ptr<base::TransportClientTcp3> client_session;

  void CloseAll() {
    if (client_session) client_session->Close();
    if (server_session) server_session->Close();
    if (server) server->Stop();
    if (tq) tq->Stop();
  }
};

TcpLoopbackPair CreateTcpLoopback(uint32_t recovery_window_ms = 5000U) {
  TcpLoopbackPair pair;
  pair.tq = std::make_shared<base::TaskQueue>("rpc-tcp-test", 2U);
  pair.tq->Start();

  base::Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 5000U;
  timing.hello_peek_timeout_ms = 2000U;
  timing.recovery_window_ms = recovery_window_ms;
  if (recovery_window_ms < timing.reconnect_attempt_timeout_ms) {
    timing.reconnect_attempt_timeout_ms = 20U;
  }

  base::TransportServerConfig srv_cfg{};
  srv_cfg.type = base::TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};

  pair.server = std::make_shared<base::TransportServerTcp3>(srv_cfg, pair.tq, timing);
  pair.accept_obs = std::make_shared<AcceptRecorder>();
  EXPECT_TRUE(pair.server->Start(pair.accept_obs));
  const auto bound = pair.server->BoundEndpoint();
  EXPECT_GT(bound.port, 0U);

  base::TransportClientConfig cli_cfg{};
  cli_cfg.type = base::TransportType::kTcp;
  cli_cfg.remote_addr = {.host = "127.0.0.1", .port = bound.port};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};

  pair.client_session = std::make_shared<base::TransportClientTcp3>(cli_cfg, pair.tq, timing);
  EXPECT_TRUE(pair.client_session->Start());
  EXPECT_TRUE(pair.accept_obs->WaitForSessions(1U, std::chrono::milliseconds(2000)));
  pair.server_session = pair.accept_obs->SessionAt(0U);
  return pair;
}

struct LocalStreamLoopbackPair {
  std::shared_ptr<base::TaskQueue> tq;
  std::shared_ptr<base::TransportServerLocalStream> server;
  std::shared_ptr<AcceptRecorder> accept_obs;
  std::shared_ptr<base::ITransportSession> server_session;
  std::shared_ptr<base::TransportClientLocalStream> client_session;
  std::string socket_path;

  void CloseAll() {
    if (client_session) client_session->Close();
    if (server_session) server_session->Close();
    if (server) server->Stop();
    if (tq) tq->Stop();
    if (!socket_path.empty()) {
      ::unlink(socket_path.c_str());
    }
  }
};

LocalStreamLoopbackPair CreateLocalStreamLoopback(std::string_view suffix,
                                                  std::shared_ptr<base::TaskQueue> shared_tq = {}) {
  LocalStreamLoopbackPair pair;
  if (shared_tq) {
    pair.tq = std::move(shared_tq);
  } else {
    pair.tq = std::make_shared<base::TaskQueue>("rpc-local-test", 2U);
    pair.tq->Start();
  }

  const std::string domain = UniqueTestPipeName(suffix);
  pair.socket_path = base::ResolveLocalStreamPath(domain);

  base::TransportServerConfig srv_cfg{};
  srv_cfg.type = base::TransportType::kLocalStream;
  srv_cfg.local_addr = {.host = domain, .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};

  pair.server = std::make_shared<base::TransportServerLocalStream>(srv_cfg, pair.tq);
  pair.accept_obs = std::make_shared<AcceptRecorder>();
  EXPECT_TRUE(pair.server->Start(pair.accept_obs));

  base::TransportClientConfig cli_cfg{};
  cli_cfg.type = base::TransportType::kLocalStream;
  cli_cfg.remote_addr = {.host = domain, .port = 0U};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};

  pair.client_session = std::make_shared<base::TransportClientLocalStream>(cli_cfg, pair.tq);
  EXPECT_TRUE(pair.client_session->Start());
  EXPECT_TRUE(pair.accept_obs->WaitForSessions(1U, std::chrono::milliseconds(2000)));
  pair.server_session = pair.accept_obs->SessionAt(0U);
  return pair;
}

// -----------------------------------------------------------------------------
// 1. Golden Wire Envelope Tests
// -----------------------------------------------------------------------------

TEST(RpcFramingTest, GoldenWireEnvelopesAndErrorCodes) {
  // 0x10 Raw frame
  const auto raw_bytes = EncodeRpcRawFrame(BytesFromString("pico"));
  ASSERT_EQ(raw_bytes.size(), 5U);
  EXPECT_EQ(static_cast<uint8_t>(raw_bytes[0]), 0x10U);
  EXPECT_EQ(StringFromBytes(std::span<const std::byte>(raw_bytes).subspan(1U)), "pico");
  auto dec_raw = DecodeRpcFrame(raw_bytes);
  ASSERT_TRUE(dec_raw.has_value());
  EXPECT_EQ(dec_raw->type, RpcFrameType::kRaw);
  EXPECT_EQ(StringFromBytes(dec_raw->body), "pico");

  // 0x2000 | cmd_id BE 2-byte Notify frames across all services
  struct NotifyVector {
    uint16_t cmd_id;
    uint8_t b0;
    uint8_t b1;
  };
  const NotifyVector vectors[] = {
      {streaming_server_cmd::kProcessServiceNotify, 0x20U, 0xCAU},
      {streaming_client_cmd::kProcessNotifyEvent, 0x27U, 0xD3U},
      {streaming_server_cmd::kCompatibleProcessServiceEvent, 0x27U, 0xD4U},
      {event_server_cmd::kProcessNotifyEvent, 0x20U, 0xC9U},
  };
  for (const auto& vec : vectors) {
    auto encoded = EncodeRpcNotifyFrame(vec.cmd_id, BytesFromString("ev"));
    ASSERT_TRUE(encoded.has_value());
    ASSERT_EQ(encoded->size(), 4U);
    EXPECT_EQ(static_cast<uint8_t>((*encoded)[0]), vec.b0);
    EXPECT_EQ(static_cast<uint8_t>((*encoded)[1]), vec.b1);
    auto decoded = DecodeRpcFrame(*encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->type, RpcFrameType::kNotify);
    EXPECT_EQ(decoded->notify_cmd_id, vec.cmd_id);
    EXPECT_EQ(StringFromBytes(decoded->body), "ev");
  }

  // Reject Notify cmd_id > 12 bits (0x0FFF)
  EXPECT_FALSE(EncodeRpcNotifyFrame(0x1000U, BytesFromString("x")).has_value());

  // 0x30 Request frame
  auto req_bytes = EncodeRpcRequestFrame(streaming_client_cmd::kConnectToService, 42U,
                                         BytesFromString("reqbody"));
  ASSERT_TRUE(req_bytes.has_value());
  EXPECT_EQ(static_cast<uint8_t>((*req_bytes)[0]), 0x30U);
  auto dec_req = DecodeRpcFrame(*req_bytes);
  ASSERT_TRUE(dec_req.has_value());
  EXPECT_EQ(dec_req->type, RpcFrameType::kRequest);
  EXPECT_EQ(dec_req->cmd_id, 0x3E9U);
  EXPECT_EQ(dec_req->request_id, 42U);
  EXPECT_EQ(StringFromBytes(dec_req->body), "reqbody");

  // 0x40 Response frame
  auto resp_bytes = EncodeRpcResponseFrame(42U, -5, BytesFromString("respbody"));
  ASSERT_TRUE(resp_bytes.has_value());
  EXPECT_EQ(static_cast<uint8_t>((*resp_bytes)[0]), 0x40U);
  auto dec_resp = DecodeRpcFrame(*resp_bytes);
  ASSERT_TRUE(dec_resp.has_value());
  EXPECT_EQ(dec_resp->type, RpcFrameType::kResponse);
  EXPECT_EQ(dec_resp->request_id, 42U);
  EXPECT_EQ(dec_resp->error_code, -5);
  EXPECT_EQ(StringFromBytes(dec_resp->body), "respbody");

  // Malformed frames rejected per HandleReceiveData (0x1fbcc)
  EXPECT_FALSE(DecodeRpcFrame({}).has_value());
  const std::byte bad_zero[] = {std::byte{0x00}};
  EXPECT_FALSE(DecodeRpcFrame(bad_zero).has_value());
  const std::byte bad_high[] = {std::byte{0x50}};
  EXPECT_FALSE(DecodeRpcFrame(bad_high).has_value());
  const std::byte trunc_notify[] = {std::byte{0x27}};
  EXPECT_FALSE(DecodeRpcFrame(trunc_notify).has_value());
  const std::byte corrupt_req[] = {std::byte{0x30}, std::byte{0xFF}, std::byte{0xFF}};
  auto bad_req = DecodeRpcFrame(corrupt_req);
  ASSERT_FALSE(bad_req.has_value());
  EXPECT_EQ(bad_req.error(), RpcError::kParseRequestFailed);
  const std::byte corrupt_resp[] = {std::byte{0x40}, std::byte{0xFF}, std::byte{0xFF}};
  auto bad_resp = DecodeRpcFrame(corrupt_resp);
  ASSERT_FALSE(bad_resp.has_value());
  EXPECT_EQ(bad_resp.error(), RpcError::kParseResponseFailed);

  // Exact verified RPC error code integers
  EXPECT_EQ(static_cast<int32_t>(RpcError::kOk), 0);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kNotRunning), -1);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kStoppedInFlight), -2);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kSendFailed), -3);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kTimeout), -5);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kDuplicateRequestId), -6);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kParseRequestFailed), -7);
  EXPECT_EQ(static_cast<int32_t>(RpcError::kParseResponseFailed), -8);
  EXPECT_EQ(RpcErrorFromInt(-5), RpcError::kTimeout);
  EXPECT_EQ(ToString(RpcError::kParseResponseFailed), "kParseResponseFailed");
}

TEST(RpcFramingTest, CmdIdTablesTimeoutsAndClientRoles) {
  // StreamingServer cmd_ids
  EXPECT_EQ(streaming_server_cmd::kConnectToPeerService, 0x065U);
  EXPECT_EQ(streaming_server_cmd::kDisconnectFromPeerService, 0x066U);
  EXPECT_EQ(streaming_server_cmd::kProcessServiceRequest, 0x0C9U);
  EXPECT_EQ(streaming_server_cmd::kProcessServiceNotify, 0x0CAU);
  EXPECT_EQ(streaming_server_cmd::kCompatibleConnectToPeerService, 0x3E9U);
  EXPECT_EQ(streaming_server_cmd::kCompatibleCreateSession, 0x7D1U);
  EXPECT_EQ(streaming_server_cmd::kCompatibleUpdateSessionState, 0x7D2U);
  EXPECT_EQ(streaming_server_cmd::kCompatibleUpdateClientInfo, 0x7D3U);
  EXPECT_EQ(streaming_server_cmd::kCompatibleProcessServiceEvent, 0x7D4U);
  EXPECT_EQ(streaming_server_cmd::kKeepAlive, 0xBB9U);
  EXPECT_EQ(streaming_server_cmd::kClockSync, 0xBBAU);

  // StreamingPeerClient / StreamingClient cmd_ids
  EXPECT_EQ(streaming_client_cmd::kConnectToService, 0x3E9U);
  EXPECT_EQ(streaming_client_cmd::kDisconnectFromService, 0x3EAU);
  EXPECT_EQ(streaming_client_cmd::kProcessClientRequestToServer, 0x7D1U);
  EXPECT_EQ(streaming_client_cmd::kProcessNotifyEvent, 0x7D3U);
  EXPECT_EQ(streaming_client_cmd::kDisconnectClient, 0xBB9U);
  EXPECT_EQ(streaming_client_cmd::kProcessClientRequestToClient, 0xBBAU);

  // EventServer cmd_ids
  EXPECT_EQ(event_server_cmd::kProcessRequestEvent, 0x065U);
  EXPECT_EQ(event_server_cmd::kProcessNotifyEvent, 0x0C9U);

  // Timeouts & IPC constants
  EXPECT_EQ(rpc_timeouts::kConnectToService.count(), 500);
  EXPECT_EQ(rpc_timeouts::kDisconnectFromService.count(), 100);
  EXPECT_EQ(rpc_timeouts::kConnectToPeerService.count(), 100);
  EXPECT_EQ(rpc_timeouts::kKeepAliveTimeout.count(), 5000);
  EXPECT_EQ(rpc_timeouts::kKeepAlivePeriod.count(), 1000);
  EXPECT_EQ(rpc_timeouts::kProcessServiceRequest.count(), 500);
  EXPECT_EQ(ipc_constants::kLocalStreamPath, "/tmp/pico_connect_pipe");
  EXPECT_EQ(ipc_constants::kLocalTcpPort, 54000U);
  EXPECT_EQ(ipc_constants::kServiceVersion, "2.5.6.7");

  // All 6 client roles
  EXPECT_EQ(ParseClientRole("PICOConnectExternal"), ClientRole::kPicoConnectExternal);
  EXPECT_EQ(ParseClientRole("SteamVRDriver"), ClientRole::kSteamVrDriver);
  EXPECT_EQ(ParseClientRole("OpenXRRuntimeApp"), ClientRole::kOpenXrRuntimeApp);
  EXPECT_EQ(ParseClientRole("StreamingControl"), ClientRole::kStreamingControl);
  EXPECT_EQ(ParseClientRole("StreamingSceneRender"), ClientRole::kStreamingSceneRender);
  EXPECT_EQ(ParseClientRole("OpenXRRuntimeEngine"), ClientRole::kOpenXrRuntimeEngine);
  EXPECT_EQ(ParseClientRole("UnknownRole"), std::nullopt);

  EXPECT_EQ(SwitchTypeForRole(ClientRole::kPicoConnectExternal), "PICOConnect");
  EXPECT_EQ(SwitchTypeForRole(ClientRole::kSteamVrDriver), "PICOConnect");
  EXPECT_EQ(SwitchTypeForRole(ClientRole::kOpenXrRuntimeApp), "PICOConnect");
  EXPECT_EQ(SwitchTypeForRole(ClientRole::kStreamingControl), "PDC");
  EXPECT_EQ(SwitchTypeForRole(ClientRole::kStreamingSceneRender), "PDC");
  EXPECT_EQ(SwitchTypeForRole(ClientRole::kOpenXrRuntimeEngine), "PDC");
}

TEST(RpcFramingTest, EventMessageShortDescriptorNameAndOpenXrWrappers) {
  ps_rpc::pico_connect::StartDisplayStreamingRequest req;
  req.set_request_id("req-1");
  auto ev = MakeEventMessage(req);
  ASSERT_TRUE(ev.has_value());
  // MUST be unqualified short Descriptor::name(), NEVER "ps_rpc.pico_connect...."
  EXPECT_EQ(ev->event_type(), "StartDisplayStreamingRequest");
  EXPECT_EQ(ev->event_type().find('.'), std::string::npos);

  auto parsed = ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(*ev);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->request_id(), "req-1");

  // Strictly reject package-qualified event_type strings!
  EXPECT_FALSE(IsUnqualifiedEventTypeName("ps_rpc.pico_connect.StartDisplayStreamingRequest"));
  EXPECT_FALSE(IsUnqualifiedEventTypeName(""));
  EXPECT_FALSE(IsUnqualifiedEventTypeName("Bad Name"));
  EXPECT_FALSE(MakeRawEventMessage("ps_rpc.AllocateSwitchChannelEvent", {}).has_value());

  ps_rpc::EventMessage bad_ev;
  bad_ev.set_event_type("ps_rpc.pico_connect.StartDisplayStreamingRequest");
  bad_ev.set_contents(ev->contents());
  EXPECT_FALSE(
      ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(bad_ev).has_value());

  // OpenXR sync RPC wrappers ("PICOConnectRequest" / "PDCRequest")
  ps_rpc::openxr_runtime::StartOpenXRStreaming oxr;
  oxr.set_session_id("oxr-sess");
  oxr.set_width(2160);
  oxr.set_height(2160);
  auto inner = MakeEventMessage(oxr);
  ASSERT_TRUE(inner.has_value());
  EXPECT_EQ(inner->event_type(), "StartOpenXRStreaming");

  auto wrapped_pc = WrapOpenXrSyncRequest(switch_types::kOpenXrPicoConnectRequest, *inner);
  ASSERT_TRUE(wrapped_pc.has_value());
  EXPECT_EQ(wrapped_pc->event_type(), "PICOConnectRequest");
  auto unwrapped_pc =
      UnwrapOpenXrSyncRequest(*wrapped_pc, switch_types::kOpenXrPicoConnectRequest);
  ASSERT_TRUE(unwrapped_pc.has_value());
  EXPECT_EQ(unwrapped_pc->event_type(), "StartOpenXRStreaming");

  auto wrapped_pdc = WrapOpenXrSyncRequest(switch_types::kOpenXrPdcRequest, *inner);
  ASSERT_TRUE(wrapped_pdc.has_value());
  EXPECT_EQ(wrapped_pdc->event_type(), "PDCRequest");
  EXPECT_FALSE(
      UnwrapOpenXrSyncRequest(*wrapped_pdc, switch_types::kOpenXrPicoConnectRequest).has_value());
  EXPECT_FALSE(WrapOpenXrSyncRequest("ArbitraryWrapper", *inner).has_value());
}

TEST(RpcFramingTest, CheckFirstReceiveDataGuard) {
  const uint32_t allowed_cmds[] = {101U, 1001U, 3001U, 3002U};
  for (uint32_t cmd : allowed_cmds) {
    auto frame = EncodeRpcRequestFrame(cmd, 1U, kEmptyBytes);
    ASSERT_TRUE(frame.has_value());
    uint32_t out_cmd = 0U;
    EXPECT_EQ(CheckFirstReceiveData(0U, *frame, &out_cmd), FirstPacketVerdict::kAccept);
    EXPECT_EQ(out_cmd, cmd);
    // Non-ch0 must always be rejected
    EXPECT_EQ(CheckFirstReceiveData(1U, *frame), FirstPacketVerdict::kReject);
  }

  // Disallowed request cmd_id -> kReject
  auto disallowed =
      EncodeRpcRequestFrame(streaming_server_cmd::kProcessServiceRequest, 1U, kEmptyBytes);
  ASSERT_TRUE(disallowed.has_value());
  EXPECT_EQ(CheckFirstReceiveData(0U, *disallowed), FirstPacketVerdict::kReject);

  // Stale Response -> kIgnoreStaleResponse
  auto stale_resp = EncodeRpcResponseFrame(1U, 0, kEmptyBytes);
  ASSERT_TRUE(stale_resp.has_value());
  EXPECT_EQ(CheckFirstReceiveData(0U, *stale_resp), FirstPacketVerdict::kIgnoreStaleResponse);

  // Notify & Raw -> kReject
  auto notify = EncodeRpcNotifyFrame(streaming_server_cmd::kProcessServiceNotify, kEmptyBytes);
  ASSERT_TRUE(notify.has_value());
  EXPECT_EQ(CheckFirstReceiveData(0U, *notify), FirstPacketVerdict::kReject);
  EXPECT_EQ(CheckFirstReceiveData(0U, EncodeRpcRawFrame(kEmptyBytes)), FirstPacketVerdict::kReject);
}

// -----------------------------------------------------------------------------
// 2. ChannelMultiplexer Allocator Tests
// -----------------------------------------------------------------------------

TEST(ChannelMultiplexerTest, SlotAllocationBoundsAndExhaustion) {
  ChannelMultiplexer mux;
  // Channel 0 is permanently reserved for RPC; 0xFF is invalid sentinel.
  EXPECT_TRUE(mux.IsChannelAllocated(0U));
  EXPECT_FALSE(mux.IsChannelAllocated(kInvalidChannelId));
  EXPECT_EQ(mux.ReleaseChannel(0U), common::errors::service::kInvalidChannelId);
  EXPECT_EQ(mux.ReleaseChannel(kInvalidChannelId), common::errors::service::kInvalidChannelId);
  EXPECT_EQ(mux.AllocateSpecificChannel(0U, nullptr), common::errors::service::kInvalidChannelId);
  EXPECT_EQ(mux.AllocateSpecificChannel(kInvalidChannelId, nullptr),
            common::errors::service::kInvalidChannelId);

  // Allocate all 254 dynamic slots (1..254)
  for (uint16_t expected = kMinDynamicChannel; expected <= kMaxDynamicChannel; ++expected) {
    auto ch = mux.AllocateChannel(nullptr);
    ASSERT_TRUE(ch.has_value()) << "Failed at slot " << expected;
    EXPECT_EQ(*ch, static_cast<uint8_t>(expected));
  }
  EXPECT_EQ(mux.AllocatedDynamicChannelCount(), 254U);

  // 255th allocation must fail with kNoIdleChannel
  auto overflow = mux.AllocateChannel(nullptr);
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(overflow.error(), common::errors::service::kNoIdleChannel);

  // Duplicate specific allocation fails with kLocalChannelExisted
  EXPECT_EQ(mux.AllocateSpecificChannel(42U, nullptr),
            common::errors::service::kLocalChannelExisted);

  // Release slot 42 and confirm immediate reuse
  EXPECT_TRUE(mux.ReleaseChannel(42U).ok());
  auto reused = mux.AllocateChannel(nullptr);
  ASSERT_TRUE(reused.has_value());
  EXPECT_EQ(*reused, 42U);
}

// -----------------------------------------------------------------------------
// 3. RpcEndpoint Loopback Tests (LocalStream & TCP3)
// -----------------------------------------------------------------------------

TEST(RpcEndpointLoopbackTest, LocalStreamRequestResponseNotifyRawAndErrorPaths) {
  auto pair = CreateLocalStreamLoopback("reqresp");
  auto srv_rpc = std::make_shared<RpcEndpoint>(pair.tq, pair.server_session, 0U);
  auto cli_rpc = std::make_shared<RpcEndpoint>(pair.tq, pair.client_session, 0U);

  srv_rpc->AttachToSession();
  cli_rpc->AttachToSession();
  ASSERT_TRUE(pair.server_session->Start());

  srv_rpc->Start();
  cli_rpc->Start();

  // Register ConnectToService (0x3E9) handler on server
  srv_rpc->RegisterRequestHandler(
      streaming_client_cmd::kConnectToService,
      [](uint32_t /*cmd_id*/, std::span<const std::byte> body, RpcReplyFn reply) {
        ps_rpc::ConnectToServiceReq req;
        ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
        EXPECT_EQ(req.client_version(), "2.5.6.7");
        EXPECT_EQ(req.client_description(), "PICOConnectExternal");

        ps_rpc::ConnectToServiceResp resp;
        resp.mutable_result()->set_result_code(0);
        resp.mutable_result()->set_description("Success");
        resp.set_client_id(req.client_id());
        resp.set_service_id("xre_12345678");
        resp.set_service_version("2.5.6.7");
        std::string wire;
        ASSERT_TRUE(resp.SerializeToString(&wire));
        reply(0, BytesFromString(wire));
      });

  // Register CorruptResp handler (returns invalid protobuf to test -8)
  srv_rpc->RegisterRequestHandler(
      0x7D1U, [](uint32_t /*cmd_id*/, std::span<const std::byte> /*body*/, RpcReplyFn reply) {
        reply(0, {std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}});
      });

  // Register Notify & Raw handlers on server
  std::mutex mtx;
  std::condition_variable cv;
  std::string received_notify_type;
  std::string received_raw;

  srv_rpc->RegisterNotifyHandler(
      streaming_client_cmd::kProcessNotifyEvent,
      [&](uint16_t cmd_id, std::span<const std::byte> body) {
        EXPECT_EQ(cmd_id, streaming_client_cmd::kProcessNotifyEvent);
        ps_rpc::EventMessage ev;
        ASSERT_TRUE(ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
        {
          std::lock_guard<std::mutex> lock(mtx);
          received_notify_type = ev.event_type();
        }
        cv.notify_all();
      });

  srv_rpc->SetRawHandler([&](std::span<const std::byte> body) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      received_raw = StringFromBytes(body);
    }
    cv.notify_all();
  });

  // Send ConnectToServiceReq and verify request_id seed in [1, 10000]
  ps_rpc::ConnectToServiceReq connect_req;
  connect_req.set_client_id(GenerateRandomId(8U));
  connect_req.set_client_name(connect_req.client_id());
  connect_req.set_client_version(std::string(ipc_constants::kServiceVersion));
  connect_req.set_client_description(std::string(client_roles::kPicoConnectExternal));

  bool got_resp = false;
  RpcError resp_err = RpcError::kNotRunning;
  ps_rpc::ConnectToServiceResp connect_resp;

  const uint32_t req_id1 = cli_rpc->SendTypedRequest<ps_rpc::ConnectToServiceResp>(
      streaming_client_cmd::kConnectToService, connect_req, rpc_timeouts::kConnectToService,
      [&](RpcError err, ps_rpc::ConnectToServiceResp resp) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          resp_err = err;
          connect_resp = std::move(resp);
          got_resp = true;
        }
        cv.notify_all();
      });
  EXPECT_GE(req_id1, kRequestIdSeedMin);
  EXPECT_LE(req_id1, kRequestIdSeedMax);

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_resp; }));
  }
  EXPECT_EQ(resp_err, RpcError::kOk);
  EXPECT_EQ(connect_resp.service_id(), "xre_12345678");
  EXPECT_EQ(connect_resp.service_version(), "2.5.6.7");

  // Verify monotonic request_id increment + corrupt response parse -> kParseResponseFailed (-8)
  bool got_corrupt = false;
  RpcError corrupt_err = RpcError::kOk;
  const uint32_t req_id2 = cli_rpc->SendTypedRequest<ps_rpc::EventMessage>(
      0x7D1U, connect_req, std::chrono::milliseconds(500),
      [&](RpcError err, ps_rpc::EventMessage /*resp*/) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          corrupt_err = err;
          got_corrupt = true;
        }
        cv.notify_all();
      });
  EXPECT_EQ(req_id2, req_id1 + 1U);
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_corrupt; }));
  }
  EXPECT_EQ(corrupt_err, RpcError::kParseResponseFailed);

  // Unknown cmd_id returns kParseRequestFailed (-7)
  bool got_unknown = false;
  RpcError unknown_err = RpcError::kOk;
  cli_rpc->SendRequest(
      0x999U, kEmptyBytes, std::chrono::milliseconds(500),
      [&](RpcError err, std::span<const std::byte> /*body*/) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          unknown_err = err;
          got_unknown = true;
        }
        cv.notify_all();
      });
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_unknown; }));
  }
  EXPECT_EQ(unknown_err, RpcError::kParseRequestFailed);

  // Notify (0x27D3) & Raw (0x10) round-trips
  ps_rpc::pico_connect::ManualDetectInfoEvent manual;
  manual.set_host("127.0.0.1");
  manual.set_port(12345U);
  auto manual_ev = MakeEventMessage(manual);
  ASSERT_TRUE(manual_ev.has_value());
  EXPECT_EQ(cli_rpc->SendNotify(streaming_client_cmd::kProcessNotifyEvent, *manual_ev),
            RpcError::kOk);
  EXPECT_EQ(cli_rpc->SendRaw(BytesFromString("raw-ping")), RpcError::kOk);

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() {
      return received_notify_type == "ManualDetectInfoEvent" && received_raw == "raw-ping";
    }));
  }

  cli_rpc->Stop();
  srv_rpc->Stop();
  pair.CloseAll();
}

TEST(RpcEndpointLoopbackTest, Tcp3FirstPacketGuardTimeoutAndDisconnectCleanup) {
  auto pair = CreateTcpLoopback(/*recovery_window_ms=*/80U);
  auto srv_rpc = std::make_shared<RpcEndpoint>(pair.tq, pair.server_session, 0U);
  auto cli_rpc = std::make_shared<RpcEndpoint>(pair.tq, pair.client_session, 0U);

  srv_rpc->AttachToSession();
  cli_rpc->AttachToSession();
  ASSERT_TRUE(pair.server_session->Start());

  srv_rpc->EnableFirstPacketGuard(true);
  std::atomic<int> rejected_count{0};
  srv_rpc->SetFirstPacketRejectedCallback([&](uint8_t /*ch*/) {
    rejected_count.fetch_add(1, std::memory_order_acq_rel);
  });

  srv_rpc->RegisterRequestHandler(
      streaming_server_cmd::kKeepAlive,
      [](uint32_t /*cmd_id*/, std::span<const std::byte> body, RpcReplyFn reply) {
        ps_rpc::KeepAliveReq req;
        ASSERT_TRUE(req.ParseFromArray(body.data(), static_cast<int>(body.size())));
        ps_rpc::KeepAliveResp resp;
        resp.set_timestamp(req.timestamp());
        resp.set_service_id("xre_server");
        resp.set_service_version("2.5.6.7");
        std::string wire;
        ASSERT_TRUE(resp.SerializeToString(&wire));
        reply(0, BytesFromString(wire));
      });

  // Intentionally never reply to kClockSync so we can verify timeout & disconnect cancellation.
  srv_rpc->RegisterRequestHandler(
      streaming_server_cmd::kClockSync,
      [](uint32_t /*cmd_id*/, std::span<const std::byte> /*body*/, RpcReplyFn /*reply*/) {});

  srv_rpc->Start();
  cli_rpc->Start();

  // First send a stale Response frame on ch=0 -> guard must ignore it without rejecting!
  auto stale = EncodeRpcResponseFrame(999U, 0, kEmptyBytes);
  ASSERT_TRUE(stale.has_value());
  ASSERT_TRUE(pair.client_session->SendData(0U, *stale));

  // Now send valid KeepAlive (3001) -> guard accepts & disarms!
  std::mutex mtx;
  std::condition_variable cv;
  bool got_ka = false;
  ps_rpc::KeepAliveReq ka_req;
  ka_req.set_timestamp(123456);
  ka_req.set_service_id("hmd_0001");
  ka_req.set_service_version("2.5.6.7");

  cli_rpc->SendTypedRequest<ps_rpc::KeepAliveResp>(
      streaming_server_cmd::kKeepAlive, ka_req, rpc_timeouts::kKeepAliveTimeout,
      [&](RpcError err, ps_rpc::KeepAliveResp resp) {
        EXPECT_EQ(err, RpcError::kOk);
        EXPECT_EQ(resp.service_id(), "xre_server");
        {
          std::lock_guard<std::mutex> lock(mtx);
          got_ka = true;
        }
        cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_ka; }));
  }
  EXPECT_EQ(rejected_count.load(std::memory_order_acquire), 0);

  // Per-call timeout test (40 ms -> RpcError::kTimeout = -5)
  bool got_timeout = false;
  RpcError timeout_err = RpcError::kOk;
  ps_rpc::ClockSyncReq cs_req;
  cs_req.set_sequence(1U);
  cli_rpc->SendRequest(
      streaming_server_cmd::kClockSync, cs_req, std::chrono::milliseconds(40),
      [&](RpcError err, std::span<const std::byte> /*body*/) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          timeout_err = err;
          got_timeout = true;
        }
        cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_timeout; }));
  }
  EXPECT_EQ(timeout_err, RpcError::kTimeout);
  EXPECT_EQ(cli_rpc->PendingRequestCount(), 0U);

  // Disconnect cleanup test: send long-timeout request, then close server transport.
  bool got_disconnect_cancel = false;
  RpcError cancel_err = RpcError::kOk;
  bool got_closed_cb = false;
  cli_rpc->SetClosedCallback([&](int32_t /*code*/, std::string_view /*reason*/) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      got_closed_cb = true;
    }
    cv.notify_all();
  });

  cli_rpc->SendRequest(
      streaming_server_cmd::kClockSync, cs_req, std::chrono::milliseconds(5000),
      [&](RpcError err, std::span<const std::byte> /*body*/) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          cancel_err = err;
          got_disconnect_cancel = true;
        }
        cv.notify_all();
      });
  EXPECT_EQ(cli_rpc->PendingRequestCount(), 1U);

  // Close remote server & listener so client TCP3 exits fast 80 ms recovery and fires OnClosed.
  pair.server->Stop();
  pair.server_session->Close();
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000),
                            [&]() { return got_disconnect_cancel && got_closed_cb; }));
  }
  EXPECT_EQ(cancel_err, RpcError::kStoppedInFlight);
  EXPECT_EQ(cli_rpc->PendingRequestCount(), 0U);

  srv_rpc->Stop();
  pair.CloseAll();
}

TEST(RpcEndpointLifecycleTest, SafeDestructionWithInFlightRequestsAndInsideCallback) {
  auto tq = std::make_shared<base::TaskQueue>("rpc-life-test", 2U);
  tq->Start();

  // Case 1: NotRunning (-1) & SendFailed (-3)
  {
    RpcEndpoint ep(tq->Executor(), [](std::vector<std::byte>) { return false; });
    EXPECT_EQ(ep.SendRaw(BytesFromString("x")), RpcError::kNotRunning);
    EXPECT_EQ(ep.SendNotify(0x0C9U, kEmptyBytes), RpcError::kNotRunning);

    RpcError not_running_err = RpcError::kOk;
    EXPECT_EQ(ep.SendRequest(1U, kEmptyBytes, std::chrono::milliseconds(100),
                             [&](RpcError err, std::span<const std::byte>) {
                               not_running_err = err;
                             }),
              0U);
    EXPECT_EQ(not_running_err, RpcError::kNotRunning);

    ep.Start();
    EXPECT_EQ(ep.SendRaw(BytesFromString("x")), RpcError::kSendFailed);
    RpcError send_fail_err = RpcError::kOk;
    EXPECT_EQ(ep.SendRequest(1U, kEmptyBytes, std::chrono::milliseconds(100),
                             [&](RpcError err, std::span<const std::byte>) {
                               send_fail_err = err;
                             }),
              0U);
    EXPECT_EQ(send_fail_err, RpcError::kSendFailed);
    EXPECT_EQ(ep.PendingRequestCount(), 0U);
  }

  // Case 2: Stack destruction with multiple in-flight requests cancels all cleanly (-2)
  std::atomic<int> cancelled{0};
  {
    RpcEndpoint ep(tq->Executor(), [](std::vector<std::byte>) { return true; });
    ep.Start();
    for (int i = 0; i < 4; ++i) {
      EXPECT_GT(ep.SendRequest(100U, kEmptyBytes, std::chrono::milliseconds(5000),
                               [&](RpcError err, std::span<const std::byte>) {
                                 if (err == RpcError::kStoppedInFlight) {
                                   cancelled.fetch_add(1, std::memory_order_acq_rel);
                                 }
                               }),
                0U);
    }
    EXPECT_EQ(ep.PendingRequestCount(), 4U);
  }
  EXPECT_EQ(cancelled.load(std::memory_order_acquire), 4);

  // Case 3: Destroying RpcEndpoint directly inside its own timeout callback (zero deadlock/UAF)
  std::mutex mtx;
  std::condition_variable cv;
  bool destroyed_in_cb = false;
  std::unique_ptr<RpcEndpoint> ep_ptr;
  {
    std::lock_guard<std::mutex> lock(mtx);
    ep_ptr = std::make_unique<RpcEndpoint>(
        tq->Executor(), [](std::vector<std::byte>) { return true; });
    ep_ptr->Start();
    ep_ptr->SendRequest(
        100U, kEmptyBytes, std::chrono::milliseconds(25),
        [&](RpcError err, std::span<const std::byte>) {
          EXPECT_EQ(err, RpcError::kTimeout);
          {
            std::lock_guard<std::mutex> cb_lock(mtx);
            ep_ptr.reset();
            destroyed_in_cb = true;
          }
          cv.notify_all();
        });
  }

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000),
                            [&]() { return destroyed_in_cb; }));
  }

  // Case 4: Synchronous destruction inside an OnReceivePayload response callback
  bool destroyed_in_resp = false;
  std::unique_ptr<RpcEndpoint> sync_ep;
  uint32_t captured_req_id = 0U;
  sync_ep = std::make_unique<RpcEndpoint>(
      tq->Executor(), [&](std::vector<std::byte> wire) {
        auto dec = DecodeRpcFrame(wire);
        if (dec && dec->type == RpcFrameType::kRequest) {
          captured_req_id = dec->request_id;
        }
        return true;
      });
  sync_ep->Start();
  sync_ep->SendRequest(
      100U, kEmptyBytes, std::chrono::milliseconds(5000),
      [&](RpcError err, std::span<const std::byte>) {
        EXPECT_EQ(err, RpcError::kOk);
        sync_ep.reset();
        destroyed_in_resp = true;
      });
  ASSERT_GT(captured_req_id, 0U);
  auto sync_resp = EncodeRpcResponseFrame(captured_req_id, 0, kEmptyBytes);
  ASSERT_TRUE(sync_resp.has_value());
  sync_ep->OnReceivePayload(*sync_resp);
  EXPECT_TRUE(destroyed_in_resp);
  EXPECT_EQ(sync_ep, nullptr);

  tq->Stop();
}

// -----------------------------------------------------------------------------
// 4. SwitchConnectionManager Bare Channel & All 6 Client Roles Tests
// -----------------------------------------------------------------------------

TEST(SwitchManagerTest, BareChannelAllocationAndAllSixClientRoles) {
  auto tcp = CreateTcpLoopback();
  auto srv_mux = std::make_shared<ChannelMultiplexer>();
  auto hmd_mux = std::make_shared<ChannelMultiplexer>();
  srv_mux->AttachSession(tcp.server_session, common::ConnectionType::kTcp);
  hmd_mux->AttachSession(tcp.client_session, common::ConnectionType::kTcp);
  ASSERT_TRUE(tcp.server_session->Start());

  auto srv_ctrl_rpc = std::make_shared<RpcEndpoint>(
      tcp.tq->Executor(), [srv_mux](std::vector<std::byte> b) {
        return srv_mux->SendOnChannel(kChannelRpcControl, std::move(b));
      });
  auto hmd_ctrl_rpc = std::make_shared<RpcEndpoint>(
      tcp.tq->Executor(), [hmd_mux](std::vector<std::byte> b) {
        return hmd_mux->SendOnChannel(kChannelRpcControl, std::move(b));
      });
  std::weak_ptr<RpcEndpoint> weak_srv_ctrl = srv_ctrl_rpc;
  std::weak_ptr<RpcEndpoint> weak_hmd_ctrl = hmd_ctrl_rpc;
  srv_mux->SetControlReceiveCallback([weak_srv_ctrl](uint8_t /*ch*/, std::vector<std::byte> b) {
    if (auto rpc = weak_srv_ctrl.lock()) rpc->OnReceivePayload(b);
  });
  hmd_mux->SetControlReceiveCallback([weak_hmd_ctrl](uint8_t /*ch*/, std::vector<std::byte> b) {
    if (auto rpc = weak_hmd_ctrl.lock()) rpc->OnReceivePayload(b);
  });
  srv_ctrl_rpc->Start();
  hmd_ctrl_rpc->Start();

  SwitchConnectionManager srv_pc(std::string(switch_types::kPicoConnect));
  SwitchConnectionManager hmd_pc(std::string(switch_types::kPicoConnect));
  SwitchConnectionManager srv_pdc(std::string(switch_types::kPdc));
  SwitchConnectionManager hmd_pdc(std::string(switch_types::kPdc));

  const std::string kPeer = "hmd_peer_1";
  ASSERT_TRUE(srv_pc.AddPeerConnection(kPeer, srv_ctrl_rpc, srv_mux).ok());
  ASSERT_TRUE(hmd_pc.AddPeerConnection(kPeer, hmd_ctrl_rpc, hmd_mux).ok());
  ASSERT_TRUE(srv_pdc.AddPeerConnection(kPeer, srv_ctrl_rpc, srv_mux).ok());
  ASSERT_TRUE(hmd_pdc.AddPeerConnection(kPeer, hmd_ctrl_rpc, hmd_mux).ok());

  // Wire ch=0 cmd_id=0xC9 ProcessServiceRequest to both Switch managers on both sides
  auto wire_service_req = [](const std::shared_ptr<RpcEndpoint>& rpc,
                             SwitchConnectionManager* pc, SwitchConnectionManager* pdc,
                             const std::string& peer_id) {
    rpc->RegisterRequestHandler(
        streaming_server_cmd::kProcessServiceRequest,
        [pc, pdc, peer_id](uint32_t /*cmd*/, std::span<const std::byte> body, RpcReplyFn reply) {
          ps_rpc::EventMessage req_ev;
          ASSERT_TRUE(req_ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
          if (pc->HandleChannel0ServiceRequest(peer_id, req_ev, reply)) {
            return;
          }
          if (pdc->HandleChannel0ServiceRequest(peer_id, req_ev, reply)) {
            return;
          }
          reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
        });
  };
  wire_service_req(srv_ctrl_rpc, &srv_pc, &srv_pdc, kPeer);
  wire_service_req(hmd_ctrl_rpc, &hmd_pc, &hmd_pdc, kPeer);

  // Bidirectional channel allocation for BOTH "PICOConnect" and "PDC"
  std::mutex mtx;
  std::condition_variable cv;
  int prepared_events = 0;
  auto on_prepared = [&](const SwitchPeerChannelState& st) {
    EXPECT_TRUE(st.IsPrepared());
    {
      std::lock_guard<std::mutex> lock(mtx);
      ++prepared_events;
    }
    cv.notify_all();
  };
  srv_pc.SetPeerPreparedCallback(on_prepared);
  hmd_pc.SetPeerPreparedCallback(on_prepared);
  srv_pdc.SetPeerPreparedCallback(on_prepared);
  hmd_pdc.SetPeerPreparedCallback(on_prepared);

  srv_pc.AllocateLocalChannel(kPeer);
  hmd_pc.AllocateLocalChannel(kPeer);
  srv_pdc.AllocateLocalChannel(kPeer);
  hmd_pdc.AllocateLocalChannel(kPeer);

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return prepared_events == 4; }));
  }

  const auto srv_pc_st = srv_pc.GetPeerState(kPeer);
  const auto srv_pdc_st = srv_pdc.GetPeerState(kPeer);
  ASSERT_TRUE(srv_pc_st.has_value() && srv_pc_st->IsPrepared());
  ASSERT_TRUE(srv_pdc_st.has_value() && srv_pdc_st->IsPrepared());
  EXPECT_NE(srv_pc_st->local_channel_id, srv_pdc_st->local_channel_id);

  // Verify raw Switch channel wire bytes have ZERO ps_rpc::Rpc header bytes!
  // Rebind a temporary spy wrapper on HMD's local channel to inspect exact wire bytes.
  std::vector<std::byte> captured_bare_wire;
  const auto hmd_pc_st = hmd_pc.GetPeerState(kPeer);
  ASSERT_TRUE(hmd_pc_st.has_value());
  ASSERT_TRUE(hmd_mux->RebindChannelCallback(
      hmd_pc_st->local_channel_id,
      [&](uint8_t /*ch*/, std::vector<std::byte> raw_payload) {
        {
          std::lock_guard<std::mutex> lock(mtx);
          captured_bare_wire = std::move(raw_payload);
        }
        cv.notify_all();
      }).ok());

  ps_rpc::pico_connect::UpdateDeviceStateEvent dev_state;
  dev_state.set_state_type(ps_rpc::pico_connect::kPICOConnectStateConnected);
  ASSERT_TRUE(srv_pc.SendProtoToPeer(kPeer, dev_state).ok());

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000),
                            [&]() { return !captured_bare_wire.empty(); }));
  }

  // Raw bytes MUST parse directly as ps_rpc::EventMessage (NO 0x10/0x20/0x30/0x40 RPC header!)
  ps_rpc::EventMessage bare_decoded;
  ASSERT_TRUE(bare_decoded.ParseFromArray(captured_bare_wire.data(),
                                          static_cast<int>(captured_bare_wire.size())));
  EXPECT_EQ(bare_decoded.event_type(), "UpdateDeviceStateEvent");
  // First byte of proto3 EventMessage with event_id=0 and event_type set is tag 2 (0x12),
  // NOT 0x20/0x27/0x30/0x40.
  EXPECT_EQ(static_cast<uint8_t>(captured_bare_wire[0]), 0x12U);

  // Restore HMD switch channel via fresh allocation after release to verify release/realloc too
  hmd_pc.ReleaseLocalChannel(kPeer);
  srv_pc.ReleaseLocalChannel(kPeer);
  int reallocated = 0;
  srv_pc.AllocateLocalChannel(kPeer, [&](const std::string&, const common::Result& r) {
    EXPECT_TRUE(r.ok());
    std::lock_guard<std::mutex> lock(mtx);
    ++reallocated;
    cv.notify_all();
  });
  hmd_pc.AllocateLocalChannel(kPeer, [&](const std::string&, const common::Result& r) {
    EXPECT_TRUE(r.ok());
    std::lock_guard<std::mutex> lock(mtx);
    ++reallocated;
    cv.notify_all();
  });
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return reallocated == 2; }));
  }

  // Exercise ALL 6 verified local IPC client roles over real LocalStream loopback!
  // Cross-switch role rejection:
  auto dummy_rpc = std::make_shared<RpcEndpoint>(tcp.tq->Executor(), [](std::vector<std::byte>) {
    return true;
  });
  EXPECT_EQ(srv_pc.RegisterLocalClient({"bad1", ClientRole::kStreamingControl, dummy_rpc}),
            common::errors::service::kInvalidClientType);
  EXPECT_EQ(srv_pdc.RegisterLocalClient({"bad2", ClientRole::kPicoConnectExternal, dummy_rpc}),
            common::errors::service::kInvalidClientType);

  // Role 1: PICOConnectExternal ("PICOConnect" primary) -> bidirectional LocalStream <-> HMD
  auto ipc_app = CreateLocalStreamLoopback("app", tcp.tq);
  auto ipc_app_srv = std::make_shared<RpcEndpoint>(tcp.tq, ipc_app.server_session, 0U);
  auto ipc_app_cli = std::make_shared<RpcEndpoint>(tcp.tq, ipc_app.client_session, 0U);
  ipc_app_srv->AttachToSession();
  ipc_app_cli->AttachToSession();
  ASSERT_TRUE(ipc_app.server_session->Start());
  ipc_app_srv->Start();
  ipc_app_cli->Start();

  ASSERT_TRUE(
      srv_pc.RegisterLocalClient({"app1", ClientRole::kPicoConnectExternal, ipc_app_srv}).ok());
  EXPECT_EQ(srv_pc.GetLocalClientRole("app1"), ClientRole::kPicoConnectExternal);

  std::string hmd_saw_event;
  hmd_pc.SetPeerEventCallback([&](const std::string&, const ps_rpc::EventMessage& ev) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      hmd_saw_event = ev.event_type();
    }
    cv.notify_all();
  });

  std::string app_saw_event;
  ipc_app_cli->RegisterNotifyHandler(
      streaming_client_cmd::kProcessNotifyEvent,
      [&](uint16_t /*cmd*/, std::span<const std::byte> body) {
        ps_rpc::EventMessage ev;
        ASSERT_TRUE(ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
        {
          std::lock_guard<std::mutex> lock(mtx);
          app_saw_event = ev.event_type();
        }
        cv.notify_all();
      });

  // App -> ps_server (LocalStream 0x27D3) -> HMD (TCP3 bare Switch ch)
  ps_rpc::pico_connect::ChangeConfigEvent cfg_ev;
  cfg_ev.set_contents(R"({"codec":"hevc"})");
  auto cfg_msg = MakeEventMessage(cfg_ev);
  ASSERT_TRUE(cfg_msg.has_value());
  ASSERT_EQ(ipc_app_cli->SendNotify(streaming_client_cmd::kProcessNotifyEvent, *cfg_msg),
            RpcError::kOk);

  // HMD -> ps_server (TCP3 bare Switch ch) -> App (LocalStream 0x27D3)
  ps_rpc::pico_connect::ClipboardUpdateEvent clip;
  clip.set_text("hello-linux");
  ASSERT_TRUE(hmd_pc.SendProtoToPeer(kPeer, clip).ok());

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() {
      return hmd_saw_event == "ChangeConfigEvent" && app_saw_event == "ClipboardUpdateEvent";
    }));
  }

  // Role 2: SteamVRDriver ("PICOConnect" driver slot)
  auto drv_rpc = std::make_shared<RpcEndpoint>(tcp.tq->Executor(), [](std::vector<std::byte>) {
    return true;
  });
  drv_rpc->Start();
  ASSERT_TRUE(srv_pc.RegisterLocalClient({"drv1", ClientRole::kSteamVrDriver, drv_rpc}).ok());
  EXPECT_EQ(srv_pc.GetLocalClientRole("drv1"), ClientRole::kSteamVrDriver);

  // Role 3: OpenXRRuntimeApp (replaces driver slot; sync cmd_id=0x7D1 -> "PICOConnectRequest" ch=0)
  auto ipc_oxr = CreateLocalStreamLoopback("oxr_pc", tcp.tq);
  auto ipc_oxr_srv = std::make_shared<RpcEndpoint>(tcp.tq, ipc_oxr.server_session, 0U);
  auto ipc_oxr_cli = std::make_shared<RpcEndpoint>(tcp.tq, ipc_oxr.client_session, 0U);
  ipc_oxr_srv->AttachToSession();
  ipc_oxr_cli->AttachToSession();
  ASSERT_TRUE(ipc_oxr.server_session->Start());
  ipc_oxr_srv->Start();
  ipc_oxr_cli->Start();

  ASSERT_TRUE(
      srv_pc.RegisterLocalClient({"oxr1", ClientRole::kOpenXrRuntimeApp, ipc_oxr_srv}).ok());
  EXPECT_EQ(srv_pc.GetLocalClientRole("drv1"), std::nullopt);
  EXPECT_EQ(srv_pc.GetLocalClientRole("oxr1"), ClientRole::kOpenXrRuntimeApp);

  hmd_pc.SetOpenXrPeerRequestHandler(
      [](const std::string&, const ps_rpc::EventMessage& inner_req,
         std::function<void(int32_t, ps_rpc::EventMessage)> reply) {
        EXPECT_EQ(inner_req.event_type(), "StartOpenXRStreaming");
        ps_rpc::openxr_runtime::StopOpenXRStreaming ack;
        ack.set_session_id("pc-oxr-ack");
        auto ack_ev = MakeEventMessage(ack);
        ASSERT_TRUE(ack_ev.has_value());
        reply(0, *ack_ev);
      });

  ps_rpc::openxr_runtime::StartOpenXRStreaming oxr_req;
  oxr_req.set_session_id("pc-oxr-1");
  auto oxr_ev = MakeEventMessage(oxr_req);
  ASSERT_TRUE(oxr_ev.has_value());

  bool got_oxr_pc = false;
  std::string oxr_pc_resp_sid;
  ipc_oxr_cli->SendTypedRequest<ps_rpc::EventMessage>(
      streaming_client_cmd::kProcessClientRequestToServer, *oxr_ev,
      rpc_timeouts::kProcessServiceRequest,
      [&](RpcError err, ps_rpc::EventMessage resp_ev) {
        EXPECT_EQ(err, RpcError::kOk);
        auto parsed = ParseEventMessage<ps_rpc::openxr_runtime::StopOpenXRStreaming>(resp_ev);
        ASSERT_TRUE(parsed.has_value());
        {
          std::lock_guard<std::mutex> lock(mtx);
          oxr_pc_resp_sid = parsed->session_id();
          got_oxr_pc = true;
        }
        cv.notify_all();
      });
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_oxr_pc; }));
  }
  EXPECT_EQ(oxr_pc_resp_sid, "pc-oxr-ack");

  // Roles 4, 5, 6: PDC ("StreamingControl", "StreamingSceneRender", "OpenXRRuntimeEngine")
  auto ipc_pdc_ctl = CreateLocalStreamLoopback("pdc_ctl", tcp.tq);
  auto pdc_ctl_srv = std::make_shared<RpcEndpoint>(tcp.tq, ipc_pdc_ctl.server_session, 0U);
  auto pdc_ctl_cli = std::make_shared<RpcEndpoint>(tcp.tq, ipc_pdc_ctl.client_session, 0U);
  pdc_ctl_srv->AttachToSession();
  pdc_ctl_cli->AttachToSession();
  ASSERT_TRUE(ipc_pdc_ctl.server_session->Start());
  pdc_ctl_srv->Start();
  pdc_ctl_cli->Start();

  ASSERT_TRUE(
      srv_pdc.RegisterLocalClient({"pdc_ctl", ClientRole::kStreamingControl, pdc_ctl_srv}).ok());
  EXPECT_EQ(srv_pdc.GetLocalClientRole("pdc_ctl"), ClientRole::kStreamingControl);

  std::string hmd_pdc_saw;
  hmd_pdc.SetPeerEventCallback([&](const std::string&, const ps_rpc::EventMessage& ev) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      hmd_pdc_saw = ev.event_type();
    }
    cv.notify_all();
  });

  ps_rpc::pdc::SelectDeviceEvent sel;
  sel.set_device_id("hmd_pdc");
  auto sel_ev = MakeEventMessage(sel);
  ASSERT_TRUE(sel_ev.has_value());
  ASSERT_EQ(pdc_ctl_cli->SendNotify(streaming_client_cmd::kProcessNotifyEvent, *sel_ev),
            RpcError::kOk);
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000),
                            [&]() { return hmd_pdc_saw == "SelectDeviceEvent"; }));
  }

  // Role 5: StreamingSceneRender
  auto pdc_ren_rpc = std::make_shared<RpcEndpoint>(tcp.tq->Executor(), [](std::vector<std::byte>) {
    return true;
  });
  pdc_ren_rpc->Start();
  ASSERT_TRUE(
      srv_pdc.RegisterLocalClient({"pdc_ren", ClientRole::kStreamingSceneRender, pdc_ren_rpc})
          .ok());
  EXPECT_EQ(srv_pdc.GetLocalClientRole("pdc_ren"), ClientRole::kStreamingSceneRender);

  // Role 6: OpenXRRuntimeEngine ("PDCRequest" sync RPC over ch=0 cmd_id=0xC9)
  auto ipc_pdc_oxr = CreateLocalStreamLoopback("pdc_oxr", tcp.tq);
  auto pdc_oxr_srv = std::make_shared<RpcEndpoint>(tcp.tq, ipc_pdc_oxr.server_session, 0U);
  auto pdc_oxr_cli = std::make_shared<RpcEndpoint>(tcp.tq, ipc_pdc_oxr.client_session, 0U);
  pdc_oxr_srv->AttachToSession();
  pdc_oxr_cli->AttachToSession();
  ASSERT_TRUE(ipc_pdc_oxr.server_session->Start());
  pdc_oxr_srv->Start();
  pdc_oxr_cli->Start();

  ASSERT_TRUE(
      srv_pdc.RegisterLocalClient({"pdc_oxr", ClientRole::kOpenXrRuntimeEngine, pdc_oxr_srv})
          .ok());

  hmd_pdc.SetOpenXrPeerRequestHandler(
      [](const std::string&, const ps_rpc::EventMessage& inner_req,
         std::function<void(int32_t, ps_rpc::EventMessage)> reply) {
        EXPECT_EQ(inner_req.event_type(), "StartOpenXRStreaming");
        ps_rpc::openxr_runtime::StopOpenXRStreaming ack;
        ack.set_session_id("pdc-oxr-ack");
        auto ack_ev = MakeEventMessage(ack);
        ASSERT_TRUE(ack_ev.has_value());
        reply(0, *ack_ev);
      });

  bool got_oxr_pdc = false;
  std::string oxr_pdc_resp_sid;
  pdc_oxr_cli->SendTypedRequest<ps_rpc::EventMessage>(
      streaming_client_cmd::kProcessClientRequestToServer, *oxr_ev,
      rpc_timeouts::kProcessServiceRequest,
      [&](RpcError err, ps_rpc::EventMessage resp_ev) {
        EXPECT_EQ(err, RpcError::kOk);
        auto parsed = ParseEventMessage<ps_rpc::openxr_runtime::StopOpenXRStreaming>(resp_ev);
        ASSERT_TRUE(parsed.has_value());
        {
          std::lock_guard<std::mutex> lock(mtx);
          oxr_pdc_resp_sid = parsed->session_id();
          got_oxr_pdc = true;
        }
        cv.notify_all();
      });
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_oxr_pdc; }));
  }
  EXPECT_EQ(oxr_pdc_resp_sid, "pdc-oxr-ack");

  // Clean shutdown
  pdc_oxr_cli->Stop();
  pdc_oxr_srv->Stop();
  pdc_ctl_cli->Stop();
  pdc_ctl_srv->Stop();
  ipc_oxr_cli->Stop();
  ipc_oxr_srv->Stop();
  ipc_app_cli->Stop();
  ipc_app_srv->Stop();
  srv_pc.ClearLocalChannels();
  srv_pdc.ClearLocalChannels();
  hmd_pc.ClearLocalChannels();
  hmd_pdc.ClearLocalChannels();
  srv_ctrl_rpc->Stop();
  hmd_ctrl_rpc->Stop();

  // Close local sockets without stopping shared tcp.tq yet
  ipc_pdc_oxr.tq.reset();
  ipc_pdc_oxr.CloseAll();
  ipc_pdc_ctl.tq.reset();
  ipc_pdc_ctl.CloseAll();
  ipc_oxr.tq.reset();
  ipc_oxr.CloseAll();
  ipc_app.tq.reset();
  ipc_app.CloseAll();
  tcp.CloseAll();
}

TEST(SwitchManagerTest, DynamicCommandEventRoutingAllSixCommands) {
  auto tcp = CreateTcpLoopback();
  auto srv_mux = std::make_shared<ChannelMultiplexer>();
  auto hmd_mux = std::make_shared<ChannelMultiplexer>();
  srv_mux->AttachSession(tcp.server_session, common::ConnectionType::kTcp);
  hmd_mux->AttachSession(tcp.client_session, common::ConnectionType::kTcp);
  ASSERT_TRUE(tcp.server_session->Start());

  auto srv_ctrl = std::make_shared<RpcEndpoint>(
      tcp.tq->Executor(), [srv_mux](std::vector<std::byte> b) {
        return srv_mux->SendOnChannel(kChannelRpcControl, std::move(b));
      });
  auto hmd_ctrl = std::make_shared<RpcEndpoint>(
      tcp.tq->Executor(), [hmd_mux](std::vector<std::byte> b) {
        return hmd_mux->SendOnChannel(kChannelRpcControl, std::move(b));
      });
  std::weak_ptr<RpcEndpoint> weak_srv_ctrl = srv_ctrl;
  std::weak_ptr<RpcEndpoint> weak_hmd_ctrl = hmd_ctrl;
  srv_mux->SetControlReceiveCallback([weak_srv_ctrl](uint8_t, std::vector<std::byte> b) {
    if (auto rpc = weak_srv_ctrl.lock()) rpc->OnReceivePayload(b);
  });
  hmd_mux->SetControlReceiveCallback([weak_hmd_ctrl](uint8_t, std::vector<std::byte> b) {
    if (auto rpc = weak_hmd_ctrl.lock()) rpc->OnReceivePayload(b);
  });
  srv_ctrl->Start();
  hmd_ctrl->Start();

  SwitchConnectionManager srv_sw(std::string(switch_types::kPicoConnect));
  SwitchConnectionManager hmd_sw(std::string(switch_types::kPicoConnect));
  const std::string kPeer = "hmd_dyn";
  ASSERT_TRUE(srv_sw.AddPeerConnection(kPeer, srv_ctrl, srv_mux).ok());
  ASSERT_TRUE(hmd_sw.AddPeerConnection(kPeer, hmd_ctrl, hmd_mux).ok());

  srv_ctrl->RegisterRequestHandler(
      streaming_server_cmd::kProcessServiceRequest,
      [&](uint32_t, std::span<const std::byte> body, RpcReplyFn reply) {
        ps_rpc::EventMessage ev;
        ASSERT_TRUE(ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
        ASSERT_TRUE(srv_sw.HandleChannel0ServiceRequest(kPeer, ev, std::move(reply)));
      });
  hmd_ctrl->RegisterRequestHandler(
      streaming_server_cmd::kProcessServiceRequest,
      [&](uint32_t, std::span<const std::byte> body, RpcReplyFn reply) {
        ps_rpc::EventMessage ev;
        ASSERT_TRUE(ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
        ASSERT_TRUE(hmd_sw.HandleChannel0ServiceRequest(kPeer, ev, std::move(reply)));
      });

  std::mutex mtx;
  std::condition_variable cv;
  int prepared = 0;
  srv_sw.SetPeerPreparedCallback([&](const SwitchPeerChannelState&) {
    std::lock_guard<std::mutex> lock(mtx);
    ++prepared;
    cv.notify_all();
  });
  hmd_sw.SetPeerPreparedCallback([&](const SwitchPeerChannelState&) {
    std::lock_guard<std::mutex> lock(mtx);
    ++prepared;
    cv.notify_all();
  });
  srv_sw.AllocateLocalChannel(kPeer);
  hmd_sw.AllocateLocalChannel(kPeer);
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return prepared == 2; }));
  }

  // Local IPC desktop app client
  auto ipc = CreateLocalStreamLoopback("dyn", tcp.tq);
  auto app_srv = std::make_shared<RpcEndpoint>(tcp.tq, ipc.server_session, 0U);
  auto app_cli = std::make_shared<RpcEndpoint>(tcp.tq, ipc.client_session, 0U);
  app_srv->AttachToSession();
  app_cli->AttachToSession();
  ASSERT_TRUE(ipc.server_session->Start());
  app_srv->Start();
  app_cli->Start();
  ASSERT_TRUE(srv_sw.RegisterLocalClient({"app", ClientRole::kPicoConnectExternal, app_srv}).ok());

  std::vector<std::string> app_received_cmds;
  std::vector<std::string> hmd_received_cmds;
  bool got_steamvr = false;
  bool got_qos = false;
  bool got_screen_off = false;

  DynamicCommandHandlers handlers;
  handlers.on_steamvr_command = [&](std::string_view /*raw*/) -> std::optional<std::string> {
    {
      std::lock_guard<std::mutex> lock(mtx);
      got_steamvr = true;
    }
    cv.notify_all();
    return R"({"command":"pc_steamvr","status":"ok"})";
  };
  handlers.on_qos_sample = [&](std::string_view /*raw*/) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      got_qos = true;
    }
    cv.notify_all();
  };
  handlers.on_hmd_screen_state = [&](bool screen_on, std::string_view /*raw*/) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      got_screen_off = !screen_on;
    }
    cv.notify_all();
  };
  srv_sw.SetDynamicCommandHandlers(std::move(handlers));

  app_cli->RegisterNotifyHandler(
      streaming_client_cmd::kProcessNotifyEvent,
      [&](uint16_t, std::span<const std::byte> body) {
        ps_rpc::EventMessage ev;
        ASSERT_TRUE(ev.ParseFromArray(body.data(), static_cast<int>(body.size())));
        auto dyn = ParseEventMessage<ps_rpc::pico_connect::DynamicCommandEvent>(ev);
        ASSERT_TRUE(dyn.has_value());
        {
          std::lock_guard<std::mutex> lock(mtx);
          app_received_cmds.push_back(dyn->command());
        }
        cv.notify_all();
      });

  hmd_sw.SetPeerEventCallback([&](const std::string&, const ps_rpc::EventMessage& ev) {
    auto dyn = ParseEventMessage<ps_rpc::pico_connect::DynamicCommandEvent>(ev);
    ASSERT_TRUE(dyn.has_value());
    {
      std::lock_guard<std::mutex> lock(mtx);
      hmd_received_cmds.push_back(dyn->command());
    }
    cv.notify_all();
  });

  auto send_from_app = [&](std::string_view json) {
    ps_rpc::pico_connect::DynamicCommandEvent dyn;
    dyn.set_command(std::string(json));
    auto ev = MakeEventMessage(dyn);
    ASSERT_TRUE(ev.has_value());
    ASSERT_EQ(app_cli->SendNotify(streaming_client_cmd::kProcessNotifyEvent, *ev), RpcError::kOk);
  };
  auto send_from_hmd = [&](std::string_view json) {
    ps_rpc::pico_connect::DynamicCommandEvent dyn;
    dyn.set_command(std::string(json));
    ASSERT_TRUE(hmd_sw.SendProtoToPeer(kPeer, dyn).ok());
  };

  // Client -> Server: 3 intercepted + 1 forwarded
  send_from_app(R"({"command":"pc_admin_registry"})");
  send_from_app(R"({"command":"pc_capture_server"})");
  send_from_app(R"({"command":"pc_steamvr","action":"probe"})");
  send_from_app(R"({"command":"pass_to_hmd"})");

  // HMD -> Server: 2 intercepted + 1 forwarded
  send_from_hmd(R"({"command":"streaming_qos_sample","rtt_ms":4})");
  send_from_hmd(R"({"command":"hmd_screen_state","screen_on":false})");
  send_from_hmd(R"({"command":"pass_to_app"})");

  // Server -> Client: pc_peer_disconnecting
  ASSERT_TRUE(srv_sw.SendPeerDisconnectingCommand().ok());

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() {
      return got_steamvr && got_qos && got_screen_off && hmd_received_cmds.size() == 1U &&
             app_received_cmds.size() == 5U;
    }));
  }

  // Verify HMD only received the unhandled pass-through command (NOT admin/capture/steamvr)
  EXPECT_EQ(hmd_received_cmds[0], R"({"command":"pass_to_hmd"})");

  // Verify App received: admin_registry unsupported, capture_server unsupported, steamvr ok,
  // pass_to_app, and pc_peer_disconnecting (NOT streaming_qos_sample or hmd_screen_state!)
  auto contains_substr = [&](std::string_view needle) {
    for (const auto& s : app_received_cmds) {
      if (s.find(needle) != std::string::npos) return true;
    }
    return false;
  };
  EXPECT_TRUE(contains_substr("pc_admin_registry"));
  EXPECT_TRUE(contains_substr("unsupported platform"));
  EXPECT_TRUE(contains_substr("pc_capture_server"));
  EXPECT_TRUE(contains_substr("pc_steamvr"));
  EXPECT_TRUE(contains_substr("pass_to_app"));
  EXPECT_TRUE(contains_substr("pc_peer_disconnecting"));
  EXPECT_FALSE(contains_substr("streaming_qos_sample"));
  EXPECT_FALSE(contains_substr("hmd_screen_state"));

  app_cli->Stop();
  app_srv->Stop();
  srv_sw.ClearLocalChannels();
  hmd_sw.ClearLocalChannels();
  srv_ctrl->Stop();
  hmd_ctrl->Stop();
  ipc.tq.reset();
  ipc.CloseAll();
  tcp.CloseAll();
}

// -----------------------------------------------------------------------------
// 5. EventStream (0x20C9 Reliable Channel) Tests
// -----------------------------------------------------------------------------

TEST(EventStreamTest, WireFormat0x20C9AndBidirectionalRoundTrip) {
  auto tcp = CreateTcpLoopback();
  auto srv_mux = std::make_shared<ChannelMultiplexer>();
  auto hmd_mux = std::make_shared<ChannelMultiplexer>();
  srv_mux->AttachSession(tcp.server_session, common::ConnectionType::kTcp);
  hmd_mux->AttachSession(tcp.client_session, common::ConnectionType::kTcp);
  ASSERT_TRUE(tcp.server_session->Start());

  // Open reliable channels on both sides and exchange channel IDs (as in SessionParam)
  auto srv_ch = srv_mux->OpenMediaChannel();
  auto hmd_ch = hmd_mux->OpenMediaChannel();
  ASSERT_TRUE(srv_ch.has_value() && hmd_ch.has_value());
  (*srv_ch)->SetRemoteChannelId((*hmd_ch)->LocalChannelId());
  (*hmd_ch)->SetRemoteChannelId((*srv_ch)->LocalChannelId());

  EventStream srv_es(tcp.tq, *srv_ch);
  EventStream hmd_es(tcp.tq, *hmd_ch);
  EXPECT_EQ(srv_es.StreamId().size(), 8U);

  const auto local_cfg = srv_es.LocalConfig();
  EXPECT_EQ(local_cfg.stream_id, srv_es.StreamId());
  EXPECT_EQ(local_cfg.connection_config.connection_type, common::ConnectionType::kTcp);
  EXPECT_EQ(local_cfg.connection_config.direction, common::Direction::kSendAndReceive);
  EXPECT_EQ(local_cfg.connection_config.channel, (*srv_ch)->LocalChannelId());

  ASSERT_TRUE(srv_es.Start().ok());
  ASSERT_TRUE(hmd_es.Start().ok());

  // Spy test first: verify exact wire bytes of EventStream::SendNotifyProto -> [0x20, 0xC9][Event]
  std::mutex mtx;
  std::condition_variable cv;
  std::vector<std::byte> wire_payload;
  (*hmd_ch)->SetReceiveCallback([&](std::vector<std::byte> raw) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      wire_payload = std::move(raw);
    }
    cv.notify_all();
  });

  ps_rpc::ControllerVibrationEvent vib;
  vib.set_side_type(ps_rpc::kSideRight);
  vib.set_amplitude(0.75F);
  vib.set_duration(120.0F);
  vib.set_frequency(160.0F);
  ASSERT_TRUE(srv_es.SendNotifyProto(vib).ok());

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000),
                            [&]() { return !wire_payload.empty(); }));
  }

  ASSERT_GT(wire_payload.size(), 2U);
  // Exact EventServer::ProcessNotifyEvent 2-byte BE header: 0x20 0xC9 (zero RTP header!)
  EXPECT_EQ(static_cast<uint8_t>(wire_payload[0]), 0x20U);
  EXPECT_EQ(static_cast<uint8_t>(wire_payload[1]), 0xC9U);
  ps_rpc::EventMessage parsed_wire_ev;
  ASSERT_TRUE(parsed_wire_ev.ParseFromArray(wire_payload.data() + 2U,
                                            static_cast<int>(wire_payload.size() - 2U)));
  EXPECT_EQ(parsed_wire_ev.event_type(), "ControllerVibrationEvent");
  auto parsed_vib = ParseEventMessage<ps_rpc::ControllerVibrationEvent>(parsed_wire_ev);
  ASSERT_TRUE(parsed_vib.has_value());
  EXPECT_FLOAT_EQ(parsed_vib->amplitude(), 0.75F);

  // Re-start hmd_es to bind its normal EventServer receive callback and test full round-trip
  ASSERT_TRUE(hmd_es.Start().ok());

  std::string hmd_got_notify;
  std::string srv_got_notify;
  hmd_es.SetNotifyEventCallback([&](const ps_rpc::EventMessage& ev) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      hmd_got_notify = ev.event_type();
    }
    cv.notify_all();
  });
  srv_es.SetNotifyEventCallback([&](const ps_rpc::EventMessage& ev) {
    {
      std::lock_guard<std::mutex> lock(mtx);
      srv_got_notify = ev.event_type();
    }
    cv.notify_all();
  });
  hmd_es.SetRequestEventCallback(
      [](const ps_rpc::EventMessage& req, EventStream::EventReplyFn reply) {
        EXPECT_EQ(req.event_type(), "DynamicCommandEvent");
        ps_rpc::pico_connect::DynamicCommandEvent resp_dyn;
        resp_dyn.set_command(R"({"ack":true})");
        auto ev = MakeEventMessage(resp_dyn);
        ASSERT_TRUE(ev.has_value());
        reply(0, *ev);
      });

  ASSERT_TRUE(srv_es.SendNotifyProto(vib).ok());
  ps_rpc::ControllerButtonEvent btn;
  btn.set_hand_side(ps_rpc::kSideLeft);
  btn.set_active(true);
  btn.set_state(1U);
  ASSERT_TRUE(hmd_es.SendNotifyProto(btn).ok());

  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() {
      return hmd_got_notify == "ControllerVibrationEvent" &&
             srv_got_notify == "ControllerButtonEvent";
    }));
  }

  // Also test EventServer::ProcessRequestEvent (0x30 cmd_id=0x65) round-trip
  ps_rpc::pico_connect::DynamicCommandEvent req_dyn;
  req_dyn.set_command(R"({"ping":1})");
  auto req_ev = MakeEventMessage(req_dyn);
  ASSERT_TRUE(req_ev.has_value());

  bool got_es_resp = false;
  std::string es_resp_json;
  srv_es.SendRequestEvent(
      *req_ev, std::chrono::milliseconds(500),
      [&](RpcError err, const ps_rpc::EventMessage& resp_ev) {
        EXPECT_EQ(err, RpcError::kOk);
        auto parsed = ParseEventMessage<ps_rpc::pico_connect::DynamicCommandEvent>(resp_ev);
        ASSERT_TRUE(parsed.has_value());
        {
          std::lock_guard<std::mutex> lock(mtx);
          es_resp_json = parsed->command();
          got_es_resp = true;
        }
        cv.notify_all();
      });
  {
    std::unique_lock<std::mutex> lock(mtx);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2000), [&]() { return got_es_resp; }));
  }
  EXPECT_EQ(es_resp_json, R"({"ack":true})");

  // UDP transport attached via ChannelMultiplexer::AttachSession MUST be rejected by EventStream!
  base::TransportSessionConfig udp_cfg{};
  udp_cfg.type = base::TransportType::kUdp;
  udp_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  auto udp_sess = base::CreateTransportSession(udp_cfg, tcp.tq);
  ASSERT_NE(udp_sess, nullptr);
  ChannelMultiplexer udp_mux;
  udp_mux.AttachSession(udp_sess);
  EXPECT_EQ(udp_mux.ConnectionType(), common::ConnectionType::kUdp);
  auto udp_ch = udp_mux.OpenMediaChannel(1U);
  ASSERT_TRUE(udp_ch.has_value());
  EventStream udp_es(tcp.tq, *udp_ch);
  EXPECT_EQ(udp_es.Start(), common::errors::engine::kNotSupported);
  udp_mux.DetachSession();
  udp_sess->Close();

  hmd_es.Stop();
  srv_es.Stop();
  tcp.CloseAll();
}

TEST(SwitchManagerTest, StaleFailedAllocatePreservesReallocatedSlotAndAllowsReentrantCallbacks) {
  auto tq = std::make_shared<base::TaskQueue>("rpc-stale-test", 1U);
  tq->Start();

  auto mux = std::make_shared<ChannelMultiplexer>();
  std::vector<uint32_t> sent_req_ids;
  auto ctrl_rpc = std::make_shared<RpcEndpoint>(
      tq->Executor(), [&](std::vector<std::byte> wire) {
        auto dec = DecodeRpcFrame(wire);
        if (dec && dec->type == RpcFrameType::kRequest) {
          sent_req_ids.push_back(dec->request_id);
        }
        return true;
      });
  ctrl_rpc->Start();

  // Direct OnReceiveChannelPayload MUST drop frames on non-matching channels.
  int raw_hits = 0;
  ctrl_rpc->SetRawHandler([&](std::span<const std::byte>) { ++raw_hits; });
  ctrl_rpc->OnReceiveChannelPayload(1U, EncodeRpcRawFrame(BytesFromString("ignored")));
  EXPECT_EQ(raw_hits, 0);
  ctrl_rpc->OnReceiveChannelPayload(0U, EncodeRpcRawFrame(BytesFromString("accepted")));
  EXPECT_EQ(raw_hits, 1);

  SwitchConnectionManager sw(std::string(switch_types::kPicoConnect));

  // 1. Re-entrant callbacks on early failure paths MUST NOT deadlock.
  bool early_missing_called = false;
  sw.AllocateLocalChannel("missing_peer", [&](const std::string& pid, const common::Result& res) {
    EXPECT_EQ(res, common::errors::service::kConnectionNotExisted);
    EXPECT_EQ(sw.GetPeerState(pid), std::nullopt);
    early_missing_called = true;
  });
  EXPECT_TRUE(early_missing_called);

  ASSERT_TRUE(sw.AddPeerConnection("peer1", ctrl_rpc, mux).ok());

  // 2. Start AllocateLocalChannel -> allocates ch=1, sends RPC req #1 (held pending).
  common::Result stale_res1 = common::Result::Ok();
  sw.AllocateLocalChannel("peer1", [&](const std::string&, const common::Result& res) {
    stale_res1 = res;
  });
  ASSERT_EQ(sent_req_ids.size(), 1U);
  ASSERT_TRUE(mux->IsChannelAllocated(1U));

  // Re-entrant kLocalChannelExisted callback MUST NOT deadlock either.
  bool dup_called = false;
  sw.AllocateLocalChannel("peer1", [&](const std::string& pid, const common::Result& res) {
    EXPECT_EQ(res, common::errors::service::kLocalChannelExisted);
    EXPECT_TRUE(sw.GetPeerState(pid).has_value());
    dup_called = true;
  });
  EXPECT_TRUE(dup_called);

  // Release local channel while RPC req #1 is still in-flight, then let another consumer
  // reallocate slot ch=1 on the same ChannelMultiplexer!
  sw.ReleaseLocalChannel("peer1");
  ASSERT_FALSE(mux->IsChannelAllocated(1U));
  int new_owner_hits = 0;
  auto reallocated = mux->AllocateChannel([&](uint8_t ch, std::vector<std::byte>) {
    EXPECT_EQ(ch, 1U);
    ++new_owner_hits;
  });
  ASSERT_TRUE(reallocated.has_value());
  EXPECT_EQ(*reallocated, 1U);

  // Now deliver a FAILED response for stale RPC req #1: MUST NOT steal ch=1 from new owner!
  auto fail_resp = EncodeRpcResponseFrame(sent_req_ids[0], -5, kEmptyBytes);
  ASSERT_TRUE(fail_resp.has_value());
  ctrl_rpc->OnReceivePayload(*fail_resp);
  EXPECT_FALSE(stale_res1.ok());
  EXPECT_TRUE(mux->IsChannelAllocated(1U));
  mux->DispatchIncomingFrame(1U, BytesFromString("still-owned"));
  EXPECT_EQ(new_owner_hits, 1);

  // 3. Stale failure arriving AFTER SwitchConnectionManager is destroyed MUST NOT steal a slot!
  ASSERT_TRUE(mux->ReleaseChannel(1U).ok());
  common::Result post_destroy_res = common::Result::Ok();
  uint32_t alloc2_req_id = 0U;
  {
    SwitchConnectionManager temp_sw(std::string(switch_types::kPicoConnect));
    ASSERT_TRUE(temp_sw.AddPeerConnection("peer2", ctrl_rpc, mux).ok());
    const size_t before_count = sent_req_ids.size();
    temp_sw.AllocateLocalChannel("peer2", [&](const std::string&, const common::Result& res) {
      post_destroy_res = res;
    });
    ASSERT_EQ(sent_req_ids.size(), before_count + 1U);
    alloc2_req_id = sent_req_ids.back();
    ASSERT_TRUE(mux->IsChannelAllocated(1U));
  }  // ~SwitchConnectionManager releases ch=1 via ClearLocalChannels().
  ASSERT_FALSE(mux->IsChannelAllocated(1U));
  auto third_owner = mux->AllocateChannel(nullptr);
  ASSERT_TRUE(third_owner.has_value());
  EXPECT_EQ(*third_owner, 1U);

  auto fail_resp2 = EncodeRpcResponseFrame(alloc2_req_id, -5, kEmptyBytes);
  ASSERT_TRUE(fail_resp2.has_value());
  ctrl_rpc->OnReceivePayload(*fail_resp2);
  EXPECT_FALSE(post_destroy_res.ok());
  EXPECT_TRUE(mux->IsChannelAllocated(1U));

  ctrl_rpc->Stop();
  tq->Stop();
}

TEST(SwitchParityTest, AllocateResponseEmptyEventTypeOrderingAndDuplicatePrimaryRejection) {
  auto tq = std::make_shared<base::TaskQueue>("sw-parity");
  tq->Start();

  std::vector<uint32_t> sent_req_ids;
  auto ctrl_rpc =
      std::make_shared<RpcEndpoint>(tq->Executor(), [&](std::vector<std::byte> frame) -> bool {
        auto dec = DecodeRpcFrame(frame);
        if (dec && dec->type == RpcFrameType::kRequest) {
          sent_req_ids.push_back(dec->request_id);
        }
        return true;
      });
  ctrl_rpc->Start();
  auto mux = std::make_shared<ChannelMultiplexer>();

  SwitchConnectionManager sw(std::string(switch_types::kPicoConnect));
  ASSERT_TRUE(sw.AddPeerConnection("peer_hmd", ctrl_rpc, mux).ok());

  // Complete PC -> HMD local channel allocation first.
  bool local_done = false;
  sw.AllocateLocalChannel("peer_hmd", [&](const std::string&, const common::Result& res) {
    EXPECT_TRUE(res.ok());
    local_done = true;
  });
  ASSERT_EQ(sent_req_ids.size(), 1U);
  ps_rpc::Result ok_proto;
  ok_proto.set_result_code(0U);
  ok_proto.set_description("Ok");
  ps_rpc::EventMessage ok_ev;
  ASSERT_TRUE(ok_proto.SerializeToString(ok_ev.mutable_contents()));
  std::string ok_ev_wire;
  ASSERT_TRUE(ok_ev.SerializeToString(&ok_ev_wire));
  auto alloc_resp = EncodeRpcResponseFrame(sent_req_ids[0], 0, BytesFromString(ok_ev_wire));
  ASSERT_TRUE(alloc_resp.has_value());
  ctrl_rpc->OnReceivePayload(*alloc_resp);
  ASSERT_TRUE(local_done);

  // Now simulate HMD -> PC AllocateSwitchChannelEvent on ch=0:
  // 1) Response EventMessage MUST have empty event_type (matching ps_server 0x1000723fc).
  // 2) RPC reply MUST fire BEFORE peer_prepared_callback so HMD receives kOk before ch=S push.
  std::vector<std::string> order;
  sw.SetPeerPreparedCallback([&](const SwitchPeerChannelState& st) {
    EXPECT_EQ(st.peer_id, "peer_hmd");
    EXPECT_TRUE(st.IsPrepared());
    order.push_back("prepared_cb");
  });

  ps_rpc::AllocateSwitchChannelEvent remote_alloc;
  remote_alloc.set_switch_type(std::string(switch_types::kPicoConnect));
  remote_alloc.set_channel_id(1);
  auto remote_alloc_ev = MakeEventMessage(remote_alloc);
  ASSERT_TRUE(remote_alloc_ev.has_value());

  bool handled_alloc = sw.HandleChannel0ServiceRequest(
      "peer_hmd", *remote_alloc_ev, [&](int32_t rpc_err, std::vector<std::byte> resp_body) {
        EXPECT_EQ(rpc_err, 0);
        ps_rpc::EventMessage resp_ev;
        ASSERT_TRUE(resp_ev.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size())));
        EXPECT_TRUE(resp_ev.event_type().empty());
        ps_rpc::Result res;
        ASSERT_TRUE(res.ParseFromString(resp_ev.contents()));
        EXPECT_EQ(res.result_code(), 0U);
        order.push_back("rpc_reply");
      });
  EXPECT_TRUE(handled_alloc);
  ASSERT_EQ(order.size(), 2U);
  EXPECT_EQ(order[0], "rpc_reply");
  EXPECT_EQ(order[1], "prepared_cb");

  // ReleaseSwitchChannelEvent reply MUST also have empty event_type (ps_server 0x100073130).
  ps_rpc::ReleaseSwitchChannelEvent remote_rel;
  remote_rel.set_switch_type(std::string(switch_types::kPicoConnect));
  remote_rel.set_channel_id(1);
  auto remote_rel_ev = MakeEventMessage(remote_rel);
  ASSERT_TRUE(remote_rel_ev.has_value());
  bool got_rel_reply = false;
  EXPECT_TRUE(sw.HandleChannel0ServiceRequest(
      "peer_hmd", *remote_rel_ev, [&](int32_t rpc_err, std::vector<std::byte> resp_body) {
        EXPECT_EQ(rpc_err, 0);
        ps_rpc::EventMessage resp_ev;
        ASSERT_TRUE(resp_ev.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size())));
        EXPECT_TRUE(resp_ev.event_type().empty());
        ps_rpc::Result res;
        ASSERT_TRUE(res.ParseFromString(resp_ev.contents()));
        EXPECT_EQ(res.result_code(), 0U);
        got_rel_reply = true;
      }));
  EXPECT_TRUE(got_rel_reply);

  // Second concurrent PICOConnectExternal client MUST be rejected with kClientExisted
  // without unregistering or disturbing the active primary client's notify handler.
  auto primary_rpc = std::make_shared<RpcEndpoint>(tq->Executor(), [](std::vector<std::byte>) {
    return true;
  });
  auto rogue_rpc = std::make_shared<RpcEndpoint>(tq->Executor(), [](std::vector<std::byte>) {
    return true;
  });
  primary_rpc->Start();
  rogue_rpc->Start();

  int primary_events = 0;
  sw.SetAutoRoutingEnabled(false);
  sw.SetLocalClientEventCallback([&](const std::string& cid, ClientRole,
                                     const ps_rpc::EventMessage&) {
    if (cid == "primary_app") {
      ++primary_events;
    }
  });

  ASSERT_TRUE(
      sw.RegisterLocalClient({"primary_app", ClientRole::kPicoConnectExternal, primary_rpc}).ok());
  EXPECT_EQ(sw.RegisterLocalClient({"rogue_cli", ClientRole::kPicoConnectExternal, rogue_rpc}),
            common::errors::service::kClientExisted);
  EXPECT_EQ(sw.GetLocalClientRole("primary_app"), ClientRole::kPicoConnectExternal);
  EXPECT_EQ(sw.GetLocalClientRole("rogue_cli"), std::nullopt);

  // Unregistering the rejected client id must be a no-op and primary_rpc must still receive events.
  sw.UnregisterLocalClient("rogue_cli");
  EXPECT_EQ(sw.GetLocalClientRole("primary_app"), ClientRole::kPicoConnectExternal);

  ps_rpc::pico_connect::ChangeConfigEvent cfg_ev;
  cfg_ev.set_contents("{}");
  auto wrapped = MakeEventMessage(cfg_ev);
  ASSERT_TRUE(wrapped.has_value());
  std::string wrapped_wire;
  ASSERT_TRUE(wrapped->SerializeToString(&wrapped_wire));
  auto notify_frame = EncodeRpcNotifyFrame(streaming_client_cmd::kProcessNotifyEvent,
                                           BytesFromString(wrapped_wire));
  ASSERT_TRUE(notify_frame.has_value());
  primary_rpc->OnReceivePayload(*notify_frame);
  EXPECT_EQ(primary_events, 1);

  primary_rpc->Stop();
  rogue_rpc->Stop();
  ctrl_rpc->Stop();
  tq->Stop();
}

}  // namespace
}  // namespace openpico::protocol
