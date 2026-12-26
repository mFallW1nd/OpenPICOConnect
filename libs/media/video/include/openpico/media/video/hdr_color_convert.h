#pragma once

#include <cstdint>

#include "openpico/media/video/video_encoder.h"

namespace openpico::media::video {

// Exact ITU-T H.273 / ISO/IEC 23091-4 Video Usability Information (VUI) colorimetry fields.
struct ColorVuiParams {
  uint8_t color_primaries = 1;           // 1 = BT.709, 9 = BT.2020
  uint8_t transfer_characteristics = 1;  // 1 = BT.709, 16 = SMPTE ST 2084 (PQ)
  uint8_t matrix_coefficients = 1;       // 1 = BT.709, 9 = BT.2020 NCL
  bool video_full_range_flag = true;     // true = full range (pc), false = limited/studio (tv)
};

// Derives exact ITU-T H.273 VUI parameters for SDR BT.709 or HDR10 BT.2020 PQ.
// - kSdrBt709:      {1, 1, 1, full_range}
// - kHdr10PqBt2020: {9, 16, 9, full_range}
[[nodiscard]] ColorVuiParams ComputeColorVuiParams(VideoColorSpace color_space,
                                                   bool full_range) noexcept;

// Decodes a single IEEE-754 binary16 (half-precision float) to IEEE-754 binary32 float.
[[nodiscard]] float HalfToFloat(uint16_t h) noexcept;

// Exact SMPTE ST 2084 PQ inverse EOTF (OETF): maps normalized linear luminance L in [0, 1]
// (where 1.0 = 10,000 cd/m^2) to non-linear PQ signal E' in [0, 1].
[[nodiscard]] float LinearToPqSt2084(float linear_norm) noexcept;

// Converts packed 10-bit ABGR2101010 (A[31:30] B[29:20] G[19:10] R[9:0], DRM_FORMAT_ABGR2101010)
// into 10-bit P010LE (10-bit samples in MSBs [15:6] of uint16_t) using BT.2020 NCL or BT.709.
// Uses runtime-dispatched AVX2 fast path on x86_64 with bit-exact scalar fallback.
void ConvertAbgr2101010ToP010(const uint8_t* src, uint32_t width, uint32_t height,
                              uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                              uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                              bool bt2020 = true) noexcept;

void ConvertAbgr2101010ToP010Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                    uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                    uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                    bool bt2020 = true) noexcept;

// Converts packed 10-bit ARGB2101010 (A[31:30] R[29:20] G[19:10] B[9:0], DRM_FORMAT_ARGB2101010)
// into 10-bit P010LE using BT.2020 NCL or BT.709 (runtime AVX2 + bit-exact scalar fallback).
void ConvertArgb2101010ToP010(const uint8_t* src, uint32_t width, uint32_t height,
                              uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                              uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                              bool bt2020 = true) noexcept;

void ConvertArgb2101010ToP010Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                    uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                    uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                    bool bt2020 = true) noexcept;

// Converts IEEE-754 half-float RGBA16F (linear scRGB/BT.709 or linear BT.2020) through
// optional ITU-R BT.2087 primary conversion + SMPTE ST 2084 PQ OETF into 10-bit BT.2020 P010LE.
// reference_white_nits defines the luminance corresponding to linear 1.0 (default 80.0 cd/m^2
// per scRGB / Wayland HDR). Uses runtime AVX2+F16C fast path with bit-exact scalar fallback.
void ConvertRgba16FToP010Hdr10Pq(const uint8_t* src, uint32_t width, uint32_t height,
                                 uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                 uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                 bool src_is_bt2020 = false,
                                 float reference_white_nits = 80.0F) noexcept;

void ConvertRgba16FToP010Hdr10PqScalar(const uint8_t* src, uint32_t width, uint32_t height,
                                       uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                       uint8_t* uv_dst, uint32_t uv_stride, bool full_range,
                                       bool src_is_bt2020 = false,
                                       float reference_white_nits = 80.0F) noexcept;

// Converts 8-bit BGRA into 10-bit BT.2020 NCL P010LE (runtime AVX2 + bit-exact scalar fallback).
void ConvertBgraToP010Bt2020(const uint8_t* src, uint32_t width, uint32_t height,
                             uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                             uint8_t* uv_dst, uint32_t uv_stride, bool full_range) noexcept;

void ConvertBgraToP010Bt2020Scalar(const uint8_t* src, uint32_t width, uint32_t height,
                                   uint32_t src_stride, uint8_t* y_dst, uint32_t y_stride,
                                   uint8_t* uv_dst, uint32_t uv_stride, bool full_range) noexcept;

}  // namespace openpico::media::video
