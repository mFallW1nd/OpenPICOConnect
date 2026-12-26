#include "openpico/capture/capture_backend.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/enums.h"

#if defined(OPENPICO_HAS_X11)
#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrandr.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#endif

namespace openpico::capture {
namespace {

#if defined(OPENPICO_HAS_X11)

uint32_t ComputeModeRefreshHz(const XRRScreenResources* res, RRMode mode_id) noexcept {
  if (res == nullptr || mode_id == 0) return 60u;
  for (int i = 0; i < res->nmode; ++i) {
    const XRRModeInfo& m = res->modes[i];
    if (m.id != mode_id) continue;
    const uint64_t denom = static_cast<uint64_t>(m.hTotal) * static_cast<uint64_t>(m.vTotal);
    if (denom > 0ULL && m.dotClock > 0UL) {
      const double hz = static_cast<double>(m.dotClock) / static_cast<double>(denom);
      if (hz >= 1.0 && hz <= 1000.0) {
        return static_cast<uint32_t>(std::lround(hz));
      }
    }
    break;
  }
  return 60u;
}

class X11ShmCapture final : public ICaptureBackend {
 public:
  X11ShmCapture() = default;
  ~X11ShmCapture() override { StopAll(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "x11-shm"; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> displays;
    Display* dpy = XOpenDisplay(nullptr);
    if (dpy == nullptr) return displays;

    const Window root = DefaultRootWindow(dpy);
    XRRScreenResources* res = XRRGetScreenResourcesCurrent(dpy, root);
    if (res != nullptr) {
      const RROutput primary_output = XRRGetOutputPrimary(dpy, root);
      for (int i = 0; i < res->noutput; ++i) {
        XRROutputInfo* out = XRRGetOutputInfo(dpy, res, res->outputs[i]);
        if (out == nullptr) continue;
        if (out->connection == RR_Connected && out->crtc != 0) {
          XRRCrtcInfo* crtc = XRRGetCrtcInfo(dpy, res, out->crtc);
          if (crtc != nullptr) {
            if (crtc->width > 0 && crtc->height > 0) {
              DisplayInfo d{};
              d.name = (out->name != nullptr) ? std::string(out->name)
                                              : ("X11 Output " + std::to_string(i + 1));
              if (IsPicoVirtualDisplayName(d.name)) {
                d.type = DisplayType::kVirtual;
              } else if (IsPicoPhysicalDisplayName(d.name)) {
                d.type = DisplayType::kPicoPhysical;
              } else {
                d.type = DisplayType::kPhysical;
              }
              d.primary = (res->outputs[i] == primary_output) || displays.empty();
              d.id = MakeCaptureObjectId(static_cast<uint32_t>(res->outputs[i]), d.type);
              d.coord_x = static_cast<double>(crtc->x);
              d.coord_y = static_cast<double>(crtc->y);
              d.supported_resolutions.push_back(DisplayModeInfo{
                  static_cast<double>(crtc->width), static_cast<double>(crtc->height), true, 1.0});
              d.current_resolution_index = 0;
              d.refresh_rate = ComputeModeRefreshHz(res, crtc->mode);
              displays.push_back(std::move(d));
            }
            XRRFreeCrtcInfo(crtc);
          }
        }
        XRRFreeOutputInfo(out);
      }
      XRRFreeScreenResources(res);
    }

    if (displays.empty()) {
      const int scr = DefaultScreen(dpy);
      DisplayInfo d{};
      d.type = DisplayType::kPhysical;
      d.primary = true;
      d.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
      d.name = "X11 Root Screen";
      d.supported_resolutions.push_back(DisplayModeInfo{
          static_cast<double>(DisplayWidth(dpy, scr)),
          static_cast<double>(DisplayHeight(dpy, scr)),
          true,
          1.0,
      });
      d.refresh_rate = 60;
      displays.push_back(std::move(d));
    }

    XCloseDisplay(dpy);
    return displays;
  }

  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback /*on_size_change*/) override {
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
        width > 16384.0 || height > 16384.0 || fps <= 0) {
      return false;
    }
    StopCapture(object_id);

    uint64_t start_stop_all_epoch = 0;
    uint64_t start_id_epoch = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      start_stop_all_epoch = stop_all_epoch_;
      start_id_epoch = per_id_stop_epoch_[object_id];
    }

    Display* dpy = XOpenDisplay(nullptr);
    if (dpy == nullptr) return false;

    const int scr = DefaultScreen(dpy);
    const Window root = DefaultRootWindow(dpy);
    int cap_x = 0;
    int cap_y = 0;
    auto cap_w = static_cast<uint32_t>(std::max(0, DisplayWidth(dpy, scr)));
    auto cap_h = static_cast<uint32_t>(std::max(0, DisplayHeight(dpy, scr)));

    // Resolve target CRTC geometry for multi-monitor X11 crop accuracy.
    const uint32_t raw_id = ExtractRawDisplayId(object_id);
    if (XRRScreenResources* res = XRRGetScreenResourcesCurrent(dpy, root); res != nullptr) {
      for (int i = 0; i < res->noutput; ++i) {
        if (static_cast<uint32_t>(res->outputs[i]) != raw_id) continue;
        XRROutputInfo* out = XRRGetOutputInfo(dpy, res, res->outputs[i]);
        if (out != nullptr) {
          if (out->connection == RR_Connected && out->crtc != 0) {
            XRRCrtcInfo* crtc = XRRGetCrtcInfo(dpy, res, out->crtc);
            if (crtc != nullptr) {
              if (crtc->width > 0 && crtc->height > 0) {
                cap_x = crtc->x;
                cap_y = crtc->y;
                cap_w = static_cast<uint32_t>(crtc->width);
                cap_h = static_cast<uint32_t>(crtc->height);
              }
              XRRFreeCrtcInfo(crtc);
            }
          }
          XRRFreeOutputInfo(out);
        }
        break;
      }
      XRRFreeScreenResources(res);
    }

    const auto dst_w = static_cast<uint32_t>(std::lround(width));
    const auto dst_h = static_cast<uint32_t>(std::lround(height));
    if (cap_w == 0 || cap_h == 0 || dst_w == 0 || dst_h == 0) {
      XCloseDisplay(dpy);
      return false;
    }

    auto worker = std::make_unique<Worker>();
    worker->object_id = object_id;
    worker->origin_x = cap_x;
    worker->origin_y = cap_y;
    worker->width = cap_w;
    worker->height = cap_h;
    worker->target_width = dst_w;
    worker->target_height = dst_h;
    const int32_t eff_fps = std::max<int32_t>(1, fps + kCaptureFpsHeadroom);
    worker->interval_ms = std::max<int64_t>(1, 1000 / eff_fps);
    worker->on_frame = std::move(on_frame);
    worker->on_error_stopped = std::move(on_error_stopped);
    worker->dpy = dpy;
    worker->root = root;

    if (XShmQueryExtension(dpy) != 0) {
      const auto depth = static_cast<unsigned int>(DefaultDepth(dpy, scr));
      worker->shm_img = XShmCreateImage(dpy, DefaultVisual(dpy, scr), depth, ZPixmap, nullptr,
                                        &worker->shm_info, cap_w, cap_h);
      if (worker->shm_img != nullptr) {
        const size_t bytes =
            static_cast<size_t>(worker->shm_img->bytes_per_line) * static_cast<size_t>(cap_h);
        worker->shm_info.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
        if (worker->shm_info.shmid >= 0) {
          void* addr = shmat(worker->shm_info.shmid, nullptr, 0);
          if (addr != reinterpret_cast<void*>(-1)) {
            worker->shm_info.shmaddr = static_cast<char*>(addr);
            worker->shm_img->data = worker->shm_info.shmaddr;
            worker->shm_info.readOnly = False;
            if (XShmAttach(dpy, &worker->shm_info) != 0) {
              worker->shm_attached = true;
            }
          }
          // Mark SHM segment for automatic removal on detach/exit.
          shmctl(worker->shm_info.shmid, IPC_RMID, nullptr);
        }
      }
    }

    if (!worker->shm_attached) {
      DestroyWorker(std::move(worker));
      return false;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_all_epoch_ != start_stop_all_epoch ||
          per_id_stop_epoch_[object_id] != start_id_epoch) {
        DestroyWorker(std::move(worker));
        return false;
      }
    }

    Worker* raw_worker = worker.get();
    worker->thread = std::jthread([raw_worker](std::stop_token st) {
      uint32_t slot = 0;
      uint32_t frame_seq = 0;
      CapturedFrame frame{};
      BgraResizeScratch resize_scratch{};
      while (!st.stop_requested()) {
        if (XShmGetImage(raw_worker->dpy, raw_worker->root, raw_worker->shm_img,
                         raw_worker->origin_x, raw_worker->origin_y, AllPlanes) == 0) {
          if (raw_worker->on_error_stopped) {
            raw_worker->on_error_stopped(raw_worker->object_id);
          }
          break;
        }
        frame.object_id = raw_worker->object_id;
        frame.timestamp_ms = base::TimestampMs();
        frame.frame_index = ++frame_seq;
        frame.width = raw_worker->target_width;
        frame.height = raw_worker->target_height;
        frame.stride = raw_worker->target_width * 4u;
        frame.ring_slot = slot;
        slot = (slot + 1u) % kCaptureFrameRingSlots;
        frame.drm_fourcc = kDrmFormatArgb8888;
        frame.drm_modifier = 0;
        frame.image.type = common::GraphicsImageType::kInvalid;
        frame.image.handle = 0;
        const auto* src = reinterpret_cast<const uint8_t*>(raw_worker->shm_img->data);
        const auto src_stride = static_cast<uint32_t>(raw_worker->shm_img->bytes_per_line);
        if (ConvertAndResizeToBgra(src, raw_worker->width, raw_worker->height, src_stride,
                                   PixelFormat32::kBgrx, raw_worker->target_width,
                                   raw_worker->target_height, &frame.bgra_pixels,
                                   &resize_scratch) &&
            raw_worker->on_frame) {
          raw_worker->on_frame(frame);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(raw_worker->interval_ms));
      }
    });

    std::unique_ptr<Worker> replaced;
    bool aborted = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_all_epoch_ != start_stop_all_epoch ||
          per_id_stop_epoch_[object_id] != start_id_epoch) {
        aborted = true;
      } else {
        if (auto it = workers_.find(object_id); it != workers_.end()) {
          replaced = std::move(it->second);
          workers_.erase(it);
        }
        workers_[object_id] = std::move(worker);
      }
    }
    if (replaced != nullptr) {
      DestroyWorker(std::move(replaced));
    }
    if (aborted) {
      DestroyWorker(std::move(worker));
      return false;
    }
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::unique_ptr<Worker> worker;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++per_id_stop_epoch_[object_id];
      auto it = workers_.find(object_id);
      if (it == workers_.end()) return;
      worker = std::move(it->second);
      workers_.erase(it);
    }
    DestroyWorker(std::move(worker));
  }

  void StopAll() override {
    std::unordered_map<uint64_t, std::unique_ptr<Worker>> all;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stop_all_epoch_;
      all.swap(workers_);
    }
    for (auto& [id, w] : all) {
      DestroyWorker(std::move(w));
    }
  }

  void SetShowCursor(bool show) override { show_cursor_.store(show, std::memory_order_release); }

  void RequestPermission(bool /*reset*/) override {}

 private:
  struct Worker {
    uint64_t object_id = 0;
    int origin_x = 0;
    int origin_y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_width = 0;
    uint32_t target_height = 0;
    int64_t interval_ms = 16;
    Display* dpy = nullptr;
    Window root = 0;
    XImage* shm_img = nullptr;
    XShmSegmentInfo shm_info{};
    bool shm_attached = false;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    std::jthread thread;

    void CleanupX11Resources() noexcept {
      if (dpy != nullptr) {
        if (shm_attached) {
          XShmDetach(dpy, &shm_info);
          shm_attached = false;
        }
        if (shm_info.shmaddr != nullptr) {
          shmdt(shm_info.shmaddr);
          shm_info.shmaddr = nullptr;
        }
        if (shm_img != nullptr) {
          XDestroyImage(shm_img);
          shm_img = nullptr;
        }
        XCloseDisplay(dpy);
        dpy = nullptr;
      }
    }

    ~Worker() {
      thread.request_stop();
      if (thread.joinable()) {
        if (thread.get_id() == std::this_thread::get_id()) {
          thread.detach();
        } else {
          thread.join();
        }
      }
      CleanupX11Resources();
    }
  };

  static void DestroyWorker(std::unique_ptr<Worker> w) {
    if (w == nullptr) return;
    w->thread.request_stop();
    if (w->thread.joinable()) {
      if (w->thread.get_id() == std::this_thread::get_id()) {
        // Guard against self-join EDEADLK -> std::terminate if a callback synchronously invokes
        // StopCapture() from inside the X11 capture thread: hand off teardown to a short reaper.
        auto holder = std::make_shared<std::unique_ptr<Worker>>(std::move(w));
        std::thread([holder]() { DestroyWorker(std::move(*holder)); }).detach();
        return;
      }
      w->thread.join();
    }
    w->CleanupX11Resources();
  }

  mutable std::mutex mutex_;
  std::atomic<bool> show_cursor_{false};
  uint64_t stop_all_epoch_ = 0;
  std::unordered_map<uint64_t, uint64_t> per_id_stop_epoch_;
  std::unordered_map<uint64_t, std::unique_ptr<Worker>> workers_;
};

#endif

}  // namespace

std::unique_ptr<ICaptureBackend> CreateX11ShmCapture() {
#if defined(OPENPICO_HAS_X11)
  return std::make_unique<X11ShmCapture>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
