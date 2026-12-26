#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace openpico::media::video {

// AADT resolution & alignment helpers matching ps_engine::AADTProcessorHelper
// (0x1001dd508, 0x1001dd590; WP-5 §3.4).
struct AADTProcessorHelper {
  static constexpr int32_t kHighResolutionThreshold = 3000;
  static constexpr int32_t kDesktopCodecAlignment = 64;

  // flag == false: res >= 3000 ? (res * 11 / 20) : (res * 2 / 3)
  // flag == true:  res >= 3000 ? (res * 5 / 12)  : (res / 2)
  [[nodiscard]] static int32_t CalculateAADTResolution(int32_t resolution,
                                                       bool use_aggressive_ratio) noexcept;

  // Exact upstream ARM64 frintp formula: static_cast<int>(ceilf(float(val) / float(align)) * align)
  [[nodiscard]] static int32_t AlignValue(int32_t value, int32_t alignment) noexcept;
};

// Piecewise quadratic-linear-quadratic Curve 2 parameters (WP-5 §3.5, rodata 0x1003f2fa0..fd8).
struct MeshCurve2Params {
  float a = 0.375F;
  float b = 0.625F;
  float k = 16.0F / 9.0F;
  float m = 2.0F;
  float c = 0.25F;
};

// All 3 verified preset tuples from VideoProcessMacOS::BuildBuffersAADT (0x1001f3114).
inline constexpr std::array<MeshCurve2Params, 3> kMeshCurve2Presets{{
    {0.375F, 0.625F, 1.7777777910232544F, 2.0F, 0.25F},
    {0.32499998807907104F, 0.675000011920929F, 1.7213555574417114F, 1.8181818723678589F,
     0.1818181872367859F},
    {0.30000001192092896F, 0.699999988079071F, 1.8518518209457397F, 1.6666666269302368F,
     0.1666666716337204F},
}};

inline constexpr float kDefaultAadtScaleFactor = 0.85F;  // 0x3f59999a

struct MeshSize {
  int32_t cols = 32;
  int32_t rows = 32;
};

struct NdcRange {
  float x_min = -1.0F;
  float x_max = 1.0F;
  float y_min = -1.0F;
  float y_max = 1.0F;
};

struct UvRange {
  float u_min = 0.0F;
  float u_max = 1.0F;
  float v_min = 0.0F;
  float v_max = 1.0F;
};

enum class MeshType : uint32_t {
  kExpansion = 0,
  kCompression = 1,
};

enum class BorderCutType : uint32_t {
  kNone = 0,
  kCutRight = 1,
  kCutLeft = 2,
};

struct MeshVertex {
  float x = 0.0F;
  float y = 0.0F;
  float u = 0.0F;
  float v = 0.0F;
};

// Foveated AADT warp mesh generator matching ps_engine::MeshUtils (0x1001d88f8..0x1001daca4).
class MeshUtils {
 public:
  MeshUtils() = default;

  void SetCurve2Params(const MeshCurve2Params& params) noexcept { curve2_ = params; }
  void SetCurve2Preset(size_t preset_index) noexcept;
  [[nodiscard]] const MeshCurve2Params& Curve2Params() const noexcept { return curve2_; }

  // Curve 1 scalar warp: t < 0.25 -> 2t^2; [0.25, 0.75] -> 1.5(t-0.25)+0.125; >0.75 -> 1-2(1-t)^2.
  [[nodiscard]] static float EvalCurve1(float t) noexcept;
  // Curve 2 scalar warp: t < a -> k*t^2; [a, b] -> m(t-a)+c; >b -> 1-k(1-t)^2.
  [[nodiscard]] static float EvalCurve2(float t, const MeshCurve2Params& p) noexcept;

  // NDC <-> UV coordinate helpers (u = (x+1)*0.5, v = (1-y)*0.5; x = 2u-1, y = 1-2v).
  [[nodiscard]] static float NdcToUv(float coord, bool is_y) noexcept;
  [[nodiscard]] static float UvToNdc(float coord, bool is_v) noexcept;

  // 2D Curve 1 & Curve 2 expansion (UV) and compression (NDC) transforms.
  static void CalculateExpansionUV(float in_u, float in_v, float* out_u, float* out_v) noexcept;
  static void CalculateCompressionNDC(float in_x, float in_y, float* out_x, float* out_y) noexcept;
  void CalculateExpansionUVCurve2(float in_u, float in_v, float* out_u,
                                  float* out_v) const noexcept;
  void CalculateCompressionNDCCurve2(float in_x, float in_y, float* out_x,
                                     float* out_y) const noexcept;

  // Generates tessellated mesh vertices & triangle indices (default 32x32 grid).
  bool Init(const MeshSize& size, const NdcRange& ndc_range, const UvRange& uv_range,
            MeshType mesh_type = MeshType::kCompression,
            BorderCutType border_cut = BorderCutType::kNone, bool use_curve2 = false,
            bool ccw_winding = false);

  [[nodiscard]] const std::vector<MeshVertex>& Vertices() const noexcept { return vertices_; }
  [[nodiscard]] const std::vector<uint32_t>& Indices() const noexcept { return indices_; }
  [[nodiscard]] int32_t EffectiveCols() const noexcept { return effective_cols_; }
  [[nodiscard]] int32_t EffectiveRows() const noexcept { return effective_rows_; }
  [[nodiscard]] const UvRange& EffectiveUvRange() const noexcept { return uv_range_; }
  [[nodiscard]] const NdcRange& EffectiveNdcRange() const noexcept { return ndc_range_; }

 private:
  MeshCurve2Params curve2_ = kMeshCurve2Presets[0];
  NdcRange ndc_range_{};
  UvRange uv_range_{};
  int32_t effective_cols_ = 32;
  int32_t effective_rows_ = 32;
  std::vector<MeshVertex> vertices_;
  std::vector<uint32_t> indices_;
};

}  // namespace openpico::media::video
