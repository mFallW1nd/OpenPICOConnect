#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/media/video/video_encoder.h"

namespace openpico::media::video {

// Multi-distro dynamic library search orders (standard ld.so + NixOS /run/opengl-driver).
inline constexpr std::array<std::string_view, 3> kNvencLibraryCandidates{
    "libnvidia-encode.so.1",
    "libnvidia-encode.so",
    "/run/opengl-driver/lib/libnvidia-encode.so.1",
};
inline constexpr std::array<std::string_view, 3> kCudaLibraryCandidates{
    "libcuda.so.1",
    "libcuda.so",
    "/run/opengl-driver/lib/libcuda.so.1",
};

// Live per-GPU / per-backend hardware encoder capability entry (DESIGN-0001 §4.4, ADR-0003).
struct GpuEncoderCapability {
  std::string render_node;  // e.g. "/dev/dri/renderD128", or "software"
  std::string gpu_name;
  std::string driver_name;  // e.g. "nvidia", "amdgpu", "i915", "xe", "software"
  uint16_t vendor_id = 0;
  uint16_t device_id = 0;
  EncoderBackendType backend = EncoderBackendType::kSoftware;
  bool supports_h264 = false;
  bool supports_hevc_8bit = false;
  bool supports_hevc_10bit = false;
  bool supports_av1 = false;
};

// Builds an ordered, deduplicated list of shared-library paths for dlopen():
// checks non-empty env_override_value first (ASCII whitespace trimmed), then default_candidates.
[[nodiscard]] std::vector<std::string> BuildSharedLibraryCandidates(
    std::string_view env_override_value,
    std::span<const std::string_view> default_candidates);

// Opens the first loadable shared library using RTLD_LAZY | RTLD_LOCAL,
// trying optional env_var_name override first, then default_candidates in order.
[[nodiscard]] void* OpenSharedLibraryWithFallbacks(
    const char* env_var_name,
    std::span<const std::string_view> default_candidates);

// Selects the best VA-API render node from probed capabilities for (codec, bit_depth):
//   1. Non-empty preferred_node verbatim.
//   2. First VA-API node advertising support for (codec, bit_depth).
//   3. Fallback to first VA-API node with non-empty render_node, or empty string if none.
[[nodiscard]] std::string SelectVaapiRenderNode(
    const std::vector<GpuEncoderCapability>& caps,
    std::string_view preferred_node,
    common::VideoCodecType codec,
    common::VideoBitDepth bit_depth);

// Probes ALL /dev/dri/renderD* nodes + NVENC (multi-distro dlopen) + VA-API
// (libva-drm, quiet callbacks) + Vulkan Video (VK_KHR_video_encode_{h264,h265,av1}) at runtime.
// Never hardcodes renderD128 for VA-API (PIT-GPU-01).
[[nodiscard]] std::vector<GpuEncoderCapability> ProbeSystemEncoders();

// Returns true iff at least one probed hardware encoder (or software fallback when
// include_software is true) supports the requested codec and bit depth.
[[nodiscard]] bool SupportsVideoCodec(
    common::VideoCodecType codec,
    common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit,
    bool include_software = false);

}  // namespace openpico::media::video
