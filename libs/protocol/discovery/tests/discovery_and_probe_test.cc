#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>

#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/discovery.h"
#include "openpico/protocol/manual_server.h"
#include "openpico/protocol/mdns_browser.h"
#include "openpico/protocol/service_detector.h"
#include "openpico/protocol/udp_probe_session.h"

#if defined(__SANITIZE_THREAD__)
extern "C" const char* __tsan_default_suppressions() {
  // Uninstrumented system GLib/GObject/GIO (libglib-2.0 / libgobject-2.0 / libgio-2.0) spawns an
  // internal 'gdbus' worker using uninstrumented g_mutex/g_rec_mutex during Avahi D-Bus I/O.
  return "called_from_lib:libglib-2.0.so.0\n"
         "called_from_lib:libgobject-2.0.so.0\n"
         "called_from_lib:libgio-2.0.so.0\n";
}
#endif

namespace openpico::protocol {
namespace {

using namespace std::chrono_literals;

class DummyTcpServerObserver : public base::ITransportServerObserver {
 public:
  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    std::lock_guard<std::mutex> lock(mutex_);
    accepted_.push_back(std::move(session));
    cv_.notify_all();
  }

  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  bool WaitForAcceptedCount(size_t target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return accepted_.size() >= target; });
  }

  void CloseAll() {
    std::vector<std::shared_ptr<base::ITransportSession>> to_close;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_close.swap(accepted_);
    }
    for (auto& session : to_close) {
      if (session != nullptr) {
        session->Close();
      }
    }
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<base::ITransportSession>> accepted_;
};

class RecordingDetectorObserver : public IServiceDetectorObserver {
 public:
  struct Established {
    std::shared_ptr<base::ITransportSession> session;
    bool outbound = false;
    std::string remote_id;
  };

  void OnTransportSessionEstablished(std::shared_ptr<base::ITransportSession> session,
                                     bool outbound, std::string_view remote_service_id) override {
    std::lock_guard<std::mutex> lock(mutex_);
    established_.push_back(Established{
        .session = std::move(session),
        .outbound = outbound,
        .remote_id = std::string(remote_service_id),
    });
    cv_.notify_all();
  }

  void OnServiceDiscoveryTrack(const ServiceDiscoveryTrackEvent& track) override {
    std::lock_guard<std::mutex> lock(mutex_);
    tracks_.push_back(track);
    cv_.notify_all();
  }

  bool WaitForEstablishedCount(size_t target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() { return established_.size() >= target; });
  }

  std::vector<Established> SnapshotEstablished() {
    std::lock_guard<std::mutex> lock(mutex_);
    return established_;
  }

  std::vector<ServiceDiscoveryTrackEvent> SnapshotTracks() {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracks_;
  }

  void CloseAll() {
    std::vector<Established> to_close;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_close = established_;
    }
    for (auto& item : to_close) {
      if (item.session != nullptr) {
        item.session->Close();
      }
    }
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<Established> established_;
  std::vector<ServiceDiscoveryTrackEvent> tracks_;
};

TEST(DiscoveryHelpersTest, GenerateServiceIdAndIpv4Validation) {
  const std::string hmd_id = GenerateServiceId(common::StreamingServiceType::kMr);
  EXPECT_EQ(hmd_id.size(), 12U);
  EXPECT_TRUE(hmd_id.starts_with("hmd_"));

  const std::string pc_id = GenerateServiceId(common::StreamingServiceType::kMrExternal);
  EXPECT_EQ(pc_id.size(), 12U);
  EXPECT_TRUE(pc_id.starts_with("xre_"));
  EXPECT_NE(hmd_id, pc_id);

  EXPECT_TRUE(IsValidIpv4Address("127.0.0.1"));
  EXPECT_TRUE(IsValidIpv4Address("192.168.10.42"));
  EXPECT_TRUE(IsValidIpv4Address("0.0.0.0"));
  EXPECT_FALSE(IsValidIpv4Address("::1"));
  EXPECT_FALSE(IsValidIpv4Address("fe80::1"));
  EXPECT_FALSE(IsValidIpv4Address("256.0.0.1"));
  EXPECT_FALSE(IsValidIpv4Address("pico.local"));
  EXPECT_FALSE(IsValidIpv4Address(""));
}

TEST(BroadcastServerTest, GoldenRawProtobufWireFormatAndFilters) {
  const std::vector<std::byte> wire = EncodeBroadcastMessage("hmd_12345678", 41234U);
  ASSERT_GT(wire.size(), kBroadcastPassword.size() + 2U);

  // Raw protobuf BroadcastMessage (zero magic/header): field 1 tag = 0x0A, length = 41 (0x29).
  EXPECT_EQ(std::to_integer<uint8_t>(wire[0]), 0x0AU);
  EXPECT_EQ(std::to_integer<uint8_t>(wire[1]), 41U);
  const std::string_view wire_pwd(reinterpret_cast<const char*>(wire.data() + 2), 41U);
  EXPECT_EQ(wire_pwd, kBroadcastPassword);

  const auto valid = DecodeAndValidateBroadcastMessage(wire, "xre_87654321");
  ASSERT_TRUE(valid.has_value());
  EXPECT_EQ(valid->password(), kBroadcastPassword);
  EXPECT_EQ(valid->id(), "hmd_12345678");
  EXPECT_EQ(valid->port(), 41234U);

  // Same 3-char prefix filter rejects own role ("hmd" vs "hmd", "xre" vs "xre").
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(wire, "hmd_99999999").has_value());
  const auto xre_wire = EncodeBroadcastMessage("xre_11111111", 40000U);
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(xre_wire, "xre_22222222").has_value());
  EXPECT_TRUE(DecodeAndValidateBroadcastMessage(xre_wire, "hmd_22222222").has_value());

  // Wrong password rejected.
  const auto bad_pwd = EncodeBroadcastMessage("hmd_12345678", 41234U, "wrong_password");
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(bad_pwd, "xre_87654321").has_value());

  // Zero port rejected.
  const auto zero_port = EncodeBroadcastMessage("hmd_12345678", 0U);
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(zero_port, "xre_87654321").has_value());

  // Port > 65535 rejected.
  ps_service::BroadcastMessage oversized_port_msg;
  oversized_port_msg.set_password(std::string(kBroadcastPassword));
  oversized_port_msg.set_id("hmd_12345678");
  oversized_port_msg.set_port(70000U);
  std::string raw_oversized;
  ASSERT_TRUE(oversized_port_msg.SerializeToString(&raw_oversized));
  std::vector<std::byte> oversized_bytes(raw_oversized.size());
  for (size_t i = 0; i < raw_oversized.size(); ++i) {
    oversized_bytes[i] = static_cast<std::byte>(raw_oversized[i]);
  }
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(oversized_bytes, "xre_87654321").has_value());
}

TEST(BroadcastServerTest, DeterministicPeerExpiryBoundary) {
  BroadcastServerConfig cfg{};
  cfg.bind_host = "127.0.0.1";
  cfg.port = 0U;
  cfg.enable_broadcast = false;
  cfg.target_host = "127.0.0.1";
  auto server = std::make_shared<BroadcastServer>(cfg);

  int added_events = 0;
  int removed_events = 0;
  ASSERT_TRUE(server->Start("xre_local001", 40000U,
                            [&](const DiscoveredPeer& peer, bool added) {
                              EXPECT_EQ(peer.remote_id, "hmd_peer0001");
                              if (added) {
                                ++added_events;
                              } else {
                                ++removed_events;
                              }
                            }));

  const auto wire = EncodeBroadcastMessage("hmd_peer0001", 41111U);
  server->ProcessDatagramAt(wire, "192.168.1.50", 1000);
  EXPECT_EQ(added_events, 1);
  EXPECT_EQ(server->SnapshotPeers().size(), 1U);

  // Elapsed == 1500 ms -> still alive (upstream expires at >= 1501 ms).
  server->ExpirePeersAt(2500);
  EXPECT_EQ(removed_events, 0);
  EXPECT_EQ(server->SnapshotPeers().size(), 1U);

  // Elapsed == 1501 ms -> expired.
  server->ExpirePeersAt(2501);
  EXPECT_EQ(removed_events, 1);
  EXPECT_TRUE(server->SnapshotPeers().empty());

  server->Stop();
}

TEST(BroadcastServerTest, Udp2LoopbackDiscoveryExchange) {
  auto tq = std::make_shared<base::TaskQueue>("bcast-test");
  tq->Start();

  BroadcastServerConfig cfg_b{};
  cfg_b.bind_host = "127.0.0.1";
  cfg_b.port = 0U;
  cfg_b.enable_broadcast = false;
  cfg_b.target_host = "127.0.0.1";
  cfg_b.target_port = 0U;
  cfg_b.tx_interval_ms = 50U;
  auto server_b = std::make_shared<BroadcastServer>(cfg_b, tq);

  std::mutex mu;
  std::condition_variable cv;
  DiscoveredPeer received_by_b{};
  bool got_b = false;

  ASSERT_TRUE(server_b->Start("hmd_peer0001", 42222U, [&](const DiscoveredPeer& peer, bool added) {
    if (added) {
      std::lock_guard<std::mutex> lock(mu);
      received_by_b = peer;
      got_b = true;
      cv.notify_all();
    }
  }));
  const uint16_t port_b = server_b->BoundPort();
  ASSERT_GT(port_b, 0U);

  BroadcastServerConfig cfg_a{};
  cfg_a.bind_host = "127.0.0.1";
  cfg_a.port = 0U;
  cfg_a.enable_broadcast = false;
  cfg_a.target_host = "127.0.0.1";
  cfg_a.target_port = port_b;
  cfg_a.tx_interval_ms = 50U;
  auto server_a = std::make_shared<BroadcastServer>(cfg_a, tq);
  ASSERT_TRUE(server_a->Start("xre_host0001", 43333U, nullptr));

  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, 2s, [&]() { return got_b; }));
  }
  EXPECT_EQ(received_by_b.method, "broadcast");
  EXPECT_EQ(received_by_b.remote_id, "xre_host0001");
  EXPECT_EQ(received_by_b.ipv4, "127.0.0.1");
  EXPECT_EQ(received_by_b.tcp_port, 43333U);

  server_a->Stop();
  server_b->Stop();
  tq->Stop();
}

TEST(BroadcastServerTest, DirectedBroadcastResolutionAndExplicitTargetWithBroadcastFlag) {
  const std::vector<std::string> local_bcasts = {
      "192.168.1.255", "10.0.0.255", "192.168.1.255", "255.255.255.255", "fe80::1", "",
  };
  const auto multi = ResolveBroadcastDestinations(true, "broadcast", local_bcasts);
  ASSERT_EQ(multi.size(), 3U);
  EXPECT_EQ(multi[0], "192.168.1.255");
  EXPECT_EQ(multi[1], "10.0.0.255");
  EXPECT_EQ(multi[2], "255.255.255.255");

  const auto from_empty = ResolveBroadcastDestinations(true, "", local_bcasts);
  ASSERT_EQ(from_empty.size(), 3U);
  EXPECT_EQ(from_empty[0], "192.168.1.255");
  EXPECT_EQ(from_empty[2], "255.255.255.255");

  const auto explicit_ip = ResolveBroadcastDestinations(true, "192.168.1.255", local_bcasts);
  ASSERT_EQ(explicit_ip.size(), 1U);
  EXPECT_EQ(explicit_ip[0], "192.168.1.255");

  const auto disabled_bcast = ResolveBroadcastDestinations(false, "broadcast", local_bcasts);
  ASSERT_EQ(disabled_bcast.size(), 1U);
  EXPECT_EQ(disabled_bcast[0], "broadcast");

  // Live UDP2 loopback check: enable_broadcast=true must preserve explicit destination IP.
  auto tq = std::make_shared<base::TaskQueue>("bcast-directed-test");
  tq->Start();

  BroadcastServerConfig cfg_rx{};
  cfg_rx.bind_host = "127.0.0.1";
  cfg_rx.port = 0U;
  cfg_rx.enable_broadcast = false;
  cfg_rx.target_host = "127.0.0.1";
  cfg_rx.tx_interval_ms = 200U;
  auto server_rx = std::make_shared<BroadcastServer>(cfg_rx, tq);

  std::mutex mu;
  std::condition_variable cv;
  DiscoveredPeer received{};
  bool got_peer = false;
  ASSERT_TRUE(server_rx->Start("hmd_dir00001", 42223U, [&](const DiscoveredPeer& peer, bool added) {
    if (added) {
      std::lock_guard<std::mutex> lock(mu);
      received = peer;
      got_peer = true;
      cv.notify_all();
    }
  }));
  const uint16_t rx_port = server_rx->BoundPort();
  ASSERT_GT(rx_port, 0U);

  BroadcastServerConfig cfg_tx{};
  cfg_tx.bind_host = "127.0.0.1";
  cfg_tx.port = 0U;
  cfg_tx.enable_broadcast = true;
  cfg_tx.target_host = "127.0.0.1";
  cfg_tx.target_port = rx_port;
  cfg_tx.tx_interval_ms = 50U;
  auto server_tx = std::make_shared<BroadcastServer>(cfg_tx, tq);
  ASSERT_TRUE(server_tx->Start("xre_dir00001", 43334U, nullptr));

  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, 2s, [&]() { return got_peer; }));
  }
  EXPECT_EQ(received.remote_id, "xre_dir00001");
  EXPECT_EQ(received.tcp_port, 43334U);

  server_tx->Stop();
  server_rx->Stop();
  tq->Stop();
}

TEST(ManualServerTest, ParseManualDetectLineValidation) {
  const auto ok1 = ParseManualDetectLine("hmd_abcd1234 45678\n");
  ASSERT_TRUE(ok1.has_value());
  EXPECT_EQ(ok1->service_id, "hmd_abcd1234");
  EXPECT_EQ(ok1->tcp_port, 45678U);

  const auto ok2 = ParseManualDetectLine("hmd_abcd1234 45678\r\n");
  ASSERT_TRUE(ok2.has_value());
  EXPECT_EQ(ok2->tcp_port, 45678U);

  const auto ok3 = ParseManualDetectLine("hmd_abcd1234   45678");
  ASSERT_TRUE(ok3.has_value());
  EXPECT_EQ(ok3->tcp_port, 45678U);

  EXPECT_FALSE(ParseManualDetectLine("").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_only").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_id 0").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_id 65536").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_id -1").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_id abc").has_value());
  EXPECT_FALSE(ParseManualDetectLine("hmd_id 1234 extra").has_value());
  EXPECT_FALSE(ParseManualDetectLine(std::string(kMaxManualLineBytes + 1U, 'a')).has_value());
}

TEST(ManualServerTest, TcpLoopbackDrainAndIdleTimeout) {
  ManualServerConfig cfg{};
  cfg.bind_host = "127.0.0.1";
  cfg.bind_port = 0U;
  cfg.read_timeout_ms = 200U;
  auto server = std::make_shared<ManualServer>(cfg);

  std::mutex mu;
  std::condition_variable cv;
  DiscoveredPeer discovered{};
  bool got_peer = false;

  ASSERT_TRUE(server->Start("xre_host0001", 40000U, [&](const DiscoveredPeer& peer, bool added) {
    if (added) {
      std::lock_guard<std::mutex> lock(mu);
      discovered = peer;
      got_peer = true;
      cv.notify_all();
    }
  }));
  const uint16_t manual_port = server->GetManualDetectPort();
  ASSERT_GT(manual_port, 0U);

  // Client 1 sends a valid "<service_id> <tcp_port>\n" line.
  {
    boost::asio::io_context ioc;
    boost::asio::ip::tcp::socket sock(ioc);
    boost::asio::ip::tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), manual_port);
    sock.connect(ep);
    const std::string line = "hmd_manual01 42000\n";
    boost::asio::write(sock, boost::asio::buffer(line));
  }

  {
    std::unique_lock<std::mutex> lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, 2s, [&]() { return got_peer; }));
  }
  EXPECT_EQ(discovered.method, "manual");
  EXPECT_EQ(discovered.remote_id, "hmd_manual01");
  EXPECT_EQ(discovered.ipv4, "127.0.0.1");
  EXPECT_EQ(discovered.tcp_port, 42000U);

  const auto drained = server->DrainPendingPeers();
  ASSERT_EQ(drained.size(), 1U);
  EXPECT_EQ(drained[0].remote_id, "hmd_manual01");
  EXPECT_TRUE(server->DrainPendingPeers().empty());

  // Client 2 connects and stays idle -> server must close it around the 200 ms read timeout.
  {
    boost::asio::io_context ioc;
    boost::asio::ip::tcp::socket sock(ioc);
    boost::asio::ip::tcp::endpoint ep(boost::asio::ip::make_address("127.0.0.1"), manual_port);
    sock.connect(ep);
    std::array<char, 16> buf{};
    boost::system::error_code ec;
    const auto start = std::chrono::steady_clock::now();
    (void)sock.read_some(boost::asio::buffer(buf), ec);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(ec == boost::asio::error::eof || ec == boost::asio::error::connection_reset);
    EXPECT_LT(elapsed, 2s);
  }

  server->Stop();
}

TEST(MdnsBrowserTest, ExtractIdFilterAndGracefulLifecycle) {
  EXPECT_EQ(ExtractMdnsServiceId("hmd_abcd1234._picoxrss2._tcp.local."), "hmd_abcd1234");
  EXPECT_EQ(ExtractMdnsServiceId("hmd_abcd1234"), "hmd_abcd1234");
  EXPECT_EQ(ExtractMdnsServiceId(".leadingdot"), "");

  EXPECT_TRUE(ShouldAcceptMdnsPeer("hmd_12345678", "xre_87654321", "192.168.1.99", 41234U));
  EXPECT_FALSE(ShouldAcceptMdnsPeer("xre_87654321", "xre_87654321", "192.168.1.99", 41234U));
  EXPECT_FALSE(ShouldAcceptMdnsPeer("hmd_12345678", "xre_87654321", "fe80::1", 41234U));
  EXPECT_FALSE(ShouldAcceptMdnsPeer("hmd_12345678", "xre_87654321", "::1", 41234U));
  EXPECT_FALSE(ShouldAcceptMdnsPeer("hmd_12345678", "xre_87654321", "192.168.1.99", 0U));
  EXPECT_FALSE(ShouldAcceptMdnsPeer("", "xre_87654321", "192.168.1.99", 41234U));

  EXPECT_TRUE(ShouldPublishMdnsService("xre_12345678", 41234U));
  EXPECT_FALSE(ShouldPublishMdnsService("", 41234U));
  EXPECT_FALSE(ShouldPublishMdnsService("xre_12345678", 0U));
  EXPECT_EQ(FormatMdnsTxtIdRecord("xre_12345678"), "id=xre_12345678");

  AvahiMdnsBrowser browser;
  int added_count = 0;
  int removed_count = 0;
  // Pass port=0 so this pure deterministic filter test does not publish on _picoxrss2._tcp.
  ASSERT_TRUE(browser.Start("xre_local001", 0U, [&](const DiscoveredPeer& peer, bool added) {
    EXPECT_EQ(peer.method, "mdns");
    EXPECT_EQ(peer.remote_id, "hmd_mdns0001");
    if (added) {
      ++added_count;
    } else {
      ++removed_count;
    }
  }));

  // IPv6 and self records are dropped; valid IPv4 record is accepted.
  browser.HandleResolvedPeer("hmd_mdns0001._picoxrss2._tcp.local.", "fe80::2", 42000U, 100);
  browser.HandleResolvedPeer("xre_local001._picoxrss2._tcp.local.", "192.168.1.5", 40000U, 100);
  EXPECT_EQ(added_count, 0);

  browser.HandleResolvedPeer("hmd_mdns0001._picoxrss2._tcp.local.", "192.168.1.25", 42000U, 200);
  EXPECT_EQ(added_count, 1);
  ASSERT_EQ(browser.SnapshotPeers().size(), 1U);
  EXPECT_EQ(browser.SnapshotPeers()[0].ipv4, "192.168.1.25");

  browser.HandleRemovedPeer("hmd_mdns0001._picoxrss2._tcp.local.");
  EXPECT_EQ(removed_count, 1);
  EXPECT_TRUE(browser.SnapshotPeers().empty());

  browser.Stop();
  EXPECT_FALSE(browser.IsAvahiPublished());
}

TEST(MdnsBrowserTest, AvahiEntryGroupPublishAndCrossPeerBrowseRoundTrip) {
  // Use an isolated DNS-SD service type and unique random IDs so concurrent tests never collide
  // or interfere with real PICO headsets on the LAN.
  const std::string pub_id = GenerateServiceId(common::StreamingServiceType::kMrExternal);
  const std::string sub_id = GenerateServiceId(common::StreamingServiceType::kMr);
  const std::string test_type = "_openpicotest._tcp";
  constexpr uint16_t kTestPort = 44567U;

  AvahiMdnsBrowser publisher(test_type);
  ASSERT_TRUE(publisher.Start(pub_id, kTestPort, nullptr));

  // Wait briefly for D-Bus connection (or graceful no-op in headless containers without Avahi).
  const auto connect_deadline = std::chrono::steady_clock::now() + 1500ms;
  while (std::chrono::steady_clock::now() < connect_deadline) {
    if (publisher.IsAvahiConnected()) {
      break;
    }
    std::this_thread::sleep_for(20ms);
  }

  if (publisher.IsAvahiConnected()) {
    EXPECT_TRUE(publisher.IsAvahiPublished());

    std::mutex mu;
    std::condition_variable cv;
    DiscoveredPeer discovered{};
    bool found = false;

    AvahiMdnsBrowser observer(test_type);
    ASSERT_TRUE(observer.Start(sub_id, 0U, [&](const DiscoveredPeer& peer, bool added) {
      if (added && peer.remote_id == pub_id) {
        std::lock_guard<std::mutex> lock(mu);
        discovered = peer;
        found = true;
        cv.notify_all();
      }
    }));

    DiscoveredPeer snapshot{};
    {
      std::unique_lock<std::mutex> lock(mu);
      ASSERT_TRUE(cv.wait_for(lock, 3s, [&]() { return found; }));
      snapshot = discovered;
    }
    observer.Stop();

    EXPECT_EQ(snapshot.method, "mdns");
    EXPECT_EQ(snapshot.remote_id, pub_id);
    EXPECT_EQ(snapshot.tcp_port, kTestPort);
    EXPECT_TRUE(IsValidIpv4Address(snapshot.ipv4));
  }

  publisher.Stop();
  EXPECT_FALSE(publisher.IsAvahiConnected());
  EXPECT_FALSE(publisher.IsAvahiPublished());
}

TEST(ServiceDetectorTest, TieBreakerAllowlistAndOutboundTcp3Reconnect) {
  EXPECT_TRUE(ShouldInitiateOutboundTcp("xre_00000001", "hmd_00000001"));
  EXPECT_FALSE(ShouldInitiateOutboundTcp("hmd_00000001", "xre_00000001"));
  EXPECT_FALSE(ShouldInitiateOutboundTcp("xre_00000001", "xre_00000001"));

  const ServiceDetectorConfig default_cfg{};
  EXPECT_EQ(default_cfg.usb_allowlist.size(), 30U);
  for (const auto& entry : default_cfg.usb_allowlist) {
    EXPECT_FALSE(entry.vendor_id == 0x2d40U && entry.product_id == 0x00ccU);
  }

  auto tq = std::make_shared<base::TaskQueue>("detector-test");
  tq->Start();

  // Real TCP3 peer listener representing an HMD ("hmd_11112222").
  auto peer_server_obs = std::make_shared<DummyTcpServerObserver>();
  base::TransportServerConfig srv_cfg{};
  srv_cfg.type = base::TransportType::kTcp;
  srv_cfg.local_addr = base::NetworkEndpoint{.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing.enable_packet = true;
  srv_cfg.session_framing.enable_channel = true;
  auto peer_srv_tq = std::make_shared<base::TaskQueue>("peer-srv-test");
  peer_srv_tq->Start();
  auto peer_tcp_server = std::make_shared<base::TransportServerTcp3>(srv_cfg, peer_srv_tq);
  ASSERT_TRUE(peer_tcp_server->Start(peer_server_obs));
  const uint16_t peer_port = peer_tcp_server->BoundEndpoint().port;
  ASSERT_GT(peer_port, 0U);

  ServiceDetectorConfig det_cfg{};
  det_cfg.local_service_id = "xre_aaaabbbb";
  det_cfg.tcp_bind_host = "127.0.0.1";
  det_cfg.tcp_bind_port = 0U;
  det_cfg.enable_tcp_server = true;
  det_cfg.enable_usb_server = false;
  det_cfg.enable_mdns = false;
  det_cfg.enable_broadcast = false;
  det_cfg.enable_manual = false;
  det_cfg.tcp_reconnect_delay_ms = 50U;

  auto mock_backend = std::make_shared<MockDiscoveryBackend>("mock");
  auto detector = std::make_shared<ServiceDetector>(det_cfg, tq);
  detector->AddBackend(mock_backend);

  auto detector_obs = std::make_shared<RecordingDetectorObserver>();
  ASSERT_TRUE(detector->Start(detector_obs));
  EXPECT_GT(detector->GetMajorServicePort(), 0U);

  // Peer with id > local ("zre_99999999" > "xre_aaaabbbb") must NOT trigger outbound dial.
  mock_backend->InjectPeerAdded(DiscoveredPeer{
      .method = "mock",
      .remote_id = "zre_99999999",
      .ipv4 = "127.0.0.1",
      .tcp_port = peer_port,
      .last_seen_ms = 100,
  });
  std::this_thread::sleep_for(80ms);
  EXPECT_TRUE(detector_obs->SnapshotEstablished().empty());

  // Peer with id < local ("hmd_11112222" < "xre_aaaabbbb") triggers outbound TCP3 dial.
  mock_backend->InjectPeerAdded(DiscoveredPeer{
      .method = "mock",
      .remote_id = "hmd_11112222",
      .ipv4 = "127.0.0.1",
      .tcp_port = peer_port,
      .last_seen_ms = 200,
  });
  ASSERT_TRUE(detector_obs->WaitForEstablishedCount(1U, 3s));
  ASSERT_TRUE(peer_server_obs->WaitForAcceptedCount(1U, 3s));

  const auto first_batch = detector_obs->SnapshotEstablished();
  EXPECT_TRUE(first_batch[0].outbound);
  EXPECT_EQ(first_batch[0].remote_id, "hmd_11112222");

  const auto tracks = detector_obs->SnapshotTracks();
  ASSERT_FALSE(tracks.empty());
  EXPECT_EQ(tracks.back().method, "mock");
  EXPECT_EQ(tracks.back().local_service_id, "xre_aaaabbbb");
  EXPECT_EQ(tracks.back().remote_service_id, "hmd_11112222");

  // Trigger disconnect notification -> verifies reconnect retry establishes a second session.
  detector->NotifyOutboundClientDisconnected("hmd_11112222");
  ASSERT_TRUE(detector_obs->WaitForEstablishedCount(2U, 3s));

  detector_obs->CloseAll();
  peer_server_obs->CloseAll();
  detector->Stop();
  peer_tcp_server->Stop();
  peer_srv_tq->Stop();
  peer_tcp_server.reset();
  peer_srv_tq.reset();
  tq->Stop();
}

TEST(UdpProbeSessionTest, GoldenBigEndianWireCodec) {
  UdpProbePacket pkt{};
  pkt.version = kUdpProbeVersion;
  pkt.msg_type = kUdpProbeTypeProbe;
  pkt.flags = kUdpProbeFlagBurst;
  pkt.reserved = 0U;
  pkt.nonce = 0x0123456789ABCDEFULL;
  pkt.seq = 1U;
  pkt.send_ts_ms = 0x1122334455667788ULL;
  pkt.peer_rx_bytes = 0x0000000102030405ULL;
  pkt.peer_rx_pkts = 0x0A0B0C0DU;

  const std::vector<std::byte> small_wire = EncodeUdpProbePacket(pkt, kUdpProbeSmallBytes);
  ASSERT_EQ(small_wire.size(), 64U);

  const std::vector<std::byte> burst_wire = EncodeUdpProbePacket(pkt, kUdpProbeBurstBytes);
  ASSERT_EQ(burst_wire.size(), 1200U);

  const std::vector<std::byte> ack_wire = EncodeUdpProbePacket(pkt, kUdpProbeAckBytes);
  ASSERT_EQ(ack_wire.size(), 40U);

  // Verify exact 40-byte big-endian "PUPB" header layout.
  const std::array<uint8_t, 40> expected_hdr = {
      0x50, 0x55, 0x50, 0x42,                          // "PUPB"
      0x01, 0x01, 0x01, 0x00,                          // version=1, PROBE=1, burst=1, reserved=0
      0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,  // nonce BE
      0x00, 0x00, 0x00, 0x01,                          // seq=1 BE
      0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,  // send_ts_ms BE
      0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,  // peer_rx_bytes BE
      0x0A, 0x0B, 0x0C, 0x0D,                          // peer_rx_pkts BE
  };
  for (size_t i = 0; i < expected_hdr.size(); ++i) {
    EXPECT_EQ(std::to_integer<uint8_t>(small_wire[i]), expected_hdr[i]) << "byte " << i;
  }
  for (size_t i = 40U; i < small_wire.size(); ++i) {
    EXPECT_EQ(std::to_integer<uint8_t>(small_wire[i]), 0U) << "pad byte " << i;
  }

  const auto decoded = DecodeUdpProbePacket(burst_wire);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, pkt);

  // Reject truncated, bad magic, bad version, bad msg_type.
  EXPECT_FALSE(DecodeUdpProbePacket(std::span<const std::byte>(ack_wire.data(), 39U)).has_value());

  std::vector<std::byte> bad_magic = ack_wire;
  bad_magic[0] = std::byte{0x00};
  EXPECT_FALSE(DecodeUdpProbePacket(bad_magic).has_value());

  std::vector<std::byte> bad_ver = ack_wire;
  bad_ver[4] = std::byte{2};
  EXPECT_FALSE(DecodeUdpProbePacket(bad_ver).has_value());

  std::vector<std::byte> bad_type = ack_wire;
  bad_type[5] = std::byte{3};
  EXPECT_FALSE(DecodeUdpProbePacket(bad_type).has_value());
}

TEST(UdpProbeSessionTest, BurstFormulasAndDeterministicStats) {
  EXPECT_EQ(ComputeBurstProbeKbps(0), 250);
  EXPECT_EQ(ComputeBurstProbeKbps(4000), 250);
  EXPECT_EQ(ComputeBurstProbeKbps(50000), 2500);
  EXPECT_EQ(ComputeBurstProbeKbps(100000), 5000);
  EXPECT_EQ(ComputeBurstProbeKbps(200000), 5000);

  EXPECT_EQ(ComputeBurstSpacingMs(250), 39U);
  EXPECT_EQ(ComputeBurstSpacingMs(2500), 4U);
  EXPECT_EQ(ComputeBurstSpacingMs(5000), 2U);
  EXPECT_EQ(ComputeBurstSpacingMs(9600), 1U);
  EXPECT_EQ(ComputeBurstSpacingMs(0), 39U);
  EXPECT_NE(GenerateUdpProbeNonce(), 0U);

  auto session = std::make_shared<UdpProbeSession>();
  session->RecordPendingProbeForTest(1U, 1000);
  session->RecordPendingProbeForTest(2U, 1100);
  session->RecordPendingProbeForTest(3U, 1200);

  UdpProbePacket ack1{};
  ack1.msg_type = kUdpProbeTypeAck;
  ack1.seq = 1U;
  ack1.send_ts_ms = 1000U;
  ack1.peer_rx_bytes = 1000U;
  session->ProcessAckForTest(ack1, 1020);  // rtt = 20 ms

  UdpProbePacket ack2{};
  ack2.msg_type = kUdpProbeTypeAck;
  ack2.seq = 2U;
  ack2.send_ts_ms = 1100U;
  ack2.peer_rx_bytes = 11000U;
  session->ProcessAckForTest(ack2, 1136);  // rtt = 36 ms, dt = 116 ms

  UdpProbeStats s = session->GetStats();
  EXPECT_TRUE(s.valid);
  EXPECT_EQ(s.acked_probes, 2U);
  EXPECT_EQ(s.latest_rtt_ms, 36);
  EXPECT_EQ(s.min_rtt_ms, 20);
  EXPECT_NEAR(s.jitter_ms, 1.0, 1e-9);
  EXPECT_EQ(s.rx_kbps, 689U);  // (10000 * 8) / 116 = 689
  EXPECT_EQ(s.loss_percent, 0U);

  // Pending seq 3 sent at 1200: still alive at 1699, expires at 1700 (500 ms timeout).
  session->ExpirePendingProbesAtForTest(1699);
  EXPECT_EQ(session->GetStats().lost_probes, 0U);

  session->ExpirePendingProbesAtForTest(1700);
  s = session->GetStats();
  EXPECT_EQ(s.lost_probes, 1U);
  EXPECT_EQ(s.loss_percent, 33U);  // round(1 / 3 * 100) = 33

  // 64 subsequent deliveries flush the 64-slot loss window back to 0%.
  for (uint32_t i = 0; i < 64U; ++i) {
    const uint32_t seq = 100U + i;
    const int64_t ts = 2000 + static_cast<int64_t>(i) * 10;
    session->RecordPendingProbeForTest(seq, ts);
    UdpProbePacket ack{};
    ack.msg_type = kUdpProbeTypeAck;
    ack.seq = seq;
    ack.send_ts_ms = static_cast<uint64_t>(ts);
    session->ProcessAckForTest(ack, ts + 5);
  }
  EXPECT_EQ(session->GetStats().loss_percent, 0U);
}

TEST(UdpProbeSessionTest, Udp2LoopbackInitiatorResponder) {
  auto tq = std::make_shared<base::TaskQueue>("probe-loopback");
  tq->Start();

  constexpr uint64_t kNonce = 0xCAFEBABE12345678ULL;
  auto responder = std::make_shared<UdpProbeSession>(tq);
  ASSERT_TRUE(responder->Start(kNonce, false, "127.0.0.1", 0U));
  ASSERT_GT(responder->LocalPort(), 0U);

  auto initiator = std::make_shared<UdpProbeSession>(tq);
  ASSERT_TRUE(initiator->Start(kNonce, true, "127.0.0.1", 0U));
  initiator->ConfigureRemote("127.0.0.1", responder->LocalPort());
  initiator->SetProbeMode(true, true, 50000);

  ASSERT_TRUE(initiator->SendProbeNow(false));  // 64B small probe (seq = 1)
  ASSERT_TRUE(initiator->SendProbeNow(true));   // 1200B burst probe (seq = 2)

  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (initiator->GetStats().acked_probes >= 2U && responder->GetStats().rx_probes >= 2U) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }

  const UdpProbeStats init_stats = initiator->GetStats();
  const UdpProbeStats resp_stats = responder->GetStats();
  EXPECT_TRUE(init_stats.valid);
  EXPECT_GE(init_stats.acked_probes, 2U);
  EXPECT_GE(init_stats.latest_rtt_ms, 0);
  EXPECT_GE(resp_stats.rx_probes, 2U);
  EXPECT_GE(resp_stats.rx_bytes, kUdpProbeSmallBytes + kUdpProbeBurstBytes);

  initiator->Stop();
  responder->Stop();
  tq->Stop();
}

TEST(BroadcastServerTest, EnforcesPeerCapWithStaleEviction) {
  BroadcastServerConfig cfg{};
  cfg.bind_host = "127.0.0.1";
  cfg.port = 0U;
  cfg.enable_broadcast = false;
  cfg.target_host = "127.0.0.1";
  cfg.peer_expiry_ms = 1500;
  cfg.max_peers = kMaxBroadcastPeers;
  auto server = std::make_shared<BroadcastServer>(cfg);

  size_t added_count = 0U;
  size_t removed_count = 0U;
  ASSERT_TRUE(server->Start("xre_cap00001", 40000U,
                            [&](const DiscoveredPeer& /*peer*/, bool added) {
                              if (added) {
                                ++added_count;
                              } else {
                                ++removed_count;
                              }
                            }));

  // Fill table to exact cap (128) with fresh peers at t=1000.
  for (size_t i = 0; i < kMaxBroadcastPeers; ++i) {
    const std::string id = "hmd_" + std::to_string(10000000U + i);
    const auto wire = EncodeBroadcastMessage(id, static_cast<uint16_t>(41000U + i));
    server->ProcessDatagramAt(wire, "192.168.1.50", 1000);
  }
  EXPECT_EQ(server->SnapshotPeers().size(), kMaxBroadcastPeers);
  EXPECT_EQ(added_count, kMaxBroadcastPeers);

  // 129th fresh peer while all 128 are fresh must be rejected (table stays capped at 128).
  const auto extra_wire = EncodeBroadcastMessage("hmd_99999999", 49999U);
  server->ProcessDatagramAt(extra_wire, "192.168.1.99", 1000);
  EXPECT_EQ(server->SnapshotPeers().size(), kMaxBroadcastPeers);
  EXPECT_EQ(added_count, kMaxBroadcastPeers);

  // Existing peer endpoint update still succeeds while at cap.
  const auto update_wire = EncodeBroadcastMessage("hmd_10000000", 42222U);
  server->ProcessDatagramAt(update_wire, "192.168.1.51", 1200);
  EXPECT_EQ(server->SnapshotPeers().size(), kMaxBroadcastPeers);
  EXPECT_EQ(added_count, kMaxBroadcastPeers + 1U);

  // At t=3000 (> 1500 ms after t=1200), all 128 are stale -> stale eviction purges them and
  // admits the new peer cleanly.
  server->ProcessDatagramAt(extra_wire, "192.168.1.99", 3000);
  EXPECT_EQ(removed_count, kMaxBroadcastPeers);
  const auto snap = server->SnapshotPeers();
  ASSERT_EQ(snap.size(), 1U);
  EXPECT_EQ(snap[0].remote_id, "hmd_99999999");

  server->Stop();
}

TEST(ManualServerTest, EnforcesPendingPeersCapAndBoundedStop) {
  auto tq = std::make_shared<base::TaskQueue>("manual-cap-test");
  tq->Start();

  ManualServerConfig cfg{};
  cfg.bind_host = "127.0.0.1";
  cfg.bind_port = 0U;
  cfg.max_pending_peers = kMaxManualPendingPeers;
  auto server = std::make_shared<ManualServer>(cfg, tq);
  ASSERT_TRUE(server->Start("xre_manual01", 40000U, nullptr));

  // Record 80 distinct manual peers; oldest 16 must be evicted so pending_peers_ stays <= 64.
  for (size_t i = 0; i < kMaxManualPendingPeers + 16U; ++i) {
    ManualDetectLine line{
        .service_id = "hmd_m" + std::to_string(1000U + i),
        .tcp_port = static_cast<uint16_t>(45000U + i),
    };
    server->RecordManualPeerForTest(line, "192.168.2.10", 1000 + static_cast<int64_t>(i));
  }
  const auto snap = server->SnapshotPeers();
  ASSERT_EQ(snap.size(), kMaxManualPendingPeers);
  for (const auto& p : snap) {
    EXPECT_GE(p.last_seen_ms, 1016);
  }

  // Stop after TaskQueue stops must never deadlock or throw.
  tq->Stop();
  EXPECT_NO_THROW(server->Stop());
}

TEST(DiscoveryHelpersTest, DetectHeadsetProtocolGenerationClassification) {
  EXPECT_EQ(ToString(HeadsetProtocolGeneration::kAuto), "auto");
  EXPECT_EQ(ToString(HeadsetProtocolGeneration::kV20_6), "v20.6");
  EXPECT_EQ(ToString(HeadsetProtocolGeneration::kV10_6), "v10.6");

  // PICO Connect v20.6.x / streaming_service 2.5.x+ / swan (PICO Space Pro).
  EXPECT_EQ(DetectHeadsetProtocolGeneration("2.5.6.7", "swan"), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("2.5.0", ""), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("2.6.1.0", "PICO 4 Ultra"),
            HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("20.6.7", "PICO Space Pro"),
            HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("20.6.0", "PICO 4"), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("v20.6.7.3", ""), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration(" 21.0.0 ", ""), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "swan"), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "swan_hmd"), HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "PICO Space Pro"),
            HeadsetProtocolGeneration::kV20_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("invalid", "pico space pro"),
            HeadsetProtocolGeneration::kV20_6);

  // Legacy PICO Connect v10.6 / 10.x / 1.x (PICO 4 / PICO 4 Ultra / PICO Neo3).
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10.6.0", "PICO 4"), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10.6.1.2", "PICO 4 Ultra"),
            HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("v10.2.0.1", "PICO 4 Ultra"),
            HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10.0.0.1", ""), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("1.4.2", "PICO 4"), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("1.0.0", ""), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration(" 1.9.8 ", ""), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "PICO 4"), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "PICO 4 Ultra"), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "PICO Neo3"), HeadsetProtocolGeneration::kV10_6);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", "A8110"), HeadsetProtocolGeneration::kV10_6);

  // Unknown / empty / malformed fall back cleanly to kAuto.
  EXPECT_EQ(DetectHeadsetProtocolGeneration("", ""), HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("   ", "   "), HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("invalid", "CustomXR"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10abc", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("2.4.0", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("99999999999999999999.1", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
}

TEST(BroadcastServerTest, MultiPortTargetResolutionDefaultsAndOverrides) {
  // Default config targets PICO Connect v20.6.7 (61537) + v10.6 legacy/companion (61375, 61735).
  const BroadcastServerConfig default_cfg{};
  EXPECT_EQ(default_cfg.port, 61537U);
  const std::vector<uint16_t> expected_default = {61537U, 61375U, 61735U};
  EXPECT_EQ(default_cfg.ports, expected_default);
  EXPECT_EQ(ResolveBroadcastListenPorts(default_cfg), expected_default);

  // Even when only primary 61537 bound locally, TX still targets all configured discovery ports.
  const std::array<uint16_t, 1> primary_only = {61537U};
  EXPECT_EQ(ResolveBroadcastTargetPorts(default_cfg, primary_only), expected_default);

  // Overriding `port` alone preserves single-port isolated test behavior.
  BroadcastServerConfig single_override{};
  single_override.port = 0U;
  EXPECT_EQ(ResolveBroadcastListenPorts(single_override), (std::vector<uint16_t>{0U}));
  const std::array<uint16_t, 1> bound_ephemeral = {51234U};
  EXPECT_EQ(ResolveBroadcastTargetPorts(single_override, bound_ephemeral),
            (std::vector<uint16_t>{51234U}));

  // Opting out of legacy ports via explicit single-element `ports`.
  BroadcastServerConfig opt_out{};
  opt_out.ports = {kDefaultBroadcastPort};
  EXPECT_EQ(ResolveBroadcastListenPorts(opt_out), (std::vector<uint16_t>{61537U}));

  // Deduplication of explicit custom ports & explicit target_ports override.
  BroadcastServerConfig custom{};
  custom.ports = {40001U, 40002U, 40001U, 40003U};
  EXPECT_EQ(ResolveBroadcastListenPorts(custom), (std::vector<uint16_t>{40001U, 40002U, 40003U}));
  custom.target_ports = {61537U, 61375U, 0U, 61375U, 61735U};
  EXPECT_EQ(ResolveBroadcastTargetPorts(custom, primary_only), expected_default);

  // Cross-product of directed subnet broadcasts + global broadcast across all 3 ports.
  const std::vector<std::string> local_bcasts = {"192.168.1.255", "10.0.0.255"};
  const auto endpoints =
      ResolveBroadcastEndpoints(true, "broadcast", local_bcasts, expected_default);
  ASSERT_EQ(endpoints.size(), 9U);
  EXPECT_EQ(endpoints[0].host, "192.168.1.255");
  EXPECT_EQ(endpoints[0].port, 61537U);
  EXPECT_EQ(endpoints[2].host, "255.255.255.255");
  EXPECT_EQ(endpoints[2].port, 61537U);
  EXPECT_EQ(endpoints[3].host, "192.168.1.255");
  EXPECT_EQ(endpoints[3].port, 61375U);
  EXPECT_EQ(endpoints[8].host, "255.255.255.255");
  EXPECT_EQ(endpoints[8].port, 61735U);
}

TEST(BroadcastServerTest, MultiPortLoopbackBroadcastAndBestEffortSecondaryFallback) {
  auto tq = std::make_shared<base::TaskQueue>("multiport-bcast-test");
  tq->Start();

  // Hold a UDP socket on 127.0.0.1 WITHOUT SO_REUSEADDR so binding the same port fails EADDRINUSE.
  boost::asio::io_context blocker_ioc;
  boost::asio::ip::udp::socket blocker_sock(blocker_ioc);
  blocker_sock.open(boost::asio::ip::udp::v4());
  blocker_sock.set_option(boost::asio::socket_base::reuse_address(false));
  blocker_sock.bind(
      boost::asio::ip::udp::endpoint(boost::asio::ip::make_address_v4("127.0.0.1"), 0U));
  const uint16_t busy_port = blocker_sock.local_endpoint().port();
  ASSERT_GT(busy_port, 0U);

  // Part 1: Busy secondary port triggers best-effort fallback without failing primary listener.
  BroadcastServerConfig listener_cfg{};
  listener_cfg.bind_host = "127.0.0.1";
  listener_cfg.ports = {0U, busy_port, 0U};
  listener_cfg.enable_broadcast = false;
  listener_cfg.target_host = "127.0.0.1";
  listener_cfg.tx_interval_ms = 500U;
  auto listener = std::make_shared<BroadcastServer>(listener_cfg, tq);

  std::mutex rx_mu;
  std::condition_variable rx_cv;
  std::map<std::string, DiscoveredPeer> seen_peers;
  ASSERT_TRUE(listener->Start("xre_multi_rx", 40000U, [&](const DiscoveredPeer& peer, bool added) {
    if (added) {
      std::lock_guard<std::mutex> lock(rx_mu);
      seen_peers[peer.remote_id] = peer;
      rx_cv.notify_all();
    }
  }));

  const std::vector<uint16_t> bound = listener->BoundPorts();
  ASSERT_EQ(bound.size(), 2U);
  EXPECT_EQ(listener->BoundPort(), bound[0]);
  EXPECT_NE(bound[0], busy_port);
  EXPECT_NE(bound[1], busy_port);
  EXPECT_NE(bound[0], bound[1]);

  // Send one peer broadcast to primary bound port and another to secondary bound port.
  {
    boost::asio::ip::udp::socket sender_sock(blocker_ioc);
    sender_sock.open(boost::asio::ip::udp::v4());
    const auto wire_primary = EncodeBroadcastMessage("hmd_v2060001", 41206U);
    const auto wire_secondary = EncodeBroadcastMessage("hmd_v1060001", 41106U);
    const auto addr = boost::asio::ip::make_address_v4("127.0.0.1");
    sender_sock.send_to(boost::asio::buffer(wire_primary),
                        boost::asio::ip::udp::endpoint(addr, bound[0]));
    sender_sock.send_to(boost::asio::buffer(wire_secondary),
                        boost::asio::ip::udp::endpoint(addr, bound[1]));
  }

  {
    std::unique_lock<std::mutex> lock(rx_mu);
    ASSERT_TRUE(rx_cv.wait_for(lock, 2s, [&]() { return seen_peers.size() >= 2U; }));
    EXPECT_EQ(seen_peers["hmd_v2060001"].tcp_port, 41206U);
    EXPECT_EQ(seen_peers["hmd_v1060001"].tcp_port, 41106U);
  }
  listener->Stop();

  // Part 2: Busy PRIMARY port must still fail Start() cleanly without leaking sockets.
  BroadcastServerConfig busy_primary_cfg{};
  busy_primary_cfg.bind_host = "127.0.0.1";
  busy_primary_cfg.ports = {busy_port, 0U};
  busy_primary_cfg.enable_broadcast = false;
  busy_primary_cfg.target_host = "127.0.0.1";
  auto busy_primary_srv = std::make_shared<BroadcastServer>(busy_primary_cfg, tq);
  EXPECT_FALSE(busy_primary_srv->Start("xre_busy_pri", 40001U, nullptr));
  EXPECT_TRUE(busy_primary_srv->BoundPorts().empty());
  blocker_sock.close();

  // Part 3: Multi-port TX reaches all three target ports simultaneously (v20.6 + v10.6 + comp).
  std::mutex tx_mu;
  std::condition_variable tx_cv;
  std::array<bool, 3> rx_hit = {false, false, false};
  std::array<std::shared_ptr<BroadcastServer>, 3> receivers;
  std::vector<uint16_t> rx_ports;
  rx_ports.reserve(3U);

  for (size_t i = 0U; i < 3U; ++i) {
    BroadcastServerConfig rx_cfg{};
    rx_cfg.bind_host = "127.0.0.1";
    rx_cfg.port = 0U;
    rx_cfg.enable_broadcast = false;
    rx_cfg.target_host = "127.0.0.1";
    rx_cfg.tx_interval_ms = 500U;
    receivers[i] = std::make_shared<BroadcastServer>(rx_cfg, tq);
    ASSERT_TRUE(receivers[i]->Start("hmd_rx00000" + std::to_string(i),
                                    static_cast<uint16_t>(42000U + i),
                                    [&, i](const DiscoveredPeer& peer, bool added) {
                                      if (added && peer.remote_id == "xre_multi_tx" &&
                                          peer.tcp_port == 43555U) {
                                        std::lock_guard<std::mutex> lock(tx_mu);
                                        rx_hit[i] = true;
                                        tx_cv.notify_all();
                                      }
                                    }));
    ASSERT_GT(receivers[i]->BoundPort(), 0U);
    rx_ports.push_back(receivers[i]->BoundPort());
  }

  BroadcastServerConfig tx_cfg{};
  tx_cfg.bind_host = "127.0.0.1";
  tx_cfg.port = 0U;
  tx_cfg.enable_broadcast = false;
  tx_cfg.target_host = "127.0.0.1";
  tx_cfg.target_ports = rx_ports;
  tx_cfg.tx_interval_ms = 50U;
  auto sender = std::make_shared<BroadcastServer>(tx_cfg, tq);
  ASSERT_TRUE(sender->Start("xre_multi_tx", 43555U, nullptr));

  {
    std::unique_lock<std::mutex> lock(tx_mu);
    ASSERT_TRUE(tx_cv.wait_for(lock, 2s, [&]() { return rx_hit[0] && rx_hit[1] && rx_hit[2]; }));
  }

  sender->Stop();
  for (auto& rx : receivers) {
    rx->Stop();
  }
  tq->Stop();
}

TEST(BroadcastServerTest, RejectsOversizedOrMalformedDatagramsAndMalformedVersions) {
  // 1. Oversized datagram (> kMaxBroadcastDatagramBytes) rejected before protobuf parsing.
  std::vector<std::byte> huge(kMaxBroadcastDatagramBytes + 64U, std::byte{0x41});
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(huge, "xre_87654321").has_value());

  // 2. Oversized remote_id (> kMaxBroadcastServiceIdLength) rejected.
  const std::string long_id = "hmd_" + std::string(kMaxBroadcastServiceIdLength, 'a');
  const auto long_id_wire = EncodeBroadcastMessage(long_id, 41234U);
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(long_id_wire, "xre_87654321").has_value());

  // 3. Control characters / whitespace / NUL in remote_id rejected.
  const auto ctrl_wire = EncodeBroadcastMessage("hmd_bad\nid", 41234U);
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(ctrl_wire, "xre_87654321").has_value());
  const auto space_wire = EncodeBroadcastMessage("hmd_bad id", 41234U);
  EXPECT_FALSE(DecodeAndValidateBroadcastMessage(space_wire, "xre_87654321").has_value());

  // 4. Malformed version strings with non-numeric minor or trailing garbage fall back to kAuto.
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10.abc", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("10.", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("2.5garbage", "UnknownDevice"),
            HeadsetProtocolGeneration::kAuto);
  EXPECT_EQ(DetectHeadsetProtocolGeneration("20.6-rc1", "UnknownDevice"),
            HeadsetProtocolGeneration::kV20_6);

  // 5. Concurrent Start/Stop stress on multi-port BroadcastServer must be clean under TSan.
  auto tq = std::make_shared<base::TaskQueue>("bcast-race-test");
  tq->Start();
  for (int iter = 0; iter < 8; ++iter) {
    BroadcastServerConfig cfg{};
    cfg.bind_host = "127.0.0.1";
    cfg.ports = {0U, 0U, 0U};
    cfg.enable_broadcast = false;
    cfg.target_host = "127.0.0.1";
    cfg.tx_interval_ms = 25U;
    auto srv = std::make_shared<BroadcastServer>(cfg, tq);
    std::thread stopper([srv]() { srv->Stop(); });
    (void)srv->Start("xre_race0001", 41111U, nullptr);
    stopper.join();
    srv->Stop();
    EXPECT_TRUE(srv->BoundPorts().empty());
  }
  tq->Stop();
}

}  // namespace
}  // namespace openpico::protocol
