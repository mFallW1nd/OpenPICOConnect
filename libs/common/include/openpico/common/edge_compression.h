#pragma once

#include <cstdint>

namespace openpico::common {

// Exact AADT edge compression config verified in libps_common (0x061d0..0x066b8, sizeof 36 B).
struct EdgeCompressionConfig {
  uint64_t original_width = 0;
  uint64_t original_height = 0;
  uint64_t edge_width = 0;
  uint64_t edge_height = 0;
  float compression = 0.0F;

  // Upstream requires 0.0f <= compression < 1.0f.
  [[nodiscard]] bool IsValid() const noexcept;

  // Exact upstream formula: static_cast<uint64_t>((1.0f - compression) * static_cast<float>(edge))
  [[nodiscard]] static uint64_t CalculateCutVal(uint64_t edge, float compression) noexcept;

  // Returns original - 2 * CalculateCutVal(edge, compression), or 0 if invalid/underflow.
  [[nodiscard]] uint64_t CompressedWidth() const noexcept;
  [[nodiscard]] uint64_t CompressedHeight() const noexcept;

  friend bool operator==(const EdgeCompressionConfig&,
                         const EdgeCompressionConfig&) noexcept = default;
};

}  // namespace openpico::common
