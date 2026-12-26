#include "openpico/media/video/video_packetizer.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "openpico/common/error_codes.h"
#include "openpico/common/video_frame_extensions.h"

namespace openpico::media::video {

namespace {

constexpr uint16_t kExtTypeLayerInfo = 1U;
constexpr uint16_t kExtTypeTimeStatics = 2U;
constexpr uint16_t kExtTypeCodecInfo = 3U;
constexpr uint16_t kExtTypeAlphaBlend = 6U;
constexpr uint16_t kExtTypePassthroughLayers = 7U;
constexpr uint16_t kExtTypeDepth = 8U;
constexpr uint16_t kExtTypeGazePoint2D = 9U;

void WriteBe16(std::byte* dst, uint16_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[1] = static_cast<std::byte>(v & 0xFFU);
}

void WriteBe32(std::byte* dst, uint32_t v) noexcept {
  dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(v & 0xFFU);
}

void WriteBe64(std::byte* dst, uint64_t v) noexcept {
  for (size_t i = 0U; i < 8U; ++i) {
    dst[i] = static_cast<std::byte>((v >> ((7U - i) * 8U)) & 0xFFU);
  }
}

void WriteLeFloat(std::byte* dst, float v) noexcept {
  const uint32_t bits = std::bit_cast<uint32_t>(v);
  dst[0] = static_cast<std::byte>(bits & 0xFFU);
  dst[1] = static_cast<std::byte>((bits >> 8U) & 0xFFU);
  dst[2] = static_cast<std::byte>((bits >> 16U) & 0xFFU);
  dst[3] = static_cast<std::byte>((bits >> 24U) & 0xFFU);
}

uint16_t ReadBe16(const std::byte* src) noexcept {
  return static_cast<uint16_t>((static_cast<uint16_t>(static_cast<uint8_t>(src[0])) << 8U) |
                               static_cast<uint16_t>(static_cast<uint8_t>(src[1])));
}

uint32_t ReadBe32(const std::byte* src) noexcept {
  return (static_cast<uint32_t>(static_cast<uint8_t>(src[0])) << 24U) |
         (static_cast<uint32_t>(static_cast<uint8_t>(src[1])) << 16U) |
         (static_cast<uint32_t>(static_cast<uint8_t>(src[2])) << 8U) |
         static_cast<uint32_t>(static_cast<uint8_t>(src[3]));
}

uint64_t ReadBe64(const std::byte* src) noexcept {
  uint64_t v = 0U;
  for (size_t i = 0U; i < 8U; ++i) {
    v = (v << 8U) | static_cast<uint64_t>(static_cast<uint8_t>(src[i]));
  }
  return v;
}

float ReadLeFloat(const std::byte* src) noexcept {
  const uint32_t bits = static_cast<uint32_t>(static_cast<uint8_t>(src[0])) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(src[1])) << 8U) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(src[2])) << 16U) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(src[3])) << 24U);
  return std::bit_cast<float>(bits);
}

void AppendBe16(std::vector<std::byte>& out, uint16_t v) {
  const size_t pos = out.size();
  out.resize(pos + 2U);
  WriteBe16(out.data() + pos, v);
}

void AppendBe32(std::vector<std::byte>& out, uint32_t v) {
  const size_t pos = out.size();
  out.resize(pos + 4U);
  WriteBe32(out.data() + pos, v);
}

void AppendBe64(std::vector<std::byte>& out, uint64_t v) {
  const size_t pos = out.size();
  out.resize(pos + 8U);
  WriteBe64(out.data() + pos, v);
}

void AppendLeFloat(std::vector<std::byte>& out, float v) {
  const size_t pos = out.size();
  out.resize(pos + 4U);
  WriteLeFloat(out.data() + pos, v);
}

// Serializes wire-eligible VideoFrameExtension into TLV record; returns true if emitted.
bool AppendExtensionTlv(std::vector<std::byte>& out, const common::VideoFrameExtension& ext) {
  switch (ext.ExtensionType()) {
    case common::VideoFrameExtensionType::kLayerInfo: {
      const auto& li = static_cast<const common::VideoFrameExtensionLayerInfo&>(ext);
      AppendBe16(out, kExtTypeLayerInfo);
      AppendBe32(out, 28U);
      AppendLeFloat(out, li.pose.orientation.x);
      AppendLeFloat(out, li.pose.orientation.y);
      AppendLeFloat(out, li.pose.orientation.z);
      AppendLeFloat(out, li.pose.orientation.w);
      AppendLeFloat(out, li.pose.position.x);
      AppendLeFloat(out, li.pose.position.y);
      AppendLeFloat(out, li.pose.position.z);
      return true;
    }
    case common::VideoFrameExtensionType::kTimeStatics: {
      const auto& ts = static_cast<const common::VideoFrameExtensionTimeStatics&>(ext);
      AppendBe16(out, kExtTypeTimeStatics);
      AppendBe32(out, 24U);
      AppendBe64(out, static_cast<uint64_t>(ts.pose_generated_timestamp_ns));
      AppendBe64(out, static_cast<uint64_t>(ts.capture_start_timestamp_ns));
      AppendBe64(out, static_cast<uint64_t>(ts.gpu_render_time_ns));
      return true;
    }
    case common::VideoFrameExtensionType::kCodecInfo: {
      const auto& ci = static_cast<const common::VideoFrameExtensionCodecInfo&>(ext);
      AppendBe16(out, kExtTypeCodecInfo);
      AppendBe32(out, 16U);
      AppendBe64(out, static_cast<uint64_t>(ci.start_timestamp_ms));
      AppendBe64(out, static_cast<uint64_t>(ci.finish_timestamp_ms));
      return true;
    }
    case common::VideoFrameExtensionType::kAlphaBlend: {
      const auto& ab = static_cast<const common::VideoFrameExtensionAlphaBlend&>(ext);
      AppendBe16(out, kExtTypeAlphaBlend);
      AppendBe32(out, 17U);
      AppendBe64(out, static_cast<uint64_t>(ab.environment_blend_mode));
      AppendBe64(out, static_cast<uint64_t>(ab.composition_layer_flags));
      out.push_back(static_cast<std::byte>(ab.use_alpha_blend_fb_extension ? 1U : 0U));
      return true;
    }
    case common::VideoFrameExtensionType::kPassthroughLayers: {
      const auto& pl = static_cast<const common::VideoFrameExtensionPassthroughLayers&>(ext);
      if (pl.passthroughlayers.size() > (std::numeric_limits<uint32_t>::max() - 4U) / 8U) {
        return false;
      }
      const uint32_t count = static_cast<uint32_t>(pl.passthroughlayers.size());
      const uint32_t payload_len = 4U + count * 8U;
      AppendBe16(out, kExtTypePassthroughLayers);
      AppendBe32(out, payload_len);
      AppendBe32(out, count);
      for (const uint64_t layer_id : pl.passthroughlayers) {
        AppendBe64(out, layer_id);
      }
      return true;
    }
    case common::VideoFrameExtensionType::kDepth: {
      const auto& d = static_cast<const common::VideoFrameExtensionDepth&>(ext);
      if (d.rawdata.size() > std::numeric_limits<uint32_t>::max() - 20U) {
        return false;
      }
      const uint32_t raw_len = static_cast<uint32_t>(d.rawdata.size());
      AppendBe16(out, kExtTypeDepth);
      AppendBe32(out, 20U + raw_len);
      AppendLeFloat(out, d.near_z);
      AppendLeFloat(out, d.far_z);
      AppendLeFloat(out, d.minz);
      AppendLeFloat(out, d.maxz);
      AppendBe32(out, raw_len);
      if (raw_len > 0U) {
        const size_t pos = out.size();
        out.resize(pos + raw_len);
        std::memcpy(out.data() + pos, d.rawdata.data(), raw_len);
      }
      return true;
    }
    case common::VideoFrameExtensionType::kGazePoint2D: {
      const auto& gp = static_cast<const common::VideoFrameExtensionGazePoint2D&>(ext);
      AppendBe16(out, kExtTypeGazePoint2D);
      AppendBe32(out, 8U);
      AppendLeFloat(out, gp.x);
      AppendLeFloat(out, gp.y);
      return true;
    }
    case common::VideoFrameExtensionType::kView:
    case common::VideoFrameExtensionType::kDisplayInfo:
    case common::VideoFrameExtensionType::kExternalOffscreenFrameMetadata:
    default:
      // Local-only extensions are intentionally skipped without incrementing extension_count.
      return false;
  }
}

bool ParseExtensionTlv(uint16_t ext_type, std::span<const std::byte> payload,
                       common::VideoFrameExtensionList& out_list) {
  switch (ext_type) {
    case kExtTypeLayerInfo: {
      if (payload.size() != 28U) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionLayerInfo>();
      ext->pose.orientation.x = ReadLeFloat(payload.data() + 0U);
      ext->pose.orientation.y = ReadLeFloat(payload.data() + 4U);
      ext->pose.orientation.z = ReadLeFloat(payload.data() + 8U);
      ext->pose.orientation.w = ReadLeFloat(payload.data() + 12U);
      ext->pose.position.x = ReadLeFloat(payload.data() + 16U);
      ext->pose.position.y = ReadLeFloat(payload.data() + 20U);
      ext->pose.position.z = ReadLeFloat(payload.data() + 24U);
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypeTimeStatics: {
      if (payload.size() != 24U) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionTimeStatics>();
      ext->pose_generated_timestamp_ns = static_cast<int64_t>(ReadBe64(payload.data() + 0U));
      ext->capture_start_timestamp_ns = static_cast<int64_t>(ReadBe64(payload.data() + 8U));
      ext->gpu_render_time_ns = static_cast<int64_t>(ReadBe64(payload.data() + 16U));
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypeCodecInfo: {
      if (payload.size() != 16U) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionCodecInfo>();
      ext->start_timestamp_ms = static_cast<int64_t>(ReadBe64(payload.data() + 0U));
      ext->finish_timestamp_ms = static_cast<int64_t>(ReadBe64(payload.data() + 8U));
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypeAlphaBlend: {
      if (payload.size() != 17U) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionAlphaBlend>();
      ext->environment_blend_mode = static_cast<int64_t>(ReadBe64(payload.data() + 0U));
      ext->composition_layer_flags = static_cast<int64_t>(ReadBe64(payload.data() + 8U));
      ext->use_alpha_blend_fb_extension = static_cast<uint8_t>(payload[16]) != 0U;
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypePassthroughLayers: {
      if (payload.size() < 4U) return false;
      const uint32_t count = ReadBe32(payload.data());
      if (static_cast<uint64_t>(count) * 8ULL + 4ULL != payload.size()) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionPassthroughLayers>();
      ext->passthroughlayers.reserve(count);
      for (uint32_t i = 0U; i < count; ++i) {
        const size_t offset = 4U + static_cast<size_t>(i) * 8U;
        ext->passthroughlayers.push_back(ReadBe64(payload.data() + offset));
      }
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypeDepth: {
      if (payload.size() < 20U) return false;
      const uint32_t raw_len = ReadBe32(payload.data() + 16U);
      if (static_cast<uint64_t>(raw_len) + 20ULL != payload.size()) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionDepth>();
      ext->near_z = ReadLeFloat(payload.data() + 0U);
      ext->far_z = ReadLeFloat(payload.data() + 4U);
      ext->minz = ReadLeFloat(payload.data() + 8U);
      ext->maxz = ReadLeFloat(payload.data() + 12U);
      ext->rawdata.resize(raw_len);
      if (raw_len > 0U) {
        std::memcpy(ext->rawdata.data(), payload.data() + 20U, raw_len);
      }
      out_list.Set(std::move(ext));
      return true;
    }
    case kExtTypeGazePoint2D: {
      if (payload.size() != 8U) return false;
      auto ext = std::make_unique<common::VideoFrameExtensionGazePoint2D>();
      ext->x = ReadLeFloat(payload.data() + 0U);
      ext->y = ReadLeFloat(payload.data() + 4U);
      out_list.Set(std::move(ext));
      return true;
    }
    default:
      // Unknown TLV type: bounds already verified by caller, safely skip for forward compat.
      return true;
  }
}

}  // namespace

std::array<std::byte, kControlPacketSize> SerializeControlPacket(uint8_t packet_type) noexcept {
  return {static_cast<std::byte>(kControlPacketMagic), static_cast<std::byte>(packet_type)};
}

uint8_t ParseControlPacket(std::span<const std::byte> wire_data) noexcept {
  if (wire_data.size() < kControlPacketSize) return kControlPacketTypeInvalid;
  const uint8_t magic = static_cast<uint8_t>(wire_data[0]);
  const uint8_t type = static_cast<uint8_t>(wire_data[1]);
  if (magic != kControlPacketMagic) return kControlPacketTypeInvalid;
  if (type != kControlPacketTypeKeyframeRequest) return kControlPacketTypeInvalid;
  return type;
}

std::array<std::byte, kDynamicVideoHeaderSize> PicoDynamicPacketHeader::Serialize() const noexcept {
  std::array<std::byte, kDynamicVideoHeaderSize> buf{};
  WriteBe32(buf.data() + 0x00U, frame_index);
  WriteLeFloat(buf.data() + 0x04U, pose.orientation.x);
  WriteLeFloat(buf.data() + 0x08U, pose.orientation.y);
  WriteLeFloat(buf.data() + 0x0CU, pose.orientation.z);
  WriteLeFloat(buf.data() + 0x10U, pose.orientation.w);
  WriteLeFloat(buf.data() + 0x14U, pose.position.x);
  WriteLeFloat(buf.data() + 0x18U, pose.position.y);
  WriteLeFloat(buf.data() + 0x1CU, pose.position.z);
  WriteLeFloat(buf.data() + 0x20U, gaze_point_x);
  WriteLeFloat(buf.data() + 0x24U, gaze_point_y);
  WriteBe64(buf.data() + 0x28U, static_cast<uint64_t>(pose_generated_tm_ns));
  WriteBe32(buf.data() + 0x30U, pre_encode_ms);
  WriteBe32(buf.data() + 0x34U, encode_duration_ms);
  WriteBe32(buf.data() + 0x38U, gpu_render_time);
  return buf;
}

bool PicoDynamicPacketHeader::Parse(std::span<const std::byte> wire_header,
                                    PicoDynamicPacketHeader* out) noexcept {
  if (out == nullptr || wire_header.size() < kDynamicVideoHeaderSize) return false;
  out->frame_index = ReadBe32(wire_header.data() + 0x00U);
  out->pose.orientation.x = ReadLeFloat(wire_header.data() + 0x04U);
  out->pose.orientation.y = ReadLeFloat(wire_header.data() + 0x08U);
  out->pose.orientation.z = ReadLeFloat(wire_header.data() + 0x0CU);
  out->pose.orientation.w = ReadLeFloat(wire_header.data() + 0x10U);
  out->pose.position.x = ReadLeFloat(wire_header.data() + 0x14U);
  out->pose.position.y = ReadLeFloat(wire_header.data() + 0x18U);
  out->pose.position.z = ReadLeFloat(wire_header.data() + 0x1CU);
  out->gaze_point_x = ReadLeFloat(wire_header.data() + 0x20U);
  out->gaze_point_y = ReadLeFloat(wire_header.data() + 0x24U);
  out->pose_generated_tm_ns = static_cast<int64_t>(ReadBe64(wire_header.data() + 0x28U));
  out->pre_encode_ms = ReadBe32(wire_header.data() + 0x30U);
  out->encode_duration_ms = ReadBe32(wire_header.data() + 0x34U);
  out->gpu_render_time = ReadBe32(wire_header.data() + 0x38U);
  return true;
}

std::vector<std::byte> SerializeVideoPacket(
    common::PackageType pkg_type, uint32_t frame_index, std::span<const std::byte> bitstream,
    const common::VideoFrameExtensionList& extensions,
    const common::VideoFrameExtensionCodecInfo* codec_info_override) {
  if (bitstream.empty()) return {};

  switch (pkg_type) {
    case common::PackageType::kRaw: {
      std::vector<std::byte> out;
      out.reserve(kRawVideoHeaderSize + bitstream.size());
      AppendBe32(out, frame_index);
      out.insert(out.end(), bitstream.begin(), bitstream.end());
      return out;
    }

    case common::PackageType::kDynamic: {
      PicoDynamicPacketHeader hdr{};
      hdr.frame_index = frame_index;
      if (const auto* li = extensions.Find<common::VideoFrameExtensionLayerInfo>()) {
        hdr.pose = li->pose;
      }
      if (const auto* gp = extensions.Find<common::VideoFrameExtensionGazePoint2D>()) {
        hdr.gaze_point_x = gp->x;
        hdr.gaze_point_y = gp->y;
      }
      const auto* ts = extensions.Find<common::VideoFrameExtensionTimeStatics>();
      const auto* ci = (codec_info_override != nullptr)
                           ? codec_info_override
                           : extensions.Find<common::VideoFrameExtensionCodecInfo>();
      if (ts != nullptr && ci != nullptr) {
        hdr.pose_generated_tm_ns = ts->pose_generated_timestamp_ns;
        int64_t pre_encode_ms = 0;
        if (ts->capture_start_timestamp_ns > 0) {
          const int64_t capture_ms = ts->capture_start_timestamp_ns / 1000000LL;
          pre_encode_ms = std::max<int64_t>(0, ci->start_timestamp_ms - capture_ms);
        }
        hdr.pre_encode_ms = static_cast<uint32_t>(pre_encode_ms);
        hdr.encode_duration_ms = static_cast<uint32_t>(
            std::max<int64_t>(0, ci->finish_timestamp_ms - ci->start_timestamp_ms));
        // Preserves verified upstream VideoSenderDynamic (0x1001b04a0) truncation behavior.
        hdr.gpu_render_time = static_cast<uint32_t>(ts->gpu_render_time_ns);
      }

      const auto hdr_bytes = hdr.Serialize();
      std::vector<std::byte> out;
      out.reserve(kDynamicVideoHeaderSize + bitstream.size());
      out.insert(out.end(), hdr_bytes.begin(), hdr_bytes.end());
      out.insert(out.end(), bitstream.begin(), bitstream.end());
      return out;
    }

    case common::PackageType::kDynamicExtension: {
      std::vector<std::byte> out;
      out.reserve(kExtensionVideoMinHeaderSize + 128U + bitstream.size());
      AppendBe32(out, frame_index);
      out.push_back(std::byte{0});  // Placeholder for extension_count

      uint8_t ext_count = 0U;
      bool emitted_codec_info = false;
      for (const auto& ext_ptr : extensions.Items()) {
        if (!ext_ptr || ext_count == 255U) continue;
        if (codec_info_override != nullptr &&
            ext_ptr->ExtensionType() == common::VideoFrameExtensionType::kCodecInfo) {
          if (AppendExtensionTlv(out, *codec_info_override)) {
            ++ext_count;
            emitted_codec_info = true;
          }
          continue;
        }
        if (AppendExtensionTlv(out, *ext_ptr)) {
          ++ext_count;
        }
      }
      if (codec_info_override != nullptr && !emitted_codec_info && ext_count < 255U) {
        if (AppendExtensionTlv(out, *codec_info_override)) {
          ++ext_count;
        }
      }
      out[4] = static_cast<std::byte>(ext_count);
      out.insert(out.end(), bitstream.begin(), bitstream.end());
      return out;
    }

    case common::PackageType::kRtp:
    case common::PackageType::kUndefined:
    default:
      return {};
  }
}

std::vector<std::byte> SerializeVideoPacket(common::PackageType pkg_type,
                                            const common::VideoFrame& frame) {
  return SerializeVideoPacket(pkg_type, frame.frame_index, frame.data, frame.extensions, nullptr);
}

std::expected<common::VideoFrame, common::Result> DeserializeVideoPacket(
    common::PackageType pkg_type, std::span<const std::byte> wire_packet,
    ReceivedFrameTiming* out_timing, bool strip_codec_info_for_decoder) {
  if (out_timing != nullptr) {
    *out_timing = ReceivedFrameTiming{};
  }

  switch (pkg_type) {
    case common::PackageType::kRaw: {
      if (wire_packet.size() < kRawVideoHeaderSize) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      common::VideoFrame frame{};
      frame.frame_index = ReadBe32(wire_packet.data());
      const auto payload = wire_packet.subspan(kRawVideoHeaderSize);
      frame.data.assign(payload.begin(), payload.end());
      if (out_timing != nullptr) {
        out_timing->valid = true;
        out_timing->frame_index = frame.frame_index;
        out_timing->bitstream_bytes = frame.data.size();
      }
      return frame;
    }

    case common::PackageType::kDynamic: {
      // Upstream VideoReceiverDynamic rejects size <= 0x3C (requires >= 1 bitstream byte).
      if (wire_packet.size() <= kDynamicVideoHeaderSize) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      PicoDynamicPacketHeader hdr{};
      if (!PicoDynamicPacketHeader::Parse(wire_packet.subspan(0U, kDynamicVideoHeaderSize), &hdr)) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      common::VideoFrame frame{};
      frame.frame_index = hdr.frame_index;

      auto layer = std::make_unique<common::VideoFrameExtensionLayerInfo>();
      layer->pose = hdr.pose;
      frame.extensions.Set(std::move(layer));

      auto gaze = std::make_unique<common::VideoFrameExtensionGazePoint2D>();
      gaze->x = hdr.gaze_point_x;
      gaze->y = hdr.gaze_point_y;
      frame.extensions.Set(std::move(gaze));

      auto ts = std::make_unique<common::VideoFrameExtensionTimeStatics>();
      ts->pose_generated_timestamp_ns = hdr.pose_generated_tm_ns;
      // Preserves upstream VideoReceiverDynamic (0x1001c78fc) ms -> ns scaling.
      const int64_t gpu_ms = static_cast<int64_t>(static_cast<int32_t>(hdr.gpu_render_time));
      ts->gpu_render_time_ns = gpu_ms * 1000000LL;
      frame.extensions.Set(std::move(ts));

      const auto payload = wire_packet.subspan(kDynamicVideoHeaderSize);
      frame.data.assign(payload.begin(), payload.end());

      if (out_timing != nullptr) {
        out_timing->valid = true;
        out_timing->frame_index = hdr.frame_index;
        out_timing->bitstream_bytes = frame.data.size();
        out_timing->pre_encode_ms = static_cast<int64_t>(static_cast<int32_t>(hdr.pre_encode_ms));
        out_timing->encode_duration_ms =
            static_cast<int64_t>(static_cast<int32_t>(hdr.encode_duration_ms));
        out_timing->gpu_render_ms = gpu_ms;
        out_timing->pose_generated_tm_ns = hdr.pose_generated_tm_ns;
      }
      return frame;
    }

    case common::PackageType::kDynamicExtension: {
      if (wire_packet.size() < kExtensionVideoMinHeaderSize) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      common::VideoFrame frame{};
      frame.frame_index = ReadBe32(wire_packet.data());
      const uint8_t ext_count = static_cast<uint8_t>(wire_packet[4]);

      size_t pos = kExtensionVideoMinHeaderSize;
      for (uint8_t i = 0U; i < ext_count; ++i) {
        if (wire_packet.size() - pos < kExtensionTlvHeaderSize) {
          return std::unexpected(common::errors::service::kInvalidParam.ToResult());
        }
        const uint16_t ext_type = ReadBe16(wire_packet.data() + pos);
        const uint32_t ext_len = ReadBe32(wire_packet.data() + pos + 2U);
        pos += kExtensionTlvHeaderSize;
        if (ext_len > wire_packet.size() - pos) {
          return std::unexpected(common::errors::service::kInvalidParam.ToResult());
        }
        if (!ParseExtensionTlv(ext_type, wire_packet.subspan(pos, ext_len), frame.extensions)) {
          return std::unexpected(common::errors::service::kInvalidParam.ToResult());
        }
        pos += ext_len;
      }

      const auto payload = wire_packet.subspan(pos);
      frame.data.assign(payload.begin(), payload.end());

      if (out_timing != nullptr) {
        const auto* ts = frame.extensions.Find<common::VideoFrameExtensionTimeStatics>();
        const auto* ci = frame.extensions.Find<common::VideoFrameExtensionCodecInfo>();
        if (ts != nullptr && ci != nullptr) {
          out_timing->valid = true;
          out_timing->frame_index = frame.frame_index;
          out_timing->bitstream_bytes = frame.data.size();
          auto safe_pos_diff = [](int64_t a, int64_t b) noexcept -> int64_t {
            if (a <= b) return 0;
            const uint64_t diff = static_cast<uint64_t>(a) - static_cast<uint64_t>(b);
            return static_cast<int64_t>(std::min<uint64_t>(
                diff, static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
          };
          const int64_t capture_ms = ts->capture_start_timestamp_ns / 1000000LL;
          out_timing->pre_encode_ms =
              (ts->capture_start_timestamp_ns > 0)
                  ? safe_pos_diff(ci->start_timestamp_ms, capture_ms)
                  : 0;
          out_timing->encode_duration_ms =
              safe_pos_diff(ci->finish_timestamp_ms, ci->start_timestamp_ms);
          out_timing->gpu_render_ms = ts->gpu_render_time_ns / 1000000LL;
          out_timing->pose_generated_tm_ns = ts->pose_generated_timestamp_ns;
        }
      }

      if (strip_codec_info_for_decoder) {
        (void)frame.extensions.Remove(common::VideoFrameExtensionType::kCodecInfo);
      }
      return frame;
    }

    case common::PackageType::kRtp:
    case common::PackageType::kUndefined:
    default:
      return std::unexpected(common::errors::engine::kNotSupported.ToResult());
  }
}

}  // namespace openpico::media::video
