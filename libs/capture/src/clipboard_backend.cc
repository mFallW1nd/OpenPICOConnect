#include "openpico/capture/clipboard_backend.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(OPENPICO_HAS_WAYLAND)
#include <wayland-client.h>
#endif

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::capture {
namespace {

constexpr int kClipboardCmdTimeoutMs = 400;
constexpr int kClipboardWriteTimeoutMs = 1500;
constexpr int64_t kClipboardWriteExitGraceMs = 400;
constexpr int64_t kClipboardWriteGraceMs = 300;
constexpr int64_t kSubprocessSigtermGraceMs = 100;
constexpr int64_t kSubprocessSigkillReapMs = 200;

bool WaitAndReapChild(pid_t pid, int64_t grace_ms, bool force_kill_immediately, int* out_status) {
  int status = 0;
  auto try_reap = [&]() -> int {
    while (true) {
      const pid_t r = ::waitpid(pid, &status, WNOHANG);
      if (r == pid) return 1;
      if (r == 0) return 0;
      if (errno == EINTR) continue;
      return -1;
    }
  };

  if (!force_kill_immediately) {
    // Always probe waitpid(WNOHANG) first so already-exited children incur zero sleep latency.
    const int64_t deadline_ms = base::TimestampMs() + std::max<int64_t>(0, grace_ms);
    while (true) {
      const int rc = try_reap();
      if (rc == 1) {
        if (out_status != nullptr) *out_status = status;
        return true;
      }
      if (rc < 0) return false;
      if (base::TimestampMs() >= deadline_ms) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // Escalate cleanly: SIGTERM -> short grace -> SIGKILL + bounded reap.
    (void)::kill(pid, SIGTERM);
    const int64_t term_deadline_ms = base::TimestampMs() + kSubprocessSigtermGraceMs;
    while (true) {
      const int rc = try_reap();
      if (rc != 0) {
        if (rc == 1 && out_status != nullptr) *out_status = status;
        return false;
      }
      if (base::TimestampMs() >= term_deadline_ms) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  (void)::kill(pid, SIGKILL);
  const int64_t kill_deadline_ms = base::TimestampMs() + kSubprocessSigkillReapMs;
  while (true) {
    const int rc = try_reap();
    if (rc != 0) {
      if (rc == 1 && out_status != nullptr) *out_status = status;
      return false;
    }
    if (base::TimestampMs() >= kill_deadline_ms) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

uint64_t HashBytesFnv1a(std::span<const uint8_t> data) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (const uint8_t b : data) {
    h ^= static_cast<uint64_t>(b);
    h *= 1099511628211ULL;
  }
  return h;
}

bool HasNonEmptyEnv(const char* name) noexcept {
  const char* val = std::getenv(name);
  return val != nullptr && *val != '\0';
}

#if defined(OPENPICO_HAS_WAYLAND)
struct WaylandDataControlProbe {
  bool has_zwlr_data_control = false;
};

void OnWaylandRegistryGlobal(void* data, wl_registry* /*registry*/, uint32_t /*name*/,
                             const char* interface, uint32_t /*version*/) {
  auto* probe = static_cast<WaylandDataControlProbe*>(data);
  if (probe != nullptr && interface != nullptr &&
      std::strcmp(interface, "zwlr_data_control_manager_v1") == 0) {
    probe->has_zwlr_data_control = true;
  }
}

void OnWaylandRegistryGlobalRemove(void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {}

bool ProbeWaylandDataControlSupport() noexcept {
  wl_display* display = wl_display_connect(nullptr);
  if (display == nullptr) return false;

  WaylandDataControlProbe probe{};
  static constexpr wl_registry_listener kRegistryListener = {
      &OnWaylandRegistryGlobal,
      &OnWaylandRegistryGlobalRemove,
  };
  wl_registry* registry = wl_display_get_registry(display);
  if (registry != nullptr) {
    (void)wl_registry_add_listener(registry, &kRegistryListener, &probe);
    (void)wl_display_roundtrip(display);
    wl_registry_destroy(registry);
  }
  wl_display_disconnect(display);
  return probe.has_zwlr_data_control;
}
#else
bool ProbeWaylandDataControlSupport() noexcept {
  return false;
}
#endif

bool CachedHasWaylandDataControl() noexcept {
  static const bool kSupported = ProbeWaylandDataControlSupport();
  return kSupported;
}

bool RunSubprocessRead(const char* const argv[], int timeout_ms, size_t max_bytes,
                       std::vector<uint8_t>* out) {
  if (argv == nullptr || argv[0] == nullptr || out == nullptr) return false;
  int pipe_fd[2] = {-1, -1};
  if (::pipe2(pipe_fd, O_CLOEXEC) != 0) return false;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipe_fd[0]);
    ::close(pipe_fd[1]);
    return false;
  }
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    (void)::dup2(pipe_fd[1], STDOUT_FILENO);
    ::close(pipe_fd[0]);
    ::close(pipe_fd[1]);
    ::execvp(argv[0], const_cast<char* const*>(argv));
    ::_exit(127);
  }

  ::close(pipe_fd[1]);
  const int flags = ::fcntl(pipe_fd[0], F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(pipe_fd[0], F_SETFL, flags | O_NONBLOCK);
  }

  std::vector<uint8_t> buf;
  bool timed_out = false;
  bool overflow = false;
  const int64_t deadline_ms = base::TimestampMs() + timeout_ms;
  uint8_t chunk[4096];

  while (true) {
    const int64_t rem_ms = deadline_ms - base::TimestampMs();
    if (rem_ms <= 0) {
      timed_out = true;
      break;
    }
    pollfd pfd{};
    pfd.fd = pipe_fd[0];
    pfd.events = POLLIN;
    const int prc = ::poll(&pfd, 1, static_cast<int>(rem_ms));
    if (prc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (prc == 0) {
      timed_out = true;
      break;
    }
    const ssize_t n = ::read(pipe_fd[0], chunk, sizeof(chunk));
    if (n > 0) {
      if (buf.size() + static_cast<size_t>(n) > max_bytes) {
        overflow = true;
        break;
      }
      buf.insert(buf.end(), chunk, chunk + n);
    } else if (n == 0) {
      break;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      break;
    }
  }
  ::close(pipe_fd[0]);

  int status = 0;
  const int64_t exit_grace_ms = std::max<int64_t>(50, deadline_ms - base::TimestampMs());
  const bool reaped_cleanly =
      WaitAndReapChild(pid, exit_grace_ms, /*force_kill_immediately=*/timed_out || overflow,
                       &status);
  if (timed_out || overflow || !reaped_cleanly) return false;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return false;
  *out = std::move(buf);
  return true;
}

bool RunSubprocessWrite(const char* const argv[], std::span<const uint8_t> data, int timeout_ms,
                        int64_t exit_grace_ms) {
  if (argv == nullptr || argv[0] == nullptr) return false;
  // Use a Unix stream socketpair so parent writes with MSG_NOSIGNAL (zero SIGPIPE risk).
  int sv[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return false;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(sv[0]);
    ::close(sv[1]);
    return false;
  }
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      // Redirect stdout/stderr to /dev/null so wl-copy/xclip daemonized children do not hold
      // parent FDs open.
      (void)::dup2(devnull, STDOUT_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    (void)::dup2(sv[1], STDIN_FILENO);
    ::close(sv[0]);
    ::close(sv[1]);
    ::execvp(argv[0], const_cast<char* const*>(argv));
    ::_exit(127);
  }

  ::close(sv[1]);
  const int flags = ::fcntl(sv[0], F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
  }

  size_t sent = 0;
  bool write_ok = true;
  const int64_t deadline_ms = base::TimestampMs() + timeout_ms;
  while (sent < data.size()) {
    const int64_t rem_ms = deadline_ms - base::TimestampMs();
    if (rem_ms <= 0) {
      write_ok = false;
      break;
    }
    pollfd pfd{};
    pfd.fd = sv[0];
    pfd.events = POLLOUT;
    const int prc = ::poll(&pfd, 1, static_cast<int>(rem_ms));
    if (prc < 0) {
      if (errno == EINTR) continue;
      write_ok = false;
      break;
    }
    if (prc == 0) {
      write_ok = false;
      break;
    }
    const ssize_t n = ::send(sv[0], data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<size_t>(n);
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      continue;
    } else {
      write_ok = false;
      break;
    }
  }
  (void)::shutdown(sv[0], SHUT_WR);
  ::close(sv[0]);

  int status = 0;
  // Give the child a dedicated post-EOF exit grace window (never sharing the payload transfer
  // deadline), probing waitpid(WNOHANG) first so large 1 MiB writes are never prematurely killed.
  const bool reaped_cleanly =
      WaitAndReapChild(pid, exit_grace_ms, /*force_kill_immediately=*/!write_ok, &status);
  return write_ok && reaped_cleanly && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

class LinuxClipboardBackend final : public IClipboardBackend {
 public:
  LinuxClipboardBackend() = default;
  ~LinuxClipboardBackend() override = default;

  [[nodiscard]] std::string_view Name() const noexcept override { return "linux-clipboard"; }

  int64_t GetChangeCount() override {
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshFromOsLocked();
    return change_count_;
  }

  std::optional<ClipboardContent> ReadClipboard() override {
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshFromOsLocked();
    return cached_;
  }

  bool WriteClipboard(std::string_view mime, std::string_view tag,
                      std::span<const uint8_t> data) override {
    if (mime.empty() || data.size() > kMaxClipboardPayloadBytes) return false;
    std::lock_guard<std::mutex> lock(mutex_);

    const std::string mime_str(mime);
    const bool has_wayland = HasNonEmptyEnv("WAYLAND_DISPLAY");
    const bool has_x11 = HasNonEmptyEnv("DISPLAY");
    const bool has_data_control = has_wayland && CachedHasWaylandDataControl();
    const detail::ClipboardTransportMode mode =
        detail::SelectClipboardTransportMode(has_wayland, has_data_control, has_x11);

    bool os_attempted = false;
    bool os_ok = true;
    if (mode == detail::ClipboardTransportMode::kWaylandDataControl) {
      os_attempted = true;
      const char* const argv[] = {"wl-copy", "--type", mime_str.c_str(), nullptr};
      os_ok = RunSubprocessWrite(argv, data, kClipboardWriteTimeoutMs, kClipboardWriteExitGraceMs);
    } else if (mode == detail::ClipboardTransportMode::kX11) {
      os_attempted = true;
      const char* const argv_xclip_utf8[] = {"xclip", "-i", "-selection", "clipboard", "-t",
                                             "UTF8_STRING", nullptr};
      os_ok = RunSubprocessWrite(argv_xclip_utf8, data, kClipboardWriteTimeoutMs,
                                 kClipboardWriteExitGraceMs);
      if (!os_ok) {
        const char* const argv_xclip[] = {"xclip", "-i", "-selection", "clipboard", nullptr};
        os_ok = RunSubprocessWrite(argv_xclip, data, kClipboardWriteTimeoutMs,
                                   kClipboardWriteExitGraceMs);
      }
      if (!os_ok) {
        const char* const argv_xsel[] = {"xsel", "--clipboard", "--input", nullptr};
        os_ok = RunSubprocessWrite(argv_xsel, data, kClipboardWriteTimeoutMs,
                                   kClipboardWriteExitGraceMs);
      }
    } else if (has_wayland && !logged_no_focus_safe_warn_) {
      logged_no_focus_safe_warn_ = true;
      OPENPICO_LOG_WARN(
          "LinuxClipboardBackend: Wayland compositor lacks zwlr_data_control_manager_v1 and "
          "XWayland DISPLAY is unavailable; skipping OS clipboard sync to avoid stealing keyboard "
          "and IME focus");
    }
    if (os_attempted && !os_ok && !logged_write_warn_) {
      logged_write_warn_ = true;
      OPENPICO_LOG_WARN(
          "LinuxClipboardBackend: OS clipboard write failed (ensure xclip/xsel or wl-clipboard "
          "is installed)");
    }

    cached_ = ClipboardContent{
        .mime = mime_str,
        .tag = std::string(tag),
        .data = std::vector<uint8_t>(data.begin(), data.end()),
    };
    has_os_hash_ = true;
    last_os_hash_ = HashBytesFnv1a(data);
    last_os_size_ = data.size();
    last_write_ms_ = base::TimestampMs();
    ++change_count_;
    return true;
  }

 private:
  void RefreshFromOsLocked() {
    const bool has_wayland = HasNonEmptyEnv("WAYLAND_DISPLAY");
    const bool has_x11 = HasNonEmptyEnv("DISPLAY");
    if (!has_wayland && !has_x11) return;

    const bool has_data_control = has_wayland && CachedHasWaylandDataControl();
    const detail::ClipboardTransportMode mode =
        detail::SelectClipboardTransportMode(has_wayland, has_data_control, has_x11);
    if (mode == detail::ClipboardTransportMode::kNone) {
      if (has_wayland && !logged_no_focus_safe_warn_) {
        logged_no_focus_safe_warn_ = true;
        OPENPICO_LOG_WARN(
            "LinuxClipboardBackend: Wayland compositor lacks zwlr_data_control_manager_v1 and "
            "XWayland DISPLAY is unavailable; skipping background clipboard polling to avoid "
            "stealing keyboard and IME focus");
      }
      return;
    }

    // Brief grace window after WriteClipboard so xclip/wl-copy finishes claiming selection.
    const int64_t now_ms = base::TimestampMs();
    if (last_write_ms_ > 0 && (now_ms - last_write_ms_) < kClipboardWriteGraceMs) {
      return;
    }

    std::vector<uint8_t> bytes;
    bool ok = false;
    if (mode == detail::ClipboardTransportMode::kWaylandDataControl) {
      const char* const argv_utf8[] = {"wl-paste", "--no-newline", "--type",
                                       "text/plain;charset=utf-8", nullptr};
      ok = RunSubprocessRead(argv_utf8, kClipboardCmdTimeoutMs, kMaxClipboardPayloadBytes, &bytes);
      if (!ok) {
        const char* const argv_plain[] = {"wl-paste", "--no-newline", nullptr};
        ok = RunSubprocessRead(argv_plain, kClipboardCmdTimeoutMs, kMaxClipboardPayloadBytes,
                               &bytes);
      }
    } else if (mode == detail::ClipboardTransportMode::kX11) {
      const char* const argv_xclip_utf8[] = {"xclip", "-o", "-selection", "clipboard", "-t",
                                             "UTF8_STRING", nullptr};
      ok = RunSubprocessRead(argv_xclip_utf8, kClipboardCmdTimeoutMs, kMaxClipboardPayloadBytes,
                             &bytes);
      if (!ok) {
        const char* const argv_xclip[] = {"xclip", "-o", "-selection", "clipboard", nullptr};
        ok = RunSubprocessRead(argv_xclip, kClipboardCmdTimeoutMs, kMaxClipboardPayloadBytes,
                               &bytes);
      }
      if (!ok) {
        const char* const argv_xsel[] = {"xsel", "--clipboard", "--output", nullptr};
        ok = RunSubprocessRead(argv_xsel, kClipboardCmdTimeoutMs, kMaxClipboardPayloadBytes,
                               &bytes);
      }
    }
    if (!ok) return;

    const uint64_t h = HashBytesFnv1a(bytes);
    if (!has_os_hash_ || h != last_os_hash_ || bytes.size() != last_os_size_) {
      has_os_hash_ = true;
      last_os_hash_ = h;
      last_os_size_ = bytes.size();
      cached_ = ClipboardContent{
          .mime = "text/plain",
          .tag = {},
          .data = std::move(bytes),
      };
      ++change_count_;
    }
  }

  mutable std::mutex mutex_;
  int64_t change_count_ = 0;
  bool has_os_hash_ = false;
  uint64_t last_os_hash_ = 0;
  size_t last_os_size_ = 0;
  int64_t last_write_ms_ = 0;
  bool logged_write_warn_ = false;
  bool logged_no_focus_safe_warn_ = false;
  std::optional<ClipboardContent> cached_;
};

}  // namespace

std::unique_ptr<IClipboardBackend> CreateLinuxClipboardBackend() {
  return std::make_unique<LinuxClipboardBackend>();
}

namespace detail {

ClipboardTransportMode SelectClipboardTransportMode(bool has_wayland,
                                                    bool has_wayland_data_control,
                                                    bool has_x11_display) noexcept {
  if (has_wayland && has_wayland_data_control) {
    return ClipboardTransportMode::kWaylandDataControl;
  }
  if (has_x11_display) {
    return ClipboardTransportMode::kX11;
  }
  return ClipboardTransportMode::kNone;
}

bool RunClipboardSubprocessRead(const char* const argv[], int timeout_ms, size_t max_bytes,
                                std::vector<uint8_t>* out) {
  return RunSubprocessRead(argv, timeout_ms, max_bytes, out);
}

bool RunClipboardSubprocessWrite(const char* const argv[], std::span<const uint8_t> data,
                                 int timeout_ms, int64_t exit_grace_ms) {
  return RunSubprocessWrite(argv, data, timeout_ms, exit_grace_ms);
}

}  // namespace detail

int64_t MockClipboardBackend::GetChangeCount() {
  std::lock_guard<std::mutex> lock(mutex_);
  return change_count_;
}

std::optional<ClipboardContent> MockClipboardBackend::ReadClipboard() {
  std::lock_guard<std::mutex> lock(mutex_);
  return content_;
}

bool MockClipboardBackend::WriteClipboard(std::string_view mime, std::string_view tag,
                                          std::span<const uint8_t> data) {
  if (mime.empty() || data.size() > kMaxClipboardPayloadBytes) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  content_ = ClipboardContent{
      .mime = std::string(mime),
      .tag = std::string(tag),
      .data = std::vector<uint8_t>(data.begin(), data.end()),
  };
  ++change_count_;
  return true;
}

void MockClipboardBackend::SetHostContent(std::string mime, std::vector<uint8_t> data,
                                          std::string tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  content_ = ClipboardContent{std::move(mime), std::move(tag), std::move(data)};
  ++change_count_;
}

ClipboardMonitor::ClipboardMonitor(std::unique_ptr<IClipboardBackend> backend)
    : backend_(backend != nullptr ? std::move(backend) : CreateLinuxClipboardBackend()) {}

ClipboardMonitor::~ClipboardMonitor() {
  Stop();
}

void ClipboardMonitor::Start(LocalChangedCallback on_local_change, int64_t poll_interval_ms) {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  StopLocked();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    on_local_change_ = std::move(on_local_change);
    if (backend_ != nullptr) {
      last_seen_change_count_ = backend_->GetChangeCount();
    }
  }
  const int64_t interval = poll_interval_ms > 0 ? poll_interval_ms : kClipboardPollIntervalMs;
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    running_.store(true, std::memory_order_release);
  }
  poll_thread_ = std::jthread([this, interval](std::stop_token st) {
    while (!st.stop_requested() && running_.load(std::memory_order_acquire)) {
      {
        std::unique_lock<std::mutex> lock(wake_mutex_);
        wake_cv_.wait_for(lock, std::chrono::milliseconds(interval), [this, &st]() {
          return st.stop_requested() || !running_.load(std::memory_order_acquire);
        });
      }
      if (st.stop_requested() || !running_.load(std::memory_order_acquire)) break;
      PollOnce();
    }
  });
}

void ClipboardMonitor::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  StopLocked();
}

void ClipboardMonitor::StopLocked() {
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    running_.store(false, std::memory_order_release);
  }
  wake_cv_.notify_all();
  if (poll_thread_.joinable()) {
    poll_thread_.request_stop();
    poll_thread_.join();
  }
}

void ClipboardMonitor::PollOnce() {
  LocalChangedCallback cb;
  std::optional<ClipboardContent> to_emit;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (backend_ == nullptr) return;
    const int64_t count = backend_->GetChangeCount();
    if (count == last_seen_change_count_) return;
    last_seen_change_count_ = count;

    auto content = backend_->ReadClipboard();
    if (!content.has_value()) return;
    if (content->mime.empty() || content->data.size() > kMaxClipboardPayloadBytes) {
      OPENPICO_LOG_WARN("Clipboard payload skipped (mime='{}', size={} > {} limit)", content->mime,
                        content->data.size(), kMaxClipboardPayloadBytes);
      return;
    }

    // Echo-suppression guard (matches WP-8 'ou' guard): do not re-broadcast remote clipboard
    // content that we just wrote locally.
    if (suppressed_remote_content_.has_value() &&
        suppressed_remote_content_->mime == content->mime &&
        suppressed_remote_content_->data == content->data) {
      suppressed_remote_content_.reset();
      return;
    }

    cb = on_local_change_;
    to_emit = std::move(content);
  }

  if (cb && to_emit.has_value()) {
    cb(to_emit->mime, to_emit->tag, to_emit->data);
  }
}

int64_t ClipboardMonitor::GetChangeCount() {
  std::lock_guard<std::mutex> lock(mutex_);
  return backend_ != nullptr ? backend_->GetChangeCount() : 0;
}

bool ClipboardMonitor::ApplyRemoteClipboard(std::string_view mime, std::string_view tag,
                                            std::span<const uint8_t> data) {
  if (mime.empty() || data.size() > kMaxClipboardPayloadBytes) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ == nullptr) return false;
  suppressed_remote_content_ = ClipboardContent{
      .mime = std::string(mime),
      .tag = std::string(tag),
      .data = std::vector<uint8_t>(data.begin(), data.end()),
  };
  const bool ok = backend_->WriteClipboard(mime, tag, data);
  if (ok) {
    last_seen_change_count_ = backend_->GetChangeCount();
  }
  return ok;
}

}  // namespace openpico::capture
