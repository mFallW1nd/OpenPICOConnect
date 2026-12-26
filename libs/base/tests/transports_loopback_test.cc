#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <gtest/gtest.h>

#include "openpico/base/domain_transport.h"
#include "openpico/base/local_stream_transport.h"
#include "openpico/base/shm_ring.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/udp2_transport.h"
#include "openpico/base/usb2_transport.h"

namespace openpico::base {
namespace {

std::vector<std::byte> BytesFromString(std::string_view text) {
  std::vector<std::byte> out(text.size());
  std::memcpy(out.data(), text.data(), text.size());
  return out;
}

std::string StringFromBytes(std::span<const std::byte> bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

bool WaitForQueueDrained(const ITransportSession& session, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (session.QueuedBytes() != 0U && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return session.QueuedBytes() == 0U;
}

class RecordingSessionObserver : public ITransportSessionObserver {
 public:
  struct Message {
    uint8_t channel = 0;
    std::string body;
    NetworkEndpoint peer;
  };

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const NetworkEndpoint& peer) override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      messages_.push_back(Message{channel_id, StringFromBytes(payload), peer});
    }
    cv_.notify_all();
  }

  void OnReceiveFd(UniqueFd fd, std::vector<std::byte> payload) override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      received_fds_.emplace_back(std::move(fd), StringFromBytes(payload));
    }
    cv_.notify_all();
  }

  void OnClosed(int32_t transport_error_code, std::string_view reason) override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      closed_ = true;
      close_code_ = transport_error_code;
      close_reason_ = std::string(reason);
    }
    cv_.notify_all();
  }

  void OnRecovering(uint32_t /*remaining_budget_ms*/) override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      recovering_count_.fetch_add(1, std::memory_order_acq_rel);
    }
    cv_.notify_all();
  }

  void OnRecovered() override {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      recovered_count_.fetch_add(1, std::memory_order_acq_rel);
    }
    cv_.notify_all();
  }

  bool WaitForRecovering(int min_count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() {
      return recovering_count_.load(std::memory_order_acquire) >= min_count;
    });
  }

  bool WaitForMessages(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() { return messages_.size() >= count; });
  }

  bool WaitForFds(size_t count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() { return received_fds_.size() >= count; });
  }

  bool WaitForRecovered(int min_count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() {
      return recovered_count_.load(std::memory_order_acquire) >= min_count;
    });
  }

  bool WaitForClosed(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    return cv_.wait_for(lock, timeout, [&]() { return closed_; });
  }

  std::vector<Message> Messages() {
    std::lock_guard<std::mutex> lock(mtx_);
    return messages_;
  }

  std::pair<UniqueFd, std::string> TakeFirstFd() {
    std::lock_guard<std::mutex> lock(mtx_);
    auto pair = std::move(received_fds_.front());
    received_fds_.erase(received_fds_.begin());
    return pair;
  }

  int32_t CloseCode() {
    std::lock_guard<std::mutex> lock(mtx_);
    return close_code_;
  }

  int RecoveringCount() const { return recovering_count_.load(std::memory_order_acquire); }
  int RecoveredCount() const { return recovered_count_.load(std::memory_order_acquire); }

 private:
  std::mutex mtx_;
  std::condition_variable cv_;
  std::vector<Message> messages_;
  std::vector<std::pair<UniqueFd, std::string>> received_fds_;
  bool closed_ = false;
  int32_t close_code_ = 0;
  std::string close_reason_;
  std::atomic<int> recovering_count_{0};
  std::atomic<int> recovered_count_{0};
};

class RecordingServerObserver : public ITransportServerObserver {
 public:
  void OnSessionAccepted(std::shared_ptr<ITransportSession> session) override {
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

  std::vector<std::shared_ptr<ITransportSession>> Sessions() {
    std::lock_guard<std::mutex> lock(mtx_);
    return sessions_;
  }

 private:
  std::mutex mtx_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<ITransportSession>> sessions_;
};

TEST(Tcp3LoopbackTest, ConnectPollTcpInfoAndTransparentPrc1ReconnectRebind) {
  auto tq = std::make_shared<TaskQueue>("test-tcp3", 2U);
  tq->Start();

  Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 5000U;
  timing.hello_peek_timeout_ms = 2000U;
  timing.recovery_window_ms = 5000U;

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};

  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));
  const auto bound = server->BoundEndpoint();
  ASSERT_GT(bound.port, 0U);

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kTcp;
  cli_cfg.remote_addr = {.host = "127.0.0.1", .port = bound.port};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};

  auto client = std::make_shared<TransportClientTcp3>(cli_cfg, tq, timing);
  auto cli_obs = std::make_shared<RecordingSessionObserver>();
  client->SetObserver(cli_obs);
  ASSERT_TRUE(client->Start());

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(2000)));
  auto sessions = srv_obs->Sessions();
  ASSERT_EQ(sessions.size(), 1U);
  auto tcp_session = std::dynamic_pointer_cast<TransportSessionTcp3>(sessions[0]);
  ASSERT_NE(tcp_session, nullptr);
  EXPECT_NE(client->ReconnectToken(), 0U);
  EXPECT_EQ(tcp_session->ReconnectToken(), client->ReconnectToken());

  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  tcp_session->SetObserver(sess_obs);
  ASSERT_TRUE(tcp_session->Start());

  // Initial bidirectional exchange
  ASSERT_TRUE(client->SendData(0U, BytesFromString("ping_before_drop")));
  ASSERT_TRUE(sess_obs->WaitForMessages(1U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(sess_obs->Messages()[0].channel, 0U);
  EXPECT_EQ(sess_obs->Messages()[0].body, "ping_before_drop");

  ASSERT_TRUE(tcp_session->SendData(2U, BytesFromString("pong_before_drop")));
  ASSERT_TRUE(cli_obs->WaitForMessages(1U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(cli_obs->Messages()[0].channel, 2U);
  EXPECT_EQ(cli_obs->Messages()[0].body, "pong_before_drop");

  // Verify real Linux TCP_INFO 40-byte snapshot
  TcpInfoSnapshot snap{};
  ASSERT_TRUE(client->PollTcpInfo(&snap));
  EXPECT_EQ(snap.valid, 1U);
  EXPECT_GT(snap.bytes_sent, 0U);

  // Ensure prior send completions have popped both queues before simulating socket drop.
  ASSERT_TRUE(WaitForQueueDrained(*client, std::chrono::milliseconds(2000)));
  ASSERT_TRUE(WaitForQueueDrained(*tcp_session, std::chrono::milliseconds(2000)));

  // Trigger transparent PRC1 reconnect and verify send filtering + ordering!
  const uint64_t gen_before = tcp_session->SocketGeneration();
  client->SimulateSocketDropForTest();
  ASSERT_TRUE(cli_obs->WaitForRecovering(1, std::chrono::milliseconds(2000)));
  // While reconnecting with enable_channel=true, non-ch0 frames MUST be dropped,
  // while ch=0 control frames MUST queue cleanly behind PRC1 hello.
  EXPECT_FALSE(client->SendData(1U, BytesFromString("dropped_media_during_reconnect")));
  EXPECT_TRUE(client->SendData(0U, BytesFromString("ctrl_during_reconnect")));

  // Send a server heartbeat frame after rebind so client confirms recovery on inbound data.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (tcp_session->SocketGeneration() == gen_before &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GT(tcp_session->SocketGeneration(), gen_before);
  // Server must NOT create a new session on PRC1 token match!
  EXPECT_EQ(srv_obs->Sessions().size(), 1U);

  ASSERT_TRUE(tcp_session->SendData(0U, BytesFromString("server_after_rebind")));
  ASSERT_TRUE(cli_obs->WaitForRecovered(1, std::chrono::milliseconds(2000)));
  ASSERT_TRUE(cli_obs->WaitForMessages(2U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(cli_obs->Messages()[1].body, "server_after_rebind");

  ASSERT_TRUE(client->SendData(3U, BytesFromString("client_after_rebind")));
  ASSERT_TRUE(sess_obs->WaitForMessages(3U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(sess_obs->Messages()[1].channel, 0U);
  EXPECT_EQ(sess_obs->Messages()[1].body, "ctrl_during_reconnect");
  EXPECT_EQ(sess_obs->Messages()[2].channel, 3U);
  EXPECT_EQ(sess_obs->Messages()[2].body, "client_after_rebind");

  client->Close();
  tcp_session->Close();
  server->Stop();
  tq->Stop();
}

TEST(Tcp3LoopbackTest, DestructorsWithoutExplicitStopDoNotCrash) {
  // Verifies Fix #2 + cycle-free weak_from_this(): dropping running servers/clients/UDP
  // without Stop()/Close() actually invokes destructors (weak_ptr expires) with zero crashes.
  std::weak_ptr<ITransportServer> weak_tcp;
  {
    TransportServerConfig tcp_cfg{};
    tcp_cfg.type = TransportType::kTcp;
    tcp_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto tcp_srv = CreateTransportServer(tcp_cfg);
    weak_tcp = tcp_srv;
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(tcp_srv->Start(obs));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  EXPECT_TRUE(weak_tcp.expired());

  std::weak_ptr<ITransportServer> weak_ls;
  {
    TransportServerConfig ls_cfg{};
    ls_cfg.type = TransportType::kLocalStream;
    ls_cfg.local_addr.host = "openpico_dtor_ls_" + std::to_string(::getpid());
    auto ls_srv = CreateTransportServer(ls_cfg);
    weak_ls = ls_srv;
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(ls_srv->Start(obs));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  EXPECT_TRUE(weak_ls.expired());

  std::weak_ptr<ITransportServer> weak_dom;
  {
    const std::string dom_path = "/tmp/openpico_dtor_dom_" + std::to_string(::getpid());
    (void)::unlink(dom_path.c_str());
    {
      TransportServerConfig dom_cfg{};
      dom_cfg.type = TransportType::kDomain;
      dom_cfg.local_addr.host = dom_path;
      auto dom_srv = CreateTransportServer(dom_cfg);
      weak_dom = dom_srv;
      auto obs = std::make_shared<RecordingServerObserver>();
      ASSERT_TRUE(dom_srv->Start(obs));
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_TRUE(weak_dom.expired());
    (void)::unlink(dom_path.c_str());
  }

  std::weak_ptr<ITransportSession> weak_udp;
  {
    TransportSessionConfig udp_cfg{};
    udp_cfg.type = TransportType::kUdp;
    udp_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto udp = CreateTransportSession(udp_cfg);
    weak_udp = udp;
    auto obs = std::make_shared<RecordingSessionObserver>();
    udp->SetObserver(obs);
    ASSERT_TRUE(udp->Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  EXPECT_TRUE(weak_udp.expired());
}

TEST(Tcp3LoopbackTest, FirstByteWatchdogInjectsError123) {
  auto tq = std::make_shared<TaskQueue>("test-tcp3-wd", 1U);
  tq->Start();

  Tcp3TimingConfig timing{};
  timing.hello_peek_timeout_ms = 60U;
  timing.first_byte_watchdog_ms = 100U;

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};

  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));

  // Connect a raw silent TCP socket that sends zero bytes.
  boost::asio::io_context raw_ctx;
  boost::asio::ip::tcp::socket silent_sock(raw_ctx);
  silent_sock.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"),
                                                     server->BoundEndpoint().port));

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  sess->SetObserver(sess_obs);
  ASSERT_TRUE(sess->Start());

  ASSERT_TRUE(sess_obs->WaitForClosed(std::chrono::milliseconds(1000)));
  EXPECT_EQ(sess_obs->CloseCode(), kWatchdogNoDataErrorCode);

  boost::system::error_code ec;
  silent_sock.close(ec);
  server->Stop();
  tq->Stop();
}

TEST(Tcp3LoopbackTest, NoChannel16BytePrc1HelloAndReconnectSendFilter) {
  auto tq = std::make_shared<TaskQueue>("test-tcp3-16b", 2U);
  tq->Start();

  Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 5000U;
  timing.hello_peek_timeout_ms = 2000U;
  timing.recovery_window_ms = 5000U;

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = false};

  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kTcp;
  cli_cfg.remote_addr = {.host = "127.0.0.1", .port = server->BoundEndpoint().port};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = false};

  auto client = std::make_shared<TransportClientTcp3>(cli_cfg, tq, timing);
  auto cli_obs = std::make_shared<RecordingSessionObserver>();
  client->SetObserver(cli_obs);
  ASSERT_TRUE(client->Start());

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(2000)));
  auto tcp_session = std::dynamic_pointer_cast<TransportSessionTcp3>(srv_obs->Sessions()[0]);
  ASSERT_NE(tcp_session, nullptr);
  EXPECT_EQ(tcp_session->ReconnectToken(), client->ReconnectToken());

  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  tcp_session->SetObserver(sess_obs);
  ASSERT_TRUE(tcp_session->Start());

  ASSERT_TRUE(client->SendData(kChannelInvalid, BytesFromString("no_ch_hello")));
  ASSERT_TRUE(sess_obs->WaitForMessages(1U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(sess_obs->Messages()[0].channel, kChannelInvalid);
  EXPECT_EQ(sess_obs->Messages()[0].body, "no_ch_hello");

  // Ensure prior send completion has popped client->send_queue_ before simulating socket drop.
  ASSERT_TRUE(WaitForQueueDrained(*client, std::chrono::milliseconds(2000)));

  // Trigger reconnect and verify WP-2 §2.4 <= 256-byte no-channel send filter.
  const uint64_t gen_before = tcp_session->SocketGeneration();
  client->SimulateSocketDropForTest();
  ASSERT_TRUE(cli_obs->WaitForRecovering(1, std::chrono::milliseconds(2000)));

  EXPECT_FALSE(client->SendData(kChannelInvalid, std::vector<std::byte>(257U, std::byte{0x41})));
  EXPECT_TRUE(client->SendData(kChannelInvalid, std::vector<std::byte>(256U, std::byte{0x42})));

  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (tcp_session->SocketGeneration() == gen_before &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GT(tcp_session->SocketGeneration(), gen_before);
  ASSERT_TRUE(tcp_session->SendData(kChannelInvalid, BytesFromString("srv_16b_ok")));
  ASSERT_TRUE(cli_obs->WaitForRecovered(1, std::chrono::milliseconds(2000)));
  ASSERT_TRUE(sess_obs->WaitForMessages(2U, std::chrono::milliseconds(2000)));
  EXPECT_EQ(sess_obs->Messages()[1].body.size(), 256U);

  client->Close();
  tcp_session->Close();
  server->Stop();
  tq->Stop();
}

TEST(Udp2LoopbackTest, RawDatagramRoundTrip) {
  auto tq = std::make_shared<TaskQueue>("test-udp2", 1U);
  tq->Start();

  TransportSessionConfig cfg_a{};
  cfg_a.type = TransportType::kUdp;
  cfg_a.local_addr = {.host = "127.0.0.1", .port = 0U};
  auto udp_a = CreateTransportSession(cfg_a, tq);
  ASSERT_NE(udp_a, nullptr);
  auto obs_a = std::make_shared<RecordingSessionObserver>();
  udp_a->SetObserver(obs_a);
  ASSERT_TRUE(udp_a->Start());

  TransportSessionConfig cfg_b{};
  cfg_b.type = TransportType::kUdp;
  cfg_b.local_addr = {.host = "127.0.0.1", .port = 0U};
  auto udp_b = CreateTransportSession(cfg_b, tq);
  ASSERT_NE(udp_b, nullptr);
  auto obs_b = std::make_shared<RecordingSessionObserver>();
  udp_b->SetObserver(obs_b);
  ASSERT_TRUE(udp_b->Start());

  const auto ep_a = udp_a->LocalEndpoint();
  const auto ep_b = udp_b->LocalEndpoint();
  ASSERT_GT(ep_a.port, 0U);
  ASSERT_GT(ep_b.port, 0U);

  const auto pkt = BytesFromString("PUPB_DATAGRAM_TEST");
  ASSERT_TRUE(udp_a->SendTo(ep_b, pkt));
  ASSERT_TRUE(obs_b->WaitForMessages(1U, std::chrono::milliseconds(1000)));
  EXPECT_EQ(obs_b->Messages()[0].channel, kChannelInvalid);
  EXPECT_EQ(obs_b->Messages()[0].body, "PUPB_DATAGRAM_TEST");
  EXPECT_EQ(obs_b->Messages()[0].peer.port, ep_a.port);

  udp_a->Close();
  udp_b->Close();
  tq->Stop();
}

TEST(Udp2LoopbackTest, BroadcastFlagPreservesExplicitDestinationIp) {
  auto tq = std::make_shared<TaskQueue>("test-udp2-bcast", 1U);
  tq->Start();

  // Receiver bound strictly to 127.0.0.1: would NOT receive packets rewritten to 255.255.255.255.
  TransportSessionConfig rx_cfg{};
  rx_cfg.type = TransportType::kUdp;
  rx_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  auto rx = CreateTransportSession(rx_cfg, tq);
  ASSERT_NE(rx, nullptr);
  auto rx_obs = std::make_shared<RecordingSessionObserver>();
  rx->SetObserver(rx_obs);
  ASSERT_TRUE(rx->Start());
  const auto rx_ep = rx->LocalEndpoint();
  ASSERT_GT(rx_ep.port, 0U);

  // Sender has broadcast_flag = true; explicit host ("127.0.0.1") MUST be preserved (not
  // rewritten to 255.255.255.255) so directed subnet broadcasts route out LAN/Wi-Fi.
  TransportSessionConfig tx_cfg{};
  tx_cfg.type = TransportType::kUdp;
  tx_cfg.local_addr = {.host = "0.0.0.0", .port = 0U};
  tx_cfg.broadcast_flag = true;
  auto tx = CreateTransportSession(tx_cfg, tq);
  ASSERT_NE(tx, nullptr);
  ASSERT_TRUE(tx->Start());

  const auto pkt = BytesFromString("DIRECTED_BROADCAST_PRESERVED");
  ASSERT_TRUE(tx->SendTo(NetworkEndpoint{.host = "127.0.0.1", .port = rx_ep.port}, pkt));
  ASSERT_TRUE(rx_obs->WaitForMessages(1U, std::chrono::milliseconds(1000)));
  EXPECT_EQ(rx_obs->Messages()[0].body, "DIRECTED_BROADCAST_PRESERVED");

  // Also verify empty / 0.0.0.0 / 255.255.255.255 still accepted cleanly with broadcast_flag.
  EXPECT_TRUE(tx->SendTo(NetworkEndpoint{.host = "", .port = rx_ep.port}, pkt));
  EXPECT_TRUE(tx->SendTo(NetworkEndpoint{.host = "0.0.0.0", .port = rx_ep.port}, pkt));
  EXPECT_TRUE(tx->SendTo(NetworkEndpoint{.host = "255.255.255.255", .port = rx_ep.port}, pkt));

  tx->Close();
  rx->Close();
  tq->Stop();
}

TEST(LocalStreamLoopbackTest, TmpAutoPrefixMode0600AndFramedRoundTrip) {
  EXPECT_EQ(ResolveLocalStreamPath("pico_connect_pipe"), "/tmp/pico_connect_pipe");
  EXPECT_EQ(ResolveLocalStreamPath("/tmp/pico_connect_pipe"), "/tmp/pico_connect_pipe");

  auto tq = std::make_shared<TaskQueue>("test-ls", 1U);
  tq->Start();

  const std::string sock_name = "openpico_test_ls_" + std::to_string(::getpid());
  const std::string full_path = ResolveLocalStreamPath(sock_name);

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kLocalStream;
  srv_cfg.local_addr.host = sock_name;
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};
  srv_cfg.socket_mode = 0600U;

  auto server = CreateTransportServer(srv_cfg, tq);
  ASSERT_NE(server, nullptr);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));
  EXPECT_EQ(server->BoundEndpoint().host, full_path);

  struct stat st{};
  ASSERT_EQ(::stat(full_path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777U, 0600U);

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kLocalStream;
  cli_cfg.remote_addr.host = sock_name;
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};

  auto client = CreateTransportClient(cli_cfg, tq);
  ASSERT_NE(client, nullptr);
  auto cli_obs = std::make_shared<RecordingSessionObserver>();
  client->SetObserver(cli_obs);
  ASSERT_TRUE(client->Start());

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  sess->SetObserver(sess_obs);
  ASSERT_TRUE(sess->Start());

  ASSERT_TRUE(client->SendData(0U, BytesFromString("ipc_hello")));
  ASSERT_TRUE(sess_obs->WaitForMessages(1U, std::chrono::milliseconds(1000)));
  EXPECT_EQ(sess_obs->Messages()[0].channel, 0U);
  EXPECT_EQ(sess_obs->Messages()[0].body, "ipc_hello");

  ASSERT_TRUE(sess->SendData(7U, BytesFromString("ipc_reply")));
  ASSERT_TRUE(cli_obs->WaitForMessages(1U, std::chrono::milliseconds(1000)));
  EXPECT_EQ(cli_obs->Messages()[0].channel, 7U);
  EXPECT_EQ(cli_obs->Messages()[0].body, "ipc_reply");

  client->Close();
  sess->Close();
  server->Stop();
  tq->Stop();
}

TEST(LocalStreamLoopbackTest, RefusesToUnlinkNonSocketRegularFile) {
  const std::string reg_path = "/tmp/openpico_non_socket_" + std::to_string(::getpid());
  {
    std::ofstream out(reg_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "preserve_me";
  }

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kLocalStream;
  srv_cfg.local_addr.host = reg_path;
  auto server = CreateTransportServer(srv_cfg);
  auto obs = std::make_shared<RecordingServerObserver>();
  EXPECT_FALSE(server->Start(obs));

  // Regular file MUST remain untouched on disk!
  struct stat st{};
  ASSERT_EQ(::lstat(reg_path.c_str(), &st), 0);
  EXPECT_TRUE(S_ISREG(st.st_mode));
  (void)::unlink(reg_path.c_str());
}

TEST(DomainLoopbackTest, VerbatimPathScmRightsFdPassingRoundTrip) {
  auto tq = std::make_shared<TaskQueue>("test-dom", 1U);
  tq->Start();

  const std::string verbatim_path = "/tmp/openpico_test_domain_" + std::to_string(::getpid());
  (void)::unlink(verbatim_path.c_str());

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kDomain;
  srv_cfg.local_addr.host = verbatim_path;
  srv_cfg.fd_sharing_flag = true;

  auto server = CreateTransportServer(srv_cfg, tq);
  ASSERT_NE(server, nullptr);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kDomain;
  cli_cfg.remote_addr.host = verbatim_path;
  cli_cfg.fd_sharing_flag = true;

  auto client = CreateTransportClient(cli_cfg, tq);
  ASSERT_NE(client, nullptr);
  ASSERT_TRUE(client->Start());

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  sess->SetObserver(sess_obs);
  ASSERT_TRUE(sess->Start());

  // Create a memfd, write magic bytes, pass FD + metadata via SCM_RIGHTS.
  UniqueFd memfd(::memfd_create("openpico_fd_test", MFD_CLOEXEC));
  ASSERT_TRUE(memfd.Valid());
  const std::string content = "OPENPICO_DMABUF_FD_CONTENT";
  ASSERT_EQ(::write(memfd.Get(), content.data(), content.size()),
            static_cast<ssize_t>(content.size()));
  ASSERT_EQ(::lseek(memfd.Get(), 0, SEEK_SET), 0);

  const auto meta = BytesFromString("frame_meta_42");
  ASSERT_TRUE(client->SendFd(memfd.Get(), meta));

  ASSERT_TRUE(sess_obs->WaitForFds(1U, std::chrono::milliseconds(1000)));
  auto [recv_fd, recv_meta] = sess_obs->TakeFirstFd();
  ASSERT_TRUE(recv_fd.Valid());
  EXPECT_NE(recv_fd.Get(), memfd.Get());
  EXPECT_EQ(recv_meta, "frame_meta_42");

  std::string read_buf(content.size(), '\0');
  ASSERT_EQ(::lseek(recv_fd.Get(), 0, SEEK_SET), 0);
  ASSERT_EQ(::read(recv_fd.Get(), read_buf.data(), read_buf.size()),
            static_cast<ssize_t>(content.size()));
  EXPECT_EQ(read_buf, content);

  client->Close();
  sess->Close();
  server->Stop();
  (void)::unlink(verbatim_path.c_str());
  tq->Stop();
}

TEST(Usb2RuntimeTest, DynamicDlopenAndGracefulFallback) {
  LibusbDynamicLoader missing_loader;
  EXPECT_FALSE(missing_loader.Load("libusb_nonexistent_999.so.0"));
  EXPECT_FALSE(missing_loader.IsLoaded());

  LibusbDynamicLoader host_loader;
  const bool loaded = host_loader.Load("libusb-1.0.so.0");
  // On Ubuntu devbox libusb-1.0.so.0 is present; if absent on a minimal container, fallback holds.
  if (loaded) {
    EXPECT_TRUE(host_loader.IsLoaded());
    EXPECT_NE(host_loader.Api(), nullptr);

    TransportServerConfig cfg{};
    cfg.type = TransportType::kUsb;
    cfg.usb_poll_interval_ms = 50U;
    auto srv = std::make_shared<TransportServerUsb2>(cfg);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(srv->Start(obs));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    srv->Stop();
  }
}

TEST(TransportTeardownTest, SharedTaskQueueRemainsRunningAfterTransportDestruction) {
  auto shared_tq = std::make_shared<TaskQueue>("shared-tq-test", 2U);
  shared_tq->Start();
  ASSERT_TRUE(shared_tq->IsRunning());

  const std::string suffix = std::to_string(::getpid());
  const std::string ls_name = "openpico_shared_tq_ls_" + suffix;
  const std::string dom_path = "/tmp/openpico_shared_tq_dom_" + suffix;
  (void)::unlink(dom_path.c_str());

  // 1. UDP2 session with shared TaskQueue
  {
    TransportSessionConfig cfg{};
    cfg.type = TransportType::kUdp;
    cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto udp = CreateTransportSession(cfg, shared_tq);
    ASSERT_TRUE(udp->Start());
    udp->Close();
  }
  EXPECT_TRUE(shared_tq->IsRunning());

  // 2. TCP3 server + client with shared TaskQueue
  {
    TransportServerConfig srv_cfg{};
    srv_cfg.type = TransportType::kTcp;
    srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto srv = CreateTransportServer(srv_cfg, shared_tq);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(srv->Start(obs));

    TransportClientConfig cli_cfg{};
    cli_cfg.type = TransportType::kTcp;
    cli_cfg.remote_addr = {.host = "127.0.0.1", .port = srv->BoundEndpoint().port};
    auto cli = CreateTransportClient(cli_cfg, shared_tq);
    ASSERT_TRUE(cli->Start());
    cli->Close();
    srv->Stop();
  }
  EXPECT_TRUE(shared_tq->IsRunning());

  // 3. LocalStream server + client with shared TaskQueue
  {
    TransportServerConfig srv_cfg{};
    srv_cfg.type = TransportType::kLocalStream;
    srv_cfg.local_addr.host = ls_name;
    auto srv = CreateTransportServer(srv_cfg, shared_tq);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(srv->Start(obs));

    TransportClientConfig cli_cfg{};
    cli_cfg.type = TransportType::kLocalStream;
    cli_cfg.remote_addr.host = ls_name;
    auto cli = CreateTransportClient(cli_cfg, shared_tq);
    ASSERT_TRUE(cli->Start());
    cli->Close();
    srv->Stop();
  }
  EXPECT_TRUE(shared_tq->IsRunning());

  // 4. Domain server + client with shared TaskQueue
  {
    TransportServerConfig srv_cfg{};
    srv_cfg.type = TransportType::kDomain;
    srv_cfg.local_addr.host = dom_path;
    auto srv = CreateTransportServer(srv_cfg, shared_tq);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(srv->Start(obs));

    TransportClientConfig cli_cfg{};
    cli_cfg.type = TransportType::kDomain;
    cli_cfg.remote_addr.host = dom_path;
    auto cli = CreateTransportClient(cli_cfg, shared_tq);
    ASSERT_TRUE(cli->Start());
    cli->Close();
    srv->Stop();
  }
  (void)::unlink(dom_path.c_str());
  EXPECT_TRUE(shared_tq->IsRunning());

  // Prove the shared TaskQueue still executes posted tasks after all 7 transports destroyed.
  std::promise<int> ran;
  auto fut = ran.get_future();
  shared_tq->Post([&ran]() { ran.set_value(42); });
  ASSERT_EQ(fut.wait_for(std::chrono::milliseconds(1000)), std::future_status::ready);
  EXPECT_EQ(fut.get(), 42);

  // Also verify owning server/UDP restartability after Stop()/Close().
  {
    TransportServerConfig srv_cfg{};
    srv_cfg.type = TransportType::kTcp;
    srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto owned_srv = CreateTransportServer(srv_cfg);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(owned_srv->Start(obs));
    owned_srv->Stop();
    ASSERT_TRUE(owned_srv->Start(obs));
    owned_srv->Stop();
  }

  shared_tq->Stop();
}

TEST(TransportTeardownTest, RapidCloseAndImmediateDropStressDoesNotCrash) {
  const std::string ls_name = "openpico_stress_ls_" + std::to_string(::getpid());
  const std::string dom_path = "/tmp/openpico_stress_dom_" + std::to_string(::getpid());
  (void)::unlink(dom_path.c_str());

  auto srv_tq = std::make_shared<TaskQueue>("stress-srv", 2U);
  srv_tq->Start();

  TransportServerConfig ls_srv_cfg{};
  ls_srv_cfg.type = TransportType::kLocalStream;
  ls_srv_cfg.local_addr.host = ls_name;
  auto ls_srv = CreateTransportServer(ls_srv_cfg, srv_tq);
  auto ls_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(ls_srv->Start(ls_obs));

  TransportServerConfig tcp_srv_cfg{};
  tcp_srv_cfg.type = TransportType::kTcp;
  tcp_srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  auto tcp_srv = CreateTransportServer(tcp_srv_cfg, srv_tq);
  auto tcp_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(tcp_srv->Start(tcp_obs));
  const uint16_t tcp_port = tcp_srv->BoundEndpoint().port;

  TransportServerConfig dom_srv_cfg{};
  dom_srv_cfg.type = TransportType::kDomain;
  dom_srv_cfg.local_addr.host = dom_path;
  auto dom_srv = CreateTransportServer(dom_srv_cfg, srv_tq);
  auto dom_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(dom_srv->Start(dom_obs));

  constexpr int kIterations = 30;
  for (int i = 0; i < kIterations; ++i) {
    // Live LocalStream client (owned TaskQueue): Start -> SendData -> Close -> immediate drop!
    std::weak_ptr<ITransportClient> weak_ls;
    {
      TransportClientConfig cfg{};
      cfg.type = TransportType::kLocalStream;
      cfg.remote_addr.host = ls_name;
      auto cli = CreateTransportClient(cfg);
      weak_ls = cli;
      ASSERT_TRUE(cli->Start());
      (void)cli->SendData(0U, BytesFromString("stress_ls"));
      cli->Close();
    }
    EXPECT_TRUE(weak_ls.expired());

    // Failing LocalStream client (owned TaskQueue): Start fails -> Close -> immediate drop!
    std::weak_ptr<ITransportClient> weak_fail;
    {
      TransportClientConfig cfg{};
      cfg.type = TransportType::kLocalStream;
      cfg.remote_addr.host = "openpico_nonexistent_sock_999999";
      auto cli = CreateTransportClient(cfg);
      weak_fail = cli;
      EXPECT_FALSE(cli->Start());
      cli->Close();
    }
    EXPECT_TRUE(weak_fail.expired());

    // Live TCP3 client (owned TaskQueue): Start -> SendData -> Close -> immediate drop!
    std::weak_ptr<ITransportClient> weak_tcp;
    {
      TransportClientConfig cfg{};
      cfg.type = TransportType::kTcp;
      cfg.remote_addr = {.host = "127.0.0.1", .port = tcp_port};
      auto cli = CreateTransportClient(cfg);
      weak_tcp = cli;
      ASSERT_TRUE(cli->Start());
      (void)cli->SendData(0U, BytesFromString("stress_tcp"));
      cli->Close();
    }
    EXPECT_TRUE(weak_tcp.expired());

    // Live Domain client (owned TaskQueue): Start -> Close -> immediate drop!
    std::weak_ptr<ITransportClient> weak_dom;
    {
      TransportClientConfig cfg{};
      cfg.type = TransportType::kDomain;
      cfg.remote_addr.host = dom_path;
      auto cli = CreateTransportClient(cfg);
      weak_dom = cli;
      ASSERT_TRUE(cli->Start());
      cli->Close();
    }
    EXPECT_TRUE(weak_dom.expired());

    // Live UDP2 session (owned TaskQueue): Start -> SendTo -> Close -> immediate drop!
    std::weak_ptr<ITransportSession> weak_udp;
    {
      TransportSessionConfig cfg{};
      cfg.type = TransportType::kUdp;
      cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
      auto udp = CreateTransportSession(cfg);
      weak_udp = udp;
      ASSERT_TRUE(udp->Start());
      (void)udp->SendTo(udp->LocalEndpoint(), BytesFromString("stress_udp"));
      udp->Close();
    }
    EXPECT_TRUE(weak_udp.expired());
  }

  for (auto& s : ls_obs->Sessions()) {
    s->Close();
  }
  for (auto& s : tcp_obs->Sessions()) {
    s->Close();
  }
  for (auto& s : dom_obs->Sessions()) {
    s->Close();
  }
  ls_srv->Stop();
  tcp_srv->Stop();
  dom_srv->Stop();
  (void)::unlink(dom_path.c_str());
  srv_tq->Stop();
}

TEST(Usb2BackpressureTest, QueuedBytesAccountingAndFiniteOutTimeout) {
  TransportSessionConfig cfg{};
  EXPECT_EQ(cfg.usb_send_timeout_ms, kUsbBulkOutTimeoutMs);

  // Even when usb_send_timeout_ms is explicitly set to 0, USB2 enforces a finite timeout.
  cfg.usb_send_timeout_ms = 0U;
  cfg.framing = {.enable_packet = true, .enable_channel = true};

  testing::Usb2SessionTestHarness harness(cfg);
  auto session = harness.Session();
  ASSERT_NE(session, nullptr);
  auto obs = std::make_shared<RecordingSessionObserver>();
  session->SetObserver(obs);
  ASSERT_TRUE(session->Start());
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->InflightTransfers(), 1);  // Bulk IN only

  ASSERT_TRUE(session->SendData(1U, std::vector<std::byte>(100U, std::byte{0x11})));
  ASSERT_TRUE(session->SendData(2U, std::vector<std::byte>(250U, std::byte{0x22})));
  ASSERT_TRUE(session->SendData(3U, std::vector<std::byte>(50U, std::byte{0x33})));

  // Packet+channel framing adds 5 header bytes per frame.
  const std::size_t expected_total = (100U + 5U) + (250U + 5U) + (50U + 5U);
  EXPECT_EQ(session->QueuedBytes(), expected_total);
  EXPECT_EQ(session->InflightTransfers(), 4);

  const auto pending = harness.PendingOutTransfers();
  ASSERT_EQ(pending.size(), 3U);
  for (const auto& xfer : pending) {
    EXPECT_EQ(xfer.timeout_ms, kUsbBulkOutTimeoutMs);
  }
  EXPECT_EQ(pending[0].length, 105U);
  EXPECT_EQ(pending[1].length, 255U);
  EXPECT_EQ(pending[2].length, 55U);

  // Normal completion (status=0) decrements exact frame length.
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[0].transfer, /*COMPLETED=*/0));
  EXPECT_EQ(session->QueuedBytes(), 255U + 55U);

  // Timeout completion (status=2) decrements bytes and is non-fatal.
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[1].transfer, /*TIMED_OUT=*/2));
  EXPECT_EQ(session->QueuedBytes(), 55U);
  EXPECT_FALSE(obs->WaitForClosed(std::chrono::milliseconds(0)));

  // Non-fatal transfer error (status=1) decrements bytes to 0.
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[2].transfer, /*ERROR=*/1));
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->InflightTransfers(), 1);
  EXPECT_FALSE(obs->WaitForClosed(std::chrono::milliseconds(0)));

  // Submit error rolls back QueuedBytes and inflight transfer counter cleanly.
  harness.SetNextSubmitOutError(/*LIBUSB_ERROR_IO=*/-1);
  EXPECT_FALSE(session->SendData(4U, std::vector<std::byte>(128U, std::byte{0x44})));
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->InflightTransfers(), 1);

  session->Close();
  ASSERT_TRUE(harness.CompletePendingIn(/*CANCELLED=*/3));
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->InflightTransfers(), 0);
  EXPECT_TRUE(obs->WaitForClosed(std::chrono::milliseconds(100)));
}

TEST(Usb2BackpressureTest, EnforcesEightMiBInflightCapAndRecoversAfterCompletion) {
  TransportSessionConfig cfg{};
  cfg.framing = {.enable_packet = false, .enable_channel = false};
  cfg.usb_max_inflight_out_bytes = 0U;  // Default 8 MiB (kMaxUsbInflightOutBytes)

  testing::Usb2SessionTestHarness harness(cfg);
  auto session = harness.Session();
  ASSERT_NE(session, nullptr);
  auto obs = std::make_shared<RecordingSessionObserver>();
  session->SetObserver(obs);
  ASSERT_TRUE(session->Start());

  // Oversized single video frame above 8 MiB is rejected immediately.
  TransportMediaMetadata video_meta{
      .media_type = 2U, .frame_index = 99U, .droppable = true, .is_closed_rap = false};
  EXPECT_FALSE(session->SendData(
      3U, std::vector<std::byte>(kMaxUsbInflightOutBytes + 1U, std::byte{0xAA}), video_meta));
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->BulkOutDropCount(), 1U);
  EXPECT_EQ(harness.SubmittedOutCount(), 0U);

  // Fill exactly 8 MiB across 8 x 1 MiB video transfers (ch=3, media_type=2).
  constexpr std::size_t kOneMiB = 1024U * 1024U;
  for (int i = 0; i < 8; ++i) {
    video_meta.frame_index = static_cast<uint32_t>(i);
    ASSERT_TRUE(session->SendData(3U, std::vector<std::byte>(kOneMiB, std::byte{0x55}),
                                  video_meta));
  }
  EXPECT_EQ(session->QueuedBytes(), kMaxUsbInflightOutBytes);
  EXPECT_EQ(harness.SubmittedOutCount(), 8U);

  // Any further video write exceeding 8 MiB is dropped without submitting to libusb.
  EXPECT_FALSE(session->SendData(3U, std::vector<std::byte>(1U, std::byte{0x01}), video_meta));
  EXPECT_FALSE(
      session->SendData(3U, std::vector<std::byte>(256U * 1024U, std::byte{0x02}), video_meta));
  EXPECT_EQ(session->QueuedBytes(), kMaxUsbInflightOutBytes);
  EXPECT_EQ(session->BulkOutDropCount(), 3U);
  EXPECT_EQ(harness.SubmittedOutCount(), 8U);

  // Control / KeepAlive / RPC (ch=0 or media_type!=2) MUST succeed using reserved headroom even
  // while video is completely saturated at 8 MiB!
  const auto ctrl_pkt = BytesFromString("USB_CH0_KEEPALIVE");
  const auto audio_pkt = BytesFromString("USB_AUDIO_FRAME");
  ASSERT_TRUE(session->SendData(kChannelControlRpc, ctrl_pkt, {.media_type = 0U}));
  ASSERT_TRUE(session->SendData(2U, audio_pkt, {.media_type = 0U}));
  EXPECT_EQ(session->QueuedBytes(), kMaxUsbInflightOutBytes + ctrl_pkt.size() + audio_pkt.size());
  EXPECT_EQ(harness.SubmittedOutCount(), 10U);
  EXPECT_EQ(session->BulkOutDropCount(), 3U);

  // Completing 2 video transfers + 2 control transfers frees 2 MiB and lets video writes proceed.
  const auto pending = harness.PendingOutTransfers();
  ASSERT_EQ(pending.size(), 10U);
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[0].transfer, /*COMPLETED=*/0));
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[1].transfer, /*COMPLETED=*/0));
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[8].transfer, /*COMPLETED=*/0));
  ASSERT_TRUE(harness.CompleteOutTransfer(pending[9].transfer, /*COMPLETED=*/0));
  EXPECT_EQ(session->QueuedBytes(), 6U * kOneMiB);

  ASSERT_TRUE(session->SendData(3U, std::vector<std::byte>(kOneMiB, std::byte{0x77}), video_meta));
  EXPECT_EQ(session->QueuedBytes(), 7U * kOneMiB);
  EXPECT_EQ(harness.SubmittedOutCount(), 11U);

  // Close cancels all 7 pending OUT transfers; once cancelled callbacks finish, QueuedBytes == 0.
  session->Close();
  EXPECT_EQ(harness.CancelledOutCount(), 7U);
  harness.CompleteAllPendingOut(/*CANCELLED=*/3);
  ASSERT_TRUE(harness.CompletePendingIn(/*CANCELLED=*/3));
  EXPECT_EQ(session->QueuedBytes(), 0U);
  EXPECT_EQ(session->InflightTransfers(), 0);
  EXPECT_TRUE(obs->WaitForClosed(std::chrono::milliseconds(100)));
}

TEST(Tcp3LoopbackTest, Tcp3PriorityQueueControlPreemptsBackloggedVideo) {
  boost::asio::io_context raw_ioc;
  boost::asio::ip::tcp::acceptor acc(
      raw_ioc, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0U));
  const int small_rcv = 65536;
  ASSERT_EQ(::setsockopt(acc.native_handle(), SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv)),
            0);

  // Verify ApplyTcp3SocketOptions sets TCP_NOTSENT_LOWAT=64KiB and bounds SO_SNDBUF.
  {
    boost::asio::ip::tcp::socket opt_sock(raw_ioc);
    opt_sock.open(boost::asio::ip::tcp::v4());
    ApplyTcp3SocketOptions(opt_sock.native_handle(), false, 4U * 1024U * 1024U, 2U * 1024U * 1024U,
                           0x88U);
#ifdef TCP_NOTSENT_LOWAT
    int lowat = 0;
    socklen_t lowat_len = sizeof(lowat);
    ASSERT_EQ(::getsockopt(opt_sock.native_handle(), IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat,
                           &lowat_len),
              0);
    EXPECT_EQ(lowat, static_cast<int>(kTcp3NotSentLowatBytes));
#endif
    int sndbuf = 0;
    socklen_t snd_len = sizeof(sndbuf);
    ASSERT_EQ(::getsockopt(opt_sock.native_handle(), SOL_SOCKET, SO_SNDBUF, &sndbuf, &snd_len), 0);
    // Linux kernel doubles SO_SNDBUF internally; capped <= 2 * kTcp3MaxSendBufferBytes.
    EXPECT_LE(sndbuf, static_cast<int>(kTcp3MaxSendBufferBytes * 2U));
  }

  auto tq = std::make_shared<TaskQueue>("tcp3-prio-test", 1U);
  tq->Start();

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kTcp;
  cli_cfg.remote_addr = {.host = "127.0.0.1", .port = acc.local_endpoint().port()};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};
  cli_cfg.send_buffer_bytes = kTcp3MinSendBufferBytes;

  auto client = std::make_shared<TransportClientTcp3>(cli_cfg, tq);
  ASSERT_TRUE(client->Start());

  boost::asio::ip::tcp::socket peer_sock(raw_ioc);
  acc.accept(peer_sock);
  ASSERT_EQ(
      ::setsockopt(peer_sock.native_handle(), SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv)),
      0);

  // Drain the 17-byte PRC1 hello so the client is connected, then pause reading to induce backlog.
  std::array<std::byte, 17> hello_buf{};
  boost::asio::read(peer_sock, boost::asio::buffer(hello_buf));

  constexpr int kVideoCount = 32;
  constexpr size_t kVideoPayloadBytes = 64U * 1024U;
  TransportMediaMetadata video_meta{
      .media_type = 2U, .frame_index = 0U, .droppable = true, .is_closed_rap = false};
  for (int i = 0; i < kVideoCount; ++i) {
    std::vector<std::byte> payload(kVideoPayloadBytes, std::byte{0x56});
    const std::string tag = "VID_" + std::to_string(i);
    std::memcpy(payload.data(), tag.data(), tag.size());
    video_meta.frame_index = static_cast<uint32_t>(i);
    ASSERT_TRUE(client->SendData(3U, std::move(payload), video_meta));
  }

  // Wait briefly so the kernel send buffer fills and remaining video sits in video_send_queue_.
  const auto backlog_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (client->QueuedBytes() < 1024U * 1024U &&
         std::chrono::steady_clock::now() < backlog_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_GE(client->QueuedBytes(), 1024U * 1024U);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  // Enqueue high-priority control packets behind the video backlog.
  TransportMediaMetadata ctrl_meta{.media_type = 0U};
  ASSERT_TRUE(client->SendData(0U, BytesFromString("CTRL_KA_1"), ctrl_meta));
  ASSERT_TRUE(client->SendData(0U, BytesFromString("CTRL_INPUT_2"), ctrl_meta));

  // Now drain peer_sock and parse every framed packet cleanly.
  struct ReceivedFrame {
    uint8_t ch = 0;
    std::string tag;
  };
  std::vector<ReceivedFrame> received;
  received.reserve(static_cast<size_t>(kVideoCount + 2));

  PacketParser parser(FramingMode{.enable_packet = true, .enable_channel = true});
  std::array<std::byte, 16384> rx_buf{};
  while (received.size() < static_cast<size_t>(kVideoCount + 2)) {
    const size_t n = peer_sock.read_some(boost::asio::buffer(rx_buf));
    ASSERT_GT(n, 0U);
    const bool ok = parser.Feed(
        std::span<const std::byte>(rx_buf.data(), n),
        [&received](uint8_t ch, std::span<const std::byte> payload) {
          const size_t tag_len = std::min<size_t>(payload.size(), 16U);
          std::string raw(reinterpret_cast<const char*>(payload.data()), tag_len);
          if (ch == 3U) {
            const size_t pad = raw.find('V', 4U);
            if (pad != std::string::npos) {
              raw.resize(pad);
            }
          }
          received.push_back(ReceivedFrame{.ch = ch, .tag = std::move(raw)});
        });
    ASSERT_TRUE(ok);
  }

  ASSERT_EQ(received.size(), static_cast<size_t>(kVideoCount + 2));

  int ctrl1_pos = -1;
  int ctrl2_pos = -1;
  int last_vid_pos = -1;
  std::vector<int> video_ids;
  video_ids.reserve(static_cast<size_t>(kVideoCount));
  for (size_t i = 0; i < received.size(); ++i) {
    if (received[i].ch == 0U && received[i].tag == "CTRL_KA_1") {
      ctrl1_pos = static_cast<int>(i);
    } else if (received[i].ch == 0U && received[i].tag == "CTRL_INPUT_2") {
      ctrl2_pos = static_cast<int>(i);
    } else if (received[i].ch == 3U) {
      last_vid_pos = static_cast<int>(i);
      ASSERT_EQ(received[i].tag.rfind("VID_", 0U), 0U);
      video_ids.push_back(std::stoi(received[i].tag.substr(4U)));
    }
  }

  ASSERT_GE(ctrl1_pos, 0);
  ASSERT_GE(ctrl2_pos, 0);
  EXPECT_LT(ctrl1_pos, ctrl2_pos);
  // Both control frames MUST preempt the backlogged video queue.
  EXPECT_LT(ctrl2_pos, last_vid_pos);

  // Video lane remains strictly FIFO.
  ASSERT_EQ(video_ids.size(), static_cast<size_t>(kVideoCount));
  for (int i = 0; i < kVideoCount; ++i) {
    EXPECT_EQ(video_ids[static_cast<size_t>(i)], i);
  }

  EXPECT_TRUE(WaitForQueueDrained(*client, std::chrono::milliseconds(2000)));
  client->Close();
  peer_sock.close();
  acc.close();
  tq->Stop();
}

TEST(Tcp3LoopbackTest, Tcp3DropQueuedMediaPreservesControlAndReportsKernelQueuedBytes) {
  auto tq = std::make_shared<TaskQueue>("tcp3-drop-test", 1U);
  tq->Start();

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};
  srv_cfg.session_send_buffer_bytes = kTcp3MinSendBufferBytes;

  Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 0U;
  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));
  const uint16_t port = server->BoundEndpoint().port;
  ASSERT_GT(port, 0U);

  boost::asio::io_context raw_ioc;
  boost::asio::ip::tcp::socket raw_cli(raw_ioc);
  raw_cli.open(boost::asio::ip::tcp::v4());
  const int small_rcv = 65536;
  ASSERT_EQ(
      ::setsockopt(raw_cli.native_handle(), SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv)),
      0);
  raw_cli.connect(
      boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));

  // Send valid 17-byte PRC1 hello so server accepts the session immediately.
  const auto hello = BuildPrc1Hello(/*enable_channel=*/true, 0x1122334455667788ULL);
  boost::asio::write(raw_cli, boost::asio::buffer(hello));

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  ASSERT_TRUE(sess->Start());

  // Prime with one control message so strand applies socket options before pausing receiver.
  ASSERT_TRUE(sess->SendData(0U, BytesFromString("PRIME")));
  PacketParser parser(FramingMode{.enable_packet = true, .enable_channel = true});
  std::array<std::byte, 16384> rx_buf{};
  bool got_prime = false;
  while (!got_prime) {
    const size_t n = raw_cli.read_some(boost::asio::buffer(rx_buf));
    ASSERT_GT(n, 0U);
    ASSERT_TRUE(parser.Feed(std::span<const std::byte>(rx_buf.data(), n),
                            [&got_prime](uint8_t ch, std::span<const std::byte> payload) {
                              if (ch == 0U && StringFromBytes(payload) == "PRIME") {
                                got_prime = true;
                              }
                            }));
  }

  // Stop reading on raw_cli and backlog 32 droppable P-frames + 1 IDR + 2 control/audio packets.
  constexpr int kDroppableCount = 32;
  constexpr size_t kFrameBytes = 64U * 1024U;
  for (int i = 0; i < kDroppableCount; ++i) {
    std::vector<std::byte> payload(kFrameBytes, std::byte{0x50});
    const std::string tag = "P_" + std::to_string(i);
    std::memcpy(payload.data(), tag.data(), tag.size());
    TransportMediaMetadata p_meta{.media_type = 2U,
                                  .frame_index = static_cast<uint32_t>(i),
                                  .droppable = true,
                                  .is_closed_rap = false};
    ASSERT_TRUE(sess->SendData(3U, std::move(payload), p_meta));
  }

  std::vector<std::byte> idr_payload(4096U, std::byte{0x49});
  std::memcpy(idr_payload.data(), "IDR_KEY", 7U);
  TransportMediaMetadata idr_meta{
      .media_type = 2U, .frame_index = 999U, .droppable = false, .is_closed_rap = true};
  ASSERT_TRUE(sess->SendData(3U, std::move(idr_payload), idr_meta));

  ASSERT_TRUE(sess->SendData(0U, BytesFromString("CTRL_PING"), {.media_type = 0U}));
  ASSERT_TRUE(sess->SendData(2U, BytesFromString("AUDIO_PCM"), {.media_type = 0U}));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (sess->QueuedBytes() < 1024U * 1024U && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_GE(sess->QueuedBytes(), 1024U * 1024U);
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  EXPECT_GT(sess->OldestQueuedAgeMs(), 0U);

  // DropQueuedMedia MUST drop queued droppable video frames ONLY and preserve control/audio/IDR.
  const size_t dropped = sess->DropQueuedMedia(/*skip_front=*/true);
  EXPECT_GT(dropped, 0U);
  EXPECT_LE(dropped, static_cast<size_t>(kDroppableCount));

  // Even after dropping backlogged userspace video, QueuedBytes() still reports kernel TIOCOUTQ +
  // remaining queued frames.
  EXPECT_GT(sess->QueuedBytes(), 4096U);

  const size_t expected_total = static_cast<size_t>(kDroppableCount) - dropped + 3U;
  bool got_ctrl = false;
  bool got_audio = false;
  bool got_idr = false;
  int ctrl_idx = -1;
  int idr_idx = -1;
  std::vector<int> p_ids;
  size_t total_received = 0U;

  while (total_received < expected_total) {
    const size_t n = raw_cli.read_some(boost::asio::buffer(rx_buf));
    ASSERT_GT(n, 0U);
    ASSERT_TRUE(parser.Feed(
        std::span<const std::byte>(rx_buf.data(), n),
        [&](uint8_t ch, std::span<const std::byte> payload) {
          const int cur_idx = static_cast<int>(total_received);
          total_received += 1U;
          if (ch == 0U && StringFromBytes(payload) == "CTRL_PING") {
            got_ctrl = true;
            ctrl_idx = cur_idx;
          } else if (ch == 2U && StringFromBytes(payload) == "AUDIO_PCM") {
            got_audio = true;
          } else if (ch == 3U && payload.size() >= 7U &&
                     std::memcmp(payload.data(), "IDR_KEY", 7U) == 0) {
            got_idr = true;
            idr_idx = cur_idx;
          } else if (ch == 3U && payload.size() >= 3U &&
                     std::memcmp(payload.data(), "P_", 2U) == 0) {
            const size_t tag_len = std::min<size_t>(payload.size(), 8U);
            std::string raw(reinterpret_cast<const char*>(payload.data()), tag_len);
            const size_t pad = raw.find('P', 2U);
            if (pad != std::string::npos) {
              raw.resize(pad);
            }
            p_ids.push_back(std::stoi(raw.substr(2U)));
          }
        }));
  }

  EXPECT_TRUE(got_ctrl);
  EXPECT_TRUE(got_audio);
  EXPECT_TRUE(got_idr);
  EXPECT_LT(ctrl_idx, idr_idx);
  EXPECT_EQ(p_ids.size(), static_cast<size_t>(kDroppableCount) - dropped);
  for (size_t i = 1; i < p_ids.size(); ++i) {
    EXPECT_LT(p_ids[i - 1U], p_ids[i]);
  }
  EXPECT_TRUE(WaitForQueueDrained(*sess, std::chrono::milliseconds(2000)));

  sess->Close();
  raw_cli.close();
  server->Stop();
  tq->Stop();
}

TEST(Tcp3LoopbackTest, ReconnectRetryStripsDuplicatePrc1HelloAndServerClosesTruncatedDrain) {
  // Part A: Client hitting reconnect_confirm_timeout_ms retries reconnect without emitting
  // duplicate PRC1 hello frames ahead of queued control payloads.
  {
    boost::asio::io_context raw_ioc;
    boost::asio::ip::tcp::acceptor acc(
        raw_ioc, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0U));

    auto tq = std::make_shared<TaskQueue>("tcp3-prc1-retry", 1U);
    tq->Start();

    TransportClientConfig cli_cfg{};
    cli_cfg.type = TransportType::kTcp;
    cli_cfg.remote_addr = {.host = "127.0.0.1", .port = acc.local_endpoint().port()};
    cli_cfg.framing = {.enable_packet = true, .enable_channel = true};

    Tcp3TimingConfig timing{};
    timing.recovery_window_ms = 3000U;
    timing.reconnect_attempt_timeout_ms = 80U;
    timing.reconnect_confirm_timeout_ms = 80U;

    auto client = std::make_shared<TransportClientTcp3>(cli_cfg, tq, timing);
    auto cli_obs = std::make_shared<RecordingSessionObserver>();
    client->SetObserver(cli_obs);
    ASSERT_TRUE(client->Start());

    boost::asio::ip::tcp::socket peer1(raw_ioc);
    acc.accept(peer1);
    std::array<std::byte, 17> hello1{};
    boost::asio::read(peer1, boost::asio::buffer(hello1));
    uint64_t token1 = 0U;
    size_t prefix1 = 0U;
    ASSERT_EQ(ClassifyHelloPrefix(hello1, &token1, &prefix1), HelloClassification::kMatched);
    EXPECT_EQ(token1, client->ReconnectToken());

    // Drop peer1 so client enters recovery.
    peer1.close();
    ASSERT_TRUE(cli_obs->WaitForRecovering(1, std::chrono::milliseconds(1000)));

    // Accept reconnect attempt #1 (peer2), hold silently without replying so
    // reconnect_confirm_timer_ fires and triggers a second reconnect + PRC1 hello enqueue.
    boost::asio::ip::tcp::socket peer2(raw_ioc);
    acc.accept(peer2);

    boost::asio::ip::tcp::socket peer3(raw_ioc);
    acc.accept(peer3);
    peer2.close();

    // First 17 bytes on peer3 MUST be exactly one PRC1 hello.
    std::array<std::byte, 17> hello3{};
    boost::asio::read(peer3, boost::asio::buffer(hello3));
    uint64_t token3 = 0U;
    size_t prefix3 = 0U;
    ASSERT_EQ(ClassifyHelloPrefix(hello3, &token3, &prefix3), HelloClassification::kMatched);
    EXPECT_EQ(token3, token1);

    // Send a server confirmation frame on peer3 so client exits recovery cleanly.
    std::vector<std::byte> confirm_wire;
    ASSERT_TRUE(EncodeFrame(FramingMode{.enable_packet = true, .enable_channel = true},
                            kChannelControlRpc, BytesFromString("CONFIRM"), confirm_wire));
    boost::asio::write(peer3, boost::asio::buffer(confirm_wire));
    ASSERT_TRUE(cli_obs->WaitForRecovered(1, std::chrono::milliseconds(1000)));

    // Next frame from client MUST be AFTER_RETRY on ch=0 (never a duplicate 0xFE PRC1 hello).
    ASSERT_TRUE(client->SendData(kChannelControlRpc, BytesFromString("AFTER_RETRY")));

    PacketParser parser(FramingMode{.enable_packet = true, .enable_channel = true});
    std::vector<std::pair<uint8_t, std::string>> frames;
    std::array<std::byte, 256> rx{};
    while (frames.empty()) {
      const size_t n = peer3.read_some(boost::asio::buffer(rx));
      ASSERT_GT(n, 0U);
      ASSERT_TRUE(parser.Feed(std::span<const std::byte>(rx.data(), n),
                              [&frames](uint8_t ch, std::span<const std::byte> payload) {
                                frames.emplace_back(ch, StringFromBytes(payload));
                              }));
    }
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].first, kChannelControlRpc);
    EXPECT_EQ(frames[0].second, "AFTER_RETRY");

    client->Close();
    peer3.close();
    acc.close();
    tq->Stop();
  }

  // Part B: Server DrainReconnectHello closes socket on premature EOF instead of promoting it.
  {
    auto tq = std::make_shared<TaskQueue>("tcp3-drain-eof", 1U);
    tq->Start();
    TransportServerConfig srv_cfg{};
    srv_cfg.type = TransportType::kTcp;
    srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};
    auto srv = std::make_shared<TransportServerTcp3>(srv_cfg, tq);
    auto obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(srv->Start(obs));

    boost::asio::io_context raw_ioc;
    boost::asio::ip::tcp::socket raw_cli(raw_ioc);
    raw_cli.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"),
                                                   srv->BoundEndpoint().port));
    // Write only 8 bytes of a 17-byte PRC1 hello and close immediately.
    const auto full_hello = BuildPrc1Hello(/*enable_channel=*/true, 0xAABBCCDDEEFF0011ULL);
    boost::asio::write(raw_cli, boost::asio::buffer(full_hello.data(), 8U));
    raw_cli.close();

    EXPECT_FALSE(obs->WaitForSessions(1U, std::chrono::milliseconds(150)));
    srv->Stop();
    tq->Stop();
  }
}

TEST(TransportTeardownTest, CloseRacingWithTaskQueueStopNeverDeadlocks) {
  const std::string suffix = std::to_string(::getpid());
  const std::string ls_name = "openpico_race_ls_" + suffix;
  const std::string dom_path = "/tmp/openpico_race_dom_" + suffix;

  const auto start_tp = std::chrono::steady_clock::now();
  for (int iter = 0; iter < 15; ++iter) {
    auto tq = std::make_shared<TaskQueue>("race-tq", 2U);
    tq->Start();

    TransportServerConfig tcp_cfg{};
    tcp_cfg.type = TransportType::kTcp;
    tcp_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto tcp_srv = CreateTransportServer(tcp_cfg, tq);
    auto tcp_obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(tcp_srv->Start(tcp_obs));

    TransportClientConfig cli_cfg{};
    cli_cfg.type = TransportType::kTcp;
    cli_cfg.remote_addr = {.host = "127.0.0.1", .port = tcp_srv->BoundEndpoint().port};
    auto tcp_cli = CreateTransportClient(cli_cfg, tq);
    ASSERT_TRUE(tcp_cli->Start());

    TransportServerConfig ls_cfg{};
    ls_cfg.type = TransportType::kLocalStream;
    ls_cfg.local_addr.host = ls_name;
    auto ls_srv = CreateTransportServer(ls_cfg, tq);
    auto ls_obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(ls_srv->Start(ls_obs));

    TransportSessionConfig udp_cfg{};
    udp_cfg.type = TransportType::kUdp;
    udp_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    auto udp = CreateTransportSession(udp_cfg, tq);
    ASSERT_TRUE(udp->Start());

    TransportServerConfig dom_cfg{};
    dom_cfg.type = TransportType::kDomain;
    dom_cfg.local_addr.host = dom_path;
    auto dom_srv = CreateTransportServer(dom_cfg, tq);
    auto dom_obs = std::make_shared<RecordingServerObserver>();
    ASSERT_TRUE(dom_srv->Start(dom_obs));

    // Race TaskQueue::Stop() directly against transport Close()/Stop() from another thread.
    std::thread stopper([&tq]() { tq->Stop(); });
    tcp_cli->Close();
    tcp_srv->Stop();
    ls_srv->Stop();
    udp->Close();
    dom_srv->Stop();
    stopper.join();

    // Also stress concurrent Start/Stop lifecycle serialization on TaskQueue.
    std::thread starter([&tq]() { tq->Start(); });
    tq->Stop();
    starter.join();
    tq->Stop();
  }
  (void)::unlink(dom_path.c_str());

  const auto elapsed = std::chrono::steady_clock::now() - start_tp;
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 15);
}

TEST(DomainLoopbackTest, RefusesNonSocketSetsMode0600AndShmUses0600) {
  const std::string pid_str = std::to_string(::getpid());
  const std::string reg_path = "/tmp/openpico_dom_nonsock_" + pid_str;
  {
    std::ofstream out(reg_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "keep_domain_file";
  }

  TransportServerConfig bad_cfg{};
  bad_cfg.type = TransportType::kDomain;
  bad_cfg.local_addr.host = reg_path;
  auto bad_srv = CreateTransportServer(bad_cfg);
  auto bad_obs = std::make_shared<RecordingServerObserver>();
  EXPECT_FALSE(bad_srv->Start(bad_obs));

  struct stat reg_st{};
  ASSERT_EQ(::lstat(reg_path.c_str(), &reg_st), 0);
  EXPECT_TRUE(S_ISREG(reg_st.st_mode));
  (void)::unlink(reg_path.c_str());

  // Valid Domain server sets mode 0600 and accepts same-UID SO_PEERCRED client.
  const std::string sock_path = "/tmp/openpico_dom_sec_" + pid_str;
  (void)::unlink(sock_path.c_str());
  auto tq = std::make_shared<TaskQueue>("dom-sec", 1U);
  tq->Start();

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kDomain;
  srv_cfg.local_addr.host = sock_path;
  srv_cfg.fd_sharing_flag = true;
  srv_cfg.socket_mode = 0600U;
  auto srv = CreateTransportServer(srv_cfg, tq);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(srv->Start(srv_obs));

  struct stat sock_st{};
  ASSERT_EQ(::lstat(sock_path.c_str(), &sock_st), 0);
  EXPECT_TRUE(S_ISSOCK(sock_st.st_mode));
  EXPECT_EQ(sock_st.st_mode & 0777U, 0600U);

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kDomain;
  cli_cfg.remote_addr.host = sock_path;
  cli_cfg.fd_sharing_flag = true;
  auto cli = CreateTransportClient(cli_cfg, tq);
  ASSERT_TRUE(cli->Start());
  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  sess->SetObserver(sess_obs);
  ASSERT_TRUE(sess->Start());

  UniqueFd memfd(::memfd_create("openpico_dom_sec_fd", MFD_CLOEXEC));
  ASSERT_TRUE(memfd.Valid());
  ASSERT_TRUE(cli->SendFd(memfd.Get(), BytesFromString("same_uid_ok")));
  ASSERT_TRUE(sess_obs->WaitForFds(1U, std::chrono::milliseconds(1000)));
  auto [rx_fd, rx_meta] = sess_obs->TakeFirstFd();
  EXPECT_TRUE(rx_fd.Valid());
  EXPECT_EQ(rx_meta, "same_uid_ok");

  cli->Close();
  sess->Close();
  srv->Stop();
  tq->Stop();

  // Verify SharedSingleBuffer creates SHM with strict 0600 permissions.
  const std::string shm_name = "openpico_shm_perm_" + pid_str;
  SharedSingleBuffer shm;
  ASSERT_TRUE(shm.Init(shm_name, 4096U));
  const std::string dev_shm_path = "/dev/shm/" + shm_name;
  struct stat shm_st{};
  ASSERT_EQ(::stat(dev_shm_path.c_str(), &shm_st), 0);
  EXPECT_EQ(shm_st.st_mode & 0777U, 0600U);
  shm.Close();
  SharedSingleBuffer::Unlink(shm_name);
}

TEST(Tcp3LoopbackTest, BatchedWritevPartialWritesMixedSizesAndTcpInfoFields) {
  TcpInfoSnapshot invalid_snap{};
  EXPECT_FALSE(PollLinuxTcpInfo(-1, &invalid_snap));
  EXPECT_FALSE(PollLinuxTcpInfo(0, nullptr));

  auto tq = std::make_shared<TaskQueue>("tcp3-batch-mix", 2U);
  tq->Start();

  Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 5000U;
  timing.hello_peek_timeout_ms = 2000U;

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};
  srv_cfg.session_send_buffer_bytes = kTcp3MinSendBufferBytes;
  srv_cfg.session_recv_buffer_bytes = kTcp3MinSendBufferBytes;

  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));

  TransportClientConfig cli_cfg{};
  cli_cfg.type = TransportType::kTcp;
  cli_cfg.remote_addr = {.host = "127.0.0.1", .port = server->BoundEndpoint().port};
  cli_cfg.framing = {.enable_packet = true, .enable_channel = true};
  cli_cfg.send_buffer_bytes = kTcp3MinSendBufferBytes;
  cli_cfg.recv_buffer_bytes = kTcp3MinSendBufferBytes;

  auto client = std::make_shared<TransportClientTcp3>(cli_cfg, tq, timing);
  auto cli_obs = std::make_shared<RecordingSessionObserver>();
  client->SetObserver(cli_obs);
  ASSERT_TRUE(client->Start());

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(2000)));
  auto sess = srv_obs->Sessions()[0];
  auto sess_obs = std::make_shared<RecordingSessionObserver>();
  sess->SetObserver(sess_obs);
  ASSERT_TRUE(sess->Start());

  // Mixed sizes from 1 B to 192 KiB force both 16-frame writev batches AND partial writev splits.
  const std::array<size_t, 8> sizes = {
      1U, 5U, 17U, 1400U, 16384U, 32773U, 65537U, 196608U,
  };
  constexpr size_t kFrameCount = 80U;
  std::vector<std::pair<uint8_t, std::string>> expected_c2s;
  std::vector<std::pair<uint8_t, std::string>> expected_s2c;
  expected_c2s.reserve(kFrameCount);
  expected_s2c.reserve(kFrameCount);

  for (size_t i = 0U; i < kFrameCount; ++i) {
    const size_t sz = sizes[i % sizes.size()];
    const uint8_t ch = static_cast<uint8_t>((i % 4U) + 1U);
    const char fill = static_cast<char>('A' + (i % 26U));
    std::string body(sz, fill);
    if (sz >= 6U) {
      const std::string hdr = std::to_string(i);
      std::memcpy(body.data(), hdr.data(), std::min(hdr.size(), sz));
    }
    TransportMediaMetadata meta{};
    meta.media_type = (ch == 3U) ? 2U : 0U;
    expected_c2s.emplace_back(ch, body);
    ASSERT_TRUE(client->SendData(ch, BytesFromString(body), meta));

    std::string reply(sz, static_cast<char>('a' + (i % 26U)));
    expected_s2c.emplace_back(ch, reply);
    ASSERT_TRUE(sess->SendData(ch, BytesFromString(reply), meta));
  }

  ASSERT_TRUE(sess_obs->WaitForMessages(kFrameCount, std::chrono::milliseconds(5000)));
  ASSERT_TRUE(cli_obs->WaitForMessages(kFrameCount, std::chrono::milliseconds(5000)));
  EXPECT_TRUE(WaitForQueueDrained(*client, std::chrono::milliseconds(2000)));
  EXPECT_TRUE(WaitForQueueDrained(*sess, std::chrono::milliseconds(2000)));

  // Verify per-lane FIFO ordering and 100% byte-exact integrity in both directions.
  auto verify_lanes = [](const std::vector<RecordingSessionObserver::Message>& got,
                         const std::vector<std::pair<uint8_t, std::string>>& exp) {
    ASSERT_EQ(got.size(), exp.size());
    std::vector<std::pair<uint8_t, std::string>> exp_ctrl;
    std::vector<std::pair<uint8_t, std::string>> exp_vid;
    for (const auto& item : exp) {
      if (item.first == 3U) {
        exp_vid.push_back(item);
      } else {
        exp_ctrl.push_back(item);
      }
    }
    std::vector<std::pair<uint8_t, std::string>> got_ctrl;
    std::vector<std::pair<uint8_t, std::string>> got_vid;
    for (const auto& msg : got) {
      if (msg.channel == 3U) {
        got_vid.emplace_back(msg.channel, msg.body);
      } else {
        got_ctrl.emplace_back(msg.channel, msg.body);
      }
    }
    EXPECT_EQ(got_ctrl, exp_ctrl);
    EXPECT_EQ(got_vid, exp_vid);
  };
  verify_lanes(sess_obs->Messages(), expected_c2s);
  verify_lanes(cli_obs->Messages(), expected_s2c);

  // Verify Linux UAPI TCP_INFO fields (including glibc-2.39-safe bytes_sent & snd_wnd_bytes).
  TcpInfoSnapshot cli_snap{};
  ASSERT_TRUE(client->PollTcpInfo(&cli_snap));
  EXPECT_EQ(cli_snap.valid, 1U);
  EXPECT_GT(cli_snap.bytes_sent, 100000U);
  EXPECT_GT(cli_snap.cwnd_bytes, 0U);
  EXPECT_GT(cli_snap.snd_wnd_bytes, 0U);

  TcpInfoSnapshot srv_snap{};
  ASSERT_TRUE(sess->PollTcpInfo(&srv_snap));
  EXPECT_EQ(srv_snap.valid, 1U);
  EXPECT_GT(srv_snap.bytes_sent, 100000U);
  EXPECT_GT(srv_snap.cwnd_bytes, 0U);
  EXPECT_GT(srv_snap.snd_wnd_bytes, 0U);

  client->Close();
  sess->Close();
  server->Stop();
  tq->Stop();
}

TEST(Tcp3LoopbackTest, BatchedWritevDropDuringActiveFlightPreservesAtomicityAndControlPreemption) {
  auto tq = std::make_shared<TaskQueue>("tcp3-batch-drop", 2U);
  tq->Start();

  TransportServerConfig srv_cfg{};
  srv_cfg.type = TransportType::kTcp;
  srv_cfg.local_addr = {.host = "127.0.0.1", .port = 0U};
  srv_cfg.session_framing = {.enable_packet = true, .enable_channel = true};
  srv_cfg.session_send_buffer_bytes = kTcp3MinSendBufferBytes;

  Tcp3TimingConfig timing{};
  timing.first_byte_watchdog_ms = 0U;
  auto server = std::make_shared<TransportServerTcp3>(srv_cfg, tq, timing);
  auto srv_obs = std::make_shared<RecordingServerObserver>();
  ASSERT_TRUE(server->Start(srv_obs));

  boost::asio::io_context raw_ioc;
  boost::asio::ip::tcp::socket raw_cli(raw_ioc);
  raw_cli.open(boost::asio::ip::tcp::v4());
  const int small_rcv = 65536;
  ASSERT_EQ(
      ::setsockopt(raw_cli.native_handle(), SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv)),
      0);
  raw_cli.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"),
                                                 server->BoundEndpoint().port));
  const auto hello = BuildPrc1Hello(/*enable_channel=*/true, 0xCAFEBABE12345678ULL);
  boost::asio::write(raw_cli, boost::asio::buffer(hello));

  ASSERT_TRUE(srv_obs->WaitForSessions(1U, std::chrono::milliseconds(1000)));
  auto sess = srv_obs->Sessions()[0];
  ASSERT_TRUE(sess->Start());

  // Prime so socket options are applied before pausing reads.
  ASSERT_TRUE(sess->SendData(0U, BytesFromString("GO")));
  PacketParser parser(FramingMode{.enable_packet = true, .enable_channel = true});
  std::array<std::byte, 32768> rx_buf{};
  bool primed = false;
  while (!primed) {
    const size_t n = raw_cli.read_some(boost::asio::buffer(rx_buf));
    ASSERT_GT(n, 0U);
    ASSERT_TRUE(parser.Feed(std::span<const std::byte>(rx_buf.data(), n),
                            [&primed](uint8_t ch, std::span<const std::byte> body) {
                              if (ch == 0U && StringFromBytes(body) == "GO") {
                                primed = true;
                              }
                            }));
  }

  // Enqueue 96 x 16 KB droppable video frames (guaranteed multi-frame writev batches + backlog).
  constexpr int kVideoCount = 96;
  constexpr size_t kFrameSz = 16U * 1024U;
  for (int i = 0; i < kVideoCount; ++i) {
    std::vector<std::byte> payload(kFrameSz, std::byte{0x5A});
    const std::string tag = "B_" + std::to_string(i);
    std::memcpy(payload.data(), tag.data(), tag.size());
    TransportMediaMetadata meta{.media_type = 2U,
                                .frame_index = static_cast<uint32_t>(i),
                                .droppable = true,
                                .is_closed_rap = false};
    ASSERT_TRUE(sess->SendData(3U, std::move(payload), meta));
  }

  // Add an IDR and 4 control packets while video batches are backlogged / in flight.
  std::vector<std::byte> idr(8192U, std::byte{0x4B});
  std::memcpy(idr.data(), "IDR_END", 7U);
  ASSERT_TRUE(sess->SendData(3U, std::move(idr),
                             {.media_type = 2U,
                              .frame_index = 1000U,
                              .droppable = false,
                              .is_closed_rap = true}));
  for (int c = 0; c < 4; ++c) {
    ASSERT_TRUE(
        sess->SendData(0U, BytesFromString("CTRL_" + std::to_string(c)), {.media_type = 0U}));
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (sess->QueuedBytes() < 512U * 1024U && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_GE(sess->QueuedBytes(), 512U * 1024U);

  // DropQueuedMedia while a multi-frame video batch is active MUST preserve wire framing integrity.
  const size_t dropped = sess->DropQueuedMedia(/*skip_front=*/true);
  EXPECT_GT(dropped, 0U);
  EXPECT_LE(dropped, static_cast<size_t>(kVideoCount));

  const size_t expected_total = static_cast<size_t>(kVideoCount) - dropped + 5U;
  size_t total_rx = 0U;
  int last_ctrl_idx = -1;
  int idr_idx = -1;
  std::vector<std::string> ctrl_tags;
  std::vector<int> vid_ids;

  while (total_rx < expected_total) {
    const size_t n = raw_cli.read_some(boost::asio::buffer(rx_buf));
    ASSERT_GT(n, 0U);
    ASSERT_TRUE(parser.Feed(
        std::span<const std::byte>(rx_buf.data(), n),
        [&](uint8_t ch, std::span<const std::byte> body) {
          const int cur = static_cast<int>(total_rx);
          total_rx += 1U;
          if (ch == 0U) {
            ctrl_tags.push_back(StringFromBytes(body));
            last_ctrl_idx = cur;
          } else if (ch == 3U && body.size() == 8192U &&
                     std::memcmp(body.data(), "IDR_END", 7U) == 0) {
            idr_idx = cur;
          } else if (ch == 3U && body.size() == kFrameSz &&
                     std::memcmp(body.data(), "B_", 2U) == 0) {
            std::string raw(reinterpret_cast<const char*>(body.data()), 8U);
            const size_t pad = raw.find('Z', 2U);
            if (pad != std::string::npos) {
              raw.resize(pad);
            }
            vid_ids.push_back(std::stoi(raw.substr(2U)));
          }
        }));
  }

  ASSERT_EQ(ctrl_tags.size(), 4U);
  EXPECT_EQ(ctrl_tags[0], "CTRL_0");
  EXPECT_EQ(ctrl_tags[3], "CTRL_3");
  ASSERT_GE(idr_idx, 0);
  EXPECT_LT(last_ctrl_idx, idr_idx);
  EXPECT_EQ(vid_ids.size(), static_cast<size_t>(kVideoCount) - dropped);
  for (size_t i = 1U; i < vid_ids.size(); ++i) {
    EXPECT_LT(vid_ids[i - 1U], vid_ids[i]);
  }
  EXPECT_TRUE(WaitForQueueDrained(*sess, std::chrono::milliseconds(2000)));

  sess->Close();
  raw_cli.close();
  server->Stop();
  tq->Stop();
}

}  // namespace
}  // namespace openpico::base
