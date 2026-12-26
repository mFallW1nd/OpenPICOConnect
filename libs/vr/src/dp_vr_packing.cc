// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/dp_vr_packing.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "openpico/common/error_codes.h"

namespace openpico::vr {

namespace {

void WriteBitsMsb(std::array<uint8_t, kDpVrMetadataBitCount>& out, size_t& cursor, uint32_t value,
                  size_t bit_count) noexcept {
  for (size_t i = 0U; i < bit_count; ++i) {
    const size_t shift = bit_count - 1U - i;
    out[cursor++] = static_cast<uint8_t>((value >> shift) & 1U);
  }
}

uint32_t ReadBitsMsb(std::span<const uint8_t> bits, size_t& cursor, size_t bit_count) noexcept {
  uint32_t val = 0U;
  for (size_t i = 0U; i < bit_count; ++i) {
    val = (val << 1U) | static_cast<uint32_t>(bits[cursor++] & 1U);
  }
  return val;
}

float ReadFloatBits(std::span<const uint8_t> bits, size_t& cursor) noexcept {
  return std::bit_cast<float>(ReadBitsMsb(bits, cursor, 32U));
}

void WriteFloatBits(std::array<uint8_t, kDpVrMetadataBitCount>& out, size_t& cursor,
                    float v) noexcept {
  const float safe = std::isfinite(v) ? v : 0.0F;
  WriteBitsMsb(out, cursor, std::bit_cast<uint32_t>(safe), 32U);
}

common::Result ValidateSentinelGeometry(size_t buf_bytes, uint32_t frame_width,
                                        uint32_t frame_height, uint32_t stride_bytes,
                                        uint32_t cell_width) noexcept {
  if (frame_width < 2U || (frame_width % 2U) != 0U || frame_height < 2U || cell_width == 0U) {
    return common::Result(common::kDomainEngine, 0x03EEU, "Invalid DP-VR stereo frame dimensions");
  }
  const uint32_t eye_width = frame_width / 2U;
  if (static_cast<uint64_t>(kDpVrMetadataBitCount) * static_cast<uint64_t>(cell_width) >
      static_cast<uint64_t>(eye_width)) {
    return common::Result(common::kDomainEngine, 0x03EEU,
                          "Eye width too narrow for 457-bit metadata cells");
  }
  const uint64_t min_stride = static_cast<uint64_t>(frame_width) * 4ULL;
  if (static_cast<uint64_t>(stride_bytes) < min_stride) {
    return common::Result(common::kDomainEngine, 0x03EEU, "Frame stride smaller than BGRA row");
  }
  const uint64_t required_bytes =
      static_cast<uint64_t>(stride_bytes) * static_cast<uint64_t>(frame_height);
  if (static_cast<uint64_t>(buf_bytes) < required_bytes) {
    return common::Result(common::kDomainEngine, 0x03EEU,
                          "Frame buffer smaller than stride*height");
  }
  return common::Result::Ok();
}

void WriteRowBits(std::span<uint8_t> frame_bgra, uint32_t row, uint32_t eye_x_offset,
                  uint32_t stride_bytes, uint32_t cell_width,
                  const std::array<uint8_t, kDpVrMetadataBitCount>& bits) noexcept {
  const size_t row_base = static_cast<size_t>(row) * static_cast<size_t>(stride_bytes);
  for (size_t bit_idx = 0U; bit_idx < kDpVrMetadataBitCount; ++bit_idx) {
    const uint8_t level = (bits[bit_idx] != 0U) ? 0xFFU : 0x00U;
    const uint32_t start_x = eye_x_offset + static_cast<uint32_t>(bit_idx) * cell_width;
    for (uint32_t dx = 0U; dx < cell_width; ++dx) {
      const size_t px = row_base + static_cast<size_t>(start_x + dx) * 4U;
      frame_bgra[px + 0U] = level;  // B
      frame_bgra[px + 1U] = level;  // G
      frame_bgra[px + 2U] = level;  // R
      frame_bgra[px + 3U] = 0xFFU;  // A
    }
  }
}

std::array<uint8_t, kDpVrMetadataBitCount> ReadRowBits(std::span<const uint8_t> frame_bgra,
                                                       uint32_t row, uint32_t eye_x_offset,
                                                       uint32_t stride_bytes,
                                                       uint32_t cell_width) noexcept {
  std::array<uint8_t, kDpVrMetadataBitCount> bits{};
  const size_t row_base = static_cast<size_t>(row) * static_cast<size_t>(stride_bytes);
  const uint64_t threshold = static_cast<uint64_t>(cell_width) * 3ULL * 128ULL;
  for (size_t bit_idx = 0U; bit_idx < kDpVrMetadataBitCount; ++bit_idx) {
    uint64_t sum = 0ULL;
    const uint32_t start_x = eye_x_offset + static_cast<uint32_t>(bit_idx) * cell_width;
    for (uint32_t dx = 0U; dx < cell_width; ++dx) {
      const size_t px = row_base + static_cast<size_t>(start_x + dx) * 4U;
      sum += static_cast<uint64_t>(frame_bgra[px + 0U]) +
             static_cast<uint64_t>(frame_bgra[px + 1U]) +
             static_cast<uint64_t>(frame_bgra[px + 2U]);
    }
    bits[bit_idx] = (sum >= threshold) ? 1U : 0U;
  }
  return bits;
}

float ClampAadtCenter(float gaze_coord, float min_center, float max_center) noexcept {
  const float lo = std::isfinite(min_center) ? std::clamp(min_center, 0.05F, 0.95F) : 0.2F;
  const float hi = std::isfinite(max_center) ? std::clamp(max_center, 0.05F, 0.95F) : 0.8F;
  const float eff_lo = std::min(lo, hi);
  const float eff_hi = std::max(lo, hi);
  if (!std::isfinite(gaze_coord)) {
    return 0.5F * (eff_lo + eff_hi);
  }
  return std::clamp(gaze_coord, eff_lo, eff_hi);
}

}  // namespace

DpVrTierSpec GetDpVrTierSpec(DpVrClarityTier tier) noexcept {
  switch (tier) {
    case DpVrClarityTier::kMode1Linear:
      return {DpVrClarityTier::kMode1Linear, 2800U, 2588U, kDpVrOutputWidth, kDpVrOutputHeight,
              kDpVrOutputRefreshHz, DpVrWarpMode::kLinear, 0.0F, false};
    case DpVrClarityTier::kMode2Aadt:
      return {DpVrClarityTier::kMode2Aadt, 4200U, 3882U, kDpVrOutputWidth, kDpVrOutputHeight,
              kDpVrOutputRefreshHz, DpVrWarpMode::kFixedAadt, 0.62F, false};
    case DpVrClarityTier::kMode3EtAadt:
      return {DpVrClarityTier::kMode3EtAadt, 5600U, 5176U, kDpVrOutputWidth, kDpVrOutputHeight,
              kDpVrOutputRefreshHz, DpVrWarpMode::kEyeTrackedAadt, 1.16F, true};
  }
  return GetDpVrTierSpec(DpVrClarityTier::kMode1Linear);
}

AadtWarpParams MakeAadtWarpParams(DpVrClarityTier tier, float gaze_ndc_x,
                                  float gaze_ndc_y) noexcept {
  const DpVrTierSpec spec = GetDpVrTierSpec(tier);
  AadtWarpParams params{};
  params.strength_x = spec.default_aadt_strength;
  params.strength_y = spec.default_aadt_strength;

  if (spec.eye_tracked && std::isfinite(gaze_ndc_x) && std::isfinite(gaze_ndc_y)) {
    const float u = 0.5F + 0.5F * std::clamp(gaze_ndc_x, -1.0F, 1.0F);
    const float v = 0.5F - 0.5F * std::clamp(gaze_ndc_y, -1.0F, 1.0F);
    params.gaze_u = std::clamp(u, params.min_center, params.max_center);
    params.gaze_v = std::clamp(v, params.min_center, params.max_center);
  } else {
    params.gaze_u = 0.5F;
    params.gaze_v = 0.5F;
  }
  return params;
}

float AadtForward1D(float u_in, float center_in, float strength_in) noexcept {
  if (!std::isfinite(u_in)) {
    return 0.5F;
  }
  const float u = std::clamp(u_in, 0.0F, 1.0F);
  const float k = (std::isfinite(strength_in) && strength_in > 0.0F) ? strength_in : 0.0F;
  if (k <= 1.0e-7F) {
    return u;
  }
  const float c = std::isfinite(center_in) ? std::clamp(center_in, 0.05F, 0.95F) : 0.5F;
  if (u <= c) {
    const float t = (c - u) / c;
    const float g = ((1.0F + k) * t) / (1.0F + k * t);
    return std::clamp(c - c * g, 0.0F, 1.0F);
  }
  const float span = 1.0F - c;
  const float t = (u - c) / span;
  const float g = ((1.0F + k) * t) / (1.0F + k * t);
  return std::clamp(c + span * g, 0.0F, 1.0F);
}

float AadtInverse1D(float v_in, float center_in, float strength_in) noexcept {
  if (!std::isfinite(v_in)) {
    return 0.5F;
  }
  const float v = std::clamp(v_in, 0.0F, 1.0F);
  const float k = (std::isfinite(strength_in) && strength_in > 0.0F) ? strength_in : 0.0F;
  if (k <= 1.0e-7F) {
    return v;
  }
  const float c = std::isfinite(center_in) ? std::clamp(center_in, 0.05F, 0.95F) : 0.5F;
  if (v <= c) {
    const float s = (c - v) / c;
    const float t = s / (1.0F + k * (1.0F - s));
    return std::clamp(c - c * t, 0.0F, 1.0F);
  }
  const float span = 1.0F - c;
  const float s = (v - c) / span;
  const float t = s / (1.0F + k * (1.0F - s));
  return std::clamp(c + span * t, 0.0F, 1.0F);
}

UvPoint AadtForwardUv(UvPoint render_uv, const AadtWarpParams& params) noexcept {
  const float cu = ClampAadtCenter(params.gaze_u, params.min_center, params.max_center);
  const float cv = ClampAadtCenter(params.gaze_v, params.min_center, params.max_center);
  return {AadtForward1D(render_uv.u, cu, params.strength_x),
          AadtForward1D(render_uv.v, cv, params.strength_y)};
}

UvPoint AadtInverseUv(UvPoint packed_uv, const AadtWarpParams& params) noexcept {
  const float cu = ClampAadtCenter(params.gaze_u, params.min_center, params.max_center);
  const float cv = ClampAadtCenter(params.gaze_v, params.min_center, params.max_center);
  return {AadtInverse1D(packed_uv.u, cu, params.strength_x),
          AadtInverse1D(packed_uv.v, cv, params.strength_y)};
}

float LinearToSrgb(float linear) noexcept {
  if (!std::isfinite(linear)) {
    return 0.0F;
  }
  const float c = std::clamp(linear, 0.0F, 1.0F);
  if (c <= 0.0031308F) {
    return 12.92F * c;
  }
  return std::clamp(1.055F * std::pow(c, 1.0F / 2.4F) - 0.055F, 0.0F, 1.0F);
}

float SrgbToLinear(float srgb) noexcept {
  if (!std::isfinite(srgb)) {
    return 0.0F;
  }
  const float c = std::clamp(srgb, 0.0F, 1.0F);
  if (c <= 0.04045F) {
    return c / 12.92F;
  }
  return std::clamp(std::pow((c + 0.055F) / 1.055F, 2.4F), 0.0F, 1.0F);
}

uint8_t LinearToSrgbU8(float linear) noexcept {
  const float encoded = LinearToSrgb(linear) * 255.0F;
  return static_cast<uint8_t>(std::clamp(std::lround(encoded), 0L, 255L));
}

float SrgbU8ToLinear(uint8_t srgb) noexcept {
  return SrgbToLinear(static_cast<float>(srgb) / 255.0F);
}

UvPoint RotateUv(UvPoint uv, EyeRotation rotation) noexcept {
  switch (rotation) {
    case EyeRotation::kDeg0:
      return uv;
    case EyeRotation::kDeg90Cw:
      return {1.0F - uv.v, uv.u};
    case EyeRotation::kDeg180:
      return {1.0F - uv.u, 1.0F - uv.v};
    case EyeRotation::kDeg270Cw:
      return {uv.v, 1.0F - uv.u};
  }
  return uv;
}

UvPoint InverseRotateUv(UvPoint uv, EyeRotation rotation) noexcept {
  switch (rotation) {
    case EyeRotation::kDeg0:
      return uv;
    case EyeRotation::kDeg90Cw:
      return {uv.v, 1.0F - uv.u};
    case EyeRotation::kDeg180:
      return {1.0F - uv.u, 1.0F - uv.v};
    case EyeRotation::kDeg270Cw:
      return {1.0F - uv.v, uv.u};
  }
  return uv;
}

std::array<uint8_t, kDpVrMetadataBitCount> EncodeDpVrMetadataBits(
    const DpVrEyeMetadata& meta) noexcept {
  std::array<uint8_t, kDpVrMetadataBitCount> bits{};
  size_t cursor = 0U;

  WriteBitsMsb(bits, cursor, kDpVrMetadataSyncPreamble, 8U);
  WriteBitsMsb(bits, cursor, meta.frame_index, 32U);
  for (const float f : meta.fov) {
    WriteFloatBits(bits, cursor, f);
  }
  for (const float q : meta.orientation) {
    WriteFloatBits(bits, cursor, q);
  }
  for (const float p : meta.position) {
    WriteFloatBits(bits, cursor, p);
  }
  for (const float g : meta.gaze) {
    WriteFloatBits(bits, cursor, g);
  }

  // cursor is now 456; append odd-parity bit so total 1-bit count across all 457 bits is odd.
  uint32_t ones = 0U;
  for (size_t i = 0U; i < cursor; ++i) {
    ones += bits[i];
  }
  bits[cursor] = ((ones & 1U) == 0U) ? 1U : 0U;
  return bits;
}

common::StatusOr<DpVrEyeMetadata> DecodeDpVrMetadataBits(std::span<const uint8_t> bits) {
  if (bits.size() != kDpVrMetadataBitCount) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "DP-VR metadata bitstream length != 457"));
  }

  uint32_t ones = 0U;
  for (const uint8_t b : bits) {
    ones += static_cast<uint32_t>(b & 1U);
  }
  if ((ones & 1U) == 0U) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "DP-VR metadata odd-parity check failed"));
  }

  size_t cursor = 0U;
  const uint32_t preamble = ReadBitsMsb(bits, cursor, 8U);
  if (preamble != kDpVrMetadataSyncPreamble) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "DP-VR metadata sync preamble mismatch"));
  }

  DpVrEyeMetadata meta{};
  meta.frame_index = ReadBitsMsb(bits, cursor, 32U);
  for (float& f : meta.fov) {
    f = ReadFloatBits(bits, cursor);
    if (!std::isfinite(f)) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "DP-VR metadata contains non-finite FOV"));
    }
  }
  for (float& q : meta.orientation) {
    q = ReadFloatBits(bits, cursor);
    if (!std::isfinite(q)) {
      return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                            "DP-VR metadata contains non-finite orientation"));
    }
  }
  for (float& p : meta.position) {
    p = ReadFloatBits(bits, cursor);
    if (!std::isfinite(p)) {
      return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                            "DP-VR metadata contains non-finite position"));
    }
  }
  for (float& g : meta.gaze) {
    g = ReadFloatBits(bits, cursor);
    if (!std::isfinite(g)) {
      return std::unexpected(common::Result(common::kDomainEngine, 0x03EEU,
                                            "DP-VR metadata contains non-finite gaze"));
    }
  }
  return meta;
}

common::Result WriteMetadataToSentinelRowsBgra(std::span<uint8_t> frame_bgra, uint32_t frame_width,
                                               uint32_t frame_height, uint32_t stride_bytes,
                                               bool right_eye, const DpVrEyeMetadata& meta,
                                               uint32_t cell_width) {
  const auto valid =
      ValidateSentinelGeometry(frame_bgra.size(), frame_width, frame_height, stride_bytes,
                               cell_width);
  if (!valid.ok()) {
    return valid;
  }
  const auto bits = EncodeDpVrMetadataBits(meta);
  const uint32_t eye_x_offset = right_eye ? (frame_width / 2U) : 0U;
  WriteRowBits(frame_bgra, 0U, eye_x_offset, stride_bytes, cell_width, bits);
  WriteRowBits(frame_bgra, frame_height - 1U, eye_x_offset, stride_bytes, cell_width, bits);
  return common::Result::Ok();
}

common::StatusOr<DpVrEyeMetadata> ReadMetadataFromSentinelRowsBgra(
    std::span<const uint8_t> frame_bgra, uint32_t frame_width, uint32_t frame_height,
    uint32_t stride_bytes, bool right_eye, uint32_t cell_width) {
  const auto valid =
      ValidateSentinelGeometry(frame_bgra.size(), frame_width, frame_height, stride_bytes,
                               cell_width);
  if (!valid.ok()) {
    return std::unexpected(valid);
  }
  const uint32_t eye_x_offset = right_eye ? (frame_width / 2U) : 0U;
  const auto top_bits = ReadRowBits(frame_bgra, 0U, eye_x_offset, stride_bytes, cell_width);
  if (auto top = DecodeDpVrMetadataBits(top_bits); top) {
    return top;
  }
  const auto bot_bits =
      ReadRowBits(frame_bgra, frame_height - 1U, eye_x_offset, stride_bytes, cell_width);
  return DecodeDpVrMetadataBits(bot_bits);
}

}  // namespace openpico::vr
