#pragma once

#include <string_view>

namespace openpico::protocol {

// Umbrella module helper preserved for downstream targets.
inline constexpr std::string_view ModuleName() noexcept {
  return "openpico_protocol";
}

}  // namespace openpico::protocol
