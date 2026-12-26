#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "mock_pico_headset.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/models.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_ring_buffer.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/server/streaming_service_daemon.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/streaming/common.pb.h"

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
    const std::string& pipe_path, std::shared_ptr<media::audio::NullTestAudioBackend> audio_backend,
    std::shared_ptr<std::atomic<int64_t>> audio_clock_ms, bool enable_manual,
    bool enable_udp_probe) {
  server::StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = pipe_path;
  cfg.control_shim_path.clear();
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
  // active streaming session resets and active peer disconnects cleanly!
  ASSERT_TRUE(app->DisconnectFromService().ok());
  ASSERT_TRUE(WaitUntil([&]() {
    return !daemon.SessionRuntime()->IsActive() &&
           daemon.PeerManager()->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateIdle;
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

}  // namespace
}  // namespace openpico::e2e
