#include "openpico/media/video/video_encoder.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace openpico::media::video {

namespace {

std::string DriverForRenderNode(const std::string& render_node) {
  if (render_node.empty()) return {};
  const std::string base_name = std::filesystem::path(render_node).filename().string();
  if (base_name.empty()) return {};
  std::error_code ec;
  const auto target = std::filesystem::read_symlink(
      std::filesystem::path("/sys/class/drm") / base_name / "device" / "driver", ec);
  if (ec || target.empty()) return {};
  return target.filename().string();
}

std::unique_ptr<IVideoEncoder> CreateBackend(EncoderBackendType type) {
  switch (type) {
    case EncoderBackendType::kNvenc:
      return CreateNvencEncoder();
    case EncoderBackendType::kVaapi:
      return CreateVaapiEncoder();
    case EncoderBackendType::kVulkanVideo:
      return CreateVulkanVideoEncoder();
    case EncoderBackendType::kSoftware:
    case EncoderBackendType::kMock:
      return CreateSoftwareFallbackEncoder();
  }
  return nullptr;
}

void AppendUnique(std::vector<EncoderBackendType>& order, EncoderBackendType t) {
  if (std::find(order.begin(), order.end(), t) == order.end()) {
    order.push_back(t);
  }
}

}  // namespace

std::string_view ToString(EncoderBackendType backend) noexcept {
  switch (backend) {
    case EncoderBackendType::kNvenc:
      return "NVENC";
    case EncoderBackendType::kVaapi:
      return "VA-API";
    case EncoderBackendType::kVulkanVideo:
      return "VulkanVideo";
    case EncoderBackendType::kSoftware:
      return "Software";
    case EncoderBackendType::kMock:
      return "Mock";
  }
  return "Unknown";
}

std::unique_ptr<IVideoEncoder> CreateBestEncoder(const VideoEncoderParams& params) {
  std::vector<EncoderBackendType> candidates;

  // Preserve compositor render-node affinity when specified (ADR-0003 / PIT-GPU-01).
  const std::string driver = DriverForRenderNode(params.render_node);
  if (driver == "nvidia") {
    AppendUnique(candidates, EncoderBackendType::kNvenc);
  } else if (driver == "amdgpu" || driver == "i915" || driver == "xe") {
    AppendUnique(candidates, EncoderBackendType::kVaapi);
  }

  AppendUnique(candidates, params.preferred_backend);
  AppendUnique(candidates, EncoderBackendType::kNvenc);
  AppendUnique(candidates, EncoderBackendType::kVaapi);
  AppendUnique(candidates, EncoderBackendType::kVulkanVideo);
  if (params.allow_software_fallback) {
    AppendUnique(candidates, EncoderBackendType::kSoftware);
  }

  for (const EncoderBackendType backend : candidates) {
    if (backend == EncoderBackendType::kSoftware && !params.allow_software_fallback) {
      continue;
    }
    auto enc = CreateBackend(backend);
    if (!enc) continue;
    if (enc->Initialize(params).ok()) {
      return enc;
    }
  }
  return nullptr;
}

}  // namespace openpico::media::video
