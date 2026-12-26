#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/result.h"
#include "openpico/common/video_frame.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_packetizer.h"
#include "openpico/media/video/video_stats.h"

namespace openpico::media::video {

// 3-state ABR IDR gate matching ps_engine::VideoStreamEncoder (0x1001a5e58, WP-5 §4.3).
enum class IdrGateState : uint32_t {
  kNormal = 0,
  kAwaitingIdr = 1,
  kIdrInFlight = 2,
};

struct VideoSendStreamConfig {
  std::string stream_id;
  std::string description;  // Contains "eye" -> VR scene; else Desktop
  common::PackageType package_type = common::PackageType::kDynamicExtension;
  VideoEncoderParams encoder_params{};
  int64_t idr_gate_retry_timeout_ms = 500;    // WP-5 §4.3 (0x1F4)
  int64_t keyframe_request_throttle_ms = 1000;
};

struct VideoSendStreamCounters {
  uint64_t frames_submitted = 0;
  uint64_t frames_encoded = 0;
  uint64_t frames_sent = 0;
  uint64_t keyframes_sent = 0;
  uint64_t dropped_backpressure = 0;
  uint64_t dropped_skip_encode = 0;
  uint64_t dropped_idr_gate = 0;
  uint64_t keyframe_requests_received = 0;
  uint64_t encode_errors = 0;
  uint64_t send_failures = 0;
  IdrGateState idr_gate_state = IdrGateState::kNormal;
  bool skip_encode = false;
  uint32_t current_target_kbps = 0;
  double last_encode_ms = 0.0;
  double ema_encode_ms = 0.0;
  double max_encode_ms = 0.0;
};

// Connects IVideoEncoder -> IsClosedRandomAccessPoint -> VideoPacketizer ->
// TransportMediaMetadata (media_type=2, is_closed_rap) -> outbound send callback,
// plus reverse 0xBD 0x01 IDR trigger, 3-state ABR IDR gate, and dynamic bitrate hot-update.
class VideoSendStream {
 public:
  using SendPacketCallback =
      std::function<bool(std::vector<std::byte> wire_packet,
                         const base::TransportMediaMetadata& metadata)>;

  VideoSendStream();
  ~VideoSendStream();

  VideoSendStream(const VideoSendStream&) = delete;
  VideoSendStream& operator=(const VideoSendStream&) = delete;

  // Initializes stream with an optional caller-supplied encoder (or auto-selects via
  // CreateBestEncoder when encoder == nullptr).
  [[nodiscard]] common::Result Initialize(const VideoSendStreamConfig& config,
                                          SendPacketCallback send_cb,
                                          std::unique_ptr<IVideoEncoder> encoder = nullptr);

  void Shutdown();

  // Submits one raw video frame + extensions (LayerInfo, TimeStatics, GazePoint2D, etc.).
  // Enforces skip_encode, 3-state ABR IDR gate, closed-RAP verification, CodecInfo attachment,
  // wire serialization, and TransportMediaMetadata tagging.
  [[nodiscard]] common::Result SubmitFrame(const RawVideoSurface& surface,
                                           const common::VideoFrameExtensionList& extensions = {},
                                           int64_t now_ms = 0);

  // Handles reverse-channel control packets (parses 2-byte 0xBD 0x01 keyframe requests).
  bool OnControlPacket(std::span<const std::byte> wire_data, int64_t now_ms = 0);

  // Requests an IDR frame. When arm_idr_gate is true (ABR drop/purge/skip-clear), arms the
  // 3-state IDR gate and bypasses the 1000 ms peer keyframe throttle.
  void RequestKeyframe(bool arm_idr_gate = false, int64_t now_ms = 0);

  // Toggles ABR skip-encode flag; clearing true -> false automatically arms the ABR IDR gate.
  void SetSkipEncode(bool skip, int64_t now_ms = 0);

  // Hot-updates encoder bitrate without tearing down the session.
  [[nodiscard]] common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps = 0);

  [[nodiscard]] VideoSendStreamCounters Counters() const;
  [[nodiscard]] VideoStreamStatsSnapshot Stats(int64_t now_ms = 0);
  [[nodiscard]] std::string StreamId() const;
  [[nodiscard]] EncoderBackendType ActiveBackend() const noexcept;

 private:
  // Lock hierarchy: submit_mutex_ -> mutex_ (only Initialize/SubmitFrame take submit_mutex_).
  mutable std::mutex submit_mutex_;
  mutable std::mutex mutex_;
  VideoSendStreamConfig config_{};
  SendPacketCallback send_cb_;
  std::unique_ptr<IVideoEncoder> encoder_;
  bool initialized_ = false;

  IdrGateState idr_gate_state_ = IdrGateState::kNormal;
  uint64_t idr_gate_epoch_ = 0U;
  int64_t idr_submit_ms_ = 0;
  bool skip_encode_ = false;
  bool keyframe_requested_ = false;
  int64_t last_keyframe_req_ms_ = -10000;
  uint32_t next_frame_index_ = 0;
  uint32_t current_target_kbps_ = 0;
  std::atomic<int32_t> inflight_frames_{0};
  std::atomic<EncoderBackendType> active_backend_{EncoderBackendType::kSoftware};

  uint64_t frames_submitted_ = 0;
  uint64_t frames_encoded_ = 0;
  uint64_t frames_sent_ = 0;
  uint64_t keyframes_sent_ = 0;
  uint64_t dropped_backpressure_ = 0;
  uint64_t dropped_skip_encode_ = 0;
  uint64_t dropped_idr_gate_ = 0;
  uint64_t keyframe_requests_received_ = 0;
  uint64_t encode_errors_ = 0;
  uint64_t send_failures_ = 0;
  double last_encode_ms_ = 0.0;
  double ema_encode_ms_ = 0.0;
  double max_encode_ms_ = 0.0;

  VideoStreamStatsCalculator stats_;
};

// Companion receive-side wire depacketizer & stats hook (for loopback/mock-HMD tests).
class VideoReceiveStream {
 public:
  using FrameCallback = std::function<void(common::VideoFrame frame)>;
  using SendControlCallback = std::function<bool(std::vector<std::byte> control_packet)>;

  VideoReceiveStream(common::PackageType package_type, FrameCallback on_frame,
                     SendControlCallback send_control = nullptr);

  [[nodiscard]] common::Result OnWirePacket(std::span<const std::byte> wire_packet,
                                            int64_t now_ms = 0);
  void RecordDecodedFrame(int64_t decode_ms, int64_t now_ms = 0);
  bool RequestKeyframe();
  [[nodiscard]] VideoStreamStatsSnapshot Stats(bool use_recv_fps = true, int64_t now_ms = 0);

 private:
  common::PackageType package_type_ = common::PackageType::kDynamicExtension;
  FrameCallback on_frame_;
  SendControlCallback send_control_;
  VideoStreamStatsCalculator stats_;
};

}  // namespace openpico::media::video
