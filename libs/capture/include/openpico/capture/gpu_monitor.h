#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "openpico/capture/pico_connect_core_c_api.h"

namespace openpico::capture {

inline constexpr int64_t kGpuMonitorPollIntervalMs = 1000;

struct GpuMetricsSample {
  bool valid = false;
  std::string gpu_name;
  std::string driver_version;
  double percent_3d = 0.0;
  double percent_encode = 0.0;
  double percent_memory = 0.0;
};

class IGpuMonitorBackend {
 public:
  virtual ~IGpuMonitorBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual bool Initialize() = 0;
  virtual void Shutdown() = 0;
  [[nodiscard]] virtual GpuMetricsSample QueryMetrics() = 0;
};

// Runtime dlopen("libnvidia-ml.so.1") backend for NVIDIA GPUs (zero CUDA build dep).
[[nodiscard]] std::unique_ptr<IGpuMonitorBackend> CreateNvmlGpuMonitorBackend();

// Sysfs /sys/class/drm/card*/device/ backend for AMD/Intel GPUs.
[[nodiscard]] std::unique_ptr<IGpuMonitorBackend> CreateDrmSysfsGpuMonitorBackend();

// Tries NVML first, then DRM sysfs.
[[nodiscard]] std::unique_ptr<IGpuMonitorBackend> CreateBestGpuMonitorBackend();

class MockGpuMonitorBackend final : public IGpuMonitorBackend {
 public:
  explicit MockGpuMonitorBackend(GpuMetricsSample sample = {});
  ~MockGpuMonitorBackend() override = default;

  [[nodiscard]] std::string_view Name() const noexcept override { return "mock"; }
  bool Initialize() override { return true; }
  void Shutdown() override {}
  GpuMetricsSample QueryMetrics() override;
  void SetSample(GpuMetricsSample sample);

 private:
  mutable std::mutex mutex_;
  GpuMetricsSample sample_;
};

// Owns periodic GPU metrics polling and populates C ABI GPUInfo / GPUUtilization structs.
class GpuMonitor {
 public:
  using UtilizationCallback = std::function<void(const GPUUtilization& util)>;

  explicit GpuMonitor(std::unique_ptr<IGpuMonitorBackend> backend);
  ~GpuMonitor();

  GpuMonitor(const GpuMonitor&) = delete;
  GpuMonitor& operator=(const GpuMonitor&) = delete;

  void Start(GPUInfo* out_info, UtilizationCallback on_update,
             int64_t poll_interval_ms = kGpuMonitorPollIntervalMs);
  void Stop();

  [[nodiscard]] GpuMetricsSample SampleOnce();
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

 private:
  void StopLocked();

  std::unique_ptr<IGpuMonitorBackend> backend_;
  std::mutex lifecycle_mutex_;
  mutable std::mutex mutex_;
  UtilizationCallback on_update_;
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  std::atomic<bool> running_{false};
  std::jthread poll_thread_;
};

}  // namespace openpico::capture
