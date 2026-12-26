#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

#include "openpico/common/enums.h"
#include "openpico/media/video/bitstream_parser.h"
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
inline std::vector<std::byte> BuildH264SpsPps(uint32_t width, uint32_t height, uint32_t fps,
                                              bool full_range) {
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
  sps.WriteBit(full_range ? 1U : 0U);
  sps.WriteBit(1U);        // colour_description_present_flag
  sps.WriteBits(1U, 8U);   // colour_primaries = BT.709
  sps.WriteBits(13U, 8U);  // transfer_characteristics = sRGB (IEC 61966-2-1)
  sps.WriteBits(1U, 8U);   // matrix_coefficients = BT.709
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

// Builds a standards-compliant HEVC Main (8-bit) or Main10 (10-bit) Annex-B VPS+SPS+PPS.
inline std::vector<std::byte> BuildHevcVpsSpsPps(uint32_t width, uint32_t height, bool ten_bit,
                                                 bool full_range) {
  const uint32_t aligned_w = std::max(16U, ((width + 7U) / 8U) * 8U);
  const uint32_t aligned_h = std::max(16U, ((height + 7U) / 8U) * 8U);
  const uint32_t profile_idc = ten_bit ? 2U : 1U;  // 1=Main, 2=Main10
  const uint32_t bd_minus8 = ten_bit ? 2U : 0U;

  auto write_ptl = [&](BitWriter& bw) {
    bw.WriteBits(0U, 2U);           // general_profile_space
    bw.WriteBit(0U);                // general_tier_flag
    bw.WriteBits(profile_idc, 5U);  // general_profile_idc
    bw.WriteBits(1U << (31U - profile_idc), 32U);
    bw.WriteBits(0x80000000U, 32U);  // progressive_source_flag=1
    bw.WriteBits(0U, 16U);
    bw.WriteBits(120U, 8U);  // general_level_idc = 4.0
  };

  BitWriter vps;
  vps.WriteBits(0U, 4U);  // vps_video_parameter_set_id
  vps.WriteBit(1U);       // vps_base_layer_internal_flag
  vps.WriteBit(1U);       // vps_base_layer_available_flag
  vps.WriteBits(0U, 6U);  // vps_max_layers_minus1
  vps.WriteBits(0U, 3U);  // vps_max_sub_layers_minus1
  vps.WriteBit(1U);       // vps_temporal_id_nesting_flag
  vps.WriteBits(0xFFFFU, 16U);
  write_ptl(vps);
  vps.WriteBit(0U);  // vps_sub_layer_ordering_info_present_flag
  vps.WriteUe(1U);   // vps_max_dec_pic_buffering_minus1[0]
  vps.WriteUe(0U);   // vps_max_num_reorder_pics[0] = 0 (zero B-frames!)
  vps.WriteUe(0U);   // vps_max_latency_increase_plus1[0]
  vps.WriteBits(0U, 6U);
  vps.WriteUe(0U);
  vps.WriteBit(0U);  // vps_timing_info_present_flag
  vps.WriteBit(0U);  // vps_extension_flag
  vps.WriteRbspTrailingBits();

  BitWriter sps;
  sps.WriteBits(0U, 4U);  // sps_video_parameter_set_id
  sps.WriteBits(0U, 3U);  // sps_max_sub_layers_minus1
  sps.WriteBit(1U);       // sps_temporal_id_nesting_flag
  write_ptl(sps);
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
  sps.WriteUe(2U);         // max_transform_hierarchy_depth_inter
  sps.WriteUe(2U);         // max_transform_hierarchy_depth_intra
  sps.WriteBit(0U);        // scaling_list_enabled_flag
  sps.WriteBit(0U);        // amp_enabled_flag
  sps.WriteBit(1U);        // sample_adaptive_offset_enabled_flag
  sps.WriteBit(0U);        // pcm_enabled_flag
  sps.WriteUe(0U);         // num_short_term_ref_pic_sets
  sps.WriteBit(0U);        // long_term_ref_pics_present_flag
  sps.WriteBit(0U);        // sps_temporal_mvp_enabled_flag
  sps.WriteBit(1U);        // strong_intra_smoothing_enabled_flag
  sps.WriteBit(1U);        // vui_parameters_present_flag
  sps.WriteBit(0U);        // aspect_ratio_info_present_flag
  sps.WriteBit(0U);        // overscan_info_present_flag
  sps.WriteBit(1U);        // video_signal_type_present_flag
  sps.WriteBits(5U, 3U);   // video_format = unspecified
  sps.WriteBit(full_range ? 1U : 0U);
  sps.WriteBit(1U);        // colour_description_present_flag
  sps.WriteBits(1U, 8U);   // colour_primaries = BT.709
  sps.WriteBits(13U, 8U);  // transfer_characteristics = sRGB
  sps.WriteBits(1U, 8U);   // matrix_coeffs = BT.709
  sps.WriteBit(0U);        // chroma_loc_info_present_flag
  sps.WriteBit(0U);        // neutral_chroma_indication_flag
  sps.WriteBit(0U);        // field_seq_flag
  sps.WriteBit(0U);        // frame_field_info_present_flag
  sps.WriteBit(0U);        // default_display_window_flag
  sps.WriteBit(0U);        // vui_timing_info_present_flag
  sps.WriteBit(0U);        // vui_hrd_parameters_present_flag
  sps.WriteBit(0U);        // bitstream_restriction_flag
  sps.WriteBit(0U);        // sps_extension_present_flag
  sps.WriteRbspTrailingBits();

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
  pps.WriteBit(0U);  // transform_skip_enabled_flag
  pps.WriteBit(0U);  // cu_qp_delta_enabled_flag
  pps.WriteSe(0);    // pps_cb_qp_offset
  pps.WriteSe(0);    // pps_cr_qp_offset
  pps.WriteBit(0U);  // pps_slice_chroma_qp_offsets_present_flag
  pps.WriteBit(0U);  // weighted_pred_flag
  pps.WriteBit(0U);  // weighted_bipred_flag
  pps.WriteBit(0U);  // transquant_bypass_enabled_flag
  pps.WriteBit(0U);  // tiles_enabled_flag
  pps.WriteBit(0U);  // entropy_coding_sync_enabled_flag
  pps.WriteBit(1U);  // pps_loop_filter_across_slices_enabled_flag
  pps.WriteBit(0U);  // deblocking_filter_control_present_flag
  pps.WriteBit(0U);  // pps_scaling_list_data_present_flag
  pps.WriteBit(0U);  // lists_modification_present_flag
  pps.WriteUe(0U);   // log2_parallel_merge_level_minus2
  pps.WriteBit(0U);  // slice_segment_header_extension_present_flag
  pps.WriteBit(0U);  // pps_extension_present_flag
  pps.WriteRbspTrailingBits();

  std::vector<std::byte> out;
  const std::array<uint8_t, 2> vps_hdr{static_cast<uint8_t>(32U << 1U), 0x01U};
  const std::array<uint8_t, 2> sps_hdr{static_cast<uint8_t>(33U << 1U), 0x01U};
  const std::array<uint8_t, 2> pps_hdr{static_cast<uint8_t>(34U << 1U), 0x01U};
  AppendAnnexBNal(out, vps_hdr, vps.Bytes());
  AppendAnnexBNal(out, sps_hdr, sps.Bytes());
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
inline std::vector<uint8_t> BuildAv1SequenceHeaderPayload(uint32_t width, uint32_t height,
                                                          bool ten_bit, bool full_range) {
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
  bw.WriteBit(ten_bit ? 1U : 0U);  // high_bitdepth
  bw.WriteBit(0U);                 // mono_chrome = 0
  bw.WriteBit(1U);                 // color_description_present_flag = 1
  bw.WriteBits(1U, 8U);            // color_primaries = BT.709
  bw.WriteBits(13U, 8U);           // transfer_characteristics = sRGB
  bw.WriteBits(1U, 8U);            // matrix_coefficients = BT.709
  bw.WriteBit(full_range ? 1U : 0U);
  bw.WriteBits(0U, 2U);  // chroma_sample_position = UNKNOWN
  bw.WriteBit(0U);       // separate_uv_delta_q
  bw.WriteBit(0U);       // film_grain_params_present
  bw.WriteBit(1U);       // trailing_one_bit
  bw.ByteAlignZero();
  return bw.Bytes();
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2"))) inline void ConvertBgraToNv12Avx2(
    const uint8_t* __restrict bgra, uint32_t eff_stride, uint32_t width, uint32_t height,
    uint8_t* __restrict dst_y, uint32_t dst_y_stride, uint8_t* __restrict dst_uv,
    uint32_t dst_uv_stride, bool full_range) noexcept {
  const int16_t yr = full_range ? 54 : 47;
  const int16_t yg = full_range ? 183 : 157;
  const int16_t yb = full_range ? 18 : 16;
  const int32_t y_add = full_range ? 128 : (128 + (16 << 8));
  const int16_t ur = full_range ? -29 : -26;
  const int16_t ug = full_range ? -99 : -87;
  const int16_t ub = full_range ? 128 : 112;
  const int16_t vr = full_range ? 128 : 112;
  const int16_t vg = full_range ? -116 : -102;
  const int16_t vb = full_range ? -12 : -10;

  const __m256i wy =
      _mm256_setr_epi16(yb, yg, yr, 0, yb, yg, yr, 0, yb, yg, yr, 0, yb, yg, yr, 0);
  const __m256i wu =
      _mm256_setr_epi16(ub, ug, ur, 0, ub, ug, ur, 0, ub, ug, ur, 0, ub, ug, ur, 0);
  const __m256i wv =
      _mm256_setr_epi16(vb, vg, vr, 0, vb, vg, vr, 0, vb, vg, vr, 0, vb, vg, vr, 0);
  const __m256i v_yadd = _mm256_set1_epi32(y_add);
  const __m256i v_cadd = _mm256_set1_epi32(128 + (128 << 8));

  for (uint32_t y = 0U; y < height; ++y) {
    const uint8_t* src = bgra + static_cast<size_t>(y) * eff_stride;
    uint8_t* dst = dst_y + static_cast<size_t>(y) * dst_y_stride;
    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4U));
      const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4U + 16U));
      const __m256i a = _mm256_cvtepu8_epi16(p0);
      const __m256i b = _mm256_cvtepu8_epi16(p1);
      __m256i s = _mm256_hadd_epi32(_mm256_madd_epi16(a, wy), _mm256_madd_epi16(b, wy));
      s = _mm256_srai_epi32(_mm256_add_epi32(s, v_yadd), 8);
      const __m128i lo = _mm256_castsi256_si128(s);
      const __m128i hi = _mm256_extracti128_si256(s, 1);
      const __m128i p16 = _mm_packus_epi32(_mm_unpacklo_epi64(lo, hi), _mm_unpackhi_epi64(lo, hi));
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + x), _mm_packus_epi16(p16, p16));
    }
    for (; x < width; ++x) {
      const int32_t b = src[x * 4U + 0U];
      const int32_t g = src[x * 4U + 1U];
      const int32_t r = src[x * 4U + 2U];
      dst[x] = static_cast<uint8_t>(std::clamp((yr * r + yg * g + yb * b + y_add) >> 8, 0, 255));
    }
  }

  for (uint32_t y = 0U; y + 1U < height; y += 2U) {
    const uint8_t* src = bgra + static_cast<size_t>(y) * eff_stride;
    uint8_t* dst = dst_uv + static_cast<size_t>(y >> 1U) * dst_uv_stride;
    uint32_t x = 0U;
    for (; x + 8U <= width; x += 8U) {
      const __m128i raw0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4U));
      const __m128i raw1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x * 4U + 16U));
      const __m128i even4 = _mm_castps_si128(
          _mm_shuffle_ps(_mm_castsi128_ps(raw0), _mm_castsi128_ps(raw1), 0x88));
      const __m256i p = _mm256_cvtepu8_epi16(even4);
      __m256i uv = _mm256_hadd_epi32(_mm256_madd_epi16(p, wu), _mm256_madd_epi16(p, wv));
      uv = _mm256_srai_epi32(_mm256_add_epi32(uv, v_cadd), 8);
      const __m128i lo = _mm256_castsi256_si128(uv);
      const __m128i hi = _mm256_extracti128_si256(uv, 1);
      const __m128i ilo = _mm_unpacklo_epi32(lo, _mm_srli_si128(lo, 8));
      const __m128i ihi = _mm_unpacklo_epi32(hi, _mm_srli_si128(hi, 8));
      const __m128i p16 = _mm_packus_epi32(ilo, ihi);
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + x), _mm_packus_epi16(p16, p16));
    }
    for (; x + 1U < width; x += 2U) {
      const int32_t b = src[x * 4U + 0U];
      const int32_t g = src[x * 4U + 1U];
      const int32_t r = src[x * 4U + 2U];
      dst[x + 0U] =
          static_cast<uint8_t>(std::clamp(((ur * r + ug * g + ub * b + 128) >> 8) + 128, 0, 255));
      dst[x + 1U] =
          static_cast<uint8_t>(std::clamp(((vr * r + vg * g + vb * b + 128) >> 8) + 128, 0, 255));
    }
  }
}
#endif

// Converts CPU BGRA (8-bit) into NV12 planes (BT.709 limited/full range),
// dispatching to AVX2 when available on x86_64.
inline void ConvertBgraToNv12(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                              uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                              uint8_t* dst_uv, uint32_t dst_uv_stride, bool full_range) noexcept {
  if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr) return;
  const uint32_t eff_stride = (src_stride >= width * 4U) ? src_stride : width * 4U;

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (__builtin_cpu_supports("avx2")) {
    ConvertBgraToNv12Avx2(bgra, eff_stride, width, height, dst_y, dst_y_stride, dst_uv,
                          dst_uv_stride, full_range);
    return;
  }
#endif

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

// Converts CPU BGRA (8-bit) into P010LE (10-bit values in MSB of uint16_t).
inline void ConvertBgraToP010(const uint8_t* bgra, uint32_t src_stride, uint32_t width,
                              uint32_t height, uint8_t* dst_y, uint32_t dst_y_stride,
                              uint8_t* dst_uv, uint32_t dst_uv_stride, bool full_range) noexcept {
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
        reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(y / 2U) * dst_uv_stride);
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
