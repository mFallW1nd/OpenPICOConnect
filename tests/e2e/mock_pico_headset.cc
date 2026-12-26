#include "mock_pico_headset.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cmath>
#include <cstring>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/pico_connect/desktop.pb.h"

namespace openpico::e2e {

namespace {

constexpr uint32_t kMockTcpBufBytes = 2U * 1024U * 1024U;

}  // namespace

class MockPICOHeadset::ServerAcceptObserver final : public base::ITransportServerObserver {
 public:
  ServerAcceptObserver(MockPICOHeadset* owner, std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto st = weak_state_.lock();
    if (!st) {
      if (session) session->Close();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) {
        if (session) session->Close();
        return;
      }
    }
    owner_->HandleAcceptedSession(std::move(session));
  }

  void OnServerError(int32_t error_code, std::string_view reason) override {
    OPENPICO_LOG_WARN("MockPICOHeadset server error {}: {}", error_code, reason);
  }

 private:
  MockPICOHeadset* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

class MockPICOHeadset::PeerConnObserver final : public protocol::IPeerServiceConnectionObserver {
 public:
  PeerConnObserver(MockPICOHeadset* owner, std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnPeerConnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn) override {
    if (!IsAlive()) return;
    owner_->HandlePeerConnected(conn);
  }

  void OnPeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                          const common::Result& reason) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnected(conn, reason);
  }

  void OnServiceRequest(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                        const ps_rpc::EventMessage& req, protocol::RpcReplyFn reply) override {
    if (!IsAlive()) {
      if (reply) reply(0, {});
      return;
    }
    owner_->HandlePeerServiceRequest(conn, req, std::move(reply));
  }

 private:
  bool IsAlive() const {
    auto st = weak_state_.lock();
    if (!st) return false;
    std::lock_guard<std::mutex> lock(st->mutex);
    return !st->stopping;
  }

  MockPICOHeadset* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

MockPICOHeadset::MockPICOHeadset(MockPICOHeadsetConfig config)
    : config_(std::move(config)), state_(std::make_shared<SharedState>()) {
  if (config_.service_id.empty()) {
    config_.service_id = "hmd_" + protocol::GenerateRandomId(8U);
  }
  task_queue_ = std::make_shared<base::TaskQueue>("mock-hmd-io");
  pico_connect_switch_ = std::make_shared<protocol::SwitchConnectionManager>(
      std::string(protocol::switch_types::kPicoConnect));
}

MockPICOHeadset::~MockPICOHeadset() {
  Stop();
}

bool MockPICOHeadset::Start() {
  if (running_.load(std::memory_order_acquire)) {
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = false;
  }
  if (!task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  pico_connect_switch_->SetAutoRoutingEnabled(false);
  std::weak_ptr<SharedState> weak_state = state_;
  pico_connect_switch_->SetPeerEventCallback(
      [this, weak_state](const std::string& conn_id, const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleSwitchEvent(conn_id, event);
      });

  accept_observer_ = std::make_shared<ServerAcceptObserver>(this, state_);
  conn_observer_ = std::make_shared<PeerConnObserver>(this, state_);

  base::TransportServerConfig srv_cfg{};
  srv_cfg.type = base::TransportType::kTcp;
  srv_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
  srv_cfg.local_addr = base::NetworkEndpoint{.host = config_.bind_host, .port = config_.bind_port};
  srv_cfg.session_send_buffer_bytes = kMockTcpBufBytes;
  srv_cfg.session_recv_buffer_bytes = kMockTcpBufBytes;

  base::Tcp3TimingConfig timing{};
  timing.recovery_window_ms = 0U;
  tcp_server_ = std::make_shared<base::TransportServerTcp3>(srv_cfg, task_queue_, timing);
  if (!tcp_server_->Start(accept_observer_)) {
    Stop();
    return false;
  }

  running_.store(true, std::memory_order_release);
  return true;
}

void MockPICOHeadset::Stop() {
  running_.store(false, std::memory_order_release);
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::string conn_id;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = true;
    conn = std::move(state_->peer_conn);
    conn_id = std::move(state_->active_conn_id);
  }

  ResetMediaBindings();

  if (pico_connect_switch_) {
    pico_connect_switch_->SetPeerEventCallback(nullptr);
    if (!conn_id.empty()) {
      pico_connect_switch_->RemovePeerConnection(conn_id);
    }
  }
  if (conn) {
    conn->Stop(common::errors::service::kDisconnectByPeer);
    conn.reset();
  }
  if (tcp_server_) {
    tcp_server_->Stop();
    tcp_server_.reset();
  }
  accept_observer_.reset();
  conn_observer_.reset();
  if (task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

uint16_t MockPICOHeadset::BoundTcpPort() const noexcept {
  return tcp_server_ ? tcp_server_->BoundEndpoint().port : 0U;
}

common::DeviceInfo MockPICOHeadset::DeviceInfo() const {
  common::DeviceInfo info{};
  info.device_id = config_.device_id;
  info.device_name = config_.device_name;
  info.device_os_type = config_.device_platform;
  return info;
}

bool MockPICOHeadset::SendUdpBroadcastAnnouncement(std::string_view target_host,
                                                   uint16_t target_port) const {
  const uint16_t tcp_port = BoundTcpPort();
  if (tcp_port == 0U || target_port == 0U) {
    return false;
  }
  const auto payload = protocol::EncodeBroadcastMessage(config_.service_id, tcp_port);
  if (payload.empty()) {
    return false;
  }
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    return false;
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(target_port);
  if (::inet_pton(AF_INET, std::string(target_host).c_str(), &dst.sin_addr) != 1) {
    ::close(fd);
    return false;
  }
  const ssize_t sent =
      ::sendto(fd, payload.data(), payload.size(), 0, reinterpret_cast<sockaddr*>(&dst),
               sizeof(dst));
  ::close(fd);
  return sent == static_cast<ssize_t>(payload.size());
}

bool MockPICOHeadset::SendManualTcpAnnouncement(std::string_view target_host,
                                                uint16_t target_port) const {
  const uint16_t tcp_port = BoundTcpPort();
  if (tcp_port == 0U || target_port == 0U) {
    return false;
  }
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(target_port);
  if (::inet_pton(AF_INET, std::string(target_host).c_str(), &dst.sin_addr) != 1) {
    ::close(fd);
    return false;
  }
  if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
    ::close(fd);
    return false;
  }
  const std::string line = config_.service_id + " " + std::to_string(tcp_port) + "\n";
  const ssize_t sent = ::send(fd, line.data(), line.size(), MSG_NOSIGNAL);
  ::close(fd);
  return sent == static_cast<ssize_t>(line.size());
}

bool MockPICOHeadset::IsPeerConnected() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->peer_conn && state_->peer_conn->IsConnected();
}

bool MockPICOHeadset::IsSwitchPrepared() const {
  const std::string cid = ActiveConnectionId();
  if (cid.empty()) {
    return false;
  }
  const auto snap = pico_connect_switch_->GetPeerState(cid);
  return snap.has_value() && snap->IsPrepared();
}

std::string MockPICOHeadset::ActiveConnectionId() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active_conn_id;
}

std::shared_ptr<protocol::PeerServiceConnection> MockPICOHeadset::ActiveConnection() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->peer_conn;
}

common::Result MockPICOHeadset::SendApplyConnectPermission(std::string_view token,
                                                           common::ConnectionType conn_type) {
  ps_rpc::pico_connect::ApplyConnectPermissionRequest req;
  common::cvt::ToProto(DeviceInfo(), req.mutable_device_info());
  req.set_connection_type(common::cvt::ToProto(conn_type));
  req.set_token(std::string(token));
  return SendSwitchProto(req);
}

common::Result MockPICOHeadset::SendConnectToExternalDevice(
    const common::DeviceInfo& external_device_info, common::ConnectionType conn_type) {
  ps_rpc::pico_connect::ConnectToExternalDeviceRequest req;
  common::cvt::ToProto(external_device_info, req.mutable_external_device_info());
  req.set_connection_type(common::cvt::ToProto(conn_type));
  common::cvt::ToProto(DeviceInfo(), req.mutable_hmd_device_info());
  auto* app_info = req.mutable_app_info();
  app_info->set_app_version_code(200607);
  app_info->set_app_version_name("20.6.7.8");
  app_info->set_platform_type("Android");
  return SendSwitchProto(req);
}

common::Result MockPICOHeadset::SendStartDisplayStreaming(std::string_view request_id,
                                                          std::string_view display_id,
                                                          uint32_t width, uint32_t height,
                                                          uint32_t fps, uint32_t bitrate_kbps) {
  ps_rpc::pico_connect::StartDisplayStreamingRequest req;
  req.set_request_id(std::string(request_id));
  auto* p = req.add_streaming_params();
  p->set_display_id(std::string(display_id));
  p->mutable_resolution()->set_width(static_cast<float>(width));
  p->mutable_resolution()->set_height(static_cast<float>(height));
  p->mutable_resolution()->set_scale(1.0);
  p->set_frame_rate(static_cast<int32_t>(fps));
  p->set_bitrate_kbps(static_cast<int32_t>(bitrate_kbps));
  return SendSwitchProto(req);
}

common::Result MockPICOHeadset::SendStopDisplayStreaming(std::string_view request_id) {
  ps_rpc::pico_connect::StopDisplayStreamingRequest req;
  req.set_request_id(std::string(request_id));
  req.set_stop_all_flag(true);
  return SendSwitchProto(req);
}

common::Result MockPICOHeadset::SendSwitchProto(const google::protobuf::Message& msg) {
  const std::string cid = ActiveConnectionId();
  if (cid.empty()) {
    return common::errors::service::kConnectionNotConnected.ToResult();
  }
  return pico_connect_switch_->SendProtoToPeer(cid, msg);
}

common::Result MockPICOHeadset::SendEventStreamProto(const google::protobuf::Message& msg,
                                                     int32_t event_id) {
  std::shared_ptr<protocol::EventStream> es;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    es = state_->event_stream;
  }
  if (!es) {
    return common::errors::service::kMediaSessionNotExisted.ToResult();
  }
  return es->SendNotifyProto(msg, event_id);
}

common::Result MockPICOHeadset::SendIdrKeyframeRequest(size_t video_stream_index) {
  std::shared_ptr<protocol::BoundMediaChannel> ch;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (video_stream_index >= state_->video_rx_bindings.size()) {
      return common::errors::service::kInvalidStreamID.ToResult();
    }
    ch = state_->video_rx_bindings[video_stream_index].channel;
  }
  if (!ch) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  std::vector<std::byte> idr_req(media::video::kIdrRequestPacket.begin(),
                                 media::video::kIdrRequestPacket.end());
  return ch->SendMedia(std::move(idr_req)) ? common::Result::Ok()
                                           : common::errors::service::kTransportError.ToResult();
}

common::Result MockPICOHeadset::SendMicAudioPcm(std::span<const int16_t> interleaved_s16) {
  std::shared_ptr<protocol::BoundMediaChannel> ch;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ch = state_->audio_tx_channel;
  }
  if (!ch) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  const size_t byte_len = interleaved_s16.size() * sizeof(int16_t);
  std::vector<std::byte> raw(byte_len);
  if (byte_len > 0U) {
    std::memcpy(raw.data(), interleaved_s16.data(), byte_len);
  }
  return ch->SendMedia(std::move(raw)) ? common::Result::Ok()
                                       : common::errors::service::kTransportError.ToResult();
}

std::vector<ps_rpc::pico_connect::ApplyConnectPermissionResponse>
MockPICOHeadset::ApplyPermissionResponses() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->apply_perm_resps;
}

std::vector<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>
MockPICOHeadset::ConnectExternalResponses() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->connect_ext_resps;
}

std::vector<ps_rpc::EventMessage> MockPICOHeadset::ReceivedSwitchEvents() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->switch_events;
}

std::vector<ps_rpc::EventMessage> MockPICOHeadset::ReceivedEventStreamEvents() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->event_stream_events;
}

std::vector<ReceivedVideoFrameRecord> MockPICOHeadset::ReceivedVideoFrames() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->video_frames;
}

std::vector<std::vector<std::byte>> MockPICOHeadset::ReceivedAudioPayloads() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->audio_payloads;
}

double MockPICOHeadset::ReceivedAudioRms() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  double sum_sq = 0.0;
  size_t count = 0U;
  for (const auto& pkt : state_->audio_payloads) {
    const size_t n = pkt.size() / sizeof(int16_t);
    for (size_t i = 0; i < n; ++i) {
      int16_t sample = 0;
      std::memcpy(&sample, pkt.data() + i * sizeof(int16_t), sizeof(int16_t));
      const double v = static_cast<double>(sample);
      sum_sq += v * v;
      ++count;
    }
  }
  return (count > 0U) ? std::sqrt(sum_sq / static_cast<double>(count)) : 0.0;
}

bool MockPICOHeadset::SessionParamNegotiated() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->session_param_negotiated;
}

std::shared_ptr<protocol::UdpProbeSession> MockPICOHeadset::ActiveUdpProbe() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->udp_probe;
}

// -----------------------------------------------------------------------------
// Internal Peer & Media Handlers
// -----------------------------------------------------------------------------

void MockPICOHeadset::HandleAcceptedSession(std::shared_ptr<base::ITransportSession> session) {
  if (!session) return;

  protocol::PeerServiceConnectionConfig pcfg{};
  pcfg.local_device_info = DeviceInfo();
  pcfg.local_service_info.service_id = config_.service_id;
  pcfg.local_service_info.service_type = common::StreamingServiceType::kMr;  // 0 = HMD!
  pcfg.local_service_info.service_name = "pico_hmd_mock";
  pcfg.local_service_info.service_version = std::string(protocol::ipc_constants::kServiceVersion);
  pcfg.connection_type = common::ConnectionType::kTcp;
  pcfg.keepalive_interval_ms = config_.keepalive_interval_ms;
  pcfg.clock_sync_initial_delay_ms = config_.clock_sync_initial_delay_ms;
  pcfg.clock_sync_interval_ms = config_.clock_sync_interval_ms;
  pcfg.auto_start_clock_sync = true;

  auto conn = std::make_shared<protocol::PeerServiceConnection>(std::move(session), pcfg,
                                                                task_queue_);
  std::shared_ptr<protocol::PeerServiceConnection> old_conn;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      conn->Stop();
      return;
    }
    old_conn = std::move(state_->peer_conn);
    state_->peer_conn = conn;
  }
  if (old_conn) {
    old_conn->Stop();
  }
  (void)conn->Start(conn_observer_);
}

void MockPICOHeadset::HandlePeerConnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn) {
  if (!conn) return;
  const std::string cid = conn->ConnectionId();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) return;
    state_->active_conn_id = cid;
  }
  (void)pico_connect_switch_->AddPeerConnection(cid, conn->ControlRpc(), conn->Multiplexer());
  (void)pico_connect_switch_->SetActivePeer(cid);
  pico_connect_switch_->AllocateLocalChannel(cid);
}

void MockPICOHeadset::HandlePeerDisconnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn,
    const common::Result& /*reason*/) {
  if (!conn) return;
  const std::string cid = conn->ConnectionId();
  ResetMediaBindings();
  pico_connect_switch_->RemovePeerConnection(cid);
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->active_conn_id == cid) {
    state_->active_conn_id.clear();
  }
}

void MockPICOHeadset::HandlePeerServiceRequest(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn, const ps_rpc::EventMessage& req,
    protocol::RpcReplyFn reply) {
  const std::string cid = conn ? conn->ConnectionId() : "";
  if (pico_connect_switch_->HandleChannel0ServiceRequest(cid, req, reply)) {
    return;
  }
  if (reply) {
    reply(0, {});
  }
}

void MockPICOHeadset::HandleSwitchEvent(const std::string& conn_id,
                                        const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->switch_events.push_back(event);
  }

  if (type == "ApplyConnectPermissionResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionResponse>(event);
    if (parsed.has_value()) {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->apply_perm_resps.push_back(*parsed);
    }
    return;
  }

  if (type == "ConnectToExternalDeviceResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>(event);
    if (parsed.has_value()) {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->connect_ext_resps.push_back(*parsed);
    }
    return;
  }

  if (type == "SetStreamingSessionParamRequest" && config_.auto_accept_session_param) {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::SetStreamingSessionParamRequest>(event);
    if (parsed.has_value()) {
      HandleSetStreamingSessionParamRequest(conn_id, *parsed);
    }
    return;
  }
}

void MockPICOHeadset::HandleSetStreamingSessionParamRequest(
    const std::string& conn_id,
    const ps_rpc::pico_connect::SetStreamingSessionParamRequest& req) {
  auto conn = ActiveConnection();
  if (!conn || !conn->Multiplexer()) {
    return;
  }
  ResetMediaBindings();

  auto mux = conn->Multiplexer();
  const common::SessionParam host_param = common::cvt::FromProto(req.session_param());

  common::SessionParam hmd_param{};
  hmd_param.session_id = host_param.session_id;
  hmd_param.description = host_param.description;
  hmd_param.connection_type = host_param.connection_type;

  std::weak_ptr<SharedState> weak_state = state_;

  // 1. Bind video receive channels (HMD receives video; sends reverse 0xBD 0x01 IDR to host).
  std::vector<VideoRxBinding> video_bindings;
  for (size_t i = 0; i < host_param.video_streams.size(); ++i) {
    const auto& vs = host_param.video_streams[i];
    const auto remote_ch = static_cast<uint8_t>(vs.connection_config.channel);
    auto ch_res = mux->OpenMediaChannel(remote_ch);
    if (!ch_res.has_value()) {
      continue;
    }
    auto bch = *ch_res;
    const auto codec = vs.video_codec_config.codec_type;
    const auto pkg_type = vs.package_config.package_type;
    const uint32_t stream_idx = static_cast<uint32_t>(i);
    const bool capture_bs = config_.capture_video_bitstream;
    bch->SetReceiveCallback(
        [weak_state, stream_idx, codec, pkg_type, capture_bs](std::vector<std::byte> payload) {
          auto st = weak_state.lock();
          if (!st) return;
          media::video::ReceivedFrameTiming timing{};
          auto parsed = media::video::DeserializeVideoPacket(pkg_type, payload, &timing, true);
          if (!parsed.has_value()) {
            return;
          }
          ReceivedVideoFrameRecord rec{};
          rec.stream_index = stream_idx;
          rec.frame_index = parsed->frame_index;
          rec.wire_bytes = payload.size();
          rec.bitstream_bytes = parsed->data.size();
          rec.codec = codec;
          rec.is_keyframe = media::video::IsKeyFrame(codec, parsed->data);
          rec.is_closed_rap = media::video::IsClosedRandomAccessPoint(codec, parsed->data);
          rec.timing = timing;
          if (capture_bs) {
            rec.bitstream = std::move(parsed->data);
          }
          std::lock_guard<std::mutex> lock(st->mutex);
          st->video_frames.push_back(std::move(rec));
        });

    common::VideoStream hmd_vs = vs;
    hmd_vs.connection_config.direction = common::Direction::kReceive;
    hmd_vs.connection_config.channel = bch->LocalChannelId();
    hmd_param.video_streams.push_back(std::move(hmd_vs));

    VideoRxBinding binding{};
    binding.stream_id = vs.stream_id;
    binding.codec = codec;
    binding.package_type = pkg_type;
    binding.channel = std::move(bch);
    video_bindings.push_back(std::move(binding));
  }

  // 2. Bind audio RX (host->HMD) & audio TX (HMD->host) channels (raw 0-byte-header PCM!).
  std::shared_ptr<protocol::BoundMediaChannel> audio_rx_ch;
  std::shared_ptr<protocol::BoundMediaChannel> audio_tx_ch;
  for (const auto& as : host_param.audio_streams) {
    if (as.connection_config.direction == common::Direction::kSend && !audio_rx_ch) {
      auto ch_res = mux->OpenMediaChannel(static_cast<uint8_t>(as.connection_config.channel));
      if (ch_res.has_value()) {
        audio_rx_ch = *ch_res;
        audio_rx_ch->SetReceiveCallback([weak_state](std::vector<std::byte> payload) {
          auto st = weak_state.lock();
          if (!st) return;
          std::lock_guard<std::mutex> lock(st->mutex);
          st->audio_payloads.push_back(std::move(payload));
        });
        common::AudioStream hmd_as = as;
        hmd_as.connection_config.direction = common::Direction::kReceive;
        hmd_as.connection_config.channel = audio_rx_ch->LocalChannelId();
        hmd_param.audio_streams.push_back(std::move(hmd_as));
      }
    } else if (as.connection_config.direction == common::Direction::kReceive && !audio_tx_ch) {
      auto ch_res = mux->OpenMediaChannel(static_cast<uint8_t>(as.connection_config.channel));
      if (ch_res.has_value()) {
        audio_tx_ch = *ch_res;
        common::AudioStream hmd_as = as;
        hmd_as.connection_config.direction = common::Direction::kSend;
        hmd_as.connection_config.channel = audio_tx_ch->LocalChannelId();
        hmd_param.audio_streams.push_back(std::move(hmd_as));
      }
    }
  }

  // 3. Bind EventStream (0x20 0xC9).
  std::shared_ptr<protocol::BoundMediaChannel> evt_ch;
  std::shared_ptr<protocol::EventStream> evt_stream;
  if (!host_param.event_streams.empty()) {
    const auto& host_es = host_param.event_streams.front();
    auto ch_res = mux->OpenMediaChannel(static_cast<uint8_t>(host_es.connection_config.channel));
    if (ch_res.has_value()) {
      evt_ch = *ch_res;
      evt_stream = std::make_shared<protocol::EventStream>(task_queue_, evt_ch, host_es.stream_id);
      evt_stream->SetNotifyEventCallback([weak_state](const ps_rpc::EventMessage& ev) {
        auto st = weak_state.lock();
        if (!st) return;
        std::lock_guard<std::mutex> lock(st->mutex);
        st->event_stream_events.push_back(ev);
      });
      (void)evt_stream->Start();
      hmd_param.event_streams.push_back(protocol::EventStream::BuildLocalConfig(
          host_es.stream_id, host_param.connection_type, evt_ch->LocalChannelId()));
    }
  }

  // 4. Optional UdpProbeSession responder matching host nonce.
  std::shared_ptr<protocol::UdpProbeSession> probe;
  if (host_param.has_udp_probe && host_param.udp_probe.port != 0U) {
    probe = std::make_shared<protocol::UdpProbeSession>(task_queue_);
    if (probe->Start(host_param.udp_probe.nonce, /*is_initiator=*/false, "127.0.0.1", 0U)) {
      probe->ConfigureRemote("127.0.0.1", static_cast<uint16_t>(host_param.udp_probe.port));
      hmd_param.udp_probe.port = probe->LocalPort();
      hmd_param.udp_probe.nonce = probe->Nonce();
      hmd_param.udp_probe.version = protocol::kUdpProbeVersion;
      hmd_param.has_udp_probe = true;
    } else {
      probe.reset();
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->video_rx_bindings = std::move(video_bindings);
    state_->audio_rx_channel = std::move(audio_rx_ch);
    state_->audio_tx_channel = std::move(audio_tx_ch);
    state_->event_channel = std::move(evt_ch);
    state_->event_stream = std::move(evt_stream);
    state_->udp_probe = std::move(probe);
    state_->session_param_negotiated = !host_param.video_streams.empty();
  }

  ps_rpc::pico_connect::SetStreamingSessionParamResponse resp;
  resp.set_request_id(req.request_id());
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_content_type(req.content_type());
  common::cvt::ToProto(hmd_param, resp.mutable_session_param());
  (void)pico_connect_switch_->SendProtoToPeer(conn_id, resp);
}

void MockPICOHeadset::ResetMediaBindings() {
  std::vector<VideoRxBinding> vids;
  std::shared_ptr<protocol::BoundMediaChannel> aud_rx;
  std::shared_ptr<protocol::BoundMediaChannel> aud_tx;
  std::shared_ptr<protocol::BoundMediaChannel> evt_ch;
  std::shared_ptr<protocol::EventStream> evt_stream;
  std::shared_ptr<protocol::UdpProbeSession> probe;
  std::shared_ptr<protocol::PeerServiceConnection> conn;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->session_param_negotiated = false;
    vids = std::move(state_->video_rx_bindings);
    aud_rx = std::move(state_->audio_rx_channel);
    aud_tx = std::move(state_->audio_tx_channel);
    evt_ch = std::move(state_->event_channel);
    evt_stream = std::move(state_->event_stream);
    probe = std::move(state_->udp_probe);
    conn = state_->peer_conn;
  }

  if (probe) {
    probe->Stop();
  }
  if (evt_stream) {
    evt_stream->SetNotifyEventCallback(nullptr);
    evt_stream->Stop();
  }
  auto mux = conn ? conn->Multiplexer() : nullptr;
  for (auto& v : vids) {
    if (v.channel) {
      v.channel->SetReceiveCallback(nullptr);
      if (mux) (void)mux->ReleaseChannel(v.channel->LocalChannelId());
    }
  }
  if (aud_rx) {
    aud_rx->SetReceiveCallback(nullptr);
    if (mux) (void)mux->ReleaseChannel(aud_rx->LocalChannelId());
  }
  if (aud_tx) {
    aud_tx->SetReceiveCallback(nullptr);
    if (mux) (void)mux->ReleaseChannel(aud_tx->LocalChannelId());
  }
  if (evt_ch) {
    evt_ch->SetReceiveCallback(nullptr);
    if (mux) (void)mux->ReleaseChannel(evt_ch->LocalChannelId());
  }
}

}  // namespace openpico::e2e
