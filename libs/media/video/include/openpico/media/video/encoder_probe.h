#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/media/video/video_encoder.h"

namespace openpico::media::video {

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

// Probes ALL /dev/dri/renderD* nodes + NVENC (dlopen libnvidia-encode.so.1) + VA-API
// (libva-drm) + Vulkan Video (VK_KHR_video_encode_{h264,h265,av1}) at runtime.
// Never hardcodes renderD128 for VA-API (PIT-GPU-01).
[[nodiscard]] std::vector<GpuEncoderCapability> ProbeSystemEncoders();

// Returns true iff at least one probed hardware encoder (or software fallback when
// include_software is true) supports the requested codec and bit depth.
[[nodiscard]] bool SupportsVideoCodec(
    common::VideoCodecType codec,
    common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit,
    bool include_software = false);

}  // namespace openpico::media::video
