// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "openpico/common/result.h"

namespace openpico::vr {

// PICO Space Pro DisplayPort 1.4 + DSC native side-by-side stereo output geometry.
inline constexpr uint32_t kDpVrOutputWidth = 5176U;
inline constexpr uint32_t kDpVrOutputHeight = 2804U;
inline constexpr uint32_t kDpVrPerEyeOutputWidth = 2588U;
inline constexpr uint32_t kDpVrPerEyeOutputHeight = 2804U;
inline constexpr uint32_t kDpVrOutputRefreshHz = 90U;

// 457-bit in-frame per-eye metadata layout:
//   8b preamble (0xAA) + 32b frame_index + 128b fov[4] + 128b orientation[4] +
//   96b position[3] + 64b gaze[2] + 1b odd_parity = 457 bits.
inline constexpr uint8_t kDpVrMetadataSyncPreamble = 0xAAU;
inline constexpr size_t kDpVrMetadataBitCount = 457U;
inline constexpr uint32_t kDpVrSentinelTopRow = 0U;
inline constexpr uint32_t kDpVrSentinelBottomRow = kDpVrOutputHeight - 1U;
inline constexpr uint32_t kDpVrDefaultBitCellPixels = 4U;

enum class DpVrClarityTier : uint8_t {
  kMode1Linear = 1,  // 2800x2588 per eye, linear 1:1
  kMode2Aadt = 2,    // 4200x3882 per eye, fixed-foveated AADT
  kMode3EtAadt = 3,  // 5600x5176 per eye, eye-tracked ET-AADT
};

enum class DpVrWarpMode : uint8_t {
  kLinear = 0,
  kFixedAadt = 1,
  kEyeTrackedAadt = 2,
};

struct DpVrTierSpec {
  DpVrClarityTier tier = DpVrClarityTier::kMode1Linear;
  uint32_t render_eye_width = 2800U;
  uint32_t render_eye_height = 2588U;
  uint32_t output_width = kDpVrOutputWidth;
  uint32_t output_height = kDpVrOutputHeight;
  uint32_t refresh_hz = kDpVrOutputRefreshHz;
  DpVrWarpMode warp_mode = DpVrWarpMode::kLinear;
  float default_aadt_strength = 0.0F;
  bool eye_tracked = false;
};

[[nodiscard]] DpVrTierSpec GetDpVrTierSpec(DpVrClarityTier tier) noexcept;

struct UvPoint {
  float u = 0.0F;
  float v = 0.0F;

  friend constexpr bool operator==(const UvPoint&, const UvPoint&) noexcept = default;
};

// Piecewise-rational C1-continuous foveation warp parameters for AADT / ET-AADT.
struct AadtWarpParams {
  float strength_x = 0.0F;  // >= 0.0 (0.0 -> exact linear 1:1 identity)
  float strength_y = 0.0F;  // >= 0.0
  float gaze_u = 0.5F;      // Clamped fovea center in [min_center, max_center]
  float gaze_v = 0.5F;      // Clamped fovea center in [min_center, max_center]
  float min_center = 0.20F;
  float max_center = 0.80F;
};

// Builds sanitized AADT/ET-AADT parameters for a tier and optional normalized gaze [-1, 1] x [-1, 1].
[[nodiscard]] AadtWarpParams MakeAadtWarpParams(DpVrClarityTier tier, float gaze_ndc_x = 0.0F,
                                                float gaze_ndc_y = 0.0F) noexcept;

// 1D & 2D piecewise-rational AADT/ET-AADT forward (render UV -> packed UV) and exact analytic
// inverse (packed UV -> render UV) mappings on [0, 1].
[[nodiscard]] float AadtForward1D(float u, float center, float strength) noexcept;
[[nodiscard]] float AadtInverse1D(float v, float center, float strength) noexcept;
[[nodiscard]] UvPoint AadtForwardUv(UvPoint render_uv, const AadtWarpParams& params) noexcept;
[[nodiscard]] UvPoint AadtInverseUv(UvPoint packed_uv, const AadtWarpParams& params) noexcept;

// Exact IEC 61966-2-1 Linear <-> sRGB OETF conversion.
[[nodiscard]] float LinearToSrgb(float linear) noexcept;
[[nodiscard]] float SrgbToLinear(float srgb) noexcept;
[[nodiscard]] uint8_t LinearToSrgbU8(float linear) noexcept;
[[nodiscard]] float SrgbU8ToLinear(uint8_t srgb) noexcept;

// 4-way eye rotation transforms for mapping landscape render targets into portrait/rotated panels.
enum class EyeRotation : uint8_t {
  kDeg0 = 0,
  kDeg90Cw = 1,
  kDeg180 = 2,
  kDeg270Cw = 3,
};

[[nodiscard]] UvPoint RotateUv(UvPoint uv, EyeRotation rotation) noexcept;
[[nodiscard]] UvPoint InverseRotateUv(UvPoint uv, EyeRotation rotation) noexcept;

// -----------------------------------------------------------------------------
// 457-Bit Per-Eye In-Frame Metadata Bitstream Codec (DSC-Resilient Sentinel Rows)
// -----------------------------------------------------------------------------

struct DpVrEyeMetadata {
  uint32_t frame_index = 0U;
  std::array<float, 4> fov{0.0F, 0.0F, 0.0F, 0.0F};                 // left, right, up, down
  std::array<float, 4> orientation{0.0F, 0.0F, 0.0F, 1.0F};         // x, y, z, w
  std::array<float, 3> position{0.0F, 0.0F, 0.0F};                  // x, y, z
  std::array<float, 2> gaze{0.0F, 0.0F};                            // normalized [-1, 1] x [-1, 1]

  friend bool operator==(const DpVrEyeMetadata&, const DpVrEyeMetadata&) = default;
};

// Encodes metadata into exactly 457 binary bits (0 or 1): 0xAA preamble + payload + odd parity.
[[nodiscard]] std::array<uint8_t, kDpVrMetadataBitCount> EncodeDpVrMetadataBits(
    const DpVrEyeMetadata& meta) noexcept;

// Decodes 457 binary bits, validating 0xAA preamble and odd parity.
[[nodiscard]] common::StatusOr<DpVrEyeMetadata> DecodeDpVrMetadataBits(
    std::span<const uint8_t> bits);

// Encodes 457-bit metadata into top (row 0) and bottom (row height-1) BGRA sentinel scanlines
// for left (right_eye == false) or right (right_eye == true) half of a side-by-side stereo frame.
[[nodiscard]] common::Result WriteMetadataToSentinelRowsBgra(
    std::span<uint8_t> frame_bgra, uint32_t frame_width, uint32_t frame_height,
    uint32_t stride_bytes, bool right_eye, const DpVrEyeMetadata& meta,
    uint32_t cell_width = kDpVrDefaultBitCellPixels);

// Decodes 457-bit metadata from sentinel BGRA scanlines (tries top row first, then bottom row).
[[nodiscard]] common::StatusOr<DpVrEyeMetadata> ReadMetadataFromSentinelRowsBgra(
    std::span<const uint8_t> frame_bgra, uint32_t frame_width, uint32_t frame_height,
    uint32_t stride_bytes, bool right_eye, uint32_t cell_width = kDpVrDefaultBitCellPixels);

}  // namespace openpico::vr
