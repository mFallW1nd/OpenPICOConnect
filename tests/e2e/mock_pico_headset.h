#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/message.h>

#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/common/video_frame.h"
#include "openpico/media/video/video_packetizer.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/peer_service_connection.h"
#include "openpico/protocol/switch_manager.h"
#include "openpico/protocol/udp_probe_session.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::e2e {

struct MockPICOHeadsetConfig {
  std::string service_id;  // Auto-generated "hmd_<8>" if empty ("hmd_" < "xre_")
  std::string device_id = "pico4u_mock_hmd_01";
  std::string device_name = "PICO 4 Ultra Mock";
  std::string device_platform = "Android";
  std::string bind_host = "127.0.0.1";
  uint16_t bind_port = 0U;

  uint32_t keepalive_interval_ms = 200U;
  uint32_t clock_sync_initial_delay_ms = 50U;
  uint32_t clock_sync_interval_ms = 100U;
  bool auto_accept_session_param = true;
  bool capture_video_bitstream = false;
};

struct ReceivedVideoFrameRecord {
  uint32_t stream_index = 0U;
  uint32_t frame_index = 0U;
  size_t wire_bytes = 0U;
  size_t bitstream_bytes = 0U;
  bool is_keyframe = false;
  bool is_closed_rap = false;
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  media::video::ReceivedFrameTiming timing{};
  std::vector<std::byte> bitstream;
};

// Full protocol-level mock PICO headset (service_type = kMr = 0) for headless CI E2E testing:
// - Speaks real TCP3 5-byte framed transport, UDP Broadcast (BroadcastMessage + 41B password),
//   Manual TCP discovery, PeerServiceConnection (KeepAlive 0xBB9, HMD-initiated
//   ConnectToPeerService 0x65, passive ClockSync 3002), bare "PICOConnect" Switch channel,
//   VideoReceive (PICODynamicExtension + IsClosedRandomAccessPoint + reverse 0xBD 0x01 IDR),
//   0-byte-header 48kHz/2ch/S16LE 1,920B audio RX/TX, EventStream (0x20 0xC9), and UdpProbe.
class MockPICOHeadset {
 public:
  explicit MockPICOHeadset(MockPICOHeadsetConfig config = {});
  ~MockPICOHeadset();

  MockPICOHeadset(const MockPICOHeadset&) = delete;
  MockPICOHeadset& operator=(const MockPICOHeadset&) = delete;

  [[nodiscard]] bool Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint16_t BoundTcpPort() const noexcept;
  [[nodiscard]] std::string ServiceId() const noexcept { return config_.service_id; }
  [[nodiscard]] common::DeviceInfo DeviceInfo() const;

  // Discovery announcement emitters over real loopback UDP / TCP sockets.
  [[nodiscard]] bool SendUdpBroadcastAnnouncement(std::string_view target_host,
                                                  uint16_t target_port) const;
  [[nodiscard]] bool SendManualTcpAnnouncement(std::string_view target_host,
                                               uint16_t target_port) const;

  // Peer & Switch state inspection.
  [[nodiscard]] bool IsPeerConnected() const;
  [[nodiscard]] bool IsSwitchPrepared() const;
  [[nodiscard]] std::string ActiveConnectionId() const;
  [[nodiscard]] std::shared_ptr<protocol::PeerServiceConnection> ActiveConnection() const;

  // Pairing, authentication & streaming control actions (HMD -> Host over bare Switch channel).
  [[nodiscard]] common::Result SendApplyConnectPermission(
      std::string_view token,
      common::ConnectionType conn_type = common::ConnectionType::kTcp);

  [[nodiscard]] common::Result SendConnectToExternalDevice(
      const common::DeviceInfo& external_device_info,
      common::ConnectionType conn_type = common::ConnectionType::kTcp);

  [[nodiscard]] common::Result SendStartDisplayStreaming(std::string_view request_id,
                                                         std::string_view display_id,
                                                         uint32_t width = 640U,
                                                         uint32_t height = 360U,
                                                         uint32_t fps = 60U,
                                                         uint32_t bitrate_kbps = 20000U);

  [[nodiscard]] common::Result SendStopDisplayStreaming(std::string_view request_id);

  [[nodiscard]] common::Result SendSwitchProto(const google::protobuf::Message& msg);
  [[nodiscard]] common::Result SendEventStreamProto(const google::protobuf::Message& msg,
                                                    int32_t event_id = 0);

  // Media-plane actions: reverse 0xBD 0x01 IDR trigger & raw 0-byte-header mic PCM upload.
  [[nodiscard]] common::Result SendIdrKeyframeRequest(size_t video_stream_index = 0U);
  [[nodiscard]] common::Result SendMicAudioPcm(std::span<const int16_t> interleaved_s16);

  // Recorded observations for assertions.
  [[nodiscard]] std::vector<ps_rpc::pico_connect::ApplyConnectPermissionResponse>
  ApplyPermissionResponses() const;
  [[nodiscard]] std::vector<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>
  ConnectExternalResponses() const;
  [[nodiscard]] std::vector<ps_rpc::EventMessage> ReceivedSwitchEvents() const;
  [[nodiscard]] std::vector<ps_rpc::EventMessage> ReceivedEventStreamEvents() const;
  [[nodiscard]] std::vector<ReceivedVideoFrameRecord> ReceivedVideoFrames() const;
  [[nodiscard]] std::vector<std::vector<std::byte>> ReceivedAudioPayloads() const;
  [[nodiscard]] double ReceivedAudioRms() const;
  [[nodiscard]] bool SessionParamNegotiated() const;
  [[nodiscard]] std::shared_ptr<protocol::UdpProbeSession> ActiveUdpProbe() const;

 private:
  class ServerAcceptObserver;
  class PeerConnObserver;

  struct VideoRxBinding {
    std::string stream_id;
    common::VideoCodecType codec = common::VideoCodecType::kH264;
    common::PackageType package_type = common::PackageType::kDynamic;
    std::shared_ptr<protocol::BoundMediaChannel> channel;
  };

  struct SharedState {
    mutable std::mutex mutex;
    bool stopping = false;
    bool session_param_negotiated = false;

    std::shared_ptr<protocol::PeerServiceConnection> peer_conn;
    std::string active_conn_id;

    std::vector<VideoRxBinding> video_rx_bindings;
    std::shared_ptr<protocol::BoundMediaChannel> audio_rx_channel;
    std::shared_ptr<protocol::BoundMediaChannel> audio_tx_channel;
    std::shared_ptr<protocol::BoundMediaChannel> event_channel;
    std::shared_ptr<protocol::EventStream> event_stream;
    std::shared_ptr<protocol::UdpProbeSession> udp_probe;

    std::vector<ps_rpc::pico_connect::ApplyConnectPermissionResponse> apply_perm_resps;
    std::vector<ps_rpc::pico_connect::ConnectToExternalDeviceResponse> connect_ext_resps;
    std::vector<ps_rpc::EventMessage> switch_events;
    std::vector<ps_rpc::EventMessage> event_stream_events;
    std::vector<ReceivedVideoFrameRecord> video_frames;
    std::vector<std::vector<std::byte>> audio_payloads;
  };

  void HandleAcceptedSession(std::shared_ptr<base::ITransportSession> session);
  void HandlePeerConnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn);
  void HandlePeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                              const common::Result& reason);
  void HandlePeerServiceRequest(const std::shared_ptr<protocol::PeerServiceConnection>& conn,
                                const ps_rpc::EventMessage& req, protocol::RpcReplyFn reply);
  void HandleSwitchEvent(const std::string& conn_id, const ps_rpc::EventMessage& event);
  void HandleSetStreamingSessionParamRequest(
      const std::string& conn_id,
      const ps_rpc::pico_connect::SetStreamingSessionParamRequest& req);
  void ResetMediaBindings();

  MockPICOHeadsetConfig config_;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::TransportServerTcp3> tcp_server_;
  std::shared_ptr<protocol::SwitchConnectionManager> pico_connect_switch_;
  std::shared_ptr<ServerAcceptObserver> accept_observer_;
  std::shared_ptr<PeerConnObserver> conn_observer_;
  std::shared_ptr<SharedState> state_;
  std::atomic<bool> running_{false};
};

}  // namespace openpico::e2e
