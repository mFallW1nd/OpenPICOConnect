#include "openpico/common/video_frame_extensions.h"

#include <algorithm>

namespace openpico::common {

std::optional<int32_t> ProtoOneofTagForExtension(VideoFrameExtensionType type) noexcept {
  switch (type) {
    case VideoFrameExtensionType::kTimeStatics:
      return 101;
    case VideoFrameExtensionType::kLayerInfo:
      return 102;
    case VideoFrameExtensionType::kDisplayInfo:
      return 103;
    case VideoFrameExtensionType::kAlphaBlend:
      return 104;
    case VideoFrameExtensionType::kPassthroughLayers:
      return 105;
    case VideoFrameExtensionType::kDepth:
      return 106;
    case VideoFrameExtensionType::kExternalOffscreenFrameMetadata:
      return 107;
    case VideoFrameExtensionType::kCodecInfo:
    case VideoFrameExtensionType::kView:
    case VideoFrameExtensionType::kGazePoint2D:
    default:
      return std::nullopt;
  }
}

VideoFrameExtensionList::VideoFrameExtensionList(const VideoFrameExtensionList& other) {
  extensions_.reserve(other.extensions_.size());
  for (const auto& item : other.extensions_) {
    if (item != nullptr) {
      extensions_.push_back(item->Clone());
    }
  }
}

VideoFrameExtensionList& VideoFrameExtensionList::operator=(const VideoFrameExtensionList& other) {
  if (this == &other) {
    return *this;
  }
  VideoFrameExtensionList copy(other);
  extensions_ = std::move(copy.extensions_);
  return *this;
}

void VideoFrameExtensionList::Set(std::unique_ptr<VideoFrameExtension> ext) {
  if (ext == nullptr) {
    return;
  }
  const VideoFrameExtensionType target = ext->ExtensionType();
  for (auto& existing : extensions_) {
    if (existing != nullptr && existing->ExtensionType() == target) {
      existing = std::move(ext);
      return;
    }
  }
  extensions_.push_back(std::move(ext));
}

const VideoFrameExtension* VideoFrameExtensionList::FindRaw(
    VideoFrameExtensionType type) const noexcept {
  for (const auto& item : extensions_) {
    if (item != nullptr && item->ExtensionType() == type) {
      return item.get();
    }
  }
  return nullptr;
}

bool VideoFrameExtensionList::Remove(VideoFrameExtensionType type) noexcept {
  const auto it = std::find_if(extensions_.begin(), extensions_.end(),
                               [type](const std::unique_ptr<VideoFrameExtension>& item) {
                                 return item != nullptr && item->ExtensionType() == type;
                               });
  if (it == extensions_.end()) {
    return false;
  }
  extensions_.erase(it);
  return true;
}

}  // namespace openpico::common
