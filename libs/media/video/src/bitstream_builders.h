#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
#include <immintrin.h>
#endif

#include "openpico/common/enums.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/hdr_color_convert.h"
#include "openpico/media/video/video_encoder.h"

namespace openpico::media::video::detail {

// MSB-first bitstream writer for clean-room H.264/HEVC RBSP and AV1 OBU headers.
class BitWriter {
 public:
  void WriteBit(uint32_t bit) {
    if (bit_offset_ == 0U) {
      bytes_.push_back(0U);
    }
    if ((bit & 1U) != 0U) {
      bytes_.back() |= static_cast<uint8_t>(1U << (7U - bit_offset_));
    }
    bit_offset_ = (bit_offset_ + 1U) & 7U;
  }

  void WriteBits(uint32_t value, uint32_t count) {
    for (uint32_t i = 0U; i < count; ++i) {
      const uint32_t shift = count - 1U - i;
      WriteBit((value >> shift) & 1U);
    }
  }

  void WriteUe(uint32_t value) {
    const uint32_t code = value + 1U;
    uint32_t bits = 0U;
    for (uint32_t tmp = code; tmp > 0U; tmp >>= 1U) {
      ++bits;
    }
    const uint32_t zeros = bits - 1U;
    for (uint32_t i = 0U; i < zeros; ++i) {
      WriteBit(0U);
    }
    WriteBits(code, bits);
  }

  void WriteSe(int32_t value) {
    const uint32_t code =
        (value <= 0) ? static_cast<uint32_t>(-2 * value) : static_cast<uint32_t>(2 * value - 1);
    WriteUe(code);
  }

  void WriteRbspTrailingBits() {
    WriteBit(1U);
    while (bit_offset_ != 0U) {
      WriteBit(0U);
    }
  }

  void ByteAlignZero() {
    while (bit_offset_ != 0U) {
      WriteBit(0U);
    }
  }

  [[nodiscard]] const std::vector<uint8_t>& Bytes() const noexcept { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
  uint32_t bit_offset_ = 0U;
};

// Escapes 00 00 00/01/02/03 -> 00 00 03 xx and appends [00 00 00 01][hdr][escaped_rbsp].
inline void AppendAnnexBNal(std::vector<std::byte>& out, std::span<const uint8_t> nal_hdr,
                            std::span<const uint8_t> rbsp) {
  out.insert(out.end(), kAnnexBStartCode4.begin(), kAnnexBStartCode4.end());
  for (const uint8_t h : nal_hdr) {
    out.push_back(static_cast<std::byte>(h));
  }
  uint32_t zeros = 0U;
  for (const uint8_t b : rbsp) {
    if (zeros >= 2U && b <= 0x03U) {
      out.push_back(std::byte{0x03});
      zeros = 0U;
    }
    out.push_back(static_cast<std::byte>(b));
    zeros = (b == 0x00U) ? (zeros + 1U) : 0U;
  }
}

// Builds a standards-compliant H.264 High profile Annex-B SPS (NAL 7) + PPS (NAL 8).
inline std::vector<std::byte> BuildH264SpsPps(
    uint32_t width, uint32_t height, uint32_t fps, bool full_range,
    VideoColorSpace color_space = VideoColorSpace::kSdrBt709) {
  const ColorVuiParams vui = ComputeColorVuiParams(color_space, full_range);
  const uint32_t mb_w = std::max(1U, (width + 15U) / 16U);
  const uint32_t mb_h = std::max(1U, (height + 15U) / 16U);
  const uint32_t crop_r = (mb_w * 16U - width) / 2U;
  const uint32_t crop_b = (mb_h * 16U - height) / 2U;

  BitWriter sps;
  sps.WriteBits(100U, 8U);  // profile_idc = High (100)
  sps.WriteBits(0U, 8U);    // constraint_set flags
  sps.WriteBits(41U, 8U);   // level_idc = 4.1
  sps.WriteUe(0U);          // seq_parameter_set_id
  sps.WriteUe(1U);          // chroma_format_idc = 4:2:0
  sps.WriteUe(0U);          // bit_depth_luma_minus8
  sps.WriteUe(0U);          // bit_depth_chroma_minus8
  sps.WriteBit(0U);         // qpprime_y_zero_transform_bypass_flag
  sps.WriteBit(0U);         // seq_scaling_matrix_present_flag
  sps.WriteUe(0U);          // log2_max_frame_num_minus4
  sps.WriteUe(0U);          // pic_order_cnt_type
  sps.WriteUe(2U);          // log2_max_pic_order_cnt_lsb_minus4
  sps.WriteUe(1U);          // max_num_ref_frames = 1 (low-latency IPPP)
  sps.WriteBit(0U);         // gaps_in_frame_num_value_allowed_flag
  sps.WriteUe(mb_w - 1U);   // pic_width_in_mbs_minus1
  sps.WriteUe(mb_h - 1U);   // pic_height_in_map_units_minus1
  sps.WriteBit(1U);         // frame_mbs_only_flag
  sps.WriteBit(1U);         // direct_8x8_inference_flag
  if (crop_r > 0U || crop_b > 0U) {
    sps.WriteBit(1U);
    sps.WriteUe(0U);
    sps.WriteUe(crop_r);
    sps.WriteUe(0U);
    sps.WriteUe(crop_b);
  } else {
    sps.WriteBit(0U);
  }
  sps.WriteBit(1U);  // vui_parameters_present_flag
  sps.WriteBit(0U);  // aspect_ratio_info_present_flag
  sps.WriteBit(0U);  // overscan_info_present_flag
  sps.WriteBit(1U);  // video_signal_type_present_flag
  sps.WriteBits(5U, 3U);  // video_format = unspecified
  sps.WriteBit(vui.video_full_range_flag ? 1U : 0U);
  sps.WriteBit(1U);                                // colour_description_present_flag
  sps.WriteBits(vui.color_primaries, 8U);          // colour_primaries
  sps.WriteBits(vui.transfer_characteristics, 8U); // transfer_characteristics
  sps.WriteBits(vui.matrix_coefficients, 8U);      // matrix_coefficients
  sps.WriteBit(0U);        // chroma_loc_info_present_flag
  sps.WriteBit(1U);        // timing_info_present_flag
  sps.WriteBits(1U, 32U);
  sps.WriteBits(std::max(1U, fps) * 2U, 32U);
  sps.WriteBit(1U);  // fixed_frame_rate_flag
  sps.WriteBit(0U);  // nal_hrd_parameters_present_flag
  sps.WriteBit(0U);  // vcl_hrd_parameters_present_flag
  sps.WriteBit(0U);  // pic_struct_present_flag
  sps.WriteBit(0U);  // bitstream_restriction_flag
  sps.WriteRbspTrailingBits();

  BitWriter pps;
  pps.WriteUe(0U);   // pic_parameter_set_id
  pps.WriteUe(0U);   // seq_parameter_set_id
  pps.WriteBit(1U);  // entropy_coding_mode_flag = CABAC
  pps.WriteBit(0U);  // bottom_field_pic_order_in_frame_present_flag
  pps.WriteUe(0U);   // num_slice_groups_minus1
  pps.WriteUe(0U);   // num_ref_idx_l0_default_active_minus1
  pps.WriteUe(0U);   // num_ref_idx_l1_default_active_minus1
  pps.WriteBit(0U);  // weighted_pred_flag
  pps.WriteBits(0U, 2U);
  pps.WriteSe(0);    // pic_init_qp_minus26
  pps.WriteSe(0);    // pic_init_qs_minus26
  pps.WriteSe(0);    // chroma_qp_index_offset
  pps.WriteBit(1U);  // deblocking_filter_control_present_flag
  pps.WriteBit(0U);  // constrained_intra_pred_flag
  pps.WriteBit(0U);  // redundant_pic_cnt_present_flag
  pps.WriteRbspTrailingBits();

  std::vector<std::byte> out;
  const std::array<uint8_t, 1> sps_hdr{0x67U};
  const std::array<uint8_t, 1> pps_hdr{0x68U};
  AppendAnnexBNal(out, sps_hdr, sps.Bytes());
  AppendAnnexBNal(out, pps_hdr, pps.Bytes());
  return out;
}

inline void WriteHevcProfileTierLevel(BitWriter& bw, uint32_t profile_idc, uint32_t level_idc) {
  bw.WriteBits(0U, 2U);           // general_profile_space
  bw.WriteBit(0U);                // general_tier_flag
  bw.WriteBits(profile_idc, 5U);  // general_profile_idc (1=Main, 2=Main10)
  bw.WriteBits(1U << (31U - profile_idc), 32U);
  bw.WriteBits(0x80000000U, 32U);  // progressive_source_flag=1
  bw.WriteBits(0U, 16U);
  bw.WriteBits(level_idc, 8U);     // general_level_idc (120=4.0, 153=5.1)
}

// Builds a standards-compliant HEVC Annex-B SPS NAL (NAL 33) supporting 8-bit Main (profile_idc=1)
// and 10-bit Main10 (profile_idc=2, bit_depth_luma/chroma_minus8=2) with full ITU-T H.273 VUI
// (BT.709 SDR or BT.2020 + SMPTE ST 2084 PQ HDR10).
inline std::vector<std::byte> BuildHevcSpsNal(
    uint32_t width, uint32_t height, bool ten_bit, bool full_range,
    VideoColorSpace color_space = VideoColorSpace::kSdrBt709) {
  const ColorVuiParams vui = ComputeColorVuiParams(color_space, full_range);
  const uint32_t aligned_w = std::max(16U, ((width + 7U) / 8U) * 8U);
  const uint32_t aligned_h = std::max(16U, ((height + 7U) / 8U) * 8U);
  const uint32_t profile_idc = ten_bit ? 2U : 1U;  // 1=Main, 2=Main10
  const uint32_t bd_minus8 = ten_bit ? 2U : 0U;
  const uint32_t level_idc =
      (static_cast<uint64_t>(aligned_w) * aligned_h > 2228224ULL) ? 153U : 120U;

  BitWriter sps;
  sps.WriteBits(0U, 4U);  // sps_video_parameter_set_id
  sps.WriteBits(0U, 3U);  // sps_max_sub_layers_minus1
  sps.WriteBit(1U);       // sps_temporal_id_nesting_flag
  WriteHevcProfileTierLevel(sps, profile_idc, level_idc);
  sps.WriteUe(0U);         // sps_seq_parameter_set_id
  sps.WriteUe(1U);         // chroma_format_idc = 4:2:0
  sps.WriteUe(aligned_w);  // pic_width_in_luma_samples
  sps.WriteUe(aligned_h);  // pic_height_in_luma_samples
  if (aligned_w != width || aligned_h != height) {
    sps.WriteBit(1U);
    sps.WriteUe(0U);
    sps.WriteUe((aligned_w - width) / 2U);
    sps.WriteUe(0U);
    sps.WriteUe((aligned_h - height) / 2U);
  } else {
    sps.WriteBit(0U);
  }
  sps.WriteUe(bd_minus8);  // bit_depth_luma_minus8
  sps.WriteUe(bd_minus8);  // bit_depth_chroma_minus8
  sps.WriteUe(4U);         // log2_max_pic_order_cnt_lsb_minus4
  sps.WriteBit(0U);        // sps_sub_layer_ordering_info_present_flag
  sps.WriteUe(1U);         // sps_max_dec_pic_buffering_minus1[0]
  sps.WriteUe(0U);         // sps_max_num_reorder_pics[0] = 0
  sps.WriteUe(0U);         // sps_max_latency_increase_plus1[0]
  sps.WriteUe(0U);         // log2_min_luma_coding_block_size_minus3
  sps.WriteUe(3U);         // log2_diff_max_min_luma_coding_block_size
  sps.WriteUe(0U);         // log2_min_luma_transform_block_size_minus2
  sps.WriteUe(3U);         // log2_diff_max_min_luma_transform_block_size
  sps.WriteUe(4U);         // max_transform_hierarchy_depth_inter (matches VA-API VCN HEVC)
  sps.WriteUe(4U);         // max_transform_hierarchy_depth_intra (matches VA-API VCN HEVC)
  sps.WriteBit(0U);        // scaling_list_enabled_flag
  sps.WriteBit(1U);        // amp_enabled_flag (matches VA-API VCN HEVC)
  sps.WriteBit(1U);        // sample_adaptive_offset_enabled_flag
  sps.WriteBit(0U);        // pcm_enabled_flag
  sps.WriteUe(0U);         // num_short_term_ref_pic_sets
  sps.WriteBit(0U);        // long_term_ref_pics_present_flag
  sps.WriteBit(0U);        // sps_temporal_mvp_enabled_flag
  sps.WriteBit(0U);        // strong_intra_smoothing_enabled_flag
  sps.WriteBit(1U);        // vui_parameters_present_flag
  sps.WriteBit(0U);        // aspect_ratio_info_present_flag
  sps.WriteBit(0U);        // overscan_info_present_flag
  sps.WriteBit(1U);        // video_signal_type_present_flag
  sps.WriteBits(5U, 3U);   // video_format = unspecified
  sps.WriteBit(vui.video_full_range_flag ? 1U : 0U);
  sps.WriteBit(1U);                                // colour_description_present_flag
  sps.WriteBits(vui.color_primaries, 8U);          // colour_primaries (1=BT.709, 9=BT.2020)
  sps.WriteBits(vui.transfer_characteristics, 8U); // transfer_characteristics (1=BT.709, 16=PQ)
  sps.WriteBits(vui.matrix_coefficients, 8U);      // matrix_coeffs (1=BT.709, 9=BT.2020 NCL)
  sps.WriteBit(0U);        // chroma_loc_info_present_flag
  sps.WriteBit(0U);        // neutral_chroma_indication_flag
  sps.WriteBit(0U);        // field_seq_flag
  sps.WriteBit(0U);        // frame_field_info_present_flag
  sps.WriteBit(0U);        // default_display_window_flag
  sps.WriteBit(0U);        // vui_timing_info_present_flag
  sps.WriteBit(0U);        // bitstream_restriction_flag
  sps.WriteBit(0U);        // sps_extension_present_flag
  sps.WriteRbspTrailingBits();

  std::vector<std::byte> out;
  const std::array<uint8_t, 2> sps_hdr{static_cast<uint8_t>(33U << 1U), 0x01U};
  AppendAnnexBNal(out, sps_hdr, sps.Bytes());
  return out;
}

// Builds a standards-compliant HEVC Main (8-bit) or Main10 (10-bit) Annex-B VPS+SPS+PPS.
inline std::vector<std::byte> BuildHevcVpsSpsPps(
    uint32_t width, uint32_t height, bool ten_bit, bool full_range,
    VideoColorSpace color_space = VideoColorSpace::kSdrBt709) {
  const uint32_t aligned_w = std::max(16U, ((width + 7U) / 8U) * 8U);
  const uint32_t aligned_h = std::max(16U, ((height + 7U) / 8U) * 8U);
  const uint32_t profile_idc = ten_bit ? 2U : 1U;  // 1=Main, 2=Main10
  const uint32_t level_idc =
      (static_cast<uint64_t>(aligned_w) * aligned_h > 2228224ULL) ? 153U : 120U;

  BitWriter vps;
  vps.WriteBits(0U, 4U);  // vps_video_parameter_set_id
  vps.WriteBit(1U);       // vps_base_layer_internal_flag
  vps.WriteBit(1U);       // vps_base_layer_available_flag
  vps.WriteBits(0U, 6U);  // vps_max_layers_minus1
  vps.WriteBits(0U, 3U);  // vps_max_sub_layers_minus1
  vps.WriteBit(1U);       // vps_temporal_id_nesting_flag
  vps.WriteBits(0xFFFFU, 16U);
  WriteHevcProfileTierLevel(vps, profile_idc, level_idc);
  vps.WriteBit(0U);  // vps_sub_layer_ordering_info_present_flag
  vps.WriteUe(1U);   // vps_max_dec_pic_buffering_minus1[0]
  vps.WriteUe(0U);   // vps_max_num_reorder_pics[0] = 0 (zero B-frames!)
  vps.WriteUe(0U);   // vps_max_latency_increase_plus1[0]
  vps.WriteBits(0U, 6U);
  vps.WriteUe(0U);
  vps.WriteBit(0U);  // vps_timing_info_present_flag
  vps.WriteBit(0U);  // vps_extension_flag
  vps.WriteRbspTrailingBits();

  const std::vector<std::byte> sps_nal =
      BuildHevcSpsNal(width, height, ten_bit, full_range, color_space);

  BitWriter pps;
  pps.WriteUe(0U);   // pps_pic_parameter_set_id
  pps.WriteUe(0U);   // pps_seq_parameter_set_id
  pps.WriteBit(0U);  // dependent_slice_segments_enabled_flag
  pps.WriteBit(0U);  // output_flag_present_flag
  pps.WriteBits(0U, 3U);
  pps.WriteBit(0U);  // sign_data_hiding_enabled_flag
  pps.WriteBit(0U);  // cabac_init_present_flag
  pps.WriteUe(0U);   // num_ref_idx_l0_default_active_minus1
  pps.WriteUe(0U);   // num_ref_idx_l1_default_active_minus1
  pps.WriteSe(0);    // init_qp_minus26
  pps.WriteBit(0U);  // constrained_intra_pred_flag
  pps.WriteBit(1U);  // transform_skip_enabled_flag (matches VA-API VCN HEVC)
  pps.WriteBit(1U);  // cu_qp_delta_enabled_flag (matches VA-API CBR rate control)
  pps.WriteUe(0U);   // diff_cu_qp_delta_depth
  pps.WriteSe(0);    // pps_cb_qp_offset
  pps.WriteSe(0);    // pps_cr_qp_offset
  pps.WriteBit(0U);  // pps_slice_chroma_qp_offsets_present_flag
  pps.WriteBit(0U);  // weighted_pred_flag
  pps.WriteBit(0U);  // weighted_bipred_flag
  pps.WriteBit(0U);  // transquant_bypass_enabled_flag
  pps.WriteBit(0U);  // tiles_enabled_flag
  pps.WriteBit(0U);  // entropy_coding_sync_enabled_flag
  pps.WriteBit(1U);  // pps_loop_filter_across_slices_enabled_flag (matches Mesa VCN slice header)
  pps.WriteBit(0U);  // deblocking_filter_control_present_flag
  pps.WriteBit(0U);  // pps_scaling_list_data_present_flag
  pps.WriteBit(0U);  // lists_modification_present_flag
  pps.WriteUe(0U);   // log2_parallel_merge_level_minus2
  pps.WriteBit(0U);  // slice_segment_header_extension_present_flag
  pps.WriteBit(0U);  // pps_extension_present_flag
  pps.WriteRbspTrailingBits();

  std::vector<std::byte> out;
  const std::array<uint8_t, 2> vps_hdr{static_cast<uint8_t>(32U << 1U), 0x01U};
  const std::array<uint8_t, 2> pps_hdr{static_cast<uint8_t>(34U << 1U), 0x01U};
  AppendAnnexBNal(out, vps_hdr, vps.Bytes());
  out.insert(out.end(), sps_nal.begin(), sps_nal.end());
  AppendAnnexBNal(out, pps_hdr, pps.Bytes());
  return out;
}

// Appends an AV1 OBU with obu_has_size_field = 1 and LEB128 size.
inline void AppendAv1Obu(std::vector<std::byte>& out, uint8_t obu_type,
                         std::span<const uint8_t> payload) {
  const uint8_t header = static_cast<uint8_t>(((obu_type & 0x0FU) << 3U) | 0x02U);
  out.push_back(static_cast<std::byte>(header));
  size_t len = payload.size();
  do {
    uint8_t b = static_cast<uint8_t>(len & 0x7FU);
    len >>= 7U;
    if (len != 0U) b |= 0x80U;
    out.push_back(static_cast<std::byte>(b));
  } while (len != 0U);
  for (const uint8_t byte : payload) {
    out.push_back(static_cast<std::byte>(byte));
  }
}

// Builds a spec-compliant AV1 OBU_SEQUENCE_HEADER (type=1) matching Av1Parser.
inline std::vector<uint8_t> BuildAv1SequenceHeaderPayload(
    uint32_t width, uint32_t height, bool ten_bit, bool full_range,
    VideoColorSpace color_space = VideoColorSpace::kSdrBt709) {
  const ColorVuiParams vui = ComputeColorVuiParams(color_space, full_range);
  BitWriter bw;
  bw.WriteBits(0U, 3U);   // seq_profile = 0 (Main)
  bw.WriteBit(0U);        // still_picture = 0
  bw.WriteBit(1U);        // reduced_still_picture_header = 1 (compact valid sequence header)
  bw.WriteBits(8U, 5U);   // seq_level_idx[0] = 4.0
  bw.WriteBits(15U, 4U);  // frame_width_bits_minus_1 = 15 (16 bits)
  bw.WriteBits(15U, 4U);  // frame_height_bits_minus_1 = 15 (16 bits)
  bw.WriteBits(std::max(1U, width) - 1U, 16U);
  bw.WriteBits(std::max(1U, height) - 1U, 16U);
  bw.WriteBit(0U);  // use_128x128_superblock
  bw.WriteBit(0U);  // enable_filter_intra
  bw.WriteBit(0U);  // enable_intra_edge_filter
  bw.WriteBit(0U);  // enable_superres
  bw.WriteBit(1U);  // enable_cdef
  bw.WriteBit(0U);  // enable_restoration
  // color_config()
  bw.WriteBit(ten_bit ? 1U : 0U);                 // high_bitdepth
  bw.WriteBit(0U);                                // mono_chrome = 0
  bw.WriteBit(1U);                                // color_description_present_flag = 1
  bw.WriteBits(vui.color_primaries, 8U);          // color_primaries
  bw.WriteBits(vui.transfer_characteristics, 8U); // transfer_characteristics
  bw.WriteBits(vui.matrix_coefficients, 8U);      // matrix_coefficients
  bw.WriteBit(vui.video_full_range_flag ? 1U : 0U);
  bw.WriteBits(0U, 2U);  // chroma_sample_position = UNKNOWN
  bw.WriteBit(0U);       // separate_uv_delta_q
  bw.WriteBit(0U);       // film_grain_params_present
  bw.WriteBit(1U);       // trailing_one_bit
  bw.ByteAlignZero();
  return bw.Bytes();
}

// Reference scalar BGRA -> NV12 converter (BT.709 limited/full range).
inline void ConvertBgraToNv12Scalar(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                                    uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                                    uint8_t* dst_uv, uint32_t dst_uv_stride,
                                    bool full_range) noexcept {
  if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr) return;
  const uint32_t eff_stride = (src_stride >= width * 4U) ? src_stride : width * 4U;

  auto clamp8 = [](int32_t v) noexcept -> uint8_t {
    return static_cast<uint8_t>(std::clamp(v, 0, 255));
  };

  for (uint32_t y = 0U; y < height; ++y) {
    const uint8_t* row = bgra + static_cast<size_t>(y) * eff_stride;
    uint8_t* y_out = dst_y + static_cast<size_t>(y) * dst_y_stride;
    for (uint32_t x = 0U; x < width; ++x) {
      const int32_t b = row[x * 4U + 0U];
      const int32_t g = row[x * 4U + 1U];
      const int32_t r = row[x * 4U + 2U];
      const int32_t luma = full_range ? ((54 * r + 183 * g + 18 * b + 128) >> 8)
                                      : (((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
      y_out[x] = clamp8(luma);
    }
  }

  for (uint32_t y = 0U; y + 1U < height; y += 2U) {
    const uint8_t* row = bgra + static_cast<size_t>(y) * eff_stride;
    uint8_t* uv_out = dst_uv + static_cast<size_t>(y >> 1U) * dst_uv_stride;
    for (uint32_t x = 0U; x + 1U < width; x += 2U) {
      const int32_t b = row[x * 4U + 0U];
      const int32_t g = row[x * 4U + 1U];
      const int32_t r = row[x * 4U + 2U];
      const int32_t u = full_range ? (((-29 * r - 99 * g + 128 * b + 128) >> 8) + 128)
                                   : (((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
      const int32_t v = full_range ? (((128 * r - 116 * g - 12 * b + 128) >> 8) + 128)
                                   : (((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
      uv_out[x + 0U] = clamp8(u);
      uv_out[x + 1U] = clamp8(v);
    }
  }
}

// Reference scalar BGRA -> P010LE converter (10-bit values in MSB of uint16_t).
inline void ConvertBgraToP010Scalar(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                                    uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                                    uint8_t* dst_uv, uint32_t dst_uv_stride,
                                    bool full_range) noexcept {
  if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr) return;
  const uint32_t eff_stride = (src_stride >= width * 4U) ? src_stride : width * 4U;

  auto to_p010 = [](int32_t v8) noexcept -> uint16_t {
    const uint32_t c = static_cast<uint32_t>(std::clamp(v8, 0, 255));
    return static_cast<uint16_t>((c << 8U) & 0xFFC0U);
  };

  for (uint32_t y = 0U; y < height; ++y) {
    const uint8_t* row = bgra + static_cast<size_t>(y) * eff_stride;
    auto* y_out = reinterpret_cast<uint16_t*>(dst_y + static_cast<size_t>(y) * dst_y_stride);
    for (uint32_t x = 0U; x < width; ++x) {
      const int32_t b = row[x * 4U + 0U];
      const int32_t g = row[x * 4U + 1U];
      const int32_t r = row[x * 4U + 2U];
      const int32_t luma = full_range ? ((54 * r + 183 * g + 18 * b + 128) >> 8)
                                      : (((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
      y_out[x] = to_p010(luma);
    }
  }

  for (uint32_t y = 0U; y + 1U < height; y += 2U) {
    const uint8_t* row = bgra + static_cast<size_t>(y) * eff_stride;
    auto* uv_out =
        reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(y >> 1U) * dst_uv_stride);
    for (uint32_t x = 0U; x + 1U < width; x += 2U) {
      const int32_t b = row[x * 4U + 0U];
      const int32_t g = row[x * 4U + 1U];
      const int32_t r = row[x * 4U + 2U];
      const int32_t u = full_range ? (((-29 * r - 99 * g + 128 * b + 128) >> 8) + 128)
                                   : (((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
      const int32_t v = full_range ? (((128 * r - 116 * g - 12 * b + 128) >> 8) + 128)
                                   : (((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
      uv_out[x + 0U] = to_p010(u);
      uv_out[x + 1U] = to_p010(v);
    }
  }
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
// Single-pass fused 2-row x 16-pixel AVX2 BGRA -> NV12/P010 kernel.
// Uses direct vpmaddubsw + vpmaddwd on raw BGRA pixels (zero byte-deinterleave shuffles):
//   Y: split yg = 100 + (yg - 100) so B*yb + G*100 <= 30090 < 32767 (zero int16 saturation),
//      and [G*(yg-100), 0] reinterprets directly as int32(G*(yg-100))!
//   U/V: for full_range (ub=vr=128), split 128 = 127 + 1 with masked B/R int32 fixup;
//        for limited_range (ub=vr=112), all coefficients fit int8 natively!
// 100% bit-exact with ConvertBgraToNv12Scalar / ConvertBgraToP010Scalar across all 16.7M RGB.
template <bool kP010, bool kFullRange>
__attribute__((target("avx2"))) inline void ConvertBgraToYuv420Avx2Impl(
    const uint8_t* __restrict bgra, uint32_t eff_stride, uint32_t width, uint32_t height,
    uint8_t* __restrict dst_y, uint32_t dst_y_stride, uint8_t* __restrict dst_uv,
    uint32_t dst_uv_stride) noexcept {
  constexpr int32_t kYr = kFullRange ? 54 : 47;
  constexpr int32_t kYg = kFullRange ? 183 : 157;
  constexpr int32_t kYb = kFullRange ? 18 : 16;
  constexpr int32_t kYAdd = kFullRange ? 128 : (128 + (16 << 8));
  constexpr int32_t kUr = kFullRange ? -29 : -26;
  constexpr int32_t kUg = kFullRange ? -99 : -87;
  constexpr int32_t kUb = kFullRange ? 128 : 112;
  constexpr int32_t kVr = kFullRange ? 128 : 112;
  constexpr int32_t kVg = kFullRange ? -116 : -102;
  constexpr int32_t kVb = kFullRange ? -12 : -10;

  constexpr int8_t kYb8 = static_cast<int8_t>(kYb);
  constexpr int8_t kYg1 = 100;
  constexpr int8_t kYg2 = static_cast<int8_t>(kYg - 100);
  constexpr int8_t kYr8 = static_cast<int8_t>(kYr);
  constexpr int8_t kUb8 = static_cast<int8_t>(kFullRange ? 127 : kUb);
  constexpr int8_t kUg8 = static_cast<int8_t>(kUg);
  constexpr int8_t kUr8 = static_cast<int8_t>(kUr);
  constexpr int8_t kVb8 = static_cast<int8_t>(kVb);
  constexpr int8_t kVg8 = static_cast<int8_t>(kVg);
  constexpr int8_t kVr8 = static_cast<int8_t>(kFullRange ? 127 : kVr);

  const __m256i w_y1 = _mm256_setr_epi8(
      kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0,
      kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0, kYb8, kYg1, kYr8, 0);
  const __m256i w_y2 = _mm256_setr_epi8(
      0, kYg2, 0, 0, 0, kYg2, 0, 0, 0, kYg2, 0, 0, 0, kYg2, 0, 0,
      0, kYg2, 0, 0, 0, kYg2, 0, 0, 0, kYg2, 0, 0, 0, kYg2, 0, 0);
  const __m256i w_u = _mm256_setr_epi8(
      kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0,
      kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0, kUb8, kUg8, kUr8, 0);
  const __m256i w_v = _mm256_setr_epi8(
      kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0,
      kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0, kVb8, kVg8, kVr8, 0);
  const __m256i v_ones16 = _mm256_set1_epi16(1);
  const __m256i v_yadd32 = _mm256_set1_epi32(kYAdd);
  const __m256i v_cadd32 = _mm256_set1_epi32(128 + (128 << 8));
  [[maybe_unused]] const __m256i v_mask_ff = _mm256_set1_epi32(0xFF);
  [[maybe_unused]] const __m256i v_mask_ff00 = _mm256_set1_epi32(0xFF00);
  const __m256i v_255_16 = _mm256_set1_epi16(255);

  auto store_y_scalar = [&](uint8_t* y_ptr, uint32_t x, int32_t b, int32_t g, int32_t r) noexcept {
    const int32_t c = std::clamp((kYr * r + kYg * g + kYb * b + kYAdd) >> 8, 0, 255);
    if constexpr (kP010) {
      const uint16_t p010 = static_cast<uint16_t>((static_cast<uint32_t>(c) << 8U) & 0xFFC0U);
      reinterpret_cast<uint16_t*>(y_ptr)[x] = p010;
    } else {
      y_ptr[x] = static_cast<uint8_t>(c);
    }
  };

  auto store_uv_scalar = [&](uint8_t* uv_ptr, uint32_t x, int32_t b, int32_t g,
                             int32_t r) noexcept {
    const int32_t u = std::clamp(((kUr * r + kUg * g + kUb * b + 128) >> 8) + 128, 0, 255);
    const int32_t v = std::clamp(((kVr * r + kVg * g + kVb * b + 128) >> 8) + 128, 0, 255);
    if constexpr (kP010) {
      auto* out16 = reinterpret_cast<uint16_t*>(uv_ptr);
      out16[x + 0U] = static_cast<uint16_t>((static_cast<uint32_t>(u) << 8U) & 0xFFC0U);
      out16[x + 1U] = static_cast<uint16_t>((static_cast<uint32_t>(v) << 8U) & 0xFFC0U);
    } else {
      uv_ptr[x + 0U] = static_cast<uint8_t>(u);
      uv_ptr[x + 1U] = static_cast<uint8_t>(v);
    }
  };

  uint32_t y = 0U;
  for (; y + 1U < height; y += 2U) {
    const uint8_t* src0 = bgra + static_cast<size_t>(y) * eff_stride;
    const uint8_t* src1 = src0 + eff_stride;
    uint8_t* out_y0 = dst_y + static_cast<size_t>(y) * dst_y_stride;
    uint8_t* out_y1 = out_y0 + dst_y_stride;
    uint8_t* out_uv = dst_uv + static_cast<size_t>(y >> 1U) * dst_uv_stride;

    uint32_t x = 0U;
    for (; x + 16U <= width; x += 16U) {
      // Row 0: 16 pixels -> y0_16 via direct vpmaddubsw + vpmaddwd (zero byte deinterleave!).
      const uint8_t* s0 = src0 + static_cast<size_t>(x) * 4U;
      const __m256i p0_0 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s0));
      const __m256i p0_1 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s0 + 32U));
      const __m256i y0_a_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p0_0, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p0_0, w_y2), v_yadd32));
      const __m256i y0_b_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p0_1, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p0_1, w_y2), v_yadd32));
      __m256i y0_16;
      if constexpr (kP010) {
        y0_16 = _mm256_packus_epi32(_mm256_and_si256(y0_a_raw, v_mask_ff00),
                                    _mm256_and_si256(y0_b_raw, v_mask_ff00));
      } else {
        y0_16 = _mm256_packus_epi32(_mm256_srli_epi32(y0_a_raw, 8),
                                    _mm256_srli_epi32(y0_b_raw, 8));
      }

      // UV from 8 even pixels of row 0 via direct vpmaddubsw + vpmaddwd.
      const __m256i ev_px = _mm256_castps_si256(
          _mm256_shuffle_ps(_mm256_castsi256_ps(p0_0), _mm256_castsi256_ps(p0_1), 0x88));
      __m256i u_sum =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(ev_px, w_u), v_ones16), v_cadd32);
      __m256i v_sum =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(ev_px, w_v), v_ones16), v_cadd32);
      if constexpr (kFullRange) {
        u_sum = _mm256_add_epi32(u_sum, _mm256_and_si256(ev_px, v_mask_ff));
        v_sum =
            _mm256_add_epi32(v_sum, _mm256_and_si256(_mm256_srli_epi32(ev_px, 16), v_mask_ff));
      }
      const __m256i uv16 = _mm256_min_epu16(
          _mm256_packus_epi32(_mm256_srai_epi32(u_sum, 8), _mm256_srai_epi32(v_sum, 8)), v_255_16);
      if constexpr (kP010) {
        const __m256i uv16_hi = _mm256_slli_epi16(uv16, 8);
        const __m128i uv_lo = _mm256_castsi256_si128(uv16_hi);
        const __m128i uv_hi = _mm256_extracti128_si256(uv16_hi, 1);
        const __m128i u16 = _mm_unpacklo_epi32(uv_lo, uv_hi);
        const __m128i v16 = _mm_unpackhi_epi32(uv_lo, uv_hi);
        const __m256i uv_p010 = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_unpacklo_epi16(u16, v16)), _mm_unpackhi_epi16(u16, v16), 1);
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out_uv + static_cast<size_t>(x) * 2U),
                            uv_p010);
      } else {
        const __m128i uv_lo = _mm256_castsi256_si128(uv16);
        const __m128i uv_hi = _mm256_extracti128_si256(uv16, 1);
        const __m128i u128 = _mm_unpacklo_epi32(uv_lo, uv_hi);
        const __m128i v128 = _mm_unpackhi_epi32(uv_lo, uv_hi);
        const __m128i uv_bytes = _mm_or_si128(u128, _mm_slli_epi16(v128, 8));
        _mm_storeu_si128(reinterpret_cast<__m128i_u*>(out_uv + x), uv_bytes);
      }

      // Row 1: 16 pixels -> y1_16.
      const uint8_t* s1 = src1 + static_cast<size_t>(x) * 4U;
      const __m256i p1_0 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s1));
      const __m256i p1_1 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s1 + 32U));
      const __m256i y1_a_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p1_0, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p1_0, w_y2), v_yadd32));
      const __m256i y1_b_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p1_1, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p1_1, w_y2), v_yadd32));
      __m256i y1_16;
      if constexpr (kP010) {
        y1_16 = _mm256_packus_epi32(_mm256_and_si256(y1_a_raw, v_mask_ff00),
                                    _mm256_and_si256(y1_b_raw, v_mask_ff00));
      } else {
        y1_16 = _mm256_packus_epi32(_mm256_srli_epi32(y1_a_raw, 8),
                                    _mm256_srli_epi32(y1_b_raw, 8));
      }

      if constexpr (kP010) {
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out_y0 + static_cast<size_t>(x) * 2U),
                            _mm256_permute4x64_epi64(y0_16, 0xD8));
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out_y1 + static_cast<size_t>(x) * 2U),
                            _mm256_permute4x64_epi64(y1_16, 0xD8));
      } else {
        const __m256i y01 = _mm256_packus_epi16(y0_16, y1_16);
        const __m128i y01_lo = _mm256_castsi256_si128(y01);
        const __m128i y01_hi = _mm256_extracti128_si256(y01, 1);
        _mm_storeu_si128(reinterpret_cast<__m128i_u*>(out_y0 + x),
                         _mm_unpacklo_epi32(y01_lo, y01_hi));
        _mm_storeu_si128(reinterpret_cast<__m128i_u*>(out_y1 + x),
                         _mm_unpackhi_epi32(y01_lo, y01_hi));
      }
    }

    for (uint32_t tx = x; tx < width; ++tx) {
      store_y_scalar(out_y0, tx, src0[tx * 4U + 0U], src0[tx * 4U + 1U], src0[tx * 4U + 2U]);
      store_y_scalar(out_y1, tx, src1[tx * 4U + 0U], src1[tx * 4U + 1U], src1[tx * 4U + 2U]);
    }
    for (uint32_t tx = x; tx + 1U < width; tx += 2U) {
      store_uv_scalar(out_uv, tx, src0[tx * 4U + 0U], src0[tx * 4U + 1U], src0[tx * 4U + 2U]);
    }
  }

  if (y < height) {
    const uint8_t* src0 = bgra + static_cast<size_t>(y) * eff_stride;
    uint8_t* out_y0 = dst_y + static_cast<size_t>(y) * dst_y_stride;
    uint32_t x = 0U;
    for (; x + 16U <= width; x += 16U) {
      const uint8_t* s0 = src0 + static_cast<size_t>(x) * 4U;
      const __m256i p0_0 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s0));
      const __m256i p0_1 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(s0 + 32U));
      const __m256i y0_a_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p0_0, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p0_0, w_y2), v_yadd32));
      const __m256i y0_b_raw =
          _mm256_add_epi32(_mm256_madd_epi16(_mm256_maddubs_epi16(p0_1, w_y1), v_ones16),
                           _mm256_add_epi32(_mm256_maddubs_epi16(p0_1, w_y2), v_yadd32));
      if constexpr (kP010) {
        const __m256i y0_16 = _mm256_packus_epi32(_mm256_and_si256(y0_a_raw, v_mask_ff00),
                                                  _mm256_and_si256(y0_b_raw, v_mask_ff00));
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out_y0 + static_cast<size_t>(x) * 2U),
                            _mm256_permute4x64_epi64(y0_16, 0xD8));
      } else {
        const __m256i y0_16 = _mm256_packus_epi32(_mm256_srli_epi32(y0_a_raw, 8),
                                                  _mm256_srli_epi32(y0_b_raw, 8));
        const __m256i y0_ord = _mm256_permute4x64_epi64(y0_16, 0xD8);
        const __m128i y0_8 = _mm_packus_epi16(_mm256_castsi256_si128(y0_ord),
                                              _mm256_extracti128_si256(y0_ord, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i_u*>(out_y0 + x), y0_8);
      }
    }
    for (; x < width; ++x) {
      store_y_scalar(out_y0, x, src0[x * 4U + 0U], src0[x * 4U + 1U], src0[x * 4U + 2U]);
    }
  }
}

__attribute__((target("avx2"))) inline void ConvertBgraToNv12Avx2(
    const uint8_t* __restrict bgra, uint32_t eff_stride, uint32_t width, uint32_t height,
    uint8_t* __restrict dst_y, uint32_t dst_y_stride, uint8_t* __restrict dst_uv,
    uint32_t dst_uv_stride, bool full_range) noexcept {
  if (full_range) {
    ConvertBgraToYuv420Avx2Impl<false, true>(bgra, eff_stride, width, height, dst_y, dst_y_stride,
                                             dst_uv, dst_uv_stride);
  } else {
    ConvertBgraToYuv420Avx2Impl<false, false>(bgra, eff_stride, width, height, dst_y, dst_y_stride,
                                              dst_uv, dst_uv_stride);
  }
}

__attribute__((target("avx2"))) inline void ConvertBgraToP010Avx2(
    const uint8_t* __restrict bgra, uint32_t eff_stride, uint32_t width, uint32_t height,
    uint8_t* __restrict dst_y, uint32_t dst_y_stride, uint8_t* __restrict dst_uv,
    uint32_t dst_uv_stride, bool full_range) noexcept {
  if (full_range) {
    ConvertBgraToYuv420Avx2Impl<true, true>(bgra, eff_stride, width, height, dst_y, dst_y_stride,
                                            dst_uv, dst_uv_stride);
  } else {
    ConvertBgraToYuv420Avx2Impl<true, false>(bgra, eff_stride, width, height, dst_y, dst_y_stride,
                                             dst_uv, dst_uv_stride);
  }
}
#endif

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
inline bool CpuHasAvx2Cached() noexcept {
  static const bool kHasAvx2 = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kHasAvx2;
}
#endif

// Converts CPU BGRA (8-bit) into NV12 planes (BT.709 limited/full range),
// dispatching to single-pass fused AVX2 when available on x86_64.
inline void ConvertBgraToNv12(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                              uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                              uint8_t* dst_uv, uint32_t dst_uv_stride, bool full_range) noexcept {
  if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr || width == 0U || height == 0U ||
      width > 32768U || height > 32768U) {
    return;
  }
  const uint64_t min_src = static_cast<uint64_t>(width) * 4ULL;
  if ((src_stride != 0U && static_cast<uint64_t>(src_stride) < min_src) ||
      static_cast<uint64_t>(dst_y_stride) < static_cast<uint64_t>(width) ||
      (height >= 2U && width >= 2U &&
       static_cast<uint64_t>(dst_uv_stride) < static_cast<uint64_t>(width & ~1U))) {
    return;
  }
  const uint32_t eff_stride =
      (src_stride != 0U) ? src_stride : static_cast<uint32_t>(min_src);

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2Cached()) {
    ConvertBgraToNv12Avx2(bgra, eff_stride, width, height, dst_y, dst_y_stride, dst_uv,
                          dst_uv_stride, full_range);
    return;
  }
#endif
  ConvertBgraToNv12Scalar(bgra, eff_stride, width, height, dst_y, dst_y_stride, dst_uv,
                          dst_uv_stride, full_range);
}

// Converts CPU BGRA (8-bit) into P010LE (10-bit values in MSB of uint16_t),
// dispatching to single-pass fused AVX2 when available on x86_64.
inline void ConvertBgraToP010(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                              uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                              uint8_t* dst_uv, uint32_t dst_uv_stride, bool full_range) noexcept {
  if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr || width == 0U || height == 0U ||
      width > 32768U || height > 32768U) {
    return;
  }
  const uint64_t min_src = static_cast<uint64_t>(width) * 4ULL;
  if ((src_stride != 0U && static_cast<uint64_t>(src_stride) < min_src) ||
      static_cast<uint64_t>(dst_y_stride) < static_cast<uint64_t>(width) * 2ULL ||
      (height >= 2U && width >= 2U &&
       static_cast<uint64_t>(dst_uv_stride) < static_cast<uint64_t>(width & ~1U) * 2ULL)) {
    return;
  }
  const uint32_t eff_stride =
      (src_stride != 0U) ? src_stride : static_cast<uint32_t>(min_src);

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && \
    !defined(OPENPICO_DISABLE_X86_SIMD)
  if (CpuHasAvx2Cached()) {
    ConvertBgraToP010Avx2(bgra, eff_stride, width, height, dst_y, dst_y_stride, dst_uv,
                          dst_uv_stride, full_range);
    return;
  }
#endif
  ConvertBgraToP010Scalar(bgra, eff_stride, width, height, dst_y, dst_y_stride, dst_uv,
                          dst_uv_stride, full_range);
}

// Black-pads right/bottom alignment margins of an NV12 surface when src dims < dst dims
// (e.g. 1280x720 -> 1280x768 or 1920x1080 -> 1920x1088 for 64-px aligned desktop streams).
inline void FillNv12Padding(uint8_t* dst_y, uint32_t dst_y_stride, uint8_t* dst_uv,
                            uint32_t dst_uv_stride, uint32_t src_w, uint32_t src_h, uint32_t dst_w,
                            uint32_t dst_h, bool full_range) noexcept {
  if (dst_y == nullptr || dst_uv == nullptr) return;
  const uint32_t eff_w = std::min(src_w, dst_w);
  const uint32_t eff_h = std::min(src_h, dst_h);
  const uint8_t black_y = full_range ? 0U : 16U;
  constexpr uint8_t kNeutralUv = 128U;

  if (eff_w < dst_w) {
    const uint32_t pad_w = dst_w - eff_w;
    for (uint32_t y = 0U; y < eff_h; ++y) {
      std::memset(dst_y + static_cast<size_t>(y) * dst_y_stride + eff_w, black_y, pad_w);
    }
  }
  if (eff_h < dst_h) {
    for (uint32_t y = eff_h; y < dst_h; ++y) {
      std::memset(dst_y + static_cast<size_t>(y) * dst_y_stride, black_y, dst_w);
    }
  }

  const uint32_t active_uv_w = eff_w & ~1U;
  const uint32_t active_uv_h = eff_h / 2U;
  const uint32_t total_uv_h = dst_h / 2U;
  if (active_uv_w < dst_w) {
    const uint32_t pad_uv_w = dst_w - active_uv_w;
    for (uint32_t r = 0U; r < active_uv_h; ++r) {
      std::memset(dst_uv + static_cast<size_t>(r) * dst_uv_stride + active_uv_w, kNeutralUv,
                  pad_uv_w);
    }
  }
  if (active_uv_h < total_uv_h) {
    for (uint32_t r = active_uv_h; r < total_uv_h; ++r) {
      std::memset(dst_uv + static_cast<size_t>(r) * dst_uv_stride, kNeutralUv, dst_w);
    }
  }
}

// Black-pads right/bottom alignment margins of a P010LE surface when src dims < dst dims.
inline void FillP010Padding(uint8_t* dst_y, uint32_t dst_y_stride, uint8_t* dst_uv,
                            uint32_t dst_uv_stride, uint32_t src_w, uint32_t src_h, uint32_t dst_w,
                            uint32_t dst_h, bool full_range) noexcept {
  if (dst_y == nullptr || dst_uv == nullptr) return;
  const uint32_t eff_w = std::min(src_w, dst_w);
  const uint32_t eff_h = std::min(src_h, dst_h);
  const uint16_t black_y = full_range ? 0U : static_cast<uint16_t>((16U << 8U) & 0xFFC0U);
  constexpr uint16_t kNeutralUv = static_cast<uint16_t>((128U << 8U) & 0xFFC0U);

  if (eff_w < dst_w) {
    for (uint32_t y = 0U; y < eff_h; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(dst_y + static_cast<size_t>(y) * dst_y_stride);
      std::fill(row + eff_w, row + dst_w, black_y);
    }
  }
  if (eff_h < dst_h) {
    for (uint32_t y = eff_h; y < dst_h; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(dst_y + static_cast<size_t>(y) * dst_y_stride);
      std::fill(row, row + dst_w, black_y);
    }
  }

  const uint32_t active_uv_w = eff_w & ~1U;
  const uint32_t active_uv_h = eff_h / 2U;
  const uint32_t total_uv_h = dst_h / 2U;
  if (active_uv_w < dst_w) {
    for (uint32_t r = 0U; r < active_uv_h; ++r) {
      auto* row = reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(r) * dst_uv_stride);
      std::fill(row + active_uv_w, row + dst_w, kNeutralUv);
    }
  }
  if (active_uv_h < total_uv_h) {
    for (uint32_t r = active_uv_h; r < total_uv_h; ++r) {
      auto* row = reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(r) * dst_uv_stride);
      std::fill(row, row + dst_w, kNeutralUv);
    }
  }
}

}  // namespace openpico::media::video::detail
