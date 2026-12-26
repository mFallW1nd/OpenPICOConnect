#include "openpico/capture/core_handler.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <regex>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/capture/system_info.h"
#include "openpico/common/remote_config_store.h"

namespace openpico::capture {
namespace {

spdlog::level::level_enum MapLogLevel(int32_t level) noexcept {
  switch (level) {
    case 0:
      return spdlog::level::trace;
    case 1:
      return spdlog::level::debug;
    case 2:
      return spdlog::level::info;
    case 3:
      return spdlog::level::warn;
    case 4:
      return spdlog::level::err;
    default:
      return spdlog::level::info;
  }
}

}  // namespace

class CoreHandler::MaintenanceLoop {
 public:
  MaintenanceLoop(std::shared_ptr<CaptureSessionController> cap_ctrl,
                  std::shared_ptr<InputProcessor> in_proc)
      : cap_ctrl_(std::move(cap_ctrl)), in_proc_(std::move(in_proc)) {}

  ~MaintenanceLoop() { Stop(); }

  void Start(int64_t interval_ms) {
    const int64_t tick_ms = interval_ms > 0 ? interval_ms : 50;
    {
      std::lock_guard<std::mutex> lock(wake_mutex_);
      running_.store(true, std::memory_order_release);
    }
    thread_ = std::jthread([this, tick_ms](std::stop_token st) {
      while (!st.stop_requested() && running_.load(std::memory_order_acquire)) {
        {
          std::unique_lock<std::mutex> lock(wake_mutex_);
          wake_cv_.wait_for(lock, std::chrono::milliseconds(tick_ms), [this, &st]() {
            return st.stop_requested() || !running_.load(std::memory_order_acquire);
          });
        }
        if (st.stop_requested() || !running_.load(std::memory_order_acquire)) break;
        const int64_t now_ms = base::TimestampMs();
        if (cap_ctrl_ != nullptr) {
          cap_ctrl_->FlushPendingRestarts(now_ms);
        }
        if (in_proc_ != nullptr) {
          in_proc_->TickKeyHoldRepeat(now_ms);
          in_proc_->TickCursorPoll(now_ms);
          in_proc_->TickMouseLostCheck(now_ms);
          in_proc_->TickOutgoingTimers(now_ms);
        }
      }
    });
  }

  void Stop() {
    {
      std::lock_guard<std::mutex> lock(wake_mutex_);
      running_.store(false, std::memory_order_release);
    }
    wake_cv_.notify_all();
    if (thread_.joinable()) {
      thread_.request_stop();
      thread_.join();
    }
  }

 private:
  std::shared_ptr<CaptureSessionController> cap_ctrl_;
  std::shared_ptr<InputProcessor> in_proc_;
  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  std::atomic<bool> running_{false};
  std::jthread thread_;
};

CoreHandler::CoreHandler() = default;

CoreHandler::~CoreHandler() {
  (void)Finalize();
}

void CoreHandler::ConfigureDependencies(CoreHandlerDependencies deps) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  pending_deps_ = std::move(deps);
  has_pending_deps_ = true;
}

void CoreHandler::SetConnectToServiceCallback(ConnectToServiceCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.connect_to_service = cb;
}

void CoreHandler::SetDisconnectFromServiceCallback(DisconnectFromServiceCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.disconnect_from_service = cb;
}

void CoreHandler::SetReceiveJsonEventCallback(ReceiveJsonEventCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.receive_json_event = cb;
}

void CoreHandler::SetVirtualDisplayAddedCallback(VirtualDisplayAddedCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.virtual_display_added = cb;
}

void CoreHandler::SetVirtualDisplayRemovedCallback(VirtualDisplayRemovedCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.virtual_display_removed = cb;
}

void CoreHandler::SetCaptureSourceSizeChangeCallback(CaptureSourceSizeChangeCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.capture_source_size_change = cb;
}

void CoreHandler::SetCaptureErrorStoppedCallback(CaptureErrorStoppedCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.capture_error_stopped = cb;
}

void CoreHandler::SetUpdateGPUUtilizationCallback(UpdateGPUUtilizationCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.update_gpu_utilization = cb;
}

void CoreHandler::SetUpdateClipboardCallback(UpdateClipboardCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.update_clipboard = cb;
}

void CoreHandler::SetPcUserActivityChangedCallback(PcUserActivityChangedCallbackFn cb) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  callbacks_.pc_user_activity_changed = cb;
}

void CoreHandler::NotifyPcUserActivityChanged(const char* s0, const char* s1, uint64_t u2,
                                              int64_t i3) {
  PcUserActivityChangedCallbackFn cb = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cb = callbacks_.pc_user_activity_changed;
  }
  if (cb != nullptr) {
    cb(s0, s1, u2, i3);
  }
}

void CoreHandler::SetLogPrefix(const char* log_path) {
  if (log_path == nullptr) return;
  std::lock_guard<std::mutex> lock(state_mutex_);
  const std::filesystem::path p(log_path);
  log_parent_dir_ = p.parent_path();
}

void CoreHandler::SetLogLevel(int32_t level) {
  base::SetLogLevel(MapLogLevel(level));
}

void CoreHandler::RequestScreenCapturePermission(bool reset) {
  std::shared_ptr<ICaptureBackend> backend;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    backend = capture_backend_;
  }
  if (backend != nullptr) {
    backend->RequestPermission(reset);
    RefreshCaptureObjectList();
  }
}

int32_t CoreHandler::Initialize() {
  std::lock_guard<std::mutex> mon_lock(monitor_lifecycle_mutex_);
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (initialized_) {
    return -1;
  }

  // WP-7 §2.1: Enforce exact 7 required non-null callbacks (return -2 if any missing).
  if (callbacks_.connect_to_service == nullptr || callbacks_.disconnect_from_service == nullptr ||
      callbacks_.receive_json_event == nullptr ||
      callbacks_.capture_source_size_change == nullptr ||
      callbacks_.capture_error_stopped == nullptr ||
      callbacks_.update_gpu_utilization == nullptr || callbacks_.update_clipboard == nullptr) {
    return -2;
  }

  // Load initial remote_config.json if log prefix parent was provided (WP-7 §3.1).
  if (!log_parent_dir_.empty()) {
    const auto cfg_path = log_parent_dir_ / "remote_config" / "remote_config.json";
    if (std::filesystem::exists(cfg_path)) {
      (void)common::RemoteConfigStore::GetInstance().UpdateFromFile(cfg_path);
    }
  }

  // Reset HMD control state machine flags & cached client id.
  cached_client_id_.clear();
  hmd_wearing_ = false;
  auto_enter_desktop_streaming_ = true;
  steamvr_streaming_ = false;
  hmd_control_loaded_ = false;
  peer_disconnecting_ = false;
  keyboard_forward_enabled_ = true;

  // Wire injected or default Linux backends.
  CoreHandlerDependencies deps{};
  const bool has_injected_deps = has_pending_deps_;
  if (has_pending_deps_) {
    deps = std::move(pending_deps_);
    has_pending_deps_ = false;
  }
  codec_probe_override_ = std::move(deps.codec_probe_override);
  // Privacy-safe default: clipboard sync stays disabled until explicitly enabled via
  // SetClipboardSyncEnabled(true), ChangeConfigEvent({"clipboard": true}), or test injection.
  enable_background_clipboard_poll_ =
      has_injected_deps ? deps.enable_background_clipboard_poll : false;
  clipboard_sync_enabled_.store(enable_background_clipboard_poll_, std::memory_order_release);
  enable_maintenance_timer_ = deps.enable_maintenance_timer;
  maintenance_tick_interval_ms_ =
      deps.maintenance_tick_interval_ms > 0 ? deps.maintenance_tick_interval_ms : 50;
  gpu_poll_interval_ms_ = deps.gpu_poll_interval_ms;

  frames_submitted_.store(0, std::memory_order_relaxed);
  frames_dropped_.store(0, std::memory_order_relaxed);
  motion_events_logged_.store(0, std::memory_order_relaxed);
  input_device_events_logged_.store(0, std::memory_order_relaxed);
  controller_events_logged_.store(0, std::memory_order_relaxed);
  xr_shell_events_logged_.store(0, std::memory_order_relaxed);

  service_bridge_ = deps.service_bridge != nullptr ? std::move(deps.service_bridge)
                                                   : CreateDefaultServiceBridge();
  capture_backend_ = deps.capture_backend != nullptr ? std::move(deps.capture_backend)
                                                     : CreateBestCaptureBackend();
  auto vd_backend = deps.virtual_display_backend != nullptr
                        ? std::move(deps.virtual_display_backend)
                        : CreateBestVirtualDisplayBackend();
  input_backend_ =
      deps.input_backend != nullptr ? std::move(deps.input_backend) : CreateBestInputBackend();
  auto clip_backend = deps.clipboard_backend != nullptr ? std::move(deps.clipboard_backend)
                                                        : CreateLinuxClipboardBackend();
  auto gpu_backend = deps.gpu_monitor_backend != nullptr ? std::move(deps.gpu_monitor_backend)
                                                         : CreateBestGpuMonitorBackend();

  const std::string_view cap_name =
      capture_backend_ != nullptr ? capture_backend_->Name() : "none";
  const std::string_view in_name = input_backend_ != nullptr ? input_backend_->Name() : "none";
  const std::string_view vd_name = vd_backend != nullptr ? vd_backend->Name() : "none";
  const std::string_view clip_name = clip_backend != nullptr ? clip_backend->Name() : "none";

  if (input_backend_ != nullptr) {
    const auto in_res = input_backend_->Initialize();
    if (!in_res.ok()) {
      OPENPICO_LOG_WARN("CoreHandler: input backend '{}' initialize failed (code={})", in_name,
                        in_res.code());
    }
  }

  OPENPICO_LOG_INFO(
      "CoreHandler: initialized (capture='{}', input='{}', virtual_display='{}', clipboard='{}', "
      "clip_poll={}, maint_ms={})",
      cap_name, in_name, vd_name, clip_name, enable_background_clipboard_poll_,
      enable_maintenance_timer_ ? maintenance_tick_interval_ms_ : 0);

  center_queue_ = std::make_shared<base::TaskQueue>("Center", 1);
  background_worker_ = std::make_shared<base::TaskQueue>("BackgroundWorker", 1);
  center_queue_->Start();
  background_worker_->Start();

  virtual_display_manager_ = std::make_shared<VirtualDisplayManager>(std::move(vd_backend));

  capture_controller_ = std::make_shared<CaptureSessionController>(capture_backend_);
  capture_controller_->SetCallbacks(
      [this](const CapturedFrame& frame) {
        std::shared_ptr<ICoreServiceBridge> bridge;
        std::shared_ptr<IInputBackend> in_backend;
        std::shared_ptr<InputProcessor> proc;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          bridge = service_bridge_;
          in_backend = input_backend_;
          proc = input_processor_;
        }
        if (bridge != nullptr) {
          if (bridge->SubmitCapturedFrame(frame)) {
            frames_submitted_.fetch_add(1u, std::memory_order_relaxed);
          } else {
            const uint64_t drops = frames_dropped_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (drops <= 5u || (drops % 60u) == 0u) {
              OPENPICO_LOG_WARN(
                  "CoreHandler: SubmitCapturedFrame dropped frame #{} (object_id={} {}x{} "
                  "submitted={})",
                  drops, frame.object_id, frame.width, frame.height,
                  frames_submitted_.load(std::memory_order_relaxed));
            }
          }
        }
        if (frame.cursor_style.has_value() && proc != nullptr) {
          proc->TickCursorPoll(frame.timestamp_ms, frame.cursor_style);
        }
      },
      [this](uint64_t object_id) {
        // Dispatch asynchronously onto center_queue_ so a callback that calls StopCapture() or
        // StopCaptureAll() NEVER self-joins inside PipeWire or X11 capture worker threads.
        std::shared_ptr<base::TaskQueue> center_q;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          center_q = center_queue_;
        }
        if (center_q != nullptr) {
          center_q->Post([this, object_id]() {
            CaptureErrorStoppedCallbackFn cb = nullptr;
            {
              std::lock_guard<std::mutex> l(state_mutex_);
              if (!initialized_) return;
              cb = callbacks_.capture_error_stopped;
            }
            if (cb != nullptr) cb(object_id);
          });
        }
      },
      [this](double w, double h, uint64_t object_id) {
        CaptureSourceSizeChangeCallbackFn cb = nullptr;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          cb = callbacks_.capture_source_size_change;
        }
        if (cb != nullptr) cb(w, h, object_id);
      });

  // Initial physical display enumeration BEFORE wiring callbacks (avoids re-entrant lock and
  // suppresses spurious CaptureObjectListChanged during Initialize()).
  if (capture_backend_ != nullptr) {
    auto displays = capture_backend_->EnumerateDisplays();
    for (const auto& d : displays) {
      const double scale = d.current_resolution_index < d.supported_resolutions.size()
                               ? d.supported_resolutions[d.current_resolution_index].scale
                               : 1.0;
      capture_controller_->MarkDisplayAvailable(d.id, scale);
    }
    virtual_display_manager_->UpdatePhysicalDisplays(std::move(displays));
  }

  virtual_display_manager_->SetCallbacks(
      [this](uint64_t internal_id, uint64_t display_id) {
        VirtualDisplayAddedCallbackFn cb = nullptr;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          cb = callbacks_.virtual_display_added;
        }
        if (cb != nullptr) cb(internal_id, display_id);
      },
      [this](bool ok, uint64_t display_id) {
        VirtualDisplayRemovedCallbackFn cb = nullptr;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          cb = callbacks_.virtual_display_removed;
        }
        if (cb != nullptr) cb(ok, display_id);
      },
      [this]() {
        // Synthetic Core -> JS event "CaptureObjectListChanged" (WP-7 §3.2).
        ReceiveJsonEventCallbackFn cb = nullptr;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          cb = callbacks_.receive_json_event;
        }
        if (cb != nullptr) cb("CaptureObjectListChanged", "{}");
      });

  input_processor_ = std::make_shared<InputProcessor>(input_backend_);
  input_processor_->SetCallbacks(
      [this](const common::InputDeviceEvent& ev) {
        std::shared_ptr<ICoreServiceBridge> bridge;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          bridge = service_bridge_;
        }
        if (bridge != nullptr) {
          (void)bridge->SendInputDeviceEvent(ev);
        }
      },
      [this](std::string_view shortcut) { OnShortcutTriggered(shortcut); },
      [this](MouseCursorStyle style) {
        std::shared_ptr<ICoreServiceBridge> bridge;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          bridge = service_bridge_;
        }
        if (bridge != nullptr) {
          (void)bridge->SendMouseCursorStyle(style);
        }
      },
      [this](bool show) {
        std::shared_ptr<ICaptureBackend> cap;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          cap = capture_backend_;
        }
        if (cap != nullptr) {
          cap->SetShowCursor(show);
        }
      });

  clipboard_monitor_ = std::make_shared<ClipboardMonitor>(std::move(clip_backend));
  if (enable_background_clipboard_poll_) {
    clipboard_monitor_->Start([this](std::string_view mime, std::string_view tag,
                                     std::span<const uint8_t> data) {
      if (!clipboard_sync_enabled_.load(std::memory_order_acquire)) return;
      std::shared_ptr<ICoreServiceBridge> bridge;
      {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (!initialized_) return;
        bridge = service_bridge_;
      }
      if (bridge != nullptr) {
        (void)bridge->SendClipboardUpdate(mime, tag, data);
      }
    });
  }

  gpu_monitor_ = std::make_shared<GpuMonitor>(std::move(gpu_backend));

  service_bridge_->SetObserver(this);

  initialized_ = true;
  if (virtual_display_manager_ != nullptr && input_processor_ != nullptr) {
    const auto displays = virtual_display_manager_->GetAllDisplays();
    std::vector<DisplayGeometry> geoms;
    geoms.reserve(displays.size());
    for (const auto& d : displays) {
      double w = 1920.0;
      double h = 1080.0;
      double scale = 1.0;
      if (d.current_resolution_index < d.supported_resolutions.size()) {
        const auto& m = d.supported_resolutions[d.current_resolution_index];
        if (m.width > 0.0 && m.height > 0.0) {
          w = m.width;
          h = m.height;
          scale = m.scale > 0.0 ? m.scale : 1.0;
        }
      }
      if (d.type != DisplayType::kVirtual && scale > 0.0) {
        w /= scale;
        h /= scale;
      }
      if (d.rotate_deg == 90u || d.rotate_deg == 270u) {
        std::swap(w, h);
      }
      geoms.push_back(DisplayGeometry{d.id, d.coord_x, d.coord_y, w, h, d.primary});
    }
    input_processor_->SetDisplayGeometries(std::move(geoms));
  }
  if (enable_maintenance_timer_) {
    maintenance_loop_ = std::make_shared<MaintenanceLoop>(capture_controller_, input_processor_);
    maintenance_loop_->Start(maintenance_tick_interval_ms_);
  }
  return 0;
}

int32_t CoreHandler::Finalize() {
  std::shared_ptr<MaintenanceLoop> maint;
  std::shared_ptr<base::TaskQueue> center_q;
  std::shared_ptr<base::TaskQueue> bg_q;
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> cap_ctrl;
  std::shared_ptr<VirtualDisplayManager> vd_mgr;
  std::shared_ptr<GpuMonitor> gpu_mon;
  std::shared_ptr<ClipboardMonitor> clip_mon;
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> in_proc;
  std::shared_ptr<ICoreServiceBridge> bridge;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) {
      return 0;
    }
    initialized_ = false;
    clipboard_sync_enabled_.store(false, std::memory_order_release);
    cached_client_id_.clear();
    hmd_wearing_ = false;
    steamvr_streaming_ = false;
    hmd_control_loaded_ = false;
    peer_disconnecting_ = false;

    maint = std::move(maintenance_loop_);
    center_q = std::move(center_queue_);
    bg_q = std::move(background_worker_);
    cap_ctrl = std::move(capture_controller_);
    cap_backend = std::move(capture_backend_);
    vd_mgr = std::move(virtual_display_manager_);
    gpu_mon = std::move(gpu_monitor_);
    clip_mon = std::move(clipboard_monitor_);
    in_proc = std::move(input_processor_);
    in_backend = std::move(input_backend_);
    bridge = std::move(service_bridge_);
    codec_probe_override_ = nullptr;
  }

  // Strictly ordered teardown (zero destructor races / use-after-free):
  // 0. Stop periodic maintenance timer before tearing down capture/input controllers.
  if (maint != nullptr) {
    maint->Stop();
    maint.reset();
  }
  // 1. Disconnect observer & stop producer threads first.
  if (bridge != nullptr) {
    bridge->SetObserver(nullptr);
    (void)bridge->Disconnect();
  }
  if (cap_ctrl != nullptr) {
    cap_ctrl->SetCallbacks(nullptr, nullptr, nullptr);
    cap_ctrl->Shutdown();
  }
  if (cap_backend != nullptr) cap_backend->StopAll();
  {
    // Serialize monitor Stop() against concurrent StartGPUMonitor() / SetClipboardSyncEnabled()
    // so no newly spawned polling thread can outlive Finalize() and dereference freed `this`.
    std::lock_guard<std::mutex> mon_lock(monitor_lifecycle_mutex_);
    if (gpu_mon != nullptr) gpu_mon->Stop();
    if (clip_mon != nullptr) clip_mon->Stop();
  }
  // 2. Drain & stop task queues BEFORE tearing down input / virtual displays.
  if (center_q != nullptr) center_q->Stop();
  if (bg_q != nullptr) bg_q->Stop();
  // 3. Tear down input backend & virtual displays.
  if (in_proc != nullptr) {
    in_proc->SetCallbacks(nullptr, nullptr, nullptr, nullptr);
    in_proc->ReleaseAllRemoteInputs();
    in_proc->DeactivateHmdControl();
  }
  if (in_backend != nullptr) {
    in_backend->StopCapture();
    in_backend->Shutdown();
  }
  if (vd_mgr != nullptr) {
    vd_mgr->SetCallbacks(nullptr, nullptr, nullptr);
    vd_mgr->RestoreAllPrivacy();
    vd_mgr->RemoveAllVirtualDisplays();
  }
  // 4. Release dependent controllers strictly before their underlying backends.
  cap_ctrl.reset();
  cap_backend.reset();
  in_proc.reset();
  in_backend.reset();
  return 0;
}

const char* CoreHandler::GetClientId() {
  std::shared_ptr<ICoreServiceBridge> bridge;
  std::string cid;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    bridge = service_bridge_;
    cid = cached_client_id_;
  }
  if (bridge != nullptr) {
    cid = bridge->GetClientId();
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (initialized_) {
      cached_client_id_ = cid;
    }
  }
  thread_local std::string tls_client_id;
  tls_client_id = cid;
  return tls_client_id.c_str();
}

int32_t CoreHandler::ConnectToService() {
  std::shared_ptr<ICoreServiceBridge> bridge;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_ || service_bridge_ == nullptr) return -1;
    bridge = service_bridge_;
  }
  return bridge->Connect();
}

int32_t CoreHandler::DisconnectFromService() {
  std::shared_ptr<ICoreServiceBridge> bridge;
  std::shared_ptr<InputProcessor> in_proc;
  HmdControlTransition transition{};
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_ || service_bridge_ == nullptr) return -1;
    steamvr_streaming_ = false;
    hmd_wearing_ = false;
    peer_disconnecting_ = false;
    transition = ComputeHmdControlTransitionLocked();
    bridge = service_bridge_;
    in_proc = input_processor_;
  }
  if (in_proc != nullptr) in_proc->ReleaseAllRemoteInputs();
  ApplyHmdControlTransition(std::move(transition));
  return bridge->Disconnect();
}

bool CoreHandler::ParseAutoEnterDesktopStreaming(std::string_view payload) noexcept {
  // Exact WP-7 §3.2 regex: "?auto_enter_desktop_streaming\\?"\s*:\s*false (default true).
  try {
    static const std::regex kFalsePattern(
        R"re("?auto_enter_desktop_streaming\\?"\s*:\s*false)re", std::regex::ECMAScript);
    const std::string s(payload);
    return !std::regex_search(s, kFalsePattern);
  } catch (...) {
    return true;
  }
}

int32_t CoreHandler::SendJsonEvent(const char* type, size_t type_len, const char* json,
                                   size_t json_len) {
  if (type == nullptr || json == nullptr) return -1;
  const std::string_view type_sv(type, type_len);
  const std::string_view json_sv(json, json_len);

  std::shared_ptr<ICoreServiceBridge> bridge;
  std::shared_ptr<base::TaskQueue> center_q;
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> in_proc;
  bool set_peer_disconnecting = false;
  std::optional<bool> post_auto_enter;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_ || service_bridge_ == nullptr) return -1;
    bridge = service_bridge_;
    center_q = center_queue_;

    // WP-7 §3.2 outgoing JSON hooks.
    if (type_sv == "DisconnectFromPeerDeviceRequest") {
      peer_disconnecting_ = true;
      in_backend = input_backend_;
      in_proc = input_processor_;
      set_peer_disconnecting = true;
    } else if (type_sv == "ConnectToExternalDeviceResponse" &&
               json_sv.find("Success") != std::string_view::npos) {
      post_auto_enter = ParseAutoEnterDesktopStreaming(json_sv);
    }
  }
  if (type_sv == "ChangeConfigEvent") {
    ApplyClipboardSettingFromJson(json_sv);
  }
  if (set_peer_disconnecting && in_proc != nullptr) {
    in_proc->SetPeerDisconnecting(true);
  }
  if (post_auto_enter.has_value() && center_q != nullptr) {
    const bool auto_enter = *post_auto_enter;
    center_q->Post([this, auto_enter]() {
      std::shared_ptr<IInputBackend> local_in_backend;
      std::shared_ptr<InputProcessor> local_in_proc;
      HmdControlTransition transition{};
      {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (!initialized_) return;
        hmd_wearing_ = true;
        auto_enter_desktop_streaming_ = auto_enter;
        peer_disconnecting_ = false;
        local_in_backend = input_backend_;
        local_in_proc = input_processor_;
        transition = ComputeHmdControlTransitionLocked();
      }
      if (local_in_proc != nullptr) {
        local_in_proc->SetPeerDisconnecting(false);
      }
      ApplyHmdControlTransition(std::move(transition));
    });
  }
  return bridge->SendJsonEvent(type_sv, json_sv);
}

bool CoreHandler::IsValidRemoteConfigKey(std::string_view key) noexcept {
  // Matches SplitRemoteConfigPath (WP-7 §3.1): reject empty key or empty '|'-delimited segments.
  if (key.empty()) return false;
  if (key.front() == '|' || key.back() == '|') return false;
  return key.find("||") == std::string_view::npos;
}

int32_t CoreHandler::GetRemoteConfigIntValue(const char* key, int32_t default_val) const {
  if (key == nullptr || !IsValidRemoteConfigKey(key)) return default_val;
  return static_cast<int32_t>(
      common::RemoteConfigStore::GetInstance().GetInt(key, static_cast<int64_t>(default_val)));
}

int64_t CoreHandler::GetRemoteConfigInt64Value(const char* key, int64_t default_val) const {
  if (key == nullptr || !IsValidRemoteConfigKey(key)) return default_val;
  return common::RemoteConfigStore::GetInstance().GetInt(key, default_val);
}

float CoreHandler::GetRemoteConfigFloatValue(const char* key, float default_val) const {
  if (key == nullptr || !IsValidRemoteConfigKey(key)) return default_val;
  return static_cast<float>(
      common::RemoteConfigStore::GetInstance().GetDouble(key, static_cast<double>(default_val)));
}

double CoreHandler::GetRemoteConfigDoubleValue(const char* key, double default_val) const {
  if (key == nullptr || !IsValidRemoteConfigKey(key)) return default_val;
  return common::RemoteConfigStore::GetInstance().GetDouble(key, default_val);
}

size_t CoreHandler::GetRemoteConfigStringValue(const char* key, const char* default_val,
                                               char* out_buf, size_t out_buf_size) const {
  const std::string_view def_sv = default_val != nullptr ? std::string_view(default_val) : "";
  std::string value(def_sv);
  if (key != nullptr && IsValidRemoteConfigKey(key)) {
    value = common::RemoteConfigStore::GetInstance().GetString(key, def_sv);
  }
  if (out_buf != nullptr && out_buf_size > 0) {
    const size_t to_copy = std::min(out_buf_size - 1, value.size());
    if (to_copy > 0) {
      std::memcpy(out_buf, value.data(), to_copy);
    }
    out_buf[to_copy] = '\0';
  }
  // WP-7 §2.4: Returns required bytes INCLUDING NUL terminator.
  return value.size() + 1;
}

bool CoreHandler::IsRemoteConfigCodeSwitchEnabled(const char* key, bool default_val) const {
  if (key == nullptr || !IsValidRemoteConfigKey(key)) return default_val;
  return common::RemoteConfigStore::GetInstance().IsCodeSwitchEnabled(key, default_val);
}

void CoreHandler::RefreshCaptureObjectList() {
  std::shared_ptr<ICaptureBackend> cap;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cap = capture_backend_;
    ctrl = capture_controller_;
    vd = virtual_display_manager_;
  }
  if (cap != nullptr && vd != nullptr) {
    auto displays = cap->EnumerateDisplays();
    if (ctrl != nullptr) {
      for (const auto& d : displays) {
        const double scale = d.current_resolution_index < d.supported_resolutions.size()
                                 ? d.supported_resolutions[d.current_resolution_index].scale
                                 : 1.0;
        ctrl->MarkDisplayAvailable(d.id, scale);
      }
    }
    vd->UpdatePhysicalDisplays(std::move(displays));
    SyncInputDisplayGeometries();
  }
}

void CoreHandler::GetCaptureObjectList(CaptureObject* out_arr, uint64_t* in_out_count) {
  if (out_arr == nullptr || in_out_count == nullptr) return;
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_ || virtual_display_manager_ == nullptr) {
      *in_out_count = 0;
      return;
    }
    vd = virtual_display_manager_;
  }
  const auto objs = vd->BuildCaptureObjects();
  const uint64_t cap = *in_out_count;
  const uint64_t count = std::min<uint64_t>(cap, static_cast<uint64_t>(objs.size()));
  for (uint64_t i = 0; i < count; ++i) {
    out_arr[i] = objs[static_cast<size_t>(i)];
  }
  *in_out_count = count;
}

void CoreHandler::AddVirtualDisplay(uint32_t fps, uint64_t internal_id) {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
    vd = virtual_display_manager_;
  }
  if (vd != nullptr) {
    const uint64_t id = vd->AddVirtualDisplay(fps, internal_id);
    if (id != kInvalidDisplayId && ctrl != nullptr) {
      ctrl->MarkDisplayAvailable(id, 2.0);
    }
    SyncInputDisplayGeometries();
  }
}

void CoreHandler::RemoveVirtualDisplay(uint64_t display_id) {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
    vd = virtual_display_manager_;
  }
  if (ctrl != nullptr) {
    ctrl->Stop(display_id, base::TimestampMs());
    ctrl->MarkDisplayUnavailable(display_id);
  }
  if (vd != nullptr) {
    (void)vd->RemoveVirtualDisplay(display_id);
    SyncInputDisplayGeometries();
  }
}

bool CoreHandler::SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return false;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
    vd = virtual_display_manager_;
  }
  if (vd == nullptr) return false;
  const bool ok = vd->SetResolutionForDisplay(display_id, res_index);
  if (ok) {
    if (ctrl != nullptr) {
      ctrl->NotifyResizeCooldown(display_id, base::TimestampMs());
    }
    SyncInputDisplayGeometries();
  }
  return ok;
}

bool CoreHandler::SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count) {
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return false;
    vd = virtual_display_manager_;
  }
  const bool ok = vd != nullptr && vd->SetOriginForDisplay(origins, count);
  if (ok) SyncInputDisplayGeometries();
  return ok;
}

bool CoreHandler::ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count) {
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return false;
    vd = virtual_display_manager_;
  }
  return vd != nullptr && vd->ArrangeDisplaysHorizontally(origins, count);
}

bool CoreHandler::SetPrivacyForDisplay(uint64_t display_id, int32_t state) {
  std::shared_ptr<VirtualDisplayManager> vd;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return false;
    vd = virtual_display_manager_;
  }
  if (vd == nullptr) return false;
  const bool ok = vd->SetPrivacyForDisplay(display_id, static_cast<PrivacyState>(state));
  if (ok) {
    RefreshCaptureObjectList();
  }
  return ok;
}

bool CoreHandler::StartCapture(uint64_t object_id, double width, double height, int32_t fps) {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return false;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
  }
  SyncInputDisplayGeometries();
  return ctrl != nullptr && ctrl->Start(object_id, width, height, fps, base::TimestampMs());
}

void CoreHandler::StopCapture(uint64_t object_id) {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  if (ctrl != nullptr) {
    ctrl->Stop(object_id, base::TimestampMs());
    if (ctrl->ActiveWorkerCount() == 0 && proc != nullptr) {
      proc->ResetKeyboard();
    }
  }
}

void CoreHandler::StopCaptureAll() {
  std::shared_ptr<ICaptureBackend> cap_backend;
  std::shared_ptr<CaptureSessionController> ctrl;
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cap_backend = capture_backend_;
    ctrl = capture_controller_;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  if (ctrl != nullptr) ctrl->StopAll();
  if (proc != nullptr) proc->ResetKeyboard();
}

void CoreHandler::StartGPUMonitor(GPUInfo* out_info) {
  std::lock_guard<std::mutex> mon_lock(monitor_lifecycle_mutex_);
  std::shared_ptr<GpuMonitor> mon;
  int64_t interval_ms = kGpuMonitorPollIntervalMs;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) {
      if (out_info != nullptr) std::memset(out_info, 0, sizeof(GPUInfo));
      return;
    }
    mon = gpu_monitor_;
    interval_ms = gpu_poll_interval_ms_;
  }
  if (mon != nullptr) {
    mon->Start(
        out_info,
        [this](const GPUUtilization& util) {
          UpdateGPUUtilizationCallbackFn cb = nullptr;
          {
            std::lock_guard<std::mutex> l(state_mutex_);
            if (!initialized_) return;
            cb = callbacks_.update_gpu_utilization;
          }
          if (cb != nullptr) cb(&util);
        },
        interval_ms);
  }
}

void CoreHandler::StopGPUMonitor() {
  std::lock_guard<std::mutex> mon_lock(monitor_lifecycle_mutex_);
  std::shared_ptr<GpuMonitor> mon;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    mon = gpu_monitor_;
  }
  if (mon != nullptr) mon->Stop();
}

int32_t CoreHandler::StartSteamVRAppCheck() {
  return 0;  // Stub matching WP-7 §2.6
}

void CoreHandler::StopSteamVRAppCheck() {
  // No-op matching WP-7 §2.6
}

bool CoreHandler::CheckIfSupportSuchCodecType(int32_t codec_type) const {
  const auto codec = static_cast<CodecType>(codec_type);
  std::function<bool(CodecType)> override_fn;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    override_fn = codec_probe_override_;
  }
  if (override_fn) return override_fn(codec);
  return SystemInfo::CheckCodecSupport(codec);
}

int64_t CoreHandler::GetClipboardChangeCount() {
  std::shared_ptr<ClipboardMonitor> clip;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    clip = clipboard_monitor_;
  }
  if (clip != nullptr) return clip->GetChangeCount();
  return 0;
}

void CoreHandler::SendClipboardUpdate(const char* mime, const char* tag, const uint8_t* data,
                                      size_t len) {
  if (mime == nullptr) {
    OPENPICO_LOG_WARN("SendClipboardUpdate: no mime type");
    return;
  }
  std::shared_ptr<ICoreServiceBridge> bridge;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    bridge = service_bridge_;
  }
  if (bridge != nullptr) {
    const std::string_view tag_sv = tag != nullptr ? std::string_view(tag) : "";
    const std::span<const uint8_t> bytes =
        (data != nullptr && len > 0) ? std::span<const uint8_t>(data, len)
                                     : std::span<const uint8_t>{};
    (void)bridge->SendClipboardUpdate(mime, tag_sv, bytes);
  }
}

void CoreHandler::SetClipboardSyncEnabled(bool enabled) {
  std::lock_guard<std::mutex> mon_lock(monitor_lifecycle_mutex_);
  std::shared_ptr<ClipboardMonitor> clip;
  bool prev = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    enable_background_clipboard_poll_ = enabled;
    if (!initialized_) {
      clipboard_sync_enabled_.store(false, std::memory_order_release);
      return;
    }
    prev = clipboard_sync_enabled_.exchange(enabled, std::memory_order_acq_rel);
    clip = clipboard_monitor_;
  }
  if (clip == nullptr) return;
  if (enabled) {
    if (!prev) {
      OPENPICO_LOG_INFO("CoreHandler: clipboard sync enabled (starting ClipboardMonitor)");
      clip->Start([this](std::string_view mime, std::string_view tag,
                         std::span<const uint8_t> data) {
        if (!clipboard_sync_enabled_.load(std::memory_order_acquire)) return;
        std::shared_ptr<ICoreServiceBridge> bridge;
        {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          bridge = service_bridge_;
        }
        if (bridge != nullptr) {
          (void)bridge->SendClipboardUpdate(mime, tag, data);
        }
      });
    }
  } else {
    if (prev) {
      OPENPICO_LOG_INFO("CoreHandler: clipboard sync disabled (stopping ClipboardMonitor)");
    }
    clip->Stop();
  }
}

bool CoreHandler::IsClipboardSyncEnabled() const noexcept {
  return clipboard_sync_enabled_.load(std::memory_order_acquire);
}

void CoreHandler::ApplyClipboardSettingFromJson(std::string_view json) {
  if (json.empty()) return;
  auto extract_clipboard = [](const nlohmann::json& obj) -> std::optional<bool> {
    if (!obj.is_object()) return std::nullopt;
    if (obj.contains("clipboard") && obj["clipboard"].is_boolean()) {
      return obj["clipboard"].get<bool>();
    }
    if (obj.contains("desktop") && obj["desktop"].is_object() &&
        obj["desktop"].contains("clipboard") && obj["desktop"]["clipboard"].is_boolean()) {
      return obj["desktop"]["clipboard"].get<bool>();
    }
    return std::nullopt;
  };
  try {
    const auto parsed = nlohmann::json::parse(json);
    if (!parsed.is_object()) return;
    if (const auto direct = extract_clipboard(parsed); direct.has_value()) {
      SetClipboardSyncEnabled(*direct);
      return;
    }
    for (const char* nested_key : {"contents", "config"}) {
      if (parsed.contains(nested_key) && parsed[nested_key].is_string()) {
        const auto inner = nlohmann::json::parse(parsed[nested_key].get<std::string>());
        if (const auto nested = extract_clipboard(inner); nested.has_value()) {
          SetClipboardSyncEnabled(*nested);
          return;
        }
      }
    }
  } catch (...) {
    // Non-JSON or partial ChangeConfigEvent payload: keep existing clipboard setting.
  }
}

void CoreHandler::OnShortcutTriggered(std::string_view shortcut) {
  std::shared_ptr<base::TaskQueue> center_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    center_q = center_queue_;
  }
  if (center_q != nullptr) {
    std::string payload(shortcut);
    center_q->Post([this, payload = std::move(payload)]() {
      (void)SendJsonEvent("UnConnectJsonCommandEvent", 25u, payload.c_str(), payload.size());
    });
  }
}

bool CoreHandler::IsInitialized() const noexcept {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return initialized_;
}

HmdControlStateSnapshot CoreHandler::HmdControlState() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return HmdControlStateSnapshot{
      .hmd_wearing = hmd_wearing_,
      .auto_enter_desktop_streaming = auto_enter_desktop_streaming_,
      .steamvr_streaming = steamvr_streaming_,
      .hmd_control_loaded = hmd_control_loaded_,
      .peer_disconnecting = peer_disconnecting_,
      .keyboard_forward_enabled = keyboard_forward_enabled_,
  };
}

std::shared_ptr<InputProcessor> CoreHandler::GetInputProcessor() const noexcept {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return input_processor_;
}

std::shared_ptr<VirtualDisplayManager> CoreHandler::GetVirtualDisplayManager() const noexcept {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return virtual_display_manager_;
}

std::shared_ptr<CaptureSessionController> CoreHandler::GetCaptureController() const noexcept {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return capture_controller_;
}

void CoreHandler::WaitForPendingTasks() {
  std::shared_ptr<base::TaskQueue> center_q;
  std::shared_ptr<base::TaskQueue> bg_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    center_q = center_queue_;
    bg_q = background_worker_;
  }
  auto drain_queue = [](std::shared_ptr<base::TaskQueue> q) {
    if (q == nullptr || !q->IsRunning() || q->IsCurrentThread()) return;
    auto promise = std::make_shared<std::promise<void>>();
    auto fut = promise->get_future();
    q->Post([p = std::move(promise)]() { p->set_value(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      if (fut.wait_for(std::chrono::milliseconds(5)) == std::future_status::ready) {
        return;
      }
      if (!q->IsRunning()) {
        // Queue stopped concurrently; give an already-running handler a short final grace slice
        // before returning cleanly (shared_ptr<promise> avoids stack UAF if dropped unrun).
        (void)fut.wait_for(std::chrono::milliseconds(20));
        return;
      }
    }
  };
  drain_queue(std::move(center_q));
  drain_queue(std::move(bg_q));
}

void CoreHandler::OnConnectToService(int32_t err, std::string_view client_id) {
  std::shared_ptr<base::TaskQueue> center_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cached_client_id_.assign(client_id);
    center_q = center_queue_;
  }
  if (center_q != nullptr) {
    std::string cid(client_id);
    center_q->Post([this, err, cid = std::move(cid)]() {
      ConnectToServiceCallbackFn cb = nullptr;
      {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (!initialized_) return;
        cb = callbacks_.connect_to_service;
      }
      if (cb != nullptr) cb(err, cid.c_str());
      // WP-7 §3.1: Auto-request remote config refresh upon successful connect.
      if (err == 0) {
        (void)SendJsonEvent("RemoteConfigUpdateRequest", 25u, "{}", 2u);
      }
    });
  }
}

void CoreHandler::OnDisconnectFromService(int32_t err) {
  std::shared_ptr<base::TaskQueue> center_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    center_q = center_queue_;
  }
  if (center_q != nullptr) {
    center_q->Post([this, err]() {
      DisconnectFromServiceCallbackFn cb = nullptr;
      std::shared_ptr<InputProcessor> in_proc;
      HmdControlTransition transition{};
      {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (!initialized_) return;
        steamvr_streaming_ = false;
        hmd_wearing_ = false;
        peer_disconnecting_ = false;
        in_proc = input_processor_;
        transition = ComputeHmdControlTransitionLocked();
        cb = callbacks_.disconnect_from_service;
      }
      if (in_proc != nullptr) in_proc->ReleaseAllRemoteInputs();
      ApplyHmdControlTransition(std::move(transition));
      if (cb != nullptr) cb(err);
    });
  }
}

void CoreHandler::OnReceiveJsonEvent(std::string_view type, std::string_view json) {
  std::shared_ptr<base::TaskQueue> center_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    center_q = center_queue_;
  }
  if (center_q != nullptr) {
    center_q->Post([this, t = std::string(type), j = std::string(json)]() mutable {
      HandleIncomingJsonOnCenter(std::move(t), std::move(j));
    });
  }
}

void CoreHandler::HandleIncomingJsonOnCenter(std::string type, std::string json) {
  // 1. RemoteConfigChangedEvent: consumed internally, async reload on BackgroundWorker (WP-7 §3.2).
  if (type == "RemoteConfigChangedEvent") {
    try {
      const auto parsed = nlohmann::json::parse(json);
      if (parsed.is_object() && parsed.contains("file_path") && parsed["file_path"].is_string()) {
        LoadRemoteConfigFromFileAsync(parsed["file_path"].get<std::string>());
      }
    } catch (const std::exception& ex) {
      OPENPICO_LOG_WARN("Failed to parse RemoteConfigChangedEvent: {}", ex.what());
    }
    return;
  }

  // 2. DynamicCommandEvent: check nested pc_peer_disconnecting (consumed) vs wear/kbd toggles.
  if (type == "DynamicCommandEvent") {
    bool consumed = false;
    std::shared_ptr<IInputBackend> disc_in_backend;
    std::shared_ptr<InputProcessor> disc_in_proc;
    try {
      const auto outer = nlohmann::json::parse(json);
      if (outer.is_object() && outer.contains("command") && outer["command"].is_string()) {
        const auto inner = nlohmann::json::parse(outer["command"].get<std::string>());
        if (inner.is_object() && inner.contains("command") &&
            inner["command"] == "pc_peer_disconnecting") {
          std::lock_guard<std::mutex> l(state_mutex_);
          if (!initialized_) return;
          peer_disconnecting_ = true;
          disc_in_backend = input_backend_;
          disc_in_proc = input_processor_;
          consumed = true;
        }
      }
    } catch (...) {
      // Non-JSON or flat DynamicCommandEvent string: proceed to normal forwarding & substring checks.
    }
    if (consumed) {
      if (disc_in_proc != nullptr) {
        disc_in_proc->SetPeerDisconnecting(true);
      }
      return;
    }

    ReceiveJsonEventCallbackFn cb = nullptr;
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      cb = callbacks_.receive_json_event;
    }
    if (cb != nullptr) cb(type.c_str(), json.c_str());

    std::shared_ptr<IInputBackend> in_backend;
    std::shared_ptr<InputProcessor> in_proc;
    std::optional<bool> kbd_forward_update;
    HmdControlTransition transition{};
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      if (json.find("wearon") != std::string::npos) {
        hmd_wearing_ = true;
      } else if (json.find("wearoff") != std::string::npos) {
        hmd_wearing_ = false;
      }
      if (json.find("kbd_forward_on") != std::string::npos) {
        keyboard_forward_enabled_ = true;
        kbd_forward_update = true;
        in_backend = input_backend_;
        in_proc = input_processor_;
      } else if (json.find("kbd_forward_off") != std::string::npos) {
        keyboard_forward_enabled_ = false;
        kbd_forward_update = false;
        in_backend = input_backend_;
        in_proc = input_processor_;
      }
      transition = ComputeHmdControlTransitionLocked();
    }
    if (kbd_forward_update.has_value() && in_proc != nullptr) {
      in_proc->SetKeyboardForwardEnabled(*kbd_forward_update);
    }
    ApplyHmdControlTransition(std::move(transition));
    return;
  }

  // 3. DisconnectFromPeerDeviceRequest: set peer_disconnecting BEFORE callback, reset AFTER.
  if (type == "DisconnectFromPeerDeviceRequest") {
    ReceiveJsonEventCallbackFn cb = nullptr;
    std::shared_ptr<IInputBackend> in_backend;
    std::shared_ptr<InputProcessor> in_proc;
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      peer_disconnecting_ = true;
      in_backend = input_backend_;
      in_proc = input_processor_;
      cb = callbacks_.receive_json_event;
    }
    if (in_proc != nullptr) {
      in_proc->SetPeerDisconnecting(true);
    }
    if (cb != nullptr) cb(type.c_str(), json.c_str());
    HmdControlTransition transition{};
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      steamvr_streaming_ = false;
      hmd_wearing_ = false;
      transition = ComputeHmdControlTransitionLocked();
    }
    ApplyHmdControlTransition(std::move(transition));
    return;
  }

  // 4. DisconnectFromPeerDeviceResponse: forward, then reset state & unload HMD control.
  if (type == "DisconnectFromPeerDeviceResponse") {
    ReceiveJsonEventCallbackFn cb = nullptr;
    std::shared_ptr<InputProcessor> in_proc;
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      in_proc = input_processor_;
      cb = callbacks_.receive_json_event;
    }
    if (in_proc != nullptr) in_proc->ReleaseAllRemoteInputs();
    if (cb != nullptr) cb(type.c_str(), json.c_str());
    HmdControlTransition transition{};
    {
      std::lock_guard<std::mutex> l(state_mutex_);
      if (!initialized_) return;
      steamvr_streaming_ = false;
      hmd_wearing_ = false;
      transition = ComputeHmdControlTransitionLocked();
    }
    ApplyHmdControlTransition(std::move(transition));
    return;
  }

  if (type == "ChangeConfigEvent") {
    ApplyClipboardSettingFromJson(json);
  }

  // 5. All other events: forward to JS, then update SteamVR state if applicable.
  ReceiveJsonEventCallbackFn cb = nullptr;
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (!initialized_) return;
    cb = callbacks_.receive_json_event;
  }
  if (cb != nullptr) cb(type.c_str(), json.c_str());

  HmdControlTransition transition{};
  if (type == "StartSteamVRStreamingRequest") {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (!initialized_) return;
    steamvr_streaming_ = true;
    transition = ComputeHmdControlTransitionLocked();
  } else if (type == "StopSteamVRStreamingRequest") {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (!initialized_) return;
    steamvr_streaming_ = false;
    transition = ComputeHmdControlTransitionLocked();
  } else if (type == "UpdateSteamVRStateEvent") {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (!initialized_) return;
    if (steamvr_streaming_ && json.find("Streaming") == std::string::npos) {
      steamvr_streaming_ = false;
      transition = ComputeHmdControlTransitionLocked();
    }
  }
  ApplyHmdControlTransition(std::move(transition));
}

void CoreHandler::LoadRemoteConfigFromFileAsync(std::filesystem::path file_path) {
  std::shared_ptr<base::TaskQueue> bg_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    bg_q = background_worker_;
  }
  if (bg_q != nullptr) {
    bg_q->Post([path = std::move(file_path)]() {
      (void)common::RemoteConfigStore::GetInstance().UpdateFromFile(path);
    });
  }
}

CoreHandler::HmdControlTransition CoreHandler::ComputeHmdControlTransitionLocked() {
  // Exact WP-7 §3.2 invariant:
  // should_load = !steamvr_streaming_ && hmd_wearing_ && auto_enter_desktop_streaming_
  HmdControlTransition transition{};
  const bool should_load = !steamvr_streaming_ && hmd_wearing_ && auto_enter_desktop_streaming_;
  if (should_load && !hmd_control_loaded_) {
    hmd_control_loaded_ = true;
    transition.action = HmdControlTransition::Action::kLoad;
    transition.input_backend = input_backend_;
    transition.input_processor = input_processor_;
  } else if (!should_load && hmd_control_loaded_) {
    hmd_control_loaded_ = false;
    transition.action = HmdControlTransition::Action::kUnload;
    transition.input_backend = input_backend_;
    transition.input_processor = input_processor_;
  }
  return transition;
}

void CoreHandler::ApplyHmdControlTransition(HmdControlTransition transition) {
  if (transition.action == HmdControlTransition::Action::kLoad) {
    if (transition.input_backend != nullptr) {
      const bool started = transition.input_backend->StartCapture(
          [this](const common::InputDeviceEvent& ev) {
            std::shared_ptr<ICoreServiceBridge> bridge;
            {
              std::lock_guard<std::mutex> l(state_mutex_);
              if (!initialized_) return;
              bridge = service_bridge_;
            }
            if (bridge != nullptr) {
              (void)bridge->SendInputDeviceEvent(ev);
            }
          },
          [this](std::string_view shortcut) { OnShortcutTriggered(shortcut); });
      if (!started) {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (initialized_) {
          hmd_control_loaded_ = false;
        }
      }
    }
  } else if (transition.action == HmdControlTransition::Action::kUnload) {
    if (transition.input_processor != nullptr) {
      transition.input_processor->DeactivateHmdControl();
    }
    if (transition.input_backend != nullptr) {
      transition.input_backend->StopCapture();
    }
  }
}

void CoreHandler::SyncInputDisplayGeometries() {
  std::shared_ptr<VirtualDisplayManager> vd;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    vd = virtual_display_manager_;
    proc = input_processor_;
  }
  if (vd == nullptr || proc == nullptr) return;
  const auto displays = vd->GetAllDisplays();
  if (displays.empty()) return;

  std::vector<DisplayGeometry> geoms;
  geoms.reserve(displays.size());
  for (const auto& d : displays) {
    double w = 1920.0;
    double h = 1080.0;
    double scale = 1.0;
    if (d.current_resolution_index < d.supported_resolutions.size()) {
      const auto& m = d.supported_resolutions[d.current_resolution_index];
      if (m.width > 0.0 && m.height > 0.0) {
        w = m.width;
        h = m.height;
        scale = m.scale > 0.0 ? m.scale : 1.0;
      }
    }
    if (d.type != DisplayType::kVirtual && scale > 0.0) {
      w /= scale;
      h /= scale;
    }
    if (d.rotate_deg == 90u || d.rotate_deg == 270u) {
      std::swap(w, h);
    }
    geoms.push_back(DisplayGeometry{d.id, d.coord_x, d.coord_y, w, h, d.primary});
  }
  proc->SetDisplayGeometries(std::move(geoms));
}

void CoreHandler::OnInputDeviceEvent(const common::InputDeviceEvent& event) {
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  const uint64_t n = input_device_events_logged_.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n <= 5u) {
    OPENPICO_LOG_INFO("CoreHandler: input[InputDeviceEvent] #{} type={} keycode={} down={}", n,
                      static_cast<int32_t>(event.DeviceTypeEnum()), event.keycode, event.IsDown());
  }
  if (proc != nullptr) proc->ProcessInputDeviceEvent(event, base::TimestampMs());
}

void CoreHandler::OnMotionEvent(const MotionInputEvent& event) {
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  const uint64_t n = motion_events_logged_.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n <= 5u) {
    OPENPICO_LOG_INFO(
        "CoreHandler: input[MotionEvent] #{} display_id={} action={} subtype={} xy=({:.3f},{:.3f})"
        " scroll={:.2f}",
        n, event.display_id, event.action, event.subtype, event.x_ratio, event.y_ratio,
        event.scroll_v);
  }
  if (proc != nullptr) proc->ProcessMotionEvent(event, base::TimestampMs());
}

void CoreHandler::OnControllerButtonEvent(const common::ControllerButton& event) {
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  const uint64_t n = controller_events_logged_.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n <= 5u) {
    OPENPICO_LOG_INFO(
        "CoreHandler: input[ControllerButtonEvent] #{} side={} active={} state={:#x} "
        "joy=({:.2f},{:.2f})",
        n, static_cast<int32_t>(event.side_type), event.active, event.state, event.joystick_x,
        event.joystick_y);
  }
  if (proc != nullptr) proc->ProcessControllerButtonEvent(event, base::TimestampMs());
}

void CoreHandler::OnXrShellInputEvent(const XrShellInputEvent& event) {
  std::shared_ptr<IInputBackend> in_backend;
  std::shared_ptr<InputProcessor> proc;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    in_backend = input_backend_;
    proc = input_processor_;
  }
  const uint64_t n = xr_shell_events_logged_.fetch_add(1u, std::memory_order_relaxed) + 1u;
  if (n <= 5u) {
    OPENPICO_LOG_INFO(
        "CoreHandler: input[XrShellInputEvent] #{} kind={} btn={} down={} in_region={}", n,
        event.event_kind, event.button_code, event.down, event.in_display_region);
  }
  if (proc != nullptr) proc->ProcessXrShellInputEvent(event, base::TimestampMs());
}

void CoreHandler::OnClipboardUpdate(std::string_view mime, std::string_view tag,
                                    std::span<const uint8_t> data) {
  if (!clipboard_sync_enabled_.load(std::memory_order_acquire)) {
    OPENPICO_LOG_DEBUG("CoreHandler: ignoring remote clipboard update (clipboard sync disabled)");
    return;
  }
  UpdateClipboardCallbackFn cb = nullptr;
  std::shared_ptr<ClipboardMonitor> clip;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    cb = callbacks_.update_clipboard;
    clip = clipboard_monitor_;
  }
  if (clip != nullptr) {
    (void)clip->ApplyRemoteClipboard(mime, tag, data);
  }
  if (cb != nullptr) {
    const std::string mime_s(mime);
    const std::string tag_s(tag);
    cb(mime_s.c_str(), tag_s.c_str(), data.data(), data.size());
  }
}

void CoreHandler::OnPchEnableEvent(bool enabled) {
  OPENPICO_LOG_WARN("NotifyPCHEnableEvent({}) not expected", enabled);
}

void CoreHandler::OnPchActiveEvent(bool active, int32_t /*arg2*/) {
  std::shared_ptr<base::TaskQueue> center_q;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!initialized_) return;
    center_q = center_queue_;
  }
  if (center_q != nullptr) {
    center_q->Post([this, active]() {
      std::shared_ptr<IInputBackend> in_backend;
      std::shared_ptr<InputProcessor> proc;
      {
        std::lock_guard<std::mutex> l(state_mutex_);
        if (!initialized_) return;
        in_backend = input_backend_;
        proc = input_processor_;
      }
      if (proc != nullptr) {
        if (active) {
          proc->ActivateHmdControl();
        } else {
          proc->DeactivateHmdControl();
        }
      }
    });
  }
}

CoreHandler& GlobalCoreHandler() {
  static CoreHandler instance;
  return instance;
}

}  // namespace openpico::capture
