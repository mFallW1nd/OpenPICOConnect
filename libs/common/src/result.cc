#include "openpico/common/result.h"

#include <algorithm>

#include <fmt/format.h>

namespace openpico::common {

std::string Result::ClampDescription(std::string_view description) {
  const size_t clamped_len = std::min(description.size(), kMaxResultDescriptionBytes);
  return std::string(description.substr(0, clamped_len));
}

Result::Result(uint8_t domain, uint32_t local_code, std::string_view description)
    : error_code_(Pack(domain, local_code)), description_(ClampDescription(description)) {}

Result::Result(uint32_t packed_code, std::string_view description)
    : error_code_(packed_code), description_(ClampDescription(description)) {}

std::string Result::ToString() const {
  if (description_.empty()) {
    return fmt::format("Result(0x{:08x})", error_code_);
  }
  return fmt::format("Result(0x{:08x}: {})", error_code_, description_);
}

}  // namespace openpico::common
