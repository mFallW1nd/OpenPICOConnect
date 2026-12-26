#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/common/video_frame.h"

namespace openpico::media::video {

// Reverse-direction control packet constants (WP-5 §2.3, PicoDynamicControlPacket 0x1001c9054).
inline constexpr uint8_t kControlPacketMagic = 0xBD;
inline constexpr uint8_t kControlPacketTypeInvalid = 0x00;
inline constexpr uint8_t kControlPacketTypeKeyframeRequest = 0x01;
inline constexpr size_t kControlPacketSize = 2;

inline constexpr std::array<std::byte, 2> kIdrRequestPacket{
    std::byte{kControlPacketMagic}, std::byte{kControlPacketTypeKeyframeRequest}};

// Fixed header sizes for Raw, Dynamic, and Extension packet types (WP-5 §2.4-2.6).
inline constexpr size_t kRawVideoHeaderSize = 4;
inline constexpr size_t kDynamicVideoHeaderSize = 60;  // 0x3C bytes
inline constexpr size_t kExtensionVideoMinHeaderSize = 5;
inline constexpr size_t kExtensionTlvHeaderSize = 6;  // u16 BE type + u32 BE len

// Serializes the 2-byte reverse-direction control packet: [0xBD][packet_type].
[[nodiscard]] std::array<std::byte, kControlPacketSize> SerializeControlPacket(
    uint8_t packet_type = kControlPacketTypeKeyframeRequest) noexcept;

// Parses the 2-byte reverse-direction control packet (0x1001c9068).
// Returns packet_type (1 = KeyframeRequest) if magic == 0xBD and type == 1, else 0.
[[nodiscard]] uint8_t ParseControlPacket(std::span<const std::byte> wire_data) noexcept;

// 60-byte PicoDynamicPacket header (WP-5 §2.5, 0x1001c8e98 / 0x1001c8f68).
// Wire layout uses BIG-ENDIAN integers and host IEEE-754 LITTLE-ENDIAN floats:
//   0x00: be32 frame_index
//   0x04..0x13: le32[4] pose.orientation (x, y, z, w)
//   0x14..0x1F: le32[3] pose.position (x, y, z)
//   0x20..0x27: le32[2] gaze_point_2d (x, y)
//   0x28..0x2F: be64 pose_generated_tm_ns
//   0x30..0x33: be32 pre_encode_ms
//   0x34..0x37: be32 encode_duration_ms
//   0x38..0x3B: be32 gpu_render_time
struct PicoDynamicPacketHeader {
  uint32_t frame_index = 0;
  common::Pose pose{};
  float gaze_point_x = 0.0F;
  float gaze_point_y = 0.0F;
  int64_t pose_generated_tm_ns = 0;
  uint32_t pre_encode_ms = 0;
  uint32_t encode_duration_ms = 0;
  uint32_t gpu_render_time = 0;

  [[nodiscard]] std::array<std::byte, kDynamicVideoHeaderSize> Serialize() const noexcept;
  [[nodiscard]] static bool Parse(std::span<const std::byte> wire_header,
                                  PicoDynamicPacketHeader* out) noexcept;
};

// Optional received timing snapshot extracted by Dynamic/Extension depacketizers before
// VideoReceiverExtension strips CodecInfo (ext 3) prior to decode (WP-5 §2.5-2.6).
struct ReceivedFrameTiming {
  bool valid = false;
  uint32_t frame_index = 0;
  size_t bitstream_bytes = 0;
  int64_t pre_encode_ms = 0;
  int64_t encode_duration_ms = 0;
  int64_t gpu_render_ms = 0;
  int64_t pose_generated_tm_ns = 0;
};

// Serializes one complete encoded VideoFrame into a single wire buffer (no MTU fragmentation):
// - PackageType::kRaw (2): [be32 frame_index][bitstream]
// - PackageType::kDynamic (3): 60B PicoDynamicPacket (BE ints, LE floats; matches upstream
//   VideoSenderDynamic 0x1001afe14 including raw uint32 truncation of gpu_render_time_ns)
// - PackageType::kDynamicExtension (4): [be32 frame_index][u8 count][TLVs][bitstream]
//   Serializes wire types 1/2/3/6/7/8/9; skips local-only types 4/5/10 without incrementing count.
// Returns empty vector on unsupported PackageType (e.g. kRtp) or empty bitstream.
[[nodiscard]] std::vector<std::byte> SerializeVideoPacket(common::PackageType pkg_type,
                                                          const common::VideoFrame& frame);

// Zero-clone hot-path serializer used by VideoSendStream: reads caller extensions by reference
// and overlays optional stack-allocated CodecInfo without deep-cloning VideoFrameExtensionList.
[[nodiscard]] std::vector<std::byte> SerializeVideoPacket(
    common::PackageType pkg_type, uint32_t frame_index, std::span<const std::byte> bitstream,
    const common::VideoFrameExtensionList& extensions,
    const common::VideoFrameExtensionCodecInfo* codec_info_override = nullptr);

// Deserializes a wire video packet into a VideoFrame:
// - PackageType::kRaw (2): requires >= 4 bytes
// - PackageType::kDynamic (3): requires > 60 bytes; constructs LayerInfo, TimeStatics
//   (gpu_render_time_ns = int64(int32(hdr)) * 1_000_000 matching VideoReceiverDynamic 0x1001c78fc),
//   and GazePoint2D extensions.
// - PackageType::kDynamicExtension (4): requires >= 5 bytes; parses all TLVs, populates
//   optional *out_timing, and strips CodecInfo (ext 3) before returning frame when
//   strip_codec_info_for_decoder is true (matching VideoReceiverExtension 0x1001b4f84).
[[nodiscard]] std::expected<common::VideoFrame, common::Result> DeserializeVideoPacket(
    common::PackageType pkg_type, std::span<const std::byte> wire_packet,
    ReceivedFrameTiming* out_timing = nullptr, bool strip_codec_info_for_decoder = true);

}  // namespace openpico::media::video
