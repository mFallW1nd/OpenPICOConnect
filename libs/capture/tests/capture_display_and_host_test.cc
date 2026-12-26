#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/system_info.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/capture/wayland_display_probe.h"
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

class FakePrivacyVirtualDisplayBackend final : public IVirtualDisplayBackend {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "fake-privacy"; }
  bool CreateVirtualDisplay(uint32_t slot_index, std::string_view, uint32_t,
                            uint32_t* out_raw_id) override {
    if (out_raw_id == nullptr || slot_index >= kMaxVirtualDisplays) return false;
    *out_raw_id = 0x7200u + slot_index;
    return true;
  }
  bool DestroyVirtualDisplay(uint32_t) override { return true; }
  bool ApplyResolution(uint64_t, double w, double h, double s) override {
    return w > 0.0 && h > 0.0 && s > 0.0;
  }
  bool ApplyOrigins(const std::vector<DisplayOrigin>& origins) override { return !origins.empty(); }
  bool ApplyPrivacy(uint64_t, PrivacyState state) override {
    return state == PrivacyState::kOff || state == PrivacyState::kBlank ||
           state == PrivacyState::kCloseMirror;
  }
  void RestoreAllPrivacy() override {}
};

TEST(VirtualDisplayTest, MaxThreeVirtualDisplaysHiDpiModesAndPrivacy) {
  // Honest Wayland/headless privacy: turning blank/close-mirror ON must return false (kOff true).
  auto headless = CreateHeadlessVirtualDisplayBackend();
  ASSERT_NE(headless, nullptr);
  EXPECT_FALSE(headless->ApplyPrivacy(1u, PrivacyState::kBlank));
  EXPECT_FALSE(headless->ApplyPrivacy(1u, PrivacyState::kCloseMirror));
  EXPECT_TRUE(headless->ApplyPrivacy(1u, PrivacyState::kOff));

  VirtualDisplayManager mgr(std::make_unique<FakePrivacyVirtualDisplayBackend>());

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

TEST(CapturePipelineTest, PixelFormatSwizzleFastBgraResizeAndPortalTokens) {
  // 1. RGBA/RGBx/BGRx -> tightly-packed BGRA with strided source.
  constexpr uint32_t kSmallW = 2;
  constexpr uint32_t kSmallH = 2;
  constexpr uint32_t kPaddedStride = 16;  // 8 bytes active + 8 bytes padding
  std::vector<uint8_t> rgba_src(static_cast<size_t>(kPaddedStride) * kSmallH, 0xAAu);
  for (uint32_t y = 0; y < kSmallH; ++y) {
    uint8_t* row = rgba_src.data() + static_cast<size_t>(y) * kPaddedStride;
    for (uint32_t x = 0; x < kSmallW; ++x) {
      row[x * 4u + 0u] = 0x11u;  // R
      row[x * 4u + 1u] = 0x22u;  // G
      row[x * 4u + 2u] = 0x33u;  // B
      row[x * 4u + 3u] = 0x44u;  // A
    }
  }
  std::vector<uint8_t> out;
  ASSERT_TRUE(NormalizeRowMajorToBgra(rgba_src.data(), kSmallW, kSmallH, kPaddedStride,
                                      PixelFormat32::kRgba, &out));
  ASSERT_EQ(out.size(), kSmallW * kSmallH * 4u);
  EXPECT_EQ(out[0], 0x33u);  // B
  EXPECT_EQ(out[1], 0x22u);  // G
  EXPECT_EQ(out[2], 0x11u);  // R
  EXPECT_EQ(out[3], 0x44u);  // A preserved for RGBA

  ASSERT_TRUE(NormalizeRowMajorToBgra(rgba_src.data(), kSmallW, kSmallH, kPaddedStride,
                                      PixelFormat32::kRgbx, &out));
  EXPECT_EQ(out[0], 0x33u);
  EXPECT_EQ(out[1], 0x22u);
  EXPECT_EQ(out[2], 0x11u);
  EXPECT_EQ(out[3], 0xFFu);  // Alpha forced opaque for RGBx

  ASSERT_TRUE(NormalizeRowMajorToBgra(rgba_src.data(), kSmallW, kSmallH, kPaddedStride,
                                      PixelFormat32::kBgrx, &out));
  EXPECT_EQ(out[0], 0x11u);
  EXPECT_EQ(out[1], 0x22u);
  EXPECT_EQ(out[2], 0x33u);
  EXPECT_EQ(out[3], 0xFFu);

  // Reject invalid stride / zero dimensions cleanly.
  EXPECT_FALSE(
      NormalizeRowMajorToBgra(rgba_src.data(), kSmallW, kSmallH, 4u, PixelFormat32::kBgra, &out));
  EXPECT_FALSE(
      ConvertAndResizeToBgra(rgba_src.data(), 0u, kSmallH, 8u, PixelFormat32::kBgra, 2u, 2u, &out));

  // 2. Fast 4K (3840x2160) -> 1920x1080 & 1280x720 single-pass RGBx->BGRA downscale.
  constexpr uint32_t kUhdW = 3840;
  constexpr uint32_t kUhdH = 2160;
  constexpr uint32_t kUhdStride = kUhdW * 4u;
  std::vector<uint8_t> uhd_rgbx(static_cast<size_t>(kUhdStride) * kUhdH, 0u);
  for (uint32_t y = 0; y < kUhdH; ++y) {
    uint8_t* row = uhd_rgbx.data() + static_cast<size_t>(y) * kUhdStride;
    const bool bottom = (y >= kUhdH / 2u);
    for (uint32_t x = 0; x < kUhdW; ++x) {
      const bool right = (x >= kUhdW / 2u);
      // Four distinct solid quadrants in RGBx: TL=(200,40,10), TR=(10,200,40),
      // BL=(40,10,200), BR=(180,180,180).
      row[x * 4u + 0u] = bottom ? (right ? 180u : 40u) : (right ? 10u : 200u);
      row[x * 4u + 1u] = bottom ? (right ? 180u : 10u) : (right ? 200u : 40u);
      row[x * 4u + 2u] = bottom ? (right ? 180u : 200u) : (right ? 40u : 10u);
      row[x * 4u + 3u] = 0x00u;
    }
  }

  std::vector<uint8_t> fhd_bgra;
  ASSERT_TRUE(ConvertAndResizeToBgra(uhd_rgbx.data(), kUhdW, kUhdH, kUhdStride,
                                     PixelFormat32::kRgbx, 1920u, 1080u, &fhd_bgra));
  ASSERT_EQ(fhd_bgra.size(), 1920u * 1080u * 4u);
  auto expect_bgra = [](const std::vector<uint8_t>& buf, uint32_t w, uint32_t x, uint32_t y,
                        uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    const size_t off = (static_cast<size_t>(y) * w + x) * 4u;
    EXPECT_EQ(buf[off + 0u], b);
    EXPECT_EQ(buf[off + 1u], g);
    EXPECT_EQ(buf[off + 2u], r);
    EXPECT_EQ(buf[off + 3u], a);
  };
  expect_bgra(fhd_bgra, 1920u, 100u, 100u, 10u, 40u, 200u, 0xFFu);    // Top-Left
  expect_bgra(fhd_bgra, 1920u, 1500u, 100u, 40u, 200u, 10u, 0xFFu);   // Top-Right
  expect_bgra(fhd_bgra, 1920u, 100u, 800u, 200u, 10u, 40u, 0xFFu);    // Bottom-Left
  expect_bgra(fhd_bgra, 1920u, 1500u, 800u, 180u, 180u, 180u, 0xFFu); // Bottom-Right

  std::vector<uint8_t> hd_bgra;
  ASSERT_TRUE(ConvertAndResizeToBgra(uhd_rgbx.data(), kUhdW, kUhdH, kUhdStride,
                                     PixelFormat32::kRgbx, 1280u, 720u, &hd_bgra));
  ASSERT_EQ(hd_bgra.size(), 1280u * 720u * 4u);
  expect_bgra(hd_bgra, 1280u, 100u, 100u, 10u, 40u, 200u, 0xFFu);
  expect_bgra(hd_bgra, 1280u, 1000u, 500u, 180u, 180u, 180u, 0xFFu);

  // 3. Atomic portal_tokens.json persistence (separate "monitor" / "virtual" keys + clear).
  const auto token_file =
      std::filesystem::temp_directory_path() / "openpico_portal_tokens_unit_test.json";
  ClearAllPortalRestoreTokens(token_file);
  EXPECT_TRUE(LoadPortalRestoreToken(token_file, "monitor").empty());

  ASSERT_TRUE(SavePortalRestoreToken(token_file, "monitor", "tok-mon-123"));
  ASSERT_TRUE(SavePortalRestoreToken(token_file, "virtual", "tok-virt-456"));
  EXPECT_EQ(LoadPortalRestoreToken(token_file, "monitor"), "tok-mon-123");
  EXPECT_EQ(LoadPortalRestoreToken(token_file, "virtual"), "tok-virt-456");

  ClearPortalRestoreToken(token_file, "monitor");
  EXPECT_TRUE(LoadPortalRestoreToken(token_file, "monitor").empty());
  EXPECT_EQ(LoadPortalRestoreToken(token_file, "virtual"), "tok-virt-456");

  ClearAllPortalRestoreTokens(token_file);
  EXPECT_FALSE(std::filesystem::exists(token_file));

  // 4. Per-display portal token keying + fallback to legacy "monitor" key.
  const uint64_t mon1 = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  const uint64_t mon2 = MakeCaptureObjectId(2u, DisplayType::kPhysical);
  ASSERT_TRUE(SavePortalRestoreToken(token_file, "monitor", "legacy-mon-tok"));
  EXPECT_EQ(LoadPortalRestoreTokenForDisplay(token_file, false, mon1), "legacy-mon-tok");
  ASSERT_TRUE(
      SavePortalRestoreToken(token_file, MakePortalTokenKey(false, mon1), "specific-mon1-tok"));
  ASSERT_TRUE(
      SavePortalRestoreToken(token_file, MakePortalTokenKey(false, mon2), "specific-mon2-tok"));
  EXPECT_EQ(LoadPortalRestoreTokenForDisplay(token_file, false, mon1), "specific-mon1-tok");
  EXPECT_EQ(LoadPortalRestoreTokenForDisplay(token_file, false, mon2), "specific-mon2-tok");
  ClearAllPortalRestoreTokens(token_file);
}

TEST(CapturePipelineTest, PortalAppIdCgroupParserAndScopedRestoreTokens) {
  // 1. ParsePortalAppIdFromCgroup mirrors xdg-desktop-portal's systemd app unit rules.
  EXPECT_EQ(
      ParsePortalAppIdFromCgroup(
          "0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
          "app-gnome-openpico\\x2dconnect-7375.scope\n"),
      "openpico-connect");
  EXPECT_EQ(
      ParsePortalAppIdFromCgroup(
          "0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
          "app-openpico\\x2dconnect@autostart.service\n"),
      "openpico-connect");
  EXPECT_EQ(
      ParsePortalAppIdFromCgroup(
          "0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
          "app-dev.lizardbyte.app.Sunshine.service\n"),
      "dev.lizardbyte.app.Sunshine");
  EXPECT_EQ(
      ParsePortalAppIdFromCgroup(
          "1:name=systemd:/user.slice/app-flatpak-org.openpicoconnect.App-42.scope\n"),
      "org.openpicoconnect.App");
  EXPECT_TRUE(
      ParsePortalAppIdFromCgroup(
          "0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
          "openpico-connect-gui.service\n")
          .empty());
  EXPECT_TRUE(
      ParsePortalAppIdFromCgroup(
          "0::/user.slice/user-1000.slice/user@1000.service/orca_pty_1.scope\n")
          .empty());

  // 2. Scoped restore_token keys isolate desktop app_id vs unsandboxed host app_id while
  //    preserving seamless legacy migration from unprefixed "monitor_<id>" keys.
  const auto token_file =
      std::filesystem::temp_directory_path() / "openpico_scoped_portal_tokens_test.json";
  ClearAllPortalRestoreTokens(token_file);

  const uint64_t mon1 = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  const uint64_t mon2 = MakeCaptureObjectId(2u, DisplayType::kPhysical);
  EXPECT_EQ(MakeScopedPortalTokenKey("openpico-connect", false, mon1),
            "openpico-connect::monitor_" + std::to_string(mon1));
  EXPECT_EQ(MakeScopedPortalTokenKey("", false, mon1), "host::monitor_" + std::to_string(mon1));

  // Legacy unprefixed token is transparently picked up before any scoped token is written.
  ASSERT_TRUE(SavePortalRestoreToken(token_file, MakePortalTokenKey(false, mon1), "legacy-tok-1"));
  EXPECT_EQ(LoadPortalRestoreTokenForContext(token_file, "openpico-connect", false, mon1),
            "legacy-tok-1");

  // Saving scoped tokens for "openpico-connect" vs "" ("host") never clobbers each other.
  ASSERT_TRUE(SavePortalRestoreToken(
      token_file, MakeScopedPortalTokenKey("openpico-connect", false, mon1), "desktop-tok"));
  ASSERT_TRUE(SavePortalRestoreToken(
      token_file, MakeScopedPortalTokenKey("openpico-connect", false, 0u), "desktop-generic"));
  ASSERT_TRUE(SavePortalRestoreToken(token_file, MakeScopedPortalTokenKey("", false, mon1),
                                     "host-tok"));
  EXPECT_EQ(LoadPortalRestoreTokenForContext(token_file, "openpico-connect", false, mon1),
            "desktop-tok");
  EXPECT_EQ(LoadPortalRestoreTokenForContext(token_file, "openpico-connect", false, mon2),
            "desktop-generic");
  EXPECT_EQ(LoadPortalRestoreTokenForContext(token_file, "", false, mon1), "host-tok");

  // Clearing one scope leaves the other scope intact.
  ClearPortalRestoreToken(token_file, MakeScopedPortalTokenKey("", false, mon1));
  EXPECT_EQ(LoadPortalRestoreTokenForContext(token_file, "openpico-connect", false, mon1),
            "desktop-tok");
  ClearAllPortalRestoreTokens(token_file);
}

TEST(CapturePipelineTest, PortalCursorModeMetadataPreferredZeroAllocResizeAndCursorComposite) {
  // Metadata (4) preferred over Embedded (2) over Hidden (1) so SetShowCursor dynamically hides
  // the OS cursor during HMD control (zero double-cursor ghosting) and composites it on mouse-lost.
  EXPECT_EQ(SelectPortalCursorMode(1u | 2u | 4u), 4u);
  EXPECT_EQ(SelectPortalCursorMode(1u | 2u), 2u);
  EXPECT_EQ(SelectPortalCursorMode(1u), 1u);

  // Reusable BgraResizeScratch avoids per-frame LUT & output buffer reallocations.
  std::vector<uint8_t> src(64u * 64u * 4u, 0x20u);
  std::vector<uint8_t> dst;
  BgraResizeScratch scratch{};
  ASSERT_TRUE(ConvertAndResizeToBgra(src.data(), 64u, 64u, 64u * 4u, PixelFormat32::kBgrx, 32u,
                                     32u, &dst, &scratch));
  const uint8_t* first_buf_ptr = dst.data();
  const auto* first_lut_ptr = scratch.x_lut.data();
  ASSERT_TRUE(ConvertAndResizeToBgra(src.data(), 64u, 64u, 64u * 4u, PixelFormat32::kBgrx, 32u,
                                     32u, &dst, &scratch));
  EXPECT_EQ(dst.data(), first_buf_ptr);
  EXPECT_EQ(scratch.x_lut.data(), first_lut_ptr);

  // Cursor bitmap alpha-compositing onto a 2x downscaled BGRA frame (64x64 -> 32x32).
  // 4x4 RGBA cursor: top-left 2x2 opaque red (R=250,G=10,B=20,A=255), rest transparent (A=0).
  std::vector<uint8_t> cursor(4u * 4u * 4u, 0u);
  for (uint32_t y = 0; y < 2u; ++y) {
    for (uint32_t x = 0; x < 2u; ++x) {
      const size_t off = (static_cast<size_t>(y) * 4u + x) * 4u;
      cursor[off + 0u] = 250u;  // R
      cursor[off + 1u] = 10u;   // G
      cursor[off + 2u] = 20u;   // B
      cursor[off + 3u] = 255u;  // A
    }
  }
  ASSERT_TRUE(CompositeCursorBitmapToBgra(cursor.data(), 4u, 4u, 4u * 4u, PixelFormat32::kRgba,
                                          20, 20, 0, 0, 64u, 64u, 32u, 32u, &dst));
  // Cursor at (20, 20) in 64x64 maps to (10, 10) in 32x32 -> BGRA=(20, 10, 250, 255).
  const size_t hit = (10u * 32u + 10u) * 4u;
  EXPECT_EQ(dst[hit + 0u], 20u);
  EXPECT_EQ(dst[hit + 1u], 10u);
  EXPECT_EQ(dst[hit + 2u], 250u);
  EXPECT_EQ(dst[hit + 3u], 255u);
  // Outside cursor remains untouched background (0x20, 0x20, 0x20, 0xFF).
  const size_t bg = (0u * 32u + 0u) * 4u;
  EXPECT_EQ(dst[bg + 0u], 0x20u);
  EXPECT_EQ(dst[bg + 2u], 0x20u);

  // Portrait 4K (2160x3840) fits within kCaptureMaxDimension (5760).
  EXPECT_GE(kCaptureMaxDimension, 3840u);
}

TEST(CapturePipelineTest, ValidateCursorBitmapMetaBoundsRejectsOobAndOverflow) {
  constexpr size_t kCursorSz = 32u;
  constexpr size_t kBmpSz = 24u;
  constexpr uint32_t kW = 64u;
  constexpr uint32_t kH = 64u;
  constexpr int32_t kStride = 256;
  constexpr size_t kPixels = static_cast<size_t>(kStride) * kH;
  constexpr size_t kExactMeta = kCursorSz + kBmpSz + kPixels;

  size_t out_bytes = 0;
  EXPECT_TRUE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz, kBmpSz, kBmpSz, kW,
                                             kH, kStride, &out_bytes));
  EXPECT_EQ(out_bytes, kPixels);

  // Truncated meta_size by 1 byte -> rejected.
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta - 1u, kCursorSz, kCursorSz, kBmpSz, kBmpSz,
                                              kW, kH, kStride, &out_bytes));
  // bitmap_offset overlapping cursor header or past meta_size -> rejected.
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz - 4u, kBmpSz, kBmpSz,
                                              kW, kH, kStride, &out_bytes));
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, 0xFFFFFFFFu, kBmpSz, kBmpSz,
                                              kW, kH, kStride, &out_bytes));
  // bitmap_data_offset < bitmap struct size -> rejected.
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz, kBmpSz, kBmpSz - 1u,
                                              kW, kH, kStride, &out_bytes));
  // stride < width * 4 or negative -> rejected.
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz, kBmpSz, kBmpSz, kW,
                                              kH, kStride - 4, &out_bytes));
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz, kBmpSz, kBmpSz, kW,
                                              kH, -16, &out_bytes));
  // Oversized dimensions (> 256) or 32-bit offset wrap -> rejected.
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta + 1024u * 1024u, kCursorSz, kCursorSz,
                                              kBmpSz, kBmpSz, 257u, 16u, 257 * 4, &out_bytes));
  EXPECT_FALSE(ValidateCursorBitmapMetaBounds(kExactMeta, kCursorSz, kCursorSz, kBmpSz, 0xFFFFFFF0u,
                                              kW, kH, kStride, &out_bytes));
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

  // LinuxClipboardBackend input validation (empty mime / >1 MiB rejected cleanly).
  auto linux_clip = CreateLinuxClipboardBackend();
  ASSERT_NE(linux_clip, nullptr);
  EXPECT_EQ(linux_clip->Name(), "linux-clipboard");
  EXPECT_FALSE(linux_clip->WriteClipboard("", "tag", remote_data));
  EXPECT_FALSE(linux_clip->WriteClipboard("text/plain", "tag", too_big));
}

TEST(CapturePipelineTest, CompositeCursorBitmapExtremeCoordinatesNoOverflow) {
  std::vector<uint8_t> cursor(4u * 4u * 4u, 0xFFu);
  std::vector<uint8_t> dst(32u * 32u * 4u, 0x10u);
  constexpr int32_t kMin = std::numeric_limits<int32_t>::min();
  constexpr int32_t kMax = std::numeric_limits<int32_t>::max();

  // Extreme int32 coordinates and hotspots must clip safely with zero signed overflow UB.
  EXPECT_TRUE(CompositeCursorBitmapToBgra(cursor.data(), 4u, 4u, 16u, PixelFormat32::kBgra, kMin,
                                          kMin, 1, 1, 64u, 64u, 32u, 32u, &dst));
  EXPECT_TRUE(CompositeCursorBitmapToBgra(cursor.data(), 4u, 4u, 16u, PixelFormat32::kBgra, kMax,
                                          kMax, -100, -100, 1u, 1u, 32u, 32u, &dst));
  EXPECT_TRUE(CompositeCursorBitmapToBgra(cursor.data(), 4u, 4u, 16u, PixelFormat32::kBgra, kMin,
                                          kMax, kMax, kMin, 1u, 1u, 32u, 32u, &dst));
  // Oversized source/cursor dimensions (> 16384) rejected cleanly.
  EXPECT_FALSE(CompositeCursorBitmapToBgra(cursor.data(), 20000u, 4u, 80000u, PixelFormat32::kBgra,
                                           0, 0, 0, 0, 64u, 64u, 32u, 32u, &dst));
  // Frame remains untouched when cursor was completely off-screen.
  EXPECT_EQ(dst[0], 0x10u);
}

TEST(CapturePipelineTest, Avx2VsScalarNormalizeAndResizeBitExactAndAccuracy) {
  auto make_src = [](uint32_t w, uint32_t h, uint32_t stride, uint32_t seed) {
    std::vector<uint8_t> buf(static_cast<size_t>(stride) * h, 0xCCu);
    for (uint32_t y = 0; y < h; ++y) {
      uint8_t* row = buf.data() + static_cast<size_t>(y) * stride;
      for (uint32_t x = 0; x < w; ++x) {
        const uint32_t v = x * 37u + y * 91u + seed * 13u;
        row[x * 4u + 0u] = static_cast<uint8_t>(v & 0xFFu);
        row[x * 4u + 1u] = static_cast<uint8_t>((v * 3u + 17u) & 0xFFu);
        row[x * 4u + 2u] = static_cast<uint8_t>(((x ^ y) * 19u + seed) & 0xFFu);
        row[x * 4u + 3u] = static_cast<uint8_t>((x * 7u + y * 5u + 1u) & 0xFFu);
      }
    }
    return buf;
  };

  constexpr PixelFormat32 kFormats[] = {
      PixelFormat32::kBgra,
      PixelFormat32::kBgrx,
      PixelFormat32::kRgba,
      PixelFormat32::kRgbx,
  };

  // 1. NormalizeRowMajorToBgraInto bit-exact parity across all 4 formats, non-multiple-of-8
  // widths, tight & padded src/dst strides, and unaligned destination pointers.
  struct NormCase {
    uint32_t w;
    uint32_t h;
    uint32_t src_pad;
    uint32_t dst_pad;
    size_t dst_offset;
  };
  constexpr NormCase kNormCases[] = {
      {1u, 1u, 0u, 0u, 0u},
      {7u, 5u, 12u, 8u, 4u},
      {17u, 13u, 0u, 0u, 12u},
      {33u, 19u, 20u, 16u, 0u},
      {1921u, 1081u, 4u, 8u, 4u},
  };
  for (uint32_t fi = 0; fi < 4u; ++fi) {
    const PixelFormat32 fmt = kFormats[fi];
    for (const auto& tc : kNormCases) {
      const uint32_t src_stride = tc.w * 4u + tc.src_pad;
      const uint32_t dst_stride = tc.w * 4u + tc.dst_pad;
      const auto src = make_src(tc.w, tc.h, src_stride, fi + tc.w);
      const size_t dst_bytes = static_cast<size_t>(dst_stride) * tc.h;
      std::vector<uint8_t> got(dst_bytes + tc.dst_offset + 32u, 0x5Au);
      std::vector<uint8_t> ref(dst_bytes + tc.dst_offset + 32u, 0x5Au);

      ASSERT_TRUE(NormalizeRowMajorToBgraInto(src.data(), tc.w, tc.h, src_stride, fmt,
                                              got.data() + tc.dst_offset,
                                              tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_TRUE(detail::NormalizeRowMajorToBgraScalarInto(
          src.data(), tc.w, tc.h, src_stride, fmt, ref.data() + tc.dst_offset,
          tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_EQ(got, ref) << "fmt=" << fi << " w=" << tc.w << " h=" << tc.h;
    }
  }

  // 2. Large contiguous >= 4M-pixel frame (exercises aligned non-temporal stream store path
  // with an unaligned head offset) must remain 100% bit-exact with scalar.
  {
    constexpr uint32_t kBigW = 2048u;
    constexpr uint32_t kBigH = 2048u;
    constexpr size_t kBigBytes = static_cast<size_t>(kBigW) * kBigH * 4u;
    std::vector<uint8_t> big_src(kBigBytes);
    for (size_t i = 0; i < kBigBytes; ++i) {
      big_src[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
    }
    std::vector<uint8_t> big_got(kBigBytes + 16u, 0x33u);
    std::vector<uint8_t> big_ref(kBigBytes + 16u, 0x33u);
    for (const PixelFormat32 fmt :
         {PixelFormat32::kBgrx, PixelFormat32::kRgba, PixelFormat32::kRgbx}) {
      ASSERT_TRUE(NormalizeRowMajorToBgraInto(big_src.data(), kBigW, kBigH, kBigW * 4u, fmt,
                                              big_got.data() + 4u));
      ASSERT_TRUE(detail::NormalizeRowMajorToBgraScalarInto(
          big_src.data(), kBigW, kBigH, kBigW * 4u, fmt, big_ref.data() + 4u));
      ASSERT_EQ(big_got, big_ref);
    }
  }

  // 3. Exact 2x2 box downscale (Box2x2DownscaleAvx2 + scalar tail) must be 0 LSB bit-exact.
  struct BoxCase {
    uint32_t sw;
    uint32_t sh;
    uint32_t src_pad;
    uint32_t dst_pad;
  };
  constexpr BoxCase kBoxCases[] = {
      {64u, 36u, 0u, 0u},
      {34u, 26u, 12u, 16u},  // dst 17x13 (non-multiple-of-8 width + padded strides)
      {2u, 2u, 0u, 0u},
  };
  for (uint32_t fi = 0; fi < 4u; ++fi) {
    const PixelFormat32 fmt = kFormats[fi];
    for (const auto& tc : kBoxCases) {
      const uint32_t dw = tc.sw / 2u;
      const uint32_t dh = tc.sh / 2u;
      const uint32_t src_stride = tc.sw * 4u + tc.src_pad;
      const uint32_t dst_stride = dw * 4u + tc.dst_pad;
      const auto src = make_src(tc.sw, tc.sh, src_stride, 100u + fi);
      std::vector<uint8_t> got(static_cast<size_t>(dst_stride) * dh, 0xA5u);
      std::vector<uint8_t> ref(static_cast<size_t>(dst_stride) * dh, 0xA5u);
      BgraResizeScratch s_simd{};
      BgraResizeScratch s_ref{};
      ASSERT_TRUE(ConvertAndResizeToBgraInto(src.data(), tc.sw, tc.sh, src_stride, fmt, dw, dh,
                                             got.data(), &s_simd,
                                             tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_TRUE(detail::ConvertAndResizeToBgraScalarInto(
          src.data(), tc.sw, tc.sh, src_stride, fmt, dw, dh, ref.data(), &s_ref,
          tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_EQ(got, ref) << "2x2 box fmt=" << fi << " dst=" << dw << "x" << dh;
    }
  }

  // 3b. Exact 3:2 downscale (Box3x2DownscaleAvx2 + scalar tail) must also be 0 LSB bit-exact.
  constexpr BoxCase kBox3x2Cases[] = {
      {384u, 216u, 0u, 0u},    // 4K -> 1440p aspect (dst 256x144)
      {30u, 18u, 12u, 16u},    // dst 20x12 (SIMD + tail + padded strides)
      {6u, 6u, 0u, 0u},        // dst 4x4 (pure scalar tail)
  };
  for (uint32_t fi = 0; fi < 4u; ++fi) {
    const PixelFormat32 fmt = kFormats[fi];
    for (const auto& tc : kBox3x2Cases) {
      const uint32_t dw = (tc.sw * 2u) / 3u;
      const uint32_t dh = (tc.sh * 2u) / 3u;
      const uint32_t src_stride = tc.sw * 4u + tc.src_pad;
      const uint32_t dst_stride = dw * 4u + tc.dst_pad;
      const auto src = make_src(tc.sw, tc.sh, src_stride, 150u + fi);
      std::vector<uint8_t> got(static_cast<size_t>(dst_stride) * dh, 0xA5u);
      std::vector<uint8_t> ref(static_cast<size_t>(dst_stride) * dh, 0xA5u);
      BgraResizeScratch s_simd{};
      BgraResizeScratch s_ref{};
      ASSERT_TRUE(ConvertAndResizeToBgraInto(src.data(), tc.sw, tc.sh, src_stride, fmt, dw, dh,
                                             got.data(), &s_simd,
                                             tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_TRUE(detail::ConvertAndResizeToBgraScalarInto(
          src.data(), tc.sw, tc.sh, src_stride, fmt, dw, dh, ref.data(), &s_ref,
          tc.dst_pad == 0u ? 0u : dst_stride));
      ASSERT_EQ(got, ref) << "3:2 box fmt=" << fi << " dst=" << dw << "x" << dh;
    }
  }

  // 4. General bilinear resize (arbitrary ratios, upscale, edge 1x1) <= 1 LSB vs 32-bit exact
  // scalar, opaque alpha on kBgrx/kRgbx, and zero LUT realloc on repeat call.
  struct BilinearCase {
    uint32_t sw;
    uint32_t sh;
    uint32_t dw;
    uint32_t dh;
    uint32_t src_pad;
    uint32_t dst_pad;
  };
  constexpr BilinearCase kBilinearCases[] = {
      {320u, 180u, 200u, 112u, 0u, 0u},    // General non-3:2 downscale
      {97u, 53u, 65u, 37u, 12u, 8u},       // Odd non-multiple-of-8 + padded strides
      {17u, 13u, 43u, 29u, 4u, 12u},       // Upscale
      {1u, 1u, 7u, 5u, 0u, 0u},            // 1x1 -> multi
      {7u, 5u, 1u, 1u, 0u, 0u},            // multi -> 1x1
  };
  for (uint32_t fi = 0; fi < 4u; ++fi) {
    const PixelFormat32 fmt = kFormats[fi];
    const bool force_opaque = (fmt == PixelFormat32::kBgrx || fmt == PixelFormat32::kRgbx);
    for (const auto& tc : kBilinearCases) {
      const uint32_t src_stride = tc.sw * 4u + tc.src_pad;
      const uint32_t dst_stride = tc.dw * 4u + tc.dst_pad;
      const auto src = make_src(tc.sw, tc.sh, src_stride, 200u + fi + tc.dw);
      std::vector<uint8_t> got(static_cast<size_t>(dst_stride) * tc.dh, 0x5Au);
      std::vector<uint8_t> ref(static_cast<size_t>(dst_stride) * tc.dh, 0x5Au);
      BgraResizeScratch scratch{};
      ASSERT_TRUE(ConvertAndResizeToBgraInto(src.data(), tc.sw, tc.sh, src_stride, fmt, tc.dw,
                                             tc.dh, got.data(), &scratch,
                                             tc.dst_pad == 0u ? 0u : dst_stride));
      const auto* x_lut_ptr = scratch.x_lut.data();
      const auto* y_lut_ptr = scratch.y_lut.data();
      // Second call with identical dimensions must reuse cached x_lut and y_lut in place.
      ASSERT_TRUE(ConvertAndResizeToBgraInto(src.data(), tc.sw, tc.sh, src_stride, fmt, tc.dw,
                                             tc.dh, got.data(), &scratch,
                                             tc.dst_pad == 0u ? 0u : dst_stride));
      EXPECT_EQ(scratch.x_lut.data(), x_lut_ptr);
      EXPECT_EQ(scratch.y_lut.data(), y_lut_ptr);

      BgraResizeScratch ref_scratch{};
      ASSERT_TRUE(detail::ConvertAndResizeToBgraScalarInto(
          src.data(), tc.sw, tc.sh, src_stride, fmt, tc.dw, tc.dh, ref.data(), &ref_scratch,
          tc.dst_pad == 0u ? 0u : dst_stride));

      int max_diff = 0;
      for (uint32_t y = 0; y < tc.dh; ++y) {
        const size_t row_off = static_cast<size_t>(y) * dst_stride;
        for (uint32_t x = 0; x < tc.dw; ++x) {
          const size_t px = row_off + static_cast<size_t>(x) * 4u;
          for (size_t c = 0; c < 4u; ++c) {
            const int diff =
                std::abs(static_cast<int>(got[px + c]) - static_cast<int>(ref[px + c]));
            if (diff > max_diff) max_diff = diff;
          }
          if (force_opaque) {
            EXPECT_EQ(got[px + 3u], 0xFFu);
          }
        }
        // Stride padding bytes must remain completely untouched.
        for (uint32_t p = tc.dw * 4u; p < dst_stride; ++p) {
          EXPECT_EQ(got[row_off + p], 0x5Au);
        }
      }
      EXPECT_LE(max_diff, 1) << "fmt=" << fi << " " << tc.sw << "x" << tc.sh << "->" << tc.dw
                             << "x" << tc.dh << " avx2=" << detail::HasCaptureAvx2Runtime();
    }
  }

  // 5. CompositeCursorBitmapToBgraRaw with padded dst_stride matches tightly-packed output.
  {
    std::vector<uint8_t> cursor(4u * 4u * 4u, 0u);
    for (uint32_t i = 0; i < 16u; ++i) {
      cursor[i * 4u + 0u] = 240u;
      cursor[i * 4u + 1u] = 40u;
      cursor[i * 4u + 2u] = 10u;
      cursor[i * 4u + 3u] = 128u;
    }
    std::vector<uint8_t> tight(32u * 32u * 4u, 0x20u);
    constexpr uint32_t kPaddedStride = 32u * 4u + 16u;
    std::vector<uint8_t> padded(kPaddedStride * 32u, 0x20u);
    ASSERT_TRUE(CompositeCursorBitmapToBgra(cursor.data(), 4u, 4u, 16u, PixelFormat32::kRgba, 12,
                                            10, 0, 0, 32u, 32u, 32u, 32u, &tight));
    ASSERT_TRUE(CompositeCursorBitmapToBgraRaw(cursor.data(), 4u, 4u, 16u, PixelFormat32::kRgba, 12,
                                               10, 0, 0, 32u, 32u, 32u, 32u, padded.data(),
                                               kPaddedStride));
    for (uint32_t y = 0; y < 32u; ++y) {
      EXPECT_EQ(std::memcmp(tight.data() + static_cast<size_t>(y) * 32u * 4u,
                            padded.data() + static_cast<size_t>(y) * kPaddedStride, 32u * 4u),
                0);
    }
  }

  // 6. LoopbackServiceBridge accounts bgra_bytes from stride*height on zero-copy borrowed frames.
  {
    LoopbackServiceBridge bridge("borrowed-test");
    std::vector<uint8_t> raw_src(16u * 8u * 4u, 0x42u);
    CapturedFrame borrowed{};
    borrowed.object_id = 77u;
    borrowed.timestamp_ms = 1234;
    borrowed.frame_index = 1u;
    borrowed.width = 8u;
    borrowed.height = 4u;
    borrowed.stride = 8u * 4u;
    borrowed.borrowed_src_pixels = raw_src.data();
    borrowed.borrowed_src_width = 16u;
    borrowed.borrowed_src_height = 8u;
    borrowed.borrowed_src_stride = 16u * 4u;
    borrowed.borrowed_src_format = static_cast<uint32_t>(PixelFormat32::kBgrx);
    ASSERT_TRUE(bridge.SubmitCapturedFrame(borrowed));

    CapturedFrame empty_frame{};
    empty_frame.object_id = 77u;
    empty_frame.width = 8u;
    empty_frame.height = 4u;
    empty_frame.stride = 8u * 4u;
    ASSERT_TRUE(bridge.SubmitCapturedFrame(empty_frame));

    const auto recorded = bridge.SubmittedFrames();
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(recorded[0].bgra_bytes, 8u * 4u * 4u);
    EXPECT_EQ(recorded[1].bgra_bytes, 0u);
  }
}

TEST(CapturePipelineTest, PortalRestoreTokensRejectSymlinkAndUsePrivate0700Fallback) {
  const auto root = std::filesystem::temp_directory_path() /
                    ("openpico_symlink_test_" + std::to_string(static_cast<int64_t>(::getpid())));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  ASSERT_TRUE(std::filesystem::create_directories(root, ec));

  // 1. Pre-placed symlink target must NEVER be read or overwritten (O_NOFOLLOW + lstat).
  const auto victim = root / "victim.json";
  const auto symlink_path = root / "portal_tokens.json";
  {
    std::ofstream out(victim);
    out << R"({"monitor":"secret-victim"})";
  }
  std::filesystem::create_symlink(victim, symlink_path, ec);
  ASSERT_FALSE(ec);

  EXPECT_TRUE(LoadPortalRestoreToken(symlink_path, "monitor").empty());
  EXPECT_FALSE(SavePortalRestoreToken(symlink_path, "monitor", "attacker-overwrite"));
  {
    std::ifstream in(victim);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content, R"({"monitor":"secret-victim"})");
  }

  // 2. Fallback /tmp path creates a 0700 UID-owned subdir and fails closed if hijacked by symlink.
  const uid_t uid = ::geteuid();
  const auto fallback = ResolvePortalTokenFilePath("", "", uid, root);
  ASSERT_FALSE(fallback.empty());
  EXPECT_EQ(fallback.filename(), "portal_tokens.json");
  struct stat dir_st{};
  ASSERT_EQ(::lstat(fallback.parent_path().c_str(), &dir_st), 0);
  EXPECT_TRUE(S_ISDIR(dir_st.st_mode));
  EXPECT_EQ(dir_st.st_uid, uid);
  EXPECT_EQ(dir_st.st_mode & 0777, 0700u);

  // Replace private dir with a symlink -> ResolvePortalTokenFilePath must fail closed (empty path).
  const auto hijack_root = root / "hijack";
  ASSERT_TRUE(std::filesystem::create_directories(hijack_root, ec));
  const auto hijack_dir = hijack_root / ("openpicoconnect_" + std::to_string(uid));
  std::filesystem::create_symlink(root, hijack_dir, ec);
  ASSERT_FALSE(ec);
  EXPECT_TRUE(ResolvePortalTokenFilePath("", "", uid, hijack_root).empty());

  std::filesystem::remove_all(root, ec);
}

TEST(ClipboardTest, SubprocessReapBoundsHungChildAndAllowsLarge1MiBWrite) {
  // 1. Child closes stdout (EOF) then hangs 10 s -> bounded reap must terminate promptly (< 1 s).
  const char* const hang_argv[] = {"/bin/sh", "-c", "printf hello; exec 1>&-; sleep 10", nullptr};
  std::vector<uint8_t> out;
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(detail::RunClipboardSubprocessRead(hang_argv, /*timeout_ms=*/120, 4096u, &out));
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_LT(elapsed_ms, 1000) << "RunClipboardSubprocessRead hung on post-EOF stalled child";

  // 2. Large 1 MiB write gets a dedicated post-EOF exit grace window (zero premature SIGKILL).
  const std::vector<uint8_t> large_payload(kMaxClipboardPayloadBytes, 0x5Au);
  const char* const sink_argv[] = {"/bin/sh", "-c", "cat >/dev/null", nullptr};
  EXPECT_TRUE(detail::RunClipboardSubprocessWrite(sink_argv, large_payload, /*timeout_ms=*/1500,
                                                  /*exit_grace_ms=*/400));

  // 3. Child exiting shortly after EOF succeeds cleanly within post-EOF grace window.
  const char* const slow_exit_argv[] = {"/bin/sh", "-c", "cat >/dev/null; sleep 0.05", nullptr};
  const std::vector<uint8_t> small_payload = {'o', 'k'};
  EXPECT_TRUE(detail::RunClipboardSubprocessWrite(slow_exit_argv, small_payload,
                                                  /*timeout_ms=*/100, /*exit_grace_ms=*/400));
}

TEST(WaylandDisplayProbeTest, HyprlandSwayKdeAndWlrootsParsers) {
  // 1. Hyprland (`hyprctl -j monitors`): multi-monitor, HiDPI, fractional Hz, disabled skipped.
  const std::string hypr_json = R"([
    {
      "id": 0, "name": "DP-1", "model": "LG ULTRAGEAR",
      "width": 3840, "height": 2160, "refreshRate": 143.9989,
      "x": 0, "y": 0, "scale": 1.5, "transform": 0,
      "focused": true, "disabled": false,
      "availableModes": ["3840x2160@144.00Hz", "3840x2160@60.00Hz", "2560x1440@120.00Hz"]
    },
    {
      "id": 1, "name": "HDMI-A-1", "description": "Side Monitor",
      "width": 2560, "height": 1440, "refreshRate": 59.95,
      "x": 2560, "y": 0, "scale": 1.0, "transform": 1,
      "focused": false, "disabled": false,
      "availableModes": ["2560x1440@60.00Hz"]
    },
    {
      "id": 2, "name": "DP-2", "width": 1920, "height": 1080,
      "refreshRate": 60.0, "disabled": true
    }
  ])";
  const auto hypr = ParseHyprctlMonitorsJson(hypr_json);
  ASSERT_EQ(hypr.size(), 2u);
  EXPECT_EQ(hypr[0].name, "LG ULTRAGEAR");
  EXPECT_TRUE(hypr[0].primary);
  EXPECT_EQ(hypr[0].refresh_rate, 144u);
  EXPECT_EQ(hypr[0].rotate_deg, 0u);
  ASSERT_EQ(hypr[0].supported_resolutions.size(), 2u);
  EXPECT_DOUBLE_EQ(hypr[0].supported_resolutions[hypr[0].current_resolution_index].width, 3840.0);
  EXPECT_DOUBLE_EQ(hypr[0].supported_resolutions[hypr[0].current_resolution_index].scale, 1.5);
  EXPECT_EQ(hypr[1].name, "Side Monitor");
  EXPECT_FALSE(hypr[1].primary);
  EXPECT_EQ(hypr[1].refresh_rate, 60u);
  EXPECT_EQ(hypr[1].rotate_deg, 90u);
  EXPECT_DOUBLE_EQ(hypr[1].coord_x, 2560.0);
  EXPECT_TRUE(ParseHyprctlMonitorsJson("{not-json").empty());
  EXPECT_TRUE(ParseHyprctlMonitorsJson("{}").empty());

  // 2. Sway (`swaymsg -t get_outputs`): millihertz refresh, HiDPI, inactive skipped, transform.
  const std::string sway_json = R"([
    {
      "name": "DP-1", "model": "DELL U2723QE", "active": true,
      "primary": false, "focused": true, "scale": 2.0, "transform": "flipped-270",
      "rect": {"x": 0, "y": 0, "width": 1920, "height": 1080},
      "current_mode": {"width": 3840, "height": 2160, "refresh": 59997},
      "modes": [
        {"width": 3840, "height": 2160, "refresh": 59997},
        {"width": 1920, "height": 1080, "refresh": 60000}
      ]
    },
    {
      "name": "DP-2", "model": "Unknown", "active": true,
      "scale": 1.0, "transform": "normal",
      "rect": {"x": 1920, "y": 0, "width": 2560, "height": 1440},
      "current_mode": {"width": 2560, "height": 1440, "refresh": 144001}
    },
    {
      "name": "HDMI-A-1", "active": false,
      "current_mode": {"width": 1920, "height": 1080, "refresh": 60000}
    }
  ])";
  const auto sway = ParseSwayOutputsJson(sway_json);
  ASSERT_EQ(sway.size(), 2u);
  EXPECT_EQ(sway[0].name, "DELL U2723QE");
  EXPECT_TRUE(sway[0].primary);
  EXPECT_EQ(sway[0].refresh_rate, 60u);
  EXPECT_EQ(sway[0].rotate_deg, 270u);
  EXPECT_DOUBLE_EQ(sway[0].supported_resolutions[sway[0].current_resolution_index].width, 3840.0);
  EXPECT_DOUBLE_EQ(sway[0].supported_resolutions[sway[0].current_resolution_index].scale, 2.0);
  EXPECT_EQ(sway[1].name, "DP-2");
  EXPECT_EQ(sway[1].refresh_rate, 144u);
  EXPECT_DOUBLE_EQ(sway[1].coord_x, 1920.0);
  EXPECT_TRUE(ParseSwayOutputsJson("invalid").empty());

  // 3. KDE Plasma 6 (`kscreen-doctor -j`): ANSI prefix, priority primary, KScreen rotation masks.
  const std::string kde_json =
      "\x1b[01;32m"
      R"({
    "outputs": [
      {
        "id": 1, "name": "HDMI-A-1", "connected": true, "enabled": true, "priority": 2,
        "pos": {"x": 3840, "y": 0}, "scale": 1.0, "rotation": 4, "currentModeId": "2",
        "preferredModes": ["2"],
        "modes": [
          {"id": "1", "refreshRate": 60.0, "size": {"width": 1920, "height": 1080}},
          {"id": "2", "refreshRate": 119.98, "size": {"width": 2560, "height": 1440}}
        ]
      },
      {
        "id": 2, "name": "DP-1", "connected": true, "enabled": true, "priority": 1,
        "pos": {"x": 0, "y": 0}, "scale": 1.25, "rotation": 8, "currentModeId": 10,
        "preferredModes": [10],
        "modes": [
          {"id": 10, "refreshRate": 143.85, "size": {"width": 3840, "height": 2160}}
        ]
      },
      {
        "id": 3, "name": "DP-2", "connected": false, "enabled": true, "priority": 3,
        "size": {"width": 1920, "height": 1080}
      },
      {
        "id": 4, "name": "eDP-1", "connected": true, "enabled": false, "priority": 4,
        "size": {"width": 1920, "height": 1080}
      }
    ]
  })"
      "\x1b[0m";
  const auto kde = ParseKscreenDoctorJson(kde_json);
  ASSERT_EQ(kde.size(), 2u);
  EXPECT_EQ(kde[0].name, "HDMI-A-1");
  EXPECT_FALSE(kde[0].primary);
  EXPECT_EQ(kde[0].rotate_deg, 180u);
  EXPECT_EQ(kde[0].refresh_rate, 120u);
  EXPECT_DOUBLE_EQ(kde[0].supported_resolutions[kde[0].current_resolution_index].width, 2560.0);
  EXPECT_EQ(kde[1].name, "DP-1");
  EXPECT_TRUE(kde[1].primary);
  EXPECT_EQ(kde[1].rotate_deg, 270u);
  EXPECT_EQ(kde[1].refresh_rate, 144u);
  EXPECT_DOUBLE_EQ(kde[1].supported_resolutions[kde[1].current_resolution_index].scale, 1.25);
  EXPECT_TRUE(ParseKscreenDoctorJson("not-json").empty());

  // 4. Generic wlroots (`wlr-randr --json`): current/preferred flags, disabled skipped.
  const std::string wlr_json = R"([
    {
      "name": "DP-3", "model": "ASUS ROG", "enabled": true,
      "position": {"x": 0, "y": 0}, "transform": "180", "scale": 1.5,
      "modes": [
        {"width": 3840, "height": 2160, "refresh": 164.96, "preferred": true, "current": true},
        {"width": 2560, "height": 1440, "refresh": 144.0, "preferred": false, "current": false}
      ]
    },
    {
      "name": "HDMI-A-2", "enabled": false,
      "modes": [{"width": 1920, "height": 1080, "refresh": 60.0, "current": true}]
    }
  ])";
  const auto wlr = ParseWlrRandrJson(wlr_json);
  ASSERT_EQ(wlr.size(), 1u);
  EXPECT_EQ(wlr[0].name, "ASUS ROG");
  EXPECT_TRUE(wlr[0].primary);
  EXPECT_EQ(wlr[0].refresh_rate, 165u);
  EXPECT_EQ(wlr[0].rotate_deg, 180u);
  ASSERT_EQ(wlr[0].supported_resolutions.size(), 2u);
  EXPECT_DOUBLE_EQ(wlr[0].supported_resolutions[0].scale, 1.5);
  EXPECT_TRUE(ParseWlrRandrJson("[]").empty());
  EXPECT_TRUE(ParseWlrRandrJson("{bad").empty());
}

TEST(WaylandDisplayProbeTest, DrmSysfsFallbackAndBoundedProbeSubprocess) {
  const auto root =
      std::filesystem::temp_directory_path() /
      ("openpico_drm_sysfs_test_" + std::to_string(static_cast<int64_t>(::getpid())));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);

  auto write_file = [](const std::filesystem::path& p, std::string_view text) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p);
    out << text;
  };

  // Connected + enabled with duplicate 4K mode lines (matches real Linux DRM sysfs).
  write_file(root / "card0-DP-1" / "status", "connected\n");
  write_file(root / "card0-DP-1" / "enabled", "enabled\n");
  write_file(root / "card0-DP-1" / "modes",
             "3840x2160\n3840x2160\n2560x1440\n1920x1080@120\nbadmode\n");

  // Connected but disabled -> must be excluded.
  write_file(root / "card0-HDMI-A-1" / "status", "connected\n");
  write_file(root / "card0-HDMI-A-1" / "enabled", "disabled\n");
  write_file(root / "card0-HDMI-A-1" / "modes", "1920x1080\n");

  // Disconnected -> excluded.
  write_file(root / "card0-DP-2" / "status", "disconnected\n");
  write_file(root / "card0-DP-2" / "enabled", "disabled\n");

  // Virtual Writeback connector -> excluded even if connected/enabled.
  write_file(root / "card1-Writeback-1" / "status", "connected\n");
  write_file(root / "card1-Writeback-1" / "enabled", "enabled\n");
  write_file(root / "card1-Writeback-1" / "modes", "1920x1080\n");

  // Connected without `enabled` file -> accepted (minimal sysfs fallback).
  write_file(root / "card1-DP-2" / "status", "connected\n");
  write_file(root / "card1-DP-2" / "modes", "2560x1440@144\n1920x1080\n");

  const auto displays = EnumerateDrmSysfsDisplays(root);
  ASSERT_EQ(displays.size(), 2u);
  EXPECT_EQ(displays[0].name, "DP-1");
  EXPECT_TRUE(displays[0].primary);
  EXPECT_DOUBLE_EQ(displays[0].coord_x, 0.0);
  ASSERT_EQ(displays[0].supported_resolutions.size(), 3u);
  EXPECT_DOUBLE_EQ(displays[0].supported_resolutions[0].width, 3840.0);
  EXPECT_DOUBLE_EQ(displays[0].supported_resolutions[0].height, 2160.0);
  EXPECT_TRUE(displays[0].supported_resolutions[0].preferred);

  EXPECT_EQ(displays[1].name, "DP-2");
  EXPECT_FALSE(displays[1].primary);
  EXPECT_DOUBLE_EQ(displays[1].coord_x, 3840.0);
  EXPECT_EQ(displays[1].refresh_rate, 144u);
  ASSERT_EQ(displays[1].supported_resolutions.size(), 2u);

  std::filesystem::remove_all(root, ec);

  // Bounded fork+execvp+poll subprocess probe checks (no shell/popen).
  std::string cmd_out;
  const char* const ok_argv[] = {"/bin/sh", "-c", "printf '[1,2,3]'", nullptr};
  EXPECT_TRUE(detail::RunDisplayProbeCommand(ok_argv, 1000, 4096u, &cmd_out));
  EXPECT_EQ(cmd_out, "[1,2,3]");

  const char* const missing_argv[] = {"openpico_nonexistent_probe_tool_xyz", nullptr};
  EXPECT_FALSE(detail::RunDisplayProbeCommand(missing_argv, 500, 4096u, &cmd_out));

  const char* const hang_argv[] = {"/bin/sh", "-c", "sleep 10", nullptr};
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_FALSE(detail::RunDisplayProbeCommand(hang_argv, 120, 4096u, &cmd_out));
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_LT(elapsed_ms, 1000);

  EXPECT_TRUE(detail::IsExecutableInPath("/bin/sh"));
  EXPECT_FALSE(detail::IsExecutableInPath("openpico_nonexistent_probe_tool_xyz"));
}

TEST(CapturePortabilityTest, OsReleaseSingleDoubleQuotingAndUinputHints) {
  const std::string sample =
      "NAME='Arch Linux'\r\n"
      "ID=arch\n"
      "PRETTY_NAME=\"Ubuntu \\\"24.04\\\" \\\\ LTS\"\n"
      "VERSION_ID='24.11'\n";
  EXPECT_EQ(detail::ParseOsReleaseValueFromText(sample, "NAME"), "Arch Linux");
  EXPECT_EQ(detail::ParseOsReleaseValueFromText(sample, "ID"), "arch");
  EXPECT_EQ(detail::ParseOsReleaseValueFromText(sample, "PRETTY_NAME"),
            "Ubuntu \"24.04\" \\ LTS");
  EXPECT_EQ(detail::ParseOsReleaseValueFromText(sample, "VERSION_ID"), "24.11");
  EXPECT_TRUE(detail::ParseOsReleaseValueFromText(sample, "MISSING").empty());

  const std::string_view enoent_hint = detail::FormatUinputFailureHint(ENOENT);
  EXPECT_NE(enoent_hint.find("modprobe uinput"), std::string_view::npos);
  const std::string_view eacces_hint = detail::FormatUinputFailureHint(EACCES);
  EXPECT_NE(eacces_hint.find("99-pico-vr.rules"), std::string_view::npos);
  EXPECT_NE(eacces_hint.find("uaccess"), std::string_view::npos);
  const std::string_view eperm_hint = detail::FormatUinputFailureHint(EPERM);
  EXPECT_NE(eperm_hint.find("99-pico-vr.rules"), std::string_view::npos);
  EXPECT_TRUE(detail::FormatUinputFailureHint(0).empty());
}

TEST(ClipboardTransportModeTest, AvoidsFocusStealingWlPasteOnGnomeWayland) {
  // wlroots / KDE Plasma 6 / Hyprland / Sway expose zwlr_data_control_manager_v1 -> focus-safe.
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/true,
                                                 /*has_wayland_data_control=*/true,
                                                 /*has_x11_display=*/true),
            detail::ClipboardTransportMode::kWaylandDataControl);
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/true,
                                                 /*has_wayland_data_control=*/true,
                                                 /*has_x11_display=*/false),
            detail::ClipboardTransportMode::kWaylandDataControl);

  // GNOME Mutter lacks zwlr_data_control_manager_v1: MUST route via XWayland bridge (never
  // focus-stealing wl-paste xdg_toplevel popups that force IBus/Fcitx5 IME commits!).
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/true,
                                                 /*has_wayland_data_control=*/false,
                                                 /*has_x11_display=*/true),
            detail::ClipboardTransportMode::kX11);

  // Pure GNOME Wayland without XWayland: disable OS clipboard polling rather than stealing focus.
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/true,
                                                 /*has_wayland_data_control=*/false,
                                                 /*has_x11_display=*/false),
            detail::ClipboardTransportMode::kNone);

  // Native X11 and headless environments.
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/false,
                                                 /*has_wayland_data_control=*/false,
                                                 /*has_x11_display=*/true),
            detail::ClipboardTransportMode::kX11);
  EXPECT_EQ(detail::SelectClipboardTransportMode(/*has_wayland=*/false,
                                                 /*has_wayland_data_control=*/false,
                                                 /*has_x11_display=*/false),
            detail::ClipboardTransportMode::kNone);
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
  EXPECT_GE(power, 0);  // Desktop host should report AC (1) or Battery (0), never error (-1)
  // WP-7 §8.1 row 36: loopback & missing IP return 1 (not -1!).
  EXPECT_EQ(net_lo, kNetTypeOtherOrWifi);
  EXPECT_EQ(net_missing, kNetTypeOtherOrWifi);

  // Live GPU monitor probe on this host (headless CI VMs/containers may expose 0 DRM GPUs).
  auto gpu_backend = CreateBestGpuMonitorBackend();
  ASSERT_NE(gpu_backend, nullptr);
  const auto sample = gpu_backend->QueryMetrics();
  if (!gpus.empty()) {
    EXPECT_TRUE(sample.valid);
    EXPECT_FALSE(sample.gpu_name.empty());
    EXPECT_GE(sample.percent_3d, 0.0);
    EXPECT_LE(sample.percent_3d, 100.0);
  }
  gpu_backend->Shutdown();

  std::cout << "[LiveHostProbe] OS=" << os_name << " (" << os_ver << ") | GPUs=" << gpus.size()
            << " [0]=" << (gpus.empty() ? std::string("none") : gpus[0]) << " | Driver=" << driver
            << " | Power=" << power << " | Monitor=" << gpu_backend->Name() << " ("
            << sample.gpu_name << ", 3d=" << sample.percent_3d << "%, enc=" << sample.percent_encode
            << "%, mem=" << sample.percent_memory << "%) | Codecs: " << codecs.summary << "\n";
}

}  // namespace
}  // namespace openpico::capture
