#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "openpico/shell/connect_core_adapter.h"
#include "openpico/shell/service_supervisor.h"
#include "openpico/shell/settings_store.h"
#include "openpico/shell/virtual_display_queue.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/steamvr_manager.h"

namespace openpico::shell {

enum class ShellWindowCommand {
  kMinimize,
  kHideToTray,
  kShowAndFocus,
  kRequestQuit,
  kStartWindowDrag,
};

// Host UI sink implemented by WebKitBridge/ShellWindow in production and by mocks in tests.
class IUiEventSink {
 public:
  virtual ~IUiEventSink() = default;

  // Emits a WP-9 `ipcRendererOn` event with JSON array `args_array` (matches `...args`).
  virtual void EmitIpcEvent(std::string_view channel, const nlohmann::json& args_array) = 0;

  // Emits a Linux-extension event ("devices-updated" | "displays-updated").
  virtual void EmitLinuxEvent(std::string_view event_name, const nlohmann::json& payload) = 0;

  // Updates tray indicator state when HMD connection state changes.
  virtual void OnTrayStateChanged(bool connected, bool is_usb,
                                  std::string_view device_name) = 0;

  // Optional host notifications for live WebKit background theme & localized tray menu.
  virtual void OnThemeBackgroundChanged(bool /*dark*/) {}
  virtual void OnLanguageChanged(std::string_view /*locale*/) {}

  // Window/OS host actions.
  virtual void OnWindowCommand(ShellWindowCommand command) = 0;
  virtual void OpenExternalUrl(std::string_view url) = 0;

  // Optional native file picker overrides (returns empty path if cancelled).
  virtual std::filesystem::path ChooseLogExportPath(std::string_view dialog_title,
                                                    std::string_view default_filename) = 0;
  virtual std::filesystem::path ChooseSteamVrDirectory(std::string_view current_path) = 0;
};

struct InvokeResult {
  bool ok = true;
  nlohmann::json value = nullptr;
  std::string error;
};

struct OrchestratorConfig {
  std::filesystem::path config_dir;
  std::filesystem::path log_dir;
  std::filesystem::path autostart_dir;
  std::filesystem::path executable_path;
  bool opened_by_system = false;
  std::string app_version = "20.6.7";
  vr::SteamVrDiscoveryOptions steamvr_options{};
  std::filesystem::path steamvr_driver_source_dir;
  std::filesystem::path steamvr_driver_install_dir;
  std::filesystem::path dpvr_sysfs_drm_root;
  bool probe_system_encoders = true;
};

// Pure C++23 WP-8 Main-Process Orchestrator (100% headless & unit-testable).
class DesktopOrchestrator final : public IConnectCoreCallbacks {
 public:
  static constexpr int64_t kWirelessConfirmTimeoutMs = 30000;
  static constexpr int64_t kServiceReconnectIntervalMs = 15000;
  static constexpr int64_t kNetworkPollIntervalMs = 1000;
  static constexpr size_t kMaxDiscoveredDevices = 64U;

  DesktopOrchestrator(std::unique_ptr<SettingsStore> settings_store,
                      std::unique_ptr<IConnectCoreAdapter> core_adapter,
                      std::unique_ptr<IServiceSupervisor> service_supervisor,
                      IUiEventSink* ui_sink,
                      OrchestratorConfig config = {});
  ~DesktopOrchestrator() override;

  DesktopOrchestrator(const DesktopOrchestrator&) = delete;
  DesktopOrchestrator& operator=(const DesktopOrchestrator&) = delete;

  // Initializes ConnSDK, loads persisted settings/state, and begins daemon attach.
  bool Start(int64_t now_ms = 0);

  // Ordered WP-8 `od` shutdown sequence: stop captures, disconnect HMD, restore displays,
  // disconnect service, finalize SDK, write version.txt.
  void Shutdown();

  // Periodic deterministic clock tick (wireless confirm 30s timeout, NV-GPU 10s flush,
  // 15s daemon reconnect retry, 1s network/DP-display poll).
  void Tick(int64_t now_ms);

  // Window close / tray quit check (mirrors WP-8 `close-with-fiflag` / `close-app-check`).
  void HandleWindowCloseRequested();
  void HandleTrayQuitRequested();
  void TriggerEmergencyKmReleaseHotkey();

  // Electron-compatible IPC dispatchers matching WP-8 §7 & ui/src/bridge/contract.ts.
  [[nodiscard]] InvokeResult HandleInvoke(std::string_view channel,
                                          const nlohmann::json& args_array);
  void HandleSend(std::string_view channel, const nlohmann::json& args_array);

  // Accessors for inspection & tests.
  [[nodiscard]] bool IsStarted() const;
  [[nodiscard]] bool IsServiceConnected() const;
  [[nodiscard]] bool IsHmdConnected() const;
  [[nodiscard]] bool IsWirelessConfirmPending() const;
  [[nodiscard]] int32_t VirtualKeyboardState() const;
  [[nodiscard]] nlohmann::json CurrentSettings() const;

  // Exact WP-8 `SFI#87824` major.minor version check (e.g. "20.6.7" vs "20.6.3" -> true).
  [[nodiscard]] static bool IsAppVersionCompatible(std::string_view pc_version,
                                                   std::string_view hmd_version) noexcept;

  // Formats CaptureObject to WP-8 canonical DisplayInfo JSON (`hc` SFI#84756).
  [[nodiscard]] static nlohmann::json FormatDisplayInfo(const CaptureObject& obj);

  // IConnectCoreCallbacks overrides.
  void OnConnectToService(int32_t err, std::string_view client_id) override;
  void OnDisconnectFromService(int32_t err) override;
  void OnReceiveJsonEvent(std::string_view event_type,
                          std::string_view json_payload) override;
  void OnVirtualDisplayAdded(uint64_t internal_id, uint64_t display_id) override;
  void OnVirtualDisplayRemoved(bool ok, uint64_t display_id) override;
  void OnCaptureSourceSizeChange(double width, double height, uint64_t object_id) override;
  void OnCaptureErrorStopped(uint64_t object_id) override;
  void OnUpdateGpuUtilization(const GPUUtilization& util) override;
  void OnUpdateClipboard(std::string_view mime, std::string_view tag,
                         const uint8_t* data, size_t len) override;
  void OnPcUserActivityChanged(std::string_view s0, std::string_view s1,
                               uint64_t u2, int64_t i3) override;

 private:
  struct PendingConnectRequest {
    std::string request_id;
    std::string confirm_token;
    std::string raw_request_json;
    int32_t connection_type = 0;
    std::string device_id;
    std::string device_name;
    std::string device_platform;
    std::string device_version;
    std::string app_version_name;
    std::string local_addr;
    std::string peer_addr;
    int64_t deadline_ms = 0;
  };

  struct HmdDeviceState {
    int32_t connection_type = 0;  // 0=none, 2=TCP/Wi-Fi, 3=USB, 4=DP
    std::string device_id;
    std::string device_name;
    std::string device_platform;
    std::string device_version;
    std::string app_version_name;
    std::string local_addr;
    std::string peer_addr;
    std::string raw_hmd_device_info_json;
  };

  struct DiscoveredDeviceEntry {
    std::string id;
    std::string name;
    std::string model;
    std::string transport = "wifi";
    std::string address = "LAN";
    std::string app_version;
    std::string usb_speed;
    std::string band;
    bool paired = false;
    int32_t state_type = 0;
    std::optional<int32_t> battery_pct;
    uint64_t last_seen_seq = 0;
  };

  struct SteamVrStatusSnapshot {
    bool installed = false;
    bool driver_registered = false;
    std::string path;
    std::string install_kind = "none";
    std::filesystem::path openvrpaths_file;
  };

  struct DpVrProbeSnapshot {
    bool detected = false;
    std::string display_name;
    std::string connector_name;
    std::string drm_card_path;
    uint32_t width = 0U;
    uint32_t height = 0U;
    float refresh_hz = 0.0F;
    bool wayland_drm_lease_compiled = false;
  };

  // Outgoing JSON event sender honoring VirtualDisplayQueue buffering (`ac` SFI#84649).
  void SendJsonEventThroughQueue(std::string_view event_type, const nlohmann::json& payload);
  void FlushVirtualDisplayBatch(const VirtualDisplayFlushBatch& batch);

  // Incoming WP-8 `receive-json-event` handlers.
  void HandleConnectRequest(const nlohmann::json& req);
  void HandleCancelWifiConfirm();
  void HandleDisconnectFromPeerRequest(const nlohmann::json& req);
  void HandleSetPrivacyModeRequest(const nlohmann::json& req);
  void HandleStartDisplayDetectRequest(const nlohmann::json& req);
  void HandleStopDisplayDetectRequest(const nlohmann::json& req);
  void HandleLaunchDisplayRequest(const nlohmann::json& req);
  void HandleCloseDisplayRequest(const nlohmann::json& req);
  void HandleStartDisplayStreamingRequest(const nlohmann::json& req);
  void HandleStopDisplayStreamingRequest(const nlohmann::json& req);
  void HandleAddVirtualDisplayRequest(const nlohmann::json& req);
  void HandleChangeDisplayStreamingParamRequest(const nlohmann::json& req);
  void HandleChangeDisplayWindowLayoutEvent(const nlohmann::json& req);
  void HandleSetDisplayResolutionRequest(const nlohmann::json& req);
  void HandleDeviceBatteryVolumesEvent(const nlohmann::json& req);
  void HandleGetSteamVrStateRequest(const nlohmann::json& req);
  void HandleLaunchSteamVrRequest(const nlohmann::json& req);
  void HandleUpdateSteamVrStateEvent(const nlohmann::json& req);
  void HandleStopStreamingRequest(const nlohmann::json& req);
  void HandleIncomingChangeConfigEvent(const nlohmann::json& req);
  void HandleUpdateBodyTrackerStateEvent(const nlohmann::json& req);
  void HandleDynamicCommandEvent(const nlohmann::json& req);
  void HandleManualDetectInfoEvent(const nlohmann::json& req);
  void HandleUpdateExternalDeviceListEvent(const nlohmann::json& req);
  void HandleUpdateDeviceStateEvent(const nlohmann::json& req);

  // Connection lifecycle helpers (`Mp`, `Np`, `cc`, `dc`, `xc`, `gc`, `lc`).
  void ApproveHmdConnection(const PendingConnectRequest& req, bool trust_wireless_device = false);
  [[nodiscard]] bool IsTrustedDeviceLocked(std::string_view device_id) const;
  bool TrustDeviceLocked(std::string_view device_id);
  void ReplyConnectToExternalDevice(const PendingConnectRequest& req, bool agree);
  void SendDisconnectFromPeer(std::string_view description);
  void RunDisconnectCleanup();
  void RestoreDisplaysAfterSession();
  void PushChangeConfig(const nlohmann::json& partial_config);
  void PushConnectVerificationConfig();
  void EmitSettingsAndCodecState();
  void EmitNetworkInterfaceUpdate();
  void EmitVirtualDisplaysUpdate();
  void EmitDiscoveredDevicesUpdate();
  [[nodiscard]] DiscoveredDeviceEntry& UpsertDiscoveredDeviceLocked(const std::string& dev_id);
  [[nodiscard]] nlohmann::json BuildDiscoveredDevicesJsonLocked() const;
  void RefreshCachedCodecSupport(bool force_refresh);
  void ApplyAutostartDesktopEntry(bool enabled) const;
  [[nodiscard]] std::filesystem::path ResolveAutostartDesktopPath() const;
  [[nodiscard]] nlohmann::json BuildExternalDeviceInfo() const;
  [[nodiscard]] bool ComputeAv1OptionEnabledLocked() const;
  [[nodiscard]] bool ComputeHevc10OptionEnabledLocked() const;
  [[nodiscard]] bool ComputeFaceTrackingEnabledLocked() const;
  [[nodiscard]] vr::SteamVrDiscoveryOptions BuildSteamVrDiscoveryOptionsLocked() const;
  [[nodiscard]] std::filesystem::path ResolveSteamVrDriverInstallDirLocked(
      const vr::SteamVrDiscoveryOptions& opts) const;
  [[nodiscard]] std::filesystem::path FindSteamVrDriverSourceDirLocked() const;
  [[nodiscard]] SteamVrStatusSnapshot ProbeSteamVrStatus();
  [[nodiscard]] DpVrProbeSnapshot ProbeDpVrDisplayState(bool emit_events,
                                                        bool force_emit_dp_state = false);
  [[nodiscard]] static nlohmann::json BuildDpVrProbeJson(const DpVrProbeSnapshot& snap);
  [[nodiscard]] nlohmann::json BuildCurrentSteamVrConfigSnapshotLocked() const;
  [[nodiscard]] nlohmann::json SyncSteamVrSnapshotLocked(bool running);
  [[nodiscard]] bool ApplyPrivacyToPhysicalDisplays(bool enabled);
  [[nodiscard]] common::HardwareProfileInput CollectOptimalConfigProfile();
  [[nodiscard]] nlohmann::json SerializeOptimalConfigRecommendationLocked(
      const common::HardwareProfileInput& profile,
      const common::OptimalStreamingRecommendation& rec) const;

  // Linux-extension IPC handlers (`window.openpicoLinux`).
  [[nodiscard]] InvokeResult HandleLinuxExtensionInvoke(std::string_view channel,
                                                        const nlohmann::json& args_array);

  std::unique_ptr<SettingsStore> settings_store_;
  std::unique_ptr<IConnectCoreAdapter> core_adapter_;
  std::unique_ptr<IServiceSupervisor> service_supervisor_;
  IUiEventSink* ui_sink_ = nullptr;
  OrchestratorConfig config_;

  mutable std::mutex mutex_;
  bool started_ = false;
  bool shutting_down_ = false;
  bool service_connected_ = false;
  bool hmd_connected_ = false;
  bool streaming_active_ = false;
  bool steamvr_streaming_ = false;
  bool guest_mode_ = true;
  bool logged_in_ = false;
  bool first_install_flag_ = false;
  bool close_to_tray_prompt_eligible_ = false;
  bool perf_panel_enabled_ = false;
  bool privacy_mode_active_ = false;
  bool dp_cable_connected_ = false;
  bool connecting_page_active_ = false;
  int32_t virtual_keyboard_state_ = 0;
  int32_t manual_detect_port_ = 0;
  uint64_t next_virtual_internal_id_ = 1;
  uint64_t next_discovered_seq_ = 0;
  uint64_t next_confirm_request_seq_ = 0;
  int64_t last_tick_ms_ = 0;
  int64_t next_reconnect_ms_ = 0;
  int64_t next_network_poll_ms_ = 0;
  std::string current_page_ = "device";
  std::string current_overlay_tab_ = "controller";
  std::string discovery_mode_ = "public";
  std::string pc_client_id_;
  std::string cached_gpu_model_;
  std::string cached_cpu_model_;
  std::string last_network_signature_;

  nlohmann::json settings_;
  nlohmann::json bone_settings_;
  nlohmann::json detect_results_;
  ControllerPosePair controller_pose_;
  HmdDeviceState hmd_state_;
  std::optional<PendingConnectRequest> pending_wireless_confirm_;
  VirtualDisplayQueue virtual_display_queue_;
  std::vector<CaptureObject> cached_displays_;
  std::vector<uint64_t> active_capture_ids_;
  std::unordered_map<uint64_t, std::string> pending_close_display_requests_;
  std::map<std::string, DiscoveredDeviceEntry> discovered_devices_;
  bool codec_probe_cached_ = false;
  capture::CodecSupportReport cached_codec_report_{};
  bool cached_av1_supported_ = false;
  bool cached_hevc10_supported_ = false;
  bool cached_nvenc_supported_ = false;
  bool cached_vaapi_supported_ = false;
  bool cached_vulkan_video_supported_ = false;
  bool has_system_encoder_probe_ = false;
  bool steamvr_was_running_ = false;
  std::optional<nlohmann::json> steamvr_launch_config_;
  std::filesystem::path custom_steamvr_path_;
  DpVrProbeSnapshot last_dpvr_probe_{};
  GPUUtilization latest_gpu_util_{};
};

}  // namespace openpico::shell
