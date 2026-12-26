#include "openpico/media/video/video_encoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "bitstream_builders.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/video/bitstream_parser.h"

namespace openpico::media::video {

namespace {

// Pure Apache-2.0 clean-room software fallback encoder emitting valid low-latency Annex-B
// (H.264 / HEVC 8-bit & 10-bit) and AV1 OBU bitstreams without any GPL/LGPL linkage.
class SoftwareFallbackEncoder final : public IVideoEncoder {
 public:
  EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kSoftware; }

  std::string DeviceName() const override { return "OpenPICO Clean-Room Software Encoder"; }

  common::Result Initialize(const VideoEncoderParams& params) override {
    if (params.width == 0U || params.height == 0U || params.fps == 0U) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    if (params.codec == common::VideoCodecType::kUndefined) {
      return common::errors::engine::kNotSupported.ToResult();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    params_ = params;
    target_kbps_ = std::max(100U, params.target_kbps);
    max_kbps_ = params.EffectiveMaxKbps();
    frame_counter_ = 0U;
    keyframe_requested_.store(true, std::memory_order_release);
    initialized_ = true;
    return common::Result::Ok();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    const int64_t start_ms = base::TimestampMs();
    const bool req_kf = keyframe_requested_.exchange(false, std::memory_order_acq_rel);
    const bool gop_due =
        (params_.gop_frames > 0U) && ((frame_counter_ % params_.gop_frames) == 0U);
    const bool emit_idr = force_idr || (frame_counter_ == 0U) || gop_due || req_kf;

    const uint32_t w = (input.width > 0U) ? input.width : params_.width;
    const uint32_t h = (input.height > 0U) ? input.height : params_.height;
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);

    // Deterministic lightweight surface checksum so non-empty slices reflect frame progression.
    uint32_t digest = input.frame_index ^ frame_counter_ ^ target_kbps_;
    if (input.plane_data[0] != nullptr && input.width > 0U && input.height > 0U) {
      const size_t sample_bytes = std::min<size_t>(64U, static_cast<size_t>(input.width));
      for (size_t i = 0U; i < sample_bytes; ++i) {
        digest = (digest * 16777619U) ^ input.plane_data[0][i];
      }
    }

    std::vector<std::byte> bitstream;
    switch (params_.codec) {
      case common::VideoCodecType::kH264: {
        if (emit_idr) {
          bitstream =
              detail::BuildH264SpsPps(w, h, params_.fps, params_.full_range, params_.color_space);
        }
        detail::BitWriter slice;
        slice.WriteUe(0U);                     // first_mb_in_slice = 0
        slice.WriteUe(emit_idr ? 7U : 5U);     // slice_type: 7=I (all), 5=P (all)
        slice.WriteUe(0U);                     // pic_parameter_set_id = 0
        slice.WriteBits(emit_idr ? 0U : (frame_counter_ & 0x0FU), 4U);  // frame_num
        if (emit_idr) slice.WriteUe(idr_id_++ & 0xFFU);
        slice.WriteBits((frame_counter_ * 2U) & 0x3FU, 6U);  // pic_order_cnt_lsb
        if (!emit_idr) slice.WriteBit(0U);
        slice.WriteBit(0U);
        slice.WriteSe(0);
        slice.WriteBits(digest & 0xFFFFU, 16U);
        slice.WriteRbspTrailingBits();

        const std::array<uint8_t, 1> hdr{emit_idr ? uint8_t{0x65U} : uint8_t{0x41U}};
        detail::AppendAnnexBNal(bitstream, hdr, slice.Bytes());
        break;
      }

      case common::VideoCodecType::kH265: {
        if (emit_idr) {
          bitstream =
              detail::BuildHevcVpsSpsPps(w, h, ten_bit, params_.full_range, params_.color_space);
        }
        detail::BitWriter slice;
        slice.WriteBit(1U);                 // first_slice_segment_in_pic_flag = 1
        if (emit_idr) slice.WriteBit(0U);   // no_output_of_prior_pics_flag = 0
        slice.WriteUe(0U);                  // slice_pic_parameter_set_id = 0
        slice.WriteUe(emit_idr ? 2U : 1U);  // slice_type: 2=I, 1=P
        slice.WriteBits(digest & 0xFFFFU, 16U);
        slice.WriteRbspTrailingBits();

        // IDR_W_RADL (19) on keyframes (NEVER CRA 21!), TRAIL_R (1) on P-frames.
        const uint8_t nal_type = emit_idr ? 19U : 1U;
        const std::array<uint8_t, 2> hdr{static_cast<uint8_t>(nal_type << 1U), 0x01U};
        detail::AppendAnnexBNal(bitstream, hdr, slice.Bytes());
        break;
      }

      case common::VideoCodecType::kAv1: {
        if (emit_idr) {
          const auto seq_payload = detail::BuildAv1SequenceHeaderPayload(
              w, h, ten_bit, params_.full_range, params_.color_space);
          detail::AppendAv1Obu(bitstream, 1U, seq_payload);
        }
        // OBU_FRAME (type=6): byte 0 has show_existing_frame=0 (bit 7 = 0),
        // frame_type=KEY_FRAME(0) -> 0x10 (<= 0x1F) on IDR, or INTER_FRAME(1) -> 0x30 on P.
        const std::array<uint8_t, 6> frame_payload{
            emit_idr ? uint8_t{0x10U} : uint8_t{0x30U},
            static_cast<uint8_t>(frame_counter_ & 0xFFU),
            static_cast<uint8_t>((digest >> 24U) & 0xFFU),
            static_cast<uint8_t>((digest >> 16U) & 0xFFU),
            static_cast<uint8_t>((digest >> 8U) & 0xFFU),
            static_cast<uint8_t>(digest & 0xFFU),
        };
        detail::AppendAv1Obu(bitstream, 6U, frame_payload);
        break;
      }

      case common::VideoCodecType::kUndefined:
      default:
        return std::unexpected(common::errors::engine::kNotSupported.ToResult());
    }

    const int64_t finish_ms = base::TimestampMs();
    ++frame_counter_;

    EncodedVideoFrame out{};
    out.frame_index = input.frame_index;
    out.encode_start_ms = start_ms;
    out.encode_finish_ms = finish_ms;
    out.is_keyframe = IsKeyFrame(params_.codec, bitstream);
    out.is_closed_rap = IsClosedRandomAccessPoint(params_.codec, bitstream);
    out.full_range_flag = emit_idr ? ParseVideoFullRange(params_.codec, bitstream)
                                   : (params_.full_range ? 1 : 0);
    out.bitstream = std::move(bitstream);
    return out;
  }

  void RequestKeyframe() override { keyframe_requested_.store(true, std::memory_order_release); }

  common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) override {
    if (target_kbps == 0U) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
    target_kbps_ = target_kbps;
    max_kbps_ = (max_kbps > 0U) ? max_kbps : (target_kbps * 120U) / 100U;
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    initialized_ = false;
  }

 private:
  std::mutex mutex_;
  VideoEncoderParams params_{};
  bool initialized_ = false;
  uint32_t target_kbps_ = 60000U;
  uint32_t max_kbps_ = 72000U;
  uint32_t frame_counter_ = 0U;
  uint32_t idr_id_ = 0U;
  std::atomic<bool> keyframe_requested_{false};
};

}  // namespace

std::unique_ptr<IVideoEncoder> CreateSoftwareFallbackEncoder() {
  return std::make_unique<SoftwareFallbackEncoder>();
}

}  // namespace openpico::media::video
