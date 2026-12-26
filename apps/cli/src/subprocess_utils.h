#pragma once

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>

namespace openpico::cli::detail {

// Waits for child `pid` until `deadline` using non-blocking waitpid(WNOHANG).
// If `already_timed_out` is true or `deadline` expires before the child exits,
// escalates SIGTERM (up to 100 ms grace) -> SIGKILL -> guaranteed reap and returns false.
inline bool WaitChildBounded(pid_t pid, std::chrono::steady_clock::time_point deadline,
                             bool already_timed_out, int* out_status) {
  int status = 0;
  auto try_reap = [&]() -> int {
    while (true) {
      const pid_t w = ::waitpid(pid, &status, WNOHANG);
      if (w < 0 && errno == EINTR) {
        continue;
      }
      if (w == pid) {
        if (out_status != nullptr) {
          *out_status = status;
        }
        return 1;
      }
      if (w < 0) {
        return -1;
      }
      return 0;
    }
  };

  if (!already_timed_out) {
    while (true) {
      const int rc = try_reap();
      if (rc == 1) {
        return true;
      }
      if (rc < 0) {
        return false;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        break;
      }
      const int64_t rem =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      const int sleep_ms = static_cast<int>(std::clamp<int64_t>(rem, 1, 10));
      (void)::poll(nullptr, 0, sleep_ms);
    }
  } else {
    if (try_reap() != 0) {
      return false;
    }
  }

  // Deadline exceeded: send SIGTERM with brief 100 ms grace, then SIGKILL and reap.
  (void)::kill(pid, SIGTERM);
  const auto term_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  while (true) {
    const int rc = try_reap();
    if (rc != 0) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= term_deadline) {
      break;
    }
    const int64_t rem =
        std::chrono::duration_cast<std::chrono::milliseconds>(term_deadline - now).count();
    const int sleep_ms = static_cast<int>(std::clamp<int64_t>(rem, 1, 10));
    (void)::poll(nullptr, 0, sleep_ms);
  }

  (void)::kill(pid, SIGKILL);
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      break;
    }
  }
  if (out_status != nullptr) {
    *out_status = status;
  }
  return false;
}

}  // namespace openpico::cli::detail
