#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/system_info.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/common/enums.h"

#if defined(__SANITIZE_THREAD__)
extern "C" const char* __tsan_default_suppressions() {
  // Uninstrumented system Mesa VA-API driver (radeonsi_drv_video.so) reuses stack barriers
  // across internal shader-compiler threads during vaInitialize()/vaTerminate().
  return "called_from_lib:radeonsi_drv_video.so\n";
}
#endif

namespace openpico::capture {
namespace {

bool RectsStrictlyOverlap(const DisplayOrigin& a, const DisplayOrigin& b) noexcept {
  return (a.x + a.width > b.x + 1e-6) && (b.x + b.width > a.x + 1e-6) &&
         (a.y + a.height > b.y + 1e-6) && (b.y + b.height > a.y + 1e-6);
}

TEST(VirtualDisplayTest, MaxThreeVirtualDisplaysHiDpiModesAndPrivacy) {
  VirtualDisplayManager mgr(CreateHeadlessVirtualDisplayBackend());

  DisplayInfo phys{};
  phys.type = DisplayType::kPhysical;
  phys.primary = true;
  phys.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  phys.name = "Primary 144Hz Monitor";
  phys.refresh_rate = 144;
  phys.supported_resolutions = {
      DisplayModeInfo{1920.0, 1080.0, true, 1.0},
      DisplayModeInfo{2560.0, 1440.0, false, 1.0},
  };
  mgr.UpdatePhysicalDisplays({phys});

  // Add up to 3 virtual displays -> 4th must fail with kInvalidDisplayId.
  const uint64_t vd0 = mgr.AddVirtualDisplay(120, 10);
  const uint64_t vd1 = mgr.AddVirtualDisplay(90, 11);
  const uint64_t vd2 = mgr.AddVirtualDisplay(72, 12);
  const uint64_t vd3 = mgr.AddVirtualDisplay(60, 13);

  EXPECT_NE(vd0, kInvalidDisplayId);
  EXPECT_NE(vd1, kInvalidDisplayId);
  EXPECT_NE(vd2, kInvalidDisplayId);
  EXPECT_EQ(vd3, kInvalidDisplayId);
  EXPECT_EQ(mgr.VirtualDisplayCount(), 3u);

  const auto objs = mgr.BuildCaptureObjects();
  ASSERT_EQ(objs.size(), 4u);
  // Physical display refresh rate capped at 90 Hz; virtual displays uncapped (120 Hz preserved!).
  EXPECT_EQ(objs[0].refreshRate, 90u);
  EXPECT_EQ(objs[1].type, static_cast<int32_t>(DisplayType::kVirtual));
  EXPECT_STREQ(objs[1].name, "PICO Streaming Display 0");
  EXPECT_EQ(objs[1].refreshRate, 120u);
  EXPECT_DOUBLE_EQ(objs[1].supportedResolutions[0].width, 1280.0);
  EXPECT_DOUBLE_EQ(objs[1].supportedResolutions[0].scale, 2.0);
  EXPECT_DOUBLE_EQ(objs[1].supportedResolutions[3].width, 1920.0);
  EXPECT_DOUBLE_EQ(objs[1].supportedResolutions[3].height, 1080.0);

  // Privacy: state==2 (close/mirror) MUST be rejected on primary, accepted on secondary!
  EXPECT_FALSE(mgr.SetPrivacyForDisplay(phys.id, PrivacyState::kCloseMirror));
  EXPECT_TRUE(mgr.SetPrivacyForDisplay(phys.id, PrivacyState::kBlank));
  EXPECT_TRUE(mgr.SetPrivacyForDisplay(vd0, PrivacyState::kCloseMirror));
  EXPECT_EQ(mgr.GetPrivacyState(vd0), PrivacyState::kCloseMirror);
  mgr.RestoreAllPrivacy();
  EXPECT_EQ(mgr.GetPrivacyState(phys.id), PrivacyState::kOff);
  EXPECT_EQ(mgr.GetPrivacyState(vd0), PrivacyState::kOff);

  // Remove vd1 and verify slot 1 is reusable.
  EXPECT_TRUE(mgr.RemoveVirtualDisplay(vd1));
  EXPECT_EQ(mgr.VirtualDisplayCount(), 2u);
  const uint64_t vd_reused = mgr.AddVirtualDisplay(90, 14);
  EXPECT_NE(vd_reused, kInvalidDisplayId);
  EXPECT_EQ(mgr.VirtualDisplayCount(), 3u);

  // Display classification helpers.
  EXPECT_TRUE(IsPicoVirtualDisplayName("PICO Streaming Display 0"));
  EXPECT_FALSE(IsPicoVirtualDisplayName("Generic Display"));
  EXPECT_TRUE(IsPicoPhysicalDisplayName("Lontium HDMI Display"));
  EXPECT_TRUE(IsPicoPhysicalDisplayName("PICO Display 4K"));
}

TEST(VirtualDisplayTest, NormalizeDisplaysArrangeHorizontallyAndSetOriginFix) {
  // Overlapping 3-monitor layout must normalize with primary at (0,0) and zero overlaps.
  const std::vector<DisplayOrigin> current = {
      {1, 0.0, 0.0, 1920.0, 1080.0},
      {2, 1920.0, 0.0, 1280.0, 720.0},
      {3, 3200.0, 0.0, 1600.0, 900.0},
  };
  std::vector<DisplayOrigin> target = {
      {1, 50.0, 50.0, 1920.0, 1080.0},    // shifted primary
      {2, 500.0, 100.0, 1280.0, 720.0},   // overlaps primary!
      {3, 5000.0, 100.0, 1600.0, 900.0},  // detached far right!
  };
  ASSERT_TRUE(NormalizeDisplays(current, &target, 1.0, 1.0));
  EXPECT_DOUBLE_EQ(target[0].x, 0.0);
  EXPECT_DOUBLE_EQ(target[0].y, 0.0);
  for (size_t i = 0; i < target.size(); ++i) {
    for (size_t j = i + 1; j < target.size(); ++j) {
      EXPECT_FALSE(RectsStrictlyOverlap(target[i], target[j]))
          << "Displays " << i << " and " << j << " overlap after NormalizeDisplays";
    }
  }

  // ArrangeDisplaysHorizontally accepts 1..4, rejects 0 and 5.
  DisplayOrigin five[5] = {};
  EXPECT_FALSE(ArrangeDisplaysHorizontallyGeometry(five, 0));
  EXPECT_FALSE(ArrangeDisplaysHorizontallyGeometry(five, 5));

  DisplayOrigin pair[2] = {
      {10, 2000.0, 10.0, 1280.0, 720.0},
      {11, 100.0, 20.0, 1920.0, 1080.0},
  };
  ASSERT_TRUE(ArrangeDisplaysHorizontallyGeometry(pair, 2));
  EXPECT_DOUBLE_EQ(pair[1].x, 0.0);
  EXPECT_DOUBLE_EQ(pair[0].x, 1920.0);

  // SetOriginForDisplay returns actual boolean true on success (fixing upstream always-false bug!).
  VirtualDisplayManager mgr(CreateHeadlessVirtualDisplayBackend());
  DisplayInfo d0{};
  d0.id = 1;
  d0.primary = true;
  d0.supported_resolutions = {{1920.0, 1080.0, true, 1.0}};
  DisplayInfo d1{};
  d1.id = 2;
  d1.supported_resolutions = {{1280.0, 720.0, true, 1.0}};
  mgr.UpdatePhysicalDisplays({d0, d1});

  const DisplayOrigin req[2] = {
      {1, 0.0, 0.0, 1920.0, 1080.0},
      {2, 1920.0, 0.0, 1280.0, 720.0},
  };
  EXPECT_TRUE(mgr.SetOriginForDisplay(req, 2));
  EXPECT_FALSE(mgr.SetOriginForDisplay(nullptr, 2));

  // EnsureActiveResolution 0.001 epsilon check.
  std::vector<DisplayModeInfo> modes = {{1920.0, 1080.0, true, 1.0}};
  EXPECT_EQ(EnsureActiveResolution(modes, 1920.0005, 1080.0, 1.0), 0u);
  EXPECT_EQ(modes.size(), 1u);
  EXPECT_EQ(EnsureActiveResolution(modes, 2560.0, 1440.0, 1.0), 1u);
  EXPECT_EQ(modes.size(), 2u);
}

TEST(CapturePipelineTest, SyntheticFrameRingDebounceWakeAndJitterFilter) {
  SyntheticTestCapture cap(/*use_vulkan_fd_mode=*/false);
  CaptureSessionController ctrl(&cap);

  std::vector<CapturedFrame> frames;
  std::vector<uint64_t> stopped;
  std::vector<std::pair<double, double>> size_changes;

  ctrl.SetCallbacks([&](const CapturedFrame& f) { frames.push_back(f); },
                    [&](uint64_t id) { stopped.push_back(id); },
                    [&](double w, double h, uint64_t) { size_changes.emplace_back(w, h); });

  const uint64_t did = cap.EnumerateDisplays()[0].id;
  // Wake deferral: Start when display unavailable parks in pending_starts & returns true.
  EXPECT_TRUE(ctrl.Start(did, 1280.0, 720.0, 60, 100));
  EXPECT_TRUE(ctrl.HasPendingStart(did));
  EXPECT_FALSE(cap.IsCapturing(did));

  // Mark available + OnSystemWake -> starts immediately!
  ctrl.MarkDisplayAvailable(did, 1.0);
  ctrl.OnSystemWake(200);
  EXPECT_FALSE(ctrl.HasPendingStart(did));
  EXPECT_TRUE(cap.IsCapturing(did));

  // Emit 8 frames and verify 7-slot ring wrap (0..6 -> 0) and non-empty BGRA pixels.
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(cap.EmitOneFrame(did, 1000 + i * 16));
  }
  ASSERT_EQ(frames.size(), 8u);
  EXPECT_EQ(frames[0].ring_slot, 0u);
  EXPECT_EQ(frames[6].ring_slot, 6u);
  EXPECT_EQ(frames[7].ring_slot, 0u);
  // CPU-only BGRA frames must use kInvalid (handle=0), never kVulkanMemoryFd with handle=0.
  EXPECT_EQ(frames[0].image.type, common::GraphicsImageType::kInvalid);
  EXPECT_EQ(frames[0].image.handle, 0u);
  EXPECT_EQ(frames[0].bgra_pixels.size(), 1280u * 720u * 4u);

  // Vulkan DMA-BUF fd mode emits kVulkanMemoryFd with valid non-zero handle and empty CPU pixels.
  SyntheticTestCapture vk_cap(/*use_vulkan_fd_mode=*/true);
  CaptureSessionController vk_ctrl(&vk_cap);
  std::vector<CapturedFrame> vk_frames;
  vk_ctrl.SetCallbacks([&](const CapturedFrame& f) { vk_frames.push_back(f); }, nullptr, nullptr);
  const uint64_t vk_did = vk_cap.EnumerateDisplays()[0].id;
  vk_ctrl.MarkDisplayAvailable(vk_did, 1.0);
  ASSERT_TRUE(vk_ctrl.Start(vk_did, 1280.0, 720.0, 60, 100));
  ASSERT_TRUE(vk_cap.EmitOneFrame(vk_did, 200));
  ASSERT_EQ(vk_frames.size(), 1u);
  EXPECT_EQ(vk_frames[0].image.type, common::GraphicsImageType::kVulkanMemoryFd);
  EXPECT_GE(vk_frames[0].image.handle, 1000u);
  EXPECT_TRUE(vk_frames[0].bgra_pixels.empty());

  // < 0.5 px scale-aware size-change suppression.
  cap.SimulateSourceSizeChange(did, 1280.2, 720.1);
  EXPECT_TRUE(size_changes.empty());
  cap.SimulateSourceSizeChange(did, 1920.0, 1080.0);
  ASSERT_EQ(size_changes.size(), 1u);

  // 500 ms resize cooldown coalesces restart by 220 ms.
  ctrl.NotifyResizeCooldown(did, 2000);
  EXPECT_TRUE(ctrl.Start(did, 1920.0, 1080.0, 90, 2100));
  EXPECT_TRUE(ctrl.HasPendingRestart(did));
  ctrl.FlushPendingRestarts(2319);
  EXPECT_TRUE(ctrl.HasPendingRestart(did));
  ctrl.FlushPendingRestarts(2320);
  EXPECT_FALSE(ctrl.HasPendingRestart(did));

  // Error stop propagation.
  cap.SimulateErrorStop(did);
  ASSERT_EQ(stopped.size(), 1u);
  EXPECT_EQ(stopped[0], did);
}

class ThreadedCallbackCaptureBackend final : public ICaptureBackend {
 public:
  ~ThreadedCallbackCaptureBackend() override { StopAll(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "threaded-test"; }
  std::vector<DisplayInfo> EnumerateDisplays() override { return {}; }

  bool StartCapture(uint64_t object_id, double width, double height, int32_t /*fps*/,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override {
    StopCapture(object_id);
    auto w = std::make_unique<Worker>();
    w->object_id = object_id;
    w->width = width;
    w->height = height;
    w->on_frame = std::move(on_frame);
    w->on_error_stopped = std::move(on_error_stopped);
    w->on_size_change = std::move(on_size_change);
    Worker* raw = w.get();
    w->thread = std::thread([raw]() {
      int iter = 0;
      while (!raw->stop.load(std::memory_order_acquire)) {
        if (raw->on_size_change) {
          raw->on_size_change(raw->width + ((iter % 2 == 0) ? 0.1 : 100.0), raw->height,
                              raw->object_id);
        }
        if ((++iter % 16) == 0 && raw->on_error_stopped) {
          raw->on_error_stopped(raw->object_id);
        }
        std::this_thread::yield();
      }
      if (raw->on_error_stopped) {
        raw->on_error_stopped(raw->object_id);
      }
    });
    std::lock_guard<std::mutex> lock(mutex_);
    workers_[object_id] = std::move(w);
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::unique_ptr<Worker> w;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = workers_.find(object_id);
      if (it == workers_.end()) return;
      w = std::move(it->second);
      workers_.erase(it);
    }
    w->stop.store(true, std::memory_order_release);
    if (w->thread.joinable()) w->thread.join();
  }

  void StopAll() override {
    std::unordered_map<uint64_t, std::unique_ptr<Worker>> local;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      local.swap(workers_);
    }
    for (auto& [id, w] : local) {
      w->stop.store(true, std::memory_order_release);
      if (w->thread.joinable()) w->thread.join();
    }
  }

  void SetShowCursor(bool /*show*/) override {}
  void RequestPermission(bool /*reset*/) override {}

 private:
  struct Worker {
    uint64_t object_id = 0;
    double width = 0.0;
    double height = 0.0;
    std::atomic<bool> stop{false};
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;
    std::thread thread;
  };

  std::mutex mutex_;
  std::unordered_map<uint64_t, std::unique_ptr<Worker>> workers_;
};

TEST(CapturePipelineTest, ThreadedBackendStopAndDestroyDoNotDeadlockWithCallbacks) {
  auto backend = std::make_shared<ThreadedCallbackCaptureBackend>();
  auto ctrl = std::make_shared<CaptureSessionController>(backend);

  std::atomic<int> size_cb_count{0};
  std::atomic<int> err_cb_count{0};
  ctrl->SetCallbacks(nullptr, [&](uint64_t) { err_cb_count.fetch_add(1); },
                     [&](double, double, uint64_t) { size_cb_count.fetch_add(1); });

  const uint64_t did = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  ctrl->MarkDisplayAvailable(did, 1.0);

  for (int i = 0; i < 12; ++i) {
    ASSERT_TRUE(ctrl->Start(did, 1280.0, 720.0, 60, 1000 + i * 10));
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    if (i % 2 == 0) {
      ctrl->Stop(did, 2000 + i * 10);
    } else {
      ctrl->StopAll();
    }
  }

  // Verify ~CaptureSessionController() stops & joins running worker threads cleanly with zero UAF.
  ASSERT_TRUE(ctrl->Start(did, 1280.0, 720.0, 60, 5000));
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ctrl.reset();
  EXPECT_GT(size_cb_count.load(), 0);
  EXPECT_GT(err_cb_count.load(), 0);
}

TEST(ClipboardTest, EchoSuppressionAnd1MiBCap) {
  auto mock = std::make_unique<MockClipboardBackend>();
  MockClipboardBackend* raw = mock.get();
  ClipboardMonitor mon(std::move(mock));

  int local_callbacks = 0;
  mon.Start([&](std::string_view, std::string_view, std::span<const uint8_t>) {
    ++local_callbacks;
  }, 5000);

  // Remote write arms echo suppression -> PollOnce must NOT re-emit!
  const std::vector<uint8_t> remote_data = {'a', 'b', 'c'};
  EXPECT_TRUE(mon.ApplyRemoteClipboard("text/plain", "hmd", remote_data));
  mon.PollOnce();
  EXPECT_EQ(local_callbacks, 0);

  // Oversized (> 1 MiB) payload rejected cleanly.
  const std::vector<uint8_t> too_big(kMaxClipboardPayloadBytes + 1, 0x41u);
  EXPECT_FALSE(mon.ApplyRemoteClipboard("text/plain", "hmd", too_big));

  // Real local desktop copy triggers callback once.
  raw->SetHostContent("text/plain", {'x', 'y', 'z'});
  mon.PollOnce();
  EXPECT_EQ(local_callbacks, 1);
  mon.Stop();
}

TEST(LiveHostProbeTest, SystemInfoGpuMonitorAndHardwareCodecProbe) {
  const std::string os_name = SystemInfo::GetOsName();
  const std::string os_ver = SystemInfo::GetOsVersion();
  const auto gpus = SystemInfo::GetGpus();
  const std::string driver = SystemInfo::GetGpuDriverVersion();
  const int32_t power = SystemInfo::GetSystemPowerType();
  const int32_t net_lo = SystemInfo::GetSystemNetType("127.0.0.1");
  const int32_t net_missing = SystemInfo::GetSystemNetType("203.0.113.99");
  const auto codecs = SystemInfo::ProbeHardwareCodecs();

  EXPECT_FALSE(os_name.empty());
  EXPECT_FALSE(gpus.empty());
  EXPECT_GE(power, 0);  // Desktop host should report AC (1) or Battery (0), never error (-1)
  // WP-7 §8.1 row 36: loopback & missing IP return 1 (not -1!).
  EXPECT_EQ(net_lo, kNetTypeOtherOrWifi);
  EXPECT_EQ(net_missing, kNetTypeOtherOrWifi);

  // Live GPU monitor probe on this host.
  auto gpu_backend = CreateBestGpuMonitorBackend();
  ASSERT_NE(gpu_backend, nullptr);
  const auto sample = gpu_backend->QueryMetrics();
  EXPECT_TRUE(sample.valid);
  EXPECT_FALSE(sample.gpu_name.empty());
  EXPECT_GE(sample.percent_3d, 0.0);
  EXPECT_LE(sample.percent_3d, 100.0);
  gpu_backend->Shutdown();

  std::cout << "[LiveHostProbe] OS=" << os_name << " (" << os_ver << ") | GPUs=" << gpus.size()
            << " [0]=" << gpus[0] << " | Driver=" << driver << " | Power=" << power
            << " | Monitor=" << gpu_backend->Name() << " (" << sample.gpu_name
            << ", 3d=" << sample.percent_3d << "%, enc=" << sample.percent_encode
            << "%, mem=" << sample.percent_memory << "%) | Codecs: " << codecs.summary << "\n";
}

}  // namespace
}  // namespace openpico::capture
