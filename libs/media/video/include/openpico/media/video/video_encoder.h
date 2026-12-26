#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/result.h"

namespace openpico::media::video {

enum class EncoderBackendType : uint32_t {
  kNvenc = 0,
  kVaapi = 1,
  kVulkanVideo = 2,
  kSoftware = 3,
  kMock = 4,
};

[[nodiscard]] std::string_view ToString(EncoderBackendType backend) noexcept;

// Video colorimetry space for VUI signaling and hardware/CPU CSC selection.
enum class VideoColorSpace : uint32_t {
  kSdrBt709 = 0,       // ITU-R BT.709 (primaries=1, transfer=1, matrix=1)
  kHdr10PqBt2020 = 1,  // HDR10: BT.2020 + SMPTE ST 2084 PQ (primaries=9, transfer=16, matrix=9)
};

// Static HDR10 mastering display and content light level metadata (SMPTE ST 2086 / CTA-861.3).
struct HdrMasteringMetadata {
  uint32_t max_cll_nits = 0;            // MaxCLL in cd/m^2 (0 = unspecified)
  uint32_t max_fall_nits = 0;           // MaxFALL in cd/m^2 (0 = unspecified)
  uint32_t max_luminance_nits = 1000;   // Mastering peak luminance in cd/m^2
  uint32_t min_luminance_10000th = 50;  // Mastering min luminance in 0.0001 cd/m^2 (0.005 nits)
};

// Raw frame surface passed into IVideoEncoder::Encode (DESIGN-0001 §4.4).
struct RawVideoSurface {
  enum class Storage : uint32_t {
    kDmaBufFd = 0,
    kCpuBgra = 1,
    kCpuNv12 = 2,
    kCpuP010 = 3,
    kCpuAbgr2101010 = 4,  // Packed 32-bit A2B10G10R10 UNORM (R=bits[9:0], G=[19:10], B=[29:20])
    kCpuRgba16F = 5,      // 64-bit IEEE-754 binary16 RGBA linear/scRGB (4x uint16_t per pixel)
  };

  Storage storage = Storage::kCpuBgra;
  int dma_buf_fd = -1;  // Non-owning borrowed FD valid during Encode()
  uint64_t drm_modifier = 0;
  uint32_t drm_fourcc = 0;
  const uint8_t* plane_data[2] = {nullptr, nullptr};
  uint32_t stride[2] = {0, 0};
  uint32_t width = 0;
  uint32_t height = 0;
  int64_t timestamp_ns = 0;
  uint32_t frame_index = 0;
};

// Compressed frame produced by IVideoEncoder::Encode.
// Guaranteed 4-byte Annex-B (H.264/HEVC) or low-overhead OBU stream (AV1).
struct EncodedVideoFrame {
  std::vector<std::byte> bitstream;
  uint32_t frame_index = 0;
  int64_t encode_start_ms = 0;
  int64_t encode_finish_ms = 0;
  int64_t encode_duration_us = 0;
  bool is_keyframe = false;
  bool is_closed_rap = false;
  bool nal_flags_verified = false;  // Set by HW encoders after parsing RAP/keyframe flags
  int32_t full_range_flag = -1;     // -1 unknown, 0 limited, 1 full
};

// Encoder configuration matching WP-5 §4.3-4.4 & DESIGN-0001 §4.4.
struct VideoEncoderParams {
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit;
  uint32_t width = 1920;         // Desktop callers align to 64 px via AADTProcessorHelper
  uint32_t height = 1080;
  uint32_t fps = 60;
  uint32_t target_kbps = 60000;  // Derived bounds: min = 0.95x, max = 1.20x
  uint32_t min_kbps = 0;         // 0 -> auto target_kbps * 95 / 100
  uint32_t max_kbps = 0;         // 0 -> auto target_kbps * 120 / 100
  uint32_t gop_frames = 0;       // 0 = infinite / IDR-on-demand
  std::string render_node;       // Optional preferred /dev/dri/renderD* node
  bool low_latency = true;       // Enforces B-frames=0, closed GOP, disableCRA=1, repeat headers
  bool full_range = true;        // VUI video_full_range_flag (1 = full BT.709 desktop default)
  VideoColorSpace color_space = VideoColorSpace::kSdrBt709;
  HdrMasteringMetadata hdr_metadata{};
  EncoderBackendType preferred_backend = EncoderBackendType::kNvenc;
  bool allow_software_fallback = false;

  [[nodiscard]] uint32_t EffectiveMinKbps() const noexcept {
    if (min_kbps > 0U) return min_kbps;
    const uint64_t v = (static_cast<uint64_t>(target_kbps) * 95ULL) / 100ULL;
    return static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX));
  }
  [[nodiscard]] uint32_t EffectiveMaxKbps() const noexcept {
    if (max_kbps > 0U) return max_kbps;
    const uint64_t v = (static_cast<uint64_t>(target_kbps) * 120ULL) / 100ULL;
    return static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX));
  }
};

// Abstract Linux video encoder contract (DESIGN-0001 §4.4 & ADR-0003 §4.1).
class IVideoEncoder {
 public:
  virtual ~IVideoEncoder() = default;

  [[nodiscard]] virtual EncoderBackendType BackendType() const noexcept = 0;
  [[nodiscard]] virtual std::string DeviceName() const = 0;

  [[nodiscard]] virtual common::Result Initialize(const VideoEncoderParams& params) = 0;
  [[nodiscard]] virtual std::expected<EncodedVideoFrame, common::Result> Encode(
      const RawVideoSurface& input, bool force_idr) = 0;
  virtual void RequestKeyframe() = 0;
  [[nodiscard]] virtual common::Result UpdateBitrate(uint32_t target_kbps,
                                                     uint32_t max_kbps = 0) = 0;
  virtual void Flush() {}
  virtual void Shutdown() = 0;
};

// Concrete backend factories.
[[nodiscard]] std::unique_ptr<IVideoEncoder> CreateNvencEncoder();
[[nodiscard]] std::unique_ptr<IVideoEncoder> CreateVaapiEncoder();
[[nodiscard]] std::unique_ptr<IVideoEncoder> CreateVulkanVideoEncoder();
[[nodiscard]] std::unique_ptr<IVideoEncoder> CreateSoftwareFallbackEncoder();

// Selects the highest-priority working backend for params (respecting render_node affinity).
[[nodiscard]] std::unique_ptr<IVideoEncoder> CreateBestEncoder(const VideoEncoderParams& params);

}  // namespace openpico::media::video
