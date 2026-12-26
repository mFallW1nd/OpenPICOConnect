#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "openpico/base/task_queue.h"
#include "openpico/capture/capture_backend.h"
#include "openpico/capture/capture_types.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/input_backend.h"
#include "openpico/capture/pico_connect_core_c_api.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/virtual_display_manager.h"

namespace openpico::capture {

// Injectable dependencies for CoreHandler (defaults select real Linux backends).
struct CoreHandlerDependencies {
  std::unique_ptr<ICoreServiceBridge> service_bridge;
  std::unique_ptr<ICaptureBackend> capture_backend;
  std::unique_ptr<IVirtualDisplayBackend> virtual_display_backend;
  std::unique_ptr<IInputBackend> input_backend;
  std::unique_ptr<IClipboardBackend> clipboard_backend;
  std::unique_ptr<IGpuMonitorBackend> gpu_monitor_backend;
  std::function<bool(CodecType)> codec_probe_override;
  bool enable_background_clipboard_poll = false;
  bool enable_maintenance_timer = true;
  int64_t maintenance_tick_interval_ms = 50;
  int64_t gpu_poll_interval_ms = kGpuMonitorPollIntervalMs;
};

struct CoreCallbacks {
  ConnectToServiceCallbackFn connect_to_service = nullptr;
  DisconnectFromServiceCallbackFn disconnect_from_service = nullptr;
  ReceiveJsonEventCallbackFn receive_json_event = nullptr;
  VirtualDisplayAddedCallbackFn virtual_display_added = nullptr;
  VirtualDisplayRemovedCallbackFn virtual_display_removed = nullptr;
  CaptureSourceSizeChangeCallbackFn capture_source_size_change = nullptr;
  CaptureErrorStoppedCallbackFn capture_error_stopped = nullptr;
  UpdateGPUUtilizationCallbackFn update_gpu_utilization = nullptr;
  UpdateClipboardCallbackFn update_clipboard = nullptr;
  PcUserActivityChangedCallbackFn pc_user_activity_changed = nullptr;
};

struct HmdControlStateSnapshot {
  bool hmd_wearing = false;
  bool auto_enter_desktop_streaming = true;
  bool steamvr_streaming = false;
  bool hmd_control_loaded = false;
  bool peer_disconnecting = false;
  bool keyboard_forward_enabled = true;
};

// Complete Linux implementation of libpico_connect_core (WP-7 §2–§7).
class CoreHandler final : public ICoreServiceBridgeObserver {
 public:
  CoreHandler();
  ~CoreHandler() override;

  CoreHandler(const CoreHandler&) = delete;
  CoreHandler& operator=(const CoreHandler&) = delete;

  // Dependency injection for tests or custom host embedding (call before Initialize()).
  void ConfigureDependencies(CoreHandlerDependencies deps);

  // 10 C ABI callback setters.
  void SetConnectToServiceCallback(ConnectToServiceCallbackFn cb);
  void SetDisconnectFromServiceCallback(DisconnectFromServiceCallbackFn cb);
  void SetReceiveJsonEventCallback(ReceiveJsonEventCallbackFn cb);
  void SetVirtualDisplayAddedCallback(VirtualDisplayAddedCallbackFn cb);
  void SetVirtualDisplayRemovedCallback(VirtualDisplayRemovedCallbackFn cb);
  void SetCaptureSourceSizeChangeCallback(CaptureSourceSizeChangeCallbackFn cb);
  void SetCaptureErrorStoppedCallback(CaptureErrorStoppedCallbackFn cb);
  void SetUpdateGPUUtilizationCallback(UpdateGPUUtilizationCallbackFn cb);
  void SetUpdateClipboardCallback(UpdateClipboardCallbackFn cb);
  void SetPcUserActivityChangedCallback(PcUserActivityChangedCallbackFn cb);

  // Lifecycle, logging, permissions.
  void NotifyPcUserActivityChanged(const char* s0, const char* s1, uint64_t u2, int64_t i3);
  void SetLogPrefix(const char* log_path);
  void SetLogLevel(int32_t level);
  void RequestScreenCapturePermission(bool reset);
  // Returns 0 OK, -1 already initialized, -2 missing any of the 7 required callbacks.
  int32_t Initialize();
  int32_t Finalize();
  [[nodiscard]] const char* GetClientId();

  // Service connection & JSON IPC.
  int32_t ConnectToService();
  int32_t DisconnectFromService();
  int32_t SendJsonEvent(const char* type, size_t type_len, const char* json, size_t json_len);

  // Remote config (6 typed getters, '|'-delimited, rejects empty path segments).
  [[nodiscard]] int32_t GetRemoteConfigIntValue(const char* key, int32_t default_val) const;
  [[nodiscard]] int64_t GetRemoteConfigInt64Value(const char* key, int64_t default_val) const;
  [[nodiscard]] float GetRemoteConfigFloatValue(const char* key, float default_val) const;
  [[nodiscard]] double GetRemoteConfigDoubleValue(const char* key, double default_val) const;
  [[nodiscard]] size_t GetRemoteConfigStringValue(const char* key, const char* default_val,
                                                  char* out_buf, size_t out_buf_size) const;
  [[nodiscard]] bool IsRemoteConfigCodeSwitchEnabled(const char* key, bool default_val) const;

  // Capture, virtual display & layout.
  void RefreshCaptureObjectList();
  void GetCaptureObjectList(CaptureObject* out_arr, uint64_t* in_out_count);
  void AddVirtualDisplay(uint32_t fps, uint64_t internal_id);
  void RemoveVirtualDisplay(uint64_t display_id);
  bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index);
  bool SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count);
  bool ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count);
  bool SetPrivacyForDisplay(uint64_t display_id, int32_t state);
  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps);
  void StopCapture(uint64_t object_id);
  void StopCaptureAll();

  // GPU monitor, SteamVR check, codec, clipboard.
  void StartGPUMonitor(GPUInfo* out_info);
  void StopGPUMonitor();
  int32_t StartSteamVRAppCheck();
  void StopSteamVRAppCheck();
  [[nodiscard]] bool CheckIfSupportSuchCodecType(int32_t codec_type) const;
  [[nodiscard]] int64_t GetClipboardChangeCount();
  void SendClipboardUpdate(const char* mime, const char* tag, const uint8_t* data, size_t len);
  void SetClipboardSyncEnabled(bool enabled);
  [[nodiscard]] bool IsClipboardSyncEnabled() const noexcept;

  // Synthetic shortcut trigger (emits "UnConnectJsonCommandEvent" with shortcut payload).
  void OnShortcutTriggered(std::string_view shortcut);

  // Inspection helpers for tests.
  [[nodiscard]] bool IsInitialized() const noexcept;
  [[nodiscard]] HmdControlStateSnapshot HmdControlState() const;
  [[nodiscard]] std::shared_ptr<InputProcessor> GetInputProcessor() const noexcept;
  [[nodiscard]] std::shared_ptr<VirtualDisplayManager> GetVirtualDisplayManager() const noexcept;
  [[nodiscard]] std::shared_ptr<CaptureSessionController> GetCaptureController() const noexcept;
  void WaitForPendingTasks();

  // ICoreServiceBridgeObserver overrides.
  void OnConnectToService(int32_t err, std::string_view client_id) override;
  void OnDisconnectFromService(int32_t err) override;
  void OnReceiveJsonEvent(std::string_view type, std::string_view json) override;
  void OnInputDeviceEvent(const common::InputDeviceEvent& event) override;
  void OnMotionEvent(const MotionInputEvent& event) override;
  void OnControllerButtonEvent(const common::ControllerButton& event) override;
  void OnXrShellInputEvent(const XrShellInputEvent& event) override;
  void OnClipboardUpdate(std::string_view mime, std::string_view tag,
                         std::span<const uint8_t> data) override;
  void OnPchEnableEvent(bool enabled) override;
  void OnPchActiveEvent(bool active, int32_t arg2) override;

  // Exposed helper matching WP-7 §3.1 SplitRemoteConfigPath validation.
  [[nodiscard]] static bool IsValidRemoteConfigKey(std::string_view key) noexcept;
  // Exposed helper matching WP-7 §3.2 ParseAutoEnterDesktopStreaming.
  [[nodiscard]] static bool ParseAutoEnterDesktopStreaming(std::string_view payload) noexcept;

 private:
  struct HmdControlTransition {
    enum class Action { kNone, kLoad, kUnload } action = Action::kNone;
    std::shared_ptr<IInputBackend> input_backend;
    std::shared_ptr<InputProcessor> input_processor;
  };

  class MaintenanceLoop;

  HmdControlTransition ComputeHmdControlTransitionLocked();
  void ApplyHmdControlTransition(HmdControlTransition transition);
  void SyncInputDisplayGeometries();
  void HandleIncomingJsonOnCenter(std::string type, std::string json);
  void ApplyClipboardSettingFromJson(std::string_view json);
  void LoadRemoteConfigFromFileAsync(std::filesystem::path file_path);

  // Serializes GpuMonitor / ClipboardMonitor Start/Stop against Finalize (always locked BEFORE
  // state_mutex_, never while holding state_mutex_).
  std::mutex monitor_lifecycle_mutex_;
  mutable std::mutex state_mutex_;
  CoreCallbacks callbacks_{};
  CoreHandlerDependencies pending_deps_{};
  bool has_pending_deps_ = false;

  bool initialized_ = false;
  std::filesystem::path log_parent_dir_;
  std::string cached_client_id_;
  std::function<bool(CodecType)> codec_probe_override_;
  bool enable_background_clipboard_poll_ = false;
  std::atomic<bool> clipboard_sync_enabled_{false};
  bool enable_maintenance_timer_ = true;
  int64_t maintenance_tick_interval_ms_ = 50;
  int64_t gpu_poll_interval_ms_ = kGpuMonitorPollIntervalMs;

  // Periodic maintenance loop driving CaptureSessionController & InputProcessor timers.
  std::shared_ptr<MaintenanceLoop> maintenance_loop_;

  // Runtime observability counters (rate-limited logging on hot paths).
  std::atomic<uint64_t> frames_submitted_{0};
  std::atomic<uint64_t> frames_dropped_{0};
  std::atomic<uint64_t> motion_events_logged_{0};
  std::atomic<uint64_t> input_device_events_logged_{0};
  std::atomic<uint64_t> controller_events_logged_{0};
  std::atomic<uint64_t> xr_shell_events_logged_{0};

  // HMD control state machine flags (WP-7 §3.2).
  bool hmd_wearing_ = false;
  bool auto_enter_desktop_streaming_ = true;
  bool steamvr_streaming_ = false;
  bool hmd_control_loaded_ = false;
  bool peer_disconnecting_ = false;
  bool keyboard_forward_enabled_ = true;

  // Task queues mirroring WP-7 §1.3.
  std::shared_ptr<base::TaskQueue> center_queue_;
  std::shared_ptr<base::TaskQueue> background_worker_;

  // Refcounted subsystems so concurrent callers/callbacks never race with Finalize().
  std::shared_ptr<ICoreServiceBridge> service_bridge_;
  std::shared_ptr<ICaptureBackend> capture_backend_;
  std::shared_ptr<CaptureSessionController> capture_controller_;
  std::shared_ptr<VirtualDisplayManager> virtual_display_manager_;
  std::shared_ptr<IInputBackend> input_backend_;
  std::shared_ptr<InputProcessor> input_processor_;
  std::shared_ptr<ClipboardMonitor> clipboard_monitor_;
  std::shared_ptr<GpuMonitor> gpu_monitor_;
};

// Process-wide global CoreHandler backing the 44 C ABI exports.
CoreHandler& GlobalCoreHandler();

}  // namespace openpico::capture
