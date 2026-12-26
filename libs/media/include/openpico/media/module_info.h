#pragma once

#include <string_view>

namespace openpico::media {

// Umbrella module helper preserved for downstream targets.
inline constexpr std::string_view ModuleName() noexcept {
  return "openpico_media";
}

}  // namespace openpico::media
