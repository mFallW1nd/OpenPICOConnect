#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <google/protobuf/message.h>

#include "openpico/base/task_queue.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_device_manager.h"
#include "openpico/media/audio/audio_jitter_buffer.h"
#include "openpico/media/audio/audio_streams.h"
#include "openpico/media/video/abr_controller.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_send_stream.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/peer_service_connection.h"
#include "openpico/protocol/udp_probe_session.h"
#include "ps_rpc/event/event.pb.h"

namespace openpico::server {

struct SessionRuntimeConfig {
  bool enable_pipewire = true;
  bool allow_pipewire_default_switch = true;
  bool enable_udp_probe = true;
  std::string udp_probe_bind_host = "0.0.0.0";
  uint32_t abr_tick_interval_ms = 50U;
  media::audio::AudioDeviceManagerOptions audio_device_options{};
  std::shared_ptr<media::audio::IAudioBackend> custom_audio_backend;
  media::audio::AudioClockFn custom_audio_clock;
  std::function<std::unique_ptr<media::video::IVideoEncoder>(
      const media::video::VideoEncoderParams&)>
      custom_encoder_factory;
};

struct VideoDisplayRequest {
  std::string display_id;
  uint32_t width = 1280U;
  uint32_t height = 720U;
  uint32_t fps = 60U;
  uint32_t bitrate_kbps = 30000U;
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit;
  common::PackageType package_type = common::PackageType::kDynamicExtension;
};

struct SessionStartOptions {
  std::string session_id;
  std::string description = "desktop";
  std::vector<VideoDisplayRequest> displays;
  std::string config_json;
  bool enable_audio_send = true;
  bool enable_audio_recv = true;
  bool enable_event_stream = true;
  bool enable_udp_probe = true;
};

// Orchestrates active media pipelines (VideoSendStream + ABR + UdpProbeSession +
// AudioSendStream + AudioReceiveStream + AudioDeviceManager + EventStream 0x20C9)
// for a connected PeerServiceConnection (mirroring ps_service::StreamingSessionExternal).
class StreamingSessionRuntime {
 public:
  using EventStreamNotifyCallback = std::function<void(const ps_rpc::EventMessage& event)>;

  explicit StreamingSessionRuntime(SessionRuntimeConfig config = {},
                                   std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~StreamingSessionRuntime();

  StreamingSessionRuntime(const StreamingSessionRuntime&) = delete;
  StreamingSessionRuntime& operator=(const StreamingSessionRuntime&) = delete;

  // Initializes AudioDeviceManager (running Layer-3 stale audio_restore.json recovery).
  [[nodiscard]] common::Result Init();

  // Resets active session and restores prior default audio devices (Layer-1 teardown).
  void Shutdown();

  void SetEventStreamNotifyCallback(EventStreamNotifyCallback cb);

  // Allocates dynamic channels on conn->Multiplexer(), initializes VideoSendStream(s),
  // AudioSendStream/AudioReceiveStream, EventStream (0x20C9), and optional UdpProbeSession,
  // returning the local SessionParam to send via SetStreamingSessionParamRequest.
  [[nodiscard]] std::expected<common::SessionParam, common::Result> StartSession(
      std::shared_ptr<protocol::PeerServiceConnection> conn,
      const SessionStartOptions& options);

  // Binds remote channel IDs from SetStreamingSessionParamResponse, configures remote
  // UdpProbeSession peer, and starts audio capture/render callbacks.
  [[nodiscard]] common::Result ApplyRemoteSessionParam(
      const common::SessionParam& remote_param);

  // Tears down all active media streams, EventStream, UdpProbeSession, and releases channels.
  void Reset();

  // Video frame ingress (routes to named stream/display or first active video stream).
  [[nodiscard]] common::Result SubmitVideoFrame(
      std::string_view stream_or_display_id, const media::video::RawVideoSurface& surface,
      const common::VideoFrameExtensionList& extensions = {});

  // Triggers an immediate keyframe on all active video streams.
  void RequestAllKeyframes(bool arm_idr_gate = false);

  // Audio config & DynamicCommandEvent hooks (WP-4 §4.2.2 & WP-6 §3.2).
  [[nodiscard]] common::Result ApplyAudioConfigJson(std::string_view json_text);
  void HandleHmdScreenState(bool screen_on);
  void ProcessStreamingQosSample(std::string_view raw_json);

  // EventStream (0x20C9) send helpers.
  [[nodiscard]] common::Result SendEventStreamNotify(const ps_rpc::EventMessage& event);
  [[nodiscard]] common::Result SendEventStreamProto(const google::protobuf::Message& msg,
                                                    int32_t event_id = 0);

  // Inspection / diagnostics.
  [[nodiscard]] bool IsInitialized() const noexcept;
  [[nodiscard]] bool IsActive() const noexcept;
  [[nodiscard]] bool IsMediaReady() const noexcept;
  [[nodiscard]] std::string ActiveConnectionId() const;
  [[nodiscard]] common::SessionParam LocalSessionParam() const;
  [[nodiscard]] std::string ActiveEncoderDeviceName() const;
  [[nodiscard]] std::optional<media::video::VideoSendStreamCounters> VideoCounters(
      std::string_view stream_or_display_id = {}) const;

  [[nodiscard]] std::shared_ptr<media::audio::IAudioBackend> AudioBackend() const noexcept {
    return audio_backend_;
  }
  [[nodiscard]] std::shared_ptr<media::audio::AudioDeviceManager> AudioDeviceMgr() const noexcept {
    return audio_device_mgr_;
  }
  [[nodiscard]] std::shared_ptr<media::audio::AudioSendStream> AudioSender() const;
  [[nodiscard]] std::shared_ptr<media::audio::AudioReceiveStream> AudioReceiver() const;
  [[nodiscard]] std::shared_ptr<protocol::EventStream> ActiveEventStream() const;
  [[nodiscard]] std::shared_ptr<protocol::UdpProbeSession> ActiveUdpProbe() const;

 private:
  struct VideoStreamEntry {
    std::string stream_id;
    std::string display_id;
    int32_t ceiling_kbps = 0;
    std::shared_ptr<protocol::BoundMediaChannel> channel;
    std::shared_ptr<media::video::VideoSendStream> sender;
  };

  struct SharedState {
    mutable std::mutex mutex;
    bool initialized = false;
    bool active = false;
    bool audio_started = false;
    bool media_ready = false;

    std::shared_ptr<protocol::PeerServiceConnection> connection;
    common::SessionParam local_param{};
    common::SessionParam remote_param{};
    std::string encoder_device_name;

    std::vector<VideoStreamEntry> video_streams;
    std::shared_ptr<protocol::BoundMediaChannel> audio_send_channel;
    std::shared_ptr<protocol::BoundMediaChannel> audio_recv_channel;
    std::shared_ptr<media::audio::AudioSendStream> audio_sender;
    std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
    std::shared_ptr<media::audio::AudioSink> audio_sink;

    std::shared_ptr<protocol::BoundMediaChannel> event_channel;
    std::shared_ptr<protocol::EventStream> event_stream;
    std::shared_ptr<protocol::UdpProbeSession> udp_probe;

    media::video::AbrController abr;
    media::video::TcpInfoDeltaTracker tcp_info_tracker;
    int32_t latest_qos_rx_kbps = 0;
    int64_t latest_qos_ts_ms = -1;
    base::TaskQueue::TimerHandle abr_timer;

    EventStreamNotifyCallback event_stream_notify_cb;
  };

  static void ScheduleAbrTick(const std::weak_ptr<SharedState>& weak_state,
                              const std::shared_ptr<base::TaskQueue>& task_queue,
                              uint32_t interval_ms);
  static void RunAbrTick(const std::shared_ptr<SharedState>& state);

  SessionRuntimeConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<media::audio::IAudioBackend> audio_backend_;
  std::shared_ptr<media::audio::AudioDeviceManager> audio_device_mgr_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::server
