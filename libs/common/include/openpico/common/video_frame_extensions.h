#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/models.h"

namespace openpico::common {

// Maps VideoFrameExtensionType (1..10) to ps_rpc::VideoFrameExtension oneof field tag (101..107),
// or std::nullopt for local-only extensions (CodecInfo=3, View=4, GazePoint2D=9).
std::optional<int32_t> ProtoOneofTagForExtension(VideoFrameExtensionType type) noexcept;

// Polymorphic base for all 10 verified VideoFrameExtension subclasses (WP-1 §4.2).
class VideoFrameExtension {
 public:
  virtual ~VideoFrameExtension() = default;
  [[nodiscard]] virtual VideoFrameExtensionType ExtensionType() const noexcept = 0;
  [[nodiscard]] virtual std::unique_ptr<VideoFrameExtension> Clone() const = 0;
};

// ID 1 -> ps_rpc::VideoFrameExtension oneof tag 102 (layer_info)
struct VideoFrameExtensionLayerInfo final : public VideoFrameExtension {
  int32_t layer_index = 0;
  Pose pose{};
  Pose left_eye_pose{};
  Pose right_eye_pose{};
  int32_t layer_frame_type = 0;
  Bounds bounds{};

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kLayerInfo;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionLayerInfo>(*this);
  }
};

// ID 2 -> ps_rpc::VideoFrameExtension oneof tag 101 (time_statics)
struct VideoFrameExtensionTimeStatics final : public VideoFrameExtension {
  int64_t pose_generated_timestamp_ns = 0;
  int64_t capture_start_timestamp_ns = 0;
  int64_t present_time_cost_ns = 0;
  int64_t gpu_render_time_ns = 0;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kTimeStatics;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionTimeStatics>(*this);
  }
};

// ID 3 -> Local-only (not in ps_rpc::VideoFrameExtension; serialized as media TLV type 3 in WP-5)
struct VideoFrameExtensionCodecInfo final : public VideoFrameExtension {
  VideoCodecType codec_type = VideoCodecType::kUndefined;
  VideoFrameType frame_type = VideoFrameType::kDelta;
  int64_t start_timestamp_ms = 0;
  int64_t finish_timestamp_ms = 0;
  // Non-zero upstream default: -1 verified at libps_common 0x2a8ac (g_36ab0).
  int32_t video_full_range_flag = -1;
  VideoColorStandard color_standard = VideoColorStandard::kUnspecified;
  VideoColorTransfer color_transfer = VideoColorTransfer::kUnspecified;
  VideoBitDepth bit_depth = VideoBitDepth::k8Bit;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kCodecInfo;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionCodecInfo>(*this);
  }
};

// ID 4 -> Local-only (NOT in ps_rpc::VideoFrameExtension per WP-1 & WP-5 #35/#37)
struct VideoFrameExtensionView final : public VideoFrameExtension {
  TextureType texture_type = TextureType::kDefault;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t offset_x = 0;
  uint32_t offset_y = 0;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kView;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionView>(*this);
  }
};

// ID 5 -> ps_rpc::VideoFrameExtension oneof tag 103 (display_info)
struct VideoFrameExtensionDisplayInfo final : public VideoFrameExtension {
  std::string display_id;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kDisplayInfo;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionDisplayInfo>(*this);
  }
};

// ID 6 -> ps_rpc::VideoFrameExtension oneof tag 104 (alpha_blend)
struct VideoFrameExtensionAlphaBlend final : public VideoFrameExtension {
  int64_t environment_blend_mode = 0;
  int64_t composition_layer_flags = 0;
  bool use_alpha_blend_fb_extension = false;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kAlphaBlend;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionAlphaBlend>(*this);
  }
};

// ID 7 -> ps_rpc::VideoFrameExtension oneof tag 105 (passthroughlayers)
struct VideoFrameExtensionPassthroughLayers final : public VideoFrameExtension {
  std::vector<uint64_t> passthroughlayers;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kPassthroughLayers;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionPassthroughLayers>(*this);
  }
};

// ID 8 -> ps_rpc::VideoFrameExtension oneof tag 106 (depth)
struct VideoFrameExtensionDepth final : public VideoFrameExtension {
  float near_z = 0.0F;
  float far_z = 0.0F;
  float minz = 0.0F;
  float maxz = 0.0F;
  std::vector<uint8_t> rawdata;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kDepth;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionDepth>(*this);
  }
};

// ID 9 -> Local-only (not in ps_rpc::VideoFrameExtension; serialized as media TLV type 9 in WP-5)
struct VideoFrameExtensionGazePoint2D final : public VideoFrameExtension {
  float x = 0.0F;
  float y = 0.0F;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kGazePoint2D;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionGazePoint2D>(*this);
  }
};

// ID 10 -> ps_rpc::VideoFrameExtension oneof tag 107 (external_offscreen_frame_metadata)
struct VideoFrameExtensionExternalOffscreenFrameMetadata final : public VideoFrameExtension {
  std::array<float, 16> left_view_pose_matrix{};
  std::array<float, 16> right_view_pose_matrix{};
  float center_x = 0.0F;
  float center_y = 0.0F;
  float center_z = 0.0F;
  float depth_meters = 0.0F;
  Vector ptw_single_point_aabb_min_world_position{};
  Vector ptw_single_point_aabb_max_world_position{};
  uint64_t producer_version = 0;
  int32_t reprojection_mode_override = 0;
  bool ptw_single_point_valid = false;

  [[nodiscard]] VideoFrameExtensionType ExtensionType() const noexcept override {
    return VideoFrameExtensionType::kExternalOffscreenFrameMetadata;
  }
  [[nodiscard]] std::unique_ptr<VideoFrameExtension> Clone() const override {
    return std::make_unique<VideoFrameExtensionExternalOffscreenFrameMetadata>(*this);
  }
};

// Container for extensions attached to a VideoFrame, keyed by VideoFrameExtensionType.
class VideoFrameExtensionList {
 public:
  VideoFrameExtensionList() = default;
  VideoFrameExtensionList(const VideoFrameExtensionList& other);
  VideoFrameExtensionList& operator=(const VideoFrameExtensionList& other);
  VideoFrameExtensionList(VideoFrameExtensionList&&) noexcept = default;
  VideoFrameExtensionList& operator=(VideoFrameExtensionList&&) noexcept = default;
  ~VideoFrameExtensionList() = default;

  // Inserts or replaces an extension of the same VideoFrameExtensionType.
  void Set(std::unique_ptr<VideoFrameExtension> ext);

  template <typename T>
  T* Find() noexcept {
    const auto* raw = FindRaw(T{}.ExtensionType());
    return const_cast<T*>(static_cast<const T*>(raw));
  }

  template <typename T>
  const T* Find() const noexcept {
    return static_cast<const T*>(FindRaw(T{}.ExtensionType()));
  }

  [[nodiscard]] const VideoFrameExtension* FindRaw(VideoFrameExtensionType type) const noexcept;
  bool Remove(VideoFrameExtensionType type) noexcept;
  void Clear() noexcept { extensions_.clear(); }
  [[nodiscard]] size_t Size() const noexcept { return extensions_.size(); }
  [[nodiscard]] bool Empty() const noexcept { return extensions_.empty(); }

  [[nodiscard]] const std::vector<std::unique_ptr<VideoFrameExtension>>& Items() const noexcept {
    return extensions_;
  }

 private:
  std::vector<std::unique_ptr<VideoFrameExtension>> extensions_;
};

}  // namespace openpico::common
