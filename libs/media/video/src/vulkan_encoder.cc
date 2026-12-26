#include "openpico/media/video/video_encoder.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(OPENPICO_HAS_VULKAN)
#include <vulkan/vulkan.h>
#endif

#include "openpico/common/error_codes.h"

namespace openpico::media::video {

namespace {

// Vulkan Video encoder backend scaffold probing VK_KHR_video_encode_queue + codec extensions.
// Full Vulkan Video command-buffer encode pipeline requires driver support beyond Mesa/NVENC;
// returns kNotSupported cleanly so CreateBestEncoder selects NVENC or VA-API automatically.
class VulkanVideoEncoder final : public IVideoEncoder {
 public:
  EncoderBackendType BackendType() const noexcept override {
    return EncoderBackendType::kVulkanVideo;
  }

  std::string DeviceName() const override { return device_name_; }

  common::Result Initialize(const VideoEncoderParams& params) override {
    (void)params;
    return common::errors::engine::kNotSupported.ToResult();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    (void)input;
    (void)force_idr;
    return std::unexpected(common::errors::engine::kNotSupported.ToResult());
  }

  void RequestKeyframe() override {}

  common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) override {
    (void)target_kbps;
    (void)max_kbps;
    return common::errors::engine::kNotSupported.ToResult();
  }

  void Shutdown() override {}

 private:
  std::string device_name_ = "Vulkan Video Encoder";
};

}  // namespace

std::unique_ptr<IVideoEncoder> CreateVulkanVideoEncoder() {
  return std::make_unique<VulkanVideoEncoder>();
}

}  // namespace openpico::media::video
