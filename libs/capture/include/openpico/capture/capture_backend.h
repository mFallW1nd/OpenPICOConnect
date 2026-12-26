#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/common/result.h"

namespace openpico::capture {

// Pure abstract desktop capture backend (Portal/PipeWire, X11 XShm, SyntheticTestCapture).
class ICaptureBackend {
 public:
  using FrameCallback = std::function<void(const CapturedFrame& frame)>;
  using ErrorStoppedCallback = std::function<void(uint64_t object_id)>;
  using SizeChangeCallback =
      std::function<void(double width, double height, uint64_t object_id)>;

  virtual ~ICaptureBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual std::vector<DisplayInfo> EnumerateDisplays() = 0;

  virtual bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                            FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                            SizeChangeCallback on_size_change) = 0;
  virtual void StopCapture(uint64_t object_id) = 0;
  virtual void StopAll() = 0;
  virtual void SetShowCursor(bool show) = 0;
  virtual void RequestPermission(bool reset) = 0;
};

// Concrete Linux capture backend factories.
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreatePortalPipeWireCapture();
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreateX11ShmCapture();
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreateBestCaptureBackend();

// Deterministic synthetic BGRA / VulkanMemoryFd frame generator for CI and unit tests.
class SyntheticTestCapture final : public ICaptureBackend {
 public:
  explicit SyntheticTestCapture(bool use_vulkan_fd_mode = false);
  ~SyntheticTestCapture() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "synthetic"; }
  [[nodiscard]] std::vector<DisplayInfo> EnumerateDisplays() override;

  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override;
  void StopCapture(uint64_t object_id) override;
  void StopAll() override;
  void SetShowCursor(bool show) override;
  void RequestPermission(bool reset) override;

  // Test controls.
  void SetDisplays(std::vector<DisplayInfo> displays);
  void SetCursorStyle(MouseCursorStyle style);
  bool EmitOneFrame(uint64_t object_id, int64_t timestamp_ms = 0);
  void SimulateErrorStop(uint64_t object_id);
  void SimulateSourceSizeChange(uint64_t object_id, double width, double height);
  [[nodiscard]] bool IsCapturing(uint64_t object_id) const;
  [[nodiscard]] bool ShowCursor() const;
  [[nodiscard]] uint32_t PermissionRequestCount() const;
  [[nodiscard]] bool LastPermissionResetFlag() const;

 private:
  struct ActiveStream {
    uint64_t object_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t effective_fps = 65;
    uint32_t ring_index = 0;
    uint64_t frame_counter = 0;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;
  };

  mutable std::mutex mutex_;
  bool use_vulkan_fd_mode_ = false;
  bool show_cursor_ = false;
  uint32_t permission_requests_ = 0;
  bool last_permission_reset_ = false;
  MouseCursorStyle cursor_style_ = MouseCursorStyle::kArrow;
  std::vector<DisplayInfo> displays_;
  std::unordered_map<uint64_t, ActiveStream> active_streams_;
};

// Manages WP-7 §4.5 capture orchestration invariants on top of any ICaptureBackend:
// - 500 ms resize cooldown per display + 220 ms restart coalescing
// - Wake deferral (pending_starts when display temporarily unavailable)
// - < 0.5 px scale-aware size-change suppression
// - fps + 5 headroom calculation
class CaptureSessionController {
 public:
  static constexpr int64_t kResizeCooldownMs = 500;
  static constexpr int64_t kPendingRestartDelayMs = 220;
  static constexpr double kSizeChangeSuppressionEpsilon = 0.5;

  explicit CaptureSessionController(ICaptureBackend* backend);
  explicit CaptureSessionController(std::shared_ptr<ICaptureBackend> backend);
  ~CaptureSessionController();

  CaptureSessionController(const CaptureSessionController&) = delete;
  CaptureSessionController& operator=(const CaptureSessionController&) = delete;

  void SetCallbacks(ICaptureBackend::FrameCallback on_frame,
                    ICaptureBackend::ErrorStoppedCallback on_error_stopped,
                    ICaptureBackend::SizeChangeCallback on_size_change);

  void MarkDisplayAvailable(uint64_t object_id, double scale = 1.0);
  void MarkDisplayUnavailable(uint64_t object_id);
  void NotifyResizeCooldown(uint64_t object_id, int64_t now_ms);

  bool Start(uint64_t object_id, double width, double height, int32_t fps, int64_t now_ms);
  void Stop(uint64_t object_id, int64_t now_ms);
  void StopAll();

  void FlushPendingRestarts(int64_t now_ms);
  void OnSystemWake(int64_t now_ms);
  void HandleReportedSizeChange(uint64_t object_id, double reported_w, double reported_h);

  [[nodiscard]] bool HasPendingRestart(uint64_t object_id) const;
  [[nodiscard]] bool HasPendingStart(uint64_t object_id) const;
  [[nodiscard]] size_t ActiveWorkerCount() const;

 private:
  struct StreamRequest {
    double width = 0.0;
    double height = 0.0;
    int32_t fps = 60;
    bool is_stop = false;
    int64_t ready_at_ms = 0;
  };

  struct ConfiguredStream {
    double width = 0.0;
    double height = 0.0;
    int32_t fps = 60;
    uint64_t generation = 0;
  };

  // Must be called with backend_op_mutex_ held and mutex_ NOT held.
  bool StartImmediateUnderBackendOpLock(uint64_t object_id, double width, double height,
                                        int32_t fps);

  // Serializes blocking backend Start/Stop/StopAll calls; never acquired by backend callbacks.
  std::mutex backend_op_mutex_;
  // Leaf lock protecting controller state and callbacks; never held across backend calls.
  mutable std::mutex mutex_;
  std::shared_ptr<ICaptureBackend> owned_backend_;
  ICaptureBackend* backend_ = nullptr;
  uint64_t next_stream_generation_ = 0;
  ICaptureBackend::FrameCallback on_frame_;
  ICaptureBackend::ErrorStoppedCallback on_error_stopped_;
  ICaptureBackend::SizeChangeCallback on_size_change_;

  std::unordered_map<uint64_t, double> available_display_scale_;
  std::unordered_map<uint64_t, int64_t> resize_cooldown_until_ms_;
  std::unordered_map<uint64_t, StreamRequest> pending_restarts_;
  std::unordered_map<uint64_t, StreamRequest> pending_starts_;
  std::unordered_map<uint64_t, ConfiguredStream> active_configs_;
};

}  // namespace openpico::capture
