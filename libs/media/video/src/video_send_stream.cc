#include "openpico/media/video/video_send_stream.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/video_frame_extensions.h"
#include "openpico/media/video/bitstream_parser.h"

namespace openpico::media::video {

namespace {

int64_t ResolveNowMs(int64_t now_ms) noexcept {
  return (now_ms > 0) ? now_ms : base::TimestampMs();
}

}  // namespace

VideoSendStream::VideoSendStream() = default;

VideoSendStream::~VideoSendStream() { Shutdown(); }

common::Result VideoSendStream::Initialize(const VideoSendStreamConfig& config,
                                           SendPacketCallback send_cb,
                                           std::unique_ptr<IVideoEncoder> encoder) {
  if (!send_cb) {
    return common::errors::engine::kInvalidMediaTransportCallback.ToResult();
  }
  if (config.package_type == common::PackageType::kRtp ||
      config.package_type == common::PackageType::kUndefined) {
    return common::errors::engine::kNotSupported.ToResult();
  }

  std::unique_ptr<IVideoEncoder> chosen = std::move(encoder);
  if (chosen) {
    const common::Result init_res = chosen->Initialize(config.encoder_params);
    if (!init_res.ok()) return init_res;
  } else {
    chosen = CreateBestEncoder(config.encoder_params);
    if (!chosen) {
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
  }

  std::lock_guard<std::mutex> submit_lock(submit_mutex_);
  std::lock_guard<std::mutex> lock(mutex_);
  if (encoder_) {
    encoder_->Shutdown();
  }
  config_ = config;
  send_cb_ = std::move(send_cb);
  active_backend_.store(chosen->BackendType(), std::memory_order_release);
  encoder_ = std::move(chosen);
  initialized_ = true;

  idr_gate_state_ = IdrGateState::kNormal;
  idr_gate_epoch_ = 0U;
  idr_submit_ms_ = 0;
  skip_encode_ = false;
  keyframe_requested_ = true;  // First frame is always IDR.
  last_keyframe_req_ms_ = -10000;
  next_frame_index_ = 0U;
  current_target_kbps_ = config_.encoder_params.target_kbps;

  frames_submitted_ = 0U;
  frames_encoded_ = 0U;
  frames_sent_ = 0U;
  keyframes_sent_ = 0U;
  dropped_backpressure_ = 0U;
  dropped_skip_encode_ = 0U;
  dropped_idr_gate_ = 0U;
  keyframe_requests_received_ = 0U;
  encode_errors_ = 0U;
  send_failures_ = 0U;
  last_encode_ms_ = 0.0;
  ema_encode_ms_ = 0.0;
  max_encode_ms_ = 0.0;
  stats_.Reset();
  return common::Result::Ok();
}

void VideoSendStream::Shutdown() {
  std::unique_ptr<IVideoEncoder> enc_to_stop;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    initialized_ = false;
    send_cb_ = nullptr;
    active_backend_.store(EncoderBackendType::kSoftware, std::memory_order_release);
    enc_to_stop = std::move(encoder_);
  }
  if (enc_to_stop) {
    enc_to_stop->Shutdown();
  }
}

common::Result VideoSendStream::SubmitFrame(const RawVideoSurface& surface,
                                            const common::VideoFrameExtensionList& extensions,
                                            int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);

  // Enforce max in-flight depth <= 2 matching VideoToolboxEncoder::EncodeFrame (WP-5 §4.4).
  const int32_t prev_inflight = inflight_frames_.fetch_add(1, std::memory_order_acq_rel);
  if (prev_inflight >= 2) {
    inflight_frames_.fetch_sub(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(mutex_);
    ++frames_submitted_;
    ++dropped_backpressure_;
    return common::Result::Ok();
  }

  struct InflightGuard {
    std::atomic<int32_t>& counter;
    ~InflightGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
  } guard{inflight_frames_};

  // Serialize encode -> wire send ordering across concurrent SubmitFrame threads while still
  // unlocking mutex_ around send_cb_copy so re-entrant control/counter callbacks never deadlock.
  std::lock_guard<std::mutex> submit_lock(submit_mutex_);
  std::unique_lock<std::mutex> lock(mutex_);
  if (!initialized_ || !encoder_ || !send_cb_) {
    return common::errors::engine::kInvalidEncoder.ToResult();
  }
  ++frames_submitted_;

  // 3-state ABR IDR gate (WP-5 §4.3, VideoStreamEncoder::OnFrame 0x1001a5e58).
  bool force_idr = false;
  bool gate_entered_inflight = false;
  const bool prev_keyframe_requested = keyframe_requested_;
  if (idr_gate_state_ == IdrGateState::kIdrInFlight) {
    if ((ts_ms - idr_submit_ms_) >= config_.idr_gate_retry_timeout_ms) {
      // Timed out awaiting closed RAP -> retry IDR submission immediately.
      idr_gate_state_ = IdrGateState::kAwaitingIdr;
    } else {
      ++dropped_idr_gate_;
      return common::Result::Ok();
    }
  }

  if (idr_gate_state_ == IdrGateState::kAwaitingIdr) {
    idr_gate_state_ = IdrGateState::kIdrInFlight;
    idr_submit_ms_ = ts_ms;
    gate_entered_inflight = true;
    force_idr = true;
    keyframe_requested_ = false;
  } else {
    // Normal state: respect ABR skip_encode first.
    if (skip_encode_) {
      ++dropped_skip_encode_;
      return common::Result::Ok();
    }
    if (keyframe_requested_) {
      force_idr = true;
      keyframe_requested_ = false;
    }
  }

  auto restore_idr_on_failure = [&]() {
    if (gate_entered_inflight && idr_gate_state_ == IdrGateState::kIdrInFlight) {
      idr_gate_state_ = IdrGateState::kAwaitingIdr;
    }
    if (force_idr || prev_keyframe_requested) {
      keyframe_requested_ = true;
      if (encoder_) encoder_->RequestKeyframe();
    }
  };

  RawVideoSurface effective_surface = surface;
  if (effective_surface.frame_index == 0U && next_frame_index_ > 0U) {
    effective_surface.frame_index = next_frame_index_;
  }
  const uint32_t frame_idx = effective_surface.frame_index;
  next_frame_index_ = frame_idx + 1U;

  auto encoded = encoder_->Encode(effective_surface, force_idr);
  if (!encoded.has_value()) {
    ++encode_errors_;
    restore_idr_on_failure();
    return encoded.error();
  }
  ++frames_encoded_;

  const int64_t encode_ms =
      std::max<int64_t>(0, encoded->encode_finish_ms - encoded->encode_start_ms);
  const double encode_ms_precise = (encoded->encode_duration_us > 0)
                                       ? (static_cast<double>(encoded->encode_duration_us) / 1000.0)
                                       : static_cast<double>(encode_ms);
  last_encode_ms_ = encode_ms_precise;
  ema_encode_ms_ = (frames_encoded_ == 1U)
                       ? encode_ms_precise
                       : (ema_encode_ms_ * 0.875 + encode_ms_precise * 0.125);
  if (encode_ms_precise > max_encode_ms_) {
    max_encode_ms_ = encode_ms_precise;
  }

  const auto codec = config_.encoder_params.codec;
  const bool is_closed_rap = encoded->nal_flags_verified
                                 ? encoded->is_closed_rap
                                 : IsClosedRandomAccessPoint(codec, encoded->bitstream);
  const bool is_keyframe =
      encoded->nal_flags_verified
          ? (is_closed_rap || encoded->is_keyframe)
          : (is_closed_rap || IsKeyFrame(codec, encoded->bitstream));

  // Release 3-state ABR IDR gate ONLY after a true closed RAP is confirmed AND sent (WP-5 §4.3).
  bool release_gate_on_send_ok = false;
  if (idr_gate_state_ == IdrGateState::kIdrInFlight) {
    if (!is_closed_rap) {
      ++dropped_idr_gate_;
      return common::Result::Ok();
    }
    release_gate_on_send_ok = true;
  }

  common::VideoFrameExtensionCodecInfo codec_info{};
  codec_info.codec_type = codec;
  codec_info.frame_type =
      is_keyframe ? common::VideoFrameType::kKeyFrame : common::VideoFrameType::kDelta;
  codec_info.start_timestamp_ms = encoded->encode_start_ms;
  codec_info.finish_timestamp_ms = encoded->encode_finish_ms;
  codec_info.video_full_range_flag = encoded->full_range_flag;
  codec_info.bit_depth = config_.encoder_params.bit_depth;

  std::vector<std::byte> wire_packet = SerializeVideoPacket(
      config_.package_type, frame_idx, encoded->bitstream, extensions, &codec_info);
  if (wire_packet.empty()) {
    restore_idr_on_failure();
    return common::errors::engine::kMemoryError.ToResult();
  }

  base::TransportMediaMetadata meta{};
  meta.media_type = 2U;  // Encoded video (WP-2 / WP-5 §1)
  meta.frame_index = frame_idx;
  meta.droppable = !is_closed_rap;
  meta.is_closed_rap = is_closed_rap;

  int64_t pre_encode_ms = 0;
  int64_t gpu_render_ms = 0;
  if (const auto* ts = extensions.Find<common::VideoFrameExtensionTimeStatics>()) {
    if (ts->capture_start_timestamp_ns > 0) {
      pre_encode_ms = std::max<int64_t>(
          0, encoded->encode_start_ms - (ts->capture_start_timestamp_ns / 1000000LL));
    }
    gpu_render_ms = std::max<int64_t>(0, ts->gpu_render_time_ns / 1000000LL);
  }

  const size_t packet_bytes = wire_packet.size();
  const uint64_t gate_epoch = idr_gate_epoch_;
  SendPacketCallback send_cb_copy = send_cb_;
  // Release mutex_ before invoking user transport callback to prevent re-entrant deadlocks.
  lock.unlock();
  const bool sent = send_cb_copy(std::move(wire_packet), meta);
  lock.lock();

  if (!sent) {
    ++send_failures_;
    // Any transport send failure (including a failed IDR send!) must re-arm ABR IDR gate.
    if (initialized_) {
      idr_gate_state_ = IdrGateState::kAwaitingIdr;
      ++idr_gate_epoch_;
      keyframe_requested_ = true;
      if (encoder_) encoder_->RequestKeyframe();
    }
    return common::errors::service::kTransportError.ToResult();
  }

  if (release_gate_on_send_ok && idr_gate_epoch_ == gate_epoch &&
      idr_gate_state_ == IdrGateState::kIdrInFlight) {
    idr_gate_state_ = IdrGateState::kNormal;
  }

  ++frames_sent_;
  if (is_closed_rap) ++keyframes_sent_;
  stats_.InsertReceiveFrame(frame_idx, static_cast<int64_t>(packet_bytes), pre_encode_ms, encode_ms,
                            gpu_render_ms, pre_encode_ms + encode_ms + gpu_render_ms, ts_ms);
  return common::Result::Ok();
}

bool VideoSendStream::OnControlPacket(std::span<const std::byte> wire_data, int64_t now_ms) {
  const uint8_t pkt_type = ParseControlPacket(wire_data);
  if (pkt_type != kControlPacketTypeKeyframeRequest) return false;
  RequestKeyframe(false, now_ms);
  return true;
}

void VideoSendStream::RequestKeyframe(bool arm_idr_gate, int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  std::lock_guard<std::mutex> lock(mutex_);
  ++keyframe_requests_received_;
  if (arm_idr_gate) {
    // ABR IDR gate bypasses 1000 ms peer keyframe throttle (WP-5 §4.3).
    idr_gate_state_ = IdrGateState::kAwaitingIdr;
    ++idr_gate_epoch_;
    keyframe_requested_ = true;
    if (encoder_) encoder_->RequestKeyframe();
    return;
  }
  if ((ts_ms - last_keyframe_req_ms_) >= config_.keyframe_request_throttle_ms) {
    last_keyframe_req_ms_ = ts_ms;
    keyframe_requested_ = true;
    if (encoder_) encoder_->RequestKeyframe();
  }
}

void VideoSendStream::SetSkipEncode(bool skip, int64_t now_ms) {
  (void)now_ms;
  std::lock_guard<std::mutex> lock(mutex_);
  const bool was_skipping = skip_encode_;
  skip_encode_ = skip;
  // Clearing skip_encode (true -> false) immediately arms ABR IDR gate (WP-5 §5.3 #4).
  if (was_skipping && !skip_encode_) {
    idr_gate_state_ = IdrGateState::kAwaitingIdr;
    ++idr_gate_epoch_;
    keyframe_requested_ = true;
    if (encoder_) encoder_->RequestKeyframe();
  }
}

common::Result VideoSendStream::UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || !encoder_) {
    return common::errors::engine::kInvalidEncoder.ToResult();
  }
  const common::Result res = encoder_->UpdateBitrate(target_kbps, max_kbps);
  if (res.ok()) {
    current_target_kbps_ = target_kbps;
  }
  return res;
}

VideoSendStreamCounters VideoSendStream::Counters() const {
  std::lock_guard<std::mutex> lock(mutex_);
  VideoSendStreamCounters c{};
  c.frames_submitted = frames_submitted_;
  c.frames_encoded = frames_encoded_;
  c.frames_sent = frames_sent_;
  c.keyframes_sent = keyframes_sent_;
  c.dropped_backpressure = dropped_backpressure_;
  c.dropped_skip_encode = dropped_skip_encode_;
  c.dropped_idr_gate = dropped_idr_gate_;
  c.keyframe_requests_received = keyframe_requests_received_;
  c.encode_errors = encode_errors_;
  c.send_failures = send_failures_;
  c.idr_gate_state = idr_gate_state_;
  c.skip_encode = skip_encode_;
  c.current_target_kbps = current_target_kbps_;
  c.last_encode_ms = last_encode_ms_;
  c.ema_encode_ms = ema_encode_ms_;
  c.max_encode_ms = max_encode_ms_;
  return c;
}

VideoStreamStatsSnapshot VideoSendStream::Stats(int64_t now_ms) {
  return stats_.GetStats(true, ResolveNowMs(now_ms));
}

std::string VideoSendStream::StreamId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_.stream_id;
}

EncoderBackendType VideoSendStream::ActiveBackend() const noexcept {
  return active_backend_.load(std::memory_order_acquire);
}

VideoReceiveStream::VideoReceiveStream(common::PackageType package_type, FrameCallback on_frame,
                                       SendControlCallback send_control)
    : package_type_(package_type),
      on_frame_(std::move(on_frame)),
      send_control_(std::move(send_control)) {}

common::Result VideoReceiveStream::OnWirePacket(std::span<const std::byte> wire_packet,
                                                int64_t now_ms) {
  const int64_t ts_ms = ResolveNowMs(now_ms);
  ReceivedFrameTiming timing{};
  auto parsed = DeserializeVideoPacket(package_type_, wire_packet, &timing, true);
  if (!parsed.has_value()) {
    return parsed.error();
  }

  if (timing.valid) {
    int64_t total_ms = timing.pre_encode_ms + timing.encode_duration_ms + timing.gpu_render_ms;
    if (timing.pose_generated_tm_ns > 0) {
      const int64_t diff_ms = ts_ms - (timing.pose_generated_tm_ns / 1000000LL);
      if (diff_ms >= 0 && diff_ms < 60000) {
        total_ms = diff_ms;
      }
    }
    stats_.InsertReceiveFrame(timing.frame_index, static_cast<int64_t>(wire_packet.size()),
                              timing.pre_encode_ms, timing.encode_duration_ms, timing.gpu_render_ms,
                              total_ms, ts_ms);
  } else {
    stats_.InsertReceiveFrame(parsed->frame_index, static_cast<int64_t>(wire_packet.size()), 0, 0,
                              0, 0, ts_ms);
  }

  if (on_frame_) {
    on_frame_(std::move(*parsed));
  }
  return common::Result::Ok();
}

void VideoReceiveStream::RecordDecodedFrame(int64_t decode_ms, int64_t now_ms) {
  stats_.InsertDecodedFrame(decode_ms, ResolveNowMs(now_ms));
}

bool VideoReceiveStream::RequestKeyframe() {
  if (!send_control_) return false;
  const auto pkt = SerializeControlPacket(kControlPacketTypeKeyframeRequest);
  return send_control_(std::vector<std::byte>(pkt.begin(), pkt.end()));
}

VideoStreamStatsSnapshot VideoReceiveStream::Stats(bool use_recv_fps, int64_t now_ms) {
  return stats_.GetStats(use_recv_fps, ResolveNowMs(now_ms));
}

}  // namespace openpico::media::video
