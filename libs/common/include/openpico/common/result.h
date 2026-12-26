#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace openpico::common {

// Maximum description byte length matching upstream libps_common (strnlen <= 0x7f).
inline constexpr size_t kMaxResultDescriptionBytes = 127;

// Packed 32-bit wire-compatible error result:
//   error_code = (static_cast<uint32_t>(domain) << 24) | (local_code & 0x00FFFFFFu)
// Maps 1:1 to ps_rpc::Result { int32 result_code; string description; }.
class Result {
 public:
  constexpr Result() noexcept = default;
  Result(uint8_t domain, uint32_t local_code, std::string_view description = {});
  explicit Result(uint32_t packed_code, std::string_view description = {});

  static constexpr uint32_t Pack(uint8_t domain, uint32_t local_code) noexcept {
    return (static_cast<uint32_t>(domain) << 24) | (local_code & 0x00FFFFFFu);
  }

  static Result Ok() { return Result(0u, "Success"); }

  // Trivial inline accessors (DESIGN-0001 & PascalCase compatibility).
  [[nodiscard]] bool ok() const noexcept { return error_code_ == 0u; }
  [[nodiscard]] bool IsOk() const noexcept { return error_code_ == 0u; }
  explicit operator bool() const noexcept { return error_code_ == 0u; }

  [[nodiscard]] uint32_t code() const noexcept { return error_code_; }
  [[nodiscard]] uint32_t Code() const noexcept { return error_code_; }

  [[nodiscard]] uint8_t domain() const noexcept {
    return static_cast<uint8_t>((error_code_ >> 24) & 0xFFu);
  }
  [[nodiscard]] uint8_t Domain() const noexcept { return domain(); }

  [[nodiscard]] uint32_t local_code() const noexcept { return error_code_ & 0x00FFFFFFu; }
  [[nodiscard]] uint32_t LocalCode() const noexcept { return local_code(); }

  [[nodiscard]] std::string_view description() const noexcept { return description_; }
  [[nodiscard]] std::string_view Description() const noexcept { return description_; }

  [[nodiscard]] std::string ToString() const;

  friend bool operator==(const Result& lhs, const Result& rhs) noexcept {
    return lhs.error_code_ == rhs.error_code_;
  }
  friend bool operator!=(const Result& lhs, const Result& rhs) noexcept { return !(lhs == rhs); }

 private:
  static std::string ClampDescription(std::string_view description);

  uint32_t error_code_ = 0;
  std::string description_;
};

// Convenience fallible return type across internal OpenPICOConnect C++23 APIs (ADR-0001).
template <typename T>
using StatusOr = std::expected<T, Result>;

}  // namespace openpico::common
