#include "openpico/common/edge_compression.h"

namespace openpico::common {

bool EdgeCompressionConfig::IsValid() const noexcept {
  return compression >= 0.0F && compression < 1.0F;
}

uint64_t EdgeCompressionConfig::CalculateCutVal(uint64_t edge, float compression) noexcept {
  if (!(compression >= 0.0F && compression < 1.0F)) {
    return 0;
  }
  return static_cast<uint64_t>((1.0F - compression) * static_cast<float>(edge));
}

uint64_t EdgeCompressionConfig::CompressedWidth() const noexcept {
  if (!IsValid()) {
    return 0;
  }
  const uint64_t cut = CalculateCutVal(edge_width, compression);
  if (cut > original_width / 2u) {
    return 0;
  }
  return original_width - 2u * cut;
}

uint64_t EdgeCompressionConfig::CompressedHeight() const noexcept {
  if (!IsValid()) {
    return 0;
  }
  const uint64_t cut = CalculateCutVal(edge_height, compression);
  if (cut > original_height / 2u) {
    return 0;
  }
  return original_height - 2u * cut;
}

}  // namespace openpico::common
