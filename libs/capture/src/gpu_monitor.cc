#include "openpico/capture/gpu_monitor.h"

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "openpico/base/log.h"

namespace openpico::capture {
namespace {

// Minimal runtime NVML ABI declarations (loaded dynamically via dlopen("libnvidia-ml.so.1")).
using NvmlReturn = int;
using NvmlDevice = void*;
constexpr NvmlReturn kNvmlSuccess = 0;

struct NvmlUtilization {
  unsigned int gpu;
  unsigned int memory;
};

struct NvmlMemory {
  unsigned long long total;
  unsigned long long free;
  unsigned long long used;
};

using FnNvmlInitV2 = NvmlReturn (*)();
using FnNvmlShutdown = NvmlReturn (*)();
using FnNvmlSystemGetDriverVersion = NvmlReturn (*)(char*, unsigned int);
using FnNvmlDeviceGetCountV2 = NvmlReturn (*)(unsigned int*);
using FnNvmlDeviceGetHandleByIndexV2 = NvmlReturn (*)(unsigned int, NvmlDevice*);
using FnNvmlDeviceGetName = NvmlReturn (*)(NvmlDevice, char*, unsigned int);
using FnNvmlDeviceGetUtilizationRates = NvmlReturn (*)(NvmlDevice, NvmlUtilization*);
using FnNvmlDeviceGetEncoderUtilization = NvmlReturn (*)(NvmlDevice, unsigned int*, unsigned int*);
using FnNvmlDeviceGetMemoryInfo = NvmlReturn (*)(NvmlDevice, NvmlMemory*);

class NvmlGpuMonitorBackend final : public IGpuMonitorBackend {
 public:
  NvmlGpuMonitorBackend() = default;
  ~NvmlGpuMonitorBackend() override { Shutdown(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "nvml"; }

  bool Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return true;

    lib_ = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (lib_ == nullptr) return false;

    init_v2_ = reinterpret_cast<FnNvmlInitV2>(dlsym(lib_, "nvmlInit_v2"));
    shutdown_ = reinterpret_cast<FnNvmlShutdown>(dlsym(lib_, "nvmlShutdown"));
    get_driver_ =
        reinterpret_cast<FnNvmlSystemGetDriverVersion>(dlsym(lib_, "nvmlSystemGetDriverVersion"));
    get_count_ = reinterpret_cast<FnNvmlDeviceGetCountV2>(dlsym(lib_, "nvmlDeviceGetCount_v2"));
    get_handle_ = reinterpret_cast<FnNvmlDeviceGetHandleByIndexV2>(
        dlsym(lib_, "nvmlDeviceGetHandleByIndex_v2"));
    get_name_ = reinterpret_cast<FnNvmlDeviceGetName>(dlsym(lib_, "nvmlDeviceGetName"));
    get_util_ = reinterpret_cast<FnNvmlDeviceGetUtilizationRates>(
        dlsym(lib_, "nvmlDeviceGetUtilizationRates"));
    get_enc_util_ = reinterpret_cast<FnNvmlDeviceGetEncoderUtilization>(
        dlsym(lib_, "nvmlDeviceGetEncoderUtilization"));
    get_mem_info_ =
        reinterpret_cast<FnNvmlDeviceGetMemoryInfo>(dlsym(lib_, "nvmlDeviceGetMemoryInfo"));

    if (init_v2_ == nullptr || shutdown_ == nullptr || get_count_ == nullptr ||
        get_handle_ == nullptr || get_name_ == nullptr) {
      dlclose(lib_);
      lib_ = nullptr;
      return false;
    }

    if (init_v2_() != kNvmlSuccess) {
      dlclose(lib_);
      lib_ = nullptr;
      return false;
    }

    unsigned int count = 0;
    if (get_count_(&count) != kNvmlSuccess || count == 0 ||
        get_handle_(0, &device_) != kNvmlSuccess) {
      shutdown_();
      dlclose(lib_);
      lib_ = nullptr;
      device_ = nullptr;
      return false;
    }

    char name_buf[256] = {};
    if (get_name_(device_, name_buf, sizeof(name_buf)) == kNvmlSuccess) {
      gpu_name_ = name_buf;
    }
    char drv_buf[128] = {};
    if (get_driver_ != nullptr && get_driver_(drv_buf, sizeof(drv_buf)) == kNvmlSuccess) {
      driver_version_ = drv_buf;
    }

    initialized_ = true;
    return true;
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_ && shutdown_ != nullptr) {
      (void)shutdown_();
    }
    initialized_ = false;
    device_ = nullptr;
    if (lib_ != nullptr) {
      dlclose(lib_);
      lib_ = nullptr;
    }
  }

  GpuMetricsSample QueryMetrics() override {
    std::lock_guard<std::mutex> lock(mutex_);
    GpuMetricsSample sample{};
    if (!initialized_ || device_ == nullptr) return sample;

    sample.valid = true;
    sample.gpu_name = gpu_name_;
    sample.driver_version = driver_version_;

    if (get_util_ != nullptr) {
      NvmlUtilization util{};
      if (get_util_(device_, &util) == kNvmlSuccess) {
        sample.percent_3d = static_cast<double>(util.gpu);
        sample.percent_memory = static_cast<double>(util.memory);
      }
    }
    if (get_enc_util_ != nullptr) {
      unsigned int enc_pct = 0;
      unsigned int sampling_us = 0;
      if (get_enc_util_(device_, &enc_pct, &sampling_us) == kNvmlSuccess) {
        sample.percent_encode = static_cast<double>(enc_pct);
      }
    }
    if (get_mem_info_ != nullptr) {
      NvmlMemory mem{};
      if (get_mem_info_(device_, &mem) == kNvmlSuccess && mem.total > 0) {
        sample.percent_memory =
            (static_cast<double>(mem.used) / static_cast<double>(mem.total)) * 100.0;
      }
    }
    return sample;
  }

 private:
  mutable std::mutex mutex_;
  void* lib_ = nullptr;
  bool initialized_ = false;
  NvmlDevice device_ = nullptr;
  std::string gpu_name_;
  std::string driver_version_;
  FnNvmlInitV2 init_v2_ = nullptr;
  FnNvmlShutdown shutdown_ = nullptr;
  FnNvmlSystemGetDriverVersion get_driver_ = nullptr;
  FnNvmlDeviceGetCountV2 get_count_ = nullptr;
  FnNvmlDeviceGetHandleByIndexV2 get_handle_ = nullptr;
  FnNvmlDeviceGetName get_name_ = nullptr;
  FnNvmlDeviceGetUtilizationRates get_util_ = nullptr;
  FnNvmlDeviceGetEncoderUtilization get_enc_util_ = nullptr;
  FnNvmlDeviceGetMemoryInfo get_mem_info_ = nullptr;
};

std::string ReadTrimmedFile(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) return {};
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) {
    line.pop_back();
  }
  return line;
}

uint64_t ReadUint64File(const std::filesystem::path& path) {
  const std::string text = ReadTrimmedFile(path);
  if (text.empty()) return 0;
  try {
    return std::stoull(text);
  } catch (...) {
    return 0;
  }
}

std::string VendorLabel(std::string_view vendor_hex) {
  if (vendor_hex == "0x10de") return "NVIDIA";
  if (vendor_hex == "0x1002") return "AMD";
  if (vendor_hex == "0x8086") return "Intel";
  return std::string(vendor_hex);
}

class DrmSysfsGpuMonitorBackend final : public IGpuMonitorBackend {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "drm-sysfs"; }

  bool Initialize() override {
    std::lock_guard<std::mutex> lock(mutex_);
    card_device_dir_.clear();
    gpu_name_.clear();

    const std::filesystem::path drm_root("/sys/class/drm");
    std::error_code ec;
    if (!std::filesystem::exists(drm_root, ec)) return false;

    std::filesystem::path fallback_dir;
    std::string fallback_name;
    for (const auto& entry : std::filesystem::directory_iterator(drm_root, ec)) {
      const std::string fname = entry.path().filename().string();
      if (!fname.starts_with("card") || fname.find('-') != std::string::npos) continue;
      const auto dev_dir = entry.path() / "device";
      if (!std::filesystem::exists(dev_dir, ec)) continue;

      const std::string vendor = ReadTrimmedFile(dev_dir / "vendor");
      const std::string device = ReadTrimmedFile(dev_dir / "device");
      if (vendor.empty()) continue;
      const std::string label = VendorLabel(vendor) + " GPU (" + vendor + ":" + device + ")";

      if (std::filesystem::exists(dev_dir / "gpu_busy_percent", ec)) {
        card_device_dir_ = dev_dir;
        gpu_name_ = label;
        return true;
      }
      if (fallback_dir.empty()) {
        fallback_dir = dev_dir;
        fallback_name = label;
      }
    }

    if (!fallback_dir.empty()) {
      card_device_dir_ = std::move(fallback_dir);
      gpu_name_ = std::move(fallback_name);
      return true;
    }
    return false;
  }

  void Shutdown() override {}

  GpuMetricsSample QueryMetrics() override {
    std::lock_guard<std::mutex> lock(mutex_);
    GpuMetricsSample sample{};
    if (card_device_dir_.empty()) return sample;
    sample.valid = true;
    sample.gpu_name = gpu_name_;

    sample.percent_3d = static_cast<double>(ReadUint64File(card_device_dir_ / "gpu_busy_percent"));
    const uint64_t vram_total = ReadUint64File(card_device_dir_ / "mem_info_vram_total");
    const uint64_t vram_used = ReadUint64File(card_device_dir_ / "mem_info_vram_used");
    if (vram_total > 0) {
      sample.percent_memory =
          (static_cast<double>(vram_used) / static_cast<double>(vram_total)) * 100.0;
    }
    return sample;
  }

 private:
  mutable std::mutex mutex_;
  std::filesystem::path card_device_dir_;
  std::string gpu_name_;
};

}  // namespace

std::unique_ptr<IGpuMonitorBackend> CreateNvmlGpuMonitorBackend() {
  return std::make_unique<NvmlGpuMonitorBackend>();
}

std::unique_ptr<IGpuMonitorBackend> CreateDrmSysfsGpuMonitorBackend() {
  return std::make_unique<DrmSysfsGpuMonitorBackend>();
}

std::unique_ptr<IGpuMonitorBackend> CreateBestGpuMonitorBackend() {
  if (auto nvml = CreateNvmlGpuMonitorBackend(); nvml->Initialize()) {
    return nvml;
  }
  auto drm = CreateDrmSysfsGpuMonitorBackend();
  (void)drm->Initialize();
  return drm;
}

MockGpuMonitorBackend::MockGpuMonitorBackend(GpuMetricsSample sample)
    : sample_(std::move(sample)) {}

GpuMetricsSample MockGpuMonitorBackend::QueryMetrics() {
  std::lock_guard<std::mutex> lock(mutex_);
  return sample_;
}

void MockGpuMonitorBackend::SetSample(GpuMetricsSample sample) {
  std::lock_guard<std::mutex> lock(mutex_);
  sample_ = std::move(sample);
}

GpuMonitor::GpuMonitor(std::unique_ptr<IGpuMonitorBackend> backend)
    : backend_(backend != nullptr ? std::move(backend) : CreateBestGpuMonitorBackend()) {}

GpuMonitor::~GpuMonitor() {
  Stop();
}

void GpuMonitor::Start(GPUInfo* out_info, UtilizationCallback on_update, int64_t poll_interval_ms) {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  StopLocked();
  if (out_info != nullptr) {
    std::memset(out_info, 0, sizeof(GPUInfo));
  }

  GpuMetricsSample initial{};
  if (backend_ != nullptr) {
    (void)backend_->Initialize();
    initial = backend_->QueryMetrics();
  }

  if (out_info != nullptr && initial.valid) {
    out_info->valid = 1;
    const size_t copy_len = std::min(initial.gpu_name.size(), sizeof(out_info->name) - 1);
    if (copy_len > 0) {
      std::memcpy(out_info->name, initial.gpu_name.data(), copy_len);
    }
    out_info->name[copy_len] = '\0';
    out_info->utilization.percent3d = initial.percent_3d;
    out_info->utilization.percentEncode = initial.percent_encode;
    out_info->utilization.percentMemory = initial.percent_memory;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    on_update_ = std::move(on_update);
  }

  const int64_t interval = poll_interval_ms > 0 ? poll_interval_ms : kGpuMonitorPollIntervalMs;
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
      const auto sample = SampleOnce();
      if (!sample.valid) continue;
      GPUUtilization util{sample.percent_3d, sample.percent_encode, sample.percent_memory};
      UtilizationCallback cb;
      {
        std::lock_guard<std::mutex> l(mutex_);
        cb = on_update_;
      }
      if (cb) cb(util);
    }
  });
}

void GpuMonitor::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  StopLocked();
}

void GpuMonitor::StopLocked() {
  {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    running_.store(false, std::memory_order_release);
  }
  wake_cv_.notify_all();
  if (poll_thread_.joinable()) {
    poll_thread_.request_stop();
    poll_thread_.join();
  }
  if (backend_ != nullptr) {
    backend_->Shutdown();
  }
}

GpuMetricsSample GpuMonitor::SampleOnce() {
  return backend_ != nullptr ? backend_->QueryMetrics() : GpuMetricsSample{};
}

}  // namespace openpico::capture
