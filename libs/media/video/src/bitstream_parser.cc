#include "openpico/media/video/bitstream_parser.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace openpico::media::video {

namespace {

// Safe MSB-first bit reader for RBSP (H.264/HEVC) and OBU (AV1) headers.
class BitReader {
 public:
  explicit BitReader(std::span<const uint8_t> data) noexcept : data_(data) {}

  [[nodiscard]] bool Ok() const noexcept { return ok_; }
  [[nodiscard]] size_t BitPos() const noexcept { return bit_pos_; }
  [[nodiscard]] size_t BitsRemaining() const noexcept {
    const size_t total = data_.size() * 8U;
    return bit_pos_ <= total ? (total - bit_pos_) : 0U;
  }

  uint32_t ReadBit() noexcept {
    if (BitsRemaining() < 1U) {
      ok_ = false;
      return 0U;
    }
    const uint8_t byte = data_[bit_pos_ >> 3U];
    const uint32_t shift = 7U - static_cast<uint32_t>(bit_pos_ & 7U);
    ++bit_pos_;
    return (static_cast<uint32_t>(byte) >> shift) & 1U;
  }

  uint32_t ReadBits(uint32_t count) noexcept {
    if (count == 0U) return 0U;
    if (count > 32U || BitsRemaining() < count) {
      ok_ = false;
      return 0U;
    }
    uint32_t val = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
      val = (val << 1U) | ReadBit();
    }
    return val;
  }

  void SkipBits(uint64_t count) noexcept {
    if (count > BitsRemaining()) {
      ok_ = false;
      bit_pos_ = data_.size() * 8U;
      return;
    }
    bit_pos_ += static_cast<size_t>(count);
  }

  // Unsigned Exp-Golomb (H.264/HEVC ue(v)).
  uint32_t ReadUe() noexcept {
    if (!ok_ || BitsRemaining() == 0U) {
      ok_ = false;
      return 0U;
    }
    uint32_t zeros = 0U;
    while (true) {
      if (BitsRemaining() == 0U) {
        ok_ = false;
        return 0U;
      }
      if (ReadBit() != 0U) break;
      ++zeros;
      if (zeros > 31U) {
        ok_ = false;
        return 0U;
      }
    }
    if (!ok_) return 0U;
    if (zeros == 0U) return 0U;
    const uint32_t suffix = ReadBits(zeros);
    if (!ok_) return 0U;
    return ((1U << zeros) - 1U) + suffix;
  }

  // Signed Exp-Golomb (H.264/HEVC se(v)).
  int32_t ReadSe() noexcept {
    const uint32_t code = ReadUe();
    if (!ok_) return 0;
    if (code == 0xFFFFFFFFU) {
      ok_ = false;
      return 0;
    }
    const uint32_t mag_u = (code >> 1U) + (code & 1U);
    if ((code & 1U) != 0U) {
      return static_cast<int32_t>(mag_u);
    }
    return static_cast<int32_t>(-static_cast<int64_t>(mag_u));
  }

  // AV1 uvlc() (Spec §4.10.3).
  uint32_t ReadUvlc() noexcept {
    if (!ok_ || BitsRemaining() == 0U) {
      ok_ = false;
      return 0U;
    }
    uint32_t leading_zeros = 0U;
    while (true) {
      if (BitsRemaining() == 0U) {
        ok_ = false;
        return 0U;
      }
      if (ReadBit() != 0U) break;
      ++leading_zeros;
      if (leading_zeros >= 32U) return 0xFFFFFFFFU;
    }
    if (!ok_) return 0U;
    if (leading_zeros == 0U) return 0U;
    const uint32_t value = ReadBits(leading_zeros);
    if (!ok_) return 0U;
    return value + ((1U << leading_zeros) - 1U);
  }

 private:
  std::span<const uint8_t> data_;
  size_t bit_pos_ = 0U;
  bool ok_ = true;
};

// Strips H.264/HEVC emulation prevention bytes (0x00 0x00 0x03 -> 0x00 0x00).
std::vector<uint8_t> UnescapeRbsp(std::span<const std::byte> nal_payload) {
  std::vector<uint8_t> rbsp;
  rbsp.reserve(nal_payload.size());
  uint32_t zeros = 0U;
  for (const std::byte raw : nal_payload) {
    const uint8_t b = static_cast<uint8_t>(raw);
    if (zeros >= 2U && b == 0x03U) {
      zeros = 0U;
      continue;
    }
    rbsp.push_back(b);
    zeros = (b == 0x00U) ? (zeros + 1U) : 0U;
  }
  return rbsp;
}

// Zero-allocation Annex-B start-code finder accelerated with std::memchr.
size_t FindNextAnnexBStartCode(const uint8_t* raw, size_t n, size_t pos,
                               size_t* sc_len) noexcept {
  size_t p = pos;
  while (p + 2U < n) {
    const void* found = std::memchr(raw + p, 0x00, n - p - 2U);
    if (found == nullptr) return n;
    p = static_cast<size_t>(static_cast<const uint8_t*>(found) - raw);
    if (raw[p + 1U] == 0x00U) {
      if (raw[p + 2U] == 0x01U) {
        *sc_len = 3U;
        return p;
      }
      if (p + 3U < n && raw[p + 2U] == 0x00U && raw[p + 3U] == 0x01U) {
        *sc_len = 4U;
        return p;
      }
    }
    ++p;
  }
  return n;
}

// Fast Annex-B NAL header scanner: invokes fn(nal_start) BEFORE scanning past the slice payload,
// avoiding scanning 100 KB+ VCL slice bodies when early-exiting on IDR/P-slice headers.
template <typename Fn>
void ForEachAnnexBNalHeader(std::span<const std::byte> data, Fn&& fn) noexcept {
  const size_t n = data.size();
  if (n < 4U) return;
  const auto* raw = reinterpret_cast<const uint8_t*>(data.data());

  size_t sc_len = 0U;
  size_t i = FindNextAnnexBStartCode(raw, n, 0U, &sc_len);
  while (i < n) {
    const size_t nal_start = i + sc_len;
    if (nal_start >= n) break;
    if (!fn(nal_start)) {
      return;
    }
    size_t next_sc_len = 0U;
    i = FindNextAnnexBStartCode(raw, n, nal_start, &next_sc_len);
    sc_len = next_sc_len;
  }
}

bool IsH264HighProfile(uint32_t profile_idc) noexcept {
  switch (profile_idc) {
    case 100U:
    case 110U:
    case 122U:
    case 244U:
    case 44U:
    case 83U:
    case 86U:
    case 118U:
    case 128U:
    case 138U:
    case 139U:
    case 134U:
    case 135U:
      return true;
    default:
      return false;
  }
}

void SkipH264ScalingList(BitReader& br, uint32_t list_size) noexcept {
  int32_t last_scale = 8;
  int32_t next_scale = 8;
  for (uint32_t j = 0U; j < list_size && br.Ok(); ++j) {
    if (next_scale != 0) {
      const int32_t delta_scale = br.ReadSe();
      if (!br.Ok()) return;
      const int64_t sum = static_cast<int64_t>(last_scale) + static_cast<int64_t>(delta_scale);
      next_scale = static_cast<int32_t>(((sum % 256LL) + 256LL) % 256LL);
    }
    last_scale = (next_scale == 0) ? last_scale : next_scale;
  }
}

int32_t ParseH264SpsFullRange(std::span<const std::byte> nal) {
  if (nal.size() < 4U) return -1;
  const std::vector<uint8_t> rbsp = UnescapeRbsp(nal.subspan(1U));
  BitReader br(rbsp);

  const uint32_t profile_idc = br.ReadBits(8U);
  br.SkipBits(16U);  // constraint_set_flags + reserved + level_idc
  (void)br.ReadUe();  // seq_parameter_set_id

  if (IsH264HighProfile(profile_idc)) {
    const uint32_t chroma_format_idc = br.ReadUe();
    if (chroma_format_idc == 3U) {
      br.SkipBits(1U);  // separate_colour_plane_flag
    }
    (void)br.ReadUe();  // bit_depth_luma_minus8
    (void)br.ReadUe();  // bit_depth_chroma_minus8
    br.SkipBits(1U);    // qpprime_y_zero_transform_bypass_flag
    if (br.ReadBit() != 0U) {
      const uint32_t count = (chroma_format_idc != 3U) ? 8U : 12U;
      for (uint32_t i = 0U; i < count && br.Ok(); ++i) {
        if (br.ReadBit() != 0U) {
          SkipH264ScalingList(br, i < 6U ? 16U : 64U);
        }
      }
    }
  }

  (void)br.ReadUe();  // log2_max_frame_num_minus4
  const uint32_t poc_type = br.ReadUe();
  if (poc_type == 0U) {
    (void)br.ReadUe();
  } else if (poc_type == 1U) {
    br.SkipBits(1U);
    (void)br.ReadSe();
    (void)br.ReadSe();
    const uint32_t cycle = br.ReadUe();
    if (cycle > 256U) return -1;
    for (uint32_t i = 0U; i < cycle && br.Ok(); ++i) {
      (void)br.ReadSe();
    }
  }

  (void)br.ReadUe();  // max_num_ref_frames
  br.SkipBits(1U);    // gaps_in_frame_num_value_allowed_flag
  (void)br.ReadUe();  // pic_width_in_mbs_minus1
  (void)br.ReadUe();  // pic_height_in_map_units_minus1
  const uint32_t frame_mbs_only = br.ReadBit();
  if (frame_mbs_only == 0U) {
    br.SkipBits(1U);  // mb_adaptive_frame_field_flag
  }
  br.SkipBits(1U);  // direct_8x8_inference_flag
  if (br.ReadBit() != 0U) {
    for (int i = 0; i < 4; ++i) (void)br.ReadUe();
  }
  if (!br.Ok() || br.ReadBit() == 0U) {  // vui_parameters_present_flag
    return -1;
  }

  if (br.ReadBit() != 0U) {  // aspect_ratio_info_present_flag
    const uint32_t ar_idc = br.ReadBits(8U);
    if (ar_idc == 255U) br.SkipBits(32U);
  }
  if (br.ReadBit() != 0U) {  // overscan_info_present_flag
    br.SkipBits(1U);
  }
  if (!br.Ok() || br.ReadBit() == 0U) {  // video_signal_type_present_flag
    return -1;
  }
  br.SkipBits(3U);  // video_format
  const uint32_t full_range = br.ReadBit();
  return br.Ok() ? static_cast<int32_t>(full_range) : -1;
}

bool SkipHevcScalingListData(BitReader& br) noexcept {
  for (uint32_t size_id = 0U; size_id < 4U; ++size_id) {
    const uint32_t step = (size_id == 3U) ? 3U : 1U;
    for (uint32_t matrix_id = 0U; matrix_id < 6U; matrix_id += step) {
      if (br.ReadBit() == 0U) {
        (void)br.ReadUe();  // scaling_list_pred_matrix_id_delta
      } else {
        const uint32_t coef_num = std::min<uint32_t>(64U, 1U << (4U + (size_id << 1U)));
        if (size_id > 1U) (void)br.ReadSe();
        for (uint32_t i = 0U; i < coef_num && br.Ok(); ++i) {
          (void)br.ReadSe();
        }
      }
      if (!br.Ok()) return false;
    }
  }
  return br.Ok();
}

bool SkipHevcShortTermRefPicSets(BitReader& br, uint32_t num_rps) {
  if (num_rps > 64U) return false;
  std::vector<uint32_t> num_delta_pocs(num_rps, 0U);
  for (uint32_t idx = 0U; idx < num_rps && br.Ok(); ++idx) {
    const bool pred = (idx != 0U) && (br.ReadBit() != 0U);
    if (pred) {
      const uint32_t ref_idx = idx - 1U;
      br.SkipBits(1U);  // delta_rps_sign
      (void)br.ReadUe();  // abs_delta_rps_minus1
      uint32_t count = 0U;
      for (uint32_t j = 0U; j <= num_delta_pocs[ref_idx] && br.Ok(); ++j) {
        const uint32_t used = br.ReadBit();
        uint32_t use_delta = 1U;
        if (used == 0U) use_delta = br.ReadBit();
        if (used != 0U || use_delta != 0U) ++count;
      }
      num_delta_pocs[idx] = count;
    } else {
      const uint32_t num_neg = br.ReadUe();
      const uint32_t num_pos = br.ReadUe();
      if (num_neg > 64U || num_pos > 64U) return false;
      for (uint32_t i = 0U; i < num_neg && br.Ok(); ++i) {
        (void)br.ReadUe();
        br.SkipBits(1U);
      }
      for (uint32_t i = 0U; i < num_pos && br.Ok(); ++i) {
        (void)br.ReadUe();
        br.SkipBits(1U);
      }
      num_delta_pocs[idx] = num_neg + num_pos;
    }
  }
  return br.Ok();
}

struct ObuRecord {
  uint8_t type = 0U;
  std::span<const std::byte> payload;
};

// Reads unsigned LEB128 integer (up to 8 bytes per AV1 spec §4.10.5).
bool ReadLeb128(std::span<const std::byte> data, size_t* offset, uint64_t* out_value) noexcept {
  uint64_t value = 0U;
  for (uint32_t i = 0U; i < 8U; ++i) {
    if (*offset >= data.size()) return false;
    const uint8_t b = static_cast<uint8_t>(data[*offset]);
    ++(*offset);
    value |= static_cast<uint64_t>(b & 0x7FU) << (i * 7U);
    if ((b & 0x80U) == 0U) {
      if (value > 0xFFFFFFFFULL) return false;  // AV1 spec §4.10.5: value <= (1<<32)-1
      *out_value = value;
      return true;
    }
  }
  return false;
}

// Iterates up to kAv1MaxObuScanCount OBUs matching ps_engine::Av1Parser.
template <typename Callback>
void ForEachAv1Obu(std::span<const std::byte> data, Callback&& cb) noexcept {
  size_t pos = 0U;
  size_t count = 0U;
  while (pos < data.size() && count < kAv1MaxObuScanCount) {
    const uint8_t header = static_cast<uint8_t>(data[pos++]);
    if ((header & 0x80U) != 0U) {
      break;  // obu_forbidden_bit must be 0
    }
    const uint8_t obu_type = static_cast<uint8_t>((header >> 3U) & 0x0FU);
    const bool has_ext = (header & 0x04U) != 0U;
    const bool has_size = (header & 0x02U) != 0U;
    if (has_ext) {
      if (pos >= data.size()) break;
      ++pos;
    }

    size_t payload_size = 0U;
    if (has_size) {
      uint64_t leb_size = 0U;
      if (!ReadLeb128(data, &pos, &leb_size)) break;
      if (leb_size > data.size() - pos) break;
      payload_size = static_cast<size_t>(leb_size);
    } else {
      payload_size = data.size() - pos;
    }

    const ObuRecord rec{obu_type, data.subspan(pos, payload_size)};
    pos += payload_size;
    ++count;

    if (!cb(rec)) break;
    if (!has_size) break;
  }
}

bool IsAv1FrameHeaderObuType(uint8_t obu_type) noexcept {
  return obu_type == 3U || obu_type == 6U || obu_type == 7U;
}

bool StartsWithAnnexB4(std::span<const std::byte> buf) noexcept {
  return buf.size() >= 4U && std::memcmp(buf.data(), kAnnexBStartCode4.data(), 4U) == 0;
}

bool ParseHevcSpsRbspPrefix(std::span<const uint8_t> rbsp, H265SpsInfo* out_info,
                            size_t* out_vui_flag_bit_pos) {
  BitReader br(rbsp);
  br.SkipBits(4U);  // sps_video_parameter_set_id
  const uint32_t max_sub_layers_minus1 = br.ReadBits(3U);
  br.SkipBits(1U);  // sps_temporal_id_nesting_flag

  // profile_tier_level(1, max_sub_layers_minus1)
  br.SkipBits(3U);  // general_profile_space(2) + general_tier_flag(1)
  const uint32_t general_profile_idc = br.ReadBits(5U);
  br.SkipBits(32U + 48U + 8U);  // compat flags + constraint flags + general_level_idc

  std::array<uint8_t, 8> sub_profile_present{};
  std::array<uint8_t, 8> sub_level_present{};
  if (max_sub_layers_minus1 > 7U) return false;
  for (uint32_t i = 0U; i < max_sub_layers_minus1; ++i) {
    sub_profile_present[i] = static_cast<uint8_t>(br.ReadBit());
    sub_level_present[i] = static_cast<uint8_t>(br.ReadBit());
  }
  if (max_sub_layers_minus1 > 0U) {
    for (uint32_t i = max_sub_layers_minus1; i < 8U; ++i) {
      br.SkipBits(2U);
    }
  }
  for (uint32_t i = 0U; i < max_sub_layers_minus1; ++i) {
    if (sub_profile_present[i] != 0U) br.SkipBits(88U);
    if (sub_level_present[i] != 0U) br.SkipBits(8U);
  }

  (void)br.ReadUe();  // sps_seq_parameter_set_id
  const uint32_t chroma_format_idc = br.ReadUe();
  if (!br.Ok() || chroma_format_idc > 3U) return false;
  if (chroma_format_idc == 3U) br.SkipBits(1U);

  const uint32_t width = br.ReadUe();
  const uint32_t height = br.ReadUe();
  if (br.ReadBit() != 0U) {  // conformance_window_flag
    for (int i = 0; i < 4; ++i) (void)br.ReadUe();
  }
  const uint32_t bd_luma_minus8 = br.ReadUe();
  const uint32_t bd_chroma_minus8 = br.ReadUe();
  if (!br.Ok() || width == 0U || height == 0U || bd_luma_minus8 > 8U || bd_chroma_minus8 > 8U) {
    return false;
  }

  H265SpsInfo parsed_info{};
  parsed_info.valid = true;
  parsed_info.general_profile_idc = static_cast<uint8_t>(general_profile_idc);
  parsed_info.bit_depth_luma = static_cast<uint8_t>(8U + bd_luma_minus8);
  parsed_info.bit_depth_chroma = static_cast<uint8_t>(8U + bd_chroma_minus8);
  parsed_info.pic_width_in_luma_samples = width;
  parsed_info.pic_height_in_luma_samples = height;
  parsed_info.video_full_range_flag = -1;

  const uint32_t log2_max_poc_lsb_minus4 = br.ReadUe();
  if (!br.Ok() || log2_max_poc_lsb_minus4 > 12U) return false;
  const uint32_t ordering_present = br.ReadBit();
  const uint32_t start_i = (ordering_present != 0U) ? 0U : max_sub_layers_minus1;
  for (uint32_t i = start_i; i <= max_sub_layers_minus1 && br.Ok(); ++i) {
    (void)br.ReadUe();
    (void)br.ReadUe();
    (void)br.ReadUe();
  }
  for (int i = 0; i < 6 && br.Ok(); ++i) (void)br.ReadUe();

  if (br.ReadBit() != 0U) {    // scaling_list_enabled_flag
    if (br.ReadBit() != 0U) {  // sps_scaling_list_data_present_flag
      if (!SkipHevcScalingListData(br)) return false;
    }
  }
  br.SkipBits(2U);           // amp_enabled_flag + sample_adaptive_offset_enabled_flag
  if (br.ReadBit() != 0U) {  // pcm_enabled_flag
    br.SkipBits(8U);
    (void)br.ReadUe();
    (void)br.ReadUe();
    br.SkipBits(1U);
  }
  const uint32_t num_st_rps = br.ReadUe();
  if (!SkipHevcShortTermRefPicSets(br, num_st_rps)) return false;

  if (br.ReadBit() != 0U) {  // long_term_ref_pics_present_flag
    const uint32_t num_lt = br.ReadUe();
    if (!br.Ok() || num_lt > 32U) return false;
    const uint64_t lt_bits = static_cast<uint64_t>(log2_max_poc_lsb_minus4) + 5U;
    br.SkipBits(static_cast<uint64_t>(num_lt) * lt_bits);
  }
  br.SkipBits(2U);  // sps_temporal_mvp_enabled_flag + strong_intra_smoothing_enabled_flag
  if (!br.Ok() || br.BitsRemaining() < 1U) return false;

  if (out_vui_flag_bit_pos != nullptr) {
    *out_vui_flag_bit_pos = br.BitPos();
  }
  if (out_info != nullptr) {
    if (br.ReadBit() != 0U) {  // vui_parameters_present_flag
      if (br.ReadBit() != 0U) {  // aspect_ratio_info_present_flag
        const uint32_t ar_idc = br.ReadBits(8U);
        if (ar_idc == 255U) br.SkipBits(32U);
      }
      if (br.ReadBit() != 0U) br.SkipBits(1U);  // overscan_info_present_flag
      if (br.Ok() && br.ReadBit() != 0U) {      // video_signal_type_present_flag
        br.SkipBits(3U);                        // video_format
        const uint32_t full_range = br.ReadBit();
        if (br.Ok()) {
          parsed_info.video_full_range_flag = static_cast<int32_t>(full_range);
          if (br.ReadBit() != 0U) {  // colour_description_present_flag
            const uint32_t cp = br.ReadBits(8U);
            const uint32_t tc = br.ReadBits(8U);
            const uint32_t mc = br.ReadBits(8U);
            if (br.Ok()) {
              parsed_info.colour_primaries = static_cast<int32_t>(cp);
              parsed_info.transfer_characteristics = static_cast<int32_t>(tc);
              parsed_info.matrix_coeffs = static_cast<int32_t>(mc);
            }
          }
        }
      }
    }
    if (!br.Ok()) return false;
    *out_info = parsed_info;
  }
  return true;
}

class LocalBitWriter {
 public:
  void WriteBit(uint32_t bit) {
    if (bit_offset_ == 0U) bytes_.push_back(0U);
    if ((bit & 1U) != 0U) {
      bytes_.back() |= static_cast<uint8_t>(1U << (7U - bit_offset_));
    }
    bit_offset_ = (bit_offset_ + 1U) & 7U;
  }
  void WriteBits(uint32_t value, uint32_t count) {
    for (uint32_t i = 0U; i < count; ++i) {
      WriteBit((value >> (count - 1U - i)) & 1U);
    }
  }
  void WriteRbspTrailingBits() {
    WriteBit(1U);
    while (bit_offset_ != 0U) WriteBit(0U);
  }
  [[nodiscard]] const std::vector<uint8_t>& Bytes() const noexcept { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
  uint32_t bit_offset_ = 0U;
};

}  // namespace

bool Av1Parser::HasSequenceHeader() const noexcept {
  bool found = false;
  ForEachAv1Obu(data_, [&](const ObuRecord& obu) noexcept {
    if (obu.type == 1U) {
      found = true;
      return false;
    }
    return true;
  });
  return found;
}

bool Av1Parser::HasKeyFrame() const noexcept {
  bool found = false;
  ForEachAv1Obu(data_, [&](const ObuRecord& obu) noexcept {
    if (IsAv1FrameHeaderObuType(obu.type) && !obu.payload.empty()) {
      const uint8_t b = static_cast<uint8_t>(obu.payload[0]);
      // show_existing_frame == 0 (bit 7 == 0) AND frame_type != INTER_FRAME ((b & 0x60) != 0x20)
      if ((b & 0x80U) == 0U && (b & 0x60U) != 0x20U) {
        found = true;
        return false;
      }
    }
    return true;
  });
  return found;
}

bool Av1Parser::HasStrictKeyFrame() const noexcept {
  bool found = false;
  ForEachAv1Obu(data_, [&](const ObuRecord& obu) noexcept {
    if (IsAv1FrameHeaderObuType(obu.type) && !obu.payload.empty()) {
      const uint8_t b = static_cast<uint8_t>(obu.payload[0]);
      // show_existing_frame == 0 AND frame_type == KEY_FRAME (0): top 3 bits all 0 (b <= 0x1F).
      if (b <= 0x1FU) {
        found = true;
        return false;
      }
    }
    return true;
  });
  return found;
}

bool Av1Parser::GetVideoFullRange(int32_t* out_full_range) const noexcept {
  if (out_full_range == nullptr) return false;
  Av1SequenceHeaderInfo info{};
  if (!ParseSequenceHeader(&info) || info.color_range < 0) {
    return false;
  }
  *out_full_range = info.color_range;
  return true;
}

bool Av1Parser::ParseSequenceHeader(Av1SequenceHeaderInfo* out_info) const noexcept {
  if (out_info == nullptr) return false;
  *out_info = Av1SequenceHeaderInfo{};
  bool parsed = false;
  ForEachAv1Obu(data_, [&](const ObuRecord& obu) noexcept {
    if (obu.type == static_cast<uint8_t>(Av1ObuType::kSequenceHeader)) {
      parsed = ParseSequenceHeaderPayload(obu.payload, out_info);
      return false;
    }
    return true;
  });
  return parsed;
}

bool Av1Parser::ParseFrameInfo(Av1BitstreamInfo* out_info) const noexcept {
  if (out_info == nullptr) return false;
  *out_info = Av1BitstreamInfo{};
  bool reduced_still = false;
  ForEachAv1Obu(data_, [&](const ObuRecord& obu) noexcept {
    ++out_info->obu_count;
    if (obu.type == static_cast<uint8_t>(Av1ObuType::kSequenceHeader)) {
      out_info->has_sequence_header = true;
      if (ParseSequenceHeaderPayload(obu.payload, &out_info->seq_header)) {
        reduced_still = out_info->seq_header.reduced_still_picture_header;
      }
    } else if (IsAv1FrameHeaderObuType(obu.type) && !obu.payload.empty()) {
      out_info->has_frame_header = true;
      const uint8_t b = static_cast<uint8_t>(obu.payload[0]);
      if (reduced_still) {
        out_info->frame_type = 0U;  // KEY_FRAME implied by reduced_still_picture_header
        out_info->is_keyframe = true;
        out_info->is_strict_keyframe = true;
        out_info->is_inter_frame = false;
      } else {
        const bool show_existing = (b & 0x80U) != 0U;
        const uint8_t ft = static_cast<uint8_t>((b >> 5U) & 0x03U);
        out_info->frame_type = ft;
        if (!show_existing) {
          out_info->is_inter_frame = (ft == 1U);
          out_info->is_keyframe = (ft != 1U);
          out_info->is_strict_keyframe = (ft == 0U);
        }
      }
    }
    return true;
  });
  return out_info->obu_count > 0U && (out_info->has_sequence_header || out_info->has_frame_header);
}

bool Av1Parser::ParseSequenceHeaderPayload(std::span<const std::byte> payload,
                                           Av1SequenceHeaderInfo* out_info) noexcept {
  if (out_info == nullptr || payload.empty()) return false;
  *out_info = Av1SequenceHeaderInfo{};
  std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  BitReader br(bytes);

  const uint32_t seq_profile = br.ReadBits(3U);
  if (!br.Ok() || seq_profile > 2U) return false;  // AV1 spec §5.5.1: profiles 3..7 are reserved
  (void)br.ReadBit();  // still_picture
  const uint32_t reduced_still_picture_header = br.ReadBit();

  if (reduced_still_picture_header != 0U) {
    br.SkipBits(5U);  // seq_level_idx[0]
  } else {
    const uint32_t timing_info_present = br.ReadBit();
    uint32_t decoder_model_present = 0U;
    uint32_t buffer_delay_length_minus_1 = 0U;
    if (timing_info_present != 0U) {
      br.SkipBits(64U);  // num_units_in_display_tick + time_scale
      if (br.ReadBit() != 0U) {
        (void)br.ReadUvlc();  // num_ticks_per_picture_minus_1
      }
      decoder_model_present = br.ReadBit();
      if (decoder_model_present != 0U) {
        buffer_delay_length_minus_1 = br.ReadBits(5U);
        br.SkipBits(42U);  // num_units_in_decoding_tick(32) + buffer_removal(5) + frame_pres(5)
      }
    }
    const uint32_t initial_display_delay_present = br.ReadBit();
    const uint32_t op_cnt_minus_1 = br.ReadBits(5U);
    for (uint32_t i = 0U; i <= op_cnt_minus_1 && br.Ok(); ++i) {
      br.SkipBits(12U);  // operating_point_idc
      const uint32_t level = br.ReadBits(5U);
      if (level > 7U) br.SkipBits(1U);  // seq_tier
      if (decoder_model_present != 0U) {
        if (br.ReadBit() != 0U) {
          br.SkipBits(2U * (static_cast<uint64_t>(buffer_delay_length_minus_1) + 1U) + 1U);
        }
      }
      if (initial_display_delay_present != 0U) {
        if (br.ReadBit() != 0U) br.SkipBits(4U);
      }
    }
  }

  const uint32_t frame_width_bits_minus_1 = br.ReadBits(4U);
  const uint32_t frame_height_bits_minus_1 = br.ReadBits(4U);
  const uint32_t max_frame_width_minus_1 = br.ReadBits(frame_width_bits_minus_1 + 1U);
  const uint32_t max_frame_height_minus_1 = br.ReadBits(frame_height_bits_minus_1 + 1U);

  if (reduced_still_picture_header == 0U) {
    if (br.ReadBit() != 0U) {  // frame_id_numbers_present_flag
      br.SkipBits(7U);         // delta_frame_id_length_minus_2(4) + additional_frame_id_len(3)
    }
  }

  br.SkipBits(3U);  // use_128x128_superblock + enable_filter_intra + enable_intra_edge_filter
  if (reduced_still_picture_header == 0U) {
    br.SkipBits(4U);  // interintra, masked, warped, dual_filter
    const uint32_t enable_order_hint = br.ReadBit();
    if (enable_order_hint != 0U) br.SkipBits(2U);  // jnt_comp + ref_frame_mvs
    const uint32_t seq_choose_sct = br.ReadBit();
    uint32_t seq_force_sct = 2U;
    if (seq_choose_sct == 0U) {
      seq_force_sct = br.ReadBit();
    }
    if (seq_force_sct > 0U) {
      if (br.ReadBit() == 0U) br.SkipBits(1U);  // seq_force_integer_mv
    }
    if (enable_order_hint != 0U) br.SkipBits(3U);  // order_hint_bits_minus_1
  }
  br.SkipBits(3U);  // enable_superres + enable_cdef + enable_restoration

  // color_config() (AV1 Spec §5.5.2)
  const uint32_t high_bitdepth = br.ReadBit();
  uint8_t bit_depth = (high_bitdepth != 0U) ? 10U : 8U;
  if (seq_profile == 2U && high_bitdepth != 0U) {
    if (br.ReadBit() != 0U) {  // twelve_bit
      bit_depth = 12U;
    }
  }
  const uint32_t mono_chrome = (seq_profile == 1U) ? 0U : br.ReadBit();

  uint32_t color_primaries = 2U;
  uint32_t transfer_characteristics = 2U;
  uint32_t matrix_coefficients = 2U;
  const uint32_t color_desc_present = br.ReadBit();
  if (color_desc_present != 0U) {
    color_primaries = br.ReadBits(8U);
    transfer_characteristics = br.ReadBits(8U);
    matrix_coefficients = br.ReadBits(8U);
  }
  if (!br.Ok()) return false;

  int32_t range = -1;
  if (mono_chrome != 0U) {
    range = static_cast<int32_t>(br.ReadBit());
    if (!br.Ok()) return false;
  } else if (color_primaries == 1U && transfer_characteristics == 13U &&
             matrix_coefficients == 0U) {
    range = 1;  // sRGB implies full range
  } else {
    range = static_cast<int32_t>(br.ReadBit());
    if (!br.Ok()) return false;
  }

  out_info->valid = true;
  out_info->seq_profile = static_cast<uint8_t>(seq_profile);
  out_info->bit_depth = bit_depth;
  out_info->max_frame_width = max_frame_width_minus_1 + 1U;
  out_info->max_frame_height = max_frame_height_minus_1 + 1U;
  out_info->color_primaries = static_cast<int32_t>(color_primaries);
  out_info->transfer_characteristics = static_cast<int32_t>(transfer_characteristics);
  out_info->matrix_coefficients = static_cast<int32_t>(matrix_coefficients);
  out_info->color_range = range;
  out_info->reduced_still_picture_header = (reduced_still_picture_header != 0U);
  return true;
}

bool Av1Parser::ParseSequenceHeaderColorRange(std::span<const std::byte> payload,
                                              int32_t* out_full_range) noexcept {
  if (out_full_range == nullptr) return false;
  Av1SequenceHeaderInfo info{};
  if (!ParseSequenceHeaderPayload(payload, &info) || info.color_range < 0) {
    return false;
  }
  *out_full_range = info.color_range;
  return true;
}

std::vector<std::byte> ConvertLengthPrefixedToAnnexB(std::span<const std::byte> avcc_or_hvcc) {
  if (avcc_or_hvcc.size() < 4U) return {};
  std::vector<std::byte> out;
  out.reserve(avcc_or_hvcc.size());

  size_t pos = 0U;
  while (pos < avcc_or_hvcc.size()) {
    if (avcc_or_hvcc.size() - pos < 4U) return {};
    const uint32_t nal_len =
        (static_cast<uint32_t>(static_cast<uint8_t>(avcc_or_hvcc[pos])) << 24U) |
        (static_cast<uint32_t>(static_cast<uint8_t>(avcc_or_hvcc[pos + 1U])) << 16U) |
        (static_cast<uint32_t>(static_cast<uint8_t>(avcc_or_hvcc[pos + 2U])) << 8U) |
        static_cast<uint32_t>(static_cast<uint8_t>(avcc_or_hvcc[pos + 3U]));
    pos += 4U;
    if (nal_len == 0U || nal_len > avcc_or_hvcc.size() - pos) return {};
    out.insert(out.end(), kAnnexBStartCode4.begin(), kAnnexBStartCode4.end());
    const auto nal = avcc_or_hvcc.subspan(pos, nal_len);
    out.insert(out.end(), nal.begin(), nal.end());
    pos += nal_len;
  }
  return out;
}

std::vector<std::byte> PrependParameterSets(
    std::span<const std::span<const std::byte>> param_sets,
    std::span<const std::byte> frame_bitstream) {
  size_t total = frame_bitstream.size() + (StartsWithAnnexB4(frame_bitstream) ? 0U : 4U);
  for (const auto ps : param_sets) {
    if (ps.empty()) continue;
    total += ps.size() + (StartsWithAnnexB4(ps) ? 0U : 4U);
  }
  std::vector<std::byte> out;
  out.reserve(total);
  for (const auto ps : param_sets) {
    if (ps.empty()) continue;
    if (!StartsWithAnnexB4(ps)) {
      out.insert(out.end(), kAnnexBStartCode4.begin(), kAnnexBStartCode4.end());
    }
    out.insert(out.end(), ps.begin(), ps.end());
  }
  if (!frame_bitstream.empty()) {
    if (!StartsWithAnnexB4(frame_bitstream)) {
      out.insert(out.end(), kAnnexBStartCode4.begin(), kAnnexBStartCode4.end());
    }
    out.insert(out.end(), frame_bitstream.begin(), frame_bitstream.end());
  }
  return out;
}

bool IsKeyFrame(common::VideoCodecType codec, std::span<const std::byte> bitstream) noexcept {
  switch (codec) {
    case common::VideoCodecType::kH264: {
      if (bitstream.size() < 5U) return false;
      const uint8_t nal_hdr = static_cast<uint8_t>(bitstream[4]);
      return (nal_hdr & 0x1DU) == 5U;
    }
    case common::VideoCodecType::kH265: {
      if (bitstream.size() < 5U) return false;
      const uint8_t nal_hdr = static_cast<uint8_t>(bitstream[4]);
      return (nal_hdr & 0x7CU) == 0x40U;
    }
    case common::VideoCodecType::kAv1: {
      const Av1Parser parser(bitstream);
      return parser.HasKeyFrame();
    }
    case common::VideoCodecType::kUndefined:
    default:
      return false;
  }
}

bool IsClosedRandomAccessPoint(common::VideoCodecType codec,
                               std::span<const std::byte> bitstream) noexcept {
  if (bitstream.empty()) return false;
  if (codec == common::VideoCodecType::kAv1) {
    const Av1Parser parser(bitstream);
    return parser.HasStrictKeyFrame() && parser.HasSequenceHeader();
  }

  if (codec == common::VideoCodecType::kH264) {
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
    ForEachAnnexBNalHeader(bitstream, [&](size_t nal_start) noexcept -> bool {
      const uint8_t nal_type = static_cast<uint8_t>(bitstream[nal_start]) & 0x1FU;
      if (nal_type == 7U) has_sps = true;
      else if (nal_type == 8U) has_pps = true;
      else if (nal_type == 5U) has_idr = true;
      else if (nal_type >= 1U && nal_type <= 4U) return false;  // Non-IDR VCL slice: early exit.
      return !(has_sps && has_pps && has_idr);
    });
    return has_sps && has_pps && has_idr;
  }

  if (codec == common::VideoCodecType::kH265) {
    const size_t n = bitstream.size();
    bool has_vps = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
    ForEachAnnexBNalHeader(bitstream, [&](size_t nal_start) noexcept -> bool {
      if (nal_start + 1U >= n) return false;
      // Reject 1-byte truncated NAL immediately followed by another Annex-B start code.
      if (nal_start + 3U < n && static_cast<uint8_t>(bitstream[nal_start + 1U]) == 0x00U &&
          static_cast<uint8_t>(bitstream[nal_start + 2U]) == 0x00U &&
          (static_cast<uint8_t>(bitstream[nal_start + 3U]) == 0x01U ||
           (nal_start + 4U < n && static_cast<uint8_t>(bitstream[nal_start + 3U]) == 0x00U &&
            static_cast<uint8_t>(bitstream[nal_start + 4U]) == 0x01U))) {
        return true;
      }
      const uint8_t nal_type =
          static_cast<uint8_t>((static_cast<uint8_t>(bitstream[nal_start]) >> 1U) & 0x3FU);
      if (nal_type == 32U) has_vps = true;
      else if (nal_type == 33U) has_sps = true;
      else if (nal_type == 34U) has_pps = true;
      // Only IDR_W_RADL (19) and IDR_N_LP (20) qualify; CRA (21) is explicitly rejected!
      else if (nal_type == 19U || nal_type == 20U) has_idr = true;
      else if (nal_type <= 9U || nal_type == 21U) return false;  // Non-IDR/CRA VCL: early exit.
      return !(has_vps && has_sps && has_pps && has_idr);
    });
    return has_vps && has_sps && has_pps && has_idr;
  }

  return false;
}

bool ParseH265SpsInfo(std::span<const std::byte> bitstream, H265SpsInfo* out_info) noexcept {
  if (out_info == nullptr) return false;
  *out_info = H265SpsInfo{};

  bool parsed = false;
  const size_t n = bitstream.size();
  const auto* raw = reinterpret_cast<const uint8_t*>(bitstream.data());
  ForEachAnnexBNalHeader(bitstream, [&](size_t nal_start) noexcept -> bool {
    if (nal_start + 4U > n) return false;
    const uint8_t nal_type = static_cast<uint8_t>((raw[nal_start] >> 1U) & 0x3FU);
    if (nal_type <= 21U) return false;  // VCL slice reached without SPS (early exit!).
    if (nal_type != 33U) return true;

    size_t next_sc_len = 0U;
    size_t nal_end = FindNextAnnexBStartCode(raw, n, nal_start, &next_sc_len);
    while (nal_end > nal_start && raw[nal_end - 1U] == 0x00U && next_sc_len == 3U && nal_end < n) {
      --nal_end;
    }
    if (nal_end <= nal_start + 3U) return true;

    const std::vector<uint8_t> rbsp =
        UnescapeRbsp(bitstream.subspan(nal_start + 2U, nal_end - nal_start - 2U));
    parsed = ParseHevcSpsRbspPrefix(rbsp, out_info, nullptr);
    return false;
  });
  return parsed;
}

std::vector<std::byte> RewriteHevcSpsVui(std::span<const std::byte> annexb_bitstream,
                                         uint8_t color_primaries,
                                         uint8_t transfer_characteristics, uint8_t matrix_coeffs,
                                         bool full_range) {
  const size_t n = annexb_bitstream.size();
  if (n < 8U) return {};
  const auto* raw = reinterpret_cast<const uint8_t*>(annexb_bitstream.data());

  size_t sps_nal_start = n;
  size_t sps_nal_end = n;
  ForEachAnnexBNalHeader(annexb_bitstream, [&](size_t nal_start) noexcept -> bool {
    if (nal_start + 4U > n) return false;
    const uint8_t nal_type = static_cast<uint8_t>((raw[nal_start] >> 1U) & 0x3FU);
    if (nal_type <= 21U) return false;
    if (nal_type != 33U) return true;
    size_t next_sc_len = 0U;
    size_t nal_end = FindNextAnnexBStartCode(raw, n, nal_start, &next_sc_len);
    while (nal_end > nal_start && raw[nal_end - 1U] == 0x00U && next_sc_len == 3U && nal_end < n) {
      --nal_end;
    }
    if (nal_end <= nal_start + 3U) return true;
    sps_nal_start = nal_start;
    sps_nal_end = nal_end;
    return false;
  });
  if (sps_nal_start >= n || sps_nal_end <= sps_nal_start + 3U) return {};

  const std::vector<uint8_t> rbsp = UnescapeRbsp(
      annexb_bitstream.subspan(sps_nal_start + 2U, sps_nal_end - sps_nal_start - 2U));
  size_t vui_bit_pos = 0U;
  if (!ParseHevcSpsRbspPrefix(rbsp, nullptr, &vui_bit_pos)) {
    return {};
  }

  LocalBitWriter bw;
  for (size_t b = 0U; b < vui_bit_pos; ++b) {
    const uint8_t byte = rbsp[b >> 3U];
    const uint32_t shift = 7U - static_cast<uint32_t>(b & 7U);
    bw.WriteBit((static_cast<uint32_t>(byte) >> shift) & 1U);
  }
  bw.WriteBit(1U);                                 // vui_parameters_present_flag
  bw.WriteBit(0U);                                 // aspect_ratio_info_present_flag
  bw.WriteBit(0U);                                 // overscan_info_present_flag
  bw.WriteBit(1U);                                 // video_signal_type_present_flag
  bw.WriteBits(5U, 3U);                            // video_format = Unspecified
  bw.WriteBit(full_range ? 1U : 0U);               // video_full_range_flag
  bw.WriteBit(1U);                                 // colour_description_present_flag
  bw.WriteBits(color_primaries, 8U);               // colour_primaries
  bw.WriteBits(transfer_characteristics, 8U);      // transfer_characteristics
  bw.WriteBits(matrix_coeffs, 8U);                 // matrix_coeffs
  bw.WriteBit(0U);                                 // chroma_loc_info_present_flag
  bw.WriteBit(0U);                                 // neutral_chroma_indication_flag
  bw.WriteBit(0U);                                 // field_seq_flag
  bw.WriteBit(0U);                                 // frame_field_info_present_flag
  bw.WriteBit(0U);                                 // default_display_window_flag
  bw.WriteBit(0U);                                 // vui_timing_info_present_flag
  bw.WriteBit(0U);                                 // bitstream_restriction_flag
  bw.WriteBit(0U);                                 // sps_extension_present_flag
  bw.WriteRbspTrailingBits();

  // Reassemble Annex-B: [prefix including SPS 2-byte NAL hdr] + [escaped new RBSP] + [rest].
  std::vector<std::byte> out;
  out.reserve(n + 32U);
  out.insert(out.end(), annexb_bitstream.begin(),
             annexb_bitstream.begin() + static_cast<ptrdiff_t>(sps_nal_start + 2U));
  uint32_t zeros = 0U;
  for (const uint8_t b : bw.Bytes()) {
    if (zeros >= 2U && b <= 0x03U) {
      out.push_back(std::byte{0x03});
      zeros = 0U;
    }
    out.push_back(static_cast<std::byte>(b));
    zeros = (b == 0x00U) ? (zeros + 1U) : 0U;
  }
  out.insert(out.end(), annexb_bitstream.begin() + static_cast<ptrdiff_t>(sps_nal_end),
             annexb_bitstream.end());
  return out;
}

bool ParseAv1SequenceHeader(std::span<const std::byte> bitstream,
                            Av1SequenceHeaderInfo* out_info) noexcept {
  return Av1Parser(bitstream).ParseSequenceHeader(out_info);
}

bool ParseAv1BitstreamInfo(std::span<const std::byte> bitstream,
                           Av1BitstreamInfo* out_info) noexcept {
  return Av1Parser(bitstream).ParseFrameInfo(out_info);
}

int32_t ParseVideoFullRange(common::VideoCodecType codec,
                            std::span<const std::byte> bitstream) noexcept {
  if (bitstream.empty()) return -1;
  switch (codec) {
    case common::VideoCodecType::kH264: {
      int32_t result = -1;
      const size_t n = bitstream.size();
      const auto* raw = reinterpret_cast<const uint8_t*>(bitstream.data());
      ForEachAnnexBNalHeader(bitstream, [&](size_t nal_start) noexcept -> bool {
        const uint8_t nal_type = raw[nal_start] & 0x1FU;
        if (nal_type >= 1U && nal_type <= 5U) return false;  // VCL slice reached without SPS.
        if (nal_type == 7U) {
          size_t next_sc_len = 0U;
          size_t nal_end = FindNextAnnexBStartCode(raw, n, nal_start, &next_sc_len);
          while (nal_end > nal_start && raw[nal_end - 1U] == 0x00U && next_sc_len == 3U &&
                 nal_end < n) {
            --nal_end;
          }
          result = ParseH264SpsFullRange(bitstream.subspan(nal_start, nal_end - nal_start));
          return false;
        }
        return true;
      });
      return result;
    }
    case common::VideoCodecType::kH265: {
      H265SpsInfo info{};
      if (ParseH265SpsInfo(bitstream, &info)) {
        return info.video_full_range_flag;
      }
      return -1;
    }
    case common::VideoCodecType::kAv1: {
      const Av1Parser parser(bitstream);
      int32_t full_range = -1;
      return parser.GetVideoFullRange(&full_range) ? full_range : -1;
    }
    case common::VideoCodecType::kUndefined:
    default:
      return -1;
  }
}

}  // namespace openpico::media::video
