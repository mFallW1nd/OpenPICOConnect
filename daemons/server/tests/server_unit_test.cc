#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/client/pico_connect_external.h"
#include "openpico/client/streaming_client.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/server/control_shim_server.h"
#include "openpico/server/server_cli.h"
#include "openpico/server/streaming_service_daemon.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/session.pb.h"

namespace openpico::server {
namespace {

using namespace std::chrono_literals;

std::string UniqueTempPath(std::string_view prefix, std::string_view suffix) {
  return "/tmp/" + std::string(prefix) + "_" + std::to_string(::getpid()) + "_" +
         protocol::GenerateRandomId(6U) + std::string(suffix);
}

std::string SendControlShimCommand(const std::string& sock_path, std::string_view line) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return {};
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path.c_str());
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }
  std::string msg(line);
  if (msg.empty() || msg.back() != '\n') {
    msg.push_back('\n');
  }
  const ssize_t wr = ::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL);
  if (wr <= 0) {
    ::close(fd);
    return {};
  }
  std::string reply;
  char buf[512]{};
  const ssize_t rd = ::recv(fd, buf, sizeof(buf) - 1U, 0);
  if (rd > 0) {
    reply.assign(buf, static_cast<size_t>(rd));
  }
  ::close(fd);
  while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) {
    reply.pop_back();
  }
  return reply;
}

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

StreamingServiceDaemonConfig MakeIsolatedDaemonConfig(const std::string& pipe_path,
                                                      const std::string& shim_path = {}) {
  StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = pipe_path;
  cfg.control_shim_path = shim_path;
  cfg.region = "CN";
  cfg.acquire_instance_lock = false;

  cfg.peer_config.detector_config.enable_tcp_server = true;
  cfg.peer_config.detector_config.tcp_bind_host = "127.0.0.1";
  cfg.peer_config.detector_config.tcp_bind_port = 0U;
  cfg.peer_config.detector_config.enable_usb_server = false;
  cfg.peer_config.detector_config.enable_mdns = false;
  cfg.peer_config.detector_config.enable_broadcast = false;
  cfg.peer_config.detector_config.enable_manual = true;
  cfg.peer_config.detector_config.manual_config.bind_host = "127.0.0.1";
  cfg.peer_config.detector_config.manual_config.bind_port = 0U;

  cfg.remote_config.cache_file_path = UniqueTempPath("openpico_rc", ".json");
  cfg.remote_config.opt_in_network_fetch = false;

  cfg.session_config.enable_pipewire = false;
  cfg.session_config.enable_udp_probe = false;
  cfg.session_config.custom_audio_backend =
      std::make_shared<media::audio::NullTestAudioBackend>();
  cfg.session_config.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_audio_restore", ".json");
  return cfg;
}

// -----------------------------------------------------------------------------
// 1. CLI Argument Parsing Tests
// -----------------------------------------------------------------------------

TEST(ServerCliTest, DefaultsAndEnvFallback) {
  const char* argv[] = {"openpico-server"};
  auto parsed = ParseServerCliArgs(1, argv, "OVERSEA");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->pipe_path, "/tmp/pico_connect_pipe");
  EXPECT_EQ(parsed->tcp_ipc_port, 0U);
  EXPECT_EQ(parsed->control_shim_path, "/tmp/ps_server_control_swan");
  EXPECT_EQ(parsed->region, "OVERSEA");
  EXPECT_TRUE(parsed->enable_usb);
  EXPECT_TRUE(parsed->enable_mdns);
  EXPECT_TRUE(parsed->enable_broadcast);
  EXPECT_TRUE(parsed->enable_manual);
  EXPECT_TRUE(parsed->enable_pipewire);
  EXPECT_FALSE(parsed->show_help);
  EXPECT_FALSE(parsed->show_version);
}

TEST(ServerCliTest, ExplicitFlagsHelpVersionAndValidation) {
  {
    const char* argv[] = {
        "openpico-server", "--pipe-path",     "/tmp/custom.sock", "--tcp-ipc-port", "54000",
        "--control-shim-path", "",            "--region",         "ttp",            "--no-usb",
        "--no-mdns",       "--no-broadcast",  "--no-manual",      "--no-pipewire",  "--log-level",
        "debug",
    };
    auto parsed = ParseServerCliArgs(static_cast<int>(std::size(argv)), argv, "CN");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->pipe_path, "/tmp/custom.sock");
    EXPECT_EQ(parsed->tcp_ipc_port, 54000U);
    EXPECT_TRUE(parsed->control_shim_path.empty());
    EXPECT_EQ(parsed->region, "TTP");
    EXPECT_FALSE(parsed->enable_usb);
    EXPECT_FALSE(parsed->enable_mdns);
    EXPECT_FALSE(parsed->enable_broadcast);
    EXPECT_FALSE(parsed->enable_manual);
    EXPECT_FALSE(parsed->enable_pipewire);
    EXPECT_EQ(parsed->log_level, spdlog::level::debug);
  }
  {
    const char* argv[] = {"openpico-server", "--version"};
    auto parsed = ParseServerCliArgs(2, argv);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->show_version);
    EXPECT_NE(FormatServerVersionText().find("openpico-server"), std::string::npos);
  }
  {
    const char* argv[] = {"openpico-server", "--help"};
    auto parsed = ParseServerCliArgs(2, argv);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->show_help);
    EXPECT_NE(FormatServerHelpText().find("--pipe-path"), std::string::npos);
  }
  {
    const char* argv[] = {"openpico-server", "--region", "MARS"};
    EXPECT_FALSE(ParseServerCliArgs(3, argv).has_value());
  }
  {
    const char* argv[] = {"openpico-server", "--tcp-ipc-port", "99999"};
    EXPECT_FALSE(ParseServerCliArgs(3, argv).has_value());
  }
  {
    const char* argv[] = {"openpico-server", "--unknown-flag"};
    EXPECT_FALSE(ParseServerCliArgs(2, argv).has_value());
  }
}

// -----------------------------------------------------------------------------
// 2. Control Shim Server Tests
// -----------------------------------------------------------------------------

TEST(ControlShimServerTest, HandlesPermissionStatusUnknownAndUnlinks) {
  const std::string sock_path = UniqueTempPath("openpico_shim", ".sock");
  ControlShimServer shim(sock_path, nullptr, []() { return R"({"ok":true,"daemon":"test"})"; });
  ASSERT_TRUE(shim.Start());
  EXPECT_TRUE(shim.IsRunning());

  struct stat st {};
  ASSERT_EQ(::stat(sock_path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600U);

  EXPECT_EQ(SendControlShimCommand(sock_path, "check_permission microphone"), "authorized");
  EXPECT_EQ(SendControlShimCommand(sock_path, "request_permission microphone"), "success");
  const std::string status = SendControlShimCommand(sock_path, "status");
  const auto j = nlohmann::json::parse(status, nullptr, false);
  ASSERT_FALSE(j.is_discarded());
  EXPECT_TRUE(j.value("ok", false));
  EXPECT_EQ(SendControlShimCommand(sock_path, "bogus_cmd"), "failed command-not-implement");

  shim.Stop();
  EXPECT_FALSE(shim.IsRunning());
  EXPECT_FALSE(std::filesystem::exists(sock_path));
}

// -----------------------------------------------------------------------------
// 3. Local IPC: All 6 Roles, Lazy PeerServiceManager Start/Stop & TCP Opt-In
// -----------------------------------------------------------------------------

TEST(StreamingServiceDaemonTest, AllSixRolesLazyPeerLifecycleAndInvalidRoleRejection) {
  const std::string pipe_path = UniqueTempPath("openpico_ipc", ".sock");
  const std::string shim_path = UniqueTempPath("openpico_ctrl", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path, shim_path);
  cfg.enable_tcp_ipc = true;
  cfg.tcp_ipc_port = 0U;

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());
  ASSERT_TRUE(daemon.IsRunning());
  EXPECT_EQ(daemon.ResolvedPipePath(), pipe_path);
  EXPECT_GT(daemon.BoundTcpIpcPort(), 0U);

  // PeerServiceManager must NOT be running until first local client attaches (WP-3 §5.2).
  EXPECT_FALSE(daemon.PeerManager()->IsRunning());
  EXPECT_EQ(daemon.ConnectedLocalClientCount(), 0U);

  // Unknown client role must be rejected with kInvalidClientType.
  {
    client::StreamingClientConfig bad_cfg{};
    bad_cfg.mode = client::StreamingClientMode::kLocalStream;
    bad_cfg.endpoint_host = pipe_path;
    auto bad_cli = client::StreamingClient::Create(bad_cfg);
    const auto res = bad_cli->ConnectToServiceSync("bad_app", "UnknownRole");
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res, common::errors::service::kInvalidClientType);
  }
  EXPECT_FALSE(daemon.PeerManager()->IsRunning());

  // Connect all 6 verified roles (mixing LocalStream and opt-in TCP IPC).
  const std::vector<protocol::ClientRole> roles = {
      protocol::ClientRole::kPicoConnectExternal,
      protocol::ClientRole::kSteamVrDriver,
      protocol::ClientRole::kOpenXrRuntimeApp,
      protocol::ClientRole::kStreamingControl,
      protocol::ClientRole::kStreamingSceneRender,
      protocol::ClientRole::kOpenXrRuntimeEngine,
  };

  std::vector<std::shared_ptr<client::StreamingClient>> clients;
  for (size_t i = 0; i < roles.size(); ++i) {
    client::StreamingClientConfig ccfg{};
    if (i % 2U == 0U) {
      ccfg.mode = client::StreamingClientMode::kLocalStream;
      ccfg.endpoint_host = pipe_path;
    } else {
      ccfg.mode = client::StreamingClientMode::kTcp;
      ccfg.endpoint_host = "127.0.0.1";
      ccfg.endpoint_port = daemon.BoundTcpIpcPort();
    }
    auto cli = client::StreamingClient::Create(ccfg);
    const auto res = cli->ConnectToServiceSync("client_" + std::to_string(i), roles[i]);
    ASSERT_TRUE(res.ok()) << "role=" << protocol::ToString(roles[i]) << " err=" << res.ToString();
    EXPECT_EQ(cli->GetServiceVersion(), "2.5.6.7");
    EXPECT_EQ(cli->GetServiceId(), daemon.LocalServiceId());
    clients.push_back(std::move(cli));
  }

  EXPECT_TRUE(daemon.PeerManager()->IsRunning());
  EXPECT_EQ(daemon.ConnectedLocalClientCount(), roles.size());

  // Verify live StatusJson via control shim reflects 6 local clients.
  const std::string status_str = SendControlShimCommand(shim_path, "status");
  const auto status_json = nlohmann::json::parse(status_str, nullptr, false);
  ASSERT_FALSE(status_json.is_discarded());
  EXPECT_EQ(status_json.value("local_clients", 0U), roles.size());
  EXPECT_EQ(status_json.value("service_id", ""), daemon.LocalServiceId());

  // Disconnect all clients and verify lazy PeerServiceManager stop.
  for (auto& cli : clients) {
    (void)cli->DisconnectFromService();
  }
  clients.clear();

  EXPECT_TRUE(WaitUntil([&]() { return daemon.ConnectedLocalClientCount() == 0U; }));
  EXPECT_TRUE(WaitUntil([&]() { return !daemon.PeerManager()->IsRunning(); }));

  daemon.Stop();
  EXPECT_FALSE(std::filesystem::exists(pipe_path));
  EXPECT_FALSE(std::filesystem::exists(shim_path));
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// 4. Compatible Session RPCs (0x7D1 / 0x7D2) & Graceful Shutdown (0xBB9)
// -----------------------------------------------------------------------------

TEST(StreamingServiceDaemonTest, SessionRpcsAndGracefulDisconnectClient0xBB9) {
  const std::string pipe_path = UniqueTempPath("openpico_sess", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::promise<common::Result> disc_prom;
  auto disc_fut = disc_prom.get_future();
  std::atomic<bool> disc_fired{false};

  client::StreamingClientConfig ccfg{};
  ccfg.mode = client::StreamingClientMode::kLocalStream;
  ccfg.endpoint_host = pipe_path;
  client::StreamingClientCallbacks cbs{};
  cbs.on_disconnect = [&](const common::Result& reason) {
    if (!disc_fired.exchange(true, std::memory_order_acq_rel)) {
      disc_prom.set_value(reason);
    }
  };

  auto cli = client::StreamingClient::Create(ccfg, cbs);
  ASSERT_TRUE(cli->ConnectToServiceSync("app", protocol::ClientRole::kPicoConnectExternal).ok());

  // StartSession (0x7D1).
  std::promise<std::pair<common::Result, std::string>> start_prom;
  auto start_fut = start_prom.get_future();
  common::SessionParam sp{};
  sp.session_id = "sess_001";
  sp.description = "desktop";
  cli->StartSession(sp, [&](const common::Result& res, std::string_view sid) {
    start_prom.set_value({res, std::string(sid)});
  });
  ASSERT_EQ(start_fut.wait_for(2s), std::future_status::ready);
  const auto [start_res, start_sid] = start_fut.get();
  ASSERT_TRUE(start_res.ok()) << start_res.ToString();
  EXPECT_EQ(start_sid, "sess_001");

  // CreateStream (0x7D2).
  std::promise<common::Result> create_prom;
  auto create_fut = create_prom.get_future();
  common::VideoStream vs{};
  vs.stream_id = "vid_001";
  vs.description = "display_0";
  cli->CreateStream("sess_001", vs,
                    [&](const common::Result& res,
                        std::shared_ptr<protocol::BoundMediaChannel> ch) {
                      (void)ch;
                      create_prom.set_value(res);
                    });
  ASSERT_EQ(create_fut.wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(create_fut.get().ok());

  // DestroyStream (0x7D2).
  std::promise<common::Result> destroy_prom;
  auto destroy_fut = destroy_prom.get_future();
  cli->DestroyStream("sess_001", "vid_001",
                     [&](const common::Result& res, std::string_view /*sid*/) {
                       destroy_prom.set_value(res);
                     });
  ASSERT_EQ(destroy_fut.wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(destroy_fut.get().ok());

  // StopSession (0x7D2).
  std::promise<common::Result> stop_prom;
  auto stop_fut = stop_prom.get_future();
  cli->StopSession("sess_001", [&](const common::Result& res, std::string_view /*sid*/) {
    stop_prom.set_value(res);
  });
  ASSERT_EQ(stop_fut.wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(stop_fut.get().ok());

  // Stop daemon while client is still connected -> client receives 0xBB9 DisconnectClient!
  daemon.Stop();
  ASSERT_EQ(disc_fut.wait_for(2s), std::future_status::ready);
  (void)disc_fut.get();
  EXPECT_TRUE(disc_fired.load(std::memory_order_acquire));
  EXPECT_FALSE(std::filesystem::exists(pipe_path));

  cli.reset();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// 5. Audio Restore Layer-3 Crash Recovery & Layer-1 Teardown
// -----------------------------------------------------------------------------

TEST(StreamingServiceDaemonTest, AudioRestoreLayer3RecoveryAndLayer1Cleanup) {
  const std::string pipe_path = UniqueTempPath("openpico_aud", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  auto backend = std::make_shared<media::audio::NullTestAudioBackend>();
  backend->SetSpeakers({
      media::audio::AudioDeviceInfo{
          .id = "user_real_speakers",
          .name = "User Speakers",
          .role = media::audio::AudioDeviceRole::kSpeaker,
          .transport_type = media::audio::AudioDeviceTransportType::kBuiltIn,
      },
      media::audio::AudioDeviceInfo{
          .id = std::string(media::audio::kPicoVirtualSpeakerNodeName),
          .name = std::string(media::audio::kPicoVirtualSpeakerDisplayName),
          .role = media::audio::AudioDeviceRole::kSpeaker,
          .transport_type = media::audio::AudioDeviceTransportType::kVirtual,
          .is_virtual = true,
      },
  });
  backend->SetMicrophones({
      media::audio::AudioDeviceInfo{
          .id = "user_real_mic",
          .name = "User Mic",
          .role = media::audio::AudioDeviceRole::kMicrophone,
          .transport_type = media::audio::AudioDeviceTransportType::kBuiltIn,
      },
      media::audio::AudioDeviceInfo{
          .id = std::string(media::audio::kPicoVirtualMicNodeName),
          .name = std::string(media::audio::kPicoVirtualMicDisplayName),
          .role = media::audio::AudioDeviceRole::kMicrophone,
          .transport_type = media::audio::AudioDeviceTransportType::kVirtual,
          .is_virtual = true,
      },
  });
  ASSERT_TRUE(backend->SetDefaultSpeaker(media::audio::kPicoVirtualSpeakerNodeName).ok());
  ASSERT_TRUE(backend->SetDefaultMicrophone(media::audio::kPicoVirtualMicNodeName).ok());
  cfg.session_config.custom_audio_backend = backend;
  cfg.session_config.audio_device_options.is_pid_alive_fn = [](int64_t) { return false; };

  // Simulate a crashed prior daemon leaving behind audio_restore.json with a dead PID.
  const auto& restore_path = cfg.session_config.audio_device_options.restore_state_path;
  {
    nlohmann::json stale;
    stale["pid"] = 99999999;
    stale["prev_sink"] = "user_real_speakers";
    stale["prev_source"] = "user_real_mic";
    stale["timestamp_ms"] = 123456;
    std::ofstream ofs(restore_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.good());
    ofs << stale.dump();
  }
  ASSERT_TRUE(std::filesystem::exists(restore_path));

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  // Layer-3 crash recovery must have restored the user's prior default sink/source!
  EXPECT_TRUE(daemon.SessionRuntime()->AudioDeviceMgr()->RecoveredFromStaleRestore());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "user_real_speakers");
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "user_real_mic");
  EXPECT_FALSE(std::filesystem::exists(restore_path));

  daemon.Stop();
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "user_real_speakers");
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "user_real_mic");

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(restore_path, ec);
}

// -----------------------------------------------------------------------------
// 6. Regression Tests for #157 Audit Findings
// -----------------------------------------------------------------------------

TEST(StreamingServiceDaemonTest, ChangeConfigPartialPatchPreservesConnectTokenAndVerification) {
  const std::string pipe_path = UniqueTempPath("openpico_cfg", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  auto app = client::PICOConnectExternal::Create(ext_cfg);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_code(200607);
  app_info.set_app_version_name("20.6.7.8");
  const std::string init_cfg =
      R"({"connect":{"verification":true,"token":"keep_me_secret"},"audio":{"output":"hmd"}})";
  ASSERT_TRUE(app->InitializeAppInfo(app_info, init_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // Send a partial ChangeConfigEvent touching ONLY audio fields.
  ASSERT_TRUE(app->SetConnectConfig(R"({"audio":{"mic":false,"micVolume":50}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return !daemon.SessionRuntime()->AudioDeviceMgr()->ConfigState().mic_enabled;
  }));

  // Connect verification + token must NOT have been clobbered by the partial audio patch!
  ps_rpc::pico_connect::ApplyConnectPermissionRequest bad_req;
  bad_req.set_connection_type(ps_rpc::kConnectionTcp);
  bad_req.set_token("wrong_tok");
  const auto bad_resp =
      daemon.PeerManager()->HandleApplyConnectPermissionRequest("conn_1", bad_req);
  EXPECT_EQ(common::cvt::FromProto(bad_resp.result()), common::errors::service::kAccessDenied);

  ps_rpc::pico_connect::ApplyConnectPermissionRequest ok_req;
  ok_req.set_connection_type(ps_rpc::kConnectionTcp);
  ok_req.set_token("keep_me_secret");
  const auto ok_resp = daemon.PeerManager()->HandleApplyConnectPermissionRequest("conn_1", ok_req);
  EXPECT_TRUE(common::cvt::FromProto(ok_resp.result()).ok());

  app.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, Malformed0x7D1EventMessageRejectedOnNonOpenXrClient) {
  const std::string pipe_path = UniqueTempPath("openpico_7d1", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  client::StreamingClientConfig ccfg{};
  ccfg.mode = client::StreamingClientMode::kLocalStream;
  ccfg.endpoint_host = pipe_path;
  auto cli = client::StreamingClient::Create(ccfg);
  ASSERT_TRUE(cli->ConnectToServiceSync("app", protocol::ClientRole::kPicoConnectExternal).ok());

  // Send an EventMessage (fields 2/3, no CreateSessionReq.session_param field 1) on cmd_id=0x7D1.
  ps_rpc::EventMessage bogus;
  bogus.set_event_type("FakeOpenXrRequest");
  bogus.set_contents("payload");

  std::promise<std::pair<protocol::RpcError, common::Result>> prom;
  auto fut = prom.get_future();
  cli->SendClientRequest(
      bogus, [&](protocol::RpcError err, const ps_rpc::EventMessage& /*unused*/) {
        // StreamingClient::SendClientRequest parses raw response as EventMessage; for non-OpenXR
        // CreateSessionResp, field 1 (Result) does not parse as EventMessage fields 2/3, so also
        // verify directly via wire response or parse failure vs non-ok status.
        prom.set_value({err, common::Result::Ok()});
      });
  // Better: send a valid CreateSessionReq via StartSession with empty param still works, and send
  // raw EventMessage directly via a raw RpcEndpoint over the same LocalStream to inspect exact
  // CreateSessionResp.result!
  ASSERT_EQ(fut.wait_for(2s), std::future_status::ready);
  (void)fut.get();

  // Direct check with raw CreateSessionResp decoding on cmd_id = 0x7D1:
  std::promise<common::Result> raw_prom;
  auto raw_fut = raw_prom.get_future();
  auto tq = std::make_shared<base::TaskQueue>("test-7d1");
  tq->Start();
  base::TransportClientConfig tcfg{};
  tcfg.type = base::TransportType::kLocalStream;
  tcfg.framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
  tcfg.remote_addr = base::NetworkEndpoint{.host = pipe_path, .port = 0U};
  auto tc = std::make_shared<base::TransportClientLocalStream>(tcfg, tq);
  auto rpc = std::make_shared<protocol::RpcEndpoint>(tq, tc, protocol::kChannelRpcControl);
  rpc->AttachToSession();
  rpc->Start();
  ASSERT_TRUE(tc->Start());

  // Register as non-OpenXR PICOConnectExternal first.
  std::promise<bool> conn_prom;
  auto conn_fut = conn_prom.get_future();
  ps_rpc::ConnectToServiceReq creq;
  creq.set_client_id("raw7d1id");
  creq.set_client_name("raw7d1");
  creq.set_client_version("2.5.6.7");
  creq.set_client_description(std::string(protocol::client_roles::kPicoConnectExternal));
  rpc->SendRequest(
      protocol::streaming_client_cmd::kConnectToService, creq, 1000ms,
      [&](protocol::RpcError err, std::span<const std::byte> /*body*/) {
        conn_prom.set_value(err == protocol::RpcError::kOk);
      });
  ASSERT_EQ(conn_fut.wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(conn_fut.get());

  rpc->SendRequest(
      protocol::streaming_server_cmd::kCompatibleCreateSession, bogus, 1000ms,
      [&](protocol::RpcError err, std::span<const std::byte> body) {
        if (err != protocol::RpcError::kOk) {
          raw_prom.set_value(common::errors::service::kRpcError.ToResult());
          return;
        }
        ps_rpc::CreateSessionResp resp;
        if (!resp.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
          raw_prom.set_value(common::errors::service::kRpcError.ToResult());
          return;
        }
        raw_prom.set_value(common::cvt::FromProto(resp.result()));
      });
  ASSERT_EQ(raw_fut.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(raw_fut.get(), common::errors::service::kInvalidRpcMsg);

  rpc->Stop();
  rpc->DetachFromSession();
  tc->Close();
  tq->Stop();
  cli.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, NotifyLocalClientConnectedFailureRollsBackRegistration) {
  const std::string pipe_path = UniqueTempPath("openpico_fail", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  // Force ServiceDetector::Start() to fail deterministically via invalid bind host.
  cfg.peer_config.detector_config.tcp_bind_host = "999.999.999.999";

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  client::StreamingClientConfig ccfg{};
  ccfg.mode = client::StreamingClientMode::kLocalStream;
  ccfg.endpoint_host = pipe_path;
  auto cli = client::StreamingClient::Create(ccfg);
  const auto res = cli->ConnectToServiceSync("app", protocol::ClientRole::kPicoConnectExternal);
  EXPECT_FALSE(res.ok());
  EXPECT_EQ(res, common::errors::service::kServiceManagerError);
  EXPECT_EQ(daemon.ConnectedLocalClientCount(), 0U);
  EXPECT_FALSE(daemon.PeerManager()->IsRunning());

  cli.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

}  // namespace
}  // namespace openpico::server
