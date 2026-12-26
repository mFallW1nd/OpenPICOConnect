#pragma once

#include <chrono>
#include <cstdint>

namespace openpico::base {

// Monotonic steady_clock timestamps matching upstream ps_base::TimeUtil (WP-3 PIT-WIRE-08).
[[nodiscard]] inline int64_t TimestampUs() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

[[nodiscard]] inline int64_t TimestampMs() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

struct TimeUtil {
  [[nodiscard]] static int64_t MonotonicTimestampUs() noexcept { return TimestampUs(); }
  [[nodiscard]] static int64_t MonotonicTimestampMs() noexcept { return TimestampMs(); }
  [[nodiscard]] static int64_t TimestampUs() noexcept { return ::openpico::base::TimestampUs(); }
  [[nodiscard]] static int64_t TimestampMs() noexcept { return ::openpico::base::TimestampMs(); }
};

}  // namespace openpico::base
