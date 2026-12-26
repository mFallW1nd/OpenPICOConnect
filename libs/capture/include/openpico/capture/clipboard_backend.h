#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace openpico::capture {

inline constexpr size_t kMaxClipboardPayloadBytes = 1024u * 1024u;  // 1 MiB (ADR-0004)
inline constexpr int64_t kClipboardPollIntervalMs = 1000;           // 1,000 ms (ADR-0004)

struct ClipboardContent {
  std::string mime;
  std::string tag;
  std::vector<uint8_t> data;

  friend bool operator==(const ClipboardContent&, const ClipboardContent&) = default;
};

class IClipboardBackend {
 public:
  virtual ~IClipboardBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual int64_t GetChangeCount() = 0;
  [[nodiscard]] virtual std::optional<ClipboardContent> ReadClipboard() = 0;
  virtual bool WriteClipboard(std::string_view mime, std::string_view tag,
                              std::span<const uint8_t> data) = 0;
};

[[nodiscard]] std::unique_ptr<IClipboardBackend> CreateLinuxClipboardBackend();

namespace detail {

enum class ClipboardTransportMode : uint8_t {
  kNone = 0,
  kWaylandDataControl = 1,
  kX11 = 2,
};

// Selects a focus-safe OS clipboard transport. Never selects wl-clipboard on Wayland compositors
// lacking zwlr_data_control_manager_v1 (such as GNOME Mutter), because wl-paste/wl-copy create
// transient xdg_toplevel windows that steal keyboard focus and force IME preedit commits.
[[nodiscard]] ClipboardTransportMode SelectClipboardTransportMode(
    bool has_wayland, bool has_wayland_data_control, bool has_x11_display) noexcept;

[[nodiscard]] bool RunClipboardSubprocessRead(const char* const argv[], int timeout_ms,
                                              size_t max_bytes, std::vector<uint8_t>* out);
[[nodiscard]] bool RunClipboardSubprocessWrite(const char* const argv[],
                                               std::span<const uint8_t> data, int timeout_ms,
                                               int64_t exit_grace_ms = 400);

}  // namespace detail

class MockClipboardBackend final : public IClipboardBackend {
 public:
  MockClipboardBackend() = default;
  ~MockClipboardBackend() override = default;

  [[nodiscard]] std::string_view Name() const noexcept override { return "mock"; }
  [[nodiscard]] int64_t GetChangeCount() override;
  [[nodiscard]] std::optional<ClipboardContent> ReadClipboard() override;
  bool WriteClipboard(std::string_view mime, std::string_view tag,
                      std::span<const uint8_t> data) override;

  // Simulates external user copy on host desktop.
  void SetHostContent(std::string mime, std::vector<uint8_t> data, std::string tag = {});

 private:
  mutable std::mutex mutex_;
  int64_t change_count_ = 0;
  std::optional<ClipboardContent> content_;
};

// Polls local clipboard every 1,000 ms with 1 MiB cap and echo suppression (ADR-0004 §4.2).
class ClipboardMonitor {
 public:
  using LocalChangedCallback =
      std::function<void(std::string_view mime, std::string_view tag, std::span<const uint8_t>)>;

  explicit ClipboardMonitor(std::unique_ptr<IClipboardBackend> backend);
  ~ClipboardMonitor();

  ClipboardMonitor(const ClipboardMonitor&) = delete;
  ClipboardMonitor& operator=(const ClipboardMonitor&) = delete;

  void Start(LocalChangedCallback on_local_change,
             int64_t poll_interval_ms = kClipboardPollIntervalMs);
  void Stop();

  // Synchronous single poll step (exposed for deterministic tests).
  void PollOnce();

  [[nodiscard]] int64_t GetChangeCount();

  // Applies remote clipboard from HMD to host while arming echo-suppression guard.
  bool ApplyRemoteClipboard(std::string_view mime, std::string_view tag,
                            std::span<const uint8_t> data);

 private:
  void StopLocked();

  std::unique_ptr<IClipboardBackend> backend_;
  std::mutex lifecycle_mutex_;
  mutable std::mutex mutex_;
  LocalChangedCallback on_local_change_;
  int64_t last_seen_change_count_ = -1;
  std::optional<ClipboardContent> suppressed_remote_content_;
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  std::atomic<bool> running_{false};
  std::jthread poll_thread_;
};

}  // namespace openpico::capture
