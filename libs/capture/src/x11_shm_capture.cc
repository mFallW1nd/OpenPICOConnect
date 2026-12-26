#include "openpico/capture/capture_backend.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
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
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#endif

namespace openpico::capture {
namespace {

#if defined(OPENPICO_HAS_X11)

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
              d.refresh_rate = 60;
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
    if (width <= 0.0 || height <= 0.0 || fps <= 0) return false;
    StopCapture(object_id);

    Display* dpy = XOpenDisplay(nullptr);
    if (dpy == nullptr) return false;

    const int scr = DefaultScreen(dpy);
    const Window root = DefaultRootWindow(dpy);
    const auto w = static_cast<uint32_t>(std::min<double>(width, DisplayWidth(dpy, scr)));
    const auto h = static_cast<uint32_t>(std::min<double>(height, DisplayHeight(dpy, scr)));
    if (w == 0 || h == 0) {
      XCloseDisplay(dpy);
      return false;
    }

    auto worker = std::make_unique<Worker>();
    worker->object_id = object_id;
    worker->width = w;
    worker->height = h;
    const int32_t eff_fps = std::max<int32_t>(1, fps + kCaptureFpsHeadroom);
    worker->interval_ms = std::max<int64_t>(1, 1000 / eff_fps);
    worker->on_frame = std::move(on_frame);
    worker->on_error_stopped = std::move(on_error_stopped);
    worker->dpy = dpy;
    worker->root = root;

    if (XShmQueryExtension(dpy) != 0) {
      const auto depth = static_cast<unsigned int>(DefaultDepth(dpy, scr));
      worker->shm_img = XShmCreateImage(dpy, DefaultVisual(dpy, scr), depth, ZPixmap, nullptr,
                                        &worker->shm_info, w, h);
      if (worker->shm_img != nullptr) {
        const size_t bytes =
            static_cast<size_t>(worker->shm_img->bytes_per_line) * static_cast<size_t>(h);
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

    int dmg_ev = 0;
    int dmg_err = 0;
    if (XDamageQueryExtension(dpy, &dmg_ev, &dmg_err) != 0) {
      worker->damage = XDamageCreate(dpy, root, XDamageReportNonEmpty);
    }

    Worker* raw_worker = worker.get();
    worker->thread = std::jthread([raw_worker](std::stop_token st) {
      uint32_t slot = 0;
      while (!st.stop_requested()) {
        if (XShmGetImage(raw_worker->dpy, raw_worker->root, raw_worker->shm_img, 0, 0, AllPlanes) ==
            0) {
          if (raw_worker->on_error_stopped) {
            raw_worker->on_error_stopped(raw_worker->object_id);
          }
          break;
        }
        CapturedFrame frame{};
        frame.object_id = raw_worker->object_id;
        frame.timestamp_ms = base::TimestampMs();
        frame.width = raw_worker->width;
        frame.height = raw_worker->height;
        frame.stride = static_cast<uint32_t>(raw_worker->shm_img->bytes_per_line);
        frame.ring_slot = slot;
        slot = (slot + 1u) % kCaptureFrameRingSlots;
        frame.image.type = common::GraphicsImageType::kInvalid;
        frame.image.handle = 0;
        const size_t total = static_cast<size_t>(frame.stride) * frame.height;
        frame.bgra_pixels.resize(total);
        std::memcpy(frame.bgra_pixels.data(), raw_worker->shm_img->data, total);
        if (raw_worker->on_frame) raw_worker->on_frame(frame);
        std::this_thread::sleep_for(std::chrono::milliseconds(raw_worker->interval_ms));
      }
    });

    std::lock_guard<std::mutex> lock(mutex_);
    workers_[object_id] = std::move(worker);
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::unique_ptr<Worker> worker;
    {
      std::lock_guard<std::mutex> lock(mutex_);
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
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t interval_ms = 16;
    Display* dpy = nullptr;
    Window root = 0;
    XImage* shm_img = nullptr;
    XShmSegmentInfo shm_info{};
    bool shm_attached = false;
    Damage damage = 0;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    std::jthread thread;
  };

  static void DestroyWorker(std::unique_ptr<Worker> w) {
    if (w == nullptr) return;
    w->thread.request_stop();
    if (w->thread.joinable()) w->thread.join();
    if (w->dpy != nullptr) {
      if (w->damage != 0) XDamageDestroy(w->dpy, w->damage);
      if (w->shm_attached) XShmDetach(w->dpy, &w->shm_info);
      if (w->shm_info.shmaddr != nullptr) shmdt(w->shm_info.shmaddr);
      if (w->shm_img != nullptr) XDestroyImage(w->shm_img);
      XCloseDisplay(w->dpy);
    }
  }

  mutable std::mutex mutex_;
  std::atomic<bool> show_cursor_{false};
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
