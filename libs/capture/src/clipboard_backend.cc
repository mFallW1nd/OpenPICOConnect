#include "openpico/capture/clipboard_backend.h"

#include <chrono>
#include <cstdlib>
#include <utility>

#include "openpico/base/log.h"

#if defined(OPENPICO_HAS_X11)
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#endif

namespace openpico::capture {
namespace {

class LinuxClipboardBackend final : public IClipboardBackend {
 public:
  LinuxClipboardBackend() = default;
  ~LinuxClipboardBackend() override = default;

  [[nodiscard]] std::string_view Name() const noexcept override { return "linux-clipboard"; }

  int64_t GetChangeCount() override {
    std::lock_guard<std::mutex> lock(mutex_);
#if defined(OPENPICO_HAS_X11)
    if (std::getenv("DISPLAY") != nullptr) {
      if (Display* dpy = XOpenDisplay(nullptr); dpy != nullptr) {
        const Atom clip_atom = XInternAtom(dpy, "CLIPBOARD", False);
        const Window owner = XGetSelectionOwner(dpy, clip_atom);
        XCloseDisplay(dpy);
        if (owner != last_x11_owner_) {
          last_x11_owner_ = owner;
          ++change_count_;
        }
      }
    }
#endif
    return change_count_;
  }

  std::optional<ClipboardContent> ReadClipboard() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return cached_;
  }

  bool WriteClipboard(std::string_view mime, std::string_view tag,
                      std::span<const uint8_t> data) override {
    if (mime.empty() || data.size() > kMaxClipboardPayloadBytes) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    cached_ = ClipboardContent{
        .mime = std::string(mime),
        .tag = std::string(tag),
        .data = std::vector<uint8_t>(data.begin(), data.end()),
    };
    ++change_count_;
    return true;
  }

 private:
  mutable std::mutex mutex_;
  int64_t change_count_ = 0;
#if defined(OPENPICO_HAS_X11)
  Window last_x11_owner_ = 0;
#endif
  std::optional<ClipboardContent> cached_;
};

}  // namespace

std::unique_ptr<IClipboardBackend> CreateLinuxClipboardBackend() {
  return std::make_unique<LinuxClipboardBackend>();
}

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
