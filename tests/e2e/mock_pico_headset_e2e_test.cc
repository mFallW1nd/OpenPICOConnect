#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "mock_pico_headset.h"
#include "openpico/base/time_util.h"
#include "openpico/base/unique_handle.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/models.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_ring_buffer.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/server/streaming_service_daemon.h"
#include "openpico/vr/hand_gesture_engine.h"
#include "openpico/vr/steamvr_ipc.h"
#include "openpico/vr/vrcft_osc_server.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/pico_connect/steamvr.pb.h"
#include "ps_rpc/streaming/common.pb.h"
#include "ps_rpc/streaming/eye_tracking.pb.h"
#include "ps_rpc/streaming/face_tracking.pb.h"
#include "ps_rpc/streaming/hand_tracking.pb.h"
#include "ps_rpc/streaming/motion_tracking.pb.h"

namespace openpico::e2e {
namespace {

using namespace std::chrono_literals;

std::string UniqueTempPath(std::string_view prefix, std::string_view suffix) {
  return "/tmp/" + std::string(prefix) + "_" + std::to_string(::getpid()) + "_" +
         protocol::GenerateRandomId(6U) + std::string(suffix);
}

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 4000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

ps_rpc::pico_connect::PICOConnectAppInfo MakeHostAppInfo() {
  ps_rpc::pico_connect::PICOConnectAppInfo info;
  info.set_app_version_code(200607);
  info.set_app_version_name("20.6.7.8");
  info.set_platform_type("Linux");
  info.set_platform_version_name("Ubuntu 24.04");
  info.set_cpu_model("x86_64");
  info.set_memory_size("16GB");
  info.set_graphics_card("OpenPICO Software");
  info.set_device_id("linux_host_e2e_01");
  return info;
}

server::StreamingServiceDaemonConfig MakeE2eDaemonConfig(
    const std::string& pipe_path, std::shared_ptr<media::audio::IAudioBackend> audio_backend,
    std::shared_ptr<std::atomic<int64_t>> audio_clock_ms, bool enable_manual,
    bool enable_udp_probe) {
  server::StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = pipe_path;
  cfg.control_shim_path.clear();
  cfg.frame_socket_path.clear();
  cfg.region = "CN";
  cfg.acquire_instance_lock = false;

  cfg.peer_config.local_service_info.service_id = "xre_" + protocol::GenerateRandomId(8U);
  cfg.peer_config.local_device_info.device_id = "linux_host_e2e_01";
  cfg.peer_config.local_device_info.device_name = "OpenPICO-Linux-E2E";
  cfg.peer_config.local_device_info.device_os_type = "Linux";

  cfg.peer_config.keepalive_interval_ms = 200U;
  cfg.peer_config.clock_sync_initial_delay_ms = 40U;
  cfg.peer_config.clock_sync_interval_ms = 100U;

  cfg.peer_config.detector_config.enable_tcp_server = true;
  cfg.peer_config.detector_config.tcp_bind_host = "127.0.0.1";
  cfg.peer_config.detector_config.tcp_bind_port = 0U;
  cfg.peer_config.detector_config.enable_usb_server = false;
  cfg.peer_config.detector_config.enable_mdns = false;
  cfg.peer_config.detector_config.enable_broadcast = false;
  cfg.peer_config.detector_config.enable_manual = enable_manual;
  cfg.peer_config.detector_config.manual_config.bind_host = "127.0.0.1";
  cfg.peer_config.detector_config.manual_config.bind_port = 0U;
  cfg.peer_config.detector_config.tcp3_timing.recovery_window_ms = 0U;

  cfg.remote_config.cache_file_path = UniqueTempPath("openpico_e2e_rc", ".json");
  cfg.remote_config.opt_in_network_fetch = false;

  cfg.session_config.enable_pipewire = false;
  cfg.session_config.enable_udp_probe = enable_udp_probe;
  cfg.session_config.udp_probe_bind_host = "127.0.0.1";
  cfg.session_config.custom_audio_backend = std::move(audio_backend);
  if (audio_clock_ms) {
    cfg.session_config.custom_audio_clock = [audio_clock_ms]() {
      return audio_clock_ms->load(std::memory_order_acquire);
    };
  }
  cfg.session_config.audio_device_options.restore_state_path =
      UniqueTempPath("openpico_e2e_aud", ".json");
  cfg.session_config.custom_encoder_factory =
      [](const media::video::VideoEncoderParams& /*params*/) {
        return media::video::CreateSoftwareFallbackEncoder();
      };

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
// E2E Test 1: UDP Broadcast Discovery -> Outbound TCP3 ("hmd_" < "xre_") ->
// KeepAlive (0xBB9) + ConnectToPeerService (0x65) + ClockSync (3002) ->
// ApplyConnectPermission (reject bad token, accept valid token) ->
// Wireless Confirmation -> Connected -> Clean Disconnect & 0xBB9 Shutdown
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, UdpBroadcastDiscoveryHandshakeClockSyncAuthAndConfirm) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_bcast", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/false, /*enable_udp_probe=*/false);

  // Inject a real BroadcastServer bound on loopback ephemeral UDP port.
  protocol::BroadcastServerConfig bcast_cfg{};
  bcast_cfg.bind_host = "127.0.0.1";
  bcast_cfg.port = 0U;
  bcast_cfg.target_host = "127.0.0.1";
  bcast_cfg.enable_broadcast = false;
  bcast_cfg.tx_interval_ms = 200U;
  auto bcast_backend = std::make_shared<protocol::BroadcastServer>(bcast_cfg);

  server::StreamingServiceDaemon daemon(cfg);
  daemon.AddDiscoveryBackend(bcast_backend);
  ASSERT_TRUE(daemon.Start().ok());

  // Attach real PICOConnectExternal client over Unix domain socket.
  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::optional<client::PeerDeviceState> connected_peer;
  std::atomic<bool> service_disconnected{false};

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_peer_connected = [&](const client::PeerDeviceState& peer) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    connected_peer = peer;
  };
  ext_cbs.on_disconnect = [&](const common::Result& /*reason*/) {
    service_disconnected.store(true, std::memory_order_release);
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  // Initialize app info with token verification enabled.
  const std::string connect_cfg =
      R"({"connect":{"verification":true,"token":"secret123","confirmWirelessConnect":true}})";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), connect_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));
  ASSERT_TRUE(WaitUntil([&]() { return bcast_backend->BoundPort() != 0U; }));

  // Start MockPICOHeadset ("hmd_..." < "xre_...") and emit real UDP BroadcastMessage.
  MockPICOHeadsetConfig hmd_cfg{};
  hmd_cfg.service_id = "hmd_" + protocol::GenerateRandomId(8U);
  MockPICOHeadset hmd(hmd_cfg);
  ASSERT_TRUE(hmd.Start());
  ASSERT_GT(hmd.BoundTcpPort(), 0U);
  ASSERT_LT(hmd.ServiceId(), daemon.LocalServiceId());

  ASSERT_TRUE(hmd.SendUdpBroadcastAnnouncement("127.0.0.1", bcast_backend->BoundPort()));

  // Verify outbound TCP3 connect, KeepAlive 0xBB9, ConnectToPeerService 0x65, Switch prepared.
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw_state =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw_state.has_value() && sw_state->IsPrepared();
  }));

  // Verify ClockSync (cmd_id = 3002) completed at least 1 round-trip sample on daemon side.
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    return !peers.empty() && peers.front()->ClockSync()->GetStats().sample_count >= 1U;
  }));

  // ApplyConnectPermission: wrong token -> kAccessDenied (0x10000428).
  ASSERT_TRUE(hmd.SendApplyConnectPermission("wrong_token").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  {
    const auto resp = hmd.ApplyPermissionResponses().front();
    EXPECT_EQ(common::cvt::FromProto(resp.result()), common::errors::service::kAccessDenied);
  }

  // ApplyConnectPermission: valid token "secret123" -> kOk (0).
  ASSERT_TRUE(hmd.SendApplyConnectPermission("secret123").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 2U; }));
  {
    const auto resp = hmd.ApplyPermissionResponses()[1];
    EXPECT_TRUE(common::cvt::FromProto(resp.result()).ok());
  }

  // Wireless connect confirmation: HMD requests -> PICOConnectExternal receives -> accepts!
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    EXPECT_EQ(confirm_req->hmd_device_info.device_id, hmd_cfg.device_id);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }

  // Verify HMD receives kPICOConnectStateConnected and app fires on_peer_connected.
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));
  {
    const auto resp = hmd.ConnectExternalResponses().front();
    EXPECT_TRUE(common::cvt::FromProto(resp.result()).ok());
    EXPECT_EQ(resp.state_type(), ps_rpc::pico_connect::kPICOConnectStateConnected);
  }
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return connected_peer.has_value();
  }));
  EXPECT_EQ(daemon.PeerManager()->ConnectState(), ps_rpc::pico_connect::kPICOConnectStateConnected);

  // Clean disconnect & graceful daemon shutdown (0xBB9 DisconnectClient + socket unlink).
  ASSERT_TRUE(app->DisconnectPeerDevice(hmd.DeviceInfo(), cfg.peer_config.local_device_info,
                                        common::ConnectionType::kTcp)
                  .ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.PeerManager()->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateIdle;
  }));

  daemon.Stop();
  ASSERT_TRUE(WaitUntil([&]() { return service_disconnected.load(std::memory_order_acquire); }));
  EXPECT_FALSE(std::filesystem::exists(pipe_path));

  app.reset();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 2: Manual TCP Discovery -> Full Desktop Streaming Session ->
// Video Annex-B Closed RAP + Reverse 0xBD 0x01 IDR -> Bidirectional Raw
// 1,920B 48kHz/2ch/S16LE Audio Loopback -> EventStream (0x20 0xC9) Controller
// Button & Vibration -> Bidirectional Input & Clipboard -> Clean Teardown
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, ManualDiscoveryFullMediaVideoIdrAudioEventStreamAndInputLoopback) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_full", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto audio_clock_ms = std::make_shared<std::atomic<int64_t>>(1000);
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, audio_clock_ms,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/true);

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::optional<common::ControllerButton> recv_ctrl_btn;
  std::optional<common::InputDeviceEvent> recv_input_ev;
  std::optional<client::ClipboardData> recv_clipboard;
  std::atomic<bool> manual_info_received{false};
  std::atomic<bool> service_disconnected{false};

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  ext_cfg.use_switch_channel = true;  // Also exercises local IPC bare Switch channel!

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_controller_button_event = [&](const common::ControllerButton& ev) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    recv_ctrl_btn = ev;
  };
  ext_cbs.on_input_device_event = [&](const common::InputDeviceEvent& ev) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    recv_input_ev = ev;
  };
  ext_cbs.on_clipboard_update = [&](const client::ClipboardData& ev) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    recv_clipboard = ev;
  };
  ext_cbs.on_json_event = [&](std::string_view event_type, std::string_view /*json*/) {
    if (event_type == "ManualDetectInfoEvent") {
      manual_info_received.store(true, std::memory_order_release);
    }
  };
  ext_cbs.on_disconnect = [&](const common::Result& /*reason*/) {
    service_disconnected.store(true, std::memory_order_release);
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  ASSERT_TRUE(WaitUntil([&]() { return app->IsSwitchChannelPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() { return manual_info_received.load(std::memory_order_acquire); }));
  ASSERT_GT(daemon.ManualDetectPort(), 0U);

  const std::string connect_cfg =
      R"({"connect":{"verification":false},"audio":{"output":"hmd","mic":true,"micVolume":100}})";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), connect_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // Start MockPICOHeadset and trigger Manual TCP discovery.
  MockPICOHeadset hmd;
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));

  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw_state =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw_state.has_value() && sw_state->IsPrepared();
  }));

  // Pair & accept connection.
  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(common::cvt::FromProto(hmd.ApplyPermissionResponses().front().result()).ok());

  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));

  // 1. Start desktop streaming session & negotiate SetStreamingSessionParam.
  client::DesktopDisplayStreamParam disp_param{};
  disp_param.display_id = "HDMI-A-1";
  disp_param.width = 320.0F;
  disp_param.height = 180.0F;
  disp_param.frame_rate = 60;
  disp_param.bitrate_kbps = 15000;
  std::vector<client::DesktopDisplayStreamParam> disp_list{disp_param};
  ASSERT_TRUE(app->StartDesktopStreaming("req_e2e_stream_1", disp_list).ok());

  ASSERT_TRUE(WaitUntil([&]() {
    return hmd.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));
  EXPECT_TRUE(audio_backend->IsCapturing());
  EXPECT_TRUE(audio_backend->IsRendering());

  // Verify UDP Probe ("PUPB") loopback round-trip between host and MockPICOHeadset.
  auto host_probe = daemon.SessionRuntime()->ActiveUdpProbe();
  ASSERT_NE(host_probe, nullptr);
  ASSERT_TRUE(host_probe->SendProbeNow(false));
  ASSERT_TRUE(WaitUntil([&]() { return host_probe->GetStats().acked_probes >= 1U; }));

  // 2. Video pipeline: closed-RAP IDR + P-frames + reverse 0xBD 0x01 IDR trigger!
  constexpr uint32_t kWidth = 320U;
  constexpr uint32_t kHeight = 180U;
  std::vector<uint8_t> bgra_frame(static_cast<size_t>(kWidth) * kHeight * 4U, 0x42U);

  auto submit_frame = [&](uint32_t idx) {
    media::video::RawVideoSurface surf{};
    surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
    surf.plane_data[0] = bgra_frame.data();
    surf.stride[0] = kWidth * 4U;
    surf.width = kWidth;
    surf.height = kHeight;
    surf.timestamp_ns = static_cast<int64_t>(idx) * 16'666'667LL;
    surf.frame_index = idx;
    return daemon.SessionRuntime()->SubmitVideoFrame("HDMI-A-1", surf);
  };

  ASSERT_TRUE(submit_frame(0U).ok());
  ASSERT_TRUE(submit_frame(1U).ok());
  ASSERT_TRUE(submit_frame(2U).ok());

  ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 3U; }));
  {
    const auto frames = hmd.ReceivedVideoFrames();
    ASSERT_GE(frames.size(), 3U);
    EXPECT_TRUE(frames[0].is_keyframe);
    EXPECT_TRUE(frames[0].is_closed_rap);
    EXPECT_GT(frames[0].bitstream_bytes, 0U);
    EXPECT_FALSE(frames[1].is_closed_rap);
    EXPECT_FALSE(frames[2].is_closed_rap);
  }

  // Send reverse 2-byte 0xBD 0x01 IDR keyframe request from MockPICOHeadset.
  ASSERT_TRUE(hmd.SendIdrKeyframeRequest(0U).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    const auto counters = daemon.SessionRuntime()->VideoCounters("HDMI-A-1");
    return counters.has_value() && counters->keyframe_requests_received >= 1U;
  }));

  ASSERT_TRUE(submit_frame(3U).ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 4U; }));
  {
    const auto frames = hmd.ReceivedVideoFrames();
    ASSERT_GE(frames.size(), 4U);
    EXPECT_TRUE(frames[3].is_keyframe);
    EXPECT_TRUE(frames[3].is_closed_rap);
  }

  // 3. Bidirectional raw 0-byte-header 48kHz/2ch/S16LE 1,920B audio PCM loopback!
  // 3a. Host speaker -> HMD audio RX (exact 1,920 bytes, bit-for-bit identical).
  std::vector<int16_t> host_pcm(media::audio::kChunkSamples10Ms);
  for (size_t i = 0; i < host_pcm.size(); ++i) {
    host_pcm[i] = static_cast<int16_t>((static_cast<int32_t>(i) * 37) - 16000);
  }
  audio_backend->InjectCapturedSamples(host_pcm);

  ASSERT_TRUE(WaitUntil([&]() { return !hmd.ReceivedAudioPayloads().empty(); }));
  {
    const auto rx_pkts = hmd.ReceivedAudioPayloads();
    ASSERT_FALSE(rx_pkts.empty());
    ASSERT_EQ(rx_pkts.front().size(), media::audio::kChunkBytes10Ms);  // Exact 1,920 B!
    std::vector<int16_t> decoded(media::audio::kChunkSamples10Ms);
    std::memcpy(decoded.data(), rx_pkts.front().data(), media::audio::kChunkBytes10Ms);
    EXPECT_EQ(decoded, host_pcm);
  }

  // 3b. HMD mic -> Host virtual mic (advance injectable clock past 1,000 ms holdoff!).
  audio_clock_ms->store(2500, std::memory_order_release);
  std::vector<int16_t> pull_buf(media::audio::kChunkSamples10Ms, 0);
  ASSERT_TRUE(audio_backend->PullRenderedSamples(pull_buf));  // Flips AudioSink::begin_pull_

  std::vector<int16_t> hmd_mic_pcm(media::audio::kChunkSamples10Ms);
  for (size_t i = 0; i < hmd_mic_pcm.size(); ++i) {
    hmd_mic_pcm[i] = static_cast<int16_t>(1200 + static_cast<int32_t>(i % 251U));
  }
  // Feed 3 packets (30 ms) so jitter buffer leaves startup priming and emits real PCM.
  ASSERT_TRUE(hmd.SendMicAudioPcm(hmd_mic_pcm).ok());
  ASSERT_TRUE(hmd.SendMicAudioPcm(hmd_mic_pcm).ok());
  ASSERT_TRUE(hmd.SendMicAudioPcm(hmd_mic_pcm).ok());

  ASSERT_TRUE(WaitUntil([&]() {
    auto rx_stream = daemon.SessionRuntime()->AudioReceiver();
    return rx_stream && rx_stream->ReceivedPacketCount() >= 3U;
  }));

  bool saw_nonzero_mic = false;
  for (int attempt = 0; attempt < 6; ++attempt) {
    std::fill(pull_buf.begin(), pull_buf.end(), static_cast<int16_t>(0));
    ASSERT_TRUE(audio_backend->PullRenderedSamples(pull_buf));
    if (pull_buf == hmd_mic_pcm) {
      saw_nonzero_mic = true;
      break;
    }
  }
  EXPECT_TRUE(saw_nonzero_mic);

  // 4. EventStream (0x20 0xC9): ControllerButtonEvent (HMD->App) & ControllerVibrationEvent (App->HMD)
  {
    ps_rpc::ControllerButtonEvent btn;
    btn.set_timestamp_ms(987654);
    btn.set_hand_side(ps_rpc::kSideRight);
    btn.set_active(true);
    btn.set_state(0x05U);
    btn.set_joystick_x(0.75F);
    btn.set_joystick_y(-0.25F);
    btn.set_trigger_value(0.9F);
    btn.set_grip_value(0.4F);
    ASSERT_TRUE(hmd.SendEventStreamProto(btn).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(cb_mutex);
      return recv_ctrl_btn.has_value();
    }));
    std::lock_guard<std::mutex> lock(cb_mutex);
    EXPECT_EQ(recv_ctrl_btn->timestamp_ms, 987654);
    EXPECT_EQ(recv_ctrl_btn->side_type, common::SideType::kRight);
    EXPECT_TRUE(recv_ctrl_btn->active);
    EXPECT_EQ(recv_ctrl_btn->state, 0x05U);
    EXPECT_NEAR(recv_ctrl_btn->joystick_x, 0.75F, 1e-4F);
    EXPECT_NEAR(recv_ctrl_btn->trigger_value, 0.9F, 1e-4F);
  }

  {
    ps_rpc::ControllerVibrationEvent vib;
    vib.set_side_type(ps_rpc::kSideLeft);
    vib.set_amplitude(0.8F);
    vib.set_duration(0.25F);
    vib.set_frequency(160.0F);
    ASSERT_TRUE(app->SendProtoEvent(vib).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedEventStreamEvents()) {
        if (ev.event_type() == "ControllerVibrationEvent") {
          return true;
        }
      }
      return false;
    }));
    bool found_vib = false;
    for (const auto& ev : hmd.ReceivedEventStreamEvents()) {
      if (ev.event_type() == "ControllerVibrationEvent") {
        auto parsed = protocol::ParseEventMessage<ps_rpc::ControllerVibrationEvent>(ev);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->side_type(), ps_rpc::kSideLeft);
        EXPECT_NEAR(parsed->amplitude(), 0.8F, 1e-4F);
        EXPECT_NEAR(parsed->duration(), 0.25F, 1e-4F);
        EXPECT_NEAR(parsed->frequency(), 160.0F, 1e-4F);
        found_vib = true;
      }
    }
    EXPECT_TRUE(found_vib);
  }

  // 5. Bidirectional InputDeviceEvent & ClipboardUpdateEvent over Switch channel.
  {
    common::InputDeviceEvent host_in{};
    host_in.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
    host_in.keycode = 30;  // KEY_A
    host_in.SetDown(true);
    ASSERT_TRUE(app->SendInputDeviceEvent(host_in).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "InputDeviceEvent") return true;
      }
      return false;
    }));

    ps_rpc::pico_connect::InputDeviceEvent hmd_in;
    hmd_in.set_type(ps_rpc::pico_connect::kInputDeviceMouse);
    hmd_in.set_keycode(272);
    hmd_in.set_down(true);
    hmd_in.mutable_relative()->set_x(12.5F);
    hmd_in.mutable_relative()->set_y(-4.0F);
    ASSERT_TRUE(hmd.SendSwitchProto(hmd_in).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(cb_mutex);
      return recv_input_ev.has_value();
    }));
    std::lock_guard<std::mutex> lock(cb_mutex);
    EXPECT_EQ(recv_input_ev->DeviceTypeEnum(), common::InputDeviceType::kMouse);
    EXPECT_EQ(recv_input_ev->keycode, 272);
    EXPECT_TRUE(recv_input_ev->IsDown());
    EXPECT_NEAR(recv_input_ev->rel_x, 12.5F, 1e-4F);
  }

  {
    ASSERT_TRUE(app->SendClipboardUpdate("text/plain", "hello-from-linux").ok());
    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "ClipboardUpdateEvent") {
          auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::ClipboardUpdateEvent>(ev);
          if (parsed.has_value() && parsed->text() == "hello-from-linux") return true;
        }
      }
      return false;
    }));

    ps_rpc::pico_connect::ClipboardUpdateEvent hmd_clip;
    hmd_clip.set_index(7);
    hmd_clip.set_mime_type("text/plain");
    hmd_clip.set_text("hello-from-hmd");
    ASSERT_TRUE(hmd.SendSwitchProto(hmd_clip).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(cb_mutex);
      return recv_clipboard.has_value();
    }));
    std::lock_guard<std::mutex> lock(cb_mutex);
    EXPECT_EQ(recv_clipboard->index, 7);
    EXPECT_EQ(recv_clipboard->mime_type, "text/plain");
    EXPECT_EQ(recv_clipboard->text, "hello-from-hmd");
  }

  // 6. Stop desktop streaming & clean teardown (0 leaks, 0 races, socket unlinked).
  ASSERT_TRUE(app->StopDesktopStreaming("req_e2e_stop_1").ok());
  ASSERT_TRUE(WaitUntil([&]() { return !daemon.SessionRuntime()->IsActive(); }));

  ASSERT_TRUE(app->DisconnectPeerDevice(hmd.DeviceInfo(), cfg.peer_config.local_device_info,
                                        common::ConnectionType::kTcp)
                  .ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.PeerManager()->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateIdle;
  }));

  daemon.Stop();
  ASSERT_TRUE(WaitUntil([&]() { return service_disconnected.load(std::memory_order_acquire); }));
  EXPECT_FALSE(std::filesystem::exists(pipe_path));

  app.reset();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 3: Multi-Peer Isolation & Last-Primary Disconnect Cleanup (#157)
// - Disconnecting an unrelated idle HMD must NOT reset the active streaming
//   session or fire on_peer_disconnected on PICOConnectExternal.
// - Disconnecting the last PICOConnectExternal while SteamVRDriver keeps
//   PeerServiceManager running must reset the session & disconnect the active peer.
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, UnrelatedIdlePeerDisconnectDoesNotResetActiveSession) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_multi", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/false);

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::atomic<int> peer_disconnected_count{0};

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_peer_disconnected = [&](const common::DeviceInfo& /*hmd*/,
                                     const common::Result& /*reason*/) {
    peer_disconnected_count.fetch_add(1, std::memory_order_acq_rel);
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  // Attach a secondary driver client so PeerServiceManager stays alive when app disconnects later.
  client::StreamingClientConfig drv_cfg{};
  drv_cfg.mode = client::StreamingClientMode::kLocalStream;
  drv_cfg.endpoint_host = pipe_path;
  auto driver = client::StreamingClient::Create(drv_cfg);
  ASSERT_TRUE(driver->ConnectToServiceSync("steamvr", protocol::ClientRole::kSteamVrDriver).ok());

  const std::string connect_cfg =
      R"({"connect":{"verification":false},"audio":{"output":"hmd","mic":true,"micVolume":100}})";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), connect_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // Connect active HMD and idle second HMD via Manual TCP discovery.
  MockPICOHeadsetConfig active_cfg{};
  active_cfg.service_id = "hmd_act_" + protocol::GenerateRandomId(4U);
  active_cfg.device_id = "pico_active_hmd";
  MockPICOHeadset hmd_active(active_cfg);
  ASSERT_TRUE(hmd_active.Start());

  MockPICOHeadsetConfig idle_cfg{};
  idle_cfg.service_id = "hmd_idl_" + protocol::GenerateRandomId(4U);
  idle_cfg.device_id = "pico_idle_hmd";
  MockPICOHeadset hmd_idle(idle_cfg);
  ASSERT_TRUE(hmd_idle.Start());

  ASSERT_TRUE(hmd_active.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));
  ASSERT_TRUE(hmd_idle.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));

  ASSERT_TRUE(WaitUntil([&]() {
    return hmd_active.IsPeerConnected() && hmd_active.IsSwitchPrepared() &&
           hmd_idle.IsPeerConnected() && hmd_idle.IsSwitchPrepared() &&
           daemon.PeerManager()->ConnectedPeers().size() == 2U;
  }));

  // Pair and start streaming on hmd_active ONLY.
  ASSERT_TRUE(hmd_active.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd_active.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(hmd_active.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd_active.ConnectExternalResponses().size() >= 1U; }));

  client::DesktopDisplayStreamParam disp{};
  disp.display_id = "DP-1";
  disp.width = 320.0F;
  disp.height = 180.0F;
  disp.frame_rate = 60;
  disp.bitrate_kbps = 12000;
  std::vector<client::DesktopDisplayStreamParam> disp_list{disp};
  ASSERT_TRUE(app->StartDesktopStreaming("req_multi_1", disp_list).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return hmd_active.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));

  // Disconnect the unrelated idle HMD -> active session & app MUST remain untouched!
  hmd_idle.Stop();
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->ConnectedPeers().size() == 1U; }));
  EXPECT_TRUE(daemon.SessionRuntime()->IsActive());
  EXPECT_EQ(daemon.SessionRuntime()->ActiveConnectionId(), hmd_active.ActiveConnectionId());
  EXPECT_EQ(peer_disconnected_count.load(std::memory_order_acquire), 0);

  // Confirm active HMD still receives encoded video frames after idle HMD disconnected.
  std::vector<uint8_t> bgra(320U * 180U * 4U, 0x33U);
  media::video::RawVideoSurface surf{};
  surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
  surf.plane_data[0] = bgra.data();
  surf.stride[0] = 320U * 4U;
  surf.width = 320U;
  surf.height = 180U;
  surf.frame_index = 0U;
  ASSERT_TRUE(daemon.SessionRuntime()->SubmitVideoFrame("DP-1", surf).ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd_active.ReceivedVideoFrames().size() >= 1U; }));

  // Disconnect last PICOConnectExternal while SteamVRDriver stays attached ->
  // active streaming session resets, active peer disconnects, and ResetConnectClient() clears
  // connect_client_inited_ + state back to Undef (upstream RemoveConnectClient 0x100085810)!
  ASSERT_TRUE(app->DisconnectFromService().ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return !daemon.SessionRuntime()->IsActive() &&
           !daemon.PeerManager()->IsConnectClientInitialized() &&
           daemon.PeerManager()->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateUndef;
  }));
  EXPECT_TRUE(daemon.PeerManager()->IsRunning());  // Kept alive by SteamVRDriver

  driver.reset();
  app.reset();
  daemon.Stop();
  hmd_active.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 4: Upstream Desktop Streaming Parity & Cross-Process Frame IPC (#202)
// - StartDisplayStreamingResponse ordering: SetStreamingSessionParamRequest MUST arrive
//   on HMD strictly BEFORE StartDisplayStreamingResponse!
// - VideoStream fields: PackageType::kDynamic (3), render/effective_width/height = raw
//   display size, video_codec_config.width/height = 64-px aligned, slice_enabled = false.
// - Automatic H.264 fallback when requested HEVC encoder fails initialization.
// - config_json carries ONLY the "desktop" sub-object; audio_config carries "audio".
// - Real DesktopFrameIpcClient -> StreamingServiceDaemon DesktopFrameIpcServer ->
//   VideoSendStream (kDynamic + TimeStatics) -> MockPICOHeadset closed-RAP video RX.
// - ChangeDisplayStreamingParamResponse emits updated SetStreamingSessionParamRequest
//   BEFORE forwarding ChangeDisplayStreamingParamResponse.
// - HMD StopDisplayStreamingRequest emits empty SetStreamingSessionParamRequest, forwards
//   StopDisplayStreamingRequest to app, and replies StopDisplayStreamingResponse(kOk).
// - All-displays-failed StartDisplayStreamingResponse resets session, rewrites result to
//   kInvalidStreamingContentParam, and notifies desktop app with StopDisplayStreamingRequest.
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, DesktopStartOrderAlignedParamsH264FallbackChangeStopAndFrameIpc) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_desk", ".sock");
  const std::string frame_sock_path = UniqueTempPath("openpico_e2e_frm", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/false);
  cfg.frame_socket_path = frame_sock_path;

  std::atomic<int> hevc_reject_count{0};
  cfg.session_config.custom_encoder_factory =
      [&hevc_reject_count](const media::video::VideoEncoderParams& params)
      -> std::unique_ptr<media::video::IVideoEncoder> {
    if (params.codec != common::VideoCodecType::kH264) {
      hevc_reject_count.fetch_add(1, std::memory_order_acq_rel);
      return nullptr;
    }
    return media::video::CreateSoftwareFallbackEncoder();
  };

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());
  EXPECT_EQ(daemon.ResolvedFrameSocketPath(), frame_sock_path);

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::vector<std::pair<std::string, std::string>> app_json_events;

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_json_event = [&](std::string_view event_type, std::string_view payload_json) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    app_json_events.emplace_back(std::string(event_type), std::string(payload_json));
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());

  const std::string full_cfg = R"({
    "connect": {"verification": false, "token": "never_leak_to_session_config"},
    "desktop": {"sharpenRate": 0.5, "clipboard": true},
    "audio": {"output": "hmd", "mic": true, "micVolume": 80},
    "game": {"codec": "hevc", "bitDepth": 8}
  })";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), full_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  MockPICOHeadset hmd;
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw_state =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw_state.has_value() && sw_state->IsPrepared();
  }));

  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));

  // 1. HMD -> Daemon -> App StartDisplayStreamingRequest, then App -> Daemon
  //    StartDisplayStreamingResponse with 1 OK display (101 @ 1280x720) + 1 failed display (202).
  ASSERT_TRUE(
      hmd.SendStartDisplayStreaming("req_hmd_start_1", "101", 1280U, 720U, 60U, 25000U).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    for (const auto& [et, _] : app_json_events) {
      if (et == "StartDisplayStreamingRequest") return true;
    }
    return false;
  }));

  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse resp;
    resp.set_request_id("req_hmd_start_1");
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());

    auto* ok_disp = resp.add_streaming_params();
    ok_disp->set_display_id("101");
    ok_disp->mutable_resolution()->set_width(1280.0F);
    ok_disp->mutable_resolution()->set_height(720.0F);
    ok_disp->set_frame_rate(60);
    ok_disp->set_bitrate_kbps(25000);
    common::cvt::ToProto(common::Result::Ok(), ok_disp->mutable_reason());

    auto* bad_disp = resp.add_streaming_params();
    bad_disp->set_display_id("202");
    bad_disp->mutable_resolution()->set_width(1920.0F);
    bad_disp->mutable_resolution()->set_height(1080.0F);
    bad_disp->set_frame_rate(60);
    common::cvt::ToProto(common::errors::service::kInvalidParam.ToResult(),
                         bad_disp->mutable_reason());

    ASSERT_TRUE(app->SendProtoEvent(resp).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() {
    const auto evs = hmd.ReceivedSwitchEvents();
    bool saw_set = false;
    bool saw_start_resp = false;
    for (const auto& ev : evs) {
      if (ev.event_type() == "SetStreamingSessionParamRequest") saw_set = true;
      if (ev.event_type() == "StartDisplayStreamingResponse") saw_start_resp = true;
    }
    return saw_set && saw_start_resp && hmd.SessionParamNegotiated() &&
           daemon.SessionRuntime()->IsMediaReady();
  }));

  // Verify exact wire ordering: SetStreamingSessionParamRequest BEFORE StartDisplayStreamingResponse!
  {
    const auto evs = hmd.ReceivedSwitchEvents();
    int set_idx = -1;
    int start_resp_idx = -1;
    ps_rpc::pico_connect::SetStreamingSessionParamRequest set_req;
    for (size_t i = 0; i < evs.size(); ++i) {
      if (evs[i].event_type() == "SetStreamingSessionParamRequest" && set_idx < 0) {
        set_idx = static_cast<int>(i);
        ASSERT_TRUE(set_req.ParseFromString(evs[i].contents()));
      } else if (evs[i].event_type() == "StartDisplayStreamingResponse" && start_resp_idx < 0) {
        start_resp_idx = static_cast<int>(i);
      }
    }
    ASSERT_GE(set_idx, 0);
    ASSERT_GE(start_resp_idx, 0);
    EXPECT_LT(set_idx, start_resp_idx);

    EXPECT_EQ(set_req.content_type(), ps_rpc::pico_connect::kStreamingContentDesktop);
    ASSERT_EQ(set_req.session_param().video_streams_size(), 1);
    const auto& vs = set_req.session_param().video_streams(0);
    EXPECT_EQ(vs.description(), "101");
    EXPECT_EQ(vs.package_config().packet_type(), ps_rpc::PackageConfig::kDynamic);
    EXPECT_EQ(vs.render_width(), 1280);
    EXPECT_EQ(vs.render_height(), 720);
    EXPECT_EQ(vs.effective_width(), 1280);
    EXPECT_EQ(vs.effective_height(), 720);
    EXPECT_EQ(vs.video_codec_config().width(), 1280);
    EXPECT_EQ(vs.video_codec_config().height(), 768);
    EXPECT_FALSE(vs.video_codec_config().slice_enabled());
    EXPECT_EQ(vs.video_codec_config().video_codec_type(), ps_rpc::VideoCodecConfig::kH264);
    EXPECT_GE(hevc_reject_count.load(std::memory_order_acquire), 1);

    // config_json must contain ONLY the "desktop" sub-object; audio_config carries "audio".
    const auto cfg_j = nlohmann::json::parse(set_req.config_json(), nullptr, false);
    ASSERT_FALSE(cfg_j.is_discarded());
    ASSERT_TRUE(cfg_j.is_object());
    EXPECT_TRUE(cfg_j.value("clipboard", false));
    EXPECT_NEAR(cfg_j.value("sharpenRate", 0.0), 0.5, 1e-4);
    EXPECT_FALSE(cfg_j.contains("connect"));
    EXPECT_FALSE(cfg_j.contains("audio"));

    const auto aud_j = nlohmann::json::parse(set_req.audio_config(), nullptr, false);
    ASSERT_FALSE(aud_j.is_discarded());
    ASSERT_TRUE(aud_j.is_object());
    EXPECT_EQ(aud_j.value("output", ""), "hmd");
    EXPECT_EQ(aud_j.value("micVolume", 0), 80);
  }

  // 2. Cross-process DesktopFrameIpcClient -> StreamingServiceDaemon DesktopFrameIpcServer ->
  //    VideoSendStream (kDynamic + TimeStatics) -> MockPICOHeadset closed-RAP video frames!
  {
    common::DesktopFrameIpcClientConfig ipc_cfg{};
    ipc_cfg.socket_path = frame_sock_path;
    common::DesktopFrameIpcClient frame_client(ipc_cfg);
    ASSERT_TRUE(frame_client.Connect());

    constexpr uint32_t kW = 1280U;
    constexpr uint32_t kH = 720U;
    std::vector<uint8_t> bgra(static_cast<size_t>(kW) * kH * 4U, 0x5AU);
    const uint64_t now_ms = static_cast<uint64_t>(base::TimestampMs());
    for (uint64_t f = 0U; f < 3U; ++f) {
      ASSERT_TRUE(frame_client.SubmitBgraFrame(101ULL, now_ms + f * 16ULL, f, kW, kH, kW * 4U,
                                               bgra));
      std::this_thread::sleep_for(15ms);
    }

    ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 3U; }));
    const auto frames = hmd.ReceivedVideoFrames();
    ASSERT_GE(frames.size(), 3U);
    EXPECT_TRUE(frames[0].is_keyframe);
    EXPECT_TRUE(frames[0].is_closed_rap);
    EXPECT_EQ(frames[0].codec, common::VideoCodecType::kH264);
    EXPECT_GT(frames[0].bitstream_bytes, 0U);
    EXPECT_TRUE(frames[0].timing.valid);
    EXPECT_GT(frames[0].timing.pose_generated_tm_ns, 0);
    EXPECT_LT(frames[0].timing.pre_encode_ms, 10000U);
    EXPECT_FALSE(frames[1].is_closed_rap);
    frame_client.Disconnect();
  }

  // 3. ChangeDisplayStreamingParamResponse (1280x720 -> 1920x1080): updated
  //    SetStreamingSessionParamRequest MUST arrive strictly BEFORE ChangeDisplayStreamingParamResponse.
  const size_t ev_base_change = hmd.ReceivedSwitchEvents().size();
  {
    ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse chg;
    chg.set_request_id("req_chg_1");
    common::cvt::ToProto(common::Result::Ok(), chg.mutable_result());
    auto* d = chg.add_streaming_params();
    d->set_display_id("101");
    d->mutable_resolution()->set_width(1920.0F);
    d->mutable_resolution()->set_height(1080.0F);
    d->set_frame_rate(60);
    d->set_bitrate_kbps(30000);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(chg).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() {
    const auto evs = hmd.ReceivedSwitchEvents();
    bool saw_set = false;
    bool saw_chg = false;
    for (size_t i = ev_base_change; i < evs.size(); ++i) {
      if (evs[i].event_type() == "SetStreamingSessionParamRequest") saw_set = true;
      if (evs[i].event_type() == "ChangeDisplayStreamingParamResponse") saw_chg = true;
    }
    return saw_set && saw_chg && daemon.SessionRuntime()->IsMediaReady();
  }));
  {
    const auto evs = hmd.ReceivedSwitchEvents();
    int set_idx = -1;
    int chg_idx = -1;
    ps_rpc::pico_connect::SetStreamingSessionParamRequest set_req;
    for (size_t i = ev_base_change; i < evs.size(); ++i) {
      if (evs[i].event_type() == "SetStreamingSessionParamRequest" && set_idx < 0) {
        set_idx = static_cast<int>(i);
        ASSERT_TRUE(set_req.ParseFromString(evs[i].contents()));
      } else if (evs[i].event_type() == "ChangeDisplayStreamingParamResponse" && chg_idx < 0) {
        chg_idx = static_cast<int>(i);
      }
    }
    ASSERT_GE(set_idx, 0);
    ASSERT_GE(chg_idx, 0);
    EXPECT_LT(set_idx, chg_idx);
    ASSERT_EQ(set_req.session_param().video_streams_size(), 1);
    const auto& vs = set_req.session_param().video_streams(0);
    EXPECT_EQ(vs.render_width(), 1920);
    EXPECT_EQ(vs.render_height(), 1080);
    EXPECT_EQ(vs.effective_width(), 1920);
    EXPECT_EQ(vs.effective_height(), 1080);
    EXPECT_EQ(vs.video_codec_config().width(), 1920);
    EXPECT_EQ(vs.video_codec_config().height(), 1088);
  }

  // 4. HMD StopDisplayStreamingRequest -> empty SetStreamingSessionParamRequest to HMD +
  //    StopDisplayStreamingRequest to app + StopDisplayStreamingResponse(kOk) to HMD.
  const size_t ev_base_stop = hmd.ReceivedSwitchEvents().size();
  const size_t app_ev_base_stop = [&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return app_json_events.size();
  }();
  ASSERT_TRUE(hmd.SendStopDisplayStreaming("req_hmd_stop_1").ok());

  ASSERT_TRUE(WaitUntil([&]() {
    if (daemon.SessionRuntime()->IsActive()) return false;
    const auto evs = hmd.ReceivedSwitchEvents();
    bool saw_empty_set = false;
    bool saw_stop_resp = false;
    for (size_t i = ev_base_stop; i < evs.size(); ++i) {
      if (evs[i].event_type() == "SetStreamingSessionParamRequest") {
        ps_rpc::pico_connect::SetStreamingSessionParamRequest sr;
        if (sr.ParseFromString(evs[i].contents()) && sr.session_param().video_streams_size() == 0) {
          saw_empty_set = true;
        }
      }
      if (evs[i].event_type() == "StopDisplayStreamingResponse") {
        saw_stop_resp = true;
      }
    }
    bool app_saw_stop = false;
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      for (size_t i = app_ev_base_stop; i < app_json_events.size(); ++i) {
        if (app_json_events[i].first == "StopDisplayStreamingRequest") {
          app_saw_stop = true;
        }
      }
    }
    return saw_empty_set && saw_stop_resp && app_saw_stop;
  }));

  // 5. Failure recovery: StartDisplayStreamingResponse with all displays failed rewrites result
  //    to kInvalidStreamingContentParam on HMD and notifies desktop app to stop capture.
  const size_t ev_base_fail = hmd.ReceivedSwitchEvents().size();
  const size_t app_ev_base_fail = [&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return app_json_events.size();
  }();
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse fail_resp;
    fail_resp.set_request_id("req_hmd_fail_1");
    common::cvt::ToProto(common::Result::Ok(), fail_resp.mutable_result());
    auto* d = fail_resp.add_streaming_params();
    d->set_display_id("999");
    common::cvt::ToProto(common::errors::service::kInvalidParam.ToResult(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(fail_resp).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() {
    bool hmd_got_err = false;
    const auto evs = hmd.ReceivedSwitchEvents();
    for (size_t i = ev_base_fail; i < evs.size(); ++i) {
      if (evs[i].event_type() == "StartDisplayStreamingResponse") {
        ps_rpc::pico_connect::StartDisplayStreamingResponse r;
        if (r.ParseFromString(evs[i].contents()) &&
            common::cvt::FromProto(r.result()) ==
                common::errors::service::kInvalidStreamingContentParam) {
          hmd_got_err = true;
        }
      }
    }
    bool app_got_stop = false;
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      for (size_t i = app_ev_base_fail; i < app_json_events.size(); ++i) {
        if (app_json_events[i].first == "StopDisplayStreamingRequest") {
          app_got_stop = true;
        }
      }
    }
    return hmd_got_err && app_got_stop;
  }));
  EXPECT_FALSE(daemon.SessionRuntime()->IsActive());

  app.reset();
  daemon.Stop();
  hmd.Stop();
  EXPECT_FALSE(std::filesystem::exists(pipe_path));
  EXPECT_FALSE(std::filesystem::exists(frame_sock_path));

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 5: Live-HMD 5400x3037@90000fps Normalization, capture_resolution
// Preference & Oversized Frame Safety-Net Downscale (#218)
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, Desktop5400x3037At90000FpsCaptureResolutionAndOversizedFrameClamp) {
  // Strict bounds-checking wrapper mirroring live NVENC/VA-API dimension limits.
  class StrictBoundsEncoder final : public media::video::IVideoEncoder {
   public:
    media::video::EncoderBackendType BackendType() const noexcept override {
      return media::video::EncoderBackendType::kNvenc;
    }
    std::string DeviceName() const override { return "StrictBoundsMockNVENC"; }
    common::Result Initialize(const media::video::VideoEncoderParams& params) override {
      if (params.width > 4096U || params.height > 4096U || params.fps > 240U) {
        return common::errors::engine::kInvalidEncoder.ToResult();
      }
      params_ = params;
      return inner_->Initialize(params);
    }
    std::expected<media::video::EncodedVideoFrame, common::Result> Encode(
        const media::video::RawVideoSurface& input, bool force_idr) override {
      if (input.width == 0U || input.height == 0U || input.width > params_.width ||
          input.height > params_.height) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      return inner_->Encode(input, force_idr);
    }
    void RequestKeyframe() override { inner_->RequestKeyframe(); }
    common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) override {
      return inner_->UpdateBitrate(target_kbps, max_kbps);
    }
    void Shutdown() override { inner_->Shutdown(); }

   private:
    media::video::VideoEncoderParams params_{};
    std::unique_ptr<media::video::IVideoEncoder> inner_ =
        media::video::CreateSoftwareFallbackEncoder();
  };

  const std::string pipe_path = UniqueTempPath("openpico_e2e_clamp", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/false);
  std::atomic<bool> observed_full_range{false};
  cfg.session_config.custom_encoder_factory =
      [&observed_full_range](const media::video::VideoEncoderParams& params) {
        observed_full_range.store(params.full_range, std::memory_order_release);
        return std::make_unique<StrictBoundsEncoder>();
      };

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  ASSERT_TRUE(
      app->InitializeAppInfo(MakeHostAppInfo(), R"({"connect":{"verification":false}})").ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  MockPICOHeadset hmd;
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw_state =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw_state.has_value() && sw_state->IsPrepared();
  }));

  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));

  // 1. Live smoking-gun payload: 5400x3037 @ 90000 (millihertz) -> clamped 3840x2160 (aligned
  //    3840x2176) @ 90 fps so StrictBoundsEncoder (NVENC 4096 limit) initializes cleanly!
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse resp;
    resp.set_request_id("req_5400_1");
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    auto* d = resp.add_streaming_params();
    d->set_display_id("281474976710657");
    d->mutable_resolution()->set_width(5400.0F);
    d->mutable_resolution()->set_height(3037.0F);
    d->set_frame_rate(90000);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(resp).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() {
    return hmd.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));
  {
    const auto lp = daemon.SessionRuntime()->LocalSessionParam();
    ASSERT_EQ(lp.video_streams.size(), 1U);
    const auto& vs = lp.video_streams.front();
    EXPECT_EQ(vs.render_width, 3840);
    EXPECT_EQ(vs.render_height, 2160);
    EXPECT_EQ(vs.effective_width, 3840);
    EXPECT_EQ(vs.effective_height, 2160);
    EXPECT_EQ(vs.video_codec_config.width, 3840);
    EXPECT_EQ(vs.video_codec_config.height, 2176);
    EXPECT_EQ(vs.video_codec_config.fps, 90);
    EXPECT_EQ(daemon.SessionRuntime()->ActiveEncoderDeviceName(), "StrictBoundsMockNVENC");
    EXPECT_TRUE(observed_full_range.load(std::memory_order_acquire));
    EXPECT_EQ(daemon.SessionRuntime()->AbrFloorKbps(),
              server::IsPcWiredLan() ? 30000 : 22000);
  }

  // 2. capture_resolution preference: resolution=5400x3037, capture_resolution=1280x720,
  //    frame_rate=59940 -> selects 1280x720 (aligned 1280x768) @ 60 fps!
  const size_t ev_base = hmd.ReceivedSwitchEvents().size();
  {
    ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse chg;
    chg.set_request_id("req_cap_1");
    common::cvt::ToProto(common::Result::Ok(), chg.mutable_result());
    auto* d = chg.add_streaming_params();
    d->set_display_id("281474976710657");
    d->mutable_resolution()->set_width(5400.0F);
    d->mutable_resolution()->set_height(3037.0F);
    d->mutable_capture_resolution()->set_width(1280.0F);
    d->mutable_capture_resolution()->set_height(720.0F);
    d->set_frame_rate(59940);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(chg).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() {
    const auto evs = hmd.ReceivedSwitchEvents();
    bool saw_chg = false;
    for (size_t i = ev_base; i < evs.size(); ++i) {
      if (evs[i].event_type() == "ChangeDisplayStreamingParamResponse") saw_chg = true;
    }
    return saw_chg && daemon.SessionRuntime()->IsMediaReady() &&
           daemon.SessionRuntime()->LocalSessionParam().video_streams.size() == 1U &&
           daemon.SessionRuntime()->LocalSessionParam().video_streams[0].render_width == 1280;
  }));
  {
    const auto lp = daemon.SessionRuntime()->LocalSessionParam();
    ASSERT_EQ(lp.video_streams.size(), 1U);
    const auto& vs = lp.video_streams.front();
    EXPECT_EQ(vs.render_width, 1280);
    EXPECT_EQ(vs.render_height, 720);
    EXPECT_EQ(vs.video_codec_config.width, 1280);
    EXPECT_EQ(vs.video_codec_config.height, 768);
    EXPECT_EQ(vs.video_codec_config.fps, 60);
  }

  // 3. Oversized incoming BGRA frame (1920x1080 into 1280x768 encoder) must be safely downscaled
  //    to 1280x720 instead of failing StrictBoundsEncoder::Encode()!
  {
    constexpr uint32_t kBigW = 1920U;
    constexpr uint32_t kBigH = 1080U;
    std::vector<uint8_t> big_bgra(static_cast<size_t>(kBigW) * kBigH * 4U, 0x77U);
    media::video::RawVideoSurface surf{};
    surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
    surf.plane_data[0] = big_bgra.data();
    surf.stride[0] = kBigW * 4U;
    surf.width = kBigW;
    surf.height = kBigH;
    surf.timestamp_ns = base::TimestampMs() * 1'000'000LL;
    surf.frame_index = 0U;
    ASSERT_TRUE(daemon.SessionRuntime()->SubmitVideoFrame("281474976710657", surf).ok());
    ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 1U; }));
    EXPECT_TRUE(hmd.ReceivedVideoFrames().front().is_closed_rap);
  }

  app.reset();
  daemon.Stop();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// Helpers for RSI-1 ControlShim Queries, 2-Process openpico-server & ffmpeg
// -----------------------------------------------------------------------------

std::string QueryControlShimLine(const std::string& sock_path, std::string_view cmd) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return {};
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (sock_path.size() >= sizeof(addr.sun_path)) {
    ::close(fd);
    return {};
  }
  std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
  addr.sun_path[sock_path.size()] = '\0';
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }
  std::string wire(cmd);
  if (wire.empty() || wire.back() != '\n') {
    wire.push_back('\n');
  }
  if (::send(fd, wire.data(), wire.size(), MSG_NOSIGNAL) <= 0) {
    ::close(fd);
    return {};
  }
  std::string reply;
  char buf[4096]{};
  while (true) {
    const ssize_t rd = ::recv(fd, buf, sizeof(buf), 0);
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

std::filesystem::path LocateOpenPicoServerBinary() {
  if (const char* env_bin = std::getenv("OPENPICO_SERVER_BIN");
      env_bin != nullptr && env_bin[0] != '\0') {
    std::filesystem::path p(env_bin);
    if (std::filesystem::exists(p)) {
      return p;
    }
  }
  std::error_code ec;
  const auto self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !self_exe.empty()) {
    const auto build_dir = self_exe.parent_path().parent_path();
    const auto candidate = build_dir / "daemons" / "server" / "openpico-server";
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
    const auto sibling = self_exe.parent_path() / "openpico-server";
    if (std::filesystem::exists(sibling, ec)) {
      return sibling;
    }
  }
  return {};
}

bool RunningUnderSanitizer() noexcept {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
  return true;
#else
  return false;
#endif
#else
  return false;
#endif
}

bool HasWorkingHardwareH264Encoder() {
  if (RunningUnderSanitizer()) {
    return false;
  }
  media::video::VideoEncoderParams probe{};
  probe.codec = common::VideoCodecType::kH264;
  probe.bit_depth = common::VideoBitDepth::k8Bit;
  probe.width = 640U;
  probe.height = 384U;
  probe.fps = 60U;
  probe.target_kbps = 15000U;
  probe.low_latency = true;
  probe.allow_software_fallback = false;
  auto enc = media::video::CreateBestEncoder(probe);
  if (!enc) {
    return false;
  }
  const auto backend = enc->BackendType();
  enc->Shutdown();
  return backend != media::video::EncoderBackendType::kSoftware;
}

int RunProcessAndWait(const std::vector<std::string>& argv) {
  if (argv.empty()) {
    return -1;
  }
  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1U);
  for (const auto& s : argv) {
    c_argv.push_back(const_cast<char*>(s.c_str()));
  }
  c_argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    return -1;
  }
  if (pid == 0) {
    ::execv(c_argv[0], c_argv.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      return -1;
    }
  }
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  return -1;
}

// -----------------------------------------------------------------------------
// E2E Test 6: RSI-1 Reconfigure In-Place, Wi-Fi Bitrate Cap & Auto-ABR,
// Periodic Desktop Telemetry, External Device List Sync, UnConnect Broadcast,
// Manual IP Connect & Input Forwarding (#238 + #252)
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, Rsi1ReconfigureAbrStatsDeviceListManualIpAndBroadcast) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_rsi1", ".sock");
  const std::string shim_path = UniqueTempPath("openpico_e2e_rsi1_shim", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/true);
  cfg.control_shim_path = shim_path;
  cfg.desktop_stats_interval_ms = 100U;

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::vector<std::pair<std::string, std::string>> json_events;
  std::optional<client::MotionEventData> recv_motion;
  std::optional<int32_t> recv_vkbd_state;

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_json_event = [&](std::string_view event_type, std::string_view payload_json) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    json_events.emplace_back(std::string(event_type), std::string(payload_json));
  };
  ext_cbs.on_motion_event = [&](const client::MotionEventData& ev) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    recv_motion = ev;
  };
  ext_cbs.on_toggle_virtual_keyboard = [&](int32_t state) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    recv_vkbd_state = state;
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  const std::string init_cfg =
      R"({"connect":{"verification":false},"game":{"autoBitrate":true},)"
      R"("audio":{"output":"hmd","mic":true,"micVolume":60}})";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), init_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // 1. DynamicCommandEvent {"action":"connect_manual_ip"} initiates outbound TCP3 directly!
  MockPICOHeadsetConfig hmd1_cfg{};
  hmd1_cfg.service_id = "hmd_m1_" + protocol::GenerateRandomId(4U);
  hmd1_cfg.device_id = "pico_manual_ip_hmd";
  hmd1_cfg.device_name = "PICO 4 Ultra Manual";
  MockPICOHeadset hmd(hmd1_cfg);
  ASSERT_TRUE(hmd.Start());
  {
    ps_rpc::pico_connect::DynamicCommandEvent dyn;
    nlohmann::json cmd = {
        {"action", "connect_manual_ip"},
        {"ip", "127.0.0.1:" + std::to_string(hmd.BoundTcpPort())},
    };
    dyn.set_command(cmd.dump());
    ASSERT_TRUE(app->SendProtoEvent(dyn).ok());
  }

  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw.has_value() && sw->IsPrepared();
  }));

  // 2. Verify UpdateExternalDeviceListEvent (ADD) arrived on PICOConnectExternal (P0-6).
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    for (const auto& [et, body] : json_events) {
      if (et == "UpdateExternalDeviceListEvent" &&
          body.find("pico_manual_ip_hmd") != std::string::npos) {
        return true;
      }
    }
    return false;
  }));

  // 3. UnConnectJsonCommandEvent MUST reach prepared peers even while idle (P1-1 #4a)!
  ASSERT_TRUE(app->SendJsonEvent("UnConnectJsonCommandEvent", R"({"ping":"idle_probe"})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    for (const auto& ev : hmd.ReceivedSwitchEvents()) {
      if (ev.event_type() == "UnConnectJsonCommandEvent") {
        auto parsed =
            protocol::ParseEventMessage<ps_rpc::pico_connect::UnConnectJsonCommandEvent>(ev);
        if (parsed.has_value() && parsed->command_msg() == R"({"ping":"idle_probe"})") {
          return true;
        }
      }
    }
    return false;
  }));

  // Pair & connect HMD.
  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));

  // 4. Start desktop streaming with Wi-Fi 204800 kbps -> clamped to 80000 kbps & ABR active!
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse resp;
    resp.set_request_id("req_rsi1_start");
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    auto* d = resp.add_streaming_params();
    d->set_display_id("281474976710657");
    d->mutable_resolution()->set_width(1280.0F);
    d->mutable_resolution()->set_height(720.0F);
    d->set_frame_rate(60);
    d->set_bitrate_kbps(204800);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(resp).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() {
    return hmd.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));

  const int32_t expected_wifi_cap =
      server::IsPcWiredLan() ? static_cast<int32_t>(server::kMaxWifiDesktopBitrateKbps)
                             : static_cast<int32_t>(server::kMaxDualWifiDesktopBitrateKbps);

  const auto lp_before = daemon.SessionRuntime()->LocalSessionParam();
  ASSERT_EQ(lp_before.video_streams.size(), 1U);
  EXPECT_EQ(lp_before.video_streams[0].video_codec_config.bitrate_kbps, expected_wifi_cap);
  EXPECT_TRUE(daemon.SessionRuntime()->IsAbrEnabled());
  EXPECT_EQ(daemon.SessionRuntime()->AbrCeilingKbps(), expected_wifi_cap);
  ASSERT_EQ(lp_before.audio_streams.size(), 2U);
  ASSERT_EQ(lp_before.event_streams.size(), 1U);
  ASSERT_TRUE(lp_before.has_udp_probe);
  const uint32_t aud0_ch_before = lp_before.audio_streams[0].connection_config.channel;
  const uint32_t aud1_ch_before = lp_before.audio_streams[1].connection_config.channel;
  const uint32_t evt_ch_before = lp_before.event_streams[0].connection_config.channel;
  const uint32_t udp_port_before = lp_before.udp_probe.port;
  const uint64_t udp_nonce_before = lp_before.udp_probe.nonce;

  // Verify single-stage mic gain: backend has 0.6f, AudioReceiveStream stays unity 1.0f (#256)!
  EXPECT_NEAR(audio_backend->AppliedMicVolume(), 0.6F, 1e-3F);
  ASSERT_NE(daemon.SessionRuntime()->AudioReceiver(), nullptr);
  EXPECT_NEAR(daemon.SessionRuntime()->AudioReceiver()->MicVolume(), 1.0F, 1e-4F);

  // 5. Submit frames & verify periodic UpdateDesktopStreamingStatisticsEvent (P0-5).
  std::vector<uint8_t> bgra(1280U * 720U * 4U, 0x66U);
  for (uint32_t f = 0U; f < 3U; ++f) {
    media::video::RawVideoSurface surf{};
    surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
    surf.plane_data[0] = bgra.data();
    surf.stride[0] = 1280U * 4U;
    surf.width = 1280U;
    surf.height = 720U;
    surf.timestamp_ns = base::TimestampMs() * 1'000'000LL;
    surf.frame_index = f;
    ASSERT_TRUE(daemon.SessionRuntime()->SubmitVideoFrame("281474976710657", surf).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    for (const auto& [et, body] : json_events) {
      if (et == "UpdateDesktopStreamingStatisticsEvent") {
        const auto j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded() && !j.value("gpu_device_type", "").empty() &&
            j.contains("video_stream_stats") && j["video_stream_stats"].is_array() &&
            !j["video_stream_stats"].empty()) {
          return true;
        }
      }
    }
    return false;
  }));

  // 5b. HMD-sent UpdateDesktopStreamingStatisticsEvent with empty gpu_device_type is enriched.
  const size_t stats_base = [&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return json_events.size();
  }();
  {
    ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent hmd_stats;
    hmd_stats.set_bitrate_kbps(42000);
    hmd_stats.set_frame_rate(60);
    hmd_stats.set_decode_time_cost(4);
    hmd_stats.set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
    ASSERT_TRUE(hmd.SendSwitchProto(hmd_stats).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    for (size_t i = stats_base; i < json_events.size(); ++i) {
      if (json_events[i].first == "UpdateDesktopStreamingStatisticsEvent") {
        const auto j = nlohmann::json::parse(json_events[i].second, nullptr, false);
        if (!j.is_discarded() && j.value("decode_time_cost", "") == "4" &&
            !j.value("gpu_device_type", "").empty()) {
          return true;
        }
      }
    }
    return false;
  }));

  // 6. ChangeDisplayStreamingParamResponse MUST preserve audio, EventStream & UDP probe (P1-1)!
  const size_t ev_base_chg = hmd.ReceivedSwitchEvents().size();
  {
    ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse chg;
    chg.set_request_id("req_rsi1_chg");
    common::cvt::ToProto(common::Result::Ok(), chg.mutable_result());
    auto* d = chg.add_streaming_params();
    d->set_display_id("281474976710657");
    d->mutable_resolution()->set_width(1920.0F);
    d->mutable_resolution()->set_height(1080.0F);
    d->set_frame_rate(90000);
    d->set_bitrate_kbps(120000);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(chg).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() {
    const auto evs = hmd.ReceivedSwitchEvents();
    bool saw_chg = false;
    for (size_t i = ev_base_chg; i < evs.size(); ++i) {
      if (evs[i].event_type() == "ChangeDisplayStreamingParamResponse") saw_chg = true;
    }
    return saw_chg && daemon.SessionRuntime()->IsMediaReady() &&
           daemon.SessionRuntime()->LocalSessionParam().video_streams[0].render_width == 1920;
  }));
  {
    const auto lp_after = daemon.SessionRuntime()->LocalSessionParam();
    ASSERT_EQ(lp_after.video_streams.size(), 1U);
    EXPECT_EQ(lp_after.video_streams[0].video_codec_config.bitrate_kbps, expected_wifi_cap);
    EXPECT_EQ(lp_after.video_streams[0].video_codec_config.fps, 90);
    ASSERT_EQ(lp_after.audio_streams.size(), 2U);
    EXPECT_EQ(lp_after.audio_streams[0].connection_config.channel, aud0_ch_before);
    EXPECT_EQ(lp_after.audio_streams[1].connection_config.channel, aud1_ch_before);
    ASSERT_EQ(lp_after.event_streams.size(), 1U);
    EXPECT_EQ(lp_after.event_streams[0].connection_config.channel, evt_ch_before);
    ASSERT_TRUE(lp_after.has_udp_probe);
    EXPECT_EQ(lp_after.udp_probe.port, udp_port_before);
    EXPECT_EQ(lp_after.udp_probe.nonce, udp_nonce_before);
  }

  // 7. Enriched ControlShim StatusJson while GUI holds primary slot (P0-1).
  {
    const std::string st_str = QueryControlShimLine(shim_path, "status");
    const auto j = nlohmann::json::parse(st_str, nullptr, false);
    ASSERT_FALSE(j.is_discarded());
    EXPECT_TRUE(j.value("primary_client_attached", false));
    EXPECT_EQ(j.value("connect_state", ""), "connected");
    EXPECT_TRUE(j.value("session_active", false));
    EXPECT_TRUE(j.value("abr_enabled", false));
    EXPECT_EQ(j.value("abr_target_kbps", 0), expected_wifi_cap);
    ASSERT_TRUE(j.contains("peers") && j["peers"].is_array());
    ASSERT_EQ(j["peers"].size(), 1U);
    EXPECT_EQ(j["peers"][0].value("device_id", ""), "pico_manual_ip_hmd");
    EXPECT_EQ(j["peers"][0].value("remote_ip", ""), "127.0.0.1");
  }

  // 8. HMD Switch input forwarding (MotionEvent & ToggleVirtualKeyboardEvent, #238 Item 1).
  {
    ps_rpc::pico_connect::MotionEvent mev;
    mev.set_timestamp_ms(123456);
    mev.set_display_id("281474976710657");
    mev.set_action_event(2);
    mev.set_normalized_x(0.45F);
    mev.set_normalized_y(0.55F);
    ASSERT_TRUE(hmd.SendSwitchProto(mev).ok());

    ps_rpc::pico_connect::ToggleVirtualKeyboardEvent vkbd;
    vkbd.set_state(1);
    ASSERT_TRUE(hmd.SendSwitchProto(vkbd).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(cb_mutex);
      return recv_motion.has_value() && recv_vkbd_state.has_value();
    }));
    std::lock_guard<std::mutex> lock(cb_mutex);
    EXPECT_EQ(recv_motion->display_id, "281474976710657");
    EXPECT_NEAR(recv_motion->normalized_x, 0.45F, 1e-4F);
    EXPECT_EQ(*recv_vkbd_state, 1);
  }

  app.reset();
  daemon.Stop();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 7: Real 2-Process openpico-server + PICOConnectExternal +
// DesktopFrameIpcClient + MockPICOHeadset + /usr/bin/ffmpeg 4-Quadrant RGB
// Pixel-Decode Verification (P0-4 + P0-1)
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, TwoProcessOpenPicoServerDesktopStreamingAndFfmpegPixelDecode) {
  const auto server_bin = LocateOpenPicoServerBinary();
  if (server_bin.empty()) {
    GTEST_SKIP() << "openpico-server binary not found alongside test executable";
  }

  const bool use_hw_encoder = HasWorkingHardwareH264Encoder();
  const std::string iso_dir = UniqueTempPath("openpico_2p_rt", "");
  const std::string pipe_path = UniqueTempPath("openpico_2p_ipc", ".sock");
  const std::string shim_path = UniqueTempPath("openpico_2p_shim", ".sock");
  const std::string frame_path = UniqueTempPath("openpico_2p_frm", ".sock");
  std::filesystem::create_directories(iso_dir);

  struct ChildGuard {
    pid_t pid = -1;
    ~ChildGuard() { StopAndWait(); }
    int StopAndWait() {
      if (pid <= 0) {
        return 0;
      }
      (void)::kill(pid, SIGTERM);
      int status = 0;
      const auto deadline = std::chrono::steady_clock::now() + 3000ms;
      while (std::chrono::steady_clock::now() < deadline) {
        const pid_t rc = ::waitpid(pid, &status, WNOHANG);
        if (rc == pid) {
          pid = -1;
          return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        std::this_thread::sleep_for(20ms);
      }
      (void)::kill(pid, SIGKILL);
      (void)::waitpid(pid, &status, 0);
      pid = -1;
      return -1;
    }
  };

  std::vector<std::string> server_argv = {
      server_bin.string(),
      "--pipe-path",
      pipe_path,
      "--control-shim-path",
      shim_path,
      "--frame-socket-path",
      frame_path,
      "--no-usb",
      "--no-mdns",
      "--no-broadcast",
      "--no-pipewire",
      "--log-level",
      "info",
  };
  if (!use_hw_encoder) {
    server_argv.emplace_back("--allow-software-fallback");
  }

  ChildGuard server_proc{};
  {
    std::vector<char*> c_argv;
    c_argv.reserve(server_argv.size() + 1U);
    for (const auto& s : server_argv) {
      c_argv.push_back(const_cast<char*>(s.c_str()));
    }
    c_argv.push_back(nullptr);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      ::setenv("XDG_RUNTIME_DIR", iso_dir.c_str(), 1);
      ::setenv("XDG_CACHE_HOME", iso_dir.c_str(), 1);
      ::setenv("XDG_STATE_HOME", iso_dir.c_str(), 1);
      ::setenv("XDG_CONFIG_HOME", iso_dir.c_str(), 1);
      ::execv(c_argv[0], c_argv.data());
      ::_exit(127);
    }
    server_proc.pid = pid;
  }

  // Wait for real openpico-server process to expose all 3 Unix sockets.
  ASSERT_TRUE(WaitUntil(
      [&]() {
        return std::filesystem::exists(pipe_path) && std::filesystem::exists(shim_path) &&
               std::filesystem::exists(frame_path);
      },
      5000ms));

  // Verify ControlShim responds cleanly before any client connects.
  {
    const auto j = nlohmann::json::parse(QueryControlShimLine(shim_path, "status"), nullptr, false);
    ASSERT_FALSE(j.is_discarded());
    EXPECT_TRUE(j.value("running", false));
    EXPECT_FALSE(j.value("primary_client_attached", true));
  }

  // Attach real PICOConnectExternal to the child openpico-server over LocalStream IPC.
  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::atomic<uint16_t> manual_port{0U};
  std::atomic<bool> daemon_disconnected{false};

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_json_event = [&](std::string_view event_type, std::string_view payload_json) {
    if (event_type == "ManualDetectInfoEvent") {
      const auto j = nlohmann::json::parse(payload_json, nullptr, false);
      if (!j.is_discarded() && j.contains("port") && j["port"].is_number_unsigned()) {
        manual_port.store(static_cast<uint16_t>(j["port"].get<uint32_t>()),
                          std::memory_order_release);
      }
    }
  };
  ext_cbs.on_disconnect = [&](const common::Result& /*reason*/) {
    daemon_disconnected.store(true, std::memory_order_release);
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync(3000ms).ok());
  ASSERT_TRUE(WaitUntil([&]() { return manual_port.load(std::memory_order_acquire) != 0U; }));
  ASSERT_TRUE(
      app->InitializeAppInfo(MakeHostAppInfo(),
                             R"({"connect":{"verification":false},"game":{"autoBitrate":true}})")
          .ok());

  // Connect MockPICOHeadset (capturing raw Annex-B bitstream) via Manual TCP to child daemon.
  MockPICOHeadsetConfig hmd_cfg{};
  hmd_cfg.service_id = "hmd_2p_" + protocol::GenerateRandomId(4U);
  hmd_cfg.device_id = "pico_2proc_hmd_01";
  hmd_cfg.capture_video_bitstream = true;
  MockPICOHeadset hmd(hmd_cfg);
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1",
                                            manual_port.load(std::memory_order_acquire)));
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }, 5000ms));

  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return !hmd.ApplyPermissionResponses().empty(); }));
  ASSERT_TRUE(common::cvt::FromProto(hmd.ApplyPermissionResponses().front().result()).ok());

  common::DeviceInfo host_dev =
      common::cvt::FromProto(hmd.ApplyPermissionResponses().front().device_info());
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(host_dev).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return !hmd.ConnectExternalResponses().empty(); }));

  // Query ControlShim WHILE PICOConnectExternal holds the primary IPC slot (P0-1)!
  ASSERT_TRUE(WaitUntil([&]() {
    const auto j = nlohmann::json::parse(QueryControlShimLine(shim_path, "status"), nullptr, false);
    return !j.is_discarded() && j.value("primary_client_attached", false) &&
           j.value("connect_state", "") == "connected" && j.value("connected_peers", 0U) == 1U;
  }));

  // Start desktop streaming (640x360 -> 64-px aligned 640x384).
  constexpr uint32_t kW = 640U;
  constexpr uint32_t kH = 360U;
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse resp;
    resp.set_request_id("req_2p_stream");
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    auto* d = resp.add_streaming_params();
    d->set_display_id("4294967297");
    d->mutable_resolution()->set_width(static_cast<float>(kW));
    d->mutable_resolution()->set_height(static_cast<float>(kH));
    d->set_frame_rate(60);
    d->set_bitrate_kbps(150000);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(resp).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.SessionParamNegotiated(); }, 5000ms));

  // Build high-contrast 4-quadrant BGRA frame: TL=Red, TR=Green, BL=Blue, BR=Yellow.
  std::vector<uint8_t> quad_bgra(static_cast<size_t>(kW) * kH * 4U, 0U);
  for (uint32_t y = 0U; y < kH; ++y) {
    for (uint32_t x = 0U; x < kW; ++x) {
      uint8_t b = 0U;
      uint8_t g = 0U;
      uint8_t r = 0U;
      if (y < kH / 2U && x < kW / 2U) {
        r = 255U;  // Top-Left: Red
      } else if (y < kH / 2U && x >= kW / 2U) {
        g = 255U;  // Top-Right: Green
      } else if (y >= kH / 2U && x < kW / 2U) {
        b = 255U;  // Bottom-Left: Blue
      } else {
        r = 255U;
        g = 255U;  // Bottom-Right: Yellow
      }
      const size_t off = (static_cast<size_t>(y) * kW + x) * 4U;
      quad_bgra[off + 0U] = b;
      quad_bgra[off + 1U] = g;
      quad_bgra[off + 2U] = r;
      quad_bgra[off + 3U] = 255U;
    }
  }

  // Stream frames over real cross-process DesktopFrameIpcClient -> child openpico-server.
  common::DesktopFrameIpcClientConfig ipc_cfg{};
  ipc_cfg.socket_path = frame_path;
  common::DesktopFrameIpcClient frame_client(ipc_cfg);
  ASSERT_TRUE(frame_client.Connect());

  // Brief wait so child openpico-server processes HMD's SetStreamingSessionParamResponse.
  std::this_thread::sleep_for(80ms);
  const uint64_t t0_ms = static_cast<uint64_t>(base::TimestampMs());
  for (uint64_t f = 0U; f < 8U; ++f) {
    ASSERT_TRUE(frame_client.SubmitBgraFrame(4294967297ULL, t0_ms + f * 16ULL, f, kW, kH, kW * 4U,
                                             quad_bgra));
    std::this_thread::sleep_for(25ms);
  }
  frame_client.Disconnect();

  ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 3U; }, 5000ms));
  const auto rx_frames = hmd.ReceivedVideoFrames();
  ASSERT_GE(rx_frames.size(), 3U);
  EXPECT_TRUE(rx_frames.front().is_closed_rap);
  EXPECT_FALSE(rx_frames.front().bitstream.empty());

  // Verify live telemetry in ControlShim status JSON from the real child process.
  {
    const auto j = nlohmann::json::parse(QueryControlShimLine(shim_path, "status"), nullptr, false);
    ASSERT_FALSE(j.is_discarded());
    EXPECT_TRUE(j.value("session_active", false));
    EXPECT_GE(j.value("frame_ipc_rx_frames", 0ULL), 3ULL);
    EXPECT_TRUE(j.value("abr_enabled", false));
    const int32_t expected_wifi_cap =
        server::IsPcWiredLan() ? static_cast<int32_t>(server::kMaxWifiDesktopBitrateKbps)
                               : static_cast<int32_t>(server::kMaxDualWifiDesktopBitrateKbps);
    EXPECT_EQ(j.value("abr_target_kbps", 0), expected_wifi_cap);
    if (use_hw_encoder) {
      EXPECT_NE(j.value("encoder_backend", ""), "software");
      EXPECT_FALSE(j.value("encoder_device", "").empty());
    }
  }

  // Real /usr/bin/ffmpeg Annex-B -> RGB24 decode asserting non-black 4-quadrant RGB colors!
  if (use_hw_encoder && std::filesystem::exists("/usr/bin/ffmpeg")) {
    const std::string bs_path = UniqueTempPath("openpico_2p_vid", ".h264");
    const std::string rgb_path = UniqueTempPath("openpico_2p_vid", ".rgb");
    {
      std::ofstream ofs(bs_path, std::ios::binary | std::ios::trunc);
      ASSERT_TRUE(ofs.good());
      bool started = false;
      for (const auto& fr : rx_frames) {
        if (!started && !fr.is_closed_rap) {
          continue;
        }
        started = true;
        ofs.write(reinterpret_cast<const char*>(fr.bitstream.data()),
                  static_cast<std::streamsize>(fr.bitstream.size()));
      }
      ASSERT_TRUE(started);
    }

    const int ff_rc = RunProcessAndWait({
        "/usr/bin/ffmpeg",
        "-y",
        "-v",
        "error",
        "-i",
        bs_path,
        "-frames:v",
        "1",
        "-f",
        "rawvideo",
        "-pix_fmt",
        "rgb24",
        rgb_path,
    });
    ASSERT_EQ(ff_rc, 0) << "ffmpeg failed to decode HMD-received Annex-B bitstream";

    std::ifstream ifs(rgb_path, std::ios::binary);
    ASSERT_TRUE(ifs.good());
    std::vector<uint8_t> rgb((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
    ASSERT_GE(rgb.size(), static_cast<size_t>(kW) * kH * 3U);

    auto mean_rgb = [&](uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
      double sr = 0.0;
      double sg = 0.0;
      double sb = 0.0;
      uint64_t cnt = 0U;
      for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
          const size_t idx = (static_cast<size_t>(y) * kW + x) * 3U;
          sr += rgb[idx + 0U];
          sg += rgb[idx + 1U];
          sb += rgb[idx + 2U];
          ++cnt;
        }
      }
      return std::array<double, 3>{sr / static_cast<double>(cnt), sg / static_cast<double>(cnt),
                                   sb / static_cast<double>(cnt)};
    };

    const auto tl = mean_rgb(60U, 260U, 40U, 140U);   // Red
    const auto tr = mean_rgb(380U, 580U, 40U, 140U);  // Green
    const auto bl = mean_rgb(60U, 260U, 220U, 320U);  // Blue
    const auto br = mean_rgb(380U, 580U, 220U, 320U); // Yellow

    EXPECT_GT(tl[0], 160.0);
    EXPECT_LT(tl[1], 80.0);
    EXPECT_LT(tl[2], 80.0);

    EXPECT_GT(tr[1], 160.0);
    EXPECT_LT(tr[0], 80.0);
    EXPECT_LT(tr[2], 80.0);

    EXPECT_GT(bl[2], 160.0);
    EXPECT_LT(bl[0], 80.0);
    EXPECT_LT(bl[1], 80.0);

    EXPECT_GT(br[0], 160.0);
    EXPECT_GT(br[1], 160.0);
    EXPECT_LT(br[2], 80.0);

    std::error_code ff_ec;
    std::filesystem::remove(bs_path, ff_ec);
    std::filesystem::remove(rgb_path, ff_ec);
  }

  // Graceful SIGTERM shutdown: exit 0, client notified, all sockets unlinked.
  const int exit_code = server_proc.StopAndWait();
  EXPECT_EQ(exit_code, 0);
  EXPECT_TRUE(WaitUntil([&]() { return daemon_disconnected.load(std::memory_order_acquire); }));
  EXPECT_FALSE(std::filesystem::exists(pipe_path));
  EXPECT_FALSE(std::filesystem::exists(shim_path));
  EXPECT_FALSE(std::filesystem::exists(frame_path));

  app.reset();
  hmd.Stop();
  std::error_code ec;
  std::filesystem::remove_all(iso_dir, ec);
}

// -----------------------------------------------------------------------------
// E2E Test 8: RSI-2 Mid-Stream Audio Output Route Switching, Live Telemetry
// Decode-Delay Merge + Bitrate vs Limit, HMD Sleep/Wake Skip-Encode & Instant
// IDR Wake, and Live ChangeConfigEvent ABR / Bitrate Updates (#300)
// -----------------------------------------------------------------------------

// Thread-safe IAudioBackend wrapper around NullTestAudioBackend for cross-thread TSan polling.
class ThreadSafeTestAudioBackend final : public media::audio::IAudioBackend {
 public:
  common::Result Initialize() override {
    auto r = inner_.Initialize();
    if (r.ok()) {
      initialized_.store(true, std::memory_order_release);
    }
    return r;
  }
  void Shutdown() override {
    inner_.Shutdown();
    initialized_.store(false, std::memory_order_release);
    capturing_.store(false, std::memory_order_release);
    rendering_.store(false, std::memory_order_release);
  }
  [[nodiscard]] bool IsInitialized() const noexcept override {
    return initialized_.load(std::memory_order_acquire);
  }

  common::Result StartSpeakerCapture(media::audio::AudioOutputRoute route,
                                     media::audio::AudioCaptureCallback cb) override {
    auto r = inner_.StartSpeakerCapture(route, std::move(cb));
    if (r.ok()) {
      active_route_.store(static_cast<uint32_t>(route), std::memory_order_release);
      capturing_.store(route != media::audio::AudioOutputRoute::kPc, std::memory_order_release);
      start_speaker_calls_.fetch_add(1U, std::memory_order_release);
    }
    return r;
  }
  void StopSpeakerCapture() override {
    inner_.StopSpeakerCapture();
    capturing_.store(false, std::memory_order_release);
  }
  [[nodiscard]] bool IsCapturing() const noexcept override {
    return capturing_.load(std::memory_order_acquire);
  }

  common::Result StartVirtualMicrophone(bool set_as_default,
                                        media::audio::AudioRenderCallback cb) override {
    auto r = inner_.StartVirtualMicrophone(set_as_default, std::move(cb));
    if (r.ok()) {
      rendering_.store(true, std::memory_order_release);
    }
    return r;
  }
  void StopVirtualMicrophone() override {
    inner_.StopVirtualMicrophone();
    rendering_.store(false, std::memory_order_release);
  }
  [[nodiscard]] bool IsRendering() const noexcept override {
    return rendering_.load(std::memory_order_acquire);
  }

  void SetMicMute(bool muted) override { inner_.SetMicMute(muted); }
  void SetMicVolume(float volume_0_to_1) override { inner_.SetMicVolume(volume_0_to_1); }

  [[nodiscard]] std::vector<media::audio::AudioDeviceInfo> GetSpeakers() const override {
    return inner_.GetSpeakers();
  }
  [[nodiscard]] std::vector<media::audio::AudioDeviceInfo> GetMicrophones() const override {
    return inner_.GetMicrophones();
  }
  [[nodiscard]] std::string GetDefaultSpeakerId() const override {
    return inner_.GetDefaultSpeakerId();
  }
  [[nodiscard]] std::string GetDefaultMicrophoneId() const override {
    return inner_.GetDefaultMicrophoneId();
  }
  common::Result SetDefaultSpeaker(std::string_view device_id) override {
    return inner_.SetDefaultSpeaker(device_id);
  }
  common::Result SetDefaultMicrophone(std::string_view device_id) override {
    return inner_.SetDefaultMicrophone(device_id);
  }

  void InjectCapturedSamples(std::span<const int16_t> samples) {
    inner_.InjectCapturedSamples(samples);
  }

  [[nodiscard]] media::audio::AudioOutputRoute ActiveCaptureRoute() const noexcept {
    return static_cast<media::audio::AudioOutputRoute>(
        active_route_.load(std::memory_order_acquire));
  }
  [[nodiscard]] uint32_t StartSpeakerCallCount() const noexcept {
    return start_speaker_calls_.load(std::memory_order_acquire);
  }

 private:
  media::audio::NullTestAudioBackend inner_;
  std::atomic<bool> initialized_{false};
  std::atomic<bool> capturing_{false};
  std::atomic<bool> rendering_{false};
  std::atomic<uint32_t> active_route_{static_cast<uint32_t>(media::audio::AudioOutputRoute::kHmd)};
  std::atomic<uint32_t> start_speaker_calls_{0U};
};

TEST(MockPICOHeadsetE2E, Rsi2AudioRouteSwitchDecodeMergeScreenSleepWakeAndLiveConfig) {
  const std::string pipe_path = UniqueTempPath("openpico_e2e_rsi2", ".sock");
  auto audio_backend = std::make_shared<ThreadSafeTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/false);
  cfg.desktop_stats_interval_ms = 100U;

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  std::vector<std::pair<std::string, std::string>> json_events;

  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;

  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  ext_cbs.on_json_event = [&](std::string_view event_type, std::string_view payload_json) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    json_events.emplace_back(std::string(event_type), std::string(payload_json));
  };

  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  const std::string init_cfg =
      R"({"connect":{"verification":false},"game":{"autoBitrate":true},)"
      R"("audio":{"output":"hmd","mic":true,"micVolume":100}})";
  ASSERT_TRUE(app->InitializeAppInfo(MakeHostAppInfo(), init_cfg).ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  MockPICOHeadset hmd;
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto sw =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return sw.has_value() && sw->IsPrepared();
  }));

  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return !hmd.ApplyPermissionResponses().empty(); }));
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return !hmd.ConnectExternalResponses().empty(); }));

  // Start streaming with 204800 kbps on Wi-Fi -> capped to 80000 kbps with ABR active.
  {
    ps_rpc::pico_connect::StartDisplayStreamingResponse resp;
    resp.set_request_id("req_rsi2_start");
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    auto* d = resp.add_streaming_params();
    d->set_display_id("281474976710657");
    d->mutable_resolution()->set_width(640.0F);
    d->mutable_resolution()->set_height(360.0F);
    d->set_frame_rate(60);
    d->set_bitrate_kbps(204800);
    common::cvt::ToProto(common::Result::Ok(), d->mutable_reason());
    ASSERT_TRUE(app->SendProtoEvent(resp).ok());
  }
  ASSERT_TRUE(WaitUntil([&]() {
    return hmd.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));
  ASSERT_TRUE(audio_backend->IsCapturing());
  EXPECT_EQ(audio_backend->ActiveCaptureRoute(), media::audio::AudioOutputRoute::kHmd);

  // 1. Mid-stream audio output route switching: hmd -> pc (stops capture) -> both (resumes &
  //    delivers PCM to HMD without silence!) -> hmd.
  ASSERT_TRUE(app->SetConnectConfig(R"({"audio":{"output":"pc"}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return !audio_backend->IsCapturing() &&
           audio_backend->ActiveCaptureRoute() == media::audio::AudioOutputRoute::kPc;
  }));

  ASSERT_TRUE(app->SetConnectConfig(R"({"audio":{"output":"both"}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return audio_backend->IsCapturing() &&
           audio_backend->ActiveCaptureRoute() == media::audio::AudioOutputRoute::kBoth;
  }));
  {
    const size_t before_audio = hmd.ReceivedAudioPayloads().size();
    std::vector<int16_t> pcm(media::audio::kChunkSamples10Ms, 1234);
    audio_backend->InjectCapturedSamples(pcm);
    ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedAudioPayloads().size() > before_audio; }));
  }

  ASSERT_TRUE(app->SetConnectConfig(R"({"audio":{"output":"hmd"}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return audio_backend->IsCapturing() &&
           audio_backend->ActiveCaptureRoute() == media::audio::AudioOutputRoute::kHmd;
  }));
  {
    const size_t before_audio = hmd.ReceivedAudioPayloads().size();
    std::vector<int16_t> pcm(media::audio::kChunkSamples10Ms, 2345);
    audio_backend->InjectCapturedSamples(pcm);
    ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedAudioPayloads().size() > before_audio; }));
  }

  // 2. Live telemetry accuracy: HMD decode_time_cost cached & preserved across PC 100ms timer
  //    ticks, plus video_stream_stats[].bitrate_kbps carries configured ceiling (80000).
  std::vector<uint8_t> bgra(640U * 360U * 4U, 0x55U);
  auto submit_video = [&](uint32_t idx) {
    media::video::RawVideoSurface surf{};
    surf.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
    surf.plane_data[0] = bgra.data();
    surf.stride[0] = 640U * 4U;
    surf.width = 640U;
    surf.height = 360U;
    surf.timestamp_ns = base::TimestampMs() * 1'000'000LL;
    surf.frame_index = idx;
    return daemon.SessionRuntime()->SubmitVideoFrame("281474976710657", surf);
  };
  ASSERT_TRUE(submit_video(0U).ok());
  ASSERT_TRUE(submit_video(1U).ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() >= 2U; }));

  const size_t ev_before_hmd_stats = [&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return json_events.size();
  }();
  {
    // Send a burst of 4 raw HMD stats events (empty gpu_device_type & empty video_stream_stats):
    // during an active desktop session, daemon MUST cache decode_time_cost and emit ONLY unified
    // steady timer snapshots (ZERO competing partial raw HMD events that cause UI flicker!).
    for (int i = 0; i < 4; ++i) {
      ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent hmd_stats;
      hmd_stats.set_decode_time_cost(7);
      ASSERT_TRUE(hmd.SendSwitchProto(hmd_stats).ok());
    }
  }
  const int32_t expected_wifi_cap =
      server::IsPcWiredLan() ? static_cast<int32_t>(server::kMaxWifiDesktopBitrateKbps)
                             : static_cast<int32_t>(server::kMaxDualWifiDesktopBitrateKbps);
  const std::string expected_cap_str = std::to_string(expected_wifi_cap);
  // Expect at least 2 steady unified PC timer ticks, BOTH preserving decode_time_cost == 7 &
  // ceiling == expected_wifi_cap, and ZERO partial/unmerged snapshots!
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    int matched = 0;
    for (size_t i = ev_before_hmd_stats; i < json_events.size(); ++i) {
      if (json_events[i].first == "UpdateDesktopStreamingStatisticsEvent") {
        const auto j = nlohmann::json::parse(json_events[i].second, nullptr, false);
        if (!j.is_discarded() && j.value("decode_time_cost", "") == "7" &&
            !j.value("gpu_device_type", "").empty() && j.contains("video_stream_stats") &&
            j["video_stream_stats"].is_array() && !j["video_stream_stats"].empty() &&
            j["video_stream_stats"][0].value("bitrate_kbps", "") == expected_cap_str) {
          ++matched;
        }
      }
    }
    return matched >= 2;
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    int total_stats_events = 0;
    for (size_t i = ev_before_hmd_stats; i < json_events.size(); ++i) {
      if (json_events[i].first == "UpdateDesktopStreamingStatisticsEvent") {
        ++total_stats_events;
        const auto j = nlohmann::json::parse(json_events[i].second, nullptr, false);
        ASSERT_FALSE(j.is_discarded());
        EXPECT_FALSE(j.value("gpu_device_type", "").empty());
        ASSERT_TRUE(j.contains("video_stream_stats") && j["video_stream_stats"].is_array() &&
                    !j["video_stream_stats"].empty());
        EXPECT_EQ(j["video_stream_stats"][0].value("bitrate_kbps", ""), expected_cap_str);
      }
    }
    // 4 raw HMD stats events were absorbed (NOT immediately re-emitted), so only steady timer
    // ticks appear (well under 4 raw + 2 timer = 6).
    EXPECT_LT(total_stats_events, 5);
  }
  // Stale decode_time_cost expires cleanly past kHmdDecodeStatsStaleMs.
  {
    const auto stale_proto = daemon.SessionRuntime()->BuildDesktopStreamingStatsProto(
        base::TimestampMs() + server::kHmdDecodeStatsStaleMs + 1000);
    ASSERT_TRUE(stale_proto.has_value());
    EXPECT_EQ(stale_proto->decode_time_cost(), 0);
    ASSERT_EQ(stale_proto->video_stream_stats_size(), 1);
    EXPECT_EQ(stale_proto->video_stream_stats(0).bitrate_kbps(), expected_wifi_cap);
  }

  // 3. HMD sleep/wake: screen OFF pauses video encode (even across ABR ticks); screen ON
  //    resumes and emits an immediate closed-RAP IDR keyframe!
  {
    ps_rpc::pico_connect::ChangeAudioPauseStateEvent sleep_ev;
    sleep_ev.set_pause_flag(true);
    ASSERT_TRUE(hmd.SendSwitchProto(sleep_ev).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      const auto c = daemon.SessionRuntime()->VideoCounters("281474976710657");
      return c.has_value() && c->skip_encode;
    }));
    // Wait > 1 ABR tick (50 ms) to verify RunAbrTick does NOT un-pause sleeping HMD!
    std::this_thread::sleep_for(120ms);
    const auto c_still_asleep = daemon.SessionRuntime()->VideoCounters("281474976710657");
    ASSERT_TRUE(c_still_asleep.has_value());
    EXPECT_TRUE(c_still_asleep->skip_encode);

    const size_t rx_before_sleep_frame = hmd.ReceivedVideoFrames().size();
    const uint64_t dropped_before = c_still_asleep->dropped_skip_encode;
    ASSERT_TRUE(submit_video(2U).ok());
    const auto c_after_drop = daemon.SessionRuntime()->VideoCounters("281474976710657");
    ASSERT_TRUE(c_after_drop.has_value());
    EXPECT_GT(c_after_drop->dropped_skip_encode, dropped_before);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(hmd.ReceivedVideoFrames().size(), rx_before_sleep_frame);

    ps_rpc::pico_connect::ChangeAudioPauseStateEvent wake_ev;
    wake_ev.set_pause_flag(false);
    ASSERT_TRUE(hmd.SendSwitchProto(wake_ev).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      const auto c = daemon.SessionRuntime()->VideoCounters("281474976710657");
      return c.has_value() && !c->skip_encode;
    }));
    ASSERT_TRUE(submit_video(3U).ok());
    ASSERT_TRUE(
        WaitUntil([&]() { return hmd.ReceivedVideoFrames().size() > rx_before_sleep_frame; }));
    const auto wake_frames = hmd.ReceivedVideoFrames();
    EXPECT_TRUE(wake_frames.back().is_keyframe);
    EXPECT_TRUE(wake_frames.back().is_closed_rap);
  }

  // 4. Live ChangeConfigEvent updates desktop bitrate cap & ABR enable/disable mid-stream.
  ASSERT_TRUE(app->SetConnectConfig(R"({"desktop":{"bitrateKbps":45000}})").ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.SessionRuntime()->AbrCeilingKbps() == 45000; }));
  EXPECT_EQ(daemon.SessionRuntime()->LocalSessionParam().video_streams[0].video_codec_config
                .bitrate_kbps,
            45000);
  {
    const auto c = daemon.SessionRuntime()->VideoCounters("281474976710657");
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->current_target_kbps, 45000U);
  }

  ASSERT_TRUE(app->SetConnectConfig(R"({"desktop":{"autoBitrate":false}})").ok());
  ASSERT_TRUE(WaitUntil([&]() { return !daemon.SessionRuntime()->IsAbrEnabled(); }));

  ASSERT_TRUE(app->SetConnectConfig(R"({"desktop":{"autoBitrate":true,"bitrateMbps":60}})").ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.SessionRuntime()->IsAbrEnabled() &&
           daemon.SessionRuntime()->AbrCeilingKbps() == 60000;
  }));

  app.reset();
  daemon.Stop();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

// -----------------------------------------------------------------------------
// Wave 2A E2E Test: Full VR Tracking Pipeline (HandGestureEngine + EyeTrackingProcessor +
// SteamVrIpcServer + Real Loopback UDP VRCFT OSC + Driver Haptics -> HMD EventStream +
// SteamVR RPC Lifecycle + protocol_generation)
// -----------------------------------------------------------------------------

TEST(MockPICOHeadsetE2E, VrTrackingHandEyeVrcftOscHapticsAndSteamVrLifecycle) {
  // Bind real loopback UDP receiver socket for VRCFT OSC datagrams.
  base::UniqueFd osc_rx_fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(osc_rx_fd.Valid());
  sockaddr_in osc_addr{};
  osc_addr.sin_family = AF_INET;
  osc_addr.sin_port = 0;
  ::inet_pton(AF_INET, "127.0.0.1", &osc_addr.sin_addr);
  ASSERT_EQ(
      ::bind(osc_rx_fd.Get(), reinterpret_cast<const sockaddr*>(&osc_addr), sizeof(osc_addr)), 0);
  socklen_t osc_addr_len = sizeof(osc_addr);
  ASSERT_EQ(::getsockname(osc_rx_fd.Get(), reinterpret_cast<sockaddr*>(&osc_addr), &osc_addr_len),
            0);
  const uint16_t osc_rx_port = ntohs(osc_addr.sin_port);
  ASSERT_GT(osc_rx_port, 0U);

  const std::string pipe_path = UniqueTempPath("openpico_e2e_vr_pipe", ".sock");
  const std::string svr_sock = UniqueTempPath("openpico_e2e_vr_svr", ".sock");
  auto audio_backend = std::make_shared<media::audio::NullTestAudioBackend>();
  auto cfg = MakeE2eDaemonConfig(pipe_path, audio_backend, nullptr,
                                 /*enable_manual=*/true, /*enable_udp_probe=*/false);
  cfg.vr_config.enable_steamvr_ipc = true;
  cfg.vr_config.steamvr_socket_path = svr_sock;
  cfg.vr_config.enable_vrcft_osc = true;
  cfg.vr_config.vrcft_osc_config.target_host = "127.0.0.1";
  cfg.vr_config.vrcft_osc_config.target_port = osc_rx_port;
  cfg.vr_config.vrcft_osc_config.oscquery_http_port = 0U;
  cfg.vr_config.vrcft_osc_config.delta_epsilon = 0.005F;
  cfg.vr_config.vrcft_osc_config.max_send_hz = 120U;
  cfg.vr_config.vrcft_osc_config.use_bundles = true;

  server::StreamingServiceDaemon daemon(cfg);
  ASSERT_TRUE(daemon.Start().ok());

  // Connect SteamVR driver IPC client before headset connects.
  vr::SteamVrIpcClient driver(svr_sock);
  ASSERT_TRUE(driver.Connect());
  vr::SteamVrClientHello hello{};
  hello.pid = static_cast<uint32_t>(::getpid());
  std::strncpy(hello.driver_version, "2.0.0", sizeof(hello.driver_version) - 1U);
  ASSERT_TRUE(driver.SendHello(hello));
  ASSERT_TRUE(WaitUntil([&]() {
    return daemon.CurrentSteamVrState() == ps_rpc::pico_connect::kSteamVRStateConnected;
  }));

  // Attach primary local PICOConnectExternal client and initialize connect config.
  std::mutex cb_mutex;
  std::optional<client::WirelessConfirmRequest> confirm_req;
  client::PicoConnectExternalConfig ext_cfg{};
  ext_cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  ext_cfg.client_config.endpoint_host = pipe_path;
  client::PicoConnectExternalCallbacks ext_cbs{};
  ext_cbs.on_wireless_confirm_request = [&](const client::WirelessConfirmRequest& req) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    confirm_req = req;
  };
  auto app = client::PICOConnectExternal::Create(ext_cfg, ext_cbs);
  ASSERT_TRUE(app->ConnectToServiceSync().ok());
  ASSERT_TRUE(
      app->InitializeAppInfo(MakeHostAppInfo(), R"({"connect":{"verification":false}})").ok());
  ASSERT_TRUE(WaitUntil([&]() { return daemon.PeerManager()->IsConnectClientInitialized(); }));

  // Connect MockPICOHeadset ("PICO Space Pro", service_version 2.5.6.7 -> v20.6).
  MockPICOHeadsetConfig hmd_cfg{};
  hmd_cfg.service_id = "hmd_" + protocol::GenerateRandomId(8U);
  hmd_cfg.device_id = "swan_vr_e2e_01";
  hmd_cfg.device_name = "PICO Space Pro";
  MockPICOHeadset hmd(hmd_cfg);
  ASSERT_TRUE(hmd.Start());
  ASSERT_TRUE(hmd.SendManualTcpAnnouncement("127.0.0.1", daemon.ManualDetectPort()));
  ASSERT_TRUE(WaitUntil([&]() { return hmd.IsPeerConnected() && hmd.IsSwitchPrepared(); }));
  ASSERT_TRUE(WaitUntil([&]() {
    auto peers = daemon.PeerManager()->ConnectedPeers();
    if (peers.empty()) return false;
    auto st =
        daemon.PeerManager()->PicoConnectSwitch()->GetPeerState(peers.front()->ConnectionId());
    return st.has_value() && st->IsPrepared();
  }));

  // Pair & start an active streaming session so EventStream 0x20C9 is negotiated.
  ASSERT_TRUE(hmd.SendApplyConnectPermission("").ok());
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ApplyPermissionResponses().size() >= 1U; }));
  ASSERT_TRUE(hmd.SendConnectToExternalDevice(cfg.peer_config.local_device_info).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(cb_mutex);
    return confirm_req.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(app->RespondWirelessConfirm(confirm_req->hmd_device_info,
                                            confirm_req->external_device_info,
                                            confirm_req->connection_type, true)
                    .ok());
  }
  ASSERT_TRUE(WaitUntil([&]() { return hmd.ConnectExternalResponses().size() >= 1U; }));

  {
    const auto status_j = nlohmann::json::parse(daemon.StatusJson());
    EXPECT_EQ(status_j["vr"]["protocol_generation"].get<std::string>(), "v20.6");
    EXPECT_TRUE(status_j["vr"]["steamvr_ipc_connected"].get<bool>());
    EXPECT_TRUE(status_j["vr"]["vrcft_osc_enabled"].get<bool>());
    EXPECT_EQ(status_j["vr"]["vrcft_osc_port"].get<int>(), static_cast<int>(osc_rx_port));
  }

  client::DesktopDisplayStreamParam disp_param{};
  disp_param.display_id = "display_0";
  disp_param.width = 320.0F;
  disp_param.height = 180.0F;
  disp_param.scale = 1.0;
  disp_param.frame_rate = 60;
  disp_param.bitrate_kbps = 15000;
  std::vector<client::DesktopDisplayStreamParam> disp_list{disp_param};
  ASSERT_TRUE(app->StartDesktopStreaming("vr_es_sess", disp_list).ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return hmd.SessionParamNegotiated() && daemon.SessionRuntime()->IsMediaReady();
  }));

  // 1. SteamVR RPC lifecycle from HMD over "PICOConnect" Switch.
  {
    ps_rpc::pico_connect::InitializeSteamVRDriverRequest init_req;
    init_req.set_request_id("hmd_init_1");
    init_req.mutable_hmd_device_info()->set_device_name("PICO Space Pro");
    init_req.set_width(2800);
    init_req.set_height(2588);
    init_req.set_frame_rate(90);
    ASSERT_TRUE(hmd.SendSwitchProto(init_req).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "InitializeSteamVRDriverResponse") return true;
      }
      return false;
    }));

    ps_rpc::pico_connect::StartSteamVRDriverRequest start_req;
    start_req.set_request_id("hmd_start_1");
    start_req.set_connect_type(ps_rpc::kConnectionTcp);
    ASSERT_TRUE(hmd.SendSwitchProto(start_req).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      bool saw_resp = false;
      bool saw_state = false;
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "StartSteamVRDriverResponse") saw_resp = true;
        if (ev.event_type() == "UpdateSteamVRStateEvent") {
          auto p = protocol::ParseEventMessage<ps_rpc::pico_connect::UpdateSteamVRStateEvent>(ev);
          if (p.has_value() && p->steamvr_state() == ps_rpc::pico_connect::kSteamVRStateStreaming) {
            saw_state = true;
          }
        }
      }
      return saw_resp && saw_state;
    }));
  }

  // 2. Apply DevicePoseAdjustmentEvent, FOV & IPD changes from HMD.
  {
    ps_rpc::pico_connect::DevicePoseAdjustmentEvent adj_ev;
    auto* a = adj_ev.add_data_arr();
    a->set_device_type(ps_rpc::kDeviceTypeHead);
    a->set_x(0.05);
    a->set_y(0.10);
    a->set_z(-0.02);
    ASSERT_TRUE(hmd.SendSwitchProto(adj_ev).ok());

    ps_rpc::IpdChangedEvent ipd_ev;
    ipd_ev.set_ipd(65.0F);  // millimeters -> auto-converted to 0.065 m
    ASSERT_TRUE(hmd.SendEventStreamProto(ipd_ev).ok());

    ps_rpc::FovChangedEvent fov_ev;
    auto* lf = fov_ev.add_fov_infos();
    lf->set_eye_side(ps_rpc::kSideLeft);
    lf->set_left(-1.20F);
    lf->set_right(1.00F);
    lf->set_up(-1.12F);
    lf->set_down(1.12F);
    ASSERT_TRUE(hmd.SendEventStreamProto(fov_ev).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.HasConfig() && std::fabs(driver.LatestConfig().ipd_meters - 0.065F) < 1e-4F &&
             std::fabs(driver.LatestConfig().left_fov.left - (-1.20F)) < 1e-4F;
    }));
  }

  // 3. Send HMD DevicePoseEvent + ControllerButtonEvent + HandJointLocationsEvent (left palm-up
  //    steady pinch -> trigger click + menu gesture) + EyeTrackingDataEvent +
  //    FacialSimulationDataEvent over real EventStream 0x20C9!
  {
    ps_rpc::DevicePoseEvent pose_ev;
    pose_ev.set_timestamp_ns(1'000'000'000LL);
    auto* hmd_p = pose_ev.add_pose_arr();
    hmd_p->set_device_type(ps_rpc::kDeviceTypeHead);
    hmd_p->set_active(true);
    hmd_p->set_location_flags(vr::kJointPoseValidMask);
    hmd_p->mutable_position()->set_x(0.10F);
    hmd_p->mutable_position()->set_y(1.60F);
    hmd_p->mutable_position()->set_z(-0.20F);
    hmd_p->mutable_rotation()->set_w(1.0F);
    ASSERT_TRUE(hmd.SendEventStreamProto(pose_ev).ok());

    ps_rpc::ControllerButtonEvent btn_ev;
    btn_ev.set_timestamp_ms(1000);
    btn_ev.set_hand_side(ps_rpc::kSideRight);
    btn_ev.set_active(true);
    btn_ev.set_state(vr::kVrButtonAX | vr::kVrButtonTriggerClick);
    btn_ev.set_trigger_value(0.95F);
    btn_ev.set_grip_value(0.40F);
    btn_ev.set_joystick_x(0.25F);
    btn_ev.set_joystick_y(-0.50F);
    ASSERT_TRUE(hmd.SendEventStreamProto(btn_ev).ok());

    // Left bare hand: palm-up (180 deg around X -> quat (1, 0, 0, 0)) + strong index pinch!
    ps_rpc::HandJointLocationsEvent hand_ev;
    auto* lh = hand_ev.add_hand_joints();
    lh->set_side_type(ps_rpc::kSideLeft);
    lh->set_timestamp_ns(1'011'111'111LL);
    lh->set_is_active(true);
    for (size_t i = 0U; i < static_cast<size_t>(vr::HandJointIndex::kPicoJointCount); ++i) {
      auto* j = lh->add_joint_locations();
      j->set_location_flags(vr::kJointPoseValidMask);
      j->mutable_pose()->mutable_position()->set_x(-0.25F);
      j->mutable_pose()->mutable_position()->set_y(1.25F);
      j->mutable_pose()->mutable_position()->set_z(-0.40F);
      j->mutable_pose()->mutable_orientation()->set_x(1.0F);
      j->mutable_pose()->mutable_orientation()->set_w(0.0F);
      j->set_radius(0.01F);
    }
    auto* aim = lh->mutable_aim_state();
    aim->set_status(vr::kHandAimComputedBit | vr::kHandAimValidBit);
    aim->mutable_aim_pose()->mutable_position()->set_x(-0.25F);
    aim->mutable_aim_pose()->mutable_position()->set_y(1.25F);
    aim->mutable_aim_pose()->mutable_position()->set_z(-0.40F);
    aim->mutable_aim_pose()->mutable_orientation()->set_w(1.0F);
    aim->set_pinch_strength_index(0.92F);
    aim->set_click_strength(0.92F);
    ASSERT_TRUE(hmd.SendEventStreamProto(hand_ev).ok());

    // EyeTrackingDataEvent -> SteamVR gaze + VRCFT OSC eye parameters.
    ps_rpc::EyeTrackingDataEvent eye_ev;
    eye_ev.set_timestamp_ns(1'022'222'222LL);
    eye_ev.set_et_pico_available(true);
    auto* pico_et = eye_ev.mutable_et_pico();
    pico_et->set_left_eye_pose_status(1);
    pico_et->set_right_eye_pose_status(1);
    pico_et->set_combined_eye_pose_status(1);
    pico_et->mutable_left_eye_gaze_vector()->set_x(0.30F);
    pico_et->mutable_left_eye_gaze_vector()->set_y(0.15F);
    pico_et->mutable_left_eye_gaze_vector()->set_z(-1.0F);
    pico_et->mutable_right_eye_gaze_vector()->set_x(0.30F);
    pico_et->mutable_right_eye_gaze_vector()->set_y(0.15F);
    pico_et->mutable_right_eye_gaze_vector()->set_z(-1.0F);
    pico_et->mutable_combined_eye_gaze_vector()->set_x(0.30F);
    pico_et->mutable_combined_eye_gaze_vector()->set_y(0.15F);
    pico_et->mutable_combined_eye_gaze_vector()->set_z(-1.0F);
    pico_et->set_left_eye_openness(0.90F);
    pico_et->set_right_eye_openness(0.90F);
    ASSERT_TRUE(hmd.SendEventStreamProto(eye_ev).ok());

    // FacialSimulationDataEvent (52 blendshapes) -> VRCFT OSC avatar parameters.
    ps_rpc::FacialSimulationDataEvent face_ev;
    face_ev.set_timestamp_ns(1'033'333'333LL);
    face_ev.set_is_active(true);
    face_ev.set_upper_face_data_valid(true);
    face_ev.set_lower_face_data_valid(true);
    for (size_t i = 0U; i < static_cast<size_t>(vr::PicoFaceBlendShape::kCount); ++i) {
      face_ev.add_face_expression_weight(0.0F);
    }
    face_ev.set_face_expression_weight(static_cast<int>(vr::PicoFaceBlendShape::kJawOpen), 0.78F);
    face_ev.set_face_expression_weight(static_cast<int>(vr::PicoFaceBlendShape::kTongueOut), 0.65F);
    ASSERT_TRUE(hmd.SendEventStreamProto(face_ev).ok());

    // Verify SteamVrIpcClient receives adjusted HMD pose, controller buttons, filtered hand
    // gestures (click + palm-up menu), and smoothed eye gaze!
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      if (!driver.HasTracking()) return false;
      const auto t = driver.LatestTracking();
      return t.hmd.pose_valid != 0U && t.eye_gaze_valid != 0U &&
             t.left_hand_emulation.pose.pose_valid != 0U &&
             (t.right_controller.buttons_mask & vr::kVrButtonAX) != 0U;
    }));
    const auto snap = driver.LatestTracking();
    // HMD pose includes DevicePoseAdjustment (+0.05, +0.10, -0.02).
    EXPECT_NEAR(snap.hmd.pos[0], 0.15F, 1e-3F);
    EXPECT_NEAR(snap.hmd.pos[1], 1.70F, 1e-3F);
    EXPECT_NEAR(snap.hmd.pos[2], -0.22F, 1e-3F);
    EXPECT_NEAR(snap.right_controller.trigger_value, 0.95F, 1e-3F);
    EXPECT_NEAR(snap.right_controller.joystick_x, 0.25F, 1e-3F);
    EXPECT_EQ(snap.left_hand_emulation.is_hand_emulated, 1U);
    EXPECT_NE(snap.left_hand_emulation.buttons_mask & vr::kVrButtonTriggerClick, 0U);
    EXPECT_NE(snap.left_hand_emulation.buttons_mask & vr::kVrButtonMenu, 0U);
    EXPECT_NEAR(snap.eye_gaze_x, 0.30F, 0.05F);
    EXPECT_NEAR(snap.eye_gaze_y, 0.15F, 0.05F);

    // Verify real loopback UDP socket receives VRCFT OSC packets for BOTH eye & face params!
    bool got_eye_x = false;
    bool got_jaw_open = false;
    bool got_tongue_out = false;
    std::array<uint8_t, 4096> udp_buf{};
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
          if (m.arguments.empty()) continue;
          const auto* fv = std::get_if<float>(&m.arguments[0]);
          if (fv == nullptr) continue;
          if (m.address == "/avatar/parameters/FT/v2/EyeLeftX" && *fv > 0.1F) {
            got_eye_x = true;
          } else if (m.address == "/avatar/parameters/FT/v2/JawOpen" &&
                     std::fabs(*fv - 0.78F) < 1e-3F) {
            got_jaw_open = true;
          } else if (m.address == "/avatar/parameters/FT/v2/TongueOut" &&
                     std::fabs(*fv - 0.65F) < 1e-3F) {
            got_tongue_out = true;
          }
        }
      }
      return got_eye_x && got_jaw_open && got_tongue_out;
    }));
  }

  // 4. Driver haptic vibration -> HMD receives ControllerVibrationEvent over EventStream 0x20C9!
  {
    vr::SteamVrHapticEvent haptic{};
    haptic.side = 1U;  // right controller
    haptic.amplitude = 0.75F;
    haptic.duration_sec = 0.12F;
    haptic.frequency_hz = 180.0F;
    ASSERT_TRUE(driver.SendHaptic(haptic));

    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedEventStreamEvents()) {
        if (ev.event_type() == "ControllerVibrationEvent") {
          return true;
        }
      }
      return false;
    }));

    bool verified_vib = false;
    for (const auto& ev : hmd.ReceivedEventStreamEvents()) {
      if (ev.event_type() == "ControllerVibrationEvent") {
        auto parsed = protocol::ParseEventMessage<ps_rpc::ControllerVibrationEvent>(ev);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->side_type(), ps_rpc::kSideRight);
        EXPECT_NEAR(parsed->amplitude(), 0.75F, 1e-4F);
        EXPECT_NEAR(parsed->duration(), 0.12F, 1e-4F);
        EXPECT_NEAR(parsed->frequency(), 180.0F, 1e-2F);
        verified_vib = true;
      }
    }
    EXPECT_TRUE(verified_vib);
  }

  // 5. ViewLocationsEvent (left + right view poses) updates HMD midpoint pose cleanly.
  {
    const uint64_t seq_before = driver.LatestTracking().sequence;
    ps_rpc::ViewLocationsEvent view_ev;
    view_ev.set_timestamp_ns(1'044'444'444LL);
    auto* lv = view_ev.add_pose_arr();
    lv->set_device_type(ps_rpc::kDeviceTypeView);
    lv->set_hand_side(ps_rpc::kSideLeft);
    lv->set_active(true);
    lv->set_location_flags(vr::kJointPoseValidMask);
    lv->mutable_position()->set_x(-0.032F);
    lv->mutable_position()->set_y(1.65F);
    lv->mutable_position()->set_z(-0.10F);
    lv->mutable_rotation()->set_w(1.0F);
    auto* rv = view_ev.add_pose_arr();
    rv->set_device_type(ps_rpc::kDeviceTypeView);
    rv->set_hand_side(ps_rpc::kSideRight);
    rv->set_active(true);
    rv->set_location_flags(vr::kJointPoseValidMask);
    rv->mutable_position()->set_x(0.032F);
    rv->mutable_position()->set_y(1.65F);
    rv->mutable_position()->set_z(-0.10F);
    rv->mutable_rotation()->set_w(1.0F);
    ASSERT_TRUE(hmd.SendSwitchProto(view_ev).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      return driver.HasTracking() && driver.LatestTracking().sequence > seq_before;
    }));
    const auto vsnap = driver.LatestTracking();
    EXPECT_NEAR(vsnap.hmd.pos[0], 0.0F, 1e-3F);
    EXPECT_NEAR(vsnap.hmd.pos[1], 1.65F, 1e-3F);
    EXPECT_NEAR(vsnap.hmd.pos[2], -0.10F, 1e-3F);
  }

  // 6. Adversarial wire VR payloads (NaN/Inf, >31 hand joints, >128 face weights, negative
  //    SteamVR RPC dims) over real EventStream & Switch must never crash or propagate NaN.
  {
    const float kNaN = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();
    const uint64_t seq_before = driver.LatestTracking().sequence;

    ps_rpc::HandJointLocationsEvent bad_hand;
    auto* lh = bad_hand.add_hand_joints();
    lh->set_side_type(ps_rpc::kSideLeft);
    lh->set_timestamp_ns(1'055'555'555LL);
    lh->set_is_active(true);
    for (int i = 0; i < 64; ++i) {
      auto* j = lh->add_joint_locations();
      j->set_location_flags(vr::kJointPoseValidMask);
      j->mutable_pose()->mutable_position()->set_x(kNaN);
      j->mutable_pose()->mutable_orientation()->set_w(kInf);
    }
    ASSERT_TRUE(hmd.SendEventStreamProto(bad_hand).ok());

    ps_rpc::FacialSimulationDataEvent bad_face;
    bad_face.set_timestamp_ns(1'056'000'000LL);
    bad_face.set_is_active(true);
    bad_face.set_upper_face_data_valid(true);
    bad_face.set_lower_face_data_valid(true);
    for (int i = 0; i < 256; ++i) {
      bad_face.add_face_expression_weight(kNaN);
    }
    ASSERT_TRUE(hmd.SendEventStreamProto(bad_face).ok());

    ps_rpc::pico_connect::InitializeSteamVRDriverRequest bad_init;
    bad_init.set_request_id("hmd_bad_init");
    bad_init.set_width(-500);
    bad_init.set_height(-500);
    bad_init.set_frame_rate(-120);
    ASSERT_TRUE(hmd.SendSwitchProto(bad_init).ok());

    ASSERT_TRUE(WaitUntil([&]() {
      (void)driver.PollIncoming(20);
      bool saw_bad_init_resp = false;
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "InitializeSteamVRDriverResponse") {
          auto p = protocol::ParseEventMessage<
              ps_rpc::pico_connect::InitializeSteamVRDriverResponse>(ev);
          if (p.has_value() && p->request_id() == "hmd_bad_init") {
            EXPECT_EQ(common::cvt::FromProto(p->result()), common::errors::service::kInvalidParam);
            saw_bad_init_resp = true;
          }
        }
      }
      return saw_bad_init_resp && driver.LatestTracking().sequence > seq_before;
    }));
    const auto adv_snap = driver.LatestTracking();
    for (float v : adv_snap.left_hand_emulation.pose.pos) {
      EXPECT_TRUE(std::isfinite(v));
    }
    EXPECT_EQ(adv_snap.left_hand_emulation.pose.pose_valid, 0U);
  }

  // 7. StopSteamVRDriverRequest from HMD cleanly exits streaming state.
  {
    ps_rpc::pico_connect::StopSteamVRDriverRequest stop_req;
    stop_req.set_request_id("hmd_stop_1");
    ASSERT_TRUE(hmd.SendSwitchProto(stop_req).ok());
    ASSERT_TRUE(WaitUntil([&]() {
      for (const auto& ev : hmd.ReceivedSwitchEvents()) {
        if (ev.event_type() == "StopSteamVRDriverResponse") return true;
      }
      return false;
    }));
    EXPECT_EQ(daemon.CurrentSteamVrState(), ps_rpc::pico_connect::kSteamVRStateConnected);
  }

  driver.Disconnect();
  app.reset();
  daemon.Stop();
  hmd.Stop();

  std::error_code ec;
  std::filesystem::remove(cfg.remote_config.cache_file_path, ec);
  std::filesystem::remove(cfg.session_config.audio_device_options.restore_state_path, ec);
}

}  // namespace
}  // namespace openpico::e2e
