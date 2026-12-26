#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "openpico/common/enums.h"

namespace openpico::media::video {

// 4-byte Annex-B start code matching upstream kNalDelim (0x1003f2b7e).
inline constexpr std::array<std::byte, 4> kAnnexBStartCode4{
    std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};

// Maximum number of AV1 OBUs scanned per frame (WP-5 §2.7, Av1Parser 32-OBU cap).
inline constexpr size_t kAv1MaxObuScanCount = 32;

// Parsed HEVC SPS summary matching ps_engine::ParseH265SpsInfo (0x10019e8e0).
struct H265SpsInfo {
  bool valid = false;
  uint8_t general_profile_idc = 0;  // 1 = Main, 2 = Main10
  uint8_t bit_depth_luma = 8;
  uint8_t bit_depth_chroma = 8;
  uint32_t pic_width_in_luma_samples = 0;
  uint32_t pic_height_in_luma_samples = 0;
  int32_t video_full_range_flag = -1;  // -1 unknown, 0 limited, 1 full

  [[nodiscard]] bool IsMain10() const noexcept {
    return valid && general_profile_idc == 2U && bit_depth_luma == 10U && bit_depth_chroma == 10U;
  }
};

// AV1 low-overhead OBU parser matching ps_engine::Av1Parser (0x1001d6a98..0x1001d71ec).
class Av1Parser {
 public:
  Av1Parser() = default;
  explicit Av1Parser(std::span<const std::byte> data) noexcept : data_(data) {}

  void SetData(std::span<const std::byte> data) noexcept { data_ = data; }

  // Checks first <= 32 OBUs for OBU_SEQUENCE_HEADER (type == 1).
  [[nodiscard]] bool HasSequenceHeader() const noexcept;

  // Checks first <= 32 OBUs for OBU_{FRAME_HEADER(3),FRAME(6),REDUNDANT_FRAME_HEADER(7)}
  // with show_existing_frame == 0 and frame_type != INTER_FRAME ((b & 0x60) != 0x20).
  [[nodiscard]] bool HasKeyFrame() const noexcept;

  // Strict keyframe check: show_existing_frame == 0 and frame_type == KEY_FRAME (b <= 0x1F).
  [[nodiscard]] bool HasStrictKeyFrame() const noexcept;

  // Extracts color_config.color_range from OBU_SEQUENCE_HEADER.
  // Returns true and writes 0 (limited) or 1 (full) into *out_full_range on success.
  [[nodiscard]] bool GetVideoFullRange(int32_t* out_full_range) const noexcept;

  // Static helper parsing color_range directly from a sequence header OBU payload.
  [[nodiscard]] static bool ParseSequenceHeaderColorRange(std::span<const std::byte> payload,
                                                          int32_t* out_full_range) noexcept;

 private:
  std::span<const std::byte> data_;
};

// Converts AVCC/HVCC 4-byte big-endian length-prefixed NALUs to 4-byte Annex-B (00 00 00 01).
// Returns empty vector if input is malformed / truncated.
[[nodiscard]] std::vector<std::byte> ConvertLengthPrefixedToAnnexB(
    std::span<const std::byte> avcc_or_hvcc);

// Ensures a bitstream starts with 4-byte Annex-B start codes and prepends parameter sets
// (each prefixed with 00 00 00 01 if not already prefixed).
[[nodiscard]] std::vector<std::byte> PrependParameterSets(
    std::span<const std::span<const std::byte>> param_sets,
    std::span<const std::byte> frame_bitstream);

// Fast keyframe check matching ps_engine::IsKeyFrame (0x1001a1da4):
// - H.264: len >= 5 && (data[4] & 0x1D) == 5 (IDR=5 or SPS=7 after 4B start code)
// - H.265: len >= 5 && (data[4] & 0x7C) == 0x40 (VPS=32 or SPS=33 after 4B start code)
// - AV1:   Av1Parser::HasKeyFrame()
[[nodiscard]] bool IsKeyFrame(common::VideoCodecType codec,
                              std::span<const std::byte> bitstream) noexcept;

// Strict closed random access point check matching ps_engine::IsClosedRandomAccessPoint
// (0x1001a5308):
// - H.264: requires ALL of SPS(7) + PPS(8) + IDR(5)
// - H.265: requires ALL of VPS(32) + SPS(33) + PPS(34) + IDR_W_RADL(19) or IDR_N_LP(20)
//          (CRA 21 is explicitly REJECTED!)
// - AV1:   requires Av1Parser::HasStrictKeyFrame() && Av1Parser::HasSequenceHeader()
[[nodiscard]] bool IsClosedRandomAccessPoint(common::VideoCodecType codec,
                                             std::span<const std::byte> bitstream) noexcept;

// Parses the first HEVC SPS NAL unit in an Annex-B bitstream (ps_engine::ParseH265SpsInfo).
[[nodiscard]] bool ParseH265SpsInfo(std::span<const std::byte> bitstream,
                                    H265SpsInfo* out_info) noexcept;

// Parses VUI video_full_range_flag (H.264/HEVC) or AV1 color_range (ps_engine::ParseVideoFullRange,
// 0x100199a50). Returns 1 (full), 0 (limited), or -1 (unknown / not signaled).
[[nodiscard]] int32_t ParseVideoFullRange(common::VideoCodecType codec,
                                          std::span<const std::byte> bitstream) noexcept;

}  // namespace openpico::media::video
