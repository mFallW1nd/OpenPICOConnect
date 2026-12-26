#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/video_frame_extensions.h"

namespace openpico::common {

// Platform graphics surface handle (WP-1 §4.2: default type = kInvalid (-1)).
struct GraphicsImage {
  GraphicsImageType type = GraphicsImageType::kInvalid;
  uint64_t handle = 0;

  friend bool operator==(const GraphicsImage&, const GraphicsImage&) noexcept = default;
};

// Domain video frame carrying surface handle and/or encoded bitstream + extensions.
struct VideoFrame {
  GraphicsImage image{};
  std::vector<std::byte> data;
  int64_t timestamp_ms = 0;
  uint32_t frame_index = 0;
  VideoFrameExtensionList extensions;
};

}  // namespace openpico::common
