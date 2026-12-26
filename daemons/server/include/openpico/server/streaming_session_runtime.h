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
#include <utility>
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
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::server {

inline constexpr uint32_t kMaxDesktopLongEdge = 3840U;
inline constexpr uint32_t kMaxDesktopShortEdge = 2160U;
inline constexpr uint32_t kMinDesktopFps = 15U;
inline constexpr uint32_t kMaxDesktopFps = 240U;
inline constexpr uint32_t kDefaultDesktopBitrateKbps = 30000U;
inline constexpr uint32_t kMinDesktopBitrateKbps = 5000U;
inline constexpr uint32_t kMaxDualWifiDesktopBitrateKbps = 50000U;
inline constexpr uint32_t kMaxWifiDesktopBitrateKbps = 80000U;
inline constexpr uint32_t kMaxUsbDesktopBitrateKbps = 204800U;
inline constexpr int64_t kHmdDecodeStatsStaleMs = 5000;
inline constexpr int64_t kAbrStartupGraceMs = 1500;

// Detects whether this PC's active LAN interface is wired Ethernet (true) vs Wi-Fi (false),
// matching apps/cli & desktop_shell detection (and handling VPN/TUN default routes like FlClash).
[[nodiscard]] bool IsPcWiredLan(std::string_view local_ip = {}) noexcept;

// Normalizes desktop frame rate: converts millihertz (> 1000, e.g. 90000 -> 90) and
// clamps into [kMinDesktopFps, kMaxDesktopFps] (defaulting to 60 when <= 0).
[[nodiscard]] uint32_t NormalizeDesktopFps(int32_t raw_fps) noexcept;

// Clamps desktop resolution to hardware-encodable bounds (<= 3840x2160 landscape or
// 2160x3840 portrait) while preserving aspect ratio and rounding to even dims >= 64.
[[nodiscard]] std::pair<uint32_t, uint32_t> ClampDesktopResolution(uint32_t width,
                                                                   uint32_t height) noexcept;

// Clamps desktop stream bitrate sanely per transport (default <= 80 Mbps on wired-PC Wi-Fi,
// <= 50 Mbps on dual-Wi-Fi wireless-PC, <= 204.8 Mbps on USB) while respecting explicit desktop
// config overrides when present.
[[nodiscard]] uint32_t ClampDesktopBitrateKbps(uint32_t requested_kbps,
                                               common::ConnectionType conn_type,
                                               std::string_view config_json = {},
                                               bool pc_is_wired_lan = true) noexcept;

// Parses ABR config from top-level, nested "game", and nested "desktop" JSON sections.
// Auto-enables ABR on TCP desktop sessions unless explicitly disabled via "autoBitrate": false,
// applying Wi-Fi desktop-text-friendly defaults and scaling 4K floor (>= 30 Mbps wired-PC,
// >= 22 Mbps dual-Wi-Fi) for >= 2560px streams.
[[nodiscard]] media::video::AbrConfig ParseDesktopAbrConfig(
    std::string_view config_json, std::string_view description,
    common::ConnectionType conn_type, uint32_t max_stream_width = 0U,
    uint32_t max_stream_height = 0U, bool pc_is_wired_lan = true) noexcept;

// Parses optional HDR10 / color-space / full-range / mastering metadata overrides from JSON.
struct ParsedVideoColorConfig {
  std::optional<media::video::VideoColorSpace> color_space;
  std::optional<bool> full_range;
  std::optional<media::video::HdrMasteringMetadata> hdr_metadata;
};

[[nodiscard]] ParsedVideoColorConfig ParseVideoColorConfigJson(
    std::string_view config_json) noexcept;

struct SessionRuntimeConfig {
  bool enable_pipewire = true;
  bool allow_pipewire_default_switch = true;
  bool enable_udp_probe = true;
  bool allow_software_fallback = false;
  std::string udp_probe_bind_host = "0.0.0.0";
  uint32_t abr_tick_interval_ms = 50U;
  int64_t abr_startup_grace_ms = kAbrStartupGraceMs;
  std::optional<bool> pc_is_wired_lan_override;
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
  common::PackageType package_type = common::PackageType::kDynamic;
  media::video::VideoColorSpace color_space = media::video::VideoColorSpace::kSdrBt709;
  std::optional<media::video::HdrMasteringMetadata> hdr_metadata = std::nullopt;
  std::optional<bool> full_range = std::nullopt;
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

  // Reconfigures active desktop video streams in-place while preserving live audio streams,
  // EventStream (0x20C9), and UdpProbeSession channels without full session teardown.
  [[nodiscard]] std::expected<common::SessionParam, common::Result> ReconfigureVideoStreams(
      const std::vector<VideoDisplayRequest>& displays, std::string_view config_json = {});

  // Tears down all active media streams, EventStream, UdpProbeSession, and releases channels.
  void Reset();

  // Stops all streams (when stop_all is true, display_ids is empty, or all streams are stopped)
  // or tears down only the named display video streams. Returns the updated local SessionParam
  // (with empty stream lists when fully stopped), or std::nullopt if no session was active.
  [[nodiscard]] std::optional<common::SessionParam> StopDisplayStreams(
      bool stop_all, const std::vector<std::string>& display_ids);

  // Video frame ingress (routes to named stream/display or first active video stream).
  [[nodiscard]] common::Result SubmitVideoFrame(
      std::string_view stream_or_display_id, const media::video::RawVideoSurface& surface,
      const common::VideoFrameExtensionList& extensions = {});

  // Triggers an immediate keyframe on all active video streams.
  void RequestAllKeyframes(bool arm_idr_gate = false);

  // Audio config, live video config & DynamicCommandEvent hooks (WP-4 §4.2.2 & WP-6 §3.2).
  [[nodiscard]] common::Result ApplyAudioConfigJson(std::string_view json_text);
  void UpdateLiveVideoConfig(std::string_view merged_config_json);
  void HandleHmdScreenState(bool screen_on);
  void ProcessStreamingQosSample(std::string_view raw_json);
  void RecordHmdDesktopStreamingStats(
      const ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent& hmd_stats,
      int64_t now_ms = 0);
  void EnrichHmdDesktopStreamingStats(
      ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent* hmd_stats,
      int64_t now_ms = 0) const;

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
  [[nodiscard]] std::string ActiveEncoderBackendName() const;
  [[nodiscard]] bool IsHdr10Active() const noexcept;
  [[nodiscard]] bool IsAbrEnabled() const noexcept;
  [[nodiscard]] int32_t AbrTargetKbps() const noexcept;
  [[nodiscard]] int32_t AbrCeilingKbps() const noexcept;
  [[nodiscard]] int32_t AbrFloorKbps() const noexcept;
  [[nodiscard]] std::optional<ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent>
  BuildDesktopStreamingStatsProto(int64_t now_ms = 0) const;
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
    common::VideoCodecType codec = common::VideoCodecType::kH264;
    common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit;
    media::video::VideoColorSpace color_space = media::video::VideoColorSpace::kSdrBt709;
    media::video::EncoderBackendType backend = media::video::EncoderBackendType::kSoftware;
    uint32_t requested_kbps = 0U;
    int32_t ceiling_kbps = 0;
    uint32_t render_width = 0U;
    uint32_t render_height = 0U;
    uint32_t aligned_width = 0U;
    uint32_t aligned_height = 0U;
    std::shared_ptr<protocol::BoundMediaChannel> channel;
    std::shared_ptr<media::video::VideoSendStream> sender;
    std::shared_ptr<std::mutex> scale_mutex;
    std::shared_ptr<std::vector<uint8_t>> scale_scratch;
    std::shared_ptr<std::atomic<uint64_t>> mismatch_warn_count;
  };

  struct BuiltVideoStreams {
    std::vector<VideoStreamEntry> entries;
    std::vector<common::VideoStream> protos;
    std::vector<uint8_t> allocated_channels;
    std::string encoder_device_name;
    std::string encoder_backend_name;
    int32_t total_ceiling_kbps = 0;
  };

  struct SharedState {
    mutable std::recursive_mutex lifecycle_mutex;
    mutable std::mutex mutex;
    bool initialized = false;
    bool shutting_down = false;
    bool active = false;
    bool audio_started = false;
    bool media_ready = false;
    uint64_t session_epoch = 0U;

    std::shared_ptr<protocol::PeerServiceConnection> connection;
    common::SessionParam local_param{};
    common::SessionParam remote_param{};
    std::string encoder_device_name;
    std::string encoder_backend_name;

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
    media::video::AbrState last_logged_abr_state = media::video::AbrState::kNormal;
    bool last_logged_skip_encode = false;
    bool abr_timer_running = false;
    bool hmd_screen_on = true;
    bool user_audio_bypass = false;
    bool screen_off_audio_paused = false;
    bool pc_is_wired_lan = true;
    int64_t abr_grace_until_ms = 0;
    int64_t last_consumed_ka_ts_ms = -1;
    int32_t latest_qos_rx_kbps = 0;
    int64_t latest_qos_ts_ms = -1;
    int64_t latest_hmd_decode_ms = 0;
    int64_t latest_hmd_decode_ts_ms = -1;
    std::unordered_map<std::string, int64_t> latest_hmd_stream_decode_ms;
    base::TaskQueue::TimerHandle abr_timer;

    EventStreamNotifyCallback event_stream_notify_cb;
  };

  void ResetLocked();

  [[nodiscard]] std::expected<BuiltVideoStreams, common::Result> BuildVideoStreams(
      const std::shared_ptr<protocol::ChannelMultiplexer>& mux,
      common::ConnectionType conn_type, const std::vector<VideoDisplayRequest>& displays,
      std::string_view config_json, bool pc_is_wired_lan, bool is_vr_session = false);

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
