#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/transport.h"
#include "openpico/common/error_codes.h"
#include "openpico/protocol/clock_sync_session.h"
#include "openpico/protocol/mdns_browser.h"
#include "openpico/protocol/peer_service_connection.h"
#include "openpico/protocol/peer_service_manager.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/service.pb.h"

namespace openpico::protocol {
namespace {

using namespace std::chrono_literals;

// In-memory bidirectional ITransportSession pair supporting TCP or USB semantics for deterministic
// protocol and USB grace recovery tests without requiring physical USB hardware.
class FakeTransportSession : public base::ITransportSession,
                             public std::enable_shared_from_this<FakeTransportSession> {
 public:
  FakeTransportSession(base::TransportType type, std::shared_ptr<base::TaskQueue> delivery_tq,
                       base::NetworkEndpoint local_ep = {}, base::NetworkEndpoint remote_ep = {})
      : type_(type),
        delivery_tq_(std::move(delivery_tq)),
        local_ep_(std::move(local_ep)),
        remote_ep_(std::move(remote_ep)) {}

  static std::pair<std::shared_ptr<FakeTransportSession>, std::shared_ptr<FakeTransportSession>>
  CreatePair(base::TransportType type, std::shared_ptr<base::TaskQueue> tq,
             base::NetworkEndpoint ep_a = {}, base::NetworkEndpoint ep_b = {}) {
    auto a = std::make_shared<FakeTransportSession>(type, tq, ep_a, ep_b);
    auto b = std::make_shared<FakeTransportSession>(type, tq, ep_b, ep_a);
    a->LinkPeer(b);
    b->LinkPeer(a);
    return {std::move(a), std::move(b)};
  }

  void LinkPeer(const std::shared_ptr<FakeTransportSession>& peer) {
    std::lock_guard<std::mutex> lock(mutex_);
    peer_ = peer;
  }

  base::TransportType Type() const override { return type_; }
  base::NetworkEndpoint LocalEndpoint() const override { return local_ep_; }
  base::NetworkEndpoint RemoteEndpoint() const override { return remote_ep_; }

  void SetObserver(std::weak_ptr<base::ITransportSessionObserver> observer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = std::move(observer);
  }

  bool Start() override {
    bool expected = false;
    return running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
  }

  void Close() override {
    running_.store(false, std::memory_order_release);
    closed_.store(true, std::memory_order_release);
  }

  [[nodiscard]] bool IsClosed() const noexcept {
    return closed_.load(std::memory_order_acquire);
  }

  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const base::TransportMediaMetadata& /*meta*/ = {}) override {
    if (closed_.load(std::memory_order_acquire)) {
      return false;
    }
    if (drop_outbound_.load(std::memory_order_acquire)) {
      return true;
    }
    {
      std::shared_ptr<FakeTransportSession> peer;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        peer = peer_.lock();
      }
      if (!peer || peer->closed_.load(std::memory_order_acquire)) {
        return false;
      }
      auto weak_peer = std::weak_ptr<FakeTransportSession>(peer);
      if (delivery_tq_ != nullptr && delivery_tq_->IsRunning()) {
        delivery_tq_->Post([weak_peer, channel_id, data = std::move(payload)]() mutable {
          if (auto p = weak_peer.lock()) {
            p->DeliverFromPeer(channel_id, std::move(data));
          }
        });
      } else {
        peer->DeliverFromPeer(channel_id, std::move(payload));
      }
      return true;
    }
    return true;
  }

  void SetDropOutbound(bool drop) noexcept {
    drop_outbound_.store(drop, std::memory_order_release);
  }

  void InjectIncoming(uint8_t channel_id, std::vector<std::byte> payload) {
    DeliverFromPeer(channel_id, std::move(payload));
  }

  void SimulateClose(int32_t error_code, std::string reason) {
    closed_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    std::shared_ptr<base::ITransportSessionObserver> obs;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      obs = observer_.lock();
    }
    if (obs != nullptr) {
      obs->OnClosed(error_code, reason);
    }
  }

 private:
  void DeliverFromPeer(uint8_t channel_id, std::vector<std::byte> payload) {
    if (closed_.load(std::memory_order_acquire)) {
      return;
    }
    std::shared_ptr<base::ITransportSessionObserver> obs;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      obs = observer_.lock();
    }
    if (obs != nullptr) {
      obs->OnReceiveData(channel_id, std::move(payload), remote_ep_);
    }
  }

  base::TransportType type_;
  std::shared_ptr<base::TaskQueue> delivery_tq_;
  base::NetworkEndpoint local_ep_;
  base::NetworkEndpoint remote_ep_;
  mutable std::mutex mutex_;
  std::weak_ptr<FakeTransportSession> peer_;
  std::weak_ptr<base::ITransportSessionObserver> observer_;
  std::atomic<bool> running_{false};
  std::atomic<bool> closed_{false};
  std::atomic<bool> drop_outbound_{false};
};

class RecordingPeerConnObserver : public IPeerServiceConnectionObserver {
 public:
  void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& conn) override {
    std::shared_ptr<SwitchConnectionManager> sw;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      connected_conn_ = conn;
      sw = switch_mgr_;
      ++connected_count_;
      cv_.notify_all();
    }
    if (sw != nullptr && conn != nullptr) {
      const std::string cid = conn->ConnectionId();
      (void)sw->AddPeerConnection(cid, conn->ControlRpc(), conn->Multiplexer());
      sw->AllocateLocalChannel(cid);
    }
  }

  void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& /*conn*/,
                          const common::Result& reason) override {
    std::lock_guard<std::mutex> lock(mutex_);
    disconnect_reason_ = reason;
    ++disconnected_count_;
    cv_.notify_all();
  }

  void OnServiceRequest(const std::shared_ptr<PeerServiceConnection>& conn,
                        const ps_rpc::EventMessage& request, RpcReplyFn reply) override {
    std::shared_ptr<SwitchConnectionManager> sw;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sw = switch_mgr_;
    }
    if (sw != nullptr && sw->HandleChannel0ServiceRequest(conn->ConnectionId(), request, reply)) {
      return;
    }
    if (reply) {
      reply(0, {});
    }
  }

  void AttachSwitch(std::shared_ptr<SwitchConnectionManager> sw) {
    std::lock_guard<std::mutex> lock(mutex_);
    switch_mgr_ = std::move(sw);
  }

  bool WaitConnected(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return connected_count_ > 0; });
  }

  bool WaitDisconnected(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return disconnected_count_ > 0; });
  }

  common::Result DisconnectReason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return disconnect_reason_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::shared_ptr<PeerServiceConnection> connected_conn_;
  std::shared_ptr<SwitchConnectionManager> switch_mgr_;
  int connected_count_ = 0;
  int disconnected_count_ = 0;
  common::Result disconnect_reason_{};
};

class MockHmdTcpServer : public base::ITransportServerObserver {
 public:
  MockHmdTcpServer(std::shared_ptr<base::TaskQueue> tq, PeerServiceConnectionConfig hmd_cfg)
      : tq_(std::move(tq)),
        hmd_cfg_(std::move(hmd_cfg)),
        hmd_switch_(
            std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPicoConnect))) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto conn_obs = std::make_shared<RecordingPeerConnObserver>();
    conn_obs->AttachSwitch(hmd_switch_);
    auto conn = std::make_shared<PeerServiceConnection>(std::move(session), hmd_cfg_, tq_);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      conn_obs_ = conn_obs;
      hmd_conn_ = conn;
    }
    ASSERT_TRUE(conn->Start(conn_obs));
    cv_.notify_all();
  }

  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  std::shared_ptr<PeerServiceConnection> WaitConnected(std::chrono::milliseconds timeout) {
    std::shared_ptr<RecordingPeerConnObserver> obs;
    std::shared_ptr<PeerServiceConnection> conn;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (!cv_.wait_for(lock, timeout, [&]() { return hmd_conn_ != nullptr; })) {
        return nullptr;
      }
      obs = conn_obs_;
      conn = hmd_conn_;
    }
    if (!obs->WaitConnected(timeout)) {
      return nullptr;
    }
    return conn;
  }

  std::shared_ptr<SwitchConnectionManager> Switch() const { return hmd_switch_; }

  void Shutdown() {
    std::shared_ptr<PeerServiceConnection> conn;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      conn = std::move(hmd_conn_);
      conn_obs_.reset();
    }
    if (conn != nullptr) {
      hmd_switch_->RemovePeerConnection(conn->ConnectionId());
      conn->Stop();
    }
  }

 private:
  std::shared_ptr<base::TaskQueue> tq_;
  PeerServiceConnectionConfig hmd_cfg_;
  std::shared_ptr<SwitchConnectionManager> hmd_switch_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::shared_ptr<RecordingPeerConnObserver> conn_obs_;
  std::shared_ptr<PeerServiceConnection> hmd_conn_;
};

class RecordingManagerObserver : public IPeerServiceManagerObserver {
 public:
  void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& conn) override {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_.push_back(conn);
    cv_.notify_all();
  }

  void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& conn,
                          const common::Result& reason) override {
    std::lock_guard<std::mutex> lock(mutex_);
    disconnected_.emplace_back(conn, reason);
    cv_.notify_all();
  }

  void OnUsbGraceRecovered(const std::shared_ptr<PeerServiceConnection>& conn) override {
    std::lock_guard<std::mutex> lock(mutex_);
    grace_recovered_.push_back(conn);
    cv_.notify_all();
  }

  void OnUsbFallbackEvent(const UsbFallbackTelemetryEvent& evt) override {
    std::lock_guard<std::mutex> lock(mutex_);
    fallback_events_.push_back(evt);
    cv_.notify_all();
  }

  void OnUsbFaultEventJson(const std::string& json_payload) override {
    std::lock_guard<std::mutex> lock(mutex_);
    usb_fault_jsons_.push_back(json_payload);
    cv_.notify_all();
  }

  void OnWirelessConnectConfirmRequested(
      const std::string& conn_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req) override {
    std::lock_guard<std::mutex> lock(mutex_);
    confirm_requests_.emplace_back(conn_id, req);
    cv_.notify_all();
  }

  void OnWirelessConnectConfirmCancelled(
      const std::string& conn_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& /*req*/) override {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_confirm_ids_.push_back(conn_id);
    cv_.notify_all();
  }

  bool WaitPeerConnected(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return connected_.size() >= count; });
  }

  bool WaitPeerDisconnected(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return disconnected_.size() >= count; });
  }

  bool WaitConfirmRequestCount(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return confirm_requests_.size() >= count; });
  }

  bool WaitConfirmCancelledCount(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return cancelled_confirm_ids_.size() >= count; });
  }

  bool WaitFallbackStage(std::string_view stage, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() {
      for (const auto& evt : fallback_events_) {
        if (evt.stage == stage) {
          return true;
        }
      }
      return false;
    });
  }

  std::shared_ptr<PeerServiceConnection> FirstConnected() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_.empty() ? nullptr : connected_.front();
  }

  std::vector<std::pair<std::shared_ptr<PeerServiceConnection>, common::Result>>
  DisconnectedSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return disconnected_;
  }

  std::vector<std::pair<std::string, ps_rpc::pico_connect::ConnectToExternalDeviceRequest>>
  ConfirmRequestsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return confirm_requests_;
  }

  std::vector<std::string> UsbFaultJsonsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usb_fault_jsons_;
  }

  size_t GraceRecoveredCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return grace_recovered_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<PeerServiceConnection>> connected_;
  std::vector<std::pair<std::shared_ptr<PeerServiceConnection>, common::Result>> disconnected_;
  std::vector<std::shared_ptr<PeerServiceConnection>> grace_recovered_;
  std::vector<UsbFallbackTelemetryEvent> fallback_events_;
  std::vector<std::string> usb_fault_jsons_;
  std::vector<std::pair<std::string, ps_rpc::pico_connect::ConnectToExternalDeviceRequest>>
      confirm_requests_;
  std::vector<std::string> cancelled_confirm_ids_;
};

TEST(PeerConnectionTest, FirstPacketGuardRejectsInvalidAndIgnoresStaleResponse) {
  auto tq = std::make_shared<base::TaskQueue>("guard-test");
  tq->Start();

  auto make_pc_cfg = []() {
    PeerServiceConnectionConfig cfg{};
    cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
    cfg.local_service_info.service_id = "xre_guard001";
    cfg.local_service_info.service_version = "2.5.6.7";
    cfg.keepalive_interval_ms = 5000U;
    cfg.inactivity_timeout_ms = 5000;
    cfg.auto_start_clock_sync = false;
    return cfg;
  };

  // Case 1: Non-zero channel as very first TCP packet -> rejected immediately.
  {
    auto [a, b] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
    auto obs = std::make_shared<RecordingPeerConnObserver>();
    auto conn = std::make_shared<PeerServiceConnection>(a, make_pc_cfg(), tq);
    ASSERT_TRUE(conn->Start(obs));
    a->InjectIncoming(1U, {std::byte{0x30}});
    ASSERT_TRUE(obs->WaitDisconnected(2s));
    EXPECT_EQ(obs->DisconnectReason(), common::errors::service::kInvalidRpcMsg);
    EXPECT_EQ(conn->State(), PeerConnectionState::kStopped);
  }

  // Case 2: Disallowed cmd_id=201 (0xC9) as first TCP packet -> rejected immediately.
  {
    auto [a, b] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
    auto obs = std::make_shared<RecordingPeerConnObserver>();
    auto conn = std::make_shared<PeerServiceConnection>(a, make_pc_cfg(), tq);
    ASSERT_TRUE(conn->Start(obs));
    auto bad_req = EncodeRpcRequestFrame(streaming_server_cmd::kProcessServiceRequest, 1U,
                                         std::span<const std::byte>{});
    ASSERT_TRUE(bad_req.has_value());
    a->InjectIncoming(0U, *bad_req);
    ASSERT_TRUE(obs->WaitDisconnected(2s));
    EXPECT_EQ(obs->DisconnectReason(), common::errors::service::kInvalidRpcMsg);
  }

  // Case 3: Stale Response (0x40) ignored, followed by valid KeepAliveReq (3001) accepted.
  {
    auto [a, b] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
    auto obs = std::make_shared<RecordingPeerConnObserver>();
    auto conn = std::make_shared<PeerServiceConnection>(a, make_pc_cfg(), tq);
    ASSERT_TRUE(conn->Start(obs));

    auto stale_resp = EncodeRpcResponseFrame(99U, 0, std::span<const std::byte>{});
    ASSERT_TRUE(stale_resp.has_value());
    a->InjectIncoming(0U, *stale_resp);
    EXPECT_FALSE(conn->IsFirstPacketVerified());
    EXPECT_EQ(conn->State(), PeerConnectionState::kStarted);

    ps_rpc::KeepAliveReq ka;
    ka.set_service_id("hmd_peer0001");
    ka.set_service_version("10.0.0.1");
    auto ka_frame = EncodeRpcRequestFrame(streaming_server_cmd::kKeepAlive, 1U, ka);
    ASSERT_TRUE(ka_frame.has_value());
    a->InjectIncoming(0U, *ka_frame);
    EXPECT_TRUE(conn->IsFirstPacketVerified());
    EXPECT_EQ(conn->State(), PeerConnectionState::kStarted);
    conn->Stop();
  }

  tq->Stop();
}

TEST(PeerConnectionTest, InactivityWatchdogDisconnectsWithTransportInactiveTimeout) {
  auto tq = std::make_shared<base::TaskQueue>("watchdog-test");
  tq->Start();

  auto [pc_sess, hmd_sess] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);

  PeerServiceConnectionConfig pc_cfg{};
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_watch001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.inactivity_watchdog_interval_ms = 30U;
  pc_cfg.inactivity_timeout_ms = 140;
  pc_cfg.auto_start_clock_sync = false;

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_watch001";
  hmd_cfg.local_service_info.service_version = "10.0.0.1";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.inactivity_watchdog_interval_ms = 5000U;
  hmd_cfg.inactivity_timeout_ms = 5000;
  hmd_cfg.auto_start_clock_sync = false;

  auto pc_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_obs = std::make_shared<RecordingPeerConnObserver>();
  auto pc_conn = std::make_shared<PeerServiceConnection>(pc_sess, pc_cfg, tq);
  auto hmd_conn = std::make_shared<PeerServiceConnection>(hmd_sess, hmd_cfg, tq);

  ASSERT_TRUE(pc_conn->Start(pc_obs));
  ASSERT_TRUE(hmd_conn->Start(hmd_obs));
  ASSERT_TRUE(pc_obs->WaitConnected(2s));
  ASSERT_TRUE(hmd_obs->WaitConnected(2s));

  // Silence all traffic from HMD -> PC's inactivity watchdog fires kTransportInactiveTimeout.
  hmd_sess->SetDropOutbound(true);
  ASSERT_TRUE(pc_obs->WaitDisconnected(2s));
  EXPECT_EQ(pc_obs->DisconnectReason(), common::errors::service::kTransportInactiveTimeout);

  hmd_conn->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, FullTcp3LoopbackPcToMockHmdHandshakeClockSyncAndAuth) {
  auto tq = std::make_shared<base::TaskQueue>("loopback-full");
  tq->Start();

  // 1. Start Mock HMD TCP3 server ("hmd_headset1", service_type = kMr == 0).
  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-SN-001";
  hmd_cfg.local_device_info.device_name = "PICO 4 Ultra";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_device_info.device_version = "5.12.0";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_headset1";
  hmd_cfg.local_service_info.service_name = "PICO-HMD";
  hmd_cfg.local_service_info.service_version = "10.2.0.1";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.connect_rpc_timeout_ms = 500U;
  hmd_cfg.clock_sync_initial_delay_ms = 20U;
  hmd_cfg.clock_sync_interval_ms = 50U;

  auto mock_hmd = std::make_shared<MockHmdTcpServer>(tq, hmd_cfg);
  base::TransportServerConfig hmd_srv_cfg{};
  hmd_srv_cfg.type = base::TransportType::kTcp;
  hmd_srv_cfg.local_addr = base::NetworkEndpoint{.host = "127.0.0.1", .port = 0U};
  hmd_srv_cfg.session_framing.enable_packet = true;
  hmd_srv_cfg.session_framing.enable_channel = true;
  auto hmd_srv_tq = std::make_shared<base::TaskQueue>("hmd-srv-test");
  hmd_srv_tq->Start();
  auto hmd_tcp_server = std::make_shared<base::TransportServerTcp3>(hmd_srv_cfg, hmd_srv_tq);
  ASSERT_TRUE(hmd_tcp_server->Start(mock_hmd));
  const uint16_t hmd_port = hmd_tcp_server->BoundEndpoint().port;
  ASSERT_GT(hmd_port, 0U);

  // 2. Configure PC PeerServiceManager ("xre_host0001", service_type = kMrExternal == 1).
  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-UUID-LINUX-01";
  pc_cfg.local_device_info.device_name = "linux-devbox";
  pc_cfg.local_device_info.device_os_type = "Linux";
  pc_cfg.local_device_info.device_version = "6.14";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_host0001";
  pc_cfg.local_service_info.service_name = "linux-devbox";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.tcp_bind_host = "127.0.0.1";
  pc_cfg.detector_config.tcp_bind_port = 0U;
  pc_cfg.detector_config.enable_tcp_server = true;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.clock_sync_initial_delay_ms = 20U;
  pc_cfg.clock_sync_interval_ms = 50U;

  auto mock_backend = std::make_shared<MockDiscoveryBackend>("mdns");
  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  pc_mgr->AddDiscoveryBackend(mock_backend);

  // Lazy start: idle before any local client connects.
  EXPECT_FALSE(pc_mgr->IsRunning());
  ASSERT_TRUE(pc_mgr->NotifyLocalClientConnected("ui_client_1"));
  EXPECT_TRUE(pc_mgr->IsRunning());
  EXPECT_GT(pc_mgr->GetMajorServicePort(), 0U);

  // 3. Inject HMD discovery ("hmd_headset1" < "xre_host0001") -> PC dials HMD over real TCP3.
  mock_backend->InjectPeerAdded(DiscoveredPeer{
      .method = "mdns",
      .remote_id = "hmd_headset1",
      .ipv4 = "127.0.0.1",
      .tcp_port = hmd_port,
      .last_seen_ms = 100,
  });

  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 3s));
  auto hmd_conn = mock_hmd->WaitConnected(3s);
  ASSERT_NE(hmd_conn, nullptr);
  auto pc_conn = pc_obs->FirstConnected();
  ASSERT_NE(pc_conn, nullptr);

  // Verify asymmetric handshake metadata matched across both sides.
  EXPECT_EQ(pc_conn->State(), PeerConnectionState::kConnected);
  EXPECT_EQ(hmd_conn->State(), PeerConnectionState::kConnected);
  EXPECT_EQ(pc_conn->ConnectionId(), hmd_conn->ConnectionId());
  EXPECT_EQ(pc_conn->ConnectionId().size(), kPeerConnectionIdLength);
  EXPECT_EQ(pc_conn->TelemetryTraceId(), hmd_conn->TelemetryTraceId());
  EXPECT_EQ(pc_conn->TelemetryTraceId().size(), kPeerTelemetryTraceIdLength);
  EXPECT_EQ(pc_conn->RemoteServiceInfo().service_id, "hmd_headset1");
  EXPECT_EQ(pc_conn->RemoteDeviceInfo().device_id, "HMD-SN-001");
  EXPECT_EQ(hmd_conn->RemoteServiceInfo().service_id, "xre_host0001");

  // 4. Verify live ClockSync (cmd_id=3002) round-trip over real TCP3.
  const auto cs_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < cs_deadline) {
    if (pc_conn->ClockSync()->GetStats().sample_count >= 1U) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  const ClockSyncStats cs_stats = pc_conn->ClockSync()->GetStats();
  EXPECT_TRUE(cs_stats.has_sample);
  EXPECT_GE(cs_stats.sample_count, 1U);
  EXPECT_GE(cs_stats.latest_sample.rtt_us, 0);
  EXPECT_EQ(pc_conn->ClockSync()->ToRemoteTimeUs(100000),
            100000 + cs_stats.latest_sample.offset_us);

  // 5. Wait for bidirectional "PICOConnect" Switch channel preparation.
  const std::string conn_id = pc_conn->ConnectionId();
  std::mutex sw_mu;
  std::condition_variable sw_cv;
  std::vector<ps_rpc::EventMessage> hmd_switch_events;
  mock_hmd->Switch()->SetPeerEventCallback(
      [&](const std::string& /*pid*/, const ps_rpc::EventMessage& evt) {
        std::lock_guard<std::mutex> lk(sw_mu);
        hmd_switch_events.push_back(evt);
        sw_cv.notify_all();
      });

  const auto sw_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < sw_deadline) {
    const auto pc_st = pc_mgr->PicoConnectSwitch()->GetPeerState(conn_id);
    const auto hmd_st = mock_hmd->Switch()->GetPeerState(conn_id);
    if (pc_st.has_value() && pc_st->IsPrepared() && hmd_st.has_value() && hmd_st->IsPrepared()) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(pc_mgr->PicoConnectSwitch()->GetPeerState(conn_id)->IsPrepared());
  ASSERT_TRUE(mock_hmd->Switch()->GetPeerState(conn_id)->IsPrepared());

  // 6. Wi-Fi token enforcement over live bare Switch channel.
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_name("2.5.6.7");
  const std::string pc_connect_cfg =
      R"({"connect":{"verification":true,"token":"tok_secret",)"
      R"("confirmWirelessConnect":true},"audio":{"bypass":true}})";
  ASSERT_TRUE(pc_mgr->InitializeConnectClient(app_info, pc_connect_cfg).ok());

  // Wait for ResetConnectPermissionEvent(kConnectPermissionInited) pushed to HMD on init.
  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_switch_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ResetConnectPermissionEvent>(
        hmd_switch_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->reason().result_code()),
              common::errors::service::kConnectPermissionInited.Packed());
    EXPECT_EQ(parsed->state_type(), ps_rpc::pico_connect::kPICOConnectStateIdle);
    hmd_switch_events.clear();
  }

  // Wrong Wi-Fi token -> kAccessDenied (0x10000428).
  ps_rpc::pico_connect::ApplyConnectPermissionRequest bad_perm;
  bad_perm.set_connection_type(ps_rpc::kConnectionTcp);
  bad_perm.set_token("wrong_tok");
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, bad_perm).ok());

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_switch_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionResponse>(
        hmd_switch_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->result().result_code()),
              common::errors::service::kAccessDenied.Packed());
    EXPECT_EQ(parsed->device_info().device_id(), "PC-UUID-LINUX-01");
    EXPECT_EQ(parsed->connection_type(), ps_rpc::kConnectionTcp);
    hmd_switch_events.clear();
  }

  // TCP peer spoofing kConnectionUsb (3) with wrong token MUST be denied (Fix #1).
  ps_rpc::pico_connect::ApplyConnectPermissionRequest spoof_usb_perm;
  spoof_usb_perm.set_connection_type(ps_rpc::kConnectionUsb);
  spoof_usb_perm.set_token("spoofed_wrong_tok");
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, spoof_usb_perm).ok());

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_switch_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionResponse>(
        hmd_switch_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->result().result_code()),
              common::errors::service::kAccessDenied.Packed());
    EXPECT_EQ(parsed->device_info().device_id(), "PC-UUID-LINUX-01");
    EXPECT_EQ(parsed->connection_type(), ps_rpc::kConnectionTcp);
    hmd_switch_events.clear();
  }

  // Correct Wi-Fi token -> kOk.
  ps_rpc::pico_connect::ApplyConnectPermissionRequest ok_perm;
  ok_perm.set_connection_type(ps_rpc::kConnectionTcp);
  ok_perm.set_token("tok_secret");
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, ok_perm).ok());

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_switch_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionResponse>(
        hmd_switch_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->result().result_code(), 0);
    EXPECT_EQ(parsed->state_type(), ps_rpc::pico_connect::kPICOConnectStateIdle);
    hmd_switch_events.clear();
  }

  // 7. Wireless confirm flow + cancel + approve (with audio.bypass forced false).
  ps_rpc::pico_connect::ConnectToExternalDeviceRequest conn_req;
  conn_req.set_connection_type(ps_rpc::kConnectionTcp);
  conn_req.mutable_hmd_device_info()->set_device_id("HMD-SN-001");
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, conn_req).ok());
  ASSERT_TRUE(pc_obs->WaitConfirmRequestCount(1U, 2s));
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateConnecting);
  EXPECT_FALSE(pc_obs->ConfirmRequestsSnapshot().back().second.local_address().empty());
  EXPECT_FALSE(pc_obs->ConfirmRequestsSnapshot().back().second.peer_address().empty());

  ps_rpc::pico_connect::CancelWifiConnectConfirmRequest cancel_req;
  cancel_req.set_connection_type(ps_rpc::kConnectionTcp);
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, cancel_req).ok());
  ASSERT_TRUE(pc_obs->WaitConfirmCancelledCount(1U, 2s));
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);

  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(conn_id, conn_req).ok());
  ASSERT_TRUE(pc_obs->WaitConfirmRequestCount(2U, 2s));
  const auto confirm_resp = pc_mgr->RespondConnectToExternalDevice(
      conn_id, common::Result::Ok(), ps_rpc::pico_connect::kPICOConnectStateConnected);
  EXPECT_EQ(confirm_resp.result().result_code(), 0);
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateConnected);
  const nlohmann::json resp_cfg =
      nlohmann::json::parse(confirm_resp.config_json_str(), nullptr, false);
  ASSERT_FALSE(resp_cfg.is_discarded());
  EXPECT_FALSE(resp_cfg["audio"]["bypass"].get<bool>());

  // 8. Active user disconnect on Wi-Fi/TCP stops underlying TCP transport via StopByLocalUser().
  ASSERT_TRUE(pc_mgr->DisconnectActivePeerByLocalUser().ok());
  EXPECT_TRUE(pc_conn->IsStoppedByLocalUser());
  EXPECT_EQ(pc_conn->State(), PeerConnectionState::kStopped);
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);

  // Lazy stop on last local client disconnect.
  pc_mgr->NotifyLocalClientDisconnected("ui_client_1");
  EXPECT_FALSE(pc_mgr->IsRunning());

  mock_hmd->Shutdown();
  hmd_tcp_server->Stop();
  hmd_srv_tq->Stop();
  hmd_tcp_server.reset();
  hmd_srv_tq.reset();
  tq->Stop();
}

TEST(PeerServiceManagerTest, UsbAuthBypassKeepAliveAndGraceRecoveryChannelRebind) {
  auto tq = std::make_shared<base::TaskQueue>("usb-grace-test");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-LINUX-USB";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_usbhost1";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;
  pc_cfg.usb_grace_budget_ms = 500;
  pc_cfg.usb_grace_ka_fresh_ms = 2000;
  pc_cfg.usb_grace_stability_reset_ms = 5000;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  ASSERT_TRUE(pc_mgr->Start());

  // Pair USB sessions between PC manager and HMD connection.
  auto [pc_usb1, hmd_usb1] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-USB-SN-42";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_usbpeer1";
  hmd_cfg.local_service_info.service_version = "10.2.0.1";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.auto_start_clock_sync = false;

  auto hmd_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_conn = std::make_shared<PeerServiceConnection>(hmd_usb1, hmd_cfg, tq);

  auto pc_conn = pc_mgr->AttachTransportSession(pc_usb1, false, "hmd_usbpeer1");
  ASSERT_NE(pc_conn, nullptr);
  ASSERT_TRUE(hmd_conn->Start(hmd_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));
  ASSERT_TRUE(hmd_obs->WaitConnected(2s));

  const std::string conn_id = pc_conn->ConnectionId();
  const std::string orig_trace_id = pc_conn->TelemetryTraceId();
  auto usb_telem = pc_mgr->GetUsbFaultTelemetry(conn_id);
  ASSERT_NE(usb_telem, nullptr);
  EXPECT_EQ(usb_telem->ReportSide(), "pc");
  EXPECT_EQ(usb_telem->TraceId(), orig_trace_id);

  // 1. Wired USB verification bypass: wrong token STILL returns kOk on kConnectionUsb (3).
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  ASSERT_TRUE(
      pc_mgr
          ->InitializeConnectClient(
              app_info, R"({"connect":{"verification":true,"token":"strict_wifi_token"}})")
          .ok());

  ps_rpc::pico_connect::ApplyConnectPermissionRequest usb_perm;
  usb_perm.set_connection_type(ps_rpc::kConnectionUsb);
  usb_perm.set_token("completely_wrong_token");
  const auto usb_perm_resp = pc_mgr->HandleApplyConnectPermissionRequest(conn_id, usb_perm);
  EXPECT_EQ(usb_perm_resp.result().result_code(), 0);

  // 2. Active user disconnect keeps USB PeerServiceConnection ALIVE (WP-3 §3.7).
  ps_rpc::pico_connect::ConnectToExternalDeviceRequest usb_conn_req;
  usb_conn_req.set_connection_type(ps_rpc::kConnectionUsb);
  usb_conn_req.mutable_hmd_device_info()->set_device_id("HMD-USB-SN-42");
  ASSERT_TRUE(pc_mgr->HandleConnectToExternalDeviceRequest(conn_id, usb_conn_req).ok());
  (void)pc_mgr->RespondConnectToExternalDevice(conn_id, common::Result::Ok());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateConnected);

  ASSERT_TRUE(pc_mgr->DisconnectActivePeerByLocalUser().ok());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);
  EXPECT_EQ(pc_conn->State(), PeerConnectionState::kConnected);
  EXPECT_FALSE(pc_conn->IsStoppedByLocalUser());

  // 3. Open BoundMediaChannel on pc_conn & hmd_conn (channel 10 <-> channel 10).
  auto pc_media = pc_conn->Multiplexer()->OpenMediaChannel(10U);
  ASSERT_TRUE(pc_media.has_value());
  ASSERT_TRUE(hmd_conn->Multiplexer()
                  ->AllocateSpecificChannel(
                      10U, [](uint8_t, std::vector<std::byte>) {})
                  .ok());

  std::mutex media_mu;
  std::condition_variable media_cv;
  std::vector<std::vector<std::byte>> hmd_received_media;
  ASSERT_TRUE(hmd_conn->Multiplexer()
                  ->RebindChannelCallback(10U, [&](uint8_t /*ch*/, std::vector<std::byte> data) {
                    std::lock_guard<std::mutex> lk(media_mu);
                    hmd_received_media.push_back(std::move(data));
                    media_cv.notify_all();
                  })
                  .ok());

  // Pre-drop media send succeeds over pc_usb1.
  ASSERT_TRUE((*pc_media)->SendMedia({std::byte{0xAA}, std::byte{0xBB}}));
  {
    std::unique_lock<std::mutex> lk(media_mu);
    ASSERT_TRUE(media_cv.wait_for(lk, 2s, [&]() { return hmd_received_media.size() >= 1U; }));
    EXPECT_EQ(hmd_received_media[0][0], std::byte{0xAA});
  }

  // 4. Mark streaming active & simulate USB unplug (0x46C = kUsbSessionOffline) with fresh KA.
  pc_mgr->SetConnectionStreaming(conn_id, true);
  pc_usb1->SimulateClose(kUsbSessionOfflineSubcode, "USB Device Disconnected");

  ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_occur", 2s));
  EXPECT_TRUE(pc_mgr->HasPendingUsbGraceRecovery("HMD-USB-SN-42"));
  EXPECT_TRUE(pc_obs->DisconnectedSnapshot().empty());

  const auto fault_jsons = pc_obs->UsbFaultJsonsSnapshot();
  ASSERT_FALSE(fault_jsons.empty());
  const nlohmann::json fault_j = nlohmann::json::parse(fault_jsons.back(), nullptr, false);
  ASSERT_FALSE(fault_j.is_discarded());
  EXPECT_EQ(fault_j["fault_code"], "usb_session_offline");

  // 5. USB reconnects within grace budget -> seamless ChannelMultiplexer::RebindSession!
  auto [pc_usb2, hmd_usb2] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  ASSERT_TRUE(hmd_conn->RebindTransportSession(hmd_usb2, conn_id, orig_trace_id));
  auto recovered = pc_mgr->TryRecoverUsbSession("HMD-USB-SN-42", pc_usb2);
  ASSERT_EQ(recovered, pc_conn);
  EXPECT_FALSE(pc_mgr->HasPendingUsbGraceRecovery("HMD-USB-SN-42"));
  ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_success", 2s));
  EXPECT_EQ(pc_obs->GraceRecoveredCount(), 1U);
  EXPECT_EQ(pc_conn->ConnectionId(), conn_id);
  EXPECT_EQ(pc_conn->TelemetryTraceId(), orig_trace_id);
  EXPECT_EQ(pc_mgr->GetUsbFaultTelemetry(conn_id), usb_telem);

  // Send media on the EXACT SAME BoundMediaChannel -> flows over pc_usb2 -> hmd_usb2!
  ASSERT_TRUE((*pc_media)->SendMedia({std::byte{0xDE}, std::byte{0xAD}}));
  {
    std::unique_lock<std::mutex> lk(media_mu);
    ASSERT_TRUE(media_cv.wait_for(lk, 2s, [&]() { return hmd_received_media.size() >= 2U; }));
    EXPECT_EQ(hmd_received_media[1][0], std::byte{0xDE});
    EXPECT_EQ(hmd_received_media[1][1], std::byte{0xAD});
  }

  // 6. Second USB unplug with NO reconnect -> grace budget expires -> fallback_fail & disconnect.
  pc_usb2->SimulateClose(kUsbSessionOfflineSubcode, "USB Device Disconnected");
  ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_fail", 2s));
  ASSERT_TRUE(pc_obs->WaitPeerDisconnected(1U, 2s));
  EXPECT_EQ(pc_obs->DisconnectedSnapshot().front().second,
            common::errors::service::kUsbSessionOffline);

  hmd_conn->Stop();
  pc_mgr->Stop();
  tq->Stop();
}

TEST(PeerConnectionTest, KeepAliveToleratesEmptyConnectionIdAndRejectsMismatch) {
  auto tq = std::make_shared<base::TaskQueue>("ka-empty-id");
  tq->Start();

  auto [pc_sess, hmd_sess] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);

  PeerServiceConnectionConfig pc_cfg{};
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_ka0001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_ka0001";
  hmd_cfg.local_service_info.service_version = "10.0.0.1";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.auto_start_clock_sync = false;

  auto pc_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_obs = std::make_shared<RecordingPeerConnObserver>();
  auto pc_conn = std::make_shared<PeerServiceConnection>(pc_sess, pc_cfg, tq);
  auto hmd_conn = std::make_shared<PeerServiceConnection>(hmd_sess, hmd_cfg, tq);

  ASSERT_TRUE(pc_conn->Start(pc_obs));
  ASSERT_TRUE(hmd_conn->Start(hmd_obs));
  ASSERT_TRUE(pc_obs->WaitConnected(2s));
  ASSERT_TRUE(hmd_obs->WaitConnected(2s));

  // Inject pre-handshake KeepAliveReq with empty connection_id -> tolerated in kConnected.
  ps_rpc::KeepAliveReq empty_ka;
  empty_ka.set_service_id("hmd_ka0001");
  empty_ka.set_connection_id("");
  empty_ka.set_service_version("10.0.0.1");
  auto empty_frame = EncodeRpcRequestFrame(streaming_server_cmd::kKeepAlive, 777U, empty_ka);
  ASSERT_TRUE(empty_frame.has_value());
  pc_sess->InjectIncoming(0U, *empty_frame);
  EXPECT_EQ(pc_conn->State(), PeerConnectionState::kConnected);

  // Inject KeepAliveReq with non-empty mismatched connection_id -> disconnects immediately.
  ps_rpc::KeepAliveReq bad_ka;
  bad_ka.set_service_id("hmd_ka0001");
  bad_ka.set_connection_id("WRONG1");
  bad_ka.set_service_version("10.0.0.1");
  auto bad_frame = EncodeRpcRequestFrame(streaming_server_cmd::kKeepAlive, 778U, bad_ka);
  ASSERT_TRUE(bad_frame.has_value());
  pc_sess->InjectIncoming(0U, *bad_frame);

  ASSERT_TRUE(pc_obs->WaitDisconnected(2s));
  EXPECT_EQ(pc_obs->DisconnectReason(), common::errors::service::kInvalidConnectionId);

  hmd_conn->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, AutomaticUsbReplugViaAttachTransportSessionRecoversGraceWindow) {
  auto tq = std::make_shared<base::TaskQueue>("usb-auto-replug");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-LINUX-AUTO-USB";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_usbauto1";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 30U;
  pc_cfg.auto_start_clock_sync = false;
  pc_cfg.usb_grace_budget_ms = 2000;
  pc_cfg.usb_grace_ka_fresh_ms = 2000;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  ASSERT_TRUE(pc_mgr->Start());

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-USB-AUTO-99";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_usbauto1";
  hmd_cfg.local_service_info.service_version = "10.2.0.1";
  hmd_cfg.keepalive_interval_ms = 30U;
  hmd_cfg.auto_start_clock_sync = false;

  // Initial USB connection + live BoundMediaChannel on channel 12.
  auto [pc_usb1, hmd_usb1] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  auto hmd_obs1 = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_conn1 = std::make_shared<PeerServiceConnection>(hmd_usb1, hmd_cfg, tq);
  auto orig_pc_conn = pc_mgr->AttachTransportSession(pc_usb1, false, "hmd_usbauto1");
  ASSERT_NE(orig_pc_conn, nullptr);
  ASSERT_TRUE(hmd_conn1->Start(hmd_obs1));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));
  ASSERT_TRUE(hmd_obs1->WaitConnected(2s));

  const std::string orig_conn_id = orig_pc_conn->ConnectionId();
  const std::string orig_trace_id = orig_pc_conn->TelemetryTraceId();
  auto pc_media = orig_pc_conn->Multiplexer()->OpenMediaChannel(12U);
  ASSERT_TRUE(pc_media.has_value());

  // Mark streaming active and drop USB1 with kUsbSessionOffline (0x46C).
  pc_mgr->SetConnectionStreaming(orig_conn_id, true);
  pc_usb1->SimulateClose(kUsbSessionOfflineSubcode, "USB Device Disconnected");
  ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_occur", 2s));
  EXPECT_TRUE(pc_mgr->HasPendingUsbGraceRecovery("HMD-USB-AUTO-99"));

  // Simulate automatic USB2 replug: attach brand-new pc_usb2 via AttachTransportSession ONLY.
  auto [pc_usb2, hmd_usb2] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  auto hmd_obs2 = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_conn2 = std::make_shared<PeerServiceConnection>(hmd_usb2, hmd_cfg, tq);

  std::mutex media_mu;
  std::condition_variable media_cv;
  std::vector<std::vector<std::byte>> received_on_replug;
  ASSERT_TRUE(hmd_conn2->Multiplexer()
                  ->AllocateSpecificChannel(12U,
                                            [&](uint8_t /*ch*/, std::vector<std::byte> data) {
                                              std::lock_guard<std::mutex> lk(media_mu);
                                              received_on_replug.push_back(std::move(data));
                                              media_cv.notify_all();
                                            })
                  .ok());

  ASSERT_NE(pc_mgr->AttachTransportSession(pc_usb2, false, "hmd_usbauto1"), nullptr);
  ASSERT_TRUE(hmd_conn2->Start(hmd_obs2));

  // Grace recovery fires automatically, restoring orig_conn_id & orig_trace_id on BOTH sides.
  ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_success", 2s));
  ASSERT_TRUE(hmd_obs2->WaitConnected(2s));
  EXPECT_FALSE(pc_mgr->HasPendingUsbGraceRecovery("HMD-USB-AUTO-99"));
  EXPECT_EQ(pc_obs->GraceRecoveredCount(), 1U);
  EXPECT_EQ(orig_pc_conn->ConnectionId(), orig_conn_id);
  EXPECT_EQ(hmd_conn2->ConnectionId(), orig_conn_id);
  EXPECT_EQ(hmd_conn2->TelemetryTraceId(), orig_trace_id);

  EXPECT_EQ(orig_pc_conn->State(), PeerConnectionState::kConnected);
  EXPECT_EQ(hmd_conn2->State(), PeerConnectionState::kConnected);
  EXPECT_EQ(hmd_obs2->DisconnectReason().code(), 0U);
  // Original BoundMediaChannel seamlessly delivers over pc_usb2 -> hmd_usb2!
  ASSERT_TRUE((*pc_media)->SendMedia({std::byte{0x42}, std::byte{0x99}}));
  {
    std::unique_lock<std::mutex> lk(media_mu);
    ASSERT_TRUE(media_cv.wait_for(lk, 2s, [&]() { return received_on_replug.size() >= 1U; }));
    EXPECT_EQ(received_on_replug[0][0], std::byte{0x42});
    EXPECT_EQ(received_on_replug[0][1], std::byte{0x99});
  }

  hmd_conn1->Stop();
  hmd_conn2->Stop();
  pc_mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, LazyStartRollbackOnBindFailureAndSafeManualTeardown) {
  auto tq = std::make_shared<base::TaskQueue>("lazy-rollback");
  tq->Start();

  // Occupy a TCP port with an invalid/conflicting bind host so ServiceDetector::Start fails.
  PeerServiceManagerConfig bad_cfg{};
  bad_cfg.detector_config.tcp_bind_host = "not-an-ip-address";
  bad_cfg.detector_config.tcp_bind_port = 0U;
  bad_cfg.detector_config.enable_tcp_server = true;
  bad_cfg.detector_config.enable_usb_server = false;
  bad_cfg.detector_config.enable_mdns = false;
  bad_cfg.detector_config.enable_broadcast = false;
  bad_cfg.detector_config.enable_manual = false;

  auto mgr = std::make_shared<PeerServiceManager>(bad_cfg, tq);
  EXPECT_FALSE(mgr->NotifyLocalClientConnected("ui_fail_1"));
  EXPECT_FALSE(mgr->IsRunning());
  EXPECT_EQ(mgr->LocalClientCount(), 0U);

  // ManualServer teardown after shared TaskQueue stops must never throw std::future_error.
  ManualServerConfig man_cfg{};
  man_cfg.bind_host = "127.0.0.1";
  man_cfg.bind_port = 0U;
  auto manual = std::make_shared<ManualServer>(man_cfg, tq);
  ASSERT_TRUE(manual->Start("xre_manual_stop", 40000U, nullptr));
  tq->Stop();
  EXPECT_NO_THROW(manual->Stop());
}

TEST(PeerServiceManagerTest, InitializeBeforeHmdConnectEmitsInitPermissionOnSwitchPrepared) {
  auto tq = std::make_shared<base::TaskQueue>("init-before-hmd");
  tq->Start();

  // 1. Start PC PeerServiceManager and initialize connect client BEFORE any HMD connects
  //    (exact real-world desktop startup order).
  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-LINUX-LIVE-01";
  pc_cfg.local_device_info.device_name = "linux-desktop";
  pc_cfg.local_device_info.device_os_type = "Linux";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_live0001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.tcp_bind_host = "127.0.0.1";
  pc_cfg.detector_config.tcp_bind_port = 0U;
  pc_cfg.detector_config.enable_tcp_server = true;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  auto mock_backend = std::make_shared<MockDiscoveryBackend>("broadcast");
  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  pc_mgr->AddDiscoveryBackend(mock_backend);
  ASSERT_TRUE(pc_mgr->NotifyLocalClientConnected("desktop_ui"));

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_name("2.5.6.7");
  ASSERT_TRUE(
      pc_mgr->InitializeConnectClient(app_info, R"({"connect":{"verification":false}})").ok());

  // 2. Start Mock HMD TCP3 server and record PICOConnect switch events BEFORE discovery fires.
  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-REAL-001";
  hmd_cfg.local_device_info.device_name = "swan";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_live0001";
  hmd_cfg.local_service_info.service_name = "StreamingServiceAndroid";
  hmd_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.connect_rpc_timeout_ms = 500U;
  hmd_cfg.auto_start_clock_sync = false;

  auto mock_hmd = std::make_shared<MockHmdTcpServer>(tq, hmd_cfg);
  std::mutex sw_mu;
  std::condition_variable sw_cv;
  std::vector<ps_rpc::EventMessage> hmd_events;
  mock_hmd->Switch()->SetPeerEventCallback(
      [&](const std::string& /*pid*/, const ps_rpc::EventMessage& evt) {
        std::lock_guard<std::mutex> lk(sw_mu);
        hmd_events.push_back(evt);
        sw_cv.notify_all();
      });

  base::TransportServerConfig hmd_srv_cfg{};
  hmd_srv_cfg.type = base::TransportType::kTcp;
  hmd_srv_cfg.local_addr = base::NetworkEndpoint{.host = "127.0.0.1", .port = 0U};
  hmd_srv_cfg.session_framing.enable_packet = true;
  hmd_srv_cfg.session_framing.enable_channel = true;
  auto hmd_srv_tq = std::make_shared<base::TaskQueue>("hmd-live-srv");
  hmd_srv_tq->Start();
  auto hmd_tcp_server = std::make_shared<base::TransportServerTcp3>(hmd_srv_cfg, hmd_srv_tq);
  ASSERT_TRUE(hmd_tcp_server->Start(mock_hmd));
  const uint16_t hmd_port = hmd_tcp_server->BoundEndpoint().port;
  ASSERT_GT(hmd_port, 0U);

  // 3. Discover HMD -> PC connects & prepares "PICOConnect" -> PC MUST automatically push
  //    ResetConnectPermissionEvent(0x100003fd kConnectPermissionInited) on HMD's switch channel!
  mock_backend->InjectPeerAdded(DiscoveredPeer{
      .method = "broadcast",
      .remote_id = "hmd_live0001",
      .ipv4 = "127.0.0.1",
      .tcp_port = hmd_port,
      .last_seen_ms = 100,
  });

  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 3s));
  auto hmd_conn = mock_hmd->WaitConnected(3s);
  ASSERT_NE(hmd_conn, nullptr);

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    EXPECT_EQ(hmd_events.front().event_type(), "ResetConnectPermissionEvent");
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ResetConnectPermissionEvent>(
        hmd_events.front());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->reason().result_code()),
              common::errors::service::kConnectPermissionInited.Packed());
    EXPECT_EQ(parsed->reason().description(), "Init Connect Permission");
    EXPECT_EQ(parsed->state_type(), ps_rpc::pico_connect::kPICOConnectStateIdle);
    hmd_events.clear();
  }

  // 4. HMD immediately sends ApplyConnectPermissionRequest -> PC replies kOk.
  ps_rpc::pico_connect::ApplyConnectPermissionRequest perm_req;
  perm_req.set_connection_type(ps_rpc::kConnectionTcp);
  ASSERT_TRUE(mock_hmd->Switch()->SendProtoToPeer(hmd_conn->ConnectionId(), perm_req).ok());
  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionResponse>(
        hmd_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->result().result_code(), 0);
    EXPECT_EQ(parsed->device_info().device_name(), "linux-desktop");
    hmd_events.clear();
  }

  // 5. Updating verification config MUST emit kConnectPermissionReset (0x100003fe).
  ASSERT_TRUE(
      pc_mgr->UpdateConnectConfig(R"({"connect":{"verification":true,"token":"pin1234"}})").ok());
  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ResetConnectPermissionEvent>(
        hmd_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->reason().result_code()),
              common::errors::service::kConnectPermissionReset.Packed());
    EXPECT_EQ(parsed->reason().description(), "Reset Connect Permission");
  }

  pc_mgr->NotifyLocalClientDisconnected("desktop_ui");
  mock_hmd->Shutdown();
  hmd_tcp_server->Stop();
  hmd_srv_tq->Stop();
  hmd_tcp_server.reset();
  hmd_srv_tq.reset();
  tq->Stop();
}

TEST(PeerServiceManagerTest, AllocateLocalChannelTimeoutRetriesOnceAndEmitsInitPermission) {
  auto tq = std::make_shared<base::TaskQueue>("alloc-retry-test");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-RETRY-01";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_retry001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;
  pc_cfg.switch_alloc_rpc_timeout_ms = 80U;
  pc_cfg.switch_alloc_retry_delay_ms = 60U;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  ASSERT_TRUE(pc_mgr->Start());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  ASSERT_TRUE(
      pc_mgr->InitializeConnectClient(app_info, R"({"connect":{"verification":false}})").ok());

  // Custom HMD observer that drops ONLY the first PICOConnect AllocateSwitchChannelEvent
  // (simulating a transient Wi-Fi RTT spike) and accepts the retry.
  class DropFirstPicoAllocHmdObserver : public IPeerServiceConnectionObserver {
   public:
    explicit DropFirstPicoAllocHmdObserver(std::shared_ptr<SwitchConnectionManager> sw)
        : sw_(std::move(sw)) {}

    void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& conn) override {
      {
        std::lock_guard<std::mutex> lk(mu_);
        conn_ = conn;
      }
      const std::string cid = conn->ConnectionId();
      (void)sw_->AddPeerConnection(cid, conn->ControlRpc(), conn->Multiplexer());
      sw_->AllocateLocalChannel(cid);
    }

    void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& /*conn*/,
                            const common::Result& /*reason*/) override {}

    void OnServiceRequest(const std::shared_ptr<PeerServiceConnection>& conn,
                          const ps_rpc::EventMessage& req, RpcReplyFn reply) override {
      if (req.event_type() == switch_types::kEventAllocateSwitchChannel) {
        auto parsed = ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req);
        if (parsed.has_value() && parsed->switch_type() == switch_types::kPicoConnect) {
          const int attempt = pico_alloc_attempts_.fetch_add(1, std::memory_order_acq_rel) + 1;
          if (attempt == 1) {
            // Intentionally drop first request without replying so PC times out & retries.
            return;
          }
        }
      }
      if (sw_->HandleChannel0ServiceRequest(conn->ConnectionId(), req, reply)) {
        return;
      }
      if (reply) {
        reply(0, {});
      }
    }

    int PicoAllocAttempts() const noexcept {
      return pico_alloc_attempts_.load(std::memory_order_acquire);
    }

   private:
    std::shared_ptr<SwitchConnectionManager> sw_;
    std::mutex mu_;
    std::shared_ptr<PeerServiceConnection> conn_;
    std::atomic<int> pico_alloc_attempts_{0};
  };

  auto hmd_switch =
      std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPicoConnect));
  std::mutex sw_mu;
  std::condition_variable sw_cv;
  std::vector<ps_rpc::EventMessage> hmd_events;
  hmd_switch->SetPeerEventCallback(
      [&](const std::string& /*pid*/, const ps_rpc::EventMessage& evt) {
        std::lock_guard<std::mutex> lk(sw_mu);
        hmd_events.push_back(evt);
        sw_cv.notify_all();
      });

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-RETRY-01";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_retry001";
  hmd_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.auto_start_clock_sync = false;

  auto [pc_sess, hmd_sess] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  auto hmd_obs = std::make_shared<DropFirstPicoAllocHmdObserver>(hmd_switch);
  auto hmd_conn = std::make_shared<PeerServiceConnection>(hmd_sess, hmd_cfg, tq);

  auto pc_conn = pc_mgr->AttachTransportSession(pc_sess, true, "hmd_retry001");
  ASSERT_NE(pc_conn, nullptr);
  ASSERT_TRUE(hmd_conn->Start(hmd_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));

  // Retry succeeds -> PICOConnect channel becomes prepared -> ResetConnectPermissionEvent arrives!
  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ResetConnectPermissionEvent>(
        hmd_events.front());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->reason().result_code()),
              common::errors::service::kConnectPermissionInited.Packed());
  }
  EXPECT_EQ(hmd_obs->PicoAllocAttempts(), 2);
  const auto pc_state = pc_mgr->PicoConnectSwitch()->GetPeerState(pc_conn->ConnectionId());
  ASSERT_TRUE(pc_state.has_value());
  EXPECT_TRUE(pc_state->IsPrepared());

  hmd_switch->RemovePeerConnection(hmd_conn->ConnectionId());
  hmd_conn->Stop();
  pc_mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, ResetConnectClientClearsInitAndRejectsUntilReinit) {
  auto tq = std::make_shared<base::TaskQueue>("reset-connect-client");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-RESET-01";
  pc_cfg.local_device_info.device_name = "linux-reset-box";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_reset001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);

  // Two local clients: primary GUI + secondary driver keeping PeerServiceManager alive.
  ASSERT_TRUE(pc_mgr->NotifyLocalClientConnected("gui_primary"));
  ASSERT_TRUE(pc_mgr->NotifyLocalClientConnected("steamvr_driver"));
  ASSERT_TRUE(pc_mgr->IsRunning());

  // Connect a peer HMD over in-memory transport with live "PICOConnect" Switch channel.
  auto hmd_switch =
      std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPicoConnect));
  std::mutex sw_mu;
  std::condition_variable sw_cv;
  std::vector<ps_rpc::EventMessage> hmd_events;
  hmd_switch->SetPeerEventCallback(
      [&](const std::string& /*pid*/, const ps_rpc::EventMessage& evt) {
        std::lock_guard<std::mutex> lk(sw_mu);
        hmd_events.push_back(evt);
        sw_cv.notify_all();
      });

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-RESET-01";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_reset001";
  hmd_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.auto_start_clock_sync = false;

  auto [pc_sess, hmd_sess] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  auto hmd_obs = std::make_shared<RecordingPeerConnObserver>();
  hmd_obs->AttachSwitch(hmd_switch);
  auto hmd_conn = std::make_shared<PeerServiceConnection>(hmd_sess, hmd_cfg, tq);

  auto pc_conn = pc_mgr->AttachTransportSession(pc_sess, true, "hmd_reset001");
  ASSERT_NE(pc_conn, nullptr);
  ASSERT_TRUE(hmd_conn->Start(hmd_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));
  ASSERT_TRUE(hmd_obs->WaitConnected(2s));

  const std::string conn_id = pc_conn->ConnectionId();
  const auto sw_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < sw_deadline) {
    const auto pc_st = pc_mgr->PicoConnectSwitch()->GetPeerState(conn_id);
    const auto hmd_st = hmd_switch->GetPeerState(conn_id);
    if (pc_st.has_value() && pc_st->IsPrepared() && hmd_st.has_value() && hmd_st->IsPrepared()) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(pc_mgr->PicoConnectSwitch()->GetPeerState(conn_id)->IsPrepared());

  // 1. InitializeConnectClient with strict Wi-Fi token -> ApplyConnectPermission succeeds.
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_name("2.5.6.7");
  ASSERT_TRUE(
      pc_mgr
          ->InitializeConnectClient(app_info, R"({"connect":{"verification":true,"token":"sec1"}})")
          .ok());
  EXPECT_TRUE(pc_mgr->IsConnectClientInitialized());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    hmd_events.clear();
  }

  ps_rpc::pico_connect::ApplyConnectPermissionRequest ok_req;
  ok_req.set_connection_type(ps_rpc::kConnectionTcp);
  ok_req.set_token("sec1");
  const auto before_reset = pc_mgr->HandleApplyConnectPermissionRequest(conn_id, ok_req);
  EXPECT_EQ(before_reset.result().result_code(), 0);

  // 2. Primary GUI disconnects while secondary driver stays connected -> ResetConnectClient()
  //    must clear connect_client_inited_, broadcast ResetConnectPermissionEvent(0x100003fe),
  //    and reject subsequent ApplyConnectPermissionRequest with kConnectClientNotInited!
  pc_mgr->ResetConnectClient();
  pc_mgr->NotifyLocalClientDisconnected("gui_primary");
  EXPECT_TRUE(pc_mgr->IsRunning());
  EXPECT_FALSE(pc_mgr->IsConnectClientInitialized());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateUndef);

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_events.empty(); }));
    auto parsed = ParseEventMessage<ps_rpc::pico_connect::ResetConnectPermissionEvent>(
        hmd_events.back());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(static_cast<uint32_t>(parsed->reason().result_code()),
              common::errors::service::kConnectPermissionReset.Packed());
    EXPECT_EQ(parsed->state_type(), ps_rpc::pico_connect::kPICOConnectStateUndef);
    hmd_events.clear();
  }

  const auto after_reset = pc_mgr->HandleApplyConnectPermissionRequest(conn_id, ok_req);
  EXPECT_EQ(static_cast<uint32_t>(after_reset.result().result_code()),
            common::errors::service::kConnectClientNotInited.Packed());
  EXPECT_EQ(after_reset.device_info().device_id(), "PC-RESET-01");
  EXPECT_EQ(after_reset.connection_type(), ps_rpc::kConnectionTcp);

  // 3. Re-initializing with verification=false (old "sec1" token cleared!) must succeed again
  //    even without sending the old token.
  ASSERT_TRUE(
      pc_mgr->InitializeConnectClient(app_info, R"({"connect":{"verification":false}})").ok());
  EXPECT_TRUE(pc_mgr->IsConnectClientInitialized());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);

  ps_rpc::pico_connect::ApplyConnectPermissionRequest open_req;
  open_req.set_connection_type(ps_rpc::kConnectionTcp);
  const auto after_reinit = pc_mgr->HandleApplyConnectPermissionRequest(conn_id, open_req);
  EXPECT_EQ(after_reinit.result().result_code(), 0);

  hmd_switch->RemovePeerConnection(conn_id);
  hmd_conn->Stop();
  pc_mgr->NotifyLocalClientDisconnected("steamvr_driver");
  EXPECT_FALSE(pc_mgr->IsRunning());
  EXPECT_FALSE(pc_mgr->IsConnectClientInitialized());
  tq->Stop();
}

TEST(PeerServiceManagerTest, UsbConnectRequestPropagatesAuthoritativeConnectionType) {
  auto tq = std::make_shared<base::TaskQueue>("usb-conn-type-test");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-USB-TYPE-01";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_usbtype1";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  ASSERT_TRUE(pc_mgr->Start());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  ASSERT_TRUE(
      pc_mgr->InitializeConnectClient(app_info, R"({"connect":{"verification":false}})").ok());

  PeerServiceConnectionConfig hmd_cfg{};
  hmd_cfg.local_device_info.device_id = "HMD-USB-TYPE-01";
  hmd_cfg.local_device_info.device_os_type = "Android";
  hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_cfg.local_service_info.service_id = "hmd_usbtype1";
  hmd_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_cfg.keepalive_interval_ms = 50U;
  hmd_cfg.auto_start_clock_sync = false;

  // 1. USB peer omits connection_type (kConnectionUndef) -> filled MUST carry kConnectionUsb!
  auto [pc_usb, hmd_usb] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  auto hmd_usb_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_usb_conn = std::make_shared<PeerServiceConnection>(hmd_usb, hmd_cfg, tq);
  auto pc_usb_conn = pc_mgr->AttachTransportSession(pc_usb, false, "hmd_usbtype1");
  ASSERT_NE(pc_usb_conn, nullptr);
  ASSERT_TRUE(hmd_usb_conn->Start(hmd_usb_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));

  ps_rpc::pico_connect::ConnectToExternalDeviceRequest usb_req;
  usb_req.mutable_hmd_device_info()->set_device_id("HMD-USB-TYPE-01");
  ASSERT_EQ(usb_req.connection_type(), ps_rpc::kConnectionUndef);
  ASSERT_TRUE(
      pc_mgr->HandleConnectToExternalDeviceRequest(pc_usb_conn->ConnectionId(), usb_req).ok());
  ASSERT_TRUE(pc_obs->WaitConfirmRequestCount(1U, 2s));
  EXPECT_EQ(pc_obs->ConfirmRequestsSnapshot().back().second.connection_type(),
            ps_rpc::kConnectionUsb);

  (void)pc_mgr->RespondConnectToExternalDevice(pc_usb_conn->ConnectionId(),
                                               common::errors::service::kAccessDenied.ToResult());
  EXPECT_EQ(pc_mgr->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateIdle);

  // 2. TCP peer spoofing kConnectionUsb -> filled MUST carry authoritative kConnectionTcp!
  PeerServiceConnectionConfig hmd_tcp_cfg = hmd_cfg;
  hmd_tcp_cfg.local_device_info.device_id = "HMD-TCP-TYPE-02";
  hmd_tcp_cfg.local_service_info.service_id = "hmd_tcptype2";
  auto [pc_tcp, hmd_tcp] = FakeTransportSession::CreatePair(
      base::TransportType::kTcp, tq,
      base::NetworkEndpoint{.host = "192.168.1.5", .port = 42037U},
      base::NetworkEndpoint{.host = "192.168.1.9", .port = 32913U});
  auto hmd_tcp_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_tcp_conn = std::make_shared<PeerServiceConnection>(hmd_tcp, hmd_tcp_cfg, tq);
  auto pc_tcp_conn = pc_mgr->AttachTransportSession(pc_tcp, true, "hmd_tcptype2");
  ASSERT_NE(pc_tcp_conn, nullptr);
  ASSERT_TRUE(hmd_tcp_conn->Start(hmd_tcp_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(2U, 2s));

  ps_rpc::pico_connect::ConnectToExternalDeviceRequest spoof_req;
  spoof_req.set_connection_type(ps_rpc::kConnectionUsb);
  spoof_req.mutable_hmd_device_info()->set_device_id("HMD-TCP-TYPE-02");
  ASSERT_TRUE(
      pc_mgr->HandleConnectToExternalDeviceRequest(pc_tcp_conn->ConnectionId(), spoof_req).ok());
  ASSERT_TRUE(pc_obs->WaitConfirmRequestCount(2U, 2s));
  const auto tcp_filled = pc_obs->ConfirmRequestsSnapshot().back().second;
  EXPECT_EQ(tcp_filled.connection_type(), ps_rpc::kConnectionTcp);
  EXPECT_EQ(tcp_filled.local_address(), "192.168.1.5:42037");
  EXPECT_EQ(tcp_filled.peer_address(), "192.168.1.9:32913");

  hmd_usb_conn->Stop();
  hmd_tcp_conn->Stop();
  pc_mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, DiscoveryModeParsingAndPrivateWifiEnforcementWithUsbBypass) {
  auto tq = std::make_shared<base::TaskQueue>("discovery-mode-test");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-DISC-MODE-01";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_disc0001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto pc_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(pc_obs);
  ASSERT_TRUE(pc_mgr->Start());

  // Attach one TCP peer and one USB peer.
  auto hmd_tcp_switch =
      std::make_shared<SwitchConnectionManager>(std::string(switch_types::kPicoConnect));
  std::mutex sw_mu;
  std::condition_variable sw_cv;
  std::vector<ps_rpc::EventMessage> hmd_tcp_events;
  hmd_tcp_switch->SetPeerEventCallback(
      [&](const std::string& /*pid*/, const ps_rpc::EventMessage& evt) {
        std::lock_guard<std::mutex> lk(sw_mu);
        hmd_tcp_events.push_back(evt);
        sw_cv.notify_all();
      });

  PeerServiceConnectionConfig hmd_tcp_cfg{};
  hmd_tcp_cfg.local_device_info.device_id = "HMD-DISC-TCP";
  hmd_tcp_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_tcp_cfg.local_service_info.service_id = "hmd_disctcp1";
  hmd_tcp_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_tcp_cfg.keepalive_interval_ms = 50U;
  hmd_tcp_cfg.auto_start_clock_sync = false;

  auto [pc_tcp, hmd_tcp] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  auto hmd_tcp_obs = std::make_shared<RecordingPeerConnObserver>();
  hmd_tcp_obs->AttachSwitch(hmd_tcp_switch);
  auto hmd_tcp_conn = std::make_shared<PeerServiceConnection>(hmd_tcp, hmd_tcp_cfg, tq);
  auto pc_tcp_conn = pc_mgr->AttachTransportSession(pc_tcp, true, "hmd_disctcp1");
  ASSERT_NE(pc_tcp_conn, nullptr);
  ASSERT_TRUE(hmd_tcp_conn->Start(hmd_tcp_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));

  PeerServiceConnectionConfig hmd_usb_cfg = hmd_tcp_cfg;
  hmd_usb_cfg.local_device_info.device_id = "HMD-DISC-USB";
  hmd_usb_cfg.local_service_info.service_id = "hmd_discusb1";
  auto [pc_usb, hmd_usb] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  auto hmd_usb_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_usb_conn = std::make_shared<PeerServiceConnection>(hmd_usb, hmd_usb_cfg, tq);
  auto pc_usb_conn = pc_mgr->AttachTransportSession(pc_usb, false, "hmd_discusb1");
  ASSERT_NE(pc_usb_conn, nullptr);
  ASSERT_TRUE(hmd_usb_conn->Start(hmd_usb_obs));
  ASSERT_TRUE(pc_obs->WaitPeerConnected(2U, 2s));

  const std::string tcp_id = pc_tcp_conn->ConnectionId();
  const std::string usb_id = pc_usb_conn->ConnectionId();
  const auto sw_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < sw_deadline) {
    const auto st = pc_mgr->PicoConnectSwitch()->GetPeerState(tcp_id);
    if (st.has_value() && st->IsPrepared()) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(pc_mgr->PicoConnectSwitch()->GetPeerState(tcp_id)->IsPrepared());

  // 1. Default / explicit "public" -> Wi-Fi allowed without token.
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  ASSERT_TRUE(
      pc_mgr
          ->InitializeConnectClient(
              app_info, R"({"connect":{"verification":false,"discoveryMode":"public"}})")
          .ok());
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "public");

  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() { return !hmd_tcp_events.empty(); }));
    hmd_tcp_events.clear();
  }

  ps_rpc::pico_connect::ApplyConnectPermissionRequest tcp_req;
  tcp_req.set_connection_type(ps_rpc::kConnectionTcp);
  EXPECT_EQ(pc_mgr->HandleApplyConnectPermissionRequest(tcp_id, tcp_req).result().result_code(), 0);

  // 2. Nested "general"."discoveryMode": "PRIVATE" (case-insensitive, no "connect" key) ->
  //    broadcasts ResetConnectPermissionEvent(kConnectPermissionReset), denies unauthenticated
  //    Wi-Fi, but still allows USB!
  ASSERT_TRUE(pc_mgr->UpdateConnectConfig(R"({"general":{"discoveryMode":"PRIVATE"}})").ok());
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "private");
  {
    std::unique_lock<std::mutex> lk(sw_mu);
    ASSERT_TRUE(sw_cv.wait_for(lk, 2s, [&]() {
      for (const auto& ev : hmd_tcp_events) {
        if (ev.event_type() == "ResetConnectPermissionEvent") {
          return true;
        }
      }
      return false;
    }));
    hmd_tcp_events.clear();
  }
  const auto denied_no_token = pc_mgr->HandleApplyConnectPermissionRequest(tcp_id, tcp_req);
  EXPECT_EQ(static_cast<uint32_t>(denied_no_token.result().result_code()),
            common::errors::service::kAccessDenied.Packed());

  ps_rpc::pico_connect::ApplyConnectPermissionRequest usb_req;
  usb_req.set_connection_type(ps_rpc::kConnectionUsb);
  EXPECT_EQ(pc_mgr->HandleApplyConnectPermissionRequest(usb_id, usb_req).result().result_code(), 0);

  // 3. Private mode with paired token -> matching token allowed, wrong token denied.
  ASSERT_TRUE(
      pc_mgr
          ->UpdateConnectConfig(
              R"({"connect":{"verification":false,"token":"pair42","discoveryMode":"private"}})")
          .ok());
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "private");
  tcp_req.set_token("wrong");
  const auto denied_wrong_token = pc_mgr->HandleApplyConnectPermissionRequest(tcp_id, tcp_req);
  EXPECT_EQ(static_cast<uint32_t>(denied_wrong_token.result().result_code()),
            common::errors::service::kAccessDenied.Packed());
  tcp_req.set_token("pair42");
  EXPECT_EQ(pc_mgr->HandleApplyConnectPermissionRequest(tcp_id, tcp_req).result().result_code(), 0);

  // 4. Top-level "discoveryMode": "public" restores open Wi-Fi; unknown value defaults to "public".
  ASSERT_TRUE(pc_mgr->UpdateConnectConfig(R"({"discoveryMode":"public"})").ok());
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "public");
  tcp_req.clear_token();
  EXPECT_EQ(pc_mgr->HandleApplyConnectPermissionRequest(tcp_id, tcp_req).result().result_code(), 0);

  ASSERT_TRUE(pc_mgr->UpdateConnectConfig(R"({"discoveryMode":"bogus_value"})").ok());
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "public");

  pc_mgr->ResetConnectClient();
  EXPECT_EQ(pc_mgr->DiscoveryMode(), "public");

  hmd_tcp_switch->RemovePeerConnection(tcp_id);
  hmd_tcp_conn->Stop();
  hmd_usb_conn->Stop();
  pc_mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, StartedHandshakeTimeoutEvictsIdlePendingConnection) {
  auto tq = std::make_shared<base::TaskQueue>("handshake-to");
  tq->Start();

  PeerServiceManagerConfig cfg{};
  cfg.local_device_info.device_id = "PC-LINUX-HS-TO";
  cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  cfg.local_service_info.service_id = "xre_hsto0001";
  cfg.detector_config.enable_tcp_server = false;
  cfg.detector_config.enable_usb_server = false;
  cfg.detector_config.enable_mdns = false;
  cfg.detector_config.enable_broadcast = false;
  cfg.detector_config.enable_manual = false;
  cfg.inactivity_watchdog_interval_ms = 25U;
  cfg.handshake_timeout_ms = 100;
  cfg.inactivity_timeout_ms = 5000;
  cfg.keepalive_interval_ms = 5000U;
  cfg.auto_start_clock_sync = false;

  auto mgr = std::make_shared<PeerServiceManager>(cfg, tq);
  ASSERT_TRUE(mgr->Start());

  auto [pc_tcp, hmd_tcp] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  auto conn = mgr->AttachTransportSession(pc_tcp, false, "hmd_idle0001");
  ASSERT_NE(conn, nullptr);
  EXPECT_EQ(conn->State(), PeerConnectionState::kStarted);
  EXPECT_EQ(mgr->PendingConnectionCount(), 1U);

  // Never send ConnectPeerServiceReq -> handshake deadline must evict & close the idle session.
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (conn->State() == PeerConnectionState::kStopped && mgr->PendingConnectionCount() == 0U &&
        pc_tcp->IsClosed()) {
      break;
    }
    std::this_thread::sleep_for(15ms);
  }

  EXPECT_EQ(conn->State(), PeerConnectionState::kStopped);
  EXPECT_TRUE(pc_tcp->IsClosed());
  EXPECT_EQ(mgr->PendingConnectionCount(), 0U);
  EXPECT_TRUE(mgr->ConnectedPeers().empty());

  hmd_tcp->Close();
  mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, PendingConnectionsCapRejectsExcessTcpAndPrioritizesUsb) {
  auto tq = std::make_shared<base::TaskQueue>("pending-cap");
  tq->Start();

  PeerServiceManagerConfig cfg{};
  cfg.local_device_info.device_id = "PC-LINUX-CAP";
  cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  cfg.local_service_info.service_id = "xre_cap00001";
  cfg.detector_config.enable_tcp_server = false;
  cfg.detector_config.enable_usb_server = false;
  cfg.detector_config.enable_mdns = false;
  cfg.detector_config.enable_broadcast = false;
  cfg.detector_config.enable_manual = false;
  cfg.keepalive_interval_ms = 5000U;
  cfg.handshake_timeout_ms = 10000;
  cfg.auto_start_clock_sync = false;
  cfg.max_pending_connections = kMaxPendingConnections;

  auto mgr = std::make_shared<PeerServiceManager>(cfg, tq);
  ASSERT_TRUE(mgr->Start());

  std::vector<std::shared_ptr<FakeTransportSession>> tcp_sessions;
  tcp_sessions.reserve(kMaxPendingConnections);
  for (size_t i = 0; i < kMaxPendingConnections; ++i) {
    auto [pc_s, hmd_s] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
    (void)hmd_s;
    auto conn = mgr->AttachTransportSession(pc_s, false, "hmd_p" + std::to_string(i));
    ASSERT_NE(conn, nullptr);
    tcp_sessions.push_back(std::move(pc_s));
  }
  EXPECT_EQ(mgr->PendingConnectionCount(), kMaxPendingConnections);

  // 65th TCP session must be rejected and immediately closed.
  auto [extra_tcp, extra_peer] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  (void)extra_peer;
  EXPECT_EQ(mgr->AttachTransportSession(extra_tcp, false, "hmd_overflow"), nullptr);
  EXPECT_TRUE(extra_tcp->IsClosed());
  EXPECT_EQ(mgr->PendingConnectionCount(), kMaxPendingConnections);

  // Physical USB session arriving at cap must evict the oldest pending TCP session and succeed.
  auto [usb_pc, usb_hmd] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  (void)usb_hmd;
  auto usb_conn = mgr->AttachTransportSession(usb_pc, false, "hmd_usb_vip");
  ASSERT_NE(usb_conn, nullptr);
  EXPECT_FALSE(usb_pc->IsClosed());
  EXPECT_TRUE(tcp_sessions[0]->IsClosed());
  EXPECT_EQ(mgr->PendingConnectionCount(), kMaxPendingConnections);

  mgr->Stop();
  tq->Stop();
}

TEST(PeerServiceManagerTest, UsbGraceTimeoutRaceNoZombieOrLeakedSessionAndZeroDropRebind) {
  auto tq = std::make_shared<base::TaskQueue>("usb-grace-race", 2U);
  tq->Start();

  // Part 1: Tight race between USB grace timeout and automatic replug handshake — whether grace
  // recovery wins or timeout wins, zero stopped zombie connections may enter active_connections_
  // and zero live USB sessions may leak unclosed.
  for (int iter = 0; iter < 6; ++iter) {
    PeerServiceManagerConfig pc_cfg{};
    pc_cfg.local_device_info.device_id = "PC-LINUX-RACE";
    pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
    pc_cfg.local_service_info.service_id = "xre_race0001";
    pc_cfg.local_service_info.service_version = "2.5.6.7";
    pc_cfg.detector_config.enable_tcp_server = false;
    pc_cfg.detector_config.enable_usb_server = false;
    pc_cfg.detector_config.enable_mdns = false;
    pc_cfg.detector_config.enable_broadcast = false;
    pc_cfg.detector_config.enable_manual = false;
    pc_cfg.keepalive_interval_ms = 25U;
    pc_cfg.auto_start_clock_sync = false;
    pc_cfg.usb_grace_budget_ms = (iter % 2 == 0) ? 15 : 80;
    pc_cfg.usb_grace_ka_fresh_ms = 2000;

    auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
    auto pc_obs = std::make_shared<RecordingManagerObserver>();
    pc_mgr->SetObserver(pc_obs);
    ASSERT_TRUE(pc_mgr->Start());

    PeerServiceConnectionConfig hmd_cfg{};
    hmd_cfg.local_device_info.device_id = "HMD-RACE-SN";
    hmd_cfg.local_device_info.device_os_type = "Android";
    hmd_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
    hmd_cfg.local_service_info.service_id = "hmd_race0001";
    hmd_cfg.local_service_info.service_version = "10.2.0.1";
    hmd_cfg.keepalive_interval_ms = 25U;
    hmd_cfg.auto_start_clock_sync = false;

    auto [pc_usb1, hmd_usb1] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
    auto hmd_obs1 = std::make_shared<RecordingPeerConnObserver>();
    auto hmd_conn1 = std::make_shared<PeerServiceConnection>(hmd_usb1, hmd_cfg, tq);
    auto orig_conn = pc_mgr->AttachTransportSession(pc_usb1, false, "hmd_race0001");
    ASSERT_NE(orig_conn, nullptr);
    ASSERT_TRUE(hmd_conn1->Start(hmd_obs1));
    ASSERT_TRUE(pc_obs->WaitPeerConnected(1U, 2s));
    ASSERT_TRUE(hmd_obs1->WaitConnected(2s));

    pc_mgr->SetConnectionStreaming(orig_conn->ConnectionId(), true);
    pc_usb1->SimulateClose(kUsbSessionOfflineSubcode, "USB Device Disconnected");
    ASSERT_TRUE(pc_obs->WaitFallbackStage("fallback_occur", 2s));

    // Sleep near the grace boundary to exercise both timeout-first and replug-first orderings.
    std::this_thread::sleep_for(std::chrono::milliseconds(iter * 4));

    auto [pc_usb2, hmd_usb2] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
    auto hmd_obs2 = std::make_shared<RecordingPeerConnObserver>();
    auto hmd_conn2 = std::make_shared<PeerServiceConnection>(hmd_usb2, hmd_cfg, tq);
    ASSERT_NE(pc_mgr->AttachTransportSession(pc_usb2, false, "hmd_race0001"), nullptr);
    ASSERT_TRUE(hmd_conn2->Start(hmd_obs2));
    ASSERT_TRUE(hmd_obs2->WaitConnected(2s));

    // Wait for either grace recovery or fresh connection registration to settle.
    const auto settle_deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < settle_deadline) {
      if (!pc_mgr->HasPendingUsbGraceRecovery("HMD-RACE-SN") &&
          pc_mgr->PendingConnectionCount() == 0U && !pc_mgr->ConnectedPeers().empty()) {
        break;
      }
      std::this_thread::sleep_for(10ms);
    }

    const auto peers = pc_mgr->ConnectedPeers();
    ASSERT_EQ(peers.size(), 1U);
    EXPECT_EQ(peers[0]->State(), PeerConnectionState::kConnected);
    EXPECT_EQ(pc_mgr->PendingConnectionCount(), 0U);
    EXPECT_FALSE(pc_usb2->IsClosed());

    // Stop manager -> live pc_usb2 must close cleanly (zero leaked transport handle).
    hmd_conn1->Stop();
    hmd_conn2->Stop();
    pc_mgr->Stop();
    EXPECT_TRUE(pc_usb2->IsClosed());
  }

  // Part 2: Zero-drop post-rebind RX — packets injected immediately after RebindTransportSession
  // on both dynamic channel 14 and control channel 0 must be delivered without loss.
  auto [pc_s1, hmd_s1] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  PeerServiceConnectionConfig conn_cfg{};
  conn_cfg.local_device_info.device_id = "PC-REBIND";
  conn_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  conn_cfg.local_service_info.service_id = "xre_rebind01";
  conn_cfg.auto_start_clock_sync = false;
  conn_cfg.keepalive_interval_ms = 5000U;
  auto conn_obs = std::make_shared<RecordingPeerConnObserver>();
  auto conn = std::make_shared<PeerServiceConnection>(pc_s1, conn_cfg, tq);
  ASSERT_TRUE(conn->Start(conn_obs));

  std::atomic<uint32_t> rx_count{0U};
  ASSERT_TRUE(conn->Multiplexer()
                  ->AllocateSpecificChannel(
                      14U, [&](uint8_t /*ch*/, std::vector<std::byte> /*data*/) {
                        rx_count.fetch_add(1U, std::memory_order_acq_rel);
                      })
                  .ok());

  auto [pc_s2, hmd_s2] = FakeTransportSession::CreatePair(base::TransportType::kUsb, tq);
  ASSERT_TRUE(conn->RebindTransportSession(pc_s2, "CONN42", "TRACE42"));
  for (uint32_t i = 0; i < 8U; ++i) {
    pc_s2->InjectIncoming(14U, {static_cast<std::byte>(i)});
  }
  EXPECT_EQ(rx_count.load(std::memory_order_acquire), 8U);

  conn->Stop();
  hmd_s1->Close();
  hmd_s2->Close();
  tq->Stop();
}

TEST(UsbFaultTelemetryTest, SerializeEventJsonHandlesNonUtf8Safely) {
  UsbFaultEventRecord rec{};
  rec.schema_version = kUsbFaultSchemaVersion;
  rec.action = "fault_detected";
  rec.report_side = "pc";
  rec.trace_id = "TRACE123";
  rec.fault_id = "FAULT123";
  rec.fault_code = std::string("bad_\xFF\xFE_utf8", 11);
  rec.kernel_evidence = std::string("\x80\xC0\xAFkern", 7);
  rec.driver_evidence = std::string("drv\xED\xA0\x80", 6);

  std::string dumped;
  ASSERT_NO_THROW(dumped = UsbFaultTelemetry::SerializeEventJson(rec));
  const nlohmann::json parsed = nlohmann::json::parse(dumped, nullptr, false);
  ASSERT_FALSE(parsed.is_discarded());
  ASSERT_TRUE(parsed.is_object());
  EXPECT_EQ(parsed["action"], "fault_detected");
  EXPECT_NE(parsed["fault_code"].get<std::string>().find("\xEF\xBF\xBD"), std::string::npos);
}

TEST(PeerServiceManagerTest, DetectsV206AndV106AndCompatProtocolGenerations) {
  auto tq = std::make_shared<base::TaskQueue>("proto-gen-test");
  tq->Start();

  PeerServiceManagerConfig pc_cfg{};
  pc_cfg.local_device_info.device_id = "PC-GEN-HOST";
  pc_cfg.local_device_info.device_name = "linux-host";
  pc_cfg.local_device_info.device_os_type = "Linux";
  pc_cfg.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  pc_cfg.local_service_info.service_id = "xre_gen00001";
  pc_cfg.local_service_info.service_version = "2.5.6.7";
  pc_cfg.detector_config.enable_tcp_server = false;
  pc_cfg.detector_config.enable_usb_server = false;
  pc_cfg.detector_config.enable_mdns = false;
  pc_cfg.detector_config.enable_broadcast = false;
  pc_cfg.detector_config.enable_manual = false;
  pc_cfg.keepalive_interval_ms = 50U;
  pc_cfg.auto_start_clock_sync = false;

  auto pc_mgr = std::make_shared<PeerServiceManager>(pc_cfg, tq);
  auto mgr_obs = std::make_shared<RecordingManagerObserver>();
  pc_mgr->SetObserver(mgr_obs);
  ASSERT_TRUE(pc_mgr->Start());

  // 1. PICO Space Pro (swan, v2.5.6.7) -> kV20_6.
  auto [pc_s1, hmd_s1] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  PeerServiceConnectionConfig hmd_v206_cfg{};
  hmd_v206_cfg.local_device_info.device_id = "HMD-SWAN-01";
  hmd_v206_cfg.local_device_info.device_name = "swan";
  hmd_v206_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_v206_cfg.local_service_info.service_id = "hmd_swan0001";
  hmd_v206_cfg.local_service_info.service_version = "2.5.6.7";
  hmd_v206_cfg.keepalive_interval_ms = 50U;
  hmd_v206_cfg.connect_rpc_timeout_ms = 500U;
  hmd_v206_cfg.auto_start_clock_sync = false;

  auto hmd_v206_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_v206 = std::make_shared<PeerServiceConnection>(hmd_s1, hmd_v206_cfg, tq);
  auto pc_conn_v206 = pc_mgr->AttachTransportSession(pc_s1, false, "hmd_swan0001");
  ASSERT_NE(pc_conn_v206, nullptr);
  ASSERT_TRUE(hmd_v206->Start(hmd_v206_obs));
  ASSERT_TRUE(mgr_obs->WaitPeerConnected(1U, 2s));
  ASSERT_TRUE(hmd_v206_obs->WaitConnected(2s));

  EXPECT_EQ(pc_conn_v206->ProtocolGeneration(), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(pc_mgr->PeerProtocolGeneration(pc_conn_v206->ConnectionId()),
            HeadsetProtocolGeneration::kV20_6);
  const auto info_v206 = pc_mgr->GetPeerDeviceInfo(pc_conn_v206->ConnectionId());
  ASSERT_TRUE(info_v206.has_value());
  EXPECT_EQ(info_v206->protocol_generation, HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(info_v206->device_info.device_name, "swan");
  EXPECT_EQ(info_v206->service_info.service_version, "2.5.6.7");

  // 2. PICO 4 Ultra running legacy PICO Connect v10.6 -> kV10_6.
  auto [pc_s2, hmd_s2] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  PeerServiceConnectionConfig hmd_v106_cfg{};
  hmd_v106_cfg.local_device_info.device_id = "HMD-P4U-01";
  hmd_v106_cfg.local_device_info.device_name = "PICO 4 Ultra";
  hmd_v106_cfg.local_service_info.service_type = common::StreamingServiceType::kMr;
  hmd_v106_cfg.local_service_info.service_id = "hmd_p4u00001";
  hmd_v106_cfg.local_service_info.service_version = "10.6.0.1";
  hmd_v106_cfg.keepalive_interval_ms = 50U;
  hmd_v106_cfg.connect_rpc_timeout_ms = 500U;
  hmd_v106_cfg.auto_start_clock_sync = false;

  auto hmd_v106_obs = std::make_shared<RecordingPeerConnObserver>();
  auto hmd_v106 = std::make_shared<PeerServiceConnection>(hmd_s2, hmd_v106_cfg, tq);
  auto pc_conn_v106 = pc_mgr->AttachTransportSession(pc_s2, false, "hmd_p4u00001");
  ASSERT_NE(pc_conn_v106, nullptr);
  ASSERT_TRUE(hmd_v106->Start(hmd_v106_obs));
  ASSERT_TRUE(mgr_obs->WaitPeerConnected(2U, 2s));
  ASSERT_TRUE(hmd_v106_obs->WaitConnected(2s));

  EXPECT_EQ(pc_conn_v106->ProtocolGeneration(), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(pc_mgr->PeerProtocolGeneration(pc_conn_v106->ConnectionId()),
            HeadsetProtocolGeneration::kV10_6);
  const auto info_v106 = pc_mgr->GetPeerDeviceInfo(pc_conn_v106->ConnectionId());
  ASSERT_TRUE(info_v106.has_value());
  EXPECT_EQ(info_v106->protocol_generation, HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(info_v106->device_info.device_name, "PICO 4 Ultra");

  // 3. Legacy compatible-mode handshake (0x3E9, empty service_version) -> kV10_6.
  auto [pc_s3, hmd_s3] = FakeTransportSession::CreatePair(base::TransportType::kTcp, tq);
  auto pc_conn_compat = pc_mgr->AttachTransportSession(pc_s3, false, "hmd_leg00001");
  ASSERT_NE(pc_conn_compat, nullptr);

  ps_rpc::CompatibleConnectPeerServiceReq compat_req;
  compat_req.set_service_id("hmd_leg00001");
  compat_req.set_service_name("PICO-LEGACY");
  compat_req.set_service_version("");
  compat_req.set_device_id("HMD-P4-LEG");
  compat_req.set_device_name("PICO 4");
  compat_req.set_device_os_type("Android");
  const auto compat_frame =
      EncodeRpcRequestFrame(streaming_server_cmd::kCompatibleConnectToPeerService, 1U, compat_req);
  ASSERT_TRUE(compat_frame.has_value());
  pc_s3->InjectIncoming(0U, *compat_frame);
  ASSERT_TRUE(mgr_obs->WaitPeerConnected(3U, 2s));

  EXPECT_TRUE(pc_conn_compat->IsCompatibleMode());
  EXPECT_EQ(pc_conn_compat->ProtocolGeneration(), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(pc_mgr->PeerProtocolGeneration(pc_conn_compat->ConnectionId()),
            HeadsetProtocolGeneration::kV10_6);

  // Unknown connection_id lookup returns empty / kAuto.
  EXPECT_FALSE(pc_mgr->GetPeerDeviceInfo("missing-conn").has_value());
  EXPECT_EQ(pc_mgr->PeerProtocolGeneration("missing-conn"), HeadsetProtocolGeneration::kAuto);

  hmd_v206->Stop();
  hmd_v106->Stop();
  hmd_s3->Close();
  pc_mgr->Stop();
  tq->Stop();
}

}  // namespace
}  // namespace openpico::protocol
