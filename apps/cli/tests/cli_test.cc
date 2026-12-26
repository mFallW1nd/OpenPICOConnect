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
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/base/unique_handle.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/system_info.h"
#include "openpico/cli/arg_parser.h"
#include "openpico/cli/cli_app.h"
#include "openpico/cli/control_shim_client.h"
#include "openpico/cli/doctor.h"
#include "openpico/cli/ipc_commands.h"
#include "openpico/cli/optimize.h"
#include "openpico/cli/vr_commands.h"
#include "openpico/common/error_codes.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/vrcft_osc_server.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

#if defined(__SANITIZE_THREAD__)
extern "C" const char* __tsan_default_suppressions() {
  // Uninstrumented system libraries (Mesa VA-API shader threads and GLib/GIO's internal
  // 'gdbus' worker thread spawned by XDG portal D-Bus probes) synchronize via internal
  // futexes/atomics invisible to TSan.
  return "called_from_lib:radeonsi_drv_video.so\n"
         "called_from_lib:libglib-2.0.so\n"
         "called_from_lib:libgobject-2.0.so\n"
         "called_from_lib:libgio-2.0.so\n";
}
#endif

namespace openpico::cli {
namespace {

class MockLocalDaemonServer final
    : public base::ITransportServerObserver,
      public std::enable_shared_from_this<MockLocalDaemonServer> {
 public:
  struct RecordedEvent {
    std::string event_type;
    std::string contents;
  };

  explicit MockLocalDaemonServer(std::string socket_path)
      : socket_path_(std::move(socket_path)),
        task_queue_(std::make_shared<base::TaskQueue>("cli-mock", 2U)) {}

  ~MockLocalDaemonServer() override { Stop(); }

  bool Start() {
    task_queue_->Start();
    base::TransportServerConfig cfg{};
    cfg.type = base::TransportType::kLocalStream;
    cfg.local_addr.host = socket_path_;
    cfg.session_framing.enable_packet = true;
    cfg.session_framing.enable_channel = true;
    server_ = std::make_shared<base::TransportServerLocalStream>(cfg, task_queue_);
    return server_->Start(weak_from_this());
  }

  void Stop() {
    if (server_ != nullptr) {
      server_->Stop();
      server_.reset();
    }
    std::vector<std::shared_ptr<protocol::RpcEndpoint>> rpcs;
    std::vector<std::shared_ptr<base::ITransportSession>> sessions;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      rpcs.swap(rpcs_);
      sessions.swap(sessions_);
    }
    for (auto& rpc : rpcs) {
      rpc->DetachFromSession();
      rpc->Stop();
    }
    for (auto& s : sessions) {
      s->Close();
    }
    if (task_queue_ != nullptr) {
      task_queue_->Stop();
    }
    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
  }

  void SetRejectWithClientExisted(bool reject) noexcept {
    reject_client_existed_.store(reject, std::memory_order_release);
  }

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto rpc = std::make_shared<protocol::RpcEndpoint>(task_queue_, session,
                                                       base::kChannelControlRpc);
    std::weak_ptr<MockLocalDaemonServer> weak_self = weak_from_this();
    std::weak_ptr<protocol::RpcEndpoint> weak_rpc = rpc;

    rpc->RegisterRequestHandler(
        protocol::streaming_client_cmd::kConnectToService,
        [weak_self, weak_rpc](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                              protocol::RpcReplyFn reply) {
          ps_rpc::ConnectToServiceReq req;
          (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));

          bool reject_busy = false;
          if (auto locked = weak_self.lock()) {
            reject_busy = locked->reject_client_existed_.load(std::memory_order_acquire);
          }

          ps_rpc::ConnectToServiceResp resp;
          if (reject_busy) {
            resp.mutable_result()->set_result_code(
                static_cast<int32_t>(common::errors::service::kClientExisted.Packed()));
            resp.mutable_result()->set_description("Client Existed");
          } else {
            resp.mutable_result()->set_result_code(0);
            resp.mutable_result()->set_description("Success");
            resp.set_service_id("xre_mock0001");
            resp.set_service_version("2.5.6.7");
          }

          std::string serialized;
          resp.SerializeToString(&serialized);
          std::vector<std::byte> out(serialized.size());
          std::memcpy(out.data(), serialized.data(), serialized.size());
          reply(0, std::move(out));

          // Push ManualDetectInfoEvent after connect (matching upstream ps_server).
          if (!reject_busy) {
            if (auto locked_rpc = weak_rpc.lock()) {
              ps_rpc::pico_connect::ManualDetectInfoEvent manual;
              manual.set_host("127.0.0.1");
              manual.set_port(49152U);
              if (const auto ev = protocol::MakeEventMessage(manual); ev.has_value()) {
                (void)locked_rpc->SendNotify(
                    protocol::streaming_client_cmd::kProcessNotifyEvent, *ev);
              }
            }
          }
        });

    rpc->RegisterRequestHandler(
        protocol::streaming_client_cmd::kDisconnectFromService,
        [](uint32_t /*cmd_id*/, std::span<const std::byte> /*body*/,
           protocol::RpcReplyFn reply) {
          ps_rpc::DisconnectFromServiceResp resp;
          resp.mutable_result()->set_result_code(0);
          resp.mutable_result()->set_description("Success");
          std::string serialized;
          resp.SerializeToString(&serialized);
          std::vector<std::byte> out(serialized.size());
          std::memcpy(out.data(), serialized.data(), serialized.size());
          reply(0, std::move(out));
        });

    rpc->RegisterNotifyHandler(
        protocol::streaming_client_cmd::kProcessNotifyEvent,
        [weak_self](uint16_t /*cmd_id*/, std::span<const std::byte> body) {
          ps_rpc::EventMessage ev;
          if (!ev.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
            return;
          }
          if (auto locked = weak_self.lock()) {
            std::lock_guard<std::mutex> lock(locked->mutex_);
            locked->events_.push_back(RecordedEvent{
                .event_type = ev.event_type(),
                .contents = ev.contents(),
            });
          }
        });

    rpc->AttachToSession();
    rpc->Start();
    (void)session->Start();

    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.push_back(std::move(session));
    rpcs_.push_back(std::move(rpc));
  }

  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  [[nodiscard]] std::vector<RecordedEvent> RecordedEvents() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_;
  }

  void ClearEvents() {
    std::lock_guard<std::mutex> lock(mutex_);
    events_.clear();
  }

 private:
  std::string socket_path_;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::TransportServerLocalStream> server_;
  std::atomic<bool> reject_client_existed_{false};
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<base::ITransportSession>> sessions_;
  std::vector<std::shared_ptr<protocol::RpcEndpoint>> rpcs_;
  std::vector<RecordedEvent> events_;
};

class MockControlShimSocket final {
 public:
  MockControlShimSocket(std::string path, std::string reply_json)
      : path_(std::move(path)), reply_line_(std::move(reply_json) + "\n") {}

  ~MockControlShimSocket() { Stop(); }

  bool Start() {
    ::unlink(path_.c_str());
    listen_fd_.Reset(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!listen_fd_.Valid()) {
      return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path_.size() >= sizeof(addr.sun_path)) {
      return false;
    }
    std::memcpy(addr.sun_path, path_.data(), path_.size());
    if (::bind(listen_fd_.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_.Get(), 8) != 0) {
      listen_fd_.Reset();
      return false;
    }
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { ServeLoop(); });
    return true;
  }

  void Stop() {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
      worker_.join();
    }
    listen_fd_.Reset();
    ::unlink(path_.c_str());
  }

 private:
  void ServeLoop() {
    while (running_.load(std::memory_order_acquire)) {
      pollfd pfd{};
      pfd.fd = listen_fd_.Get();
      pfd.events = POLLIN;
      const int rc = ::poll(&pfd, 1, 20);
      if (rc <= 0 || (pfd.revents & POLLIN) == 0) {
        continue;
      }
      base::UniqueFd cli(::accept4(listen_fd_.Get(), nullptr, nullptr, SOCK_CLOEXEC));
      if (!cli.Valid()) {
        continue;
      }
      char req_buf[128] = {};
      const ssize_t n = ::recv(cli.Get(), req_buf, sizeof(req_buf) - 1U, 0);
      if (n > 0 && std::string_view(req_buf, static_cast<size_t>(n)).starts_with("status")) {
        (void)::send(cli.Get(), reply_line_.data(), reply_line_.size(), MSG_NOSIGNAL);
      }
    }
  }

  std::string path_;
  std::string reply_line_;
  base::UniqueFd listen_fd_;
  std::atomic<bool> running_{false};
  std::thread worker_;
};

std::string UniqueTempSocketPath(std::string_view tag) {
  static std::atomic<uint32_t> counter{0U};
  const uint32_t seq = counter.fetch_add(1U, std::memory_order_relaxed);
  return "/tmp/openpico_cli_test_" + std::to_string(::getpid()) + "_" + std::string(tag) + "_" +
         std::to_string(seq) + ".sock";
}

TEST(ArgParserTest, ParsesAllValidSubcommandsAndFlags) {
  {
    const std::vector<std::string_view> args{"version", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kVersion);
    EXPECT_TRUE(res->json);
  }
  {
    const std::vector<std::string_view> args{"--version"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kVersion);
  }
  {
    const std::vector<std::string_view> args{"doctor", "--json", "--skip-hw-probe", "--deep"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kDoctor);
    EXPECT_TRUE(res->json);
    EXPECT_TRUE(res->skip_hw_probe);
    EXPECT_TRUE(res->deep);
  }
  {
    const std::vector<std::string_view> args{"status", "--tcp", "127.0.0.1:54000",
                                             "--require-online", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kStatus);
    EXPECT_EQ(res->tcp_host, "127.0.0.1");
    EXPECT_EQ(res->tcp_port, 54000U);
    EXPECT_TRUE(res->require_online);
  }
  {
    const std::vector<std::string_view> args{"connect", "--ip", "192.168.1.50", "--port",
                                             "51234", "--token", "abc123"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kConnect);
    EXPECT_EQ(res->ip, "192.168.1.50");
    EXPECT_EQ(res->port, 51234U);
    EXPECT_EQ(res->token, "abc123");
  }
  {
    const std::vector<std::string_view> args{"pair", "reject", "--request-id", "req-7",
                                             "--connection", "usb"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kPair);
    EXPECT_EQ(res->pair_action, PairAction::kReject);
    EXPECT_EQ(res->request_id, "req-7");
    EXPECT_EQ(res->connection_type, "usb");
  }
  {
    const std::vector<std::string_view> args{"stream", "start", "--display", "0", "--codec",
                                             "avc", "--bitrate", "800", "--fps", "90"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kStream);
    EXPECT_EQ(res->stream_action, StreamAction::kStart);
    EXPECT_EQ(res->codec, "avc");
    EXPECT_EQ(res->bitrate_mbps, 800);
    EXPECT_EQ(res->fps, 90);
  }
  {
    const std::vector<std::string_view> args{"audio", "--output", "both", "--mic", "on",
                                             "--mic-volume", "80"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kAudio);
    EXPECT_EQ(res->audio_output, "both");
    EXPECT_EQ(res->audio_mic, true);
    EXPECT_EQ(res->audio_mic_volume, 80);
  }
  {
    const std::vector<std::string_view> args{"send-event", "--type",
                                             "UnConnectJsonCommandEvent", "--payload",
                                             "Control+Command+K"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kSendEvent);
  }
  {
    const std::vector<std::string_view> args{"optimize", "--dry-run", "--json", "--usb", "--hmd",
                                             "PICO 4 Ultra", "--config", "/tmp/test_settings.json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kOptimize);
    EXPECT_TRUE(res->optimize_dry_run);
    EXPECT_TRUE(res->json);
    EXPECT_TRUE(res->optimize_usb);
    EXPECT_EQ(res->optimize_hmd_model, "PICO 4 Ultra");
    EXPECT_EQ(res->optimize_config_path, "/tmp/test_settings.json");
  }
  {
    const std::vector<std::string_view> args{"steamvr", "install", "--steamvr-dir",
                                             "/opt/SteamVR", "--driver-dir", "/opt/drv", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kSteamVr);
    EXPECT_EQ(res->steamvr_action, SteamVrAction::kInstall);
    EXPECT_EQ(res->steamvr_dir, "/opt/SteamVR");
    EXPECT_EQ(res->steamvr_driver_dir, "/opt/drv");
    EXPECT_TRUE(res->json);
  }
  {
    const std::vector<std::string_view> args{"vrcft", "test", "--host", "localhost", "--port",
                                             "9100", "--query-port", "9101", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kVrcft);
    EXPECT_EQ(res->vrcft_action, VrcftAction::kTest);
    EXPECT_EQ(res->vrcft_host, "127.0.0.1");
    EXPECT_EQ(res->vrcft_port, 9100U);
    EXPECT_EQ(res->vrcft_query_port, 9101U);
    EXPECT_TRUE(res->json);
  }
  {
    const std::vector<std::string_view> args{"dpvr", "probe", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kDpVr);
    EXPECT_EQ(res->dpvr_action, DpVrAction::kProbe);
    EXPECT_TRUE(res->json);
  }
  {
    const std::vector<std::string_view> args{"pch", "status", "--json"};
    const auto res = ParseCliArgs(args);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->command, CommandKind::kPch);
    EXPECT_EQ(res->pch_action, PchAction::kStatus);
    EXPECT_TRUE(res->json);
  }
}

TEST(ArgParserTest, RejectsInvalidFlagsAndValuesWithExitCode2) {
  const std::vector<std::vector<std::string_view>> invalid_cases = {
      {"unknown-cmd"},
      {"--bogus-flag"},
      {"version", "--unknown"},
      {"connect"},
      {"connect", "--ip", "not_an_ip"},
      {"connect", "--ip", "192.168.1.1", "--port", "99999"},
      {"pair"},
      {"pair", "maybe", "--request-id", "1"},
      {"pair", "confirm"},
      {"stream"},
      {"stream", "pause"},
      {"stream", "start", "--codec", "vp9"},
      {"stream", "start", "--codec", "hevc", "--bitrate", "750"},
      {"stream", "start", "--fps", "500"},
      {"audio"},
      {"audio", "--output", "speaker"},
      {"audio", "--mic", "maybe"},
      {"audio", "--mic-volume", "101"},
      {"send-event", "--type", "DynamicCommandEvent"},
      {"send-event", "--type", "DynamicCommandEvent", "--payload", "{not-json"},
      {"logs"},
      {"logs", "export"},
      {"status", "--tcp", "127.0.0.1:abc"},
      {"optimize", "--bogus"},
      {"optimize", "--hmd"},
      {"optimize", "--config"},
      {"optimize", "--hmd", ""},
      {"optimize", "--config", ""},
      {"steamvr"},
      {"steamvr", "reinstall"},
      {"steamvr", "status", "--bogus"},
      {"steamvr", "install", "--steamvr-dir"},
      {"steamvr", "install", "--steamvr-dir", ""},
      {"steamvr", "install", "--driver-dir", ""},
      {"vrcft"},
      {"vrcft", "ping"},
      {"vrcft", "test", "--host", "not-a-valid-host!!"},
      {"vrcft", "test", "--port", "70000"},
      {"vrcft", "status", "--query-port", "0"},
      {"dpvr"},
      {"dpvr", "lease"},
      {"dpvr", "probe", "--unknown"},
      {"pch"},
      {"pch", "enable"},
      {"pch", "status", "--unknown"},
  };

  for (const auto& args : invalid_cases) {
    std::ostringstream out;
    std::ostringstream err;
    const int rc = RunCli(args, CliIo{&out, &err});
    EXPECT_EQ(rc, kExitUsage) << "Expected exit code 2 for arg[0]=" << args[0];
    EXPECT_FALSE(err.str().empty());
  }
}

TEST(ConfigBuilderTest, BuildsExactWireAudioAndStreamJson) {
  CliOptions audio_opts{};
  audio_opts.audio_output = "both";
  audio_opts.audio_mic = true;
  audio_opts.audio_mic_volume = 75;
  audio_opts.audio_change_default_mic = false;
  const nlohmann::json audio_json = BuildAudioConfigJson(audio_opts);
  ASSERT_TRUE(audio_json.contains("audio"));
  EXPECT_EQ(audio_json["audio"]["output"], "both");
  EXPECT_EQ(audio_json["audio"]["mic"], true);
  EXPECT_EQ(audio_json["audio"]["micVolume"].get<int32_t>(), 75);
  EXPECT_EQ(audio_json["audio"]["changeDefaultMic"], false);

  CliOptions stream_opts{};
  stream_opts.codec = "hevc10";
  stream_opts.bitrate_mbps = 150;
  const nlohmann::json stream_json = BuildStreamConfigJson(stream_opts);
  EXPECT_EQ(stream_json["game"]["codec"], "hevc");
  EXPECT_EQ(stream_json["game"]["bitDepth"], 10);
  EXPECT_EQ(stream_json["game"]["bitrateMbps"], 150);
}

TEST(VersionAndHelpTest, EmitsValidJsonAndUsageText) {
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"version", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_EQ(doc["name"], "openpico-cli");
    EXPECT_EQ(doc["protocol_target"], std::string(kProtocolTarget));
    EXPECT_TRUE(doc["features"].is_object());
  }
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"--help"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk);
    EXPECT_NE(out.str().find("doctor"), std::string::npos);
    EXPECT_NE(out.str().find("optimize"), std::string::npos);
    EXPECT_NE(out.str().find("steamvr"), std::string::npos);
    EXPECT_NE(out.str().find("vrcft"), std::string::npos);
    EXPECT_NE(out.str().find("dpvr"), std::string::npos);
    EXPECT_NE(out.str().find("pch"), std::string::npos);
    EXPECT_NE(out.str().find("send-event"), std::string::npos);
  }
  for (const std::string_view topic : {"steamvr", "vrcft", "dpvr", "pch"}) {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"help", topic};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk);
    EXPECT_NE(out.str().find(topic), std::string::npos);

    std::ostringstream out2;
    std::ostringstream err2;
    const std::vector<std::string_view> args2{topic, "--help"};
    EXPECT_EQ(RunCli(args2, CliIo{&out2, &err2}), kExitOk);
    EXPECT_EQ(out.str(), out2.str());
  }
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"help", "optimize"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk);
    EXPECT_NE(out.str().find("--dry-run"), std::string::npos);
    EXPECT_NE(out.str().find("--hmd"), std::string::npos);
  }
}

TEST(DoctorLiveTest, ProducesValidJsonAndDetectsLiveHostHardware) {
  std::ostringstream out;
  std::ostringstream err;
  const std::string fake_pipe = UniqueTempSocketPath("doctor_offline");
  const std::vector<std::string_view> args{"doctor", "--json", "--pipe", fake_pipe,
                                           "--timeout-ms", "100"};

  CliRuntimeConfig runtime{};
  const std::filesystem::path repo_udev =
      std::filesystem::path(OPENPICO_TEST_SOURCE_DIR) / "packaging/udev/99-pico-vr.rules";
  if (std::filesystem::is_regular_file(repo_udev)) {
    runtime.udev_rules_override = repo_udev.string();
  }

  const int rc = RunCli(args, CliIo{&out, &err}, runtime);
  EXPECT_EQ(rc, kExitOk);

  const auto doc = nlohmann::json::parse(out.str());
  EXPECT_EQ(doc["protocol_target"], std::string(kProtocolTarget));
  EXPECT_FALSE(doc["system"]["os_name"].get<std::string>().empty());
  EXPECT_FALSE(doc["system"]["kernel_release"].get<std::string>().empty());
  ASSERT_TRUE(doc["gpu"]["devices"].is_array());
  if (!capture::SystemInfo::GetGpus().empty()) {
    EXPECT_FALSE(doc["gpu"]["devices"].empty());
  }
  ASSERT_TRUE(doc["encoders"].is_array());
  EXPECT_FALSE(doc["encoders"].empty());
  for (const auto& enc : doc["encoders"]) {
    EXPECT_TRUE(enc.contains("implemented"));
    EXPECT_TRUE(enc.contains("status"));
    if (enc["backend"] == "VulkanVideo") {
      EXPECT_FALSE(enc["implemented"].get<bool>());
      EXPECT_EQ(enc["status"], "scaffold (not enabled)");
    }
  }
  EXPECT_TRUE(doc["vpn_route"].is_object());
  EXPECT_TRUE(doc["frame_ipc"].is_object());
  ASSERT_TRUE(doc["clipboard"].is_object());
  EXPECT_TRUE(doc["clipboard"]["ready"].is_boolean());
  EXPECT_TRUE(doc["clipboard"]["backend"].is_string());
  EXPECT_TRUE(doc["clipboard"]["missing_tools"].is_array());
  bool has_clipboard_check = false;
  bool has_distro_check = false;
  bool has_firewall_check = false;
  for (const auto& chk : doc["checks"]) {
    if (chk["id"] == "clipboard") {
      has_clipboard_check = true;
    } else if (chk["id"] == "linux_distro") {
      has_distro_check = true;
    } else if (chk["id"] == "firewall") {
      has_firewall_check = true;
    }
  }
  EXPECT_TRUE(has_clipboard_check);
  EXPECT_TRUE(has_distro_check);
  EXPECT_TRUE(has_firewall_check);
  EXPECT_TRUE(doc["system"]["distro_family"].is_string());
  EXPECT_TRUE(doc["firewall"].is_object());
  EXPECT_TRUE(doc["devices"]["uinput_status"].is_string());
  EXPECT_TRUE(doc["audio"]["pipewire_compiled"].is_boolean());
  EXPECT_TRUE(doc["usb"]["libusb_loaded"].is_boolean());
  if (!runtime.udev_rules_override.empty()) {
    EXPECT_TRUE(doc["usb"]["udev_rules_installed"].get<bool>());
    EXPECT_EQ(doc["usb"]["udev_rules_matched"].get<uint32_t>(), 30U);
  }
  EXPECT_FALSE(doc["daemon"]["online"].get<bool>());
  EXPECT_TRUE(doc["checks"].is_array());
  EXPECT_GT(doc["checks"].size(), 5U);

  // Verify udev rule matcher ignores comments and cross-line VID/PID coincidences.
  const auto fake_udev =
      std::filesystem::temp_directory_path() /
      ("openpico_fake_udev_" + std::to_string(::getpid()) + ".rules");
  {
    std::ofstream f(fake_udev);
    f << "# SUBSYSTEM==\"usb\", ATTR{idVendor}==\"2d40\", ATTR{idProduct}==\"00c0\"\n"
      << "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"2d40\"\n"
      << "SUBSYSTEM==\"usb\", ATTR{idProduct}==\"00c1\"\n"
      << "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"2d40\", ATTR{idProduct}==\"00c2\"\n";
  }
  std::ostringstream out2;
  std::ostringstream err2;
  CliRuntimeConfig rt2{};
  rt2.udev_rules_override = fake_udev.string();
  const std::vector<std::string_view> args2{"doctor", "--json", "--skip-hw-probe", "--pipe",
                                            fake_pipe, "--timeout-ms", "100"};
  EXPECT_EQ(RunCli(args2, CliIo{&out2, &err2}, rt2), kExitOk);
  const auto doc2 = nlohmann::json::parse(out2.str());
  EXPECT_EQ(doc2["usb"]["udev_rules_matched"].get<uint32_t>(), 1U);
  std::error_code rm_ec;
  std::filesystem::remove(fake_udev, rm_ec);
}

TEST(LoopbackIpcTest, StatusAudioConnectPairStreamAndSendEventRoundTrip) {
  const std::string sock_path = UniqueTempSocketPath("ipc");
  auto server = std::make_shared<MockLocalDaemonServer>(sock_path);
  ASSERT_TRUE(server->Start());

  // 1. status --json (ONLINE)
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"status", "--pipe", sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["online"].get<bool>());
    EXPECT_EQ(doc["service_id"], "xre_mock0001");
    EXPECT_EQ(doc["service_version"], "2.5.6.7");
    EXPECT_EQ(doc["manual_detect_port"].get<uint32_t>(), 49152U);
    EXPECT_FALSE(doc["client_id"].get<std::string>().empty());
  }

  // 2. status --require-online against nonexistent socket -> exit code 1
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string missing_sock = UniqueTempSocketPath("missing");
    const std::vector<std::string_view> args{"status", "--pipe", missing_sock,
                                             "--timeout-ms", "100", "--require-online", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["online"].get<bool>());
  }

  // 3. audio --output both --mic off --mic-volume 80
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"audio", "--output", "both", "--mic", "off",
                                             "--mic-volume", "80", "--pipe", sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event_type, "ChangeConfigEvent");
    ps_rpc::pico_connect::ChangeConfigEvent ev;
    ASSERT_TRUE(ev.ParseFromString(events[0].contents));
    const auto cfg = nlohmann::json::parse(ev.contents());
    EXPECT_EQ(cfg["audio"]["output"], "both");
    EXPECT_EQ(cfg["audio"]["mic"], false);
    EXPECT_EQ(cfg["audio"]["micVolume"].get<int32_t>(), 80);
  }

  // 4. send-event --type DynamicCommandEvent --payload '{"command":"ping"}'
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"send-event", "--type", "DynamicCommandEvent",
                                             "--payload", R"({"command":"ping"})", "--pipe",
                                             sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event_type, "DynamicCommandEvent");
    ps_rpc::pico_connect::DynamicCommandEvent ev;
    ASSERT_TRUE(ev.ParseFromString(events[0].contents));
    EXPECT_EQ(ev.command(), "ping");
  }

  // 5. connect --ip 192.168.1.50 --port 51234 --token mytok
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"connect", "--ip", "192.168.1.50", "--port",
                                             "51234", "--token", "mytok", "--pipe", sock_path,
                                             "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].event_type, "ChangeConfigEvent");
    EXPECT_EQ(events[1].event_type, "ConnectToExternalDeviceRequest");
    ps_rpc::pico_connect::ChangeConfigEvent cfg_ev;
    ASSERT_TRUE(cfg_ev.ParseFromString(events[0].contents));
    const auto cfg = nlohmann::json::parse(cfg_ev.contents());
    EXPECT_EQ(cfg["connect"]["verification"], true);
    EXPECT_EQ(cfg["connect"]["token"], "mytok");

    ps_rpc::pico_connect::ConnectToExternalDeviceRequest req;
    ASSERT_TRUE(req.ParseFromString(events[1].contents));
    EXPECT_EQ(req.peer_address(), "192.168.1.50:51234");
  }

  // 6. pair confirm --request-id req-42
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"pair", "confirm", "--request-id", "req-42",
                                             "--pipe", sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event_type, "ConnectToExternalDeviceResponse");
    ps_rpc::pico_connect::ConnectToExternalDeviceResponse resp;
    ASSERT_TRUE(resp.ParseFromString(events[0].contents));
    EXPECT_EQ(resp.state_type(), ps_rpc::pico_connect::kPICOConnectStateConnected);
  }

  // 7. stream start & stream stop
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"stream", "start", "--display", "disp0", "--codec",
                                             "hevc10", "--bitrate", "120", "--fps", "90",
                                             "--pipe", sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].event_type, "ChangeConfigEvent");
    EXPECT_EQ(events[1].event_type, "StartDisplayStreamingRequest");
    ps_rpc::pico_connect::StartDisplayStreamingRequest req;
    ASSERT_TRUE(req.ParseFromString(events[1].contents));
    ASSERT_EQ(req.streaming_params_size(), 1);
    EXPECT_EQ(req.streaming_params(0).display_id(), "disp0");
    EXPECT_EQ(req.streaming_params(0).frame_rate(), 90);
    EXPECT_EQ(req.streaming_params(0).bitrate_kbps(), 120000);
  }
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"stream", "stop", "--display", "disp0", "--pipe",
                                             sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event_type, "StopDisplayStreamingRequest");
  }

  // 8. disconnect --device-id hmd_99
  server->ClearEvents();
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"disconnect", "--device-id", "hmd_99", "--pipe",
                                             sock_path, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto events = server->RecordedEvents();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event_type, "DisconnectFromPeerDeviceRequest");
    ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest req;
    ASSERT_TRUE(req.ParseFromString(events[0].contents));
    EXPECT_EQ(req.hmd_device_info().device_id(), "hmd_99");
  }

  server->Stop();
}

TEST(LogsExportTest, ExportsRedactedDirectoryAndTarGzArchive) {
  const auto base_tmp =
      std::filesystem::temp_directory_path() /
      ("openpico_cli_logs_test_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(base_tmp, ec);

  const auto src_dir = base_tmp / "src";
  const auto out_dir = base_tmp / "out_dir";
  const auto out_tgz = base_tmp / "bundle-12:34:56.tar.gz";
  const auto external_secret = base_tmp / "external_secret.txt";
  ASSERT_TRUE(std::filesystem::create_directories(src_dir, ec));

  const auto mock_journalctl = base_tmp / "mock_journalctl.sh";
  {
    std::ofstream f(mock_journalctl);
    f << "#!/bin/sh\n"
      << "echo \"journal capture args: $*\"\n";
  }
  std::filesystem::permissions(
      mock_journalctl,
      std::filesystem::perms::owner_all,
      std::filesystem::perm_options::replace, ec);
  ASSERT_FALSE(ec);

  CliRuntimeConfig rt{};
  rt.journalctl_override = mock_journalctl.string();

  {
    std::ofstream f(src_dir / "openpico-server.log");
    f << "sample daemon log line\n";
  }
  {
    std::ofstream f(src_dir / "settings.json");
    f << R"({"connect":{"verification":true,"token":"super_secret_value"},)"
      << R"("auth":{"secret":"s1","access_token":"t2"}})" << "\n";
  }
  {
    std::ofstream f(external_secret);
    f << "do_not_exfiltrate\n";
  }
  std::filesystem::create_symlink(external_secret, src_dir / "escape_link.txt", ec);
  ASSERT_FALSE(ec);

  // Export to directory (verifies redaction, symlink skip, and systemd user journal capture)
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string src_str = src_dir.string();
    const std::string dst_str = out_dir.string();
    const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str, "--out",
                                             dst_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_FALSE(doc["archive"].get<bool>());
    EXPECT_EQ(doc["exported_files"].get<uint32_t>(), 5U);

    // Verify symlinks are never followed/exfiltrated.
    EXPECT_FALSE(std::filesystem::exists(out_dir / "logs" / "escape_link.txt"));

    // Verify token & secret redaction in exported JSON!
    std::ifstream exported_cfg(out_dir / "logs" / "settings.json");
    ASSERT_TRUE(exported_cfg.is_open());
    const auto cfg_doc = nlohmann::json::parse(exported_cfg);
    EXPECT_EQ(cfg_doc["connect"]["token"], "<REDACTED>");
    EXPECT_EQ(cfg_doc["auth"]["secret"], "<REDACTED>");
    EXPECT_EQ(cfg_doc["auth"]["access_token"], "<REDACTED>");
    EXPECT_TRUE(std::filesystem::is_regular_file(out_dir / "manifest.json"));

    // Verify systemd user journals for both units were captured.
    std::ifstream srv_j(out_dir / "logs" / "openpico-server.journal.log");
    ASSERT_TRUE(srv_j.is_open());
    std::string srv_line;
    std::getline(srv_j, srv_line);
    EXPECT_NE(srv_line.find("openpico-server.service"), std::string::npos);

    std::ifstream gui_j(out_dir / "logs" / "openpico-connect-gui.journal.log");
    ASSERT_TRUE(gui_j.is_open());
    std::string gui_line;
    std::getline(gui_j, gui_line);
    EXPECT_NE(gui_line.find("openpico-connect-gui.service"), std::string::npos);
  }

  // Export to .tar.gz with colons in filename (verifies tar --force-local + clean stderr)
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string src_str = src_dir.string();
    const std::string tgz_str = out_tgz.string();
    const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str, "--out",
                                             tgz_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_TRUE(doc["archive"].get<bool>());
    EXPECT_TRUE(std::filesystem::is_regular_file(out_tgz));
    EXPECT_GT(std::filesystem::file_size(out_tgz, ec), 0U);
  }

  std::filesystem::remove_all(base_tmp, ec);
}

TEST(ControlShimAndBusyPrimaryTest, StatusAndDoctorReportOnlineWhileGuiAttached) {
  const std::string shim_path = UniqueTempSocketPath("shim");
  const std::string frame_path = UniqueTempSocketPath("frames");
  const std::string busy_pipe = UniqueTempSocketPath("busy_pipe");

  // Bind a mock AF_UNIX SOCK_SEQPACKET frames.sock so frame_ipc check sees a real socket.
  ::unlink(frame_path.c_str());
  base::UniqueFd frame_fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  ASSERT_TRUE(frame_fd.Valid());
  sockaddr_un frame_addr{};
  frame_addr.sun_family = AF_UNIX;
  ASSERT_LT(frame_path.size(), sizeof(frame_addr.sun_path));
  std::memcpy(frame_addr.sun_path, frame_path.data(), frame_path.size());
  ASSERT_EQ(::bind(frame_fd.Get(), reinterpret_cast<const sockaddr*>(&frame_addr),
                   sizeof(frame_addr)),
            0);
  ASSERT_EQ(::listen(frame_fd.Get(), 4), 0);

  const nlohmann::json shim_payload = {
      {"running", true},
      {"service_id", "xre_shim01"},
      {"service_version", "2.5.6.7"},
      {"pipe_path", busy_pipe},
      {"frame_socket_path", frame_path},
      {"manual_detect_port", 41234U},
      {"major_service_port", 42201U},
      {"local_clients", 1U},
      {"connected_peers", 1U},
      {"session_active", true},
      {"primary_client_attached", true},
      {"peers", nlohmann::json::array({{{"service_id", "hmd_q4W63LI9"}, {"type", "tcp"}}})},
  };
  MockControlShimSocket shim(shim_path, shim_payload.dump());
  ASSERT_TRUE(shim.Start());

  auto busy_server = std::make_shared<MockLocalDaemonServer>(busy_pipe);
  busy_server->SetRejectWithClientExisted(true);
  ASSERT_TRUE(busy_server->Start());

  CliRuntimeConfig rt{};
  rt.control_shim_override = shim_path;
  rt.frame_socket_override = frame_path;

  // 1. status --json via read-only ControlShim reports ONLINE + primary_client_busy + peers.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"status", "--require-online", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["online"].get<bool>());
    EXPECT_EQ(doc["transport"], "ControlShim");
    EXPECT_TRUE(doc["primary_client_busy"].get<bool>());
    EXPECT_EQ(doc["service_id"], "xre_shim01");
    EXPECT_EQ(doc["connected_peers"].get<uint32_t>(), 1U);
    ASSERT_EQ(doc["peers"].size(), 1U);
    EXPECT_EQ(doc["peers"][0]["service_id"], "hmd_q4W63LI9");
  }

  // 2. doctor --skip-hw-probe --json reports daemon=ok and frame_ipc=ok while GUI attached.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"doctor", "--skip-hw-probe", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["daemon"]["online"].get<bool>());
    EXPECT_TRUE(doc["daemon"]["primary_client_busy"].get<bool>());
    EXPECT_EQ(doc["daemon"]["service_id"], "xre_shim01");
    EXPECT_TRUE(doc["frame_ipc"]["ready"].get<bool>());
    bool found_daemon_ok = false;
    bool found_frame_ok = false;
    for (const auto& chk : doc["checks"]) {
      if (chk["id"] == "daemon" && chk["status"] == "ok") found_daemon_ok = true;
      if (chk["id"] == "frame_ipc" && chk["status"] == "ok") found_frame_ok = true;
    }
    EXPECT_TRUE(found_daemon_ok);
    EXPECT_TRUE(found_frame_ok);
  }

  // 3. Fallback without ControlShim: kClientExisted on --pipe still reports ONLINE + busy!
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"status", "--pipe", busy_pipe, "--require-online",
                                             "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["online"].get<bool>());
    EXPECT_TRUE(doc["primary_client_busy"].get<bool>());
    EXPECT_EQ(doc["error_code"].get<uint32_t>(),
              common::errors::service::kClientExisted.Packed());
  }

  // 4. Mutating command against busy primary slot returns actionable GUI error.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"audio", "--mic", "off", "--pipe", busy_pipe};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitError);
    EXPECT_NE(err.str().find("openpico-connect GUI"), std::string::npos);
  }

  busy_server->Stop();
  shim.Stop();
  frame_fd.Reset();
  ::unlink(frame_path.c_str());
}

TEST(DoctorDeepEncodeLiveTest, LiveHwEncodeForcedIdrAndFfmpegDecode) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  GTEST_SKIP() << "Live GPU driver encode skipped under ASan/TSan";
#else
  std::ostringstream out;
  std::ostringstream err;
  const std::string fake_pipe = UniqueTempSocketPath("deep_offline");
  const std::vector<std::string_view> args{"doctor", "--deep", "--json", "--pipe", fake_pipe,
                                           "--timeout-ms", "100"};
  const int rc = RunCli(args, CliIo{&out, &err});
  const auto doc = nlohmann::json::parse(out.str());
  EXPECT_TRUE(doc["deep_encode"]["ran"].get<bool>());
  bool has_hw_encoder = false;
  for (const auto& enc : doc["encoders"]) {
    const std::string backend = enc.value("backend", "");
    const bool is_software = (backend == "software" || backend == "Software" ||
                              backend == "stub" || backend == "Stub");
    if (enc.value("implemented", false) && !is_software) {
      has_hw_encoder = true;
      break;
    }
  }
  if (!has_hw_encoder) {
    GTEST_SKIP() << "No hardware encoder present on host";
  }
  EXPECT_EQ(rc, kExitOk) << out.str();
  EXPECT_TRUE(doc["deep_encode"]["ok"].get<bool>()) << out.str();
  EXPECT_GT(doc["deep_encode"]["avg_encode_ms"].get<double>(), 0.0);
  if (::access("/usr/bin/ffmpeg", X_OK) == 0) {
    EXPECT_TRUE(doc["deep_encode"]["decode_verified"].get<bool>()) << out.str();
  }
#endif
}

TEST(OptimizeCommandTest, DryRunAtomicPatchPreserveKeysAndIdempotentRerun) {
  const auto base_tmp =
      std::filesystem::temp_directory_path() /
      ("openpico_cli_opt_test_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(base_tmp, ec);
  ASSERT_TRUE(std::filesystem::create_directories(base_tmp, ec));

  const auto cfg_path = base_tmp / "settings.json";
  const std::string cfg_str = cfg_path.string();
  const nlohmann::json initial_cfg = {
      {"game",
       {
           {"resolution", "sd"},
           {"bitrate", {{"smooth", 20}, {"sd", 60}, {"hd", 100}, {"ultra", 150}, {"uhd", 150},
                        {"uhdplus", 150}, {"legend", 150}, {"legendplus", 150}}},
           {"autoBitrate", true},
           {"refreshRate", 72},
           {"frameBuffer", true},
           {"codec", "avc"},
           {"bitDepth", 8},
           {"asw", false},
           {"sharpenRate", 75},
           {"superResolution", false},
           {"colorMode", "rec2020"},
           {"gamma", 1.1},
       }},
      {"desktop",
       {
           {"sharpenRate", 0},
           {"mipmapBias", -0.25},
           {"clipboard", true},
           {"privacyMode", true},
       }},
      {"audio",
       {
           {"mic", true},
           {"volume", 90},
           {"output", "hmd"},
           {"latency", 50},
           {"changeDefaultMic", false},
           {"micDenoise", false},
           {"desktopSpatialAudioEnabled", false},
       }},
      {"general", {{"language", "en-US"}, {"theme", "dark"}, {"closeToTray", false}}},
      {"lab", {{"developerMode", true}, {"runtime", "openxr"}}},
      {"customUserKey", "preserve-me"},
  };
  {
    std::ofstream out(cfg_path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out << initial_cfg.dump(2) << "\n";
  }

  CliRuntimeConfig rt{};
  rt.hardware_profile_override = common::HardwareProfileInput{
      .gpu_name = "NVIDIA GeForce RTX 3060",
      .gpu_vram_mib = 12288U,
      .cpu_cores = 16U,
      .ram_mib = 32768U,
      .has_nvenc = true,
      .has_vaapi = false,
      .has_hevc_10bit = true,
      .has_av1 = false,
      .pc_wired_ethernet = false,
      .hmd_usb_connected = false,
      .hmd_model = "PICO 4 Ultra",
  };

  // 1. --dry-run --json reports exact RTX 3060 Wi-Fi recommendation without modifying disk.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--dry-run", "--json", "--config",
                                             cfg_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    EXPECT_TRUE(err.str().empty());
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_EQ(doc["gpuTier"], "high");
    EXPECT_EQ(doc["resolutionPreset"], "hd");
    EXPECT_EQ(doc["perEyeWidth"].get<uint32_t>(), 2208U);
    EXPECT_EQ(doc["codecId"], "hevc_10bit");
    EXPECT_EQ(doc["bitrateMbps"].get<int32_t>(), 50);
    EXPECT_TRUE(doc["autoBitrate"].get<bool>());
    EXPECT_EQ(doc["refreshRateHz"].get<int32_t>(), 90);
    EXPECT_TRUE(doc["videoBuffer"].get<bool>());
    EXPECT_FALSE(doc["superResolution"].get<bool>());
    EXPECT_FALSE(doc["asw"].get<bool>());
    EXPECT_DOUBLE_EQ(doc["sharpen"].get<double>(), 0.5);
    EXPECT_DOUBLE_EQ(doc["desktopSharpen"].get<double>(), 0.25);
    EXPECT_DOUBLE_EQ(doc["antiFlicker"].get<double>(), 0.2);
    EXPECT_EQ(doc["audioLatencyMs"].get<int32_t>(), 30);
    EXPECT_TRUE(doc["micDenoise"].get<bool>());
    EXPECT_TRUE(doc["desktopSpatialAudio"].get<bool>());
    EXPECT_EQ(doc["transportProfile"], "wifi_wireless_pc");
    EXPECT_EQ(doc["gpuName"], "NVIDIA GeForce RTX 3060");
    EXPECT_EQ(doc["gpuVramMib"].get<uint32_t>(), 12288U);
    EXPECT_EQ(doc["cpuCores"].get<uint32_t>(), 16U);
    EXPECT_EQ(doc["ramMib"].get<uint32_t>(), 32768U);
    EXPECT_FALSE(doc["applied"].get<bool>());
    EXPECT_TRUE(doc["dryRun"].get<bool>());
    EXPECT_EQ(doc["settings_path"], cfg_str);
    EXPECT_EQ(doc["changedCount"].get<size_t>(), doc["changes"].size());
    EXPECT_GT(doc["changedCount"].get<size_t>(), 0U);

    // File on disk must remain untouched.
    std::ifstream check_in(cfg_path);
    const auto disk_doc = nlohmann::json::parse(check_in);
    EXPECT_EQ(disk_doc["game"]["resolution"], "sd");
    EXPECT_EQ(disk_doc["game"]["codec"], "avc");
  }

  // 2. Real apply writes tuned keys atomically (0600) while preserving all unrelated keys.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--json", "--config", cfg_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    EXPECT_TRUE(err.str().empty());
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["applied"].get<bool>());
    EXPECT_FALSE(doc["dryRun"].get<bool>());
    EXPECT_GT(doc["changedCount"].get<size_t>(), 0U);

    struct stat st {};
    ASSERT_EQ(::stat(cfg_path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);

    std::ifstream in(cfg_path);
    const auto disk = nlohmann::json::parse(in);
    EXPECT_EQ(disk["game"]["resolution"], "hd");
    EXPECT_EQ(disk["game"]["codec"], "hevc");
    EXPECT_EQ(disk["game"]["bitDepth"].get<int32_t>(), 10);
    EXPECT_EQ(disk["game"]["bitrate"]["hd"].get<int32_t>(), 50);
    EXPECT_EQ(disk["game"]["refreshRate"].get<int32_t>(), 90);
    EXPECT_EQ(disk["game"]["sharpenRate"].get<int32_t>(), 50);
    EXPECT_EQ(disk["desktop"]["sharpenRate"].get<int32_t>(), 25);
    EXPECT_NEAR(disk["desktop"]["mipmapBias"].get<double>(), -0.2, 1e-6);
    EXPECT_EQ(disk["audio"]["latency"].get<int32_t>(), 30);
    EXPECT_TRUE(disk["audio"]["micDenoise"].get<bool>());
    EXPECT_TRUE(disk["audio"]["desktopSpatialAudioEnabled"].get<bool>());

    // Unrelated keys must remain 100% preserved.
    EXPECT_EQ(disk["game"]["colorMode"], "rec2020");
    EXPECT_DOUBLE_EQ(disk["game"]["gamma"].get<double>(), 1.1);
    EXPECT_TRUE(disk["desktop"]["clipboard"].get<bool>());
    EXPECT_TRUE(disk["desktop"]["privacyMode"].get<bool>());
    EXPECT_EQ(disk["audio"]["output"], "hmd");
    EXPECT_EQ(disk["audio"]["volume"].get<int32_t>(), 90);
    EXPECT_EQ(disk["general"]["language"], "en-US");
    EXPECT_EQ(disk["general"]["theme"], "dark");
    EXPECT_TRUE(disk["lab"]["developerMode"].get<bool>());
    EXPECT_EQ(disk["customUserKey"], "preserve-me");
  }

  // 3. Second run on the same config is strictly idempotent (changedCount == 0).
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--json", "--config", cfg_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["applied"].get<bool>());
    EXPECT_EQ(doc["changedCount"].get<size_t>(), 0U);
    EXPECT_TRUE(doc["changes"].empty());
  }

  // 4. --usb and --hmd overrides on RTX 4090 (non-Ultra PICO 4 skips AV1 -> hevc_10bit, uhdplus).
  {
    CliRuntimeConfig rt4090{};
    rt4090.hardware_profile_override = common::HardwareProfileInput{
        .gpu_name = "NVIDIA GeForce RTX 4090",
        .gpu_vram_mib = 24576U,
        .cpu_cores = 32U,
        .ram_mib = 65536U,
        .has_nvenc = true,
        .has_vaapi = false,
        .has_hevc_10bit = true,
        .has_av1 = true,
        .pc_wired_ethernet = false,
        .hmd_usb_connected = false,
        .hmd_model = "",
    };
    const std::string cfg4090 = (base_tmp / "settings_4090.json").string();
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--usb", "--hmd", "PICO 4", "--json",
                                             "--config", cfg4090};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt4090), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_EQ(doc["gpuTier"], "flagship");
    EXPECT_EQ(doc["resolutionPreset"], "uhdplus");
    EXPECT_EQ(doc["perEyeWidth"].get<uint32_t>(), 3480U);
    EXPECT_EQ(doc["codecId"], "hevc_10bit");
    EXPECT_EQ(doc["bitrateMbps"].get<int32_t>(), 250);
    EXPECT_FALSE(doc["autoBitrate"].get<bool>());
    EXPECT_FALSE(doc["videoBuffer"].get<bool>());
    EXPECT_EQ(doc["transportProfile"], "usb");
    EXPECT_TRUE(doc["applied"].get<bool>());

    // Idempotent second run for flagship tier.
    std::ostringstream out2;
    std::ostringstream err2;
    EXPECT_EQ(RunCli(args, CliIo{&out2, &err2}, rt4090), kExitOk);
    const auto doc2 = nlohmann::json::parse(out2.str());
    EXPECT_EQ(doc2["changedCount"].get<size_t>(), 0U);
  }

  // 5. Auto-detect connected USB peer & HMD model via ControlShimServer.
  {
    const std::string shim_path = UniqueTempSocketPath("opt_shim");
    const nlohmann::json shim_payload = {
        {"running", true},
        {"service_id", "xre_opt"},
        {"peers",
         nlohmann::json::array({{
             {"connection_type", 3},
             {"device_name", "PICO 4 Ultra"},
         }})},
    };
    MockControlShimSocket shim(shim_path, shim_payload.dump());
    ASSERT_TRUE(shim.Start());

    CliRuntimeConfig rt_shim{};
    rt_shim.control_shim_override = shim_path;
    rt_shim.hardware_profile_override = common::HardwareProfileInput{
        .gpu_name = "NVIDIA GeForce RTX 4090",
        .gpu_vram_mib = 24576U,
        .cpu_cores = 16U,
        .ram_mib = 32768U,
        .has_nvenc = true,
        .has_vaapi = false,
        .has_hevc_10bit = true,
        .has_av1 = true,
        .pc_wired_ethernet = false,
        .hmd_usb_connected = false,
        .hmd_model = "",
    };
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--dry-run", "--json", "--config",
                                             cfg_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt_shim), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_EQ(doc["transportProfile"], "usb");
    EXPECT_EQ(doc["codecId"], "av1");
    EXPECT_EQ(doc["bitrateMbps"].get<int32_t>(), 250);
    shim.Stop();
  }

  // 6. Corrupt settings.json refuses to overwrite and returns exit code 1.
  {
    const auto bad_path = base_tmp / "corrupt.json";
    {
      std::ofstream out(bad_path);
      out << "{broken json";
    }
    std::ostringstream out;
    std::ostringstream err;
    const std::string bad_str = bad_path.string();
    const std::vector<std::string_view> args{"optimize", "--json", "--config", bad_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["applied"].get<bool>());
    EXPECT_TRUE(doc.contains("error"));
  }

  // 7. Human table output check (dry-run and already-optimal).
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"optimize", "--dry-run", "--config", cfg_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk);
    EXPECT_NE(out.str().find("NVIDIA GeForce RTX 3060"), std::string::npos);
    EXPECT_NE(out.str().find("Dry-run"), std::string::npos);
  }

  // 8. Live host probe smoke test (--dry-run --json, 0 stderr bytes).
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string live_cfg = (base_tmp / "nonexistent_live.json").string();
    const std::vector<std::string_view> args{"optimize", "--dry-run", "--json", "--config",
                                             live_cfg};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    EXPECT_TRUE(err.str().empty());
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["hardwareSummary"].get<std::string>().empty());
    EXPECT_GT(doc["cpuCores"].get<uint32_t>(), 0U);
    EXPECT_GT(doc["ramMib"].get<uint32_t>(), 0U);
    EXPECT_FALSE(doc["applied"].get<bool>());
  }

  std::filesystem::remove_all(base_tmp, ec);
}

TEST(LogsExportSecurityAndCapsTest, RejectsNestedOutRedactsKvCapsArchiveAndReapsStalledChild) {
  const auto base_tmp =
      std::filesystem::temp_directory_path() /
      ("openpico_cli_logs_sec_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(base_tmp, ec);

  const auto src_dir = base_tmp / "src";
  ASSERT_TRUE(std::filesystem::create_directories(src_dir, ec));

  // 1. Reject --out nested inside or equal to --source-dir (prevents infinite recursion).
  {
    const std::string src_str = src_dir.string();
    const std::string nested_out = (src_dir / "exported").string();
    for (const std::string& bad_out : {src_str, nested_out}) {
      std::ostringstream out;
      std::ostringstream err;
      const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str,
                                               "--out", bad_out, "--json"};
      EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitError);
      const auto doc = nlohmann::json::parse(out.str());
      EXPECT_FALSE(doc["ok"].get<bool>());
      EXPECT_NE(doc["error"].get<std::string>().find("must not be inside"), std::string::npos);
    }
    EXPECT_FALSE(std::filesystem::exists(src_dir / "exported"));
  }

  // 2. Refuse symlink --out target.
  {
    const auto real_target = base_tmp / "real_target";
    const auto sym_out = base_tmp / "sym_out";
    ASSERT_TRUE(std::filesystem::create_directories(real_target, ec));
    std::filesystem::create_symlink(real_target, sym_out, ec);
    ASSERT_FALSE(ec);
    std::ostringstream out;
    std::ostringstream err;
    const std::string src_str = src_dir.string();
    const std::string sym_str = sym_out.string();
    const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str,
                                             "--out", sym_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["ok"].get<bool>());
    EXPECT_NE(doc["error"].get<std::string>().find("symlink"), std::string::npos);
  }

  // 3. Expanded secret redaction across .json, .ini, .conf, .log, and captured journal.
  {
    {
      std::ofstream f(src_dir / "creds.json");
      f << R"({"refresh_token":"rt-1","api_key":"ak-2","private_key":"pk-3",)"
        << R"("credential":"cr-4","safe":"keep-json"})" << "\n";
    }
    {
      std::ofstream f(src_dir / "client.ini");
      f << "[auth]\n"
        << "refresh_token = ini_rt_secret\n"
        << "api_key=ini_ak_secret\n"
        << "private_key: ini_pk_secret\n"
        << "credential = ini_cred_secret\n"
        << "host = 192.168.1.5\n";
    }
    {
      std::ofstream f(src_dir / "runtime.log");
      f << "[2026-12-26] [info] auth token=log_tok_1 api_key=log_ak_2 "
        << "Authorization: Bearer eyJsecret peer=192.168.1.9\n";
    }

    const auto mock_j = base_tmp / "journal_secret.sh";
    {
      std::ofstream f(mock_j);
      f << "#!/bin/sh\n"
        << "echo \"[info] sync refresh_token=journal_secret_99 unit=$3\"\n";
    }
    std::filesystem::permissions(mock_j, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    ASSERT_FALSE(ec);

    CliRuntimeConfig rt{};
    rt.journalctl_override = mock_j.string();
    const auto out_dir = base_tmp / "src_out";  // Sibling prefix must be allowed!
    const std::string src_str = src_dir.string();
    const std::string dst_str = out_dir.string();
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str,
                                             "--out", dst_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();

    // Verify JSON redaction
    {
      std::ifstream in(out_dir / "logs" / "creds.json");
      const auto j = nlohmann::json::parse(in);
      EXPECT_EQ(j["refresh_token"], "<REDACTED>");
      EXPECT_EQ(j["api_key"], "<REDACTED>");
      EXPECT_EQ(j["private_key"], "<REDACTED>");
      EXPECT_EQ(j["credential"], "<REDACTED>");
      EXPECT_EQ(j["safe"], "keep-json");
    }
    // Verify INI KV redaction
    {
      std::ifstream in(out_dir / "logs" / "client.ini");
      const std::string ini((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
      EXPECT_EQ(ini.find("ini_rt_secret"), std::string::npos);
      EXPECT_EQ(ini.find("ini_ak_secret"), std::string::npos);
      EXPECT_EQ(ini.find("ini_pk_secret"), std::string::npos);
      EXPECT_EQ(ini.find("ini_cred_secret"), std::string::npos);
      EXPECT_NE(ini.find("host = 192.168.1.5"), std::string::npos);
      EXPECT_NE(ini.find("refresh_token = <REDACTED>"), std::string::npos);
    }
    // Verify .log inline redaction
    {
      std::ifstream in(out_dir / "logs" / "runtime.log");
      const std::string log((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
      EXPECT_EQ(log.find("log_tok_1"), std::string::npos);
      EXPECT_EQ(log.find("log_ak_2"), std::string::npos);
      EXPECT_EQ(log.find("eyJsecret"), std::string::npos);
      EXPECT_NE(log.find("peer=192.168.1.9"), std::string::npos);
      EXPECT_NE(log.find("token=<REDACTED>"), std::string::npos);
    }
    // Verify journal redaction
    {
      std::ifstream in(out_dir / "logs" / "openpico-server.journal.log");
      const std::string jlog((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
      EXPECT_EQ(jlog.find("journal_secret_99"), std::string::npos);
      EXPECT_NE(jlog.find("refresh_token=<REDACTED>"), std::string::npos);
    }
  }

  // 4. Bounded archive caps (file count cap & total byte cap).
  {
    const auto cap_src = base_tmp / "cap_src";
    ASSERT_TRUE(std::filesystem::create_directories(cap_src, ec));
    for (int idx = 0; idx < 5; ++idx) {
      std::ofstream f(cap_src / ("file_" + std::to_string(idx) + ".log"));
      f << std::string(200U, 'A') << "\n";
    }
    CliRuntimeConfig rt_files{};
    rt_files.journalctl_override = "/nonexistent/journalctl";
    rt_files.logs_max_files_override = 2U;
    const auto cap_out1 = base_tmp / "cap_out_files";
    std::ostringstream out1;
    std::ostringstream err1;
    const std::string cap_src_str = cap_src.string();
    const std::string cap_out1_str = cap_out1.string();
    const std::vector<std::string_view> args1{"logs", "export", "--source-dir", cap_src_str,
                                              "--out", cap_out1_str, "--json"};
    EXPECT_EQ(RunCli(args1, CliIo{&out1, &err1}, rt_files), kExitOk);
    const auto doc1 = nlohmann::json::parse(out1.str());
    EXPECT_TRUE(doc1["truncated"].get<bool>());
    // At most 2 source files + 1 manifest.json = 3 files.
    EXPECT_LE(doc1["exported_files"].get<uint32_t>(), 3U);

    CliRuntimeConfig rt_bytes{};
    rt_bytes.journalctl_override = "/nonexistent/journalctl";
    rt_bytes.logs_max_bytes_override = 350U;
    const auto cap_out2 = base_tmp / "cap_out_bytes";
    std::ostringstream out2;
    std::ostringstream err2;
    const std::string cap_out2_str = cap_out2.string();
    const std::vector<std::string_view> args2{"logs", "export", "--source-dir", cap_src_str,
                                              "--out", cap_out2_str, "--json"};
    EXPECT_EQ(RunCli(args2, CliIo{&out2, &err2}, rt_bytes), kExitOk);
    const auto doc2 = nlohmann::json::parse(out2.str());
    EXPECT_TRUE(doc2["truncated"].get<bool>());
    // Only 1 file (201 B) fits in 350 B budget + 1 manifest.json = 2 files.
    EXPECT_LE(doc2["exported_files"].get<uint32_t>(), 2U);
  }

  // 5. Subprocess that closes stdout then stalls must be terminated & reaped within deadline.
  {
    const auto stall_script = base_tmp / "stall_journalctl.sh";
    {
      std::ofstream f(stall_script);
      f << "#!/bin/sh\n"
        << "echo \"partial\"\n"
        << "exec >&-\n"
        << "sleep 30\n";
    }
    std::filesystem::permissions(stall_script, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    ASSERT_FALSE(ec);

    CliRuntimeConfig rt_stall{};
    rt_stall.journalctl_override = stall_script.string();
    rt_stall.subprocess_timeout_ms_override = 200U;
    const auto empty_src = base_tmp / "empty_src";
    ASSERT_TRUE(std::filesystem::create_directories(empty_src, ec));
    const auto stall_out = base_tmp / "stall_out";
    std::ostringstream out;
    std::ostringstream err;
    const std::string src_str = empty_src.string();
    const std::string dst_str = stall_out.string();
    const std::vector<std::string_view> args{"logs", "export", "--source-dir", src_str,
                                             "--out", dst_str, "--json"};
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt_stall), kExitOk);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    EXPECT_LT(elapsed_ms, 3000) << "Stalled child was not bounded/reaped";
    EXPECT_FALSE(std::filesystem::exists(stall_out / "logs" / "openpico-server.journal.log"));
  }

  std::filesystem::remove_all(base_tmp, ec);
}

TEST(OptimizeSecurityTest, RefusesSymlinkConfigAndDefendsPredictableTempSymlink) {
  const auto base_tmp =
      std::filesystem::temp_directory_path() /
      ("openpico_cli_opt_sec_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(base_tmp, ec);
  ASSERT_TRUE(std::filesystem::create_directories(base_tmp, ec));

  CliRuntimeConfig rt{};
  rt.hardware_profile_override = common::HardwareProfileInput{
      .gpu_name = "NVIDIA GeForce RTX 3060",
      .gpu_vram_mib = 12288U,
      .cpu_cores = 16U,
      .ram_mib = 32768U,
      .has_nvenc = true,
      .has_vaapi = false,
      .has_hevc_10bit = true,
      .has_av1 = false,
      .pc_wired_ethernet = false,
      .hmd_usb_connected = false,
      .hmd_model = "PICO 4 Ultra",
  };

  // 1. Pre-placed symlink at target --config path must be rejected (O_NOFOLLOW / lstat).
  const auto victim = base_tmp / "victim.txt";
  {
    std::ofstream f(victim);
    f << "DO_NOT_TOUCH\n";
  }
  const auto sym_cfg = base_tmp / "settings_link.json";
  std::filesystem::create_symlink(victim, sym_cfg, ec);
  ASSERT_FALSE(ec);
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string sym_str = sym_cfg.string();
    const std::vector<std::string_view> args{"optimize", "--json", "--config", sym_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["applied"].get<bool>());
    EXPECT_NE(doc["error"].get<std::string>().find("symlink"), std::string::npos);

    std::ifstream check(victim);
    std::string line;
    std::getline(check, line);
    EXPECT_EQ(line, "DO_NOT_TOUCH");
  }

  // 2. Pre-placed symlink at predictable .tmp.<pid>.0 path must never be followed/truncated.
  const auto real_cfg = base_tmp / "settings.json";
  const auto predictable_tmp =
      base_tmp / ("settings.json.tmp." + std::to_string(static_cast<long>(::getpid())) + ".0");
  std::filesystem::create_symlink(victim, predictable_tmp, ec);
  ASSERT_FALSE(ec);
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string real_str = real_cfg.string();
    const std::vector<std::string_view> args{"optimize", "--json", "--config", real_str};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["applied"].get<bool>());

    // Victim file must remain completely untouched.
    std::ifstream check(victim);
    std::string line;
    std::getline(check, line);
    EXPECT_EQ(line, "DO_NOT_TOUCH");
  }

  std::filesystem::remove_all(base_tmp, ec);
}

TEST(DoctorDistroAndParsersTest, ParsesMajorLinuxDistrosAndFormatsPackageHints) {
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"Ubuntu 24.04.1 LTS\"\n"
        "NAME=\"Ubuntu\"\n"
        "VERSION_ID=\"24.04\"\n"
        "ID=ubuntu\n"
        "ID_LIKE=debian\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kDebianUbuntu);
    EXPECT_EQ(d.id, "ubuntu");
    EXPECT_EQ(d.pretty_name, "Ubuntu 24.04.1 LTS");
    EXPECT_EQ(DistroFamilyToString(d.family), "debian/ubuntu");
  }
  {
    const auto d = ParseOsReleaseContent(
        "NAME='Linux Mint'\n"
        "ID='linuxmint'\n"
        "ID_LIKE='ubuntu debian'\n"
        "VERSION_ID='22'\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kDebianUbuntu);
    EXPECT_EQ(d.id, "linuxmint");
    EXPECT_EQ(d.pretty_name, "Linux Mint 22");
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"Fedora Linux 41 (Workstation Edition)\"\n"
        "ID=fedora\n"
        "VERSION_ID=41\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kFedoraRhel);
    EXPECT_EQ(d.id, "fedora");
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"Bazzite 41\"\n"
        "ID=bazzite\n"
        "ID_LIKE=\"fedora\"\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kFedoraRhel);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"Arch Linux\"\n"
        "ID=arch\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kArch);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"CachyOS Linux\"\n"
        "ID=cachyos\n"
        "ID_LIKE=arch\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kArch);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"SteamOS\"\n"
        "ID=steamos\n"
        "ID_LIKE=arch\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kArch);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"openSUSE Tumbleweed\"\n"
        "ID=\"opensuse-tumbleweed\"\n"
        "ID_LIKE=\"opensuse suse\"\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kOpenSuse);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"NixOS 24.11 (Vicuna)\"\n"
        "ID=nixos\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kNixOs);
  }
  {
    const auto d = ParseOsReleaseContent(
        "PRETTY_NAME=\"Alpine Linux v3.21\"\n"
        "ID=alpine\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kAlpine);
  }
  {
    const auto d = ParseOsReleaseContent(
        "# comment only\n"
        "BROKEN_LINE_WITHOUT_EQUALS\n"
        "=empty_key\n"
        "ID=custom_weird_distro\n");
    EXPECT_EQ(d.family, LinuxDistroFamily::kUnknown);
    EXPECT_EQ(d.id, "custom_weird_distro");
    EXPECT_EQ(d.pretty_name, "custom_weird_distro");
  }

  // Package install hint coverage across all distro families.
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kDebianUbuntu, "wl-clipboard")
                .find("apt install wl-clipboard"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kFedoraRhel, "xdg-portal-gnome")
                .find("dnf install xdg-desktop-portal xdg-desktop-portal-gnome"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kArch, "xdg-portal-hyprland")
                .find("pacman -S xdg-desktop-portal xdg-desktop-portal-hyprland"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kOpenSuse, "libva")
                .find("zypper install Mesa-libva"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kNixOs, "pipewire")
                .find("services.pipewire"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kAlpine, "avahi")
                .find("apk add avahi"),
            std::string::npos);
  EXPECT_NE(FormatPackageInstallHint(LinuxDistroFamily::kUnknown, "xdg-portal-wlr")
                .find("xdg-desktop-portal-wlr"),
            std::string::npos);
}

TEST(DoctorDistroAndParsersTest, ParsesUfwFirewalldAndWaylandPortalBackends) {
  // UFW config parsing (quotes, case, comments).
  EXPECT_TRUE(ParseUfwEnabledConfig("# /etc/ufw/ufw.conf\nENABLED=yes\nLOGLEVEL=low\n"));
  EXPECT_TRUE(ParseUfwEnabledConfig("ENABLED=\"YES\"\n"));
  EXPECT_TRUE(ParseUfwEnabledConfig("ENABLED='yes'\n"));
  EXPECT_FALSE(ParseUfwEnabledConfig("# ENABLED=yes\nENABLED=no\n"));
  EXPECT_FALSE(ParseUfwEnabledConfig(""));

  // UFW rules parsing.
  EXPECT_TRUE(ParseUfwRulesAllowDiscovery(
      "### tuple ### allow udp 61537 0.0.0.0/0 any 0.0.0.0/0 in\n"
      "-A ufw-user-input -p udp --dport 61537 -j ACCEPT\n"));
  EXPECT_FALSE(ParseUfwRulesAllowDiscovery(
      "-A ufw-user-input -p tcp --dport 61537 -j ACCEPT\n"
      "-A ufw-user-input -p udp --dport 61537 -j DROP\n"));

  // firewalld --list-ports parsing (exact port, range, TCP-only rejection, malformed).
  EXPECT_TRUE(FirewalldPortsAllowDiscovery("80/tcp 61537/udp 443/tcp\n"));
  EXPECT_TRUE(FirewalldPortsAllowDiscovery("61500-61600/udp\n"));
  EXPECT_FALSE(FirewalldPortsAllowDiscovery("61537/tcp 8080/udp\n"));
  EXPECT_FALSE(FirewalldPortsAllowDiscovery("61538-61600/udp bad-port/udp\n"));
  EXPECT_FALSE(FirewalldPortsAllowDiscovery(""));

  // XDG Desktop Portal backend matching.
  const auto gnome = SelectExpectedPortalBackend("ubuntu:GNOME");
  EXPECT_EQ(gnome.portal_file, "gnome.portal");
  EXPECT_EQ(gnome.logical_pkg, "xdg-portal-gnome");

  const auto kde = SelectExpectedPortalBackend("KDE");
  EXPECT_EQ(kde.portal_file, "kde.portal");
  EXPECT_EQ(kde.logical_pkg, "xdg-portal-kde");

  const auto hypr = SelectExpectedPortalBackend("Hyprland");
  EXPECT_EQ(hypr.portal_file, "hyprland.portal");
  EXPECT_EQ(hypr.logical_pkg, "xdg-portal-hyprland");

  const auto sway = SelectExpectedPortalBackend("sway");
  EXPECT_EQ(sway.portal_file, "wlr.portal");
  EXPECT_EQ(sway.logical_pkg, "xdg-portal-wlr");

  const auto cosmic = SelectExpectedPortalBackend("COSMIC");
  EXPECT_EQ(cosmic.portal_file, "cosmic.portal");
  EXPECT_EQ(cosmic.logical_pkg, "xdg-portal-cosmic");

  const auto fallback = SelectExpectedPortalBackend("");
  EXPECT_EQ(fallback.portal_file, "gtk.portal");
  EXPECT_EQ(fallback.logical_pkg, "xdg-portal-gtk");

  // Portal filesystem lookup across standard & NixOS search directories.
  const auto base_tmp =
      std::filesystem::temp_directory_path() /
      ("openpico_cli_portal_test_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(base_tmp, ec);
  const auto usr_dir = base_tmp / "usr_portals";
  const auto nix_dir = base_tmp / "nix_portals";
  ASSERT_TRUE(std::filesystem::create_directories(usr_dir, ec));
  ASSERT_TRUE(std::filesystem::create_directories(nix_dir, ec));
  {
    std::ofstream f(nix_dir / "hyprland.portal");
    f << "[portal]\nDBusName=org.freedesktop.impl.portal.desktop.hyprland\n";
  }
  const std::vector<std::filesystem::path> dirs = {usr_dir, nix_dir};
  EXPECT_TRUE(HasInstalledPortalBackend("hyprland.portal", dirs));
  EXPECT_FALSE(HasInstalledPortalBackend("gnome.portal", dirs));
  std::filesystem::remove_all(base_tmp, ec);
}

TEST(SteamVrCommandTest, StatusInstallUninstallAndArgv0DiscoveryInTempDir) {
  const auto root = std::filesystem::temp_directory_path() /
                    ("openpico_cli_steamvr_test_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);

  const auto home = root / "home";
  const auto native_svr =
      home / ".local" / "share" / "Steam" / "steamapps" / "common" / "SteamVR";
  ASSERT_TRUE(std::filesystem::create_directories(native_svr / "bin", ec));
  {
    std::ofstream f(native_svr / "bin" / "vrstartup.sh");
    f << "#!/bin/sh\n";
  }

  // Stage packaged prefix layout to test argv0-relative discovery.
  const auto fake_prefix = root / "prefix";
  const auto fake_bin = fake_prefix / "bin" / "openpico-cli";
  const auto driver_bundle =
      fake_prefix / "share" / "openpicoconnect" / "steamvr" / "driver_openpico_linux";
  ASSERT_TRUE(std::filesystem::create_directories(fake_bin.parent_path(), ec));
  ASSERT_TRUE(std::filesystem::create_directories(driver_bundle / "bin" / "linux64", ec));
  ASSERT_TRUE(std::filesystem::create_directories(driver_bundle / "resources" / "input", ec));
  {
    std::ofstream f(driver_bundle / "driver.vrdrivermanifest");
    f << R"({"name":"openpico","linux64":"bin/linux64/driver_openpico_linux.so"})" << "\n";
  }
  {
    std::ofstream f(driver_bundle / "bin" / "linux64" / "driver_openpico_linux.so");
    f << "ELF_PLACEHOLDER";
  }
  {
    std::ofstream f(driver_bundle / "resources" / "input" / "pico_controller_profile.json");
    f << "{}";
  }

  const auto vrpath = root / "config" / "openvr" / "openvrpaths.vrpath";
  ASSERT_TRUE(std::filesystem::create_directories(vrpath.parent_path(), ec));
  {
    const nlohmann::json seed{
        {"config", {"/home/test/.local/share/Steam/config"}},
        {"external_drivers", {"/opt/existing_driver"}},
        {"jsonid", "vrpathreg"},
        {"preserve_custom", "keep-value"},
        {"version", 1},
    };
    std::ofstream f(vrpath);
    f << seed.dump(2) << "\n";
  }

  vr::SteamVrDiscoveryOptions disc{};
  disc.home_dir = home;
  disc.openvrpaths_override = vrpath;
  disc.allow_env_overrides = false;

  CliRuntimeConfig rt{};
  rt.argv0 = fake_bin.string();
  rt.steamvr_discovery_override = disc;

  // 1. Initial status: SteamVR detected (native), bundle found via argv0, not yet registered.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"steamvr", "status", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_TRUE(doc["steamvr_found"].get<bool>());
    EXPECT_EQ(doc["steamvr_kind"], "native");
    EXPECT_TRUE(doc["driver_source_found"].get<bool>());
    EXPECT_FALSE(doc["driver_registered"].get<bool>());
  }

  // 2. Install via argv0-resolved driver bundle -> registers atomically & preserves other drivers.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"steamvr", "install", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_EQ(doc["steamvr_kind"], "native");
    EXPECT_EQ(doc["openvrpaths_file"], vrpath.string());
    EXPECT_FALSE(doc["registered_driver_dir"].get<std::string>().empty());
  }

  // 3. Status now reports driver_registered == true and valid on disk.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"steamvr", "status", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["driver_registered"].get<bool>());
    EXPECT_TRUE(doc["registered_driver_exists"].get<bool>());
    ASSERT_EQ(doc["registered_drivers"].size(), 2U);
    EXPECT_EQ(doc["registered_drivers"][0], "/opt/existing_driver");
  }

  // 4. Uninstall removes OpenPICO driver while preserving unrelated driver and custom JSON key.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"steamvr", "uninstall", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_TRUE(doc["was_registered"].get<bool>());
    ASSERT_EQ(doc["remaining_drivers"].size(), 1U);
    EXPECT_EQ(doc["remaining_drivers"][0], "/opt/existing_driver");

    std::ifstream in(vrpath);
    const auto disk = nlohmann::json::parse(in);
    EXPECT_EQ(disk["preserve_custom"], "keep-value");
  }

  // 5. Flatpak SteamVR triggers copy/refresh into Flatpak-accessible install dir.
  {
    const auto fp_home = root / "flatpak_home";
    const auto fp_svr = fp_home / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" /
                        "Steam" / "steamapps" / "common" / "SteamVR";
    ASSERT_TRUE(std::filesystem::create_directories(fp_svr / "bin", ec));
    std::ofstream(fp_svr / "bin" / "vrstartup.sh") << "#!/bin/sh\n";

    vr::SteamVrDiscoveryOptions fp_disc{};
    fp_disc.home_dir = fp_home;
    fp_disc.allow_env_overrides = false;

    CliRuntimeConfig fp_rt{};
    fp_rt.argv0 = fake_bin.string();
    fp_rt.steamvr_discovery_override = fp_disc;

    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"steamvr", "install", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, fp_rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_EQ(doc["steamvr_kind"], "flatpak");
    EXPECT_TRUE(doc["refreshed_files"].get<bool>());
    EXPECT_NE(doc["registered_driver_dir"].get<std::string>().find("com.valvesoftware.Steam"),
              std::string::npos);
  }

  // 6. Error paths: nonexistent --steamvr-dir and invalid --driver-dir return exit code 1.
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string bad_svr = (root / "missing_steamvr").string();
    const std::vector<std::string_view> args{"steamvr", "install", "--steamvr-dir", bad_svr,
                                             "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["ok"].get<bool>());
  }
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string bad_drv = (root / "missing_driver").string();
    const std::vector<std::string_view> args{"steamvr", "install", "--driver-dir", bad_drv,
                                             "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitError);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["ok"].get<bool>());
  }

  std::filesystem::remove_all(root, ec);
}

TEST(VrcftCommandTest, StatusWithOscQueryAndRealLoopbackUdpTestPacket) {
  // 1. Bind a real loopback UDP socket on an ephemeral port to receive the OSC test packet.
  base::UniqueFd rx_fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(rx_fd.Valid());
  sockaddr_in bind_addr{};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind_addr.sin_port = 0U;
  ASSERT_EQ(::bind(rx_fd.Get(), reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)),
            0);
  sockaddr_in actual{};
  socklen_t actual_len = sizeof(actual);
  ASSERT_EQ(::getsockname(rx_fd.Get(), reinterpret_cast<sockaddr*>(&actual), &actual_len), 0);
  const uint16_t udp_port = ntohs(actual.sin_port);
  ASSERT_NE(udp_port, 0U);

  // 2. Run `vrcft test --host 127.0.0.1 --port <udp_port> --json` and decode the received packet!
  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string port_str = std::to_string(udp_port);
    const std::vector<std::string_view> args{"vrcft", "test", "--host", "127.0.0.1", "--port",
                                             port_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_EQ(doc["command"], "vrcft");
    EXPECT_EQ(doc["action"], "test");
    EXPECT_TRUE(doc["decode_verified"].get<bool>());
    EXPECT_EQ(doc["packets_sent"].get<uint64_t>(), 1ULL);
    EXPECT_EQ(doc["send_errors"].get<uint64_t>(), 0ULL);
    EXPECT_GT(doc["encoded_bytes"].get<size_t>(), 0U);

    pollfd pfd{};
    pfd.fd = rx_fd.Get();
    pfd.events = POLLIN;
    ASSERT_GT(::poll(&pfd, 1, 500), 0);
    std::array<uint8_t, 512> buf{};
    const ssize_t n = ::recv(rx_fd.Get(), buf.data(), buf.size(), 0);
    ASSERT_GT(n, 0);
    const auto decoded = vr::DecodeOscMessage(std::span<const uint8_t>(buf.data(),
                                                                       static_cast<size_t>(n)));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->address, "/avatar/parameters/FT/v2/EyeLidLeft");
    ASSERT_EQ(decoded->arguments.size(), 1U);
    ASSERT_TRUE(std::holds_alternative<float>(decoded->arguments[0]));
    EXPECT_FLOAT_EQ(std::get<float>(decoded->arguments[0]), 1.0F);
  }

  // 3. Start a real VrcftOscServer OSCQuery HTTP responder + MockControlShimSocket for `status`.
  vr::VrcftOscConfig osc_cfg{};
  osc_cfg.target_host = "127.0.0.1";
  osc_cfg.target_port = udp_port;
  osc_cfg.oscquery_bind_host = "127.0.0.1";
  osc_cfg.oscquery_http_port = 0U;
  osc_cfg.enable_oscquery_http = true;
  vr::VrcftOscServer live_osc(osc_cfg);
  ASSERT_TRUE(live_osc.Start().ok());
  const uint16_t query_port = live_osc.OscQueryPort();
  ASSERT_NE(query_port, 0U);

  const std::string shim_path = UniqueTempSocketPath("vrcft_shim");
  const nlohmann::json shim_payload = {
      {"running", true},
      {"service_id", "xre_vrcft01"},
      {"connected_peers", 1U},
      {"session_active", true},
      {"vrcft", {{"enabled", true}, {"packets_sent", 42U}}},
  };
  MockControlShimSocket shim(shim_path, shim_payload.dump());
  ASSERT_TRUE(shim.Start());

  CliRuntimeConfig rt{};
  rt.control_shim_override = shim_path;

  {
    std::ostringstream out;
    std::ostringstream err;
    const std::string qport_str = std::to_string(query_port);
    const std::vector<std::string_view> args{"vrcft", "status", "--host", "127.0.0.1",
                                             "--query-port", qport_str, "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_TRUE(doc["osc_supported"].get<bool>());
    EXPECT_TRUE(doc["oscquery_supported"].get<bool>());
    EXPECT_EQ(doc["parameter_count"].get<size_t>(), vr::VrcftParamCatalog().size());
    EXPECT_TRUE(doc["oscquery_reachable"].get<bool>());
    EXPECT_TRUE(doc["oscquery_host_info"].is_object());
    EXPECT_TRUE(doc["daemon_online"].get<bool>());
    EXPECT_EQ(doc["daemon_service_id"], "xre_vrcft01");
    EXPECT_EQ(doc["daemon_vrcft"]["enabled"], true);
  }

  shim.Stop();
  live_osc.Stop();
}

TEST(DpVrAndPchCommandTest, DpVrOverrideSysfsEdidAndPchStatus) {
  // 1. dpvr probe --json with synthetic override (PICO Space Pro + DRM lease + Vulkan direct).
  {
    vr::EdidInfo edid{};
    edid.manufacturer_id = "PIR";
    edid.product_code = 0x3241U;
    edid.monitor_name = "PICO SpacePro";
    edid.edid_version = 1U;
    edid.edid_revision = 4U;
    edid.preferred_timing = vr::EdidTiming{5176U, 2804U, 90.0F, 1375410000ULL, true, true};
    edid.timings.push_back(edid.preferred_timing);

    vr::DpVrConnectorInfo conn{};
    conn.connector_name = "DP-2";
    conn.sysfs_name = "card1-DP-2";
    conn.drm_card_path = "/dev/dri/card1";
    conn.connected = true;
    conn.is_pico_hmd = true;
    conn.preferred_width = 5176U;
    conn.preferred_height = 2804U;
    conn.preferred_refresh_hz = 90.0F;
    conn.edid = edid;

    DpVrProbeOverride ov{};
    ov.connectors.push_back(conn);
    ov.drm_lease_compiled = true;
    ov.drm_lease_available = true;
    ov.leasable_connectors.push_back(
        vr::LeasableConnectorInfo{"DP-2", "PICO SpacePro", 88U, false});
    ov.drm_lease_diagnostic = "Wayland compositor advertises wp_drm_lease_v1";
    ov.vulkan_probe.vulkan_loader_available = true;
    ov.vulkan_probe.has_khr_display = true;
    ov.vulkan_probe.has_ext_direct_mode_display = true;
    ov.vulkan_probe.has_ext_acquire_drm_display = true;
    ov.vulkan_probe.diagnostic_message = "Vulkan direct-mode DRM display acquisition supported";

    CliRuntimeConfig rt{};
    rt.dpvr_probe_override = ov;

    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"dpvr", "probe", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_EQ(doc["action"], "probe");
    EXPECT_TRUE(doc["pico_hmd_detected"].get<bool>());
    EXPECT_EQ(doc["pico_hmd_count"].get<uint32_t>(), 1U);
    EXPECT_TRUE(doc["direct_mode_ready"].get<bool>());
    EXPECT_TRUE(doc["drm_lease"]["available"].get<bool>());
    EXPECT_TRUE(doc["vulkan_direct_display"]["has_khr_display"].get<bool>());
    ASSERT_EQ(doc["connectors"].size(), 1U);
    EXPECT_EQ(doc["connectors"][0]["connector_name"], "DP-2");
    EXPECT_EQ(doc["connectors"][0]["edid"]["manufacturer_id"], "PIR");
    EXPECT_EQ(doc["connectors"][0]["edid"]["product_code_hex"], "0x3241");
    EXPECT_TRUE(doc["connectors"][0]["edid"]["preferred_from_displayid"].get<bool>());

    // Also test `dpvr status` human output formatting.
    std::ostringstream out_h;
    std::ostringstream err_h;
    const std::vector<std::string_view> args_h{"dpvr", "status"};
    EXPECT_EQ(RunCli(args_h, CliIo{&out_h, &err_h}, rt), kExitOk);
    EXPECT_NE(out_h.str().find("PICO DP-VR HMD"), std::string::npos);
    EXPECT_NE(out_h.str().find("5176x2804"), std::string::npos);
  }

  // 2. dpvr probe using real synthetic sysfs DRM directory (no physical HMD required).
  {
    const auto drm_tmp = std::filesystem::temp_directory_path() /
                         ("openpico_cli_drm_test_" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(drm_tmp, ec);
    ASSERT_TRUE(std::filesystem::create_directories(drm_tmp / "card0-DP-1", ec));
    {
      std::ofstream(drm_tmp / "card0-DP-1" / "status") << "connected\n";
      std::ofstream(drm_tmp / "card0-DP-1" / "modes") << "3840x2160\n";
    }
    CliRuntimeConfig rt{};
    rt.sysfs_drm_root_override = drm_tmp.string();

    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"dpvr", "probe", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["pico_hmd_detected"].get<bool>());
    EXPECT_EQ(doc["connected_dp_count"].get<uint32_t>(), 1U);
    ASSERT_EQ(doc["connectors"].size(), 1U);
    EXPECT_EQ(doc["connectors"][0]["preferred_width"].get<uint32_t>(), 3840U);
    std::filesystem::remove_all(drm_tmp, ec);
  }

  // 3. pch status --json across Wayland ready vs unavailable vs X11.
  {
    CliRuntimeConfig rt{};
    rt.portal_probe_override = PortalProbeOverride{
        .session_type = "wayland",
        .desktop_env = "GNOME",
        .has_dbus_session = true,
        .screencast_source_types = 7U,
        .input_capture_compiled = true,
        .input_capture_portal_available = true,
        .input_capture_portal_version = 2U,
        .input_capture_supported_caps = capture::kInputCaptureCapKeyboardPointer,
    };
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"pch", "status", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_TRUE(doc["ok"].get<bool>());
    EXPECT_TRUE(doc["pch_ready"].get<bool>());
    EXPECT_EQ(doc["backend"], "wayland-input-capture-libei");
    EXPECT_EQ(doc["portal_version"].get<uint32_t>(), 2U);
    EXPECT_TRUE(doc["supports_keyboard"].get<bool>());
    EXPECT_TRUE(doc["supports_pointer"].get<bool>());
    EXPECT_EQ(doc["emergency_escape_key"], "Ctrl+Alt+Esc");

    // Human output must clearly mention Ctrl+Alt+Esc emergency escape key.
    std::ostringstream out_h;
    std::ostringstream err_h;
    const std::vector<std::string_view> args_h{"pch", "status"};
    EXPECT_EQ(RunCli(args_h, CliIo{&out_h, &err_h}, rt), kExitOk);
    EXPECT_NE(out_h.str().find("Ctrl+Alt+Esc"), std::string::npos);
  }
  {
    CliRuntimeConfig rt{};
    rt.portal_probe_override = PortalProbeOverride{
        .session_type = "wayland",
        .desktop_env = "sway",
        .has_dbus_session = true,
        .input_capture_compiled = true,
        .input_capture_portal_available = false,
    };
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string_view> args{"pch", "status", "--json"};
    EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk);
    const auto doc = nlohmann::json::parse(out.str());
    EXPECT_FALSE(doc["pch_ready"].get<bool>());
    EXPECT_EQ(doc["emergency_escape_key"], "Ctrl+Alt+Esc");
  }
}

TEST(DoctorWave2ChecksTest, ReportsVirtualDisplayPchSteamVrDpVrAndHdr10Av1Checks) {
  const auto root = std::filesystem::temp_directory_path() /
                    ("openpico_cli_doc_w2_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);

  const auto home = root / "home";
  const auto svr = home / ".local" / "share" / "Steam" / "steamapps" / "common" / "SteamVR";
  const auto drv = root / "driver_openpico_linux";
  const auto vrpath = root / "openvrpaths.vrpath";
  ASSERT_TRUE(std::filesystem::create_directories(svr / "drivers", ec));
  ASSERT_TRUE(std::filesystem::create_directories(drv / "bin" / "linux64", ec));
  std::ofstream(drv / "driver.vrdrivermanifest") << "{}\n";
  std::ofstream(drv / "bin" / "linux64" / "driver_openpico_linux.so") << "SO";

  vr::SteamVrDiscoveryOptions disc{};
  disc.home_dir = home;
  disc.openvrpaths_override = vrpath;
  disc.allow_env_overrides = false;
  ASSERT_TRUE(vr::SteamVrManager::RegisterDriver(drv, "1.0.0", disc).ok());

  CliRuntimeConfig rt{};
  rt.steamvr_discovery_override = disc;
  rt.portal_probe_override = PortalProbeOverride{
      .session_type = "wayland",
      .desktop_env = "GNOME",
      .has_dbus_session = true,
      .screencast_source_types = 4U,
      .input_capture_compiled = true,
      .input_capture_portal_available = true,
      .input_capture_portal_version = 2U,
      .input_capture_supported_caps = capture::kInputCaptureCapKeyboardPointer,
  };
  DpVrProbeOverride dp_ov{};
  dp_ov.drm_lease_compiled = true;
  dp_ov.drm_lease_available = true;
  dp_ov.drm_lease_diagnostic = "wp_drm_lease_v1 active";
  dp_ov.vulkan_probe.has_khr_display = true;
  dp_ov.vulkan_probe.has_ext_acquire_drm_display = true;
  rt.dpvr_probe_override = dp_ov;

  const std::string fake_pipe = UniqueTempSocketPath("doc_w2_offline");
  std::ostringstream out;
  std::ostringstream err;
  const std::vector<std::string_view> args{"doctor", "--skip-hw-probe", "--json", "--pipe",
                                           fake_pipe, "--timeout-ms", "100"};
  EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
  const auto doc = nlohmann::json::parse(out.str());

  ASSERT_TRUE(doc["hdr10_av1"].is_object());
  ASSERT_TRUE(doc["virtual_display"].is_object());
  EXPECT_EQ(doc["virtual_display"]["backend"], "wayland-virtual-portal");
  EXPECT_TRUE(doc["virtual_display"]["supported"].get<bool>());
  EXPECT_EQ(doc["virtual_display"]["screencast_source_types"].get<uint32_t>(), 4U);

  ASSERT_TRUE(doc["wayland_pch"].is_object());
  EXPECT_TRUE(doc["wayland_pch"]["portal_available"].get<bool>());
  EXPECT_EQ(doc["wayland_pch"]["portal_version"].get<uint32_t>(), 2U);
  EXPECT_EQ(doc["wayland_pch"]["escape_key"], "Ctrl+Alt+Esc");

  ASSERT_TRUE(doc["steamvr"].is_object());
  EXPECT_TRUE(doc["steamvr"]["found"].get<bool>());
  EXPECT_TRUE(doc["steamvr"]["driver_registered"].get<bool>());

  ASSERT_TRUE(doc["dpvr"].is_object());
  EXPECT_TRUE(doc["dpvr"]["drm_lease_available"].get<bool>());
  EXPECT_TRUE(doc["dpvr"]["vulkan_direct_mode"].get<bool>());

  std::unordered_map<std::string, std::string> statuses;
  for (const auto& chk : doc["checks"]) {
    statuses[chk["id"].get<std::string>()] = chk["status"].get<std::string>();
  }
  EXPECT_EQ(statuses["hdr10_av1_codecs"], "ok");
  EXPECT_EQ(statuses["virtual_display"], "ok");
  EXPECT_EQ(statuses["wayland_pch"], "ok");
  EXPECT_EQ(statuses["steamvr"], "ok");
  EXPECT_EQ(statuses["dpvr_direct_mode"], "ok");

  std::filesystem::remove_all(root, ec);
}

TEST(CliHardeningTest, RejectsMalformedEndpointsControlCharsAndSurvivesExtremeOptimizeJson) {
  // 1. Bracketed IPv6 --tcp endpoint succeeds; unbracketed multi-colon / bad ports / CRLF fail.
  {
    const std::vector<std::string_view> ok_v6{"status", "--tcp", "[::1]:54321"};
    const auto parsed = ParseCliArgs(ok_v6);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->tcp_host, "::1");
    EXPECT_EQ(parsed->tcp_port, 54321U);
  }
  const std::vector<std::vector<std::string_view>> bad_invocations = {
      {"status", "--tcp", "::1:54000"},
      {"status", "--tcp", "127.0.0.1:0"},
      {"status", "--tcp", "127.0.0.1:65536"},
      {"status", "--tcp", "127.0.0.1:80abc"},
      {"status", "--tcp", "127.0.0.1\r\n:54000"},
      {"status", "--pipe", "/tmp/bad\npipe"},
      {"vrcft", "status", "--host", "127.0.0.1\r\nX-Inject: 1"},
      {"vrcft", "status", "--port", "0"},
      {"vrcft", "status", "--query-port", "70000"},
      {"steamvr", "status", "--steamvr-dir", "/tmp/bad\rdir"},
      {"logs", "export", "--out", "/tmp/bad\nout.tar.gz"},
  };
  for (const auto& argv : bad_invocations) {
    const auto parsed = ParseCliArgs(argv);
    EXPECT_FALSE(parsed.has_value()) << "Expected parse error for " << argv.back();
  }

  // 2. Optimize handles extreme float values in corrupt settings.json without UBSan overflow.
  const auto tmp = std::filesystem::temp_directory_path() /
                   ("openpico_cli_opt_extreme_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(tmp, ec);
  ASSERT_TRUE(std::filesystem::create_directories(tmp, ec));
  const auto cfg_path = tmp / "settings.json";
  {
    std::ofstream ofs(cfg_path);
    ofs << R"({
      "game": {
        "resolution": "sd",
        "codec": "hevc",
        "bitDepth": 1e300,
        "refreshRate": -1e300,
        "sharpenRate": 1e200,
        "bitrate": { "sd": 1e300, "hd": -1e300 }
      },
      "desktop": { "sharpenRate": 1e250, "mipmapBias": -1e200 },
      "audio": { "latency": 1e300 }
    })";
  }

  CliRuntimeConfig rt{};
  rt.hardware_profile_override = common::HardwareProfileInput{
      .gpu_name = "NVIDIA GeForce RTX 3060",
      .gpu_vram_mib = 12288U,
      .cpu_cores = 16U,
      .ram_mib = 32768U,
      .has_nvenc = true,
      .has_vaapi = false,
      .has_hevc_10bit = true,
      .has_av1 = false,
      .pc_wired_ethernet = true,
      .hmd_usb_connected = false,
      .hmd_model = "PICO Space Pro",
  };

  std::ostringstream out;
  std::ostringstream err;
  const std::string cfg_str = cfg_path.string();
  const std::vector<std::string_view> args{"optimize", "--dry-run", "--json", "--config", cfg_str};
  EXPECT_EQ(RunCli(args, CliIo{&out, &err}, rt), kExitOk) << err.str();
  const auto doc = nlohmann::json::parse(out.str());
  EXPECT_EQ(doc["applied"], false);
  EXPECT_TRUE(doc["changes"].is_array());
  EXPECT_FALSE(doc["changes"].empty());

  std::filesystem::remove_all(tmp, ec);
}

}  // namespace
}  // namespace openpico::cli
