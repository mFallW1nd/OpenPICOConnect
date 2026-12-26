#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/client/pico_connect_external.h"
#include "openpico/client/streaming_client.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/server/control_shim_server.h"
#include "openpico/server/server_cli.h"
#include "openpico/server/streaming_service_daemon.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/hand_gesture_engine.h"
#include "openpico/vr/steamvr_ipc.h"
#include "openpico/vr/vrcft_osc_server.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/pico_connect/steamvr.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/common.pb.h"
#include "ps_rpc/streaming/eye_tracking.pb.h"
#include "ps_rpc/streaming/face_tracking.pb.h"
#include "ps_rpc/streaming/hand_tracking.pb.h"
#include "ps_rpc/streaming/motion_tracking.pb.h"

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
  char buf[4096]{};
  while (true) {
    const ssize_t rd = ::recv(fd, buf, sizeof(buf) - 1U, 0);
    if (rd <= 0) {
      break;
    }
    reply.append(buf, static_cast<size_t>(rd));
    if (reply.find('\n') != std::string::npos) {
      break;
    }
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
                                                      const std::string& shim_path = {},
                                                      const std::string& frame_socket_path = {}) {
  StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = pipe_path;
  cfg.control_shim_path = shim_path;
  cfg.frame_socket_path = frame_socket_path;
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

  cfg.vr_config.enable_steamvr_ipc = false;
  cfg.vr_config.steamvr_socket_path.clear();
  cfg.vr_config.probe_steamvr_on_start = false;
  cfg.vr_config.allow_steamvr_launch = false;
  cfg.vr_config.enable_vrcft_osc = false;
  cfg.vr_config.probe_dpvr_on_start = false;
  cfg.vr_config.dpvr_direct_mode = false;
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
  EXPECT_EQ(parsed->frame_socket_path, common::DefaultFrameSocketPath());
  EXPECT_EQ(parsed->region, "OVERSEA");
  EXPECT_TRUE(parsed->enable_usb);
  EXPECT_TRUE(parsed->enable_mdns);
  EXPECT_TRUE(parsed->enable_broadcast);
  EXPECT_TRUE(parsed->enable_manual);
  EXPECT_TRUE(parsed->enable_pipewire);
  EXPECT_FALSE(parsed->allow_software_fallback);
  EXPECT_FALSE(parsed->show_help);
  EXPECT_FALSE(parsed->show_version);
  const auto daemon_cfg = StreamingServiceDaemonConfig::FromCliOptions(*parsed);
  EXPECT_FALSE(daemon_cfg.session_config.allow_software_fallback);
}

TEST(ServerCliTest, ExplicitFlagsHelpVersionAndValidation) {
  {
    const char* argv[] = {
        "openpico-server", "--pipe-path",     "/tmp/custom.sock", "--tcp-ipc-port", "54000",
        "--control-shim-path", "",            "--frame-socket-path", "/tmp/custom_frames.sock",
        "--region",        "ttp",             "--no-usb",         "--no-mdns",
        "--no-broadcast",  "--no-manual",     "--no-pipewire",    "--allow-software-fallback",
        "--log-level",     "debug",
    };
    auto parsed = ParseServerCliArgs(static_cast<int>(std::size(argv)), argv, "CN");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->pipe_path, "/tmp/custom.sock");
    EXPECT_EQ(parsed->tcp_ipc_port, 54000U);
    EXPECT_TRUE(parsed->control_shim_path.empty());
    EXPECT_EQ(parsed->frame_socket_path, "/tmp/custom_frames.sock");
    EXPECT_EQ(parsed->region, "TTP");
    EXPECT_FALSE(parsed->enable_usb);
    EXPECT_FALSE(parsed->enable_mdns);
    EXPECT_FALSE(parsed->enable_broadcast);
    EXPECT_FALSE(parsed->enable_manual);
    EXPECT_FALSE(parsed->enable_pipewire);
    EXPECT_TRUE(parsed->allow_software_fallback);
    EXPECT_EQ(parsed->log_level, spdlog::level::debug);
    const auto daemon_cfg = StreamingServiceDaemonConfig::FromCliOptions(*parsed);
    EXPECT_TRUE(daemon_cfg.session_config.allow_software_fallback);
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
    EXPECT_NE(FormatServerHelpText().find("--frame-socket-path"), std::string::npos);
  }
  {
    const char* argv[] = {"openpico-server", "--frame-socket-path", ""};
    auto parsed = ParseServerCliArgs(3, argv);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->frame_socket_path.empty());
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
  {
    const char* argv[] = {
        "openpico-server",      "--steamvr-socket-path", "/tmp/svr_custom.sock",
        "--enable-vrcft-osc",   "--vrcft-osc-port",      "9123",
        "--dpvr-direct-mode",   "--no-steamvr-ipc",
    };
    auto parsed = ParseServerCliArgs(static_cast<int>(std::size(argv)), argv);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_FALSE(parsed->enable_steamvr_ipc);
    EXPECT_EQ(parsed->steamvr_socket_path, "/tmp/svr_custom.sock");
    EXPECT_TRUE(parsed->enable_vrcft_osc);
    EXPECT_EQ(parsed->vrcft_osc_port, 9123U);
    EXPECT_TRUE(parsed->dpvr_direct_mode);
    const auto dcfg = StreamingServiceDaemonConfig::FromCliOptions(*parsed);
    EXPECT_FALSE(dcfg.vr_config.enable_steamvr_ipc);
    EXPECT_EQ(dcfg.vr_config.steamvr_socket_path, "/tmp/svr_custom.sock");
    EXPECT_TRUE(dcfg.vr_config.enable_vrcft_osc);
    EXPECT_EQ(dcfg.vr_config.vrcft_osc_config.target_port, 9123U);
    EXPECT_TRUE(dcfg.vr_config.dpvr_direct_mode);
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
  const std::string frame_path = UniqueTempPath("openpico_frames", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path, shim_path, frame_path);
  cfg.enable_tcp_ipc = true;
  cfg.tcp_ipc_port = 0U;

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());
  ASSERT_TRUE(daemon.IsRunning());
  EXPECT_EQ(daemon.ResolvedPipePath(), pipe_path);
  EXPECT_EQ(daemon.ResolvedFrameSocketPath(), frame_path);
  EXPECT_TRUE(std::filesystem::exists(frame_path));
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

  // Verify live StatusJson via control shim reflects 6 local clients + enriched P0-1 fields.
  const std::string status_str = SendControlShimCommand(shim_path, "status");
  const auto status_json = nlohmann::json::parse(status_str, nullptr, false);
  ASSERT_FALSE(status_json.is_discarded());
  EXPECT_EQ(status_json.value("local_clients", 0U), roles.size());
  EXPECT_TRUE(status_json.value("primary_client_attached", false));
  EXPECT_EQ(status_json.value("service_id", ""), daemon.LocalServiceId());
  EXPECT_TRUE(status_json.contains("connect_state"));
  EXPECT_TRUE(status_json.contains("encoder_device"));
  EXPECT_TRUE(status_json.contains("encoder_backend"));
  EXPECT_TRUE(status_json.contains("frame_ipc_rx_frames"));
  ASSERT_TRUE(status_json.contains("peers"));
  EXPECT_TRUE(status_json["peers"].is_array());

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
  EXPECT_FALSE(std::filesystem::exists(frame_path));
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

  // Disconnect first PICOConnectExternal client before opening the raw probe client
  // (upstream AddConnectClient 0x10007ed18 rejects a second concurrent PICOConnectExternal).
  cli.reset();
  ASSERT_TRUE(WaitUntil([&]() { return daemon.ConnectedLocalClientCount() == 0U; }));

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

TEST(StreamingServiceDaemonTest, HmdIdentityParityAndDuplicatePrimaryClientRejection) {
  const std::string pipe_path = UniqueTempPath("openpico_parity", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  StreamingServiceDaemon daemon1(cfg);
  StreamingServiceDaemon daemon2(cfg);
  ASSERT_NE(daemon1.PeerManager(), nullptr);
  ASSERT_NE(daemon2.PeerManager(), nullptr);

  // Upstream ps_server _main (0x100022564): service_name == device_name == hostname,
  // service_version == "2.5.6.7", device_version == "n/a", stable per-host device_id.
  const auto& svc1 = daemon1.ResolvedConfig().peer_config.local_service_info;
  const auto& dev1 = daemon1.ResolvedConfig().peer_config.local_device_info;
  const auto& dev2 = daemon2.ResolvedConfig().peer_config.local_device_info;
  EXPECT_FALSE(dev1.device_name.empty());
  EXPECT_EQ(svc1.service_name, dev1.device_name);
  EXPECT_NE(svc1.service_name, "ps_server");
  EXPECT_EQ(svc1.service_version, "2.5.6.7");
  EXPECT_EQ(dev1.device_version, "n/a");
  EXPECT_FALSE(dev1.device_id.empty());
  EXPECT_EQ(dev1.device_id, dev2.device_id);

  ASSERT_TRUE(daemon1.Start().ok());

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  auto primary_app = client::PICOConnectExternal::Create(ext_cfg);
  ASSERT_TRUE(primary_app->ConnectToServiceSync().ok());
  EXPECT_EQ(daemon1.ConnectedLocalClientCount(), 1U);

  // A transient second PICOConnectExternal client MUST be rejected with kClientExisted
  // and MUST NOT evict or deafen the live desktop app client!
  auto second_app = client::PICOConnectExternal::Create(ext_cfg);
  const auto second_res = second_app->ConnectToServiceSync();
  EXPECT_EQ(second_res, common::errors::service::kClientExisted);
  second_app.reset();
  EXPECT_EQ(daemon1.ConnectedLocalClientCount(), 1U);

  // Primary app must still deliver InitializePICOConnectInfoEvent cleanly after rogue disconnect,
  // and ApplyConnectPermissionResponse must carry the real hostname & device_version == "n/a".
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_code(10);
  app_info.set_app_version_name("20.6.7");
  ASSERT_TRUE(
      primary_app->InitializeAppInfo(app_info, R"({"connect":{"verification":false}})").ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon1.PeerManager()->IsConnectClientInitialized(); }));

  ps_rpc::pico_connect::ApplyConnectPermissionRequest perm_req;
  perm_req.set_connection_type(ps_rpc::kConnectionTcp);
  const auto perm_resp =
      daemon1.PeerManager()->HandleApplyConnectPermissionRequest("conn_live", perm_req);
  EXPECT_TRUE(common::cvt::FromProto(perm_resp.result()).ok());
  EXPECT_EQ(perm_resp.device_info().device_name(), dev1.device_name);
  EXPECT_EQ(perm_resp.device_info().device_version(), "n/a");
  EXPECT_EQ(perm_resp.device_info().device_id(), dev1.device_id);

  primary_app.reset();
  daemon1.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingSessionRuntimeTest, NormalizeDesktopFpsAndClampResolutionBounds) {
  // Millihertz normalization (live HMD sent 90000 = 90 Hz) and bounds clamping [15, 240].
  EXPECT_EQ(NormalizeDesktopFps(0), 60U);
  EXPECT_EQ(NormalizeDesktopFps(-30), 60U);
  EXPECT_EQ(NormalizeDesktopFps(60), 60U);
  EXPECT_EQ(NormalizeDesktopFps(90), 90U);
  EXPECT_EQ(NormalizeDesktopFps(90000), 90U);
  EXPECT_EQ(NormalizeDesktopFps(59940), 60U);
  EXPECT_EQ(NormalizeDesktopFps(120000), 120U);
  EXPECT_EQ(NormalizeDesktopFps(5), 15U);
  EXPECT_EQ(NormalizeDesktopFps(500), 240U);
  EXPECT_EQ(NormalizeDesktopFps(999000), 240U);

  // Resolution bounds clamping (<= 3840x2160 landscape / 2160x3840 portrait, aspect-preserving).
  EXPECT_EQ(ClampDesktopResolution(0U, 0U), (std::pair<uint32_t, uint32_t>{1920U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(1280U, 720U), (std::pair<uint32_t, uint32_t>{1280U, 720U}));
  EXPECT_EQ(ClampDesktopResolution(1920U, 1080U), (std::pair<uint32_t, uint32_t>{1920U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(3840U, 2160U), (std::pair<uint32_t, uint32_t>{3840U, 2160U}));
  EXPECT_EQ(ClampDesktopResolution(5400U, 3037U), (std::pair<uint32_t, uint32_t>{3840U, 2160U}));
  EXPECT_EQ(ClampDesktopResolution(5120U, 1440U), (std::pair<uint32_t, uint32_t>{3840U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(3037U, 5400U), (std::pair<uint32_t, uint32_t>{2160U, 3840U}));

  // Wi-Fi (wired-PC 80 Mbps vs dual-Wi-Fi 50 Mbps) vs USB bitrate clamping + overrides (#360).
  EXPECT_EQ(ClampDesktopBitrateKbps(204800U, common::ConnectionType::kTcp, "", true), 80000U);
  EXPECT_EQ(ClampDesktopBitrateKbps(204800U, common::ConnectionType::kTcp, "", false), 50000U);
  EXPECT_EQ(ClampDesktopBitrateKbps(25000U, common::ConnectionType::kTcp, "", false), 25000U);
  EXPECT_EQ(ClampDesktopBitrateKbps(0U, common::ConnectionType::kTcp), 30000U);
  EXPECT_EQ(ClampDesktopBitrateKbps(204800U, common::ConnectionType::kUsb, "", false), 204800U);
  EXPECT_EQ(ClampDesktopBitrateKbps(204800U, common::ConnectionType::kTcp,
                                    R"({"desktop":{"bitrateMbps":100}})", false),
            100000U);
  EXPECT_EQ(ClampDesktopBitrateKbps(204800U, common::ConnectionType::kTcp,
                                    R"({"desktop":{"bitrateKbps":45000}})", true),
            45000U);

  // Nested ABR config parsing (top-level, game, desktop) + desktop TCP auto-enable (#238).
  {
    const auto def_tcp =
        ParseDesktopAbrConfig("", "desktop", common::ConnectionType::kTcp);
    EXPECT_TRUE(def_tcp.auto_bitrate);

    const auto def_usb =
        ParseDesktopAbrConfig("", "desktop", common::ConnectionType::kUsb);
    EXPECT_FALSE(def_usb.auto_bitrate);

    const auto nested_game = ParseDesktopAbrConfig(
        R"({"game":{"autoBitrate":true,"abrFloorMinKbps":12000}})", "desktop",
        common::ConnectionType::kTcp);
    EXPECT_TRUE(nested_game.auto_bitrate);
    EXPECT_EQ(nested_game.floor_min_kbps, 12000);

    const auto explicit_off = ParseDesktopAbrConfig(
        R"({"game":{"autoBitrate":true},"desktop":{"autoBitrate":false}})", "desktop",
        common::ConnectionType::kTcp);
    EXPECT_FALSE(explicit_off.auto_bitrate);
  }
}

TEST(ControlShimServerTest, RefusesToUnlinkNonSocketRegularFile) {
  const std::string regular_path = UniqueTempPath("openpico_shim_reg", ".txt");
  {
    std::ofstream ofs(regular_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.good());
    ofs << "do-not-delete";
  }
  ASSERT_TRUE(std::filesystem::exists(regular_path));

  ControlShimServer shim(regular_path, nullptr, []() { return "{}"; });
  EXPECT_FALSE(shim.Start());
  EXPECT_FALSE(shim.IsRunning());
  EXPECT_TRUE(std::filesystem::exists(regular_path));

  std::ifstream ifs(regular_path, std::ios::binary);
  std::string content;
  ifs >> content;
  EXPECT_EQ(content, "do-not-delete");

  std::error_code ec;
  std::filesystem::remove(regular_path, ec);
}

TEST(StreamingServiceDaemonTest, PrimaryClientDisconnectResetsConnectClientInited) {
  const std::string pipe_path = UniqueTempPath("openpico_reset_cli", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  // Keep PeerServiceManager alive with a secondary SteamVRDriver client so we directly observe
  // ResetConnectClient() semantics across PICOConnectExternal disconnect (P0-2).
  client::StreamingClientConfig drv_cfg{};
  drv_cfg.mode = client::StreamingClientMode::kLocalStream;
  drv_cfg.endpoint_host = pipe_path;
  auto driver = client::StreamingClient::Create(drv_cfg);
  ASSERT_TRUE(driver->ConnectToServiceSync("drv", protocol::ClientRole::kSteamVrDriver).ok());

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  auto app = client::PICOConnectExternal::Create(ext_cfg);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_code(200607);
  app_info.set_app_version_name("20.6.7.8");
  ASSERT_TRUE(
      app->InitializeAppInfo(app_info, R"({"connect":{"verification":true,"token":"tok123"}})")
          .ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  ASSERT_TRUE(app->DisconnectFromService().ok());
  ASSERT_TRUE(WaitUntil([&]() { return !daemon.PeerManager()->IsConnectClientInitialized(); }));
  EXPECT_EQ(daemon.PeerManager()->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateUndef);

  // ApplyConnectPermissionRequest MUST now return kConnectClientNotInited!
  ps_rpc::pico_connect::ApplyConnectPermissionRequest perm_req;
  perm_req.set_connection_type(ps_rpc::kConnectionTcp);
  perm_req.set_token("tok123");
  const auto perm_resp =
      daemon.PeerManager()->HandleApplyConnectPermissionRequest("conn_after_disc", perm_req);
  EXPECT_EQ(common::cvt::FromProto(perm_resp.result()),
            common::errors::service::kConnectClientNotInited);

  app.reset();
  driver.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingSessionRuntimeTest, WifiDesktop4kAbrThresholdsFloorAndJitterTolerance) {
  const auto cfg_4k = ParseDesktopAbrConfig("", "desktop", common::ConnectionType::kTcp, 3840U,
                                            2160U, /*pc_is_wired_lan=*/true);
  EXPECT_TRUE(cfg_4k.auto_bitrate);
  EXPECT_EQ(cfg_4k.floor_ratio_percent, 40);
  EXPECT_EQ(cfg_4k.floor_min_kbps, 30000);
  EXPECT_GE(cfg_4k.floor_max_kbps, 60000);
  EXPECT_EQ(cfg_4k.queue_congested_ms, 80);
  EXPECT_EQ(cfg_4k.hard_limit_ms, 120);
  EXPECT_EQ(cfg_4k.skip_encode_on_ms, 120);
  EXPECT_EQ(cfg_4k.skip_encode_off_ms, 50);
  EXPECT_EQ(cfg_4k.hard_backoff_ratio_percent, 70);
  EXPECT_EQ(cfg_4k.backoff_ratio_percent, 80);
  EXPECT_EQ(cfg_4k.rtt_trigger_min_ms, 120);
  EXPECT_EQ(cfg_4k.rtt_trigger_delta_ms, 80);
  EXPECT_EQ(cfg_4k.hold_ms, 2000);

  // Dual-Wi-Fi (wireless PC -> Wi-Fi HMD): 50 Mbps default cap, 22 Mbps 4K floor (#360).
  const auto cfg_4k_dual_wifi = ParseDesktopAbrConfig("", "desktop", common::ConnectionType::kTcp,
                                                      3840U, 2160U, /*pc_is_wired_lan=*/false);
  EXPECT_TRUE(cfg_4k_dual_wifi.auto_bitrate);
  EXPECT_EQ(cfg_4k_dual_wifi.floor_min_kbps, 22000);
  EXPECT_EQ(cfg_4k_dual_wifi.hard_limit_ms, 120);
  {
    media::video::AbrController dual_abr(cfg_4k_dual_wifi);
    dual_abr.SetEnabled(true, 50000, /*is_tcp=*/true, /*now_ms=*/1000);
    EXPECT_EQ(dual_abr.FloorKbps(), 22000);
    // HardLimitBytes at 50 Mbps & 120 ms = 750,000 B: passes normal P-frames & drops on bloat.
    EXPECT_EQ(dual_abr.HardLimitBytes(), 750000);
    base::TransportMediaMetadata p_meta{};
    p_meta.media_type = 2U;
    p_meta.droppable = true;
    p_meta.is_closed_rap = false;
    EXPECT_FALSE(dual_abr.ShouldDropAtEnqueue(200000, p_meta));
    EXPECT_TRUE(dual_abr.ShouldDropAtEnqueue(750000, p_meta));
    p_meta.is_closed_rap = true;
    EXPECT_FALSE(dual_abr.ShouldDropAtEnqueue(1500000, p_meta));
  }

  // 1080p stream preserves 15 Mbps default floor; 2560px+ scales floor >= 30/22 Mbps.
  const auto cfg_1080p =
      ParseDesktopAbrConfig("", "desktop", common::ConnectionType::kTcp, 1920U, 1080U);
  EXPECT_EQ(cfg_1080p.floor_min_kbps, 15000);

  // Explicit JSON override still wins and never creates floor_min > floor_max UB.
  const auto cfg_override = ParseDesktopAbrConfig(
      R"({"desktop":{"abrFloorMinKbps":70000,"abrHardLimitMs":95}})", "desktop",
      common::ConnectionType::kTcp, 3840U, 2160U);
  EXPECT_EQ(cfg_override.floor_min_kbps, 70000);
  EXPECT_GE(cfg_override.floor_max_kbps, cfg_override.floor_min_kbps);
  EXPECT_EQ(cfg_override.hard_limit_ms, 95);

  // 4K 80 Mbps desktop ABR: 32 Mbps floor, tolerates 75 ms Wi-Fi jitter without purge/crash!
  media::video::AbrController abr(cfg_4k);
  abr.SetEnabled(true, 80000, /*is_tcp=*/true, /*now_ms=*/1000);
  EXPECT_EQ(abr.FloorKbps(), 32000);
  EXPECT_EQ(abr.TargetKbps(), 80000);

  media::video::AbrSampleInput jitter{};
  jitter.now_ms = 1050;
  jitter.queued_send_bytes = 17646;
  jitter.queue_sojourn_ms = 75;
  jitter.keepalive_rtt_ms = 25;
  const auto jitter_res = abr.Tick(jitter);
  EXPECT_EQ(jitter_res.decision, media::video::AbrDecision::kNone);
  EXPECT_EQ(jitter_res.state, media::video::AbrState::kNormal);
  EXPECT_EQ(jitter_res.target_kbps, 80000);
  EXPECT_FALSE(jitter_res.should_purge_stale_queue);
  EXPECT_FALSE(jitter_res.skip_encode);

  // Sustained genuine congestion (>= 160 ms) steps down smoothly (70%) and stops at 32 Mbps floor.
  int64_t t_ms = 2000;
  for (int i = 0; i < 6; ++i) {
    media::video::AbrSampleInput cong{};
    cong.now_ms = t_ms;
    cong.queued_send_bytes = 200000;
    cong.queue_sojourn_ms = 200;
    const auto r = abr.Tick(cong);
    if (i == 0) {
      EXPECT_EQ(r.target_kbps, 56000);  // 80000 * 70% (smooth, not 35% cliff-dive!)
    }
    EXPECT_GE(r.target_kbps, 32000);
    t_ms += 700;
  }
  EXPECT_EQ(abr.TargetKbps(), 32000);
}

TEST(StreamingSessionRuntimeTest, ReconfigureFlushesStaleQueueGraceWindowAndFullRange) {
  class MockAbrTransportSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 12345}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 54321}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver> /*observer*/) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t /*channel_id*/, std::vector<std::byte> /*payload*/,
                  const base::TransportMediaMetadata& /*meta*/) override {
      return true;
    }
    size_t QueuedBytes() const override { return queued_bytes_.load(std::memory_order_acquire); }
    uint64_t OldestQueuedAgeMs() const override {
      return oldest_age_ms_.load(std::memory_order_acquire);
    }
    size_t DropQueuedMedia(bool skip_front) override {
      last_skip_front_.store(skip_front, std::memory_order_release);
      drop_calls_.fetch_add(1U, std::memory_order_acq_rel);
      const size_t prev_bytes = queued_bytes_.load(std::memory_order_acquire);
      const size_t retained_bytes = retain_front_bytes_.load(std::memory_order_acquire);
      const uint64_t retained_age = retain_front_age_ms_.load(std::memory_order_acquire);
      queued_bytes_.store(retained_bytes, std::memory_order_release);
      oldest_age_ms_.store(retained_age, std::memory_order_release);
      return (prev_bytes > retained_bytes) ? 3U : 0U;
    }

    void SetQueueState(size_t bytes, uint64_t age_ms, size_t retain_bytes = 0U,
                       uint64_t retain_age_ms = 0U) {
      retain_front_bytes_.store(retain_bytes, std::memory_order_release);
      retain_front_age_ms_.store(retain_age_ms, std::memory_order_release);
      queued_bytes_.store(bytes, std::memory_order_release);
      oldest_age_ms_.store(age_ms, std::memory_order_release);
    }
    uint32_t DropCalls() const noexcept { return drop_calls_.load(std::memory_order_acquire); }
    bool LastSkipFront() const noexcept {
      return last_skip_front_.load(std::memory_order_acquire);
    }

   private:
    std::atomic<size_t> queued_bytes_{0U};
    std::atomic<uint64_t> oldest_age_ms_{0U};
    std::atomic<size_t> retain_front_bytes_{0U};
    std::atomic<uint64_t> retain_front_age_ms_{0U};
    std::atomic<uint32_t> drop_calls_{0U};
    std::atomic<bool> last_skip_front_{false};
  };

  auto tq = std::make_shared<base::TaskQueue>("abr-unit-tq");
  tq->Start();

  auto mock_session = std::make_shared<MockAbrTransportSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(mock_session, pcfg, tq);

  std::mutex enc_mu;
  std::vector<media::video::VideoEncoderParams> observed_params;

  SessionRuntimeConfig rt_cfg{};
  rt_cfg.enable_pipewire = false;
  rt_cfg.enable_udp_probe = false;
  rt_cfg.abr_tick_interval_ms = 20U;
  rt_cfg.abr_startup_grace_ms = 400;
  rt_cfg.pc_is_wired_lan_override = true;
  rt_cfg.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_abr_restore", ".json");
  rt_cfg.custom_encoder_factory = [&](const media::video::VideoEncoderParams& p) {
    {
      std::lock_guard<std::mutex> lock(enc_mu);
      observed_params.push_back(p);
    }
    return media::video::CreateSoftwareFallbackEncoder();
  };

  StreamingSessionRuntime runtime(rt_cfg, tq);
  ASSERT_TRUE(runtime.Init().ok());

  // 1. Seed stale 602 ms / 122 KB queue BEFORE StartSession() -> flushed before ABR arms!
  mock_session->SetQueueState(122380U, 602U, 0U, 0U);
  SessionStartOptions start_opts{};
  start_opts.description = "desktop";
  start_opts.enable_audio_send = false;
  start_opts.enable_audio_recv = false;
  start_opts.enable_event_stream = false;
  start_opts.enable_udp_probe = false;
  start_opts.displays.push_back(VideoDisplayRequest{
      .display_id = "disp_4k",
      .width = 3840U,
      .height = 2160U,
      .fps = 90U,
      .bitrate_kbps = 204800U,
      .codec = common::VideoCodecType::kH265,
  });

  const auto start_res = runtime.StartSession(conn, start_opts);
  ASSERT_TRUE(start_res.has_value());
  EXPECT_GE(mock_session->DropCalls(), 1U);
  EXPECT_TRUE(mock_session->LastSkipFront());
  EXPECT_TRUE(runtime.IsAbrEnabled());
  EXPECT_EQ(runtime.AbrCeilingKbps(), 80000);
  EXPECT_EQ(runtime.AbrFloorKbps(), 32000);
  EXPECT_EQ(runtime.AbrTargetKbps(), 80000);
  {
    std::lock_guard<std::mutex> lock(enc_mu);
    ASSERT_FALSE(observed_params.empty());
    EXPECT_TRUE(observed_params.back().full_range);
  }

  // 2. Seed stale 602 ms / 122 KB backlog (with a lingering in-flight front packet at 602 ms)
  //    BEFORE ReconfigureVideoStreams(): must flush stale queue AND ignore 602 ms during the
  //    400 ms settle grace window (ZERO millisecond-1 death spiral to 28/15 Mbps!).
  const uint32_t drops_before_reconfig = mock_session->DropCalls();
  mock_session->SetQueueState(122380U, 602U, /*retain_bytes=*/32000U, /*retain_age_ms=*/602U);
  const auto reconfig_res = runtime.ReconfigureVideoStreams(start_opts.displays, "");
  ASSERT_TRUE(reconfig_res.has_value());
  const uint32_t drops_after_reconfig = mock_session->DropCalls();
  EXPECT_GT(drops_after_reconfig, drops_before_reconfig);
  EXPECT_TRUE(mock_session->LastSkipFront());

  std::this_thread::sleep_for(140ms);
  EXPECT_EQ(runtime.AbrTargetKbps(), 80000);
  EXPECT_EQ(runtime.AbrFloorKbps(), 32000);
  EXPECT_EQ(mock_session->DropCalls(), drops_after_reconfig);
  {
    const auto ctrs = runtime.VideoCounters("disp_4k");
    ASSERT_TRUE(ctrs.has_value());
    EXPECT_FALSE(ctrs->skip_encode);
  }

  // 3. After the 400 ms grace window expires:
  //    (a) 75 ms / 17646 B Wi-Fi jitter must NOT trigger purge or backoff (stays 80000 kbps).
  mock_session->SetQueueState(17646U, 75U, 17646U, 75U);
  std::this_thread::sleep_for(360ms);  // total elapsed >= 500 ms > 400 ms grace!
  EXPECT_EQ(runtime.AbrTargetKbps(), 80000);
  EXPECT_EQ(mock_session->DropCalls(), drops_after_reconfig);
  {
    const auto ctrs = runtime.VideoCounters("disp_4k");
    ASSERT_TRUE(ctrs.has_value());
    EXPECT_FALSE(ctrs->skip_encode);
  }

  //    (b) Genuine 200 ms hard congestion steps down smoothly and stays >= 32000 kbps floor.
  mock_session->SetQueueState(250000U, 200U, 250000U, 200U);
  ASSERT_TRUE(WaitUntil([&]() { return runtime.AbrTargetKbps() < 80000; }, 1500ms));
  EXPECT_GE(runtime.AbrTargetKbps(), 32000);

  runtime.Shutdown();

  // 4. Dual-Wi-Fi runtime mode (pc_is_wired_lan = false): 50 Mbps default cap & 22 Mbps 4K floor.
  SessionRuntimeConfig dual_cfg = rt_cfg;
  dual_cfg.pc_is_wired_lan_override = false;
  StreamingSessionRuntime dual_rt(dual_cfg, tq);
  ASSERT_TRUE(dual_rt.Init().ok());
  mock_session->SetQueueState(0U, 0U, 0U, 0U);
  const auto dual_start = dual_rt.StartSession(conn, start_opts);
  ASSERT_TRUE(dual_start.has_value());
  EXPECT_EQ(dual_rt.AbrCeilingKbps(), 50000);
  EXPECT_EQ(dual_rt.AbrFloorKbps(), 22000);
  EXPECT_EQ(dual_rt.AbrTargetKbps(), 50000);
  dual_rt.Shutdown();

  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(rt_cfg.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, WrongTypedDynamicCommandAndDeepConfigMergeDoNotThrow) {
  const std::string pipe_path = UniqueTempPath("openpico_rsi3_dyn", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  // Embed invalid UTF-8 bytes in region to verify StatusJson dump(error_handler_t::replace).
  cfg.region = std::string("CN_\xFF\xFE");

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  const std::string status_str = daemon.StatusJson();
  const auto status_json = nlohmann::json::parse(status_str, nullptr, false);
  ASSERT_FALSE(status_json.is_discarded());
  EXPECT_TRUE(status_json.value("running", false));

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  auto app = client::PICOConnectExternal::Create(ext_cfg);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
  app_info.set_app_version_code(200607);
  app_info.set_app_version_name("20.6.7.8");
  ASSERT_TRUE(
      app->InitializeAppInfo(app_info, R"({"connect":{"verification":false},"audio":{"mic":true}})")
          .ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // 1. Wrong-typed DynamicCommandEvent payloads MUST NOT throw nlohmann::json::type_error.
  for (const char* bad_cmd : {
           R"({"action":"connect_device","device_id":12345})",
           R"({"action":"connect_manual_ip","ip":999,"port":"61537"})",
           R"({"action":"connect_manual_ip","ip":"127.0.0.1","port":99999999999})",
       }) {
    ps_rpc::pico_connect::DynamicCommandEvent dyn;
    dyn.set_command(bad_cmd);
    ASSERT_TRUE(app->SendProtoEvent(dyn).ok());
  }

  // 2. Deeply nested (120-level) ChangeConfigEvent JSON is safely bounded at depth 32 (no stack
  //    overflow) and subsequent valid patches continue to work cleanly.
  std::string deep_json;
  for (int i = 0; i < 120; ++i) {
    deep_json += R"({"n":)";
  }
  deep_json += "1";
  for (int i = 0; i < 120; ++i) {
    deep_json += "}";
  }
  ASSERT_TRUE(app->SetConnectConfig(deep_json).ok());
  ASSERT_TRUE(app->SetConnectConfig(deep_json).ok());

  ASSERT_TRUE(app->SetConnectConfig(R"({"audio":{"mic":false}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return !daemon.SessionRuntime()->AudioDeviceMgr()->ConfigState().mic_enabled;
  }));

  // 3. Non-finite display resolution float (+Inf / 1e20) in StartDisplayStreamingResponse MUST
  //    NOT trigger float-cast-overflow UB.
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse bad_res;
    bad_res.set_request_id("req_bad_float");
    common::cvt::ToProto(common::Result::Ok(), bad_res.mutable_result());
    auto* d = bad_res.add_streaming_params();
    d->set_display_id("disp_inf");
    d->mutable_resolution()->set_width(std::numeric_limits<float>::infinity());
    d->mutable_resolution()->set_height(1e20F);
    d->mutable_capture_resolution()->set_width(1e20F);
    d->mutable_capture_resolution()->set_height(std::numeric_limits<float>::quiet_NaN());
    d->set_frame_rate(60);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(bad_res).ok());
  }
  std::this_thread::sleep_for(50ms);
  EXPECT_TRUE(daemon.IsRunning());

  app.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(ControlShimServerTest, WriteTimeoutEvictsSlowLorisClientAndEnforcesClientCap) {
  auto connect_unix = [](const std::string& path) -> int {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1U);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(fd);
      return -1;
    }
    return fd;
  };

  // 1. Slow-loris writer timeout: 4 MiB status response stalls async_write when peer never reads;
  //    server MUST evict the client cleanly after client_io_timeout.
  {
    const std::string sock_path = UniqueTempPath("openpico_shim_slow", ".sock");
    const std::string huge_reply(4U * 1024U * 1024U, 'S');
    ControlShimServer shim(
        sock_path, nullptr, [huge_reply]() { return huge_reply; }, 120ms);
    ASSERT_TRUE(shim.Start());

    const int fd = connect_unix(sock_path);
    ASSERT_GE(fd, 0);
    const std::string cmd = "status\n";
    ASSERT_EQ(::send(fd, cmd.data(), cmd.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(cmd.size()));
    ASSERT_TRUE(WaitUntil([&]() { return shim.ActiveClientCount() == 0U; }, 1500ms));
    ::close(fd);
    shim.Stop();
  }

  // 2. Active-client cap (kMaxControlShimClients = 16) + Stop() closes active client sockets.
  {
    const std::string sock_path = UniqueTempPath("openpico_shim_cap", ".sock");
    ControlShimServer shim(sock_path, nullptr, []() { return R"({"ok":true})"; }, 5000ms);
    ASSERT_TRUE(shim.Start());

    std::vector<int> fds;
    fds.reserve(kMaxControlShimClients + 4U);
    for (size_t i = 0U; i < kMaxControlShimClients + 4U; ++i) {
      const int fd = connect_unix(sock_path);
      ASSERT_GE(fd, 0);
      fds.push_back(fd);
    }
    ASSERT_TRUE(WaitUntil([&]() { return shim.ActiveClientCount() == kMaxControlShimClients; }));
    EXPECT_LE(shim.ActiveClientCount(), kMaxControlShimClients);

    // Excess clients beyond cap should see immediate close (EOF) when reading.
    size_t eof_count = 0U;
    for (int fd : fds) {
      char ch = 0;
      const ssize_t n = ::recv(fd, &ch, 1U, MSG_DONTWAIT);
      if (n == 0) {
        ++eof_count;
      }
    }
    EXPECT_GE(eof_count, 1U);

    shim.Stop();
    EXPECT_EQ(shim.ActiveClientCount(), 0U);
    for (int fd : fds) {
      ::close(fd);
    }
  }

  // 3. Stop() after external TaskQueue already stopped MUST NOT deadlock on fut.get().
  {
    const std::string sock_path = UniqueTempPath("openpico_shim_tq", ".sock");
    auto ext_tq = std::make_shared<base::TaskQueue>("shim-ext-tq");
    ext_tq->Start();
    ControlShimServer shim(sock_path, ext_tq, []() { return "{}"; });
    ASSERT_TRUE(shim.Start());
    ext_tq->Stop();
    const auto t0 = std::chrono::steady_clock::now();
    shim.Stop();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    EXPECT_LT(elapsed_ms, 1000);
    EXPECT_FALSE(shim.IsRunning());
  }
}

TEST(StreamingSessionRuntimeTest, ScreenStatePreservesUserBypassFloatClampAndShutdownGuard) {
  // 1. Float-to-int overflow defense (zero UBSan UB on extreme JSON doubles).
  EXPECT_EQ(ClampDesktopBitrateKbps(300000U, common::ConnectionType::kTcp,
                                    R"({"desktop":{"bitrateKbps":1e30}})"),
            kMaxUsbDesktopBitrateKbps);
  EXPECT_EQ(ClampDesktopBitrateKbps(300000U, common::ConnectionType::kTcp,
                                    R"({"desktop":{"bitrateMbps":1e30}})"),
            kMaxUsbDesktopBitrateKbps);
  EXPECT_EQ(ClampDesktopBitrateKbps(300000U, common::ConnectionType::kTcp,
                                    R"({"desktopMaxBitrateKbps":1e300})"),
            kMaxUsbDesktopBitrateKbps);

  auto tq = std::make_shared<base::TaskQueue>("rsi3-rt-tq");
  tq->Start();

  class MinimalSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 10001}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 10002}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver> /*observer*/) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t /*channel_id*/, std::vector<std::byte> /*payload*/,
                  const base::TransportMediaMetadata& /*meta*/) override {
      return true;
    }
  };
  auto sess = std::make_shared<MinimalSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(sess, pcfg, tq);

  SessionRuntimeConfig rt_cfg{};
  rt_cfg.enable_pipewire = false;
  rt_cfg.enable_udp_probe = false;
  rt_cfg.allow_software_fallback = true;
  rt_cfg.custom_encoder_factory = [](const media::video::VideoEncoderParams&) {
    return media::video::CreateSoftwareFallbackEncoder();
  };
  rt_cfg.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_rsi3_restore", ".json");
  StreamingSessionRuntime runtime(rt_cfg, tq);
  ASSERT_TRUE(runtime.Init().ok());

  runtime.ProcessStreamingQosSample(R"({"final_rx_kbps":1e30})");
  runtime.ProcessStreamingQosSample(R"({"final_rx_kbps":-1e30})");

  SessionStartOptions opts{};
  opts.description = "desktop";
  opts.enable_audio_send = true;
  opts.enable_audio_recv = true;
  opts.enable_event_stream = false;
  opts.enable_udp_probe = false;
  opts.displays.push_back(VideoDisplayRequest{.display_id = "d0", .width = 640U, .height = 360U});
  ASSERT_TRUE(runtime.StartSession(conn, opts).has_value());
  ASSERT_NE(runtime.AudioSender(), nullptr);
  ASSERT_NE(runtime.AudioReceiver(), nullptr);

  // 2. Explicit user bypass=true MUST survive HMD screen OFF -> ON transitions (P2-12).
  ASSERT_TRUE(runtime.ApplyAudioConfigJson(R"({"audio":{"bypass":true}})").ok());
  EXPECT_TRUE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_TRUE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_TRUE(runtime.AudioReceiver()->IsBypassEnabled());

  runtime.HandleHmdScreenState(false);
  EXPECT_TRUE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_TRUE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_TRUE(runtime.AudioReceiver()->IsBypassEnabled());

  runtime.HandleHmdScreenState(true);
  EXPECT_TRUE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_TRUE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_TRUE(runtime.AudioReceiver()->IsBypassEnabled());

  // When user bypass=false, screen OFF pauses audio streams without mutating user config,
  // and screen ON resumes them cleanly.
  ASSERT_TRUE(runtime.ApplyAudioConfigJson(R"({"audio":{"bypass":false}})").ok());
  EXPECT_FALSE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_FALSE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_FALSE(runtime.AudioReceiver()->IsBypassEnabled());

  runtime.HandleHmdScreenState(false);
  EXPECT_FALSE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_TRUE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_TRUE(runtime.AudioReceiver()->IsBypassEnabled());

  runtime.HandleHmdScreenState(true);
  EXPECT_FALSE(runtime.AudioDeviceMgr()->ConfigState().bypass);
  EXPECT_FALSE(runtime.AudioSender()->IsBypassEnabled());
  EXPECT_FALSE(runtime.AudioReceiver()->IsBypassEnabled());

  // 3. Post-Shutdown StartSession MUST be rejected (cannot resurrect dead runtime, P1-4).
  runtime.Shutdown();
  const auto post_shutdown = runtime.StartSession(conn, opts);
  EXPECT_FALSE(post_shutdown.has_value());
  EXPECT_FALSE(runtime.IsActive());

  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(rt_cfg.audio_device_options.restore_state_path, ec);
}

TEST(StreamingSessionRuntimeTest, OversizedBgraDownscaleNearestPreservesExactPixelMapping) {
  auto tq = std::make_shared<base::TaskQueue>("rsi4-scale-tq");
  tq->Start();

  struct CapturedFrame {
    uint32_t w = 0U;
    uint32_t h = 0U;
    uint32_t stride = 0U;
    std::vector<uint8_t> pixels;
  };
  auto captured = std::make_shared<CapturedFrame>();

  class PixelCaptureEncoder final : public media::video::IVideoEncoder {
   public:
    explicit PixelCaptureEncoder(std::shared_ptr<CapturedFrame> dst) : dst_(std::move(dst)) {}
    media::video::EncoderBackendType BackendType() const noexcept override {
      return media::video::EncoderBackendType::kMock;
    }
    std::string DeviceName() const override { return "PixelCaptureMock"; }
    common::Result Initialize(const media::video::VideoEncoderParams&) override {
      return common::Result::Ok();
    }
    std::expected<media::video::EncodedVideoFrame, common::Result> Encode(
        const media::video::RawVideoSurface& input, bool /*force_idr*/) override {
      dst_->w = input.width;
      dst_->h = input.height;
      dst_->stride = input.stride[0];
      const size_t bytes = static_cast<size_t>(input.stride[0]) * input.height;
      dst_->pixels.assign(input.plane_data[0], input.plane_data[0] + bytes);
      media::video::EncodedVideoFrame out{};
      out.frame_index = input.frame_index;
      out.is_closed_rap = true;
      out.is_keyframe = true;
      out.nal_flags_verified = true;
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x65}, std::byte{0x88}};
      return out;
    }
    void RequestKeyframe() override {}
    common::Result UpdateBitrate(uint32_t, uint32_t) override { return common::Result::Ok(); }
    void Shutdown() override {}

   private:
    std::shared_ptr<CapturedFrame> dst_;
  };

  class NoopSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 10011}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 10012}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver>) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t, std::vector<std::byte>,
                  const base::TransportMediaMetadata&) override {
      return true;
    }
  };

  auto sess = std::make_shared<NoopSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(sess, pcfg, tq);

  SessionRuntimeConfig rt_cfg{};
  rt_cfg.enable_pipewire = false;
  rt_cfg.enable_udp_probe = false;
  rt_cfg.allow_software_fallback = true;
  rt_cfg.custom_encoder_factory = [captured](const media::video::VideoEncoderParams&) {
    return std::make_unique<PixelCaptureEncoder>(captured);
  };
  rt_cfg.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_rsi4_scale_restore", ".json");

  StreamingSessionRuntime runtime(rt_cfg, tq);
  ASSERT_TRUE(runtime.Init().ok());

  SessionStartOptions opts{};
  opts.description = "desktop";
  opts.enable_audio_send = false;
  opts.enable_audio_recv = false;
  opts.enable_event_stream = false;
  opts.enable_udp_probe = false;
  opts.displays.push_back(
      VideoDisplayRequest{.display_id = "d_scale", .width = 64U, .height = 64U});
  ASSERT_TRUE(runtime.StartSession(conn, opts).has_value());

  // Oversized 195x111 BGRA source with padded stride triggers DownscaleBgraNearest -> 64x64.
  constexpr uint32_t kSrcW = 195U;
  constexpr uint32_t kSrcH = 111U;
  constexpr uint32_t kSrcStride = kSrcW * 4U + 16U;
  std::vector<uint8_t> src(static_cast<size_t>(kSrcStride) * kSrcH, 0U);
  for (uint32_t y = 0U; y < kSrcH; ++y) {
    uint8_t* row = src.data() + static_cast<size_t>(y) * kSrcStride;
    for (uint32_t x = 0U; x < kSrcW; ++x) {
      row[x * 4U + 0U] = static_cast<uint8_t>(x & 0xFFU);
      row[x * 4U + 1U] = static_cast<uint8_t>(y & 0xFFU);
      row[x * 4U + 2U] = static_cast<uint8_t>((x ^ y) & 0xFFU);
      row[x * 4U + 3U] = 0xFFU;
    }
  }

  media::video::RawVideoSurface surf{};
  surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
  surf.plane_data[0] = src.data();
  surf.stride[0] = kSrcStride;
  surf.width = kSrcW;
  surf.height = kSrcH;
  surf.frame_index = 1U;
  // SubmitVideoFrame downscales into PixelCaptureEncoder before attempting switch TX.
  (void)runtime.SubmitVideoFrame("d_scale", surf, {});

  ASSERT_EQ(captured->w, 64U);
  ASSERT_EQ(captured->h, 64U);
  ASSERT_EQ(captured->stride, 64U * 4U);
  ASSERT_EQ(captured->pixels.size(), 64U * 64U * 4U);
  for (uint32_t dy = 0U; dy < 64U; ++dy) {
    const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(dy) * kSrcH) / 64U);
    for (uint32_t dx = 0U; dx < 64U; ++dx) {
      const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(dx) * kSrcW) / 64U);
      const size_t off = (static_cast<size_t>(dy) * 64U + dx) * 4U;
      EXPECT_EQ(captured->pixels[off + 0U], static_cast<uint8_t>(sx & 0xFFU));
      EXPECT_EQ(captured->pixels[off + 1U], static_cast<uint8_t>(sy & 0xFFU));
      EXPECT_EQ(captured->pixels[off + 2U], static_cast<uint8_t>((sx ^ sy) & 0xFFU));
      EXPECT_EQ(captured->pixels[off + 3U], 0xFFU);
    }
  }

  // Also test unaligned source pointer (src + 1 byte offset) exercising memcpy fallback path.
  std::vector<uint8_t> unaligned_backing(src.size() + 4U, 0U);
  std::memcpy(unaligned_backing.data() + 1U, src.data(), src.size());
  const std::vector<uint8_t> aligned_pixels = captured->pixels;
  captured->pixels.clear();
  surf.plane_data[0] = unaligned_backing.data() + 1U;
  surf.frame_index = 2U;
  (void)runtime.SubmitVideoFrame("d_scale", surf, {});
  EXPECT_EQ(captured->pixels, aligned_pixels);

  runtime.Shutdown();
  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(rt_cfg.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// Wave 2A: VR / SteamVR RPC / DP-VR Probe / Eye Frame Relay / HDR10 10-bit Tests
// -----------------------------------------------------------------------------

std::array<uint8_t, 128> BuildValidPicoSpaceProEdid() {
  std::array<uint8_t, 128> edid{};
  // EDID 1.4 magic header
  const std::array<uint8_t, 8> hdr{0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U};
  std::copy(hdr.begin(), hdr.end(), edid.begin());
  // Manufacturer PNP "PIR": P=16, I=9, R=18 -> (16<<10)|(9<<5)|18 = 0x4132
  edid[8] = 0x41U;
  edid[9] = 0x32U;
  // Product code 0x3241 (little-endian)
  edid[10] = 0x41U;
  edid[11] = 0x32U;
  edid[18] = 1U;  // EDID version 1.4
  edid[19] = 4U;
  // Checksum
  uint32_t sum = 0U;
  for (size_t i = 0U; i < 127U; ++i) {
    sum += edid[i];
  }
  edid[127] = static_cast<uint8_t>((256U - (sum & 0xFFU)) & 0xFFU);
  return edid;
}

TEST(StreamingServiceDaemonTest, SteamVrRpcLifecycleStatusJsonAndDpVrProbe) {
  const std::filesystem::path tmp_root =
      std::filesystem::temp_directory_path() /
      ("openpico_vr_rpc_test_" + std::to_string(::getpid()) + "_" +
       protocol::GenerateRandomId(6U));
  std::error_code ec;
  std::filesystem::remove_all(tmp_root, ec);

  // Fake SteamVR root + fake DP-VR sysfs connector with valid PICO Space Pro EDID.
  const std::filesystem::path fake_svr = tmp_root / "SteamVR";
  std::filesystem::create_directories(fake_svr / "bin");
  std::ofstream(fake_svr / "bin" / "vrstartup.sh") << "#!/bin/sh\n";

  const std::filesystem::path fake_sysfs = tmp_root / "sys_drm";
  const std::filesystem::path dp_conn = fake_sysfs / "card1-DP-1";
  std::filesystem::create_directories(dp_conn);
  std::ofstream(dp_conn / "status") << "connected\n";
  const auto pico_edid = BuildValidPicoSpaceProEdid();
  {
    std::ofstream edid_out(dp_conn / "edid", std::ios::binary);
    edid_out.write(reinterpret_cast<const char*>(pico_edid.data()),
                   static_cast<std::streamsize>(pico_edid.size()));
  }

  const std::string pipe_path = UniqueTempPath("openpico_vr_pipe", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_vr_steamvr", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.vr_config.probe_steamvr_on_start = true;
  cfg.vr_config.steamvr_discovery_options.custom_steamvr_path = fake_svr;
  cfg.vr_config.steamvr_discovery_options.allow_env_overrides = false;
  cfg.vr_config.allow_steamvr_launch = false;
  cfg.vr_config.probe_dpvr_on_start = true;
  cfg.vr_config.dpvr_discovery_options.sysfs_drm_root = fake_sysfs;
  cfg.vr_config.dpvr_discovery_options.allow_env_override = false;
  cfg.vr_config.enable_vrcft_osc = true;
  cfg.vr_config.vrcft_osc_config.target_host = "127.0.0.1";
  cfg.vr_config.vrcft_osc_config.target_port = 19000U;
  cfg.vr_config.vrcft_osc_config.oscquery_http_port = 0U;

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());
  EXPECT_EQ(daemon.ResolvedSteamVrSocketPath(), svr_sock);
  EXPECT_TRUE(daemon.IsDpVrDetected());
  EXPECT_EQ(daemon.CurrentSteamVrState(), ps_rpc::pico_connect::kSteamVRStateInstalled);
  EXPECT_GT(daemon.BoundVrcftOscQueryPort(), 0U);

  {
    const auto st = nlohmann::json::parse(daemon.StatusJson());
    ASSERT_TRUE(st.contains("vr"));
    EXPECT_EQ(st["vr"]["steamvr_state"].get<std::string>(), "installed");
    EXPECT_FALSE(st["vr"]["steamvr_ipc_connected"].get<bool>());
    EXPECT_TRUE(st["vr"]["vrcft_osc_enabled"].get<bool>());
    EXPECT_EQ(st["vr"]["vrcft_osc_port"].get<int>(), 19000);
    EXPECT_TRUE(st["vr"]["dpvr_detected"].get<bool>());
    EXPECT_FALSE(st["vr"]["hdr10_active"].get<bool>());
    EXPECT_EQ(st["vr"]["protocol_generation"].get<std::string>(), "auto");
  }

  // Connect SteamVR driver IPC client and greet.
  vr::SteamVrIpcClient driver(svr_sock);
  ASSERT_TRUE(driver.Connect());
  vr::SteamVrClientHello hello{};
  hello.pid = static_cast<uint32_t>(::getpid());
  std::strncpy(hello.driver_version, "2.0.0", sizeof(hello.driver_version) - 1U);
  ASSERT_TRUE(driver.SendHello(hello));
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.CurrentSteamVrState() == ps_rpc::pico_connect::kSteamVRStateConnected;
  }));
  {
    const auto st = nlohmann::json::parse(daemon.StatusJson());
    EXPECT_EQ(st["vr"]["steamvr_state"].get<std::string>(), "connected");
    EXPECT_TRUE(st["vr"]["steamvr_ipc_connected"].get<bool>());
  }

  // Attach primary local PICOConnectExternal client to drive SteamVR RPC lifecycle.
  std::mutex ev_mutex;
  std::vector<std::pair<std::string, nlohmann::json>> rx_events;
  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_json_event = [&](std::string_view ev_type, std::string_view json_str) {
    std::lock_guard<std::mutex> lock(ev_mutex);
    rx_events.emplace_back(std::string(ev_type), nlohmann::json::parse(json_str, nullptr, false));
  };
  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  auto wait_for_event = [&](std::string_view ev_type, size_t min_count = 1U) {
    return WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(ev_mutex);
      size_t n = 0U;
      for (const auto& [t, _] : rx_events) {
        if (t == ev_type) ++n;
      }
      return n >= min_count;
    });
  };

  // 1. GetSteamVRStateRequest -> kSteamVRStateConnected.
  {
    ps_rpc::pico_connect::GetSteamVRStateRequest req;
    req.set_request_id("get_1");
    ASSERT_TRUE(app->SendProtoEvent(req).ok());
    ASSERT_TRUE(wait_for_event("GetSteamVRStateResponse", 1U));
    std::lock_guard<std::mutex> lock(ev_mutex);
    bool verified = false;
    for (const auto& [t, j] : rx_events) {
      if (t == "GetSteamVRStateResponse" && j.value("request_id", "") == "get_1") {
        EXPECT_EQ(j.value("state", ""), "kSteamVRStateConnected");
        verified = true;
      }
    }
    EXPECT_TRUE(verified);
  }

  // 2. LaunchSteamVRRequest (verified without spawning real SteamVR process).
  {
    ps_rpc::pico_connect::LaunchSteamVRRequest req;
    req.set_request_id("launch_1");
    ASSERT_TRUE(app->SendProtoEvent(req).ok());
    ASSERT_TRUE(wait_for_event("LaunchSteamVRResponse", 1U));
    std::lock_guard<std::mutex> lock(ev_mutex);
    bool verified = false;
    for (const auto& [t, j] : rx_events) {
      if (t == "LaunchSteamVRResponse" && j.value("request_id", "") == "launch_1") {
        EXPECT_EQ(j["result"].value("result_code", -1), 0);
        verified = true;
      }
    }
    EXPECT_TRUE(verified);
  }

  // 3. InitializeSteamVRDriverRequest -> updates SteamVrDisplayConfig & replies.
  {
    ps_rpc::pico_connect::InitializeSteamVRDriverRequest req;
    req.set_request_id("init_1");
    req.mutable_hmd_device_info()->set_device_name("PICO Space Pro");
    req.mutable_hmd_device_info()->set_device_id("SWAN-9999");
    req.set_width(4200);
    req.set_height(3882);
    req.set_frame_rate(90);
    req.set_half_frame_rate_flag(false);
    ASSERT_TRUE(app->SendProtoEvent(req).ok());
    ASSERT_TRUE(wait_for_event("InitializeSteamVRDriverResponse", 1U));

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.HasConfig() && driver.LatestConfig().render_eye_width == 4200U;
    }));
    const auto dcfg = driver.LatestConfig();
    EXPECT_EQ(dcfg.render_eye_width, 4200U);
    EXPECT_EQ(dcfg.render_eye_height, 3882U);
    EXPECT_FLOAT_EQ(dcfg.refresh_rate_hz, 90.0F);
    EXPECT_STREQ(dcfg.model_name, "PICO Space Pro");
    EXPECT_STREQ(dcfg.serial_number, "SWAN-9999");
  }

  // 4. StartSteamVRDriverRequest -> kSteamVRStateStreaming + UpdateSteamVRStateEvent.
  {
    ps_rpc::pico_connect::StartSteamVRDriverRequest req;
    req.set_request_id("start_1");
    req.set_connect_type(ps_rpc::kConnectionTcp);
    ASSERT_TRUE(app->SendProtoEvent(req).ok());
    ASSERT_TRUE(wait_for_event("StartSteamVRDriverResponse", 1U));
    ASSERT_TRUE(wait_for_event("UpdateSteamVRStateEvent", 1U));
    EXPECT_EQ(daemon.CurrentSteamVrState(), ps_rpc::pico_connect::kSteamVRStateStreaming);
    const auto st = nlohmann::json::parse(daemon.StatusJson());
    EXPECT_EQ(st["vr"]["steamvr_state"].get<std::string>(), "streaming");
  }

  // 5. ChangeFrameRateEvent & ChangeHalfFrameRateFlagEvent propagate to SteamVR driver.
  {
    ps_rpc::pico_connect::ChangeFrameRateEvent fps_ev;
    fps_ev.set_frame_rate(120);
    ASSERT_TRUE(app->SendProtoEvent(fps_ev).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return std::fabs(driver.LatestConfig().refresh_rate_hz - 120.0F) < 0.1F;
    }));

    ps_rpc::pico_connect::ChangeHalfFrameRateFlagEvent half_ev;
    half_ev.set_half_frame_rate_flag(true);
    ASSERT_TRUE(app->SendProtoEvent(half_ev).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return std::fabs(driver.LatestConfig().refresh_rate_hz - 60.0F) < 0.1F;
    }));
  }

  // 6. StopSteamVRDriverRequest -> stops streaming state & emits UpdateSteamVRStateEvent.
  {
    ps_rpc::pico_connect::StopSteamVRDriverRequest req;
    req.set_request_id("stop_1");
    ASSERT_TRUE(app->SendProtoEvent(req).ok());
    ASSERT_TRUE(wait_for_event("StopSteamVRDriverResponse", 1U));
    EXPECT_EQ(daemon.CurrentSteamVrState(), ps_rpc::pico_connect::kSteamVRStateConnected);
    const auto st = nlohmann::json::parse(daemon.StatusJson());
    EXPECT_EQ(st["vr"]["steamvr_state"].get<std::string>(), "connected");
  }

  // 7. ChangeHandInteractiveFlagEvent(false) and ChangeBodyTrackerConfigEvent succeed cleanly.
  {
    ps_rpc::pico_connect::ChangeHandInteractiveFlagEvent hand_flag;
    hand_flag.set_enable_flag(false);
    ASSERT_TRUE(app->SendProtoEvent(hand_flag).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.HasTracking() &&
             driver.LatestTracking().left_hand_emulation.pose.connected == 0U;
    }));

    ps_rpc::pico_connect::ChangeBodyTrackerConfigEvent body_cfg;
    auto* entry = body_cfg.add_config();
    entry->set_joint_type(1);
    entry->set_enable_flag(false);
    ASSERT_TRUE(app->SendProtoEvent(body_cfg).ok());
  }

  driver.Disconnect();
  app.reset();
  daemon.Stop();

  // 8. LaunchSteamVRRequest without installed SteamVR returns kInitDriverClientFailed.
  {
    const std::string pipe_missing = UniqueTempPath("openpico_vr_missing", ".sock");
    auto missing_cfg = MakeIsolatedDaemonConfig(pipe_missing);
    missing_cfg.vr_config.probe_steamvr_on_start = true;
    missing_cfg.vr_config.steamvr_discovery_options.home_dir = tmp_root / "empty_home";
    missing_cfg.vr_config.steamvr_discovery_options.allow_env_overrides = false;
    missing_cfg.vr_config.allow_steamvr_launch = false;
    StreamingServiceDaemon missing_daemon(missing_cfg);
    ASSERT_TRUE(missing_daemon.Start().ok());
    EXPECT_EQ(missing_daemon.CurrentSteamVrState(), ps_rpc::pico_connect::kSteamVRStateUndef);

    std::mutex m_mutex;
    std::optional<int32_t> launch_code;
    client::PicoConnectExternalConfig m_cfg{};
    m_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
    m_cfg.client_config.endpoint_host = pipe_missing;
    client::PicoConnectExternalCallbacks m_cbs{};
    m_cbs.on_json_event = [&](std::string_view ev_type, std::string_view json_str) {
      if (ev_type == "LaunchSteamVRResponse") {
        const auto j = nlohmann::json::parse(json_str, nullptr, false);
        if (!j.is_discarded() && j.contains("result")) {
          std::lock_guard<std::mutex> lock(m_mutex);
          launch_code = j["result"].value("result_code", 0);
        }
      }
    };
    auto m_app = client::PICOConnectExternal::Create(m_cfg, m_cbs);
    ASSERT_TRUE(m_app->ConnectToServiceSync().ok());
    ps_rpc::pico_connect::LaunchSteamVRRequest lreq;
    lreq.set_request_id("launch_missing");
    ASSERT_TRUE(m_app->SendProtoEvent(lreq).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(m_mutex);
      return launch_code.has_value();
    }));
    EXPECT_EQ(static_cast<uint32_t>(*launch_code),
              common::errors::service::kInitDriverClientFailed.Code());
    m_app.reset();
    missing_daemon.Stop();
    std::filesystem::remove(missing_cfg.remote_config.cache_file_path, ec);
    std::filesystem::remove(missing_cfg.session_config.audio_device_options.restore_state_path, ec);
  }

  std::filesystem::remove_all(tmp_root, ec);
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingSessionRuntimeTest, Hdr10TenBitVideoConfigAndSurfacePassThrough) {
  // Verify JSON color-space parser directly first.
  {
    const auto parsed = ParseVideoColorConfigJson(
        R"({"desktop":{"hdr10":true,"fullRange":false,
            "hdrMetadata":{"maxCllNits":1000,"maxFallNits":400,
                           "maxLuminanceNits":1200,"minLuminance10000th":50}}})");
    ASSERT_TRUE(parsed.color_space.has_value());
    EXPECT_EQ(*parsed.color_space, media::video::VideoColorSpace::kHdr10PqBt2020);
    ASSERT_TRUE(parsed.full_range.has_value());
    EXPECT_FALSE(*parsed.full_range);
    ASSERT_TRUE(parsed.hdr_metadata.has_value());
    EXPECT_EQ(parsed.hdr_metadata->max_cll_nits, 1000U);
    EXPECT_EQ(parsed.hdr_metadata->max_fall_nits, 400U);
    EXPECT_EQ(parsed.hdr_metadata->max_luminance_nits, 1200U);
    EXPECT_EQ(parsed.hdr_metadata->min_luminance_10000th, 50U);
  }
  {
    const auto parsed = ParseVideoColorConfigJson(R"({"colorSpace":"hdr10"})");
    ASSERT_TRUE(parsed.color_space.has_value());
    EXPECT_EQ(*parsed.color_space, media::video::VideoColorSpace::kHdr10PqBt2020);
  }

  auto tq = std::make_shared<base::TaskQueue>("hdr10-rt-tq");
  tq->Start();

  struct ObservedEncode {
    media::video::VideoEncoderParams init_params{};
    std::vector<media::video::RawVideoSurface::Storage> seen_storages;
    std::vector<std::pair<uint32_t, uint32_t>> seen_dims;
  };
  auto observed = std::make_shared<ObservedEncode>();

  class HdrInspectEncoder final : public media::video::IVideoEncoder {
   public:
    explicit HdrInspectEncoder(std::shared_ptr<ObservedEncode> obs) : obs_(std::move(obs)) {}
    media::video::EncoderBackendType BackendType() const noexcept override {
      return media::video::EncoderBackendType::kMock;
    }
    std::string DeviceName() const override { return "HdrInspectMock"; }
    common::Result Initialize(const media::video::VideoEncoderParams& params) override {
      obs_->init_params = params;
      return common::Result::Ok();
    }
    std::expected<media::video::EncodedVideoFrame, common::Result> Encode(
        const media::video::RawVideoSurface& input, bool /*force_idr*/) override {
      obs_->seen_storages.push_back(input.storage);
      obs_->seen_dims.emplace_back(input.width, input.height);
      media::video::EncodedVideoFrame out{};
      out.frame_index = input.frame_index;
      out.is_closed_rap = true;
      out.is_keyframe = true;
      out.nal_flags_verified = true;
      out.full_range_flag = obs_->init_params.full_range ? 1 : 0;
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x65}, std::byte{0x88}};
      return out;
    }
    void RequestKeyframe() override {}
    common::Result UpdateBitrate(uint32_t, uint32_t) override { return common::Result::Ok(); }
    void Shutdown() override {}

   private:
    std::shared_ptr<ObservedEncode> obs_;
  };

  class NoopSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 10111}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 10112}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver>) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t, std::vector<std::byte>,
                  const base::TransportMediaMetadata&) override {
      return true;
    }
  };

  auto sess = std::make_shared<NoopSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(sess, pcfg, tq);

  SessionRuntimeConfig rt_cfg{};
  rt_cfg.enable_pipewire = false;
  rt_cfg.enable_udp_probe = false;
  rt_cfg.allow_software_fallback = true;
  rt_cfg.custom_encoder_factory = [observed](const media::video::VideoEncoderParams&) {
    return std::make_unique<HdrInspectEncoder>(observed);
  };
  rt_cfg.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_hdr10_restore", ".json");

  StreamingSessionRuntime runtime(rt_cfg, tq);
  ASSERT_TRUE(runtime.Init().ok());

  // 1. SDR desktop default MUST remain BT.709 Full-Range (zero regression).
  {
    SessionStartOptions sdr_opts{};
    sdr_opts.description = "desktop";
    sdr_opts.enable_audio_send = false;
    sdr_opts.enable_audio_recv = false;
    sdr_opts.enable_event_stream = false;
    sdr_opts.enable_udp_probe = false;
    sdr_opts.displays.push_back(
        VideoDisplayRequest{.display_id = "sdr_0", .width = 1280U, .height = 720U});
    ASSERT_TRUE(runtime.StartSession(conn, sdr_opts).has_value());
    EXPECT_EQ(observed->init_params.color_space, media::video::VideoColorSpace::kSdrBt709);
    EXPECT_EQ(observed->init_params.bit_depth, common::VideoBitDepth::k8Bit);
    EXPECT_TRUE(observed->init_params.full_range);
    EXPECT_FALSE(runtime.IsHdr10Active());
  }

  // 2. Explicit HDR10 10-bit VideoDisplayRequest propagates kHdr10PqBt2020, metadata, and passes
  //    kCpuAbgr2101010 / kCpuRgba16F / kCpuP010 directly without downconverting to 8-bit BGRA.
  {
    observed->seen_storages.clear();
    observed->seen_dims.clear();
    SessionStartOptions hdr_opts{};
    hdr_opts.description = "desktop";
    hdr_opts.enable_audio_send = false;
    hdr_opts.enable_audio_recv = false;
    hdr_opts.enable_event_stream = false;
    hdr_opts.enable_udp_probe = false;
    VideoDisplayRequest disp{};
    disp.display_id = "hdr_0";
    disp.width = 128U;
    disp.height = 128U;
    disp.codec = common::VideoCodecType::kH265;
    disp.bit_depth = common::VideoBitDepth::k10Bit;
    disp.color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
    disp.hdr_metadata = media::video::HdrMasteringMetadata{1000U, 400U, 1000U, 50U};
    disp.full_range = false;
    hdr_opts.displays.push_back(disp);
    ASSERT_TRUE(runtime.StartSession(conn, hdr_opts).has_value());
    EXPECT_EQ(observed->init_params.codec, common::VideoCodecType::kH265);
    EXPECT_EQ(observed->init_params.bit_depth, common::VideoBitDepth::k10Bit);
    EXPECT_EQ(observed->init_params.color_space, media::video::VideoColorSpace::kHdr10PqBt2020);
    EXPECT_FALSE(observed->init_params.full_range);
    EXPECT_EQ(observed->init_params.hdr_metadata.max_cll_nits, 1000U);
    EXPECT_EQ(observed->init_params.hdr_metadata.max_fall_nits, 400U);
    EXPECT_TRUE(runtime.IsHdr10Active());

    std::vector<uint8_t> abgr10(128U * 128U * 4U, 0x3AU);
    media::video::RawVideoSurface s1{};
    s1.storage = media::video::RawVideoSurface::Storage::kCpuAbgr2101010;
    s1.plane_data[0] = abgr10.data();
    s1.stride[0] = 128U * 4U;
    s1.width = 128U;
    s1.height = 128U;
    s1.frame_index = 1U;
    (void)runtime.SubmitVideoFrame("hdr_0", s1, {});

    std::vector<uint8_t> f16(128U * 128U * 8U, 0x11U);
    media::video::RawVideoSurface s2{};
    s2.storage = media::video::RawVideoSurface::Storage::kCpuRgba16F;
    s2.plane_data[0] = f16.data();
    s2.stride[0] = 128U * 8U;
    s2.width = 128U;
    s2.height = 128U;
    s2.frame_index = 2U;
    (void)runtime.SubmitVideoFrame("hdr_0", s2, {});

    std::vector<uint8_t> p010_y(128U * 128U * 2U, 0x80U);
    std::vector<uint8_t> p010_uv(128U * 64U * 2U, 0x80U);
    media::video::RawVideoSurface s3{};
    s3.storage = media::video::RawVideoSurface::Storage::kCpuP010;
    s3.plane_data[0] = p010_y.data();
    s3.plane_data[1] = p010_uv.data();
    s3.stride[0] = 128U * 2U;
    s3.stride[1] = 128U * 2U;
    s3.width = 128U;
    s3.height = 128U;
    s3.frame_index = 3U;
    (void)runtime.SubmitVideoFrame("hdr_0", s3, {});

    // Oversized RGBA16F must preserve Storage::kCpuRgba16F (never downconvert to 8-bit BGRA).
    std::vector<uint8_t> big_f16(192U * 192U * 8U, 0x22U);
    media::video::RawVideoSurface s4{};
    s4.storage = media::video::RawVideoSurface::Storage::kCpuRgba16F;
    s4.plane_data[0] = big_f16.data();
    s4.stride[0] = 192U * 8U;
    s4.width = 192U;
    s4.height = 192U;
    s4.frame_index = 4U;
    (void)runtime.SubmitVideoFrame("hdr_0", s4, {});

    ASSERT_EQ(observed->seen_storages.size(), 4U);
    EXPECT_EQ(observed->seen_storages[0],
              media::video::RawVideoSurface::Storage::kCpuAbgr2101010);
    EXPECT_EQ(observed->seen_storages[1], media::video::RawVideoSurface::Storage::kCpuRgba16F);
    EXPECT_EQ(observed->seen_storages[2], media::video::RawVideoSurface::Storage::kCpuP010);
    EXPECT_EQ(observed->seen_storages[3], media::video::RawVideoSurface::Storage::kCpuRgba16F);
    EXPECT_EQ(observed->seen_dims[3], (std::pair<uint32_t, uint32_t>{128U, 128U}));
  }

  // 3. Config-JSON HDR10 activation ("hdr": true) with 10-bit HEVC VideoDisplayRequest.
  {
    SessionStartOptions json_hdr_opts{};
    json_hdr_opts.description = "desktop";
    json_hdr_opts.config_json = R"({"desktop":{"hdr":true}})";
    json_hdr_opts.enable_audio_send = false;
    json_hdr_opts.enable_audio_recv = false;
    json_hdr_opts.enable_event_stream = false;
    json_hdr_opts.enable_udp_probe = false;
    VideoDisplayRequest disp{};
    disp.display_id = "hdr_json";
    disp.width = 128U;
    disp.height = 128U;
    disp.codec = common::VideoCodecType::kH265;
    disp.bit_depth = common::VideoBitDepth::k10Bit;
    json_hdr_opts.displays.push_back(disp);
    ASSERT_TRUE(runtime.StartSession(conn, json_hdr_opts).has_value());
    EXPECT_EQ(observed->init_params.color_space, media::video::VideoColorSpace::kHdr10PqBt2020);
    EXPECT_EQ(observed->init_params.bit_depth, common::VideoBitDepth::k10Bit);
    EXPECT_TRUE(runtime.IsHdr10Active());
  }

  runtime.Shutdown();
  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(rt_cfg.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, VrEyeFrameRelayAndDpVrDirectModeSkip) {
  const std::string pipe_path = UniqueTempPath("openpico_dpvr_pipe", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_dpvr_svr", ".sock");
  auto encoded_frames = std::make_shared<std::atomic<uint32_t>>(0U);

  class CountingEncoder final : public media::video::IVideoEncoder {
   public:
    explicit CountingEncoder(std::shared_ptr<std::atomic<uint32_t>> cnt) : cnt_(std::move(cnt)) {}
    media::video::EncoderBackendType BackendType() const noexcept override {
      return media::video::EncoderBackendType::kMock;
    }
    std::string DeviceName() const override { return "CountingVrMock"; }
    common::Result Initialize(const media::video::VideoEncoderParams&) override {
      return common::Result::Ok();
    }
    std::expected<media::video::EncodedVideoFrame, common::Result> Encode(
        const media::video::RawVideoSurface& input, bool /*force_idr*/) override {
      cnt_->fetch_add(1U, std::memory_order_acq_rel);
      media::video::EncodedVideoFrame out{};
      out.frame_index = input.frame_index;
      out.is_closed_rap = true;
      out.is_keyframe = true;
      out.nal_flags_verified = true;
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x65}, std::byte{0x88}};
      return out;
    }
    void RequestKeyframe() override {}
    common::Result UpdateBitrate(uint32_t, uint32_t) override { return common::Result::Ok(); }
    void Shutdown() override {}

   private:
    std::shared_ptr<std::atomic<uint32_t>> cnt_;
  };

  class NoopSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 10211}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 10212}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver>) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t, std::vector<std::byte>,
                  const base::TransportMediaMetadata&) override {
      return true;
    }
  };

  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.vr_config.dpvr_direct_mode = false;
  cfg.session_config.custom_encoder_factory =
      [encoded_frames](const media::video::VideoEncoderParams&) {
        return std::make_unique<CountingEncoder>(encoded_frames);
      };

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  auto tq = std::make_shared<base::TaskQueue>("vr-eye-tq");
  tq->Start();
  auto sess = std::make_shared<NoopSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(sess, pcfg, tq);

  SessionStartOptions start_opts{};
  start_opts.description = "steamvr";
  start_opts.enable_audio_send = false;
  start_opts.enable_audio_recv = false;
  start_opts.enable_event_stream = false;
  start_opts.enable_udp_probe = false;
  start_opts.displays.push_back(
      VideoDisplayRequest{.display_id = "left_eye", .width = 64U, .height = 64U});
  auto local_param = daemon.SessionRuntime()->StartSession(conn, start_opts);
  ASSERT_TRUE(local_param.has_value());
  common::SessionParam remote_param = *local_param;
  remote_param.video_streams[0].connection_config.channel = 5U;
  ASSERT_TRUE(daemon.SessionRuntime()->ApplyRemoteSessionParam(remote_param).ok());

  vr::SteamVrIpcClient driver(svr_sock);
  ASSERT_TRUE(driver.Connect());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.SteamVrIpc() && daemon.SteamVrIpc()->ConnectedClientCount() == 1U;
  }));

  // 1. Wireless/USB mode: eye frame is encoded via VR VideoSendStream and acked.
  std::vector<uint8_t> pixels(64U * 64U * 4U, 0x44U);
  vr::SteamVrSubmittedFrameDesc desc{};
  desc.frame_index = 10U;
  desc.eye = 0U;
  desc.width = 64U;
  desc.height = 64U;
  desc.stride = 64U * 4U;
  ASSERT_TRUE(driver.SubmitCpuEyeFrame(desc, pixels));
  ASSERT_TRUE(WaitUntil([&]() {
    (void)driver.PollIncoming(20);
    return driver.LatestFrameAck().frame_index == 10U;
  }));
  EXPECT_EQ(driver.LatestFrameAck().status, 0U);
  EXPECT_EQ(encoded_frames->load(std::memory_order_acquire), 1U);
  EXPECT_EQ(daemon.DpVrSkippedEncodeFrames(), 0U);

  // 2. Toggle DP-VR direct-display mode via ChangeConfigEvent -> skips encode & still acks!
  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  auto app = client::PICOConnectExternal::Create(ext_cfg);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  ASSERT_TRUE(app->SetConnectConfig(R"({"vr":{"dpvrDirectMode":true}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    const auto st = nlohmann::json::parse(daemon.StatusJson());
    return st["vr"]["dpvr_direct_mode"].get<bool>();
  }));

  desc.frame_index = 11U;
  ASSERT_TRUE(driver.SubmitCpuEyeFrame(desc, pixels));
  ASSERT_TRUE(WaitUntil([&]() {
    (void)driver.PollIncoming(20);
    return driver.LatestFrameAck().frame_index == 11U;
  }));
  EXPECT_EQ(driver.LatestFrameAck().status, 0U);
  EXPECT_EQ(encoded_frames->load(std::memory_order_acquire), 1U);
  EXPECT_EQ(daemon.DpVrSkippedEncodeFrames(), 1U);

  driver.Disconnect();
  app.reset();
  daemon.Stop();
  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// Wave 3 RSI-6B: Adversarial VR Ingress, Concurrent Start/Stop & 10-bit Bounds
// -----------------------------------------------------------------------------

TEST(StreamingServiceDaemonTest, AdversarialVrTrackingPayloadsSanitizedAndCapped) {
  // Bind loopback UDP receiver to inspect emitted VRCFT OSC parameters.
  base::UniqueFd osc_rx_fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(osc_rx_fd.Valid());
  sockaddr_in osc_addr{};
  osc_addr.sin_family = AF_INET;
  osc_addr.sin_port = 0;
  ::inet_pton(AF_INET, "127.0.0.1", &osc_addr.sin_addr);
  ASSERT_EQ(::bind(osc_rx_fd.Get(), reinterpret_cast<const sockaddr*>(&osc_addr), sizeof(osc_addr)),
            0);
  socklen_t osc_len = sizeof(osc_addr);
  ASSERT_EQ(::getsockname(osc_rx_fd.Get(), reinterpret_cast<sockaddr*>(&osc_addr), &osc_len), 0);
  const uint16_t osc_port = ntohs(osc_addr.sin_port);

  const std::string pipe_path = UniqueTempPath("openpico_adv_vr_pipe", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_adv_vr_svr", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.vr_config.enable_vrcft_osc = true;
  cfg.vr_config.vrcft_osc_config.target_host = "127.0.0.1";
  cfg.vr_config.vrcft_osc_config.target_port = osc_port;
  cfg.vr_config.vrcft_osc_config.oscquery_http_port = 0U;
  cfg.vr_config.vrcft_osc_config.max_send_hz = 240U;

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  vr::SteamVrIpcClient driver(svr_sock);
  ASSERT_TRUE(driver.Connect());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.SteamVrIpc() && daemon.SteamVrIpc()->ConnectedClientCount() == 1U;
  }));

  const float kNaN = std::numeric_limits<float>::quiet_NaN();
  const float kInf = std::numeric_limits<float>::infinity();
  const double kNaND = std::numeric_limits<double>::quiet_NaN();
  const double kInfD = std::numeric_limits<double>::infinity();

  auto assert_pose_finite = [](const vr::SteamVrPoseSample& p) {
    for (float v : p.pos) EXPECT_TRUE(std::isfinite(v));
    for (float v : p.rot) EXPECT_TRUE(std::isfinite(v));
    for (float v : p.lin_vel) EXPECT_TRUE(std::isfinite(v));
    for (float v : p.ang_vel) EXPECT_TRUE(std::isfinite(v));
  };

  // 1. Hostile DevicePoseEvent: 200 poses (> 64 cap) + NaN/Inf positions/rotations -> pose_valid=0.
  {
    ps_rpc::DevicePoseEvent ev;
    ev.set_timestamp_ns(-999);
    auto* head = ev.add_pose_arr();
    head->set_device_type(ps_rpc::kDeviceTypeHead);
    head->set_active(true);
    head->set_location_flags(vr::kJointPoseValidMask);
    head->mutable_position()->set_x(kNaN);
    head->mutable_position()->set_y(kInf);
    head->mutable_position()->set_z(-kInf);
    head->mutable_rotation()->set_x(kNaN);
    head->mutable_rotation()->set_w(kNaN);
    head->mutable_linear()->mutable_velocity()->set_x(kInf);
    head->mutable_angular()->mutable_velocity()->set_y(kNaN);
    for (int i = 0; i < 199; ++i) {
      auto* extra = ev.add_pose_arr();
      extra->set_device_type(ps_rpc::kDeviceTypeHandController);
      extra->set_hand_side(ps_rpc::kSideLeft);
      extra->set_active(true);
      extra->mutable_position()->set_x(1.0e9F);  // Exceeds physical kMaxPoseCoordMeters
    }
    auto msg = protocol::MakeEventMessage(ev);
    ASSERT_TRUE(msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*msg));

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.HasTracking() && driver.LatestTracking().sequence >= 1U;
    }));
    const auto snap = driver.LatestTracking();
    assert_pose_finite(snap.hmd);
    assert_pose_finite(snap.left_controller.pose);
    EXPECT_EQ(snap.hmd.pose_valid, 0U);
    EXPECT_EQ(snap.left_controller.pose.pose_valid, 0U);
  }

  // 2. Hostile HandJointLocationsEvent: >31 joints, invalid side_type (-1), NaN/Inf poses & aim.
  {
    const uint64_t seq_before = driver.LatestTracking().sequence;
    ps_rpc::HandJointLocationsEvent ev;
    auto* bad_side = ev.add_hand_joints();
    bad_side->set_side_type(static_cast<ps_rpc::SideType>(-5));
    bad_side->set_is_active(true);
    auto* lh = ev.add_hand_joints();
    lh->set_side_type(ps_rpc::kSideLeft);
    lh->set_timestamp_ns(100'000'000LL);
    lh->set_is_active(true);
    for (int i = 0; i < 100; ++i) {
      auto* j = lh->add_joint_locations();
      j->set_location_flags(vr::kJointPoseValidMask);
      j->mutable_pose()->mutable_position()->set_x((i % 2 == 0) ? kNaN : kInf);
      j->mutable_pose()->mutable_position()->set_y(1.0F);
      j->mutable_pose()->mutable_orientation()->set_w(kNaN);
      j->set_radius(kInf);
    }
    auto* aim = lh->mutable_aim_state();
    aim->set_status(vr::kHandAimComputedBit | vr::kHandAimValidBit);
    aim->mutable_aim_pose()->mutable_position()->set_x(kNaN);
    aim->set_pinch_strength_index(kNaN);
    aim->set_click_strength(kInf);

    auto msg = protocol::MakeEventMessage(ev);
    ASSERT_TRUE(msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*msg));
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestTracking().sequence > seq_before;
    }));
    const auto snap = driver.LatestTracking();
    assert_pose_finite(snap.left_hand_emulation.pose);
    EXPECT_EQ(snap.left_hand_emulation.pose.pose_valid, 0U);
    EXPECT_TRUE(std::isfinite(snap.left_hand_emulation.trigger_value));
    EXPECT_TRUE(std::isfinite(snap.left_hand_emulation.grip_value));
  }

  // 3. Hostile EyeTrackingDataEvent + FacialSimulationDataEvent (>128 weights, NaN/Inf).
  {
    const uint64_t seq_before = driver.LatestTracking().sequence;
    ps_rpc::EyeTrackingDataEvent eye_ev;
    eye_ev.set_timestamp_ns(200'000'000LL);
    eye_ev.set_et_pico_available(true);
    auto* pico = eye_ev.mutable_et_pico();
    pico->set_left_eye_pose_status(1);
    pico->set_right_eye_pose_status(1);
    pico->set_combined_eye_pose_status(1);
    pico->mutable_left_eye_gaze_vector()->set_x(kNaN);
    pico->mutable_right_eye_gaze_vector()->set_y(kInf);
    pico->mutable_combined_eye_gaze_vector()->set_z(1.0e30F);
    pico->set_left_eye_openness(kNaN);
    pico->set_right_eye_openness(-kInf);
    pico->set_left_eye_pupil_dilation(kInf);
    eye_ev.mutable_gaze_data()->set_left_eye_gaze_x(kNaN);
    auto eye_msg = protocol::MakeEventMessage(eye_ev);
    ASSERT_TRUE(eye_msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*eye_msg));

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestTracking().sequence > seq_before;
    }));
    const auto snap = driver.LatestTracking();
    EXPECT_EQ(snap.eye_gaze_valid, 0U);
    EXPECT_TRUE(std::isfinite(snap.eye_gaze_x));
    EXPECT_TRUE(std::isfinite(snap.eye_gaze_y));

    ps_rpc::FacialSimulationDataEvent face_ev;
    face_ev.set_timestamp_ns(210'000'000LL);
    face_ev.set_is_active(true);
    face_ev.set_upper_face_data_valid(true);
    face_ev.set_lower_face_data_valid(true);
    for (int i = 0; i < 512; ++i) {
      face_ev.add_face_expression_weight((i % 3 == 0) ? kNaN : ((i % 3 == 1) ? kInf : 0.42F));
    }
    for (int i = 0; i < 300; ++i) {
      face_ev.add_lip_expression_data(kNaN);
    }
    auto face_msg = protocol::MakeEventMessage(face_ev);
    ASSERT_TRUE(face_msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*face_msg));

    // Verify any emitted OSC float parameter is strictly finite and in [-1, 1].
    std::array<uint8_t, 4096> udp_buf{};
    bool saw_valid_osc = false;
    ASSERT_TRUE(WaitUntil([&]() {
      struct pollfd pfd {};
      pfd.fd = osc_rx_fd.Get();
      pfd.events = POLLIN;
      while (::poll(&pfd, 1U, 20) > 0) {
        const ssize_t n = ::recv(osc_rx_fd.Get(), udp_buf.data(), udp_buf.size(), 0);
        if (n <= 0) break;
        const auto msgs =
            vr::DecodeOscPacket(std::span<const uint8_t>(udp_buf.data(), static_cast<size_t>(n)));
        if (!msgs.has_value()) continue;
        for (const auto& m : *msgs) {
          for (const auto& arg : m.arguments) {
            if (const auto* fv = std::get_if<float>(&arg)) {
              EXPECT_TRUE(std::isfinite(*fv));
              EXPECT_GE(*fv, -1.0F);
              EXPECT_LE(*fv, 1.0F);
              saw_valid_osc = true;
            }
          }
        }
      }
      return saw_valid_osc;
    }));
  }

  // 4. Hostile ControllerButtonEvent (INT64_MAX timestamp_ms overflow guard + NaN axes),
  //    LocateMotionTrackerData (100 trackers + NaN), and ViewLocationsEvent (NaN views).
  {
    const uint64_t seq_before = driver.LatestTracking().sequence;
    ps_rpc::ControllerButtonEvent btn;
    btn.set_timestamp_ms(std::numeric_limits<int64_t>::max());
    btn.set_hand_side(ps_rpc::kSideRight);
    btn.set_active(true);
    btn.set_trigger_value(kNaN);
    btn.set_grip_value(kInf);
    btn.set_joystick_x(-kInf);
    btn.set_joystick_y(kNaN);
    auto btn_msg = protocol::MakeEventMessage(btn);
    ASSERT_TRUE(btn_msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*btn_msg));

    ps_rpc::LocateMotionTrackerData loc;
    loc.set_timestamp_ns(300'000'000LL);
    for (uint32_t i = 0U; i < 100U; ++i) {
      auto* t = loc.add_tracker_locations();
      t->set_tracker_id(i + 1U);
      t->set_location_flags(vr::kJointPoseValidMask);
      t->mutable_pose()->mutable_position()->set_x(kNaN);
      t->mutable_pose()->mutable_orientation()->set_w(kInf);
    }
    auto loc_msg = protocol::MakeEventMessage(loc);
    ASSERT_TRUE(loc_msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*loc_msg));

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestTracking().sequence >= seq_before + 2U;
    }));
    const auto snap = driver.LatestTracking();
    EXPECT_GT(snap.timestamp_ns, 0);
    EXPECT_FLOAT_EQ(snap.right_controller.trigger_value, 0.0F);
    EXPECT_FLOAT_EQ(snap.right_controller.grip_value, 0.0F);
    EXPECT_FLOAT_EQ(snap.right_controller.joystick_x, 0.0F);
    EXPECT_FLOAT_EQ(snap.right_controller.joystick_y, 0.0F);
    EXPECT_LE(snap.tracker_count, vr::kMaxSteamVrTrackers);
    for (uint8_t i = 0U; i < snap.tracker_count; ++i) {
      assert_pose_finite(snap.trackers[i].pose);
      EXPECT_EQ(snap.trackers[i].pose.pose_valid, 0U);
    }
  }

  // 5. Huge DevicePoseAdjustmentEvent & MotionTrackerAdjustmentEvent with NaN/Inf via local IPC.
  {
    client::PicoConnectExternalConfig ext_cfg{};
    ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
    ext_cfg.client_config.endpoint_host = pipe_path;
    auto app = client::PICOConnectExternal::Create(ext_cfg);
    ASSERT_TRUE(app->ConnectToServiceSync().ok());

    ps_rpc::pico_connect::DevicePoseAdjustmentEvent padj;
    for (int i = 0; i < 128; ++i) {
      auto* a = padj.add_data_arr();
      a->set_device_type(ps_rpc::kDeviceTypeHead);
      a->set_x(kNaND);
      a->set_y(kInfD);
      a->set_z(-1e9);
      a->set_pitch(kNaND);
      a->set_yaw(1e9);
    }
    ASSERT_TRUE(app->SendProtoEvent(padj).ok());

    ps_rpc::pico_connect::MotionTrackerAdjustmentEvent tadj;
    for (uint32_t i = 0U; i < 200U; ++i) {
      auto* a = tadj.add_data_arr();
      a->set_tracker_id(i + 1U);
      a->set_x(kInfD);
      a->set_roll(kNaND);
    }
    ASSERT_TRUE(app->SendProtoEvent(tadj).ok());

    std::this_thread::sleep_for(60ms);
    // Subsequent valid HMD pose with clamped/sanitized adjustment remains finite and valid.
    const uint64_t seq_before = driver.LatestTracking().sequence;
    ps_rpc::DevicePoseEvent ok_pose;
    ok_pose.set_timestamp_ns(400'000'000LL);
    auto* hp = ok_pose.add_pose_arr();
    hp->set_device_type(ps_rpc::kDeviceTypeHead);
    hp->set_active(true);
    hp->set_location_flags(vr::kJointPoseValidMask);
    hp->mutable_position()->set_x(0.0F);
    hp->mutable_position()->set_y(1.6F);
    hp->mutable_position()->set_z(0.0F);
    hp->mutable_rotation()->set_w(1.0F);
    auto ok_msg = protocol::MakeEventMessage(ok_pose);
    ASSERT_TRUE(ok_msg.has_value());
    EXPECT_TRUE(daemon.InjectHmdVrTrackingEventForTest(*ok_msg));
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestTracking().sequence > seq_before;
    }));
    assert_pose_finite(driver.LatestTracking().hmd);
    EXPECT_EQ(driver.LatestTracking().hmd.pose_valid, 1U);
    app.reset();
  }

  driver.Disconnect();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, SteamVrRpcBoundsInvalidRequestIdAndConcurrentStartStopRace) {
  const std::string pipe_path = UniqueTempPath("openpico_svr_race_pipe", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_svr_race_ipc", ".sock");
  auto cfg = MakeIsolatedDaemonConfig(pipe_path);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.vr_config.enable_vrcft_osc = false;
  cfg.vr_config.vrcft_osc_config.target_host = "127.0.0.1";
  cfg.vr_config.vrcft_osc_config.target_port = 19101U;
  cfg.vr_config.vrcft_osc_config.oscquery_http_port = 0U;

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex ev_mutex;
  std::vector<std::pair<std::string, nlohmann::json>> rx_events;
  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_json_event = [&](std::string_view ev_type, std::string_view json_str) {
    std::lock_guard<std::mutex> lock(ev_mutex);
    rx_events.emplace_back(std::string(ev_type), nlohmann::json::parse(json_str, nullptr, false));
  };
  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  // 1. Negative width/height/fps + oversized control-char request_id -> kInvalidParam + capped id.
  {
    ps_rpc::pico_connect::InitializeSteamVRDriverRequest bad_req;
    bad_req.set_request_id("bad\n\r\t" + std::string(512U, 'X'));
    bad_req.set_width(-1920);
    bad_req.set_height(-1080);
    bad_req.set_frame_rate(-90);
    ASSERT_TRUE(app->SendProtoEvent(bad_req).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(ev_mutex);
      for (const auto& [t, _] : rx_events) {
        if (t == "InitializeSteamVRDriverResponse") return true;
      }
      return false;
    }));
    std::lock_guard<std::mutex> lock(ev_mutex);
    bool checked = false;
    for (const auto& [t, j] : rx_events) {
      if (t == "InitializeSteamVRDriverResponse") {
        EXPECT_EQ(static_cast<uint32_t>(j["result"].value("result_code", 0)),
                  common::errors::service::kInvalidParam.Code());
        const std::string rid = j.value("request_id", "");
        EXPECT_LE(rid.size(), 128U);
        EXPECT_EQ(rid.find('\n'), std::string::npos);
        checked = true;
      }
    }
    EXPECT_TRUE(checked);
  }

  // 2. Rapid repeated Start/Stop/Stop + concurrent StatusJson() + VRCFT config toggles under TSan.
  std::atomic<bool> stop_readers{false};
  std::thread status_reader([&]() {
    while (!stop_readers.load(std::memory_order_acquire)) {
      const auto j = nlohmann::json::parse(daemon.StatusJson(), nullptr, false);
      EXPECT_FALSE(j.is_discarded());
      EXPECT_TRUE(j.contains("vr"));
    }
  });
  for (int i = 0; i < 12; ++i) {
    ps_rpc::pico_connect::StartSteamVRDriverRequest start_req;
    start_req.set_request_id("s_" + std::to_string(i));
    (void)app->SendProtoEvent(start_req);

    ps_rpc::pico_connect::StopSteamVRDriverRequest stop1;
    stop1.set_request_id("t1_" + std::to_string(i));
    (void)app->SendProtoEvent(stop1);

    ps_rpc::pico_connect::StopSteamVRDriverRequest stop2;
    stop2.set_request_id("t2_" + std::to_string(i));
    (void)app->SendProtoEvent(stop2);

    if ((i % 3) == 0) {
      (void)app->SetConnectConfig(R"({"vr":{"vrcftOsc":true,"vrcftOscPort":19102}})");
    } else if ((i % 3) == 1) {
      (void)app->SetConnectConfig(R"({"vr":{"vrcftOsc":false}})");
    }
  }
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(ev_mutex);
    size_t stop_resps = 0U;
    for (const auto& [t, _] : rx_events) {
      if (t == "StopSteamVRDriverResponse") ++stop_resps;
    }
    return stop_resps >= 24U;
  }));
  stop_readers.store(true, std::memory_order_release);
  status_reader.join();

  app.reset();
  daemon.Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

TEST(StreamingServiceDaemonTest, TenBitFrameBoundsValidationInDesktopAndSteamVrIpc) {
  const std::string pipe_path = UniqueTempPath("openpico_10b_pipe", ".sock");
  const std::string frame_sock = UniqueTempPath("openpico_10b_frame", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_10b_svr", ".sock");

  struct EncodedRecord {
    std::mutex mu;
    std::vector<media::video::RawVideoSurface::Storage> storages;
    std::vector<bool> p010_has_uv;
  };
  auto rec = std::make_shared<EncodedRecord>();

  class FormatInspectEncoder final : public media::video::IVideoEncoder {
   public:
    explicit FormatInspectEncoder(std::shared_ptr<EncodedRecord> r) : r_(std::move(r)) {}
    media::video::EncoderBackendType BackendType() const noexcept override {
      return media::video::EncoderBackendType::kMock;
    }
    std::string DeviceName() const override { return "FormatInspectMock"; }
    common::Result Initialize(const media::video::VideoEncoderParams&) override {
      return common::Result::Ok();
    }
    std::expected<media::video::EncodedVideoFrame, common::Result> Encode(
        const media::video::RawVideoSurface& input, bool /*force_idr*/) override {
      {
        std::lock_guard<std::mutex> lock(r_->mu);
        r_->storages.push_back(input.storage);
        r_->p010_has_uv.push_back(input.plane_data[1] != nullptr);
      }
      media::video::EncodedVideoFrame out{};
      out.frame_index = input.frame_index;
      out.is_closed_rap = true;
      out.is_keyframe = true;
      out.nal_flags_verified = true;
      out.bitstream = {std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
                       std::byte{0x65}, std::byte{0x88}};
      return out;
    }
    void RequestKeyframe() override {}
    common::Result UpdateBitrate(uint32_t, uint32_t) override { return common::Result::Ok(); }
    void Shutdown() override {}

   private:
    std::shared_ptr<EncodedRecord> r_;
  };

  class NoopSession final : public base::ITransportSession {
   public:
    base::TransportType Type() const override { return base::TransportType::kTcp; }
    base::NetworkEndpoint LocalEndpoint() const override { return {"127.0.0.1", 10311}; }
    base::NetworkEndpoint RemoteEndpoint() const override { return {"127.0.0.1", 10312}; }
    void SetObserver(std::weak_ptr<base::ITransportSessionObserver>) override {}
    bool Start() override { return true; }
    void Close() override {}
    bool SendData(uint8_t, std::vector<std::byte>,
                  const base::TransportMediaMetadata&) override {
      return true;
    }
  };

  auto cfg = MakeIsolatedDaemonConfig(pipe_path, {}, frame_sock);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.session_config.custom_encoder_factory = [rec](const media::video::VideoEncoderParams&) {
    return std::make_unique<FormatInspectEncoder>(rec);
  };

  StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  auto tq = std::make_shared<base::TaskQueue>("10b-bounds-tq");
  tq->Start();
  auto sess = std::make_shared<NoopSession>();
  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.auto_start_clock_sync = false;
  pcfg.enable_first_packet_guard = false;
  auto conn = std::make_shared<protocol::PeerServiceConnection>(sess, pcfg, tq);

  SessionStartOptions start_opts{};
  start_opts.description = "steamvr";
  start_opts.enable_audio_send = false;
  start_opts.enable_audio_recv = false;
  start_opts.enable_event_stream = false;
  start_opts.enable_udp_probe = false;
  start_opts.displays.push_back(
      VideoDisplayRequest{.display_id = "left_eye", .width = 64U, .height = 64U});
  auto local_param = daemon.SessionRuntime()->StartSession(conn, start_opts);
  ASSERT_TRUE(local_param.has_value());
  common::SessionParam remote_param = *local_param;
  remote_param.video_streams[0].connection_config.channel = 5U;
  ASSERT_TRUE(daemon.SessionRuntime()->ApplyRemoteSessionParam(remote_param).ok());

  vr::SteamVrIpcClient driver(svr_sock);
  ASSERT_TRUE(driver.Connect());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.SteamVrIpc() && daemon.SteamVrIpc()->ConnectedClientCount() == 1U;
  }));

  // 1. SteamVR eye frame: under-strided AB4H & truncated P010 are rejected at the IPC boundary
  //    via single-source ComputeDesktopFrameLayout before reaching the encoder.
  {
    std::vector<uint8_t> small_px(64U * 64U * 4U, 0x55U);
    vr::SteamVrSubmittedFrameDesc bad_ab4h{};
    bad_ab4h.frame_index = 100U;
    bad_ab4h.eye = 0U;
    bad_ab4h.width = 64U;
    bad_ab4h.height = 64U;
    bad_ab4h.stride = 64U * 4U;  // Too small for 8-bpp AB4H!
    bad_ab4h.format = common::kFrameFourccAbgr16161616F;
    EXPECT_FALSE(driver.SubmitCpuEyeFrame(bad_ab4h, small_px));

    std::vector<uint8_t> trunc_p010(64U * 64U * 2U, 0x66U);  // Missing UV plane!
    vr::SteamVrSubmittedFrameDesc bad_p010{};
    bad_p010.frame_index = 101U;
    bad_p010.eye = 0U;
    bad_p010.width = 64U;
    bad_p010.height = 64U;
    bad_p010.stride = 64U * 2U;
    bad_p010.format = common::kFrameFourccP010;
    EXPECT_FALSE(driver.SubmitCpuEyeFrame(bad_p010, trunc_p010));

    std::lock_guard<std::mutex> lock(rec->mu);
    EXPECT_TRUE(rec->storages.empty());
  }

  // 2. Valid AB4H & P010 SteamVR eye frames (even with NaN pose/bounds!) succeed cleanly.
  {
    const float kNaN = std::numeric_limits<float>::quiet_NaN();
    std::vector<uint8_t> ok_ab4h(64U * 64U * 8U, 0x77U);
    vr::SteamVrSubmittedFrameDesc desc{};
    desc.frame_index = 102U;
    desc.eye = 0U;
    desc.width = 64U;
    desc.height = 64U;
    desc.stride = 64U * 8U;
    desc.format = common::kFrameFourccAbgr16161616F;
    desc.pose.pos[0] = kNaN;
    desc.pose.rot[3] = kNaN;
    desc.bounds[0].u_min = kNaN;
    desc.eye_gaze_valid = 1U;
    desc.eye_gaze_x = kNaN;
    ASSERT_TRUE(driver.SubmitCpuEyeFrame(desc, ok_ab4h));
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestFrameAck().frame_index == 102U;
    }));
    EXPECT_EQ(driver.LatestFrameAck().status, 0U);

    std::vector<uint8_t> ok_p010(64U * (64U + 32U) * 2U, 0x88U);
    vr::SteamVrSubmittedFrameDesc desc2{};
    desc2.frame_index = 103U;
    desc2.eye = 0U;
    desc2.width = 64U;
    desc2.height = 64U;
    desc2.stride = 64U * 2U;
    desc2.format = common::kFrameFourccP010;
    ASSERT_TRUE(driver.SubmitCpuEyeFrame(desc2, ok_p010));
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.LatestFrameAck().frame_index == 103U;
    }));
    EXPECT_EQ(driver.LatestFrameAck().status, 0U);
  }

  // 3. DesktopFrameIpc valid AB30 & P010 frames encode cleanly via HandleIncomingDesktopFrame.
  {
    common::DesktopFrameIpcClientConfig dcfg{};
    dcfg.socket_path = frame_sock;
    dcfg.slot_count = 2U;
    common::DesktopFrameIpcClient dcli(dcfg);
    ASSERT_TRUE(dcli.Connect());

    std::vector<uint8_t> ab30(64U * 64U * 4U, 0x3AU);
    std::vector<uint8_t> p010(64U * (64U + 32U) * 2U, 0x4AU);
    ASSERT_TRUE(dcli.SubmitBgraFrame(1ULL, 1000ULL, 200ULL, 64U, 64U, 64U * 4U, ab30,
                                     common::kFrameFourccAbgr2101010));
    ASSERT_TRUE(dcli.SubmitBgraFrame(2ULL, 1016ULL, 201ULL, 64U, 64U, 64U * 2U, p010,
                                     common::kFrameFourccP010));

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(rec->mu);
      return rec->storages.size() == 4U;
    }));
    std::lock_guard<std::mutex> lock(rec->mu);
    EXPECT_EQ(rec->storages[0], media::video::RawVideoSurface::Storage::kCpuRgba16F);
    EXPECT_EQ(rec->storages[1], media::video::RawVideoSurface::Storage::kCpuP010);
    EXPECT_TRUE(rec->p010_has_uv[1]);
    EXPECT_EQ(rec->storages[2], media::video::RawVideoSurface::Storage::kCpuAbgr2101010);
    EXPECT_EQ(rec->storages[3], media::video::RawVideoSurface::Storage::kCpuP010);
    EXPECT_TRUE(rec->p010_has_uv[3]);
  }

  driver.Disconnect();
  daemon.Stop();
  tq->Stop();
  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

}  // namespace
}  // namespace openpico::server
