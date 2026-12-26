#include "openpico/media/video/mesh_utils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace openpico::media::video {

namespace {

constexpr int32_t kMaxMeshDimension = 4096;

}  // namespace

int32_t AADTProcessorHelper::CalculateAADTResolution(int32_t resolution,
                                                     bool use_aggressive_ratio) noexcept {
  if (resolution <= 0) return 0;
  if (!use_aggressive_ratio) {
    return (resolution >= kHighResolutionThreshold) ? ((resolution * 11) / 20)
                                                    : ((resolution * 2) / 3);
  }
  return (resolution >= kHighResolutionThreshold) ? ((resolution * 5) / 12) : (resolution / 2);
}

int32_t AADTProcessorHelper::AlignValue(int32_t value, int32_t alignment) noexcept {
  if (alignment <= 0) return value;
  const int64_t v = value;
  const int64_t a = alignment;
  int64_t q = v / a;
  if ((v % a) > 0) ++q;
  const int64_t aligned = q * a;
  return static_cast<int32_t>(std::clamp<int64_t>(
      aligned, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
}

void MeshUtils::SetCurve2Preset(size_t preset_index) noexcept {
  const size_t clamped = std::min(preset_index, kMeshCurve2Presets.size() - 1U);
  curve2_ = kMeshCurve2Presets[clamped];
}

float MeshUtils::EvalCurve1(float t) noexcept {
  if (t < 0.25F) {
    return 2.0F * t * t;
  }
  if (t <= 0.75F) {
    return 1.5F * (t - 0.25F) + 0.125F;
  }
  const float one_minus_t = 1.0F - t;
  return 1.0F - 2.0F * one_minus_t * one_minus_t;
}

float MeshUtils::EvalCurve2(float t, const MeshCurve2Params& p) noexcept {
  if (t < p.a) {
    return p.k * t * t;
  }
  if (t <= p.b) {
    return p.m * (t - p.a) + p.c;
  }
  const float one_minus_t = 1.0F - t;
  return 1.0F - p.k * one_minus_t * one_minus_t;
}

float MeshUtils::NdcToUv(float coord, bool is_y) noexcept {
  return is_y ? ((1.0F - coord) * 0.5F) : ((coord + 1.0F) * 0.5F);
}

float MeshUtils::UvToNdc(float coord, bool is_v) noexcept {
  return is_v ? (1.0F - 2.0F * coord) : (2.0F * coord - 1.0F);
}

void MeshUtils::CalculateExpansionUV(float in_u, float in_v, float* out_u,
                                     float* out_v) noexcept {
  if (out_u != nullptr) *out_u = EvalCurve1(in_u);
  if (out_v != nullptr) *out_v = EvalCurve1(in_v);
}

void MeshUtils::CalculateCompressionNDC(float in_x, float in_y, float* out_x,
                                        float* out_y) noexcept {
  const float u = EvalCurve1(NdcToUv(in_x, false));
  const float v = EvalCurve1(NdcToUv(in_y, true));
  if (out_x != nullptr) *out_x = UvToNdc(u, false);
  if (out_y != nullptr) *out_y = UvToNdc(v, true);
}

void MeshUtils::CalculateExpansionUVCurve2(float in_u, float in_v, float* out_u,
                                           float* out_v) const noexcept {
  if (out_u != nullptr) *out_u = EvalCurve2(in_u, curve2_);
  if (out_v != nullptr) *out_v = EvalCurve2(in_v, curve2_);
}

void MeshUtils::CalculateCompressionNDCCurve2(float in_x, float in_y, float* out_x,
                                              float* out_y) const noexcept {
  const float u = EvalCurve2(NdcToUv(in_x, false), curve2_);
  const float v = EvalCurve2(NdcToUv(in_y, true), curve2_);
  if (out_x != nullptr) *out_x = UvToNdc(u, false);
  if (out_y != nullptr) *out_y = UvToNdc(v, true);
}

bool MeshUtils::Init(const MeshSize& size, const NdcRange& ndc_range, const UvRange& uv_range,
                     MeshType mesh_type, BorderCutType border_cut, bool use_curve2,
                     bool ccw_winding) {
  if (size.cols <= 0 || size.rows <= 0 || size.cols > kMaxMeshDimension ||
      size.rows > kMaxMeshDimension) {
    return false;
  }
  if (border_cut != BorderCutType::kNone && size.cols <= 1) return false;

  effective_cols_ = size.cols;
  effective_rows_ = size.rows;
  ndc_range_ = ndc_range;
  uv_range_ = uv_range;

  const float orig_cols = static_cast<float>(size.cols);
  const float ndc_dx = (ndc_range_.x_max - ndc_range_.x_min) / orig_cols;
  const float uv_du = (uv_range_.u_max - uv_range_.u_min) / orig_cols;

  if (border_cut == BorderCutType::kCutLeft) {
    uv_range_.u_min += uv_du;
    ndc_range_.x_min += ndc_dx;
    --effective_cols_;
  } else if (border_cut == BorderCutType::kCutRight) {
    uv_range_.u_max -= uv_du;
    ndc_range_.x_max -= ndc_dx;
    --effective_cols_;
  }

  const size_t cols_u = static_cast<size_t>(effective_cols_);
  const size_t rows_u = static_cast<size_t>(effective_rows_);
  vertices_.clear();
  indices_.clear();
  vertices_.reserve((rows_u + 1U) * (cols_u + 1U));
  indices_.reserve(rows_u * cols_u * 6U);

  const float fcols = static_cast<float>(effective_cols_);
  const float frows = static_cast<float>(effective_rows_);

  for (int32_t r = 0; r <= effective_rows_; ++r) {
    const float tr = static_cast<float>(r) / frows;
    const float base_y = ndc_range_.y_max - tr * (ndc_range_.y_max - ndc_range_.y_min);
    const float base_v = uv_range_.v_min + tr * (uv_range_.v_max - uv_range_.v_min);
    for (int32_t c = 0; c <= effective_cols_; ++c) {
      const float tc = static_cast<float>(c) / fcols;
      const float base_x = ndc_range_.x_min + tc * (ndc_range_.x_max - ndc_range_.x_min);
      const float base_u = uv_range_.u_min + tc * (uv_range_.u_max - uv_range_.u_min);

      MeshVertex vtx{base_x, base_y, base_u, base_v};
      if (mesh_type == MeshType::kCompression) {
        if (use_curve2) {
          CalculateCompressionNDCCurve2(base_x, base_y, &vtx.x, &vtx.y);
        } else {
          CalculateCompressionNDC(base_x, base_y, &vtx.x, &vtx.y);
        }
      } else {
        if (use_curve2) {
          CalculateExpansionUVCurve2(base_u, base_v, &vtx.u, &vtx.v);
        } else {
          CalculateExpansionUV(base_u, base_v, &vtx.u, &vtx.v);
        }
      }
      vertices_.push_back(vtx);
    }
  }

  const uint32_t stride = static_cast<uint32_t>(effective_cols_ + 1);
  for (uint32_t r = 0U; r < static_cast<uint32_t>(effective_rows_); ++r) {
    for (uint32_t c = 0U; c < static_cast<uint32_t>(effective_cols_); ++c) {
      const uint32_t i0 = r * stride + c;
      const uint32_t i1 = i0 + 1U;
      const uint32_t i2 = i0 + stride;
      const uint32_t i3 = i2 + 1U;
      if (ccw_winding) {
        indices_.push_back(i0);
        indices_.push_back(i2);
        indices_.push_back(i1);
        indices_.push_back(i1);
        indices_.push_back(i2);
        indices_.push_back(i3);
      } else {
        indices_.push_back(i0);
        indices_.push_back(i1);
        indices_.push_back(i2);
        indices_.push_back(i1);
        indices_.push_back(i3);
        indices_.push_back(i2);
      }
    }
  }

  return true;
}

}  // namespace openpico::media::video
