#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/unique_handle.h"
#include "openpico/capture/capture_backend.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/core_handler.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/input_backend.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/protocol/event_stream.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "openpico/protocol/rpc_framing.h"
#include "openpico/shell/client_sdk_service_bridge.h"
#include "openpico/shell/connect_core_adapter.h"
#include "openpico/shell/desktop_orchestrator.h"
#include "openpico/shell/ipc_channels.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::shell {
namespace {

using nlohmann::json;

class ScopedTempDir {
 public:
  ScopedTempDir() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("openpico_orch_test_" + std::to_string(static_cast<long long>(::getpid())) + "_" +
             std::to_string(id));
    std::filesystem::create_directories(path_);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  [[nodiscard]] const std::filesystem::path& Path() const { return path_; }

 private:
  std::filesystem::path path_;
};

CaptureObject MakeDisplayObj(uint64_t id, capture::DisplayType type, const char* name,
                             double width, double height, uint32_t fps, double x = 0.0) {
  CaptureObject obj{};
  obj.id = id;
  obj.type = static_cast<int32_t>(type);
  obj.primaryDisplay = (x == 0.0);
  obj.dead = false;
  obj.coordX = x;
  obj.coordY = 0.0;
  obj.currentResolutionIndex = 0;
  obj.supportedResolutions[0] = Resolution{width, height, true, 1.0};
  std::strncpy(obj.name, name, sizeof(obj.name) - 1);
  obj.refreshRate = fps;
  return obj;
}

class FakeConnectCoreAdapter final : public IConnectCoreAdapter {
 public:
  int32_t Initialize(IConnectCoreCallbacks* callbacks, std::string_view /*log_prefix*/) override {
    std::lock_guard<std::mutex> lock(mu_);
    callbacks_ = callbacks;
    initialized_ = true;
    return 0;
  }
  int32_t Finalize() override {
    std::lock_guard<std::mutex> lock(mu_);
    finalized_ = true;
    return 0;
  }
  int32_t ConnectToService() override {
    std::lock_guard<std::mutex> lock(mu_);
    ++connect_attempts_;
    return connect_rc_;
  }
  int32_t DisconnectFromService() override {
    std::lock_guard<std::mutex> lock(mu_);
    disconnected_service_ = true;
    return 0;
  }
  int32_t SendJsonEvent(std::string_view event_type, std::string_view json_payload) override {
    std::lock_guard<std::mutex> lock(mu_);
    sent_events_.emplace_back(std::string(event_type), std::string(json_payload));
    return 0;
  }
  std::string GetRemoteConfigStringValue(std::string_view /*key*/,
                                         std::string_view default_val) const override {
    return std::string(default_val);
  }
  bool IsRemoteConfigCodeSwitchEnabled(std::string_view /*key*/, bool default_val) const override {
    return default_val;
  }
  bool CheckCodecSupport(capture::CodecType codec) const override {
    std::lock_guard<std::mutex> lock(mu_);
    if (codec == capture::CodecType::kAv1) {
      return codec_report_.av1;
    }
    if (codec == capture::CodecType::kHevc) {
      return codec_report_.hevc;
    }
    return codec_report_.avc;
  }
  capture::CodecSupportReport ProbeHardwareCodecs() const override {
    std::lock_guard<std::mutex> lock(mu_);
    ++probe_codec_calls_;
    return codec_report_;
  }
  void RefreshCaptureObjectList() override {
    std::lock_guard<std::mutex> lock(mu_);
    ++refresh_calls_;
  }
  std::vector<CaptureObject> GetCaptureObjectList() override {
    std::lock_guard<std::mutex> lock(mu_);
    return displays_;
  }
  void AddVirtualDisplay(uint32_t fps, uint64_t internal_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    added_vds_.emplace_back(fps, internal_id);
  }
  void RemoveVirtualDisplay(uint64_t display_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    removed_vds_.push_back(display_id);
  }
  bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) override {
    std::lock_guard<std::mutex> lock(mu_);
    last_res_set_ = {display_id, res_index};
    return true;
  }
  bool SetOriginForDisplay(const std::vector<DisplayOrigin>& origins) override {
    std::lock_guard<std::mutex> lock(mu_);
    last_origins_ = origins;
    return true;
  }
  bool ArrangeDisplaysHorizontally(std::vector<DisplayOrigin>* origins) override {
    if (origins == nullptr) {
      return false;
    }
    double x = 0.0;
    for (auto& o : *origins) {
      o.x = x;
      o.y = 0.0;
      x += o.width;
    }
    return true;
  }
  bool SetPrivacyForDisplay(uint64_t display_id, int32_t state) override {
    std::lock_guard<std::mutex> lock(mu_);
    privacy_calls_.emplace_back(display_id, state);
    return set_privacy_result_;
  }
  struct RecordedCaptureStart {
    uint64_t object_id = 0;
    double width = 0.0;
    double height = 0.0;
    int32_t fps = 0;
  };

  bool StartCapture(uint64_t object_id, double w, double h, int32_t fps) override {
    std::lock_guard<std::mutex> lock(mu_);
    started_captures_.push_back(object_id);
    capture_starts_.push_back({object_id, w, h, fps});
    return true;
  }
  void StopCapture(uint64_t object_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    stopped_captures_.push_back(object_id);
  }
  void StopCaptureAll() override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stop_capture_all_calls_;
  }
  void StartGpuMonitor(GPUInfo* /*out_info*/) override {}
  void StopGpuMonitor() override {}
  int64_t GetClipboardChangeCount() override { return 1; }
  void SetClipboardSyncEnabled(bool enabled) override {
    std::lock_guard<std::mutex> lock(mu_);
    clipboard_sync_enabled_ = enabled;
    clipboard_sync_history_.push_back(enabled);
  }
  void SendClipboardUpdate(std::string_view mime, std::string_view /*tag*/,
                           const uint8_t* /*data*/, size_t len) override {
    std::lock_guard<std::mutex> lock(mu_);
    clipboard_sends_.emplace_back(std::string(mime), len);
  }
  void RequestScreenCapturePermission(bool /*reset*/) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++screen_perm_requests_;
  }
  std::vector<std::string> GetGpus() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return gpus_;
  }
  int32_t GetSystemNetType(std::string_view /*ip*/) const override {
    std::lock_guard<std::mutex> lock(mu_);
    return net_type_;
  }
  int32_t GetSystemPowerType() const override { return 1; }

  mutable std::mutex mu_;
  IConnectCoreCallbacks* callbacks_ = nullptr;
  bool initialized_ = false;
  bool finalized_ = false;
  bool disconnected_service_ = false;
  int32_t connect_rc_ = 0;
  int32_t connect_attempts_ = 0;
  int32_t net_type_ = 6;
  int32_t refresh_calls_ = 0;
  int32_t stop_capture_all_calls_ = 0;
  int32_t screen_perm_requests_ = 0;
  mutable int32_t probe_codec_calls_ = 0;
  capture::CodecSupportReport codec_report_{true, true, true, "NVENC/VAAPI"};
  std::vector<std::string> gpus_{"AMD Radeon RX 7900 XTX"};
  std::vector<CaptureObject> displays_{
      MakeDisplayObj(10, capture::DisplayType::kPhysical, "DP-1", 2560, 1440, 144, 0.0)};
  std::vector<std::pair<std::string, std::string>> sent_events_;
  std::vector<std::pair<uint32_t, uint64_t>> added_vds_;
  std::vector<uint64_t> removed_vds_;
  std::pair<uint64_t, uint64_t> last_res_set_{0, 0};
  std::vector<DisplayOrigin> last_origins_;
  std::vector<std::pair<uint64_t, int32_t>> privacy_calls_;
  std::vector<uint64_t> started_captures_;
  std::vector<RecordedCaptureStart> capture_starts_;
  std::vector<uint64_t> stopped_captures_;
  std::vector<std::pair<std::string, size_t>> clipboard_sends_;
  bool clipboard_sync_enabled_ = false;
  std::vector<bool> clipboard_sync_history_;
  bool set_privacy_result_ = true;
};

class FakeServiceSupervisor final : public IServiceSupervisor {
 public:
  ServiceStatusSnapshot ProbeServiceStatus() override { return service_status_; }
  ServiceStatusSnapshot RestartOrStartDaemon() override {
    ++restart_calls_;
    service_status_.service_status = 0;
    return service_status_;
  }
  json ProbeHardwareDetect() override {
    return {{"detectStatus", "passed"},
            {"detectItems",
             json::array({{{"key", "gpu"},
                           {"id", "gpu"},
                           {"desc", "Test GPU"},
                           {"result", "ultra-qualified"}}})}};
  }
  json ProbeSteamVrDetect() override {
    return {{"installed", true}, {"path", "/opt/steamvr"}};
  }
  json ProbeLinuxPermissions() override {
    return {{"screenCapture", true}, {"accessibility", true}, {"serviceMicrophone", true}};
  }
  json ProbeLinuxDiagnostics() override {
    return {{"sessionType", "wayland"},
            {"compositor", "TestWM"},
            {"gpuName", "Test GPU"},
            {"renderNode", "/dev/dri/renderD128"},
            {"encoders",
             {{"nvenc", false},
              {"vaapi", true},
              {"vulkanVideo", true},
              {"software", true},
              {"av1", true},
              {"hevc10", true}}},
            {"capabilities", json::array()},
            {"daemonUnit", "openpico-server.service"},
            {"pipePath", "/tmp/pico_connect_pipe"}};
  }
  LocalNetworkSnapshot ProbeLocalNetwork() override {
    return {"eth0", {"192.168.1.50"}, true};
  }
  bool CheckSteamVrRunning() override { return steamvr_running_; }
  std::string GetCpuModel() override { return "AMD Ryzen Test CPU"; }
  int32_t GetTotalMemoryGb() override { return 32; }
  std::string GetHostname() override { return "linux-test-host"; }
  bool HasDrmRenderNode() const override { return has_drm_render_node_; }
  common::HardwareProfileInput ProbeHardwareProfile() override { return hw_profile_; }
  std::vector<media::video::GpuEncoderCapability> ProbeSystemEncoders() override {
    probe_system_encoders_calls_.fetch_add(1, std::memory_order_relaxed);
    return system_encoders_;
  }
  std::vector<vr::DpVrConnectorInfo> ProbeDpVrDisplays() override {
    probe_dpvr_calls_.fetch_add(1, std::memory_order_relaxed);
    return dpvr_connectors_;
  }
  bool ProbeWaylandVirtualDisplaySupported() const override { return wayland_vd_supported_; }
  bool ProbeWaylandPchSupported() const override { return wayland_pch_supported_; }

  LogExportResult ExportLogsArchive(const std::filesystem::path& destination_path,
                                    const std::filesystem::path& /*config_dir*/,
                                    const std::filesystem::path& /*log_dir*/) override {
    const bool ok = LinuxServiceSupervisor::WriteTarGzArchive(
        destination_path, {{"manifest.json", R"({"ok":true})"}});
    return {ok ? "success" : "error", destination_path.string(), "", 1, 0};
  }

  ServiceStatusSnapshot service_status_{0, false, true, true};
  bool steamvr_running_ = true;
  bool has_drm_render_node_ = true;
  bool wayland_vd_supported_ = true;
  bool wayland_pch_supported_ = true;
  std::atomic<int32_t> restart_calls_{0};
  std::atomic<int32_t> probe_system_encoders_calls_{0};
  std::atomic<int32_t> probe_dpvr_calls_{0};
  std::vector<media::video::GpuEncoderCapability> system_encoders_;
  std::vector<vr::DpVrConnectorInfo> dpvr_connectors_;
  common::HardwareProfileInput hw_profile_{
      .gpu_name = "NVIDIA GeForce RTX 3060",
      .gpu_vram_mib = 12288U,
      .cpu_cores = 16U,
      .ram_mib = 32768U,
      .has_nvenc = true,
      .has_vaapi = false,
      .has_hevc_10bit = true,
      .has_av1 = false,
      .pc_wired_ethernet = false,
      .hmd_usb_connected = false,
      .hmd_model = "",
  };
};

class RecordingUiSink final : public IUiEventSink {
 public:
  void EmitIpcEvent(std::string_view channel, const json& args_array) override {
    std::lock_guard<std::mutex> lock(mu_);
    ipc_events_.emplace_back(std::string(channel), args_array);
  }
  void EmitLinuxEvent(std::string_view event_name, const json& payload) override {
    std::lock_guard<std::mutex> lock(mu_);
    linux_events_.emplace_back(std::string(event_name), payload);
  }
  void OnTrayStateChanged(bool connected, bool is_usb, std::string_view device_name) override {
    std::lock_guard<std::mutex> lock(mu_);
    tray_connected_ = connected;
    tray_is_usb_ = is_usb;
    tray_device_ = std::string(device_name);
  }
  void OnThemeBackgroundChanged(bool dark) override {
    std::lock_guard<std::mutex> lock(mu_);
    last_dark_bg_ = dark;
    theme_bg_events_.push_back(dark);
  }
  void OnLanguageChanged(std::string_view locale) override {
    std::lock_guard<std::mutex> lock(mu_);
    last_language_ = std::string(locale);
    language_events_.emplace_back(locale);
  }
  void OnWindowCommand(ShellWindowCommand command) override {
    std::lock_guard<std::mutex> lock(mu_);
    window_commands_.push_back(command);
  }
  void OpenExternalUrl(std::string_view url) override {
    std::lock_guard<std::mutex> lock(mu_);
    opened_urls_.emplace_back(url);
  }
  std::filesystem::path ChooseLogExportPath(std::string_view /*title*/,
                                            std::string_view /*def*/) override {
    return next_log_export_path_;
  }
  std::filesystem::path ChooseSteamVrDirectory(std::string_view /*cur*/) override {
    return next_steamvr_dir_;
  }

  bool HasEvent(std::string_view channel) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [ch, _] : ipc_events_) {
      if (ch == channel) {
        return true;
      }
    }
    return false;
  }

  json LastEventArgs(std::string_view channel) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = ipc_events_.rbegin(); it != ipc_events_.rend(); ++it) {
      if (it->first == channel) {
        return it->second;
      }
    }
    return nullptr;
  }

  mutable std::mutex mu_;
  std::vector<std::pair<std::string, json>> ipc_events_;
  std::vector<std::pair<std::string, json>> linux_events_;
  std::vector<ShellWindowCommand> window_commands_;
  std::vector<std::string> opened_urls_;
  bool tray_connected_ = false;
  bool tray_is_usb_ = false;
  std::string tray_device_;
  bool last_dark_bg_ = false;
  std::vector<bool> theme_bg_events_;
  std::string last_language_;
  std::vector<std::string> language_events_;
  std::filesystem::path next_log_export_path_;
  std::filesystem::path next_steamvr_dir_;
};

class OrchestratorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto core = std::make_unique<FakeConnectCoreAdapter>();
    auto sup = std::make_unique<FakeServiceSupervisor>();
    core_ = core.get();
    sup_ = sup.get();

    OrchestratorConfig cfg{};
    cfg.config_dir = tmp_.Path() / "config";
    cfg.log_dir = tmp_.Path() / "logs";
    cfg.app_version = "20.6.7";

    orch_ = std::make_unique<DesktopOrchestrator>(
        std::make_unique<SettingsStore>(cfg.config_dir), std::move(core), std::move(sup), &sink_,
        cfg);
    ASSERT_TRUE(orch_->Start(1000));
  }

  ScopedTempDir tmp_;
  RecordingUiSink sink_;
  FakeConnectCoreAdapter* core_ = nullptr;
  FakeServiceSupervisor* sup_ = nullptr;
  std::unique_ptr<DesktopOrchestrator> orch_;
};

TEST_F(OrchestratorTest, VersionCompatibilityAndMismatchGate) {
  EXPECT_TRUE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "20.6.1"));
  EXPECT_TRUE(DesktopOrchestrator::IsAppVersionCompatible("v20.6.7.8", "20.6.99"));
  EXPECT_FALSE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "20.5.9"));
  EXPECT_FALSE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "21.6.7"));
  EXPECT_FALSE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "bad"));

  const json req = {
      {"connection_type", "kConnectionUsb"},
      {"hmd_device_info",
       {{"device_id", "hmd1"}, {"device_name", "PICO 4"}, {"device_os_type", "Android"}}},
      {"app_info", {{"app_version_name", "20.5.0"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req.dump());

  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_TRUE(sink_.HasEvent("app-version-mismatch"));
  ASSERT_FALSE(core_->sent_events_.empty());
  const json resp = json::parse(core_->sent_events_.back().second);
  EXPECT_EQ(core_->sent_events_.back().first, "ConnectToExternalDeviceResponse");
  EXPECT_NE(resp["result"]["result_code"], 0);
  EXPECT_EQ(resp["state_type"], "kPICOConnectStateIdle");
}

TEST_F(OrchestratorTest, UsbConnectInstantAndWifiGuestConfirmFlow) {
  // 1) Wi-Fi guest connect with proto string enum triggers 30s confirmation modal.
  const json wifi_req = {
      {"connection_type", "kConnectionTcp"},
      {"local_address", "192.168.1.50"},
      {"peer_address", "192.168.1.99"},
      {"hmd_device_info",
       {{"device_id", "hmd-w"},
        {"device_name", "PICO 4 Ultra"},
        {"device_os_type", "SPARROW"},
        {"device_version", "5.12"}}},
      {"app_info", {{"app_version_name", "20.6.3"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", wifi_req.dump());
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  EXPECT_FALSE(orch_->IsHmdConnected());
  const json confirm_args = sink_.LastEventArgs("wireless-connect-confirm");
  ASSERT_EQ(confirm_args.size(), 2U);
  EXPECT_EQ(confirm_args[0], true);
  EXPECT_EQ(confirm_args[1], "PICO 4 Ultra");

  // 2) Timeout at +30,000 ms auto-rejects!
  orch_->Tick(1000 + DesktopOrchestrator::kWirelessConfirmTimeoutMs);
  EXPECT_FALSE(orch_->IsWirelessConfirmPending());
  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_EQ(sink_.LastEventArgs("wireless-connect-confirm")[0], false);

  // 3) Re-request and cancel from HMD.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", wifi_req.dump());
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  orch_->OnReceiveJsonEvent("CancelWifiConnectConfirmRequest", "{}");
  EXPECT_FALSE(orch_->IsWirelessConfirmPending());

  // 4) Re-request and approve from UI.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", wifi_req.dump());
  orch_->HandleSend("wireless-connect-confirm-result", json::array({true}));
  EXPECT_TRUE(orch_->IsHmdConnected());
  EXPECT_TRUE(sink_.tray_connected_);
  EXPECT_FALSE(sink_.tray_is_usb_);
  EXPECT_EQ(sink_.LastEventArgs("hmd-connect")[1], "PICO 4 Ultra");

  // 5) Disconnect sends DisconnectFromPeerDeviceResponse & resets state.
  orch_->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest", "{}");
  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_FALSE(sink_.tray_connected_);
  EXPECT_EQ(core_->sent_events_.back().first, "DisconnectFromPeerDeviceResponse");

  // 6) Proto string enum "kConnectionUsb" connects instantly (no confirm modal).
  const json usb_req = {
      {"connection_type", "kConnectionUsb"},
      {"hmd_device_info",
       {{"device_id", "hmd-u"},
        {"device_name", "PICO 4 Pro"},
        {"device_os_type", "PICO_PRO"},
        {"device_version", "5.11"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());
  EXPECT_FALSE(orch_->IsWirelessConfirmPending());
  EXPECT_TRUE(orch_->IsHmdConnected());
  EXPECT_TRUE(sink_.tray_is_usb_);
}

TEST_F(OrchestratorTest, All20InvokeRpcsAndAll10LinuxExtensionRpcs) {
  // Exercise every single one of the 20 standard invoke channels.
  EXPECT_EQ(orch_->HandleInvoke("get-language", json::array()).value, "zh-Hans-CN");
  EXPECT_EQ(orch_->HandleInvoke("get-app-version", json::array()).value, "20.6.7");
  const auto link_res = orch_->HandleInvoke("get-feedback-group-link", json::array());
  EXPECT_FALSE(link_res.value.get<std::string>().empty());
  EXPECT_EQ(orch_->HandleInvoke("get-first-install-flag", json::array()).value, true);
  EXPECT_EQ(orch_->HandleInvoke("get-if-open-by-system", json::array()).value, false);
  EXPECT_EQ(orch_->HandleInvoke("check-site-status", json::array()).value, false);
  EXPECT_EQ(orch_->HandleInvoke("get-login-status", json::array()).value["guestMode"], true);
  EXPECT_EQ(orch_->HandleInvoke("apply-dpvr-cloud-setting", json::array()).value, true);

  // export-pc-logs cancelled, then real .tar.gz export.
  EXPECT_EQ(orch_->HandleInvoke("export-pc-logs", json::array({"Save"})).value["status"],
            "cancelled");
  sink_.next_log_export_path_ = tmp_.Path() / "logs_out.tar.gz";
  const auto exp = orch_->HandleInvoke("export-pc-logs", json::array({"Save"}));
  EXPECT_EQ(exp.value["status"], "success");
  EXPECT_TRUE(std::filesystem::exists(sink_.next_log_export_path_));

  const auto detect_res = orch_->HandleInvoke("get-detect-results", json::array());
  EXPECT_TRUE(detect_res.value.contains("systemSpecs"));
  EXPECT_EQ(orch_->HandleInvoke("get-local-gpu-model", json::array()).value,
            "AMD Radeon RX 7900 XTX");
  EXPECT_EQ(orch_->HandleInvoke("get-local-cpu-model", json::array()).value, "AMD Ryzen Test CPU");

  // Before HMD connect (empty probe_ip), falls back to ProbeLocalNetwork().wired even if
  // SystemInfo::GetSystemNetType("") would return 1 (non-wired).
  core_->net_type_ = 1;
  EXPECT_EQ(orch_->HandleInvoke("get-current-wired-network-flag", json::array()).value, true);

  // Once HMD connects with a concrete local_address, GetSystemNetType(ip) === 6 governs.
  const json wired_conn = {
      {"connection_type", "kConnectionUsb"},
      {"local_address", "192.168.1.50"},
      {"hmd_device_info", {{"device_id", "hmd-net"}, {"device_name", "PICO 4"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", wired_conn.dump());
  core_->net_type_ = 6;
  EXPECT_EQ(orch_->HandleInvoke("get-current-wired-network-flag", json::array()).value, true);
  core_->net_type_ = 2;
  EXPECT_EQ(orch_->HandleInvoke("get-current-wired-network-flag", json::array()).value, false);
  orch_->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest", "{}");

  EXPECT_EQ(orch_->HandleInvoke("get-perf-panel-state", json::array()).value, false);
  EXPECT_EQ(orch_->HandleInvoke("get-discovery-mode", json::array()).value, "public");
  EXPECT_EQ(orch_->HandleInvoke("update-xr-runtime", json::array({"openxr"})).value, true);
  EXPECT_EQ(orch_->CurrentSettings()["lab"]["runtime"], "openxr");
  EXPECT_EQ(orch_->HandleInvoke("check-ft-status", json::array()).value, true);
  EXPECT_EQ(orch_->HandleInvoke("check-streaming-status", json::array()).value, false);
  EXPECT_EQ(orch_->HandleInvoke("detect-steamvr-process", json::array()).value["processExists"],
            true);
  EXPECT_TRUE(orch_->HandleInvoke("desktop-artifact-update-check", json::array()).ok);
  EXPECT_TRUE(sink_.HasEvent("update-upgrade-info"));

  // Exercise all 10 linux:* extension invoke channels.
  EXPECT_TRUE(orch_->HandleInvoke("linux:get-discovered-devices", json::array()).value.is_array());
  EXPECT_TRUE(orch_->HandleInvoke("linux:connect-device", json::array({"dev1"})).ok);
  EXPECT_TRUE(orch_->HandleInvoke("linux:connect-manual-ip", json::array({"192.168.1.99"})).ok);
  EXPECT_EQ(orch_->HandleInvoke("linux:restart-daemon", json::array()).value["serviceStatus"], 0);
  EXPECT_EQ(orch_->HandleInvoke("linux:get-virtual-displays", json::array()).value.size(), 1U);
  EXPECT_TRUE(
      orch_->HandleInvoke("linux:add-virtual-display", json::array({2560, 1440, 90})).ok);
  EXPECT_FALSE(core_->added_vds_.empty());
  EXPECT_TRUE(orch_->HandleInvoke("linux:remove-virtual-display", json::array({"99"})).ok);
  EXPECT_TRUE(orch_->HandleInvoke("linux:arrange-displays-horizontally", json::array()).ok);
  EXPECT_EQ(orch_->HandleInvoke("linux:set-privacy-screen", json::array({true})).value, true);
  const auto diag = orch_->HandleInvoke("linux:get-diagnostics", json::array());
  EXPECT_TRUE(diag.ok);
  EXPECT_EQ(diag.value["encoders"]["av1"], true);
  EXPECT_EQ(diag.value["encoders"]["hevc10"], true);
}

TEST_F(OrchestratorTest, All47FunctionalAnd38TelemetrySendChannelsAndDisplayFlow) {
  orch_->OnConnectToService(0, "pc-client-1");
  EXPECT_TRUE(orch_->IsServiceConnected());

  // Renderer ready & UI actions.
  orch_->HandleSend("renderer-ready", json::array());
  EXPECT_TRUE(sink_.HasEvent("set-settings-state"));
  EXPECT_TRUE(sink_.HasEvent("set-av1-option-state"));
  EXPECT_TRUE(sink_.HasEvent("set-hevc-main10-option-state"));

  orch_->HandleSend("open-external-link", json::array({"https://example.org"}));
  orch_->HandleSend("open-external-link", json::array({"javascript:alert(1)"}));
  ASSERT_EQ(sink_.opened_urls_.size(), 1U);
  EXPECT_EQ(sink_.opened_urls_[0], "https://example.org");

  orch_->HandleSend("app-minimize", json::array());
  EXPECT_EQ(sink_.window_commands_.back(), ShellWindowCommand::kMinimize);

  orch_->HandleSend("window-start-drag", json::array());
  EXPECT_EQ(sink_.window_commands_.back(), ShellWindowCommand::kStartWindowDrag);

  // Settings & bones & pose.
  orch_->HandleSend("update-perf-panel-state", json::array({true}));
  EXPECT_EQ(orch_->HandleInvoke("get-perf-panel-state", json::array()).value, true);
  orch_->HandleSend("save-discovery-mode", json::array({"private"}));
  EXPECT_EQ(orch_->HandleInvoke("get-discovery-mode", json::array()).value, "private");
  orch_->HandleSend("change-language", json::array({"en-US"}));
  EXPECT_EQ(orch_->HandleInvoke("get-language", json::array()).value, "en-US");
  orch_->HandleSend("update-bone-settings",
                    json::array({json::array({"LeftHip", "RightHip"}), true}));
  EXPECT_EQ(sink_.LastEventArgs("set-bone-settings-state")[0]["LeftHip"], 1);
  const json pose_arg = {{"x", 1}, {"y", 2}, {"z", 3}, {"pitch", 4}, {"yaw", 5}, {"roll", 6}};
  orch_->HandleSend("update-device-pose", json::array({pose_arg}));
  EXPECT_TRUE(sink_.HasEvent("update-controller-pose"));

  // Diagnostics & permissions & steamvr path.
  orch_->HandleSend("start-hardware-detect", json::array());
  orch_->HandleSend("start-steamvr-detect", json::array());
  orch_->HandleSend("start-software-detect", json::array());
  orch_->HandleSend("start-permission-detect", json::array());
  orch_->HandleSend("ask-for-screen-permission", json::array());
  EXPECT_EQ(core_->screen_perm_requests_, 1);
  sink_.next_steamvr_dir_ = "/custom/steamvr";
  orch_->HandleSend("select-steamvr-path", json::array({""}));
  EXPECT_EQ(sink_.LastEventArgs("steamvr-path-selected")[0], "/custom/steamvr");

  // All 38 telemetry channels are silent no-ops.
  const size_t events_before = core_->sent_events_.size();
  for (const auto& entry : kTelemetrySendChannels) {
    orch_->HandleSend(entry.ipc_channel, json::array({"arg"}));
  }
  EXPECT_EQ(core_->sent_events_.size(), events_before);

  // Streaming display lifecycle + battery + stats + clipboard + ordered shutdown.
  orch_->OnReceiveJsonEvent("StartDisplayDetectRequest", R"({"request_id":"d1"})");
  const json stream_req = {
      {"request_id", "s1"},
      {"streaming_params",
       json::array({{{"display_id", "10"},
                     {"resolution", {{"width", 2560}, {"height", 1440}, {"scale", 1.0}}},
                     {"frame_rate", 90}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", stream_req.dump());
  EXPECT_EQ(orch_->HandleInvoke("check-streaming-status", json::array()).value, true);

  const json bat_evt = {
      {"device_battery_volume",
       json::array({{{"device_type", "kDeviceTypeHead"},
                     {"hand_side", "kSideUndef"},
                     {"battery_percent", 88}}})},
  };
  orch_->OnReceiveJsonEvent("DeviceBatteryVolumesEvent", bat_evt.dump());
  EXPECT_EQ(sink_.LastEventArgs("update-battery-info")[2], 88);

  // Remote HMD -> PC clipboard callback must NEVER echo back to HMD via SendClipboardUpdate.
  const uint8_t clip_bytes[] = {'h', 'i'};
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "desktop", json::array({"clipboard"}), true}));
  orch_->OnUpdateClipboard("text/plain", "tag", clip_bytes, sizeof(clip_bytes));
  EXPECT_EQ(core_->clipboard_sends_.size(), 0U);

  // Close check while streaming emits close-app-confirm.
  orch_->HandleWindowCloseRequested();
  EXPECT_TRUE(sink_.HasEvent("close-app-confirm"));

  // Ordered shutdown stops captures, disconnects service, finalizes, saves version.
  orch_->Shutdown();
  EXPECT_GE(core_->stop_capture_all_calls_, 1);
  EXPECT_TRUE(core_->disconnected_service_);
  EXPECT_TRUE(core_->finalized_);
  SettingsStore verify_store(tmp_.Path() / "config");
  EXPECT_EQ(verify_store.LoadVersion(), "20.6.7");
}

TEST_F(OrchestratorTest, VirtualDisplayQueueEndToEndAndWindowCloseModes) {
  orch_->OnConnectToService(0, "pc-client-vd");

  // 1) Virtual display add/remove end-to-end with NV-GPU-only 10s deferred flush.
  core_->gpus_ = {"NVIDIA GeForce RTX 4080"};
  orch_->OnReceiveJsonEvent("AddVirtualDisplayRequest",
                            R"({"request_id":"vd-req-1","frame_rate":90})");
  ASSERT_EQ(core_->added_vds_.size(), 1U);
  const uint64_t internal_id = core_->added_vds_[0].second;

  core_->displays_.push_back(
      MakeDisplayObj(200, capture::DisplayType::kVirtual, "PICO Streaming Display 1",
                     2560, 1440, 90, 2560.0));
  orch_->OnVirtualDisplayAdded(internal_id, 200);
  // NV-GPU-only: AddVirtualDisplayResponse deferred until +10,000 ms.
  auto count_vd_resp = [&]() {
    size_t n = 0;
    for (const auto& [t, _] : core_->sent_events_) {
      if (t == "AddVirtualDisplayResponse") {
        ++n;
      }
    }
    return n;
  };
  EXPECT_EQ(count_vd_resp(), 0U);
  orch_->Tick(1000 + VirtualDisplayQueue::kNvGpuOnlyFlushTimeoutMs);
  EXPECT_EQ(count_vd_resp(), 1U);

  // CloseDisplayRequest (repeated display_id) -> OnVirtualDisplayRemoved -> CloseDisplayResponse.
  orch_->OnReceiveJsonEvent("CloseDisplayRequest",
                            R"({"request_id":"close-1","display_id":["200"]})");
  orch_->OnVirtualDisplayRemoved(true, 200);
  EXPECT_EQ(core_->sent_events_.back().first, "CloseDisplayResponse");

  // Privacy mode, resolution, layout, and incoming ChangeConfigEvent (string contents) sync.
  orch_->OnReceiveJsonEvent("SetPrivacyModeRequest",
                            R"({"request_id":"p1","privacy_mode":1})");
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], true);
  const json res_req = {
      {"request_id", "r1"},
      {"display_id", "10"},
      {"resolution", {{"width", 2560}, {"height", 1440}, {"scale", 1.0}}},
  };
  orch_->OnReceiveJsonEvent("SetDisplayResolutionRequest", res_req.dump());
  EXPECT_EQ(core_->last_res_set_.first, 10U);
  EXPECT_EQ(core_->last_res_set_.second, 0U);
  const json layout_evt = {
      {"window_layouts",
       json::array({{{"display_id", "10"},
                     {"origin_x", 0},
                     {"origin_y", 0},
                     {"width", 2560},
                     {"height", 1440}}})},
  };
  orch_->OnReceiveJsonEvent("ChangeDisplayWindowLayoutEvent", layout_evt.dump());
  ASSERT_EQ(core_->last_origins_.size(), 1U);
  const json incoming_cfg = {{"desktop", {{"clipboard", true}}}, {"audio", {{"mic", false}}}};
  orch_->OnReceiveJsonEvent("ChangeConfigEvent",
                            json{{"contents", incoming_cfg.dump()}}.dump());
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["clipboard"], true);
  EXPECT_EQ(orch_->CurrentSettings()["audio"]["mic"], false);

  // Daemon disconnect -> 15s reconnect retry via Tick().
  const int32_t before_reconnect = core_->connect_attempts_;
  orch_->OnDisconnectFromService(-1);
  EXPECT_FALSE(orch_->IsServiceConnected());
  orch_->Tick(11000 + DesktopOrchestrator::kServiceReconnectIntervalMs);
  EXPECT_GT(core_->connect_attempts_, before_reconnect);

  // Window close modes: first-install prompt -> closeToTray=true -> closeToTray=false.
  orch_->HandleWindowCloseRequested();
  EXPECT_TRUE(sink_.HasEvent("close-with-fiflag"));

  orch_->HandleSend("close-app-to-tray", json::array({true}));
  EXPECT_EQ(sink_.window_commands_.back(), ShellWindowCommand::kHideToTray);

  orch_->HandleSend("close-app-to-tray", json::array({false}));
  EXPECT_EQ(sink_.window_commands_.back(), ShellWindowCommand::kRequestQuit);
}

TEST_F(OrchestratorTest, AllOutgoingJsonEventsPassClientSdkJsonToProto) {
  // Verify systemd unit name matches packaging/systemd/openpico-server.service.in.
  LinuxServiceSupervisor real_sup("/tmp/openpico_nonexistent_unit_check.sock");
  EXPECT_EQ(real_sup.ProbeServiceStatus().daemon_unit, "openpico-server.service");

  orch_->OnConnectToService(0, "pc-proto1");

  // Exercise every outgoing JSON event path through DesktopOrchestrator.
  const json usb_req = {
      {"connection_type", "kConnectionUsb"},
      {"local_address", "192.168.1.50"},
      {"hmd_device_info",
       {{"device_id", "hmd-p1"},
        {"device_name", "PICO 4 Ultra"},
        {"device_os_type", "SPARROW"},
        {"device_version", "5.12"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());
  orch_->OnReceiveJsonEvent("StartDisplayDetectRequest", R"({"request_id":"d1"})");
  orch_->OnReceiveJsonEvent("StopDisplayDetectRequest", R"({"request_id":"d2"})");
  orch_->OnReceiveJsonEvent("LaunchDisplayRequest",
                            R"({"request_id":"l1","display_id":"10"})");
  orch_->OnReceiveJsonEvent("AddVirtualDisplayRequest",
                            R"({"request_id":"v1","frame_rate":60})");
  const uint64_t internal_id = core_->added_vds_.back().second;
  core_->displays_.push_back(MakeDisplayObj(
      201, capture::DisplayType::kVirtual, "PICO Streaming Display 1", 2560, 1440, 60, 2560.0));
  orch_->OnVirtualDisplayAdded(internal_id, 201);
  orch_->OnReceiveJsonEvent("CloseDisplayRequest",
                            R"({"request_id":"c1","display_id":["201"]})");
  orch_->OnVirtualDisplayRemoved(true, 201);

  const json sp = {
      {"request_id", "s1"},
      {"streaming_params",
       json::array({{{"display_id", "10"},
                     {"resolution", {{"width", 2560}, {"height", 1440}, {"scale", 1.0}}},
                     {"frame_rate", 90}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", sp.dump());
  orch_->OnReceiveJsonEvent("ChangeDisplayStreamingParamRequest", sp.dump());
  orch_->OnReceiveJsonEvent(
      "StopDisplayStreamingRequest",
      R"({"request_id":"s2","stop_all_flag":false,"display_ids":["10"]})");
  const json set_res_req = {
      {"request_id", "r1"},
      {"display_id", "10"},
      {"resolution", {{"width", 2560}, {"height", 1440}, {"scale", 1}}},
  };
  orch_->OnReceiveJsonEvent("SetDisplayResolutionRequest", set_res_req.dump());
  orch_->OnReceiveJsonEvent("SetPrivacyModeRequest", R"({"request_id":"p1","privacy_mode":1})");
  orch_->OnReceiveJsonEvent("GetSteamVRStateRequest", R"({"request_id":"sv1"})");
  orch_->OnReceiveJsonEvent("LaunchSteamVRRequest", R"({"request_id":"sv2"})");
  orch_->OnReceiveJsonEvent("StartSteamVRStreamingRequest", R"({"request_id":"sv3"})");
  orch_->OnReceiveJsonEvent("StopSteamVRStreamingRequest", R"({"request_id":"sv4"})");
  orch_->OnReceiveJsonEvent("OperateGameEnvCheckEvent", R"({"operation":1})");

  orch_->HandleSend("update-game-env-state", json::array());
  orch_->HandleSend("start-connecting", json::array({true}));
  orch_->HandleSend("restart-steamvr", json::array());
  orch_->HandleSend("update-device-pose",
                    json::array({{{"x", 0.1}, {"y", 0.2}, {"z", 0.3}}}));
  orch_->HandleSend("update-bone-settings",
                    json::array({json::array({"Waist"}), true}));
  (void)orch_->HandleInvoke("linux:connect-device", json::array({"dev-1"}));
  (void)orch_->HandleInvoke("linux:connect-manual-ip", json::array({"192.168.1.99"}));
  orch_->TriggerEmergencyKmReleaseHotkey();

  // OnCaptureSourceSizeChange is a no-op; OnCaptureErrorStopped disconnects cleanly.
  const size_t before_size_chg = core_->sent_events_.size();
  orch_->OnCaptureSourceSizeChange(1920.0, 1080.0, 10);
  EXPECT_EQ(core_->sent_events_.size(), before_size_chg);
  orch_->OnCaptureErrorStopped(10);
  EXPECT_FALSE(orch_->IsHmdConnected());

  // Re-connect and exercise peer-initiated DisconnectFromPeerDeviceResponse.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());
  orch_->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest",
                            R"({"connection_type":"kConnectionUsb"})");

  // Verify 64-bit CaptureObject.id, target dimensions/fps, and OK reason propagation.
  const uint64_t full_id = capture::MakeCaptureObjectId(7, capture::DisplayType::kPhysical);
  const json sp64 = {
      {"request_id", "s64"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(full_id)},
                     {"resolution", {{"width", 1920}, {"height", 1080}, {"scale", 1.0}}},
                     {"frame_rate", 72},
                     {"bitrate_kbps", 50000}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", sp64.dump());
  ASSERT_FALSE(core_->capture_starts_.empty());
  EXPECT_EQ(core_->capture_starts_.back().object_id, full_id);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 1920.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 1080.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 72);
  {
    const json resp64 = json::parse(core_->sent_events_.back().second);
    ASSERT_EQ(core_->sent_events_.back().first, "StartDisplayStreamingResponse");
    ASSERT_EQ(resp64["streaming_params"].size(), 1U);
    EXPECT_EQ(resp64["streaming_params"][0]["display_id"], std::to_string(full_id));
    EXPECT_EQ(resp64["streaming_params"][0]["reason"]["result_code"], 0);
    EXPECT_EQ(resp64["streaming_params"][0]["reason"]["description"], "Success");
  }

  ASSERT_GT(core_->sent_events_.size(), 20U);
  bool saw_nested_body_tracker = false;
  for (const auto& [evt_type, evt_json] : core_->sent_events_) {
    const auto parsed = client::PICOConnectExternal::JsonToProto(evt_type, evt_json);
    EXPECT_TRUE(parsed.has_value())
        << "JsonToProto failed for event_type='" << evt_type << "' payload=" << evt_json
        << " err=" << (parsed.has_value() ? "" : parsed.error().ToString());
    if (evt_type == "ChangeConfigEvent") {
      const json outer = json::parse(evt_json);
      ASSERT_TRUE(outer.contains("contents") && outer["contents"].is_string());
      const json inner = json::parse(outer["contents"].get<std::string>());
      EXPECT_FALSE(inner.contains("bodyTracker"));
      if (inner.contains("game") && inner["game"].is_object() &&
          inner["game"].contains("bodyTracker")) {
        saw_nested_body_tracker = true;
      }
    }
  }
  EXPECT_TRUE(saw_nested_body_tracker);
}

TEST(RealConnectCoreAdapterTest, ReentrantCoreHandlerCallbacksDoNotDeadlock) {
  ScopedTempDir tmp;
  auto bridge = std::make_unique<capture::LoopbackServiceBridge>("reentrant-test");
  capture::LoopbackServiceBridge* raw_bridge = bridge.get();

  capture::CoreHandlerDependencies deps{};
  deps.service_bridge = std::move(bridge);
  deps.capture_backend = std::make_unique<capture::SyntheticTestCapture>();
  deps.virtual_display_backend = capture::CreateHeadlessVirtualDisplayBackend();
  deps.input_backend = std::make_unique<capture::MockInputBackend>();
  deps.clipboard_backend = std::make_unique<capture::MockClipboardBackend>();
  capture::GpuMetricsSample gpu_sample{};
  gpu_sample.valid = true;
  gpu_sample.gpu_name = "Mock GPU";
  deps.gpu_monitor_backend = std::make_unique<capture::MockGpuMonitorBackend>(gpu_sample);
  capture::GlobalCoreHandler().ConfigureDependencies(std::move(deps));

  RecordingUiSink sink;
  OrchestratorConfig cfg{};
  cfg.config_dir = tmp.Path() / "cfg";
  cfg.log_dir = tmp.Path() / "logs";
  cfg.app_version = "20.6.7";

  DesktopOrchestrator orch(std::make_unique<SettingsStore>(cfg.config_dir),
                           std::make_unique<RealConnectCoreAdapter>(),
                           std::make_unique<FakeServiceSupervisor>(), &sink, cfg);
  ASSERT_TRUE(orch.Start(1000));
  ASSERT_NE(raw_bridge, nullptr);

  // Trigger reentrant CoreHandler callbacks on center_queue_:
  // OnReceiveJsonTrampoline -> DesktopOrchestrator -> core_adapter -> CoreHandler ->
  // synchronous OnVirtualDisplayAddedTrampoline / SetPrivacyForDisplay / RefreshCaptureObjectList.
  raw_bridge->SimulateReceiveJsonEvent("StartDisplayDetectRequest", R"({"request_id":"rd-1"})");
  raw_bridge->SimulateReceiveJsonEvent("AddVirtualDisplayRequest",
                                       R"({"request_id":"rvd-1","frame_rate":60})");
  raw_bridge->SimulateReceiveJsonEvent("SetPrivacyModeRequest",
                                       R"({"request_id":"rpriv-1","privacy_mode":1})");

  bool saw_detect = false;
  bool saw_vd = false;
  bool saw_priv = false;
  std::vector<capture::LoopbackServiceBridge::RecordedJsonEvent> recorded;
  for (int attempt = 0; attempt < 200; ++attempt) {
    // Advance clock past NV-GPU-only 10s deferred flush window if running on an NV-only host.
    orch.Tick(1000 + static_cast<int64_t>(attempt + 1) * 1000);
    recorded = raw_bridge->SentJsonEvents();
    saw_detect = false;
    saw_vd = false;
    saw_priv = false;
    for (const auto& ev : recorded) {
      if (ev.type == "StartDisplayDetectResponse") saw_detect = true;
      if (ev.type == "AddVirtualDisplayResponse") saw_vd = true;
      if (ev.type == "SetPrivacyModeResponse") saw_priv = true;
    }
    if (saw_detect && saw_vd && saw_priv) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  for (const auto& ev : recorded) {
    const auto parsed = client::PICOConnectExternal::JsonToProto(ev.type, ev.json);
    EXPECT_TRUE(parsed.has_value()) << "event=" << ev.type << " json=" << ev.json;
  }
  EXPECT_TRUE(saw_detect);
  EXPECT_TRUE(saw_vd);
  EXPECT_TRUE(saw_priv);

  orch.Shutdown();
  capture::GlobalCoreHandler().ConfigureDependencies({});
}

TEST(ClientSdkServiceBridgeTest, RegistersFactoryAndCreatesBridge) {
  RegisterClientSdkServiceBridgeFactory("/tmp/openpico_nonexistent_test_pipe.sock");
  auto bridge = capture::CreateDefaultServiceBridge();
  ASSERT_NE(bridge, nullptr);
  EXPECT_EQ(bridge->GetClientId().size(), 8U);
  bridge->SetObserver(nullptr);
  EXPECT_EQ(bridge->Disconnect(), 0);
  // Restore default loopback factory for any subsequent tests.
  capture::RegisterDefaultServiceBridgeFactory({});
}

TEST(ClientSdkServiceBridgeTest, SubmitCapturedFrameDeliversByteIdenticalBgraAndDmaBuf) {
  static std::atomic<uint64_t> sock_seq{0};
  const std::string sock_path =
      "/tmp/openpico_shell_frm_" + std::to_string(static_cast<long long>(::getpid())) + "_" +
      std::to_string(sock_seq.fetch_add(1, std::memory_order_relaxed)) + ".sock";

  struct ReceivedCopy {
    uint64_t display_id = 0;
    uint64_t timestamp_ms = 0;
    uint64_t frame_index = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t fourcc = 0;
    uint64_t drm_modifier = 0;
    bool is_dmabuf = false;
    std::vector<uint8_t> bytes;
  };

  std::mutex rx_mu;
  std::condition_variable rx_cv;
  std::vector<ReceivedCopy> received;

  common::DesktopFrameIpcServer server(sock_path);
  ASSERT_TRUE(server.Start([&](const common::ReceivedDesktopFrame& f) {
    ReceivedCopy copy{};
    copy.display_id = f.display_id;
    copy.timestamp_ms = f.timestamp_ms;
    copy.frame_index = f.frame_index;
    copy.width = f.width;
    copy.height = f.height;
    copy.stride = f.stride;
    copy.fourcc = f.fourcc;
    copy.drm_modifier = f.drm_modifier;
    copy.is_dmabuf = f.IsDmaBuf();
    if (f.IsDmaBuf()) {
      copy.bytes.resize(static_cast<size_t>(f.size_bytes));
      const ssize_t n = ::pread(f.dmabuf_fd, copy.bytes.data(), copy.bytes.size(), 0);
      if (n >= 0) {
        copy.bytes.resize(static_cast<size_t>(n));
      } else {
        copy.bytes.clear();
      }
    } else {
      copy.bytes.assign(f.bgra_view.begin(), f.bgra_view.end());
    }
    {
      std::lock_guard<std::mutex> lk(rx_mu);
      received.push_back(std::move(copy));
    }
    rx_cv.notify_all();
  }));

  auto wait_for_count = [&](size_t target) {
    std::unique_lock<std::mutex> lk(rx_mu);
    return rx_cv.wait_for(lk, std::chrono::seconds(2), [&] { return received.size() >= target; });
  };

  ClientSdkServiceBridge bridge("/tmp/openpico_unused_ctl.sock", sock_path);
  const uint64_t disp_id = capture::MakeCaptureObjectId(42, capture::DisplayType::kPhysical);

  // 1) CPU BGRA frame with stride=0 (auto width*4) -> byte-identical delivery.
  capture::CapturedFrame bgra_frame{};
  bgra_frame.object_id = disp_id;
  bgra_frame.timestamp_ms = 123456;
  bgra_frame.frame_index = 7;
  bgra_frame.width = 64;
  bgra_frame.height = 32;
  bgra_frame.stride = 0;
  bgra_frame.bgra_pixels.resize(64U * 32U * 4U);
  for (size_t i = 0; i < bgra_frame.bgra_pixels.size(); ++i) {
    bgra_frame.bgra_pixels[i] = static_cast<uint8_t>((i * 37U + 13U) & 0xFFU);
  }
  ASSERT_TRUE(bridge.SubmitCapturedFrame(bgra_frame));
  ASSERT_TRUE(wait_for_count(1U));

  {
    std::lock_guard<std::mutex> lk(rx_mu);
    const auto& got = received[0];
    EXPECT_FALSE(got.is_dmabuf);
    EXPECT_EQ(got.display_id, disp_id);
    EXPECT_EQ(got.timestamp_ms, 123456U);
    EXPECT_EQ(got.frame_index, 7U);
    EXPECT_EQ(got.width, 64U);
    EXPECT_EQ(got.height, 32U);
    EXPECT_EQ(got.stride, 256U);
    EXPECT_EQ(got.fourcc, common::kFrameFourccArgb8888);
    EXPECT_EQ(got.bytes, bgra_frame.bgra_pixels);
  }

  // 2) Padded-stride BGRA frame (resolution/stride change triggers pool reallocation).
  capture::CapturedFrame padded_frame{};
  padded_frame.object_id = disp_id;
  padded_frame.timestamp_ms = 123472;
  padded_frame.frame_index = 8;
  padded_frame.width = 48;
  padded_frame.height = 16;
  padded_frame.stride = 256;
  padded_frame.drm_fourcc = common::kFrameFourccXrgb8888;
  padded_frame.bgra_pixels.resize(256U * 16U);
  for (size_t i = 0; i < padded_frame.bgra_pixels.size(); ++i) {
    padded_frame.bgra_pixels[i] = static_cast<uint8_t>((i * 19U + 5U) & 0xFFU);
  }
  ASSERT_TRUE(bridge.SubmitCapturedFrame(padded_frame));
  ASSERT_TRUE(wait_for_count(2U));

  {
    std::lock_guard<std::mutex> lk(rx_mu);
    const auto& got = received[1];
    EXPECT_FALSE(got.is_dmabuf);
    EXPECT_EQ(got.stride, 256U);
    EXPECT_EQ(got.fourcc, common::kFrameFourccXrgb8888);
    EXPECT_EQ(got.bytes, padded_frame.bgra_pixels);
  }

  // 3) DMA-BUF (kVulkanMemoryFd) frame over SCM_RIGHTS.
  base::UniqueFd memfd(::memfd_create("openpico-test-dmabuf", MFD_CLOEXEC));
  ASSERT_TRUE(memfd.Valid());
  std::vector<uint8_t> dma_bytes(16U * 8U * 4U);
  for (size_t i = 0; i < dma_bytes.size(); ++i) {
    dma_bytes[i] = static_cast<uint8_t>((i * 11U + 3U) & 0xFFU);
  }
  ASSERT_EQ(::write(memfd.Get(), dma_bytes.data(), dma_bytes.size()),
            static_cast<ssize_t>(dma_bytes.size()));

  capture::CapturedFrame dma_frame{};
  dma_frame.object_id = disp_id;
  dma_frame.timestamp_ms = 123490;
  dma_frame.frame_index = 9;
  dma_frame.width = 16;
  dma_frame.height = 8;
  dma_frame.stride = 64;
  dma_frame.drm_fourcc = common::kFrameFourccArgb8888;
  dma_frame.drm_modifier = 0;
  dma_frame.image.type = common::GraphicsImageType::kVulkanMemoryFd;
  dma_frame.image.handle = static_cast<uint64_t>(memfd.Get());
  ASSERT_TRUE(bridge.SubmitCapturedFrame(dma_frame));
  ASSERT_TRUE(wait_for_count(3U));

  {
    std::lock_guard<std::mutex> lk(rx_mu);
    const auto& got = received[2];
    EXPECT_TRUE(got.is_dmabuf);
    EXPECT_EQ(got.display_id, disp_id);
    EXPECT_EQ(got.frame_index, 9U);
    EXPECT_EQ(got.bytes, dma_bytes);
  }

  EXPECT_EQ(bridge.Disconnect(), 0);
  server.Stop();
  std::error_code ec;
  std::filesystem::remove(sock_path, ec);
}

TEST(ClientSdkServiceBridgeTest, SubmitCapturedFrameBorrowedSourceWritesBitExactDirectToShm) {
  static std::atomic<uint64_t> sock_seq{0};
  const std::string sock_path =
      "/tmp/openpico_shell_borrowed_" + std::to_string(static_cast<long long>(::getpid())) + "_" +
      std::to_string(sock_seq.fetch_add(1U, std::memory_order_relaxed)) + ".sock";

  struct ReceivedFrameCopy {
    uint64_t frame_index = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> bytes;
  };

  std::mutex rx_mu;
  std::condition_variable rx_cv;
  std::vector<ReceivedFrameCopy> received;

  common::DesktopFrameIpcServer server(sock_path);
  ASSERT_TRUE(server.Start([&](const common::ReceivedDesktopFrame& f) {
    ReceivedFrameCopy copy{};
    copy.frame_index = f.frame_index;
    copy.width = f.width;
    copy.height = f.height;
    copy.stride = f.stride;
    copy.bytes.assign(f.bgra_view.begin(), f.bgra_view.end());
    {
      std::lock_guard<std::mutex> lk(rx_mu);
      received.push_back(std::move(copy));
    }
    rx_cv.notify_all();
  }));

  auto wait_for_count = [&](size_t target) {
    std::unique_lock<std::mutex> lk(rx_mu);
    return rx_cv.wait_for(lk, std::chrono::seconds(2), [&] { return received.size() >= target; });
  };

  ClientSdkServiceBridge bridge("/tmp/openpico_unused_ctl2.sock", sock_path);
  const uint64_t disp_id = capture::MakeCaptureObjectId(77, capture::DisplayType::kPhysical);

  // 1) Same-size padded RGBA borrowed source (empty bgra_pixels) -> direct RGBA->BGRA in SHM.
  constexpr uint32_t kW1 = 64U;
  constexpr uint32_t kH1 = 32U;
  constexpr uint32_t kSrcStride1 = 288U;
  std::vector<uint8_t> rgba_src(static_cast<size_t>(kSrcStride1) * kH1, 0U);
  for (uint32_t y = 0; y < kH1; ++y) {
    for (uint32_t x = 0; x < kW1; ++x) {
      const size_t off = static_cast<size_t>(y) * kSrcStride1 + static_cast<size_t>(x) * 4U;
      rgba_src[off + 0U] = static_cast<uint8_t>((x * 7U + y) & 0xFFU);
      rgba_src[off + 1U] = static_cast<uint8_t>((y * 11U + x) & 0xFFU);
      rgba_src[off + 2U] = static_cast<uint8_t>(((x ^ y) * 5U) & 0xFFU);
      rgba_src[off + 3U] = static_cast<uint8_t>(0x40U + (x & 0x3FU));
    }
  }
  std::vector<uint8_t> expected_1;
  ASSERT_TRUE(capture::ConvertAndResizeToBgra(
      rgba_src.data(), kW1, kH1, kSrcStride1, capture::PixelFormat32::kRgba, kW1, kH1,
      &expected_1));

  capture::CapturedFrame f1{};
  f1.object_id = disp_id;
  f1.timestamp_ms = 555001;
  f1.frame_index = 101;
  f1.width = kW1;
  f1.height = kH1;
  f1.stride = kW1 * 4U;
  f1.borrowed_src_pixels = rgba_src.data();
  f1.borrowed_src_width = kW1;
  f1.borrowed_src_height = kH1;
  f1.borrowed_src_stride = kSrcStride1;
  f1.borrowed_src_format = static_cast<uint32_t>(capture::PixelFormat32::kRgba);
  ASSERT_TRUE(f1.bgra_pixels.empty());
  ASSERT_TRUE(bridge.SubmitCapturedFrame(f1));
  ASSERT_TRUE(wait_for_count(1U));

  {
    std::lock_guard<std::mutex> lk(rx_mu);
    EXPECT_EQ(received[0].frame_index, 101U);
    EXPECT_EQ(received[0].width, kW1);
    EXPECT_EQ(received[0].height, kH1);
    EXPECT_EQ(received[0].stride, kW1 * 4U);
    EXPECT_EQ(received[0].bytes, expected_1);
  }

  // 2) Downscaled BGRx borrowed source (96x48 -> 64x32, alpha=0xFF) direct into SHM.
  constexpr uint32_t kSrcW2 = 96U;
  constexpr uint32_t kSrcH2 = 48U;
  std::vector<uint8_t> bgrx_src(static_cast<size_t>(kSrcW2) * kSrcH2 * 4U, 0U);
  for (size_t i = 0; i < bgrx_src.size(); i += 4U) {
    bgrx_src[i + 0U] = static_cast<uint8_t>((i * 3U) & 0xFFU);
    bgrx_src[i + 1U] = static_cast<uint8_t>((i * 5U + 17U) & 0xFFU);
    bgrx_src[i + 2U] = static_cast<uint8_t>((i * 7U + 31U) & 0xFFU);
    bgrx_src[i + 3U] = 0x12U;  // Must be normalized to 0xFF.
  }
  std::vector<uint8_t> expected_2;
  ASSERT_TRUE(capture::ConvertAndResizeToBgra(
      bgrx_src.data(), kSrcW2, kSrcH2, kSrcW2 * 4U, capture::PixelFormat32::kBgrx, kW1, kH1,
      &expected_2));

  capture::CapturedFrame f2{};
  f2.object_id = disp_id;
  f2.timestamp_ms = 555012;
  f2.frame_index = 102;
  f2.width = kW1;
  f2.height = kH1;
  f2.stride = kW1 * 4U;
  f2.borrowed_src_pixels = bgrx_src.data();
  f2.borrowed_src_width = kSrcW2;
  f2.borrowed_src_height = kSrcH2;
  f2.borrowed_src_stride = kSrcW2 * 4U;
  f2.borrowed_src_format = static_cast<uint32_t>(capture::PixelFormat32::kBgrx);
  ASSERT_TRUE(f2.bgra_pixels.empty());
  ASSERT_TRUE(bridge.SubmitCapturedFrame(f2));
  ASSERT_TRUE(wait_for_count(2U));

  {
    std::lock_guard<std::mutex> lk(rx_mu);
    EXPECT_EQ(received[1].frame_index, 102U);
    EXPECT_EQ(received[1].bytes, expected_2);
  }

  EXPECT_EQ(bridge.Disconnect(), 0);
  server.Stop();
  std::error_code ec;
  std::filesystem::remove(sock_path, ec);
}

TEST(ClientSdkServiceBridgeTest, ForwardsToggleVirtualKeyboardAndUsbFaultOverRealLocalIpc) {
  static std::atomic<uint64_t> ipc_seq{0};
  const std::string pipe_path =
      "/tmp/openpico_shell_vkbd_" + std::to_string(static_cast<long long>(::getpid())) + "_" +
      std::to_string(ipc_seq.fetch_add(1U, std::memory_order_relaxed)) + ".sock";

  struct RecordingBridgeObserver final : public capture::ICoreServiceBridgeObserver {
    void OnConnectToService(int32_t err, std::string_view /*client_id*/) override {
      {
        std::lock_guard<std::mutex> lk(mu);
        connected = (err == 0);
      }
      cv.notify_all();
    }
    void OnDisconnectFromService(int32_t /*err*/) override {}
    void OnReceiveJsonEvent(std::string_view type, std::string_view payload) override {
      {
        std::lock_guard<std::mutex> lk(mu);
        json_events.emplace_back(std::string(type), std::string(payload));
      }
      cv.notify_all();
    }
    void OnInputDeviceEvent(const common::InputDeviceEvent& /*event*/) override {}
    void OnMotionEvent(const capture::MotionInputEvent& /*event*/) override {}
    void OnControllerButtonEvent(const common::ControllerButton& /*event*/) override {}
    void OnXrShellInputEvent(const capture::XrShellInputEvent& /*event*/) override {}
    void OnClipboardUpdate(std::string_view /*mime*/, std::string_view /*tag*/,
                           std::span<const uint8_t> /*data*/) override {}
    void OnPchEnableEvent(bool /*enabled*/) override {}
    void OnPchActiveEvent(bool /*active*/, int32_t /*arg2*/) override {}

    std::mutex mu;
    std::condition_variable cv;
    bool connected = false;
    std::vector<std::pair<std::string, std::string>> json_events;
  };

  struct MiniLocalRpcServer final : public base::ITransportServerObserver,
                                    public std::enable_shared_from_this<MiniLocalRpcServer> {
    explicit MiniLocalRpcServer(std::string path)
        : path_(std::move(path)), queue_(std::make_shared<base::TaskQueue>("vkbd-test-srv")) {
      queue_->Start();
    }
    ~MiniLocalRpcServer() override {
      Stop();
      queue_->Stop();
      std::error_code ec;
      std::filesystem::remove(path_, ec);
    }
    bool Start() {
      base::TransportServerConfig cfg{};
      cfg.type = base::TransportType::kLocalStream;
      cfg.local_addr = base::NetworkEndpoint{.host = path_, .port = 0U};
      cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
      server_ = std::make_shared<base::TransportServerLocalStream>(cfg, nullptr);
      return server_->Start(weak_from_this());
    }
    void Stop() {
      if (server_) server_->Stop();
      std::shared_ptr<protocol::RpcEndpoint> rpc;
      std::shared_ptr<protocol::ChannelMultiplexer> mux;
      std::shared_ptr<base::ITransportSession> transport;
      {
        std::lock_guard<std::mutex> lk(mu_);
        rpc = std::move(rpc_);
        mux = std::move(mux_);
        transport = std::move(transport_);
      }
      if (rpc) rpc->Stop();
      if (mux) mux->DetachSession();
      if (transport) transport->Close();
    }
    void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
      auto mux = std::make_shared<protocol::ChannelMultiplexer>();
      auto rpc = std::make_shared<protocol::RpcEndpoint>(
          queue_->Executor(), [mux](std::vector<std::byte> bytes) {
            return mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
          });
      std::weak_ptr<protocol::RpcEndpoint> weak_rpc = rpc;
      mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
        if (auto r = weak_rpc.lock()) {
          r->OnReceiveChannelPayload(ch, payload);
        }
      });
      rpc->RegisterRequestHandler(
          protocol::streaming_client_cmd::kConnectToService,
          [](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
            ps_rpc::ConnectToServiceReq req;
            (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));
            ps_rpc::ConnectToServiceResp resp;
            resp.mutable_result()->set_result_code(0);
            resp.mutable_result()->set_description("Success");
            resp.set_client_id(req.client_id());
            resp.set_service_id("xre_vkbd");
            resp.set_service_version(std::string(protocol::ipc_constants::kServiceVersion));
            std::string wire;
            (void)resp.SerializeToString(&wire);
            std::vector<std::byte> bytes(wire.size());
            std::memcpy(bytes.data(), wire.data(), wire.size());
            reply(0, bytes);
          });
      rpc->RegisterRequestHandler(
          protocol::streaming_client_cmd::kDisconnectFromService,
          [](uint32_t /*cmd*/, std::span<const std::byte> body, protocol::RpcReplyFn reply) {
            ps_rpc::DisconnectFromServiceReq req;
            (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));
            ps_rpc::DisconnectFromServiceResp resp;
            resp.mutable_result()->set_result_code(0);
            resp.mutable_result()->set_description("Success");
            resp.set_client_id(req.client_id());
            std::string wire;
            (void)resp.SerializeToString(&wire);
            std::vector<std::byte> bytes(wire.size());
            std::memcpy(bytes.data(), wire.data(), wire.size());
            reply(0, bytes);
          });
      mux->AttachSession(session);
      rpc->Start();
      (void)session->Start();
      {
        std::lock_guard<std::mutex> lk(mu_);
        transport_ = std::move(session);
        mux_ = std::move(mux);
        rpc_ = std::move(rpc);
      }
    }
    void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

    bool SendEventMessage(const ps_rpc::EventMessage& ev) {
      std::shared_ptr<protocol::RpcEndpoint> rpc;
      {
        std::lock_guard<std::mutex> lk(mu_);
        rpc = rpc_;
      }
      if (!rpc) return false;
      std::string wire;
      if (!ev.SerializeToString(&wire)) return false;
      std::vector<std::byte> bytes(wire.size());
      std::memcpy(bytes.data(), wire.data(), wire.size());
      return rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, bytes) ==
             protocol::RpcError::kOk;
    }

    std::string path_;
    std::shared_ptr<base::TaskQueue> queue_;
    std::shared_ptr<base::TransportServerLocalStream> server_;
    std::mutex mu_;
    std::shared_ptr<base::ITransportSession> transport_;
    std::shared_ptr<protocol::ChannelMultiplexer> mux_;
    std::shared_ptr<protocol::RpcEndpoint> rpc_;
  };

  auto srv = std::make_shared<MiniLocalRpcServer>(pipe_path);
  ASSERT_TRUE(srv->Start());

  RecordingBridgeObserver obs;
  ClientSdkServiceBridge bridge(pipe_path);
  bridge.SetObserver(&obs);
  ASSERT_EQ(bridge.Connect(), 0);
  {
    std::unique_lock<std::mutex> lk(obs.mu);
    ASSERT_TRUE(obs.cv.wait_for(lk, std::chrono::seconds(2), [&] { return obs.connected; }));
  }

  ps_rpc::pico_connect::ToggleVirtualKeyboardEvent vk_on;
  vk_on.set_state(1);
  auto vk_ev = protocol::MakeEventMessage(vk_on);
  ASSERT_TRUE(vk_ev.has_value());
  ASSERT_TRUE(srv->SendEventMessage(*vk_ev));

  ps_rpc::pico_connect::UsbFaultEvent uf;
  uf.set_payload(R"({"fault":"EPIPE"})");
  auto uf_ev = protocol::MakeEventMessage(uf);
  ASSERT_TRUE(uf_ev.has_value());
  ASSERT_TRUE(srv->SendEventMessage(*uf_ev));

  {
    std::unique_lock<std::mutex> lk(obs.mu);
    ASSERT_TRUE(obs.cv.wait_for(lk, std::chrono::seconds(2),
                                [&] { return obs.json_events.size() >= 2U; }));
    EXPECT_EQ(obs.json_events[0].first, "ToggleVirtualKeyboardEvent");
    EXPECT_EQ(json::parse(obs.json_events[0].second)["state"], 1);
    EXPECT_EQ(obs.json_events[1].first, "UsbFaultEvent");
    EXPECT_EQ(json::parse(obs.json_events[1].second)["payload"], R"({"fault":"EPIPE"})");
  }

  // Verify DesktopOrchestrator processes forwarded ToggleVirtualKeyboardEvent cleanly.
  ScopedTempDir tmp;
  RecordingUiSink sink;
  OrchestratorConfig cfg{};
  cfg.config_dir = tmp.Path() / "cfg";
  cfg.log_dir = tmp.Path() / "logs";
  DesktopOrchestrator orch(std::make_unique<SettingsStore>(cfg.config_dir),
                           std::make_unique<FakeConnectCoreAdapter>(),
                           std::make_unique<FakeServiceSupervisor>(), &sink, cfg);
  ASSERT_TRUE(orch.Start(1000));
  EXPECT_EQ(orch.VirtualKeyboardState(), 0);
  orch.OnReceiveJsonEvent(obs.json_events[0].first, obs.json_events[0].second);
  EXPECT_EQ(orch.VirtualKeyboardState(), 1);
  orch.OnReceiveJsonEvent("ToggleVirtualKeyboardEvent", R"({"state":0})");
  EXPECT_EQ(orch.VirtualKeyboardState(), 0);
  orch.Shutdown();

  EXPECT_EQ(bridge.Disconnect(), 0);
  bridge.SetObserver(nullptr);
  srv->Stop();
}

TEST_F(OrchestratorTest, DisplayStreamingClamps5400x3037AndNormalizes90000MillihertzFps) {
  orch_->OnConnectToService(0, "pc-client-4k");

  // 1) FormatDisplayInfo must send refresh_rate_khz in Hz (90, not 90000), and normalize
  //    millihertz inputs if a backend ever supplies 90000.
  const uint64_t phys_4k_id = capture::MakeCaptureObjectId(1, capture::DisplayType::kPhysical);
  const uint64_t phys_1080_id = capture::MakeCaptureObjectId(2, capture::DisplayType::kPhysical);
  const CaptureObject disp_4k =
      MakeDisplayObj(phys_4k_id, capture::DisplayType::kPhysical, "DP-4K", 3840, 2160, 90, 0.0);
  const CaptureObject disp_1080 = MakeDisplayObj(
      phys_1080_id, capture::DisplayType::kPhysical, "HDMI-1080", 1920, 1080, 90000, 3840.0);

  const json info_4k = DesktopOrchestrator::FormatDisplayInfo(disp_4k);
  EXPECT_EQ(info_4k["refresh_rate_khz"], 90);
  const json info_1080 = DesktopOrchestrator::FormatDisplayInfo(disp_1080);
  EXPECT_EQ(info_1080["refresh_rate_khz"], 90);

  core_->displays_ = {disp_4k, disp_1080};
  orch_->OnReceiveJsonEvent("StartDisplayDetectRequest", R"({"request_id":"det-4k"})");
  ASSERT_EQ(core_->sent_events_.back().first, "StartDisplayDetectResponse");
  const json det_resp = json::parse(core_->sent_events_.back().second);
  ASSERT_EQ(det_resp["display_infos"].size(), 2U);
  EXPECT_EQ(det_resp["display_infos"][0]["refresh_rate_khz"], 90);
  EXPECT_EQ(det_resp["display_infos"][1]["refresh_rate_khz"], 90);

  // 2) Live PICO 4 Ultra case: HMD asks for 5400x3037@90000 on a 3840x2160 display ->
  //    must clamp to 3840x2160@90 (even dims, no upscaling, Hz fps) in both StartCapture
  //    and StartDisplayStreamingResponse.
  const json req_4k = {
      {"request_id", "s-4k"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(phys_4k_id)},
                     {"resolution", {{"width", 5400}, {"height", 3037}, {"scale", 1.0}}},
                     {"frame_rate", 90000},
                     {"bitrate_kbps", 80000}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", req_4k.dump());
  ASSERT_FALSE(core_->capture_starts_.empty());
  EXPECT_EQ(core_->capture_starts_.back().object_id, phys_4k_id);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 3840.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 2160.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 90);
  {
    ASSERT_EQ(core_->sent_events_.back().first, "StartDisplayStreamingResponse");
    const std::string& raw = core_->sent_events_.back().second;
    EXPECT_TRUE(
        client::PICOConnectExternal::JsonToProto("StartDisplayStreamingResponse", raw).has_value());
    const json resp = json::parse(raw);
    ASSERT_EQ(resp["streaming_params"].size(), 1U);
    const auto& sp = resp["streaming_params"][0];
    EXPECT_DOUBLE_EQ(sp["resolution"]["width"].get<double>(), 3840.0);
    EXPECT_DOUBLE_EQ(sp["resolution"]["height"].get<double>(), 2160.0);
    EXPECT_DOUBLE_EQ(sp["capture_resolution"]["width"].get<double>(), 3840.0);
    EXPECT_DOUBLE_EQ(sp["capture_resolution"]["height"].get<double>(), 2160.0);
    EXPECT_EQ(sp["frame_rate"], 90);
    EXPECT_EQ(sp["reason"]["result_code"], 0);
  }

  // 3) Never upscale past physical display: 5400x3037@90000 on a 1920x1080 display -> 1920x1080@90.
  const json req_1080 = {
      {"request_id", "s-1080"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(phys_1080_id)},
                     {"resolution", {{"width", 5400}, {"height", 3037}, {"scale", 1.0}}},
                     {"frame_rate", 90000}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", req_1080.dump());
  EXPECT_EQ(core_->capture_starts_.back().object_id, phys_1080_id);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 1920.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 1080.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 90);

  // 4) Uncached / unknown display ID with 5400x3037@90000 in ChangeDisplayStreamingParamRequest ->
  //    clamped to hardware-encodable <= 3840x2160 with even dimensions and normalized fps.
  const uint64_t unknown_id = capture::MakeCaptureObjectId(99, capture::DisplayType::kPhysical);
  const json chg_req = {
      {"request_id", "c-unk"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(unknown_id)},
                     {"resolution", {{"width", 5400}, {"height", 3037}, {"scale", 1.0}}},
                     {"frame_rate", 90000}}})},
  };
  orch_->OnReceiveJsonEvent("ChangeDisplayStreamingParamRequest", chg_req.dump());
  EXPECT_EQ(core_->capture_starts_.back().object_id, unknown_id);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 3840.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 2160.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 90);
  {
    ASSERT_EQ(core_->sent_events_.back().first, "ChangeDisplayStreamingParamResponse");
    const std::string& raw = core_->sent_events_.back().second;
    EXPECT_TRUE(
        client::PICOConnectExternal::JsonToProto("ChangeDisplayStreamingParamResponse", raw)
            .has_value());
    const json resp = json::parse(raw);
    ASSERT_EQ(resp["streaming_params"].size(), 1U);
    const auto& sp = resp["streaming_params"][0];
    EXPECT_DOUBLE_EQ(sp["resolution"]["width"].get<double>(), 3840.0);
    EXPECT_DOUBLE_EQ(sp["resolution"]["height"].get<double>(), 2160.0);
    EXPECT_DOUBLE_EQ(sp["capture_resolution"]["width"].get<double>(), 3840.0);
    EXPECT_DOUBLE_EQ(sp["capture_resolution"]["height"].get<double>(), 2160.0);
    EXPECT_EQ(sp["frame_rate"], 90);
    EXPECT_EQ(sp["reason"]["result_code"], 0);
  }

  // 5) Millihertz 59940 -> 60 Hz for 1280x720 in StartCapture + StartDisplayStreamingResponse.
  const json req_59940 = {
      {"request_id", "s-59940"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(phys_4k_id)},
                     {"resolution", {{"width", 1280}, {"height", 720}, {"scale", 1.0}}},
                     {"frame_rate", 59940}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", req_59940.dump());
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 1280.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 720.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 60);
  {
    ASSERT_EQ(core_->sent_events_.back().first, "StartDisplayStreamingResponse");
    const std::string& raw = core_->sent_events_.back().second;
    EXPECT_TRUE(
        client::PICOConnectExternal::JsonToProto("StartDisplayStreamingResponse", raw).has_value());
    const json resp = json::parse(raw);
    EXPECT_DOUBLE_EQ(resp["streaming_params"][0]["resolution"]["width"].get<double>(), 1280.0);
    EXPECT_DOUBLE_EQ(resp["streaming_params"][0]["resolution"]["height"].get<double>(), 720.0);
    EXPECT_EQ(resp["streaming_params"][0]["frame_rate"], 60);
  }

  // 6) Portrait 3037x5400@90000 clamps to 2160x3840@90 (matching server ClampDesktopResolution).
  const json req_portrait = {
      {"request_id", "s-portrait"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(unknown_id)},
                     {"resolution", {{"width", 3037}, {"height", 5400}, {"scale", 1.0}}},
                     {"frame_rate", 90000}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", req_portrait.dump());
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 2160.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 3840.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 90);

  // 7) Prefer smaller capture_resolution (1920x1080) over oversized resolution (5400x3037).
  const json req_cap_pref = {
      {"request_id", "s-cap-pref"},
      {"streaming_params",
       json::array({{{"display_id", std::to_string(phys_4k_id)},
                     {"resolution", {{"width", 5400}, {"height", 3037}, {"scale", 1.0}}},
                     {"capture_resolution", {{"width", 1920}, {"height", 1080}, {"scale", 1.0}}},
                     {"frame_rate", 90000}}})},
  };
  orch_->OnReceiveJsonEvent("StartDisplayStreamingRequest", req_cap_pref.dump());
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().width, 1920.0);
  EXPECT_DOUBLE_EQ(core_->capture_starts_.back().height, 1080.0);
  EXPECT_EQ(core_->capture_starts_.back().fps, 90);
}

TEST_F(OrchestratorTest, DeviceListDeviceStateStatsAutostartCloseModalAndCodecCache) {
  orch_->OnConnectToService(0, "pc-client-rsi1");

  // 1) P1-10: Codec probe is lazy (does not stall Start()) and cached across repeated
  //    renderer-ready / get-settings-state tab reads; explicit diagnostics refreshes it.
  EXPECT_EQ(core_->probe_codec_calls_, 0);
  orch_->HandleSend("renderer-ready", json::array());
  for (int i = 0; i < 4; ++i) {
    orch_->HandleSend("get-settings-state", json::array());
  }
  EXPECT_EQ(core_->probe_codec_calls_, 1);
  EXPECT_TRUE(orch_->HandleInvoke("linux:get-diagnostics", json::array()).ok);
  EXPECT_EQ(core_->probe_codec_calls_, 2);

  // 2) P1-7: First-install renderer-ready emits set-close-type-modal-state(true), then false
  //    after the user answers the close-to-tray modal.
  ASSERT_TRUE(sink_.HasEvent("set-close-type-modal-state"));
  EXPECT_EQ(sink_.LastEventArgs("set-close-type-modal-state")[0], true);
  orch_->HandleSend("close-app-to-tray", json::array({true}));
  EXPECT_EQ(sink_.LastEventArgs("set-close-type-modal-state")[0], false);

  // 3) P1-7: loginItem toggle writes and removes <sandbox>/autostart/openpico-connect.desktop.
  const auto autostart_file = tmp_.Path() / "autostart" / "openpico-connect.desktop";
  orch_->HandleSend("update-login-item-settings", json::array({true}));
  ASSERT_TRUE(std::filesystem::exists(autostart_file));
  {
    std::ifstream ifs(autostart_file);
    const std::string content((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("[Desktop Entry]"), std::string::npos);
    EXPECT_NE(content.find("--open-as-hidden"), std::string::npos);
    EXPECT_NE(content.find("X-GNOME-Autostart-enabled=true"), std::string::npos);
  }
  orch_->HandleSend("update-login-item-settings", json::array({false}));
  EXPECT_FALSE(std::filesystem::exists(autostart_file));
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "general", json::array({"loginItem"}), true}));
  EXPECT_TRUE(std::filesystem::exists(autostart_file));

  // 4) P0-6: UpdateExternalDeviceListEvent populates discovered devices & emits devices-updated.
  const json dev_list_evt = {
      {"device_list",
       json::array({
           {{"operation_type", "kListOperationAdd"},
            {"device_info",
             {{"device_id", "hmd-lan-1"},
              {"device_name", "PICO 4 Ultra"},
              {"device_os_type", "SPARROW"}}},
            {"connection_type", "kConnectionTcp"},
            {"state_type", "kPICOConnectStateIdle"},
            {"connection_detail", "192.168.1.88"},
            {"app_info", {{"app_version_name", "20.6.7"}}}},
           {{"operation_type", "kListOperationAdd"},
            {"device_info",
             {{"device_id", "hmd-usb-2"},
              {"device_name", "PICO 4 Pro"},
              {"device_os_type", "PICO_PRO"}}},
            {"connection_type", "kConnectionUsb"},
            {"state_type", "kPICOConnectStateIdle"}},
       })},
  };
  orch_->OnReceiveJsonEvent("UpdateExternalDeviceListEvent", dev_list_evt.dump());
  const auto listed = orch_->HandleInvoke("linux:get-discovered-devices", json::array());
  ASSERT_TRUE(listed.ok);
  ASSERT_EQ(listed.value.size(), 2U);
  EXPECT_EQ(listed.value[0]["id"], "hmd-lan-1");
  EXPECT_EQ(listed.value[0]["address"], "192.168.1.88");
  EXPECT_EQ(listed.value[0]["transport"], "wifi");
  EXPECT_EQ(listed.value[1]["id"], "hmd-usb-2");
  EXPECT_EQ(listed.value[1]["transport"], "usb");
  ASSERT_FALSE(sink_.linux_events_.empty());
  EXPECT_EQ(sink_.linux_events_.back().first, "devices-updated");
  EXPECT_EQ(sink_.linux_events_.back().second.size(), 2U);

  // Remove hmd-usb-2 via kListOperationRemove.
  const json remove_evt = {
      {"device_list",
       json::array({{{"operation_type", "kListOperationRemove"},
                     {"device_info", {{"device_id", "hmd-usb-2"}}}}})},
  };
  orch_->OnReceiveJsonEvent("UpdateExternalDeviceListEvent", remove_evt.dump());
  EXPECT_EQ(orch_->HandleInvoke("linux:get-discovered-devices", json::array()).value.size(), 1U);

  // 5) P0-6: linux:connect-device & linux:connect-manual-ip emit DynamicCommandEvent with
  //    "command" key matching daemons/server TryExtractDynamicCommand + valid JsonToProto.
  EXPECT_TRUE(orch_->HandleInvoke("linux:connect-device", json::array({"hmd-lan-1"})).ok);
  {
    ASSERT_EQ(core_->sent_events_.back().first, "DynamicCommandEvent");
    const std::string& raw = core_->sent_events_.back().second;
    EXPECT_TRUE(client::PICOConnectExternal::JsonToProto("DynamicCommandEvent", raw).has_value());
    const json inner = json::parse(json::parse(raw)["command"].get<std::string>());
    EXPECT_EQ(inner["command"], "connect_device");
    EXPECT_EQ(inner["device_id"], "hmd-lan-1");
    EXPECT_EQ(inner["address"], "192.168.1.88");
  }
  EXPECT_TRUE(
      orch_->HandleInvoke("linux:connect-manual-ip", json::array({" 192.168.1.99:29722 "})).ok);
  {
    ASSERT_EQ(core_->sent_events_.back().first, "DynamicCommandEvent");
    const std::string& raw = core_->sent_events_.back().second;
    EXPECT_TRUE(client::PICOConnectExternal::JsonToProto("DynamicCommandEvent", raw).has_value());
    const json inner = json::parse(json::parse(raw)["command"].get<std::string>());
    EXPECT_EQ(inner["command"], "connect_manual_ip");
    EXPECT_EQ(inner["ip"], "192.168.1.99");
    EXPECT_EQ(inner["port"], 29722);
  }

  // 6) P0-6: UpdateDeviceStateEvent syncs live connect/disconnect and streaming stats
  //    forwards real proto3 string-int64 JSON stats verbatim to the UI.
  const json connected_state = {
      {"hmd_device_info",
       {{"device_id", "hmd-lan-1"},
        {"device_name", "PICO 4 Ultra"},
        {"device_os_type", "SPARROW"}}},
      {"connection_type", "kConnectionTcp"},
      {"state_type", "kPICOConnectStateConnected"},
  };
  orch_->OnReceiveJsonEvent("UpdateDeviceStateEvent", connected_state.dump());
  EXPECT_TRUE(orch_->IsHmdConnected());
  EXPECT_TRUE(sink_.tray_connected_);
  EXPECT_EQ(sink_.LastEventArgs("hmd-connect")[1], "PICO 4 Ultra");

  const json stats_evt = {
      {"bitrate_kbps", "50000"},
      {"frame_rate", "90"},
      {"encode_time_cost", "3"},
      {"transport_delay", "6"},
      {"total_delay", "14"},
      {"content_type", "kStreamingContentDesktop"},
      {"gpu_device_type", "NVIDIA GeForce RTX 3060"},
      {"video_stream_stats",
       json::array({{{"width", "3840"}, {"height", "2160"}, {"frame_rate", "90"}}})},
  };
  orch_->OnReceiveJsonEvent("UpdateDesktopStreamingStatisticsEvent", stats_evt.dump());
  ASSERT_TRUE(sink_.HasEvent("update-desktop-streaming-statistics"));
  EXPECT_EQ(sink_.LastEventArgs("update-desktop-streaming-statistics")[0]["bitrate_kbps"], "50000");

  const json idle_state = {
      {"hmd_device_info", {{"device_id", "hmd-lan-1"}}},
      {"connection_type", "kConnectionTcp"},
      {"state_type", "kPICOConnectStateIdle"},
  };
  orch_->OnReceiveJsonEvent("UpdateDeviceStateEvent", idle_state.dump());
  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_FALSE(sink_.tray_connected_);
}

TEST_F(OrchestratorTest, ConcurrentAccessIsThreadSafe) {
  orch_->OnConnectToService(0, "pc-client-tsan");
  std::atomic<bool> stop{false};

  std::thread t_tick([&]() {
    for (int i = 0; i < 60; ++i) {
      orch_->Tick(2000 + static_cast<int64_t>(i) * 100);
    }
    stop.store(true, std::memory_order_release);
  });

  std::thread t_ipc([&]() {
    for (int i = 0; i < 60; ++i) {
      (void)orch_->HandleInvoke("get-language", json::array());
      (void)orch_->HandleInvoke("get-login-status", json::array());
      orch_->HandleSend("update-perf-panel-state", json::array({(i % 2) == 0}));
    }
  });

  std::thread t_events([&]() {
    for (int i = 0; i < 60; ++i) {
      orch_->OnReceiveJsonEvent("UpdateDesktopStreamingStatisticsEvent",
                                R"({"bitrate_kbps":50000,"frame_rate":90})");
      orch_->OnReceiveJsonEvent("ManualDetectInfoEvent", R"({"port":29722})");
    }
  });

  t_tick.join();
  t_ipc.join();
  t_events.join();
  EXPECT_TRUE(stop.load(std::memory_order_acquire));
}

TEST_F(OrchestratorTest, Rsi2ClipboardPrivacyGateAndWireSync) {
  // Default desktop.clipboard is false -> Start() must disable clipboard sync immediately.
  EXPECT_FALSE(core_->clipboard_sync_enabled_);
  ASSERT_FALSE(core_->clipboard_sync_history_.empty());
  EXPECT_FALSE(core_->clipboard_sync_history_.back());

  // Turning clipboard ON enables sync and pushes ChangeConfigEvent with clipboard=true.
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "desktop", json::array({"clipboard"}), true}));
  EXPECT_TRUE(core_->clipboard_sync_enabled_);
  ASSERT_EQ(core_->sent_events_.back().first, "ChangeConfigEvent");
  {
    const json outer = json::parse(core_->sent_events_.back().second);
    const json inner = json::parse(outer["contents"].get<std::string>());
    EXPECT_EQ(inner["desktop"]["clipboard"], true);
  }

  // Turning clipboard OFF immediately disables sync and pushes clipboard=false.
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "desktop", json::array({"clipboard"}), false}));
  EXPECT_FALSE(core_->clipboard_sync_enabled_);
  {
    const json outer = json::parse(core_->sent_events_.back().second);
    const json inner = json::parse(outer["contents"].get<std::string>());
    EXPECT_EQ(inner["desktop"]["clipboard"], false);
  }

  // Incoming HMD clipboard callback while disabled does not echo or trigger outgoing sync.
  const uint8_t payload[] = {'h', 'i'};
  orch_->OnUpdateClipboard("text/plain", "hmd", payload, sizeof(payload));
  EXPECT_TRUE(core_->clipboard_sends_.empty());

  // Incoming ChangeConfigEvent toggles clipboard sync cleanly.
  orch_->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"desktop", {{"clipboard", true}}}}.dump()}}.dump());
  EXPECT_TRUE(core_->clipboard_sync_enabled_);
  orch_->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"desktop", {{"clipboard", false}}}}.dump()}}.dump());
  EXPECT_FALSE(core_->clipboard_sync_enabled_);
}

TEST_F(OrchestratorTest, Rsi2ThemePerfPanelAndLanguagePersistence) {
  // Theme mutation persists to settings.json and notifies live WebKit background hook.
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "general", json::array({"theme"}), "dark"}));
  EXPECT_EQ(orch_->CurrentSettings()["general"]["theme"], "dark");
  EXPECT_TRUE(sink_.last_dark_bg_);

  orch_->HandleSend("set-theme-background", json::array({"light"}));
  EXPECT_FALSE(sink_.last_dark_bg_);
  orch_->HandleSend("set-theme-background", json::array({"dark"}));
  EXPECT_TRUE(sink_.last_dark_bg_);

  // Perf panel mutation persists and hydrates across orchestrator restart.
  orch_->HandleSend("update-perf-panel-state", json::array({true}));
  EXPECT_EQ(orch_->HandleInvoke("get-perf-panel-state", json::array()).value, true);
  EXPECT_EQ(orch_->CurrentSettings()["game"]["performancePanel"], true);

  // Language change notifies tray localization hook.
  orch_->HandleSend("change-language", json::array({"en-US"}));
  EXPECT_EQ(sink_.last_language_, "en-US");

  // Recreate a fresh orchestrator against the same config_dir -> hydrates theme, perf panel, lang.
  orch_->Shutdown();
  orch_.reset();
  auto core2 = std::make_unique<FakeConnectCoreAdapter>();
  auto sup2 = std::make_unique<FakeServiceSupervisor>();
  RecordingUiSink sink2;
  OrchestratorConfig cfg{};
  cfg.config_dir = tmp_.Path() / "config";
  cfg.log_dir = tmp_.Path() / "logs";
  cfg.app_version = "20.6.7";
  auto orch2 = std::make_unique<DesktopOrchestrator>(
      std::make_unique<SettingsStore>(cfg.config_dir), std::move(core2), std::move(sup2), &sink2,
      cfg);
  ASSERT_TRUE(orch2->Start(2000));
  EXPECT_EQ(orch2->CurrentSettings()["general"]["theme"], "dark");
  EXPECT_EQ(orch2->HandleInvoke("get-perf-panel-state", json::array()).value, true);
  EXPECT_TRUE(sink2.last_dark_bg_);
  EXPECT_EQ(sink2.last_language_, "en-US");

  // Incoming ChangeConfigEvent persists performancePanel=false and notifies renderer.
  orch2->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"game", {{"performancePanel", false}}}}.dump()}}.dump());
  EXPECT_EQ(orch2->HandleInvoke("get-perf-panel-state", json::array()).value, false);
  EXPECT_EQ(orch2->CurrentSettings()["game"]["performancePanel"], false);
  EXPECT_EQ(sink2.LastEventArgs("set-perf-panel-state")[0], false);
  orch2->Shutdown();
}

TEST_F(OrchestratorTest, Rsi2SteamVrLaunchSnapshotAndRestartRefresh) {
  // SteamVR is already running at Start() with default settings ("sd" / "avc").
  const auto snap0 = orch_->HandleInvoke("detect-steamvr-process", json::array()).value;
  ASSERT_EQ(snap0["processExists"], true);
  EXPECT_EQ(snap0["defaultStreamingConfig"]["resolution"], "sd");
  EXPECT_EQ(snap0["defaultStreamingConfig"]["codec"], "avc");

  // Mutate game settings while SteamVR keeps running -> snapshot must remain the launch config.
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "game", json::array({"resolution"}), "ultra"}));
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "game", json::array({"codec", "bitDepth"}),
                   json::array({"hevc", 10})}));
  const auto snap1 = orch_->HandleInvoke("detect-steamvr-process", json::array()).value;
  EXPECT_EQ(snap1["processExists"], true);
  EXPECT_EQ(snap1["defaultStreamingConfig"]["resolution"], "sd");
  EXPECT_EQ(snap1["defaultStreamingConfig"]["codec"], "avc");
  EXPECT_EQ(snap1["defaultStreamingConfig"]["bitDepth"], 8);

  // Restarting SteamVR refreshes the launch snapshot to current settings.
  orch_->HandleSend("restart-steamvr", json::array());
  const auto snap2 = orch_->HandleInvoke("detect-steamvr-process", json::array()).value;
  EXPECT_EQ(snap2["defaultStreamingConfig"]["resolution"], "ultra");
  EXPECT_EQ(snap2["defaultStreamingConfig"]["codec"], "hevc");
  EXPECT_EQ(snap2["defaultStreamingConfig"]["bitDepth"], 10);

  // Stopping SteamVR clears the snapshot; restarting captures the new live settings.
  sup_->steamvr_running_ = false;
  EXPECT_EQ(orch_->HandleInvoke("detect-steamvr-process", json::array()).value["processExists"],
            false);
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "game", json::array({"resolution"}), "hd"}));
  sup_->steamvr_running_ = true;
  const auto snap3 = orch_->HandleInvoke("detect-steamvr-process", json::array()).value;
  EXPECT_EQ(snap3["processExists"], true);
  EXPECT_EQ(snap3["defaultStreamingConfig"]["resolution"], "hd");
}

TEST_F(OrchestratorTest, Rsi2PrivacyModeSyncAndWaylandDeclineAndDrmProbe) {
  // Enable privacyMode before connecting -> ApproveHmdConnection re-applies SetPrivacyForDisplay.
  EXPECT_EQ(orch_->HandleInvoke("linux:set-privacy-screen", json::array({true})).value, true);
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], true);
  core_->privacy_calls_.clear();

  const json usb_req = {
      {"connection_type", 3},
      {"hmd_device_info", {{"device_id", "hmd-priv"}, {"device_name", "PICO 4 Ultra"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());
  ASSERT_FALSE(core_->privacy_calls_.empty());
  EXPECT_EQ(core_->privacy_calls_.back(), std::make_pair(uint64_t{10}, int32_t{1}));

  // Disconnecting restores physical displays and resets desktop.privacyMode + UI state.
  core_->privacy_calls_.clear();
  orch_->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest", "{}");
  ASSERT_FALSE(core_->privacy_calls_.empty());
  EXPECT_EQ(core_->privacy_calls_.back(), std::make_pair(uint64_t{10}, int32_t{0}));
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], false);
  EXPECT_EQ(sink_.LastEventArgs("set-settings-state")[0]["desktop"]["privacyMode"], false);

  // Wayland backend declining privacy (returns false) must not lie to the UI.
  core_->set_privacy_result_ = false;
  EXPECT_EQ(orch_->HandleInvoke("linux:set-privacy-screen", json::array({true})).value, false);
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], false);
  orch_->HandleSend(
      "update-settings",
      json::array({orch_->CurrentSettings(), "desktop", json::array({"privacyMode"}), true}));
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], false);

  // Absent DRM render node must not fabricate VA-API/HEVC10 support via hardcoded true.
  sup_->has_drm_render_node_ = false;
  core_->codec_report_ = {true, true, false, "generic"};
  core_->gpus_ = {"AMD Radeon RX 7900 XTX"};
  const auto diag = orch_->HandleInvoke("linux:get-diagnostics", json::array());
  ASSERT_TRUE(diag.ok);
  EXPECT_EQ(diag.value["encoders"]["av1"], false);
  EXPECT_EQ(diag.value["encoders"]["hevc10"], false);
}

TEST_F(OrchestratorTest, HardwareAutoOptimizeGetAndApplyEndToEnd) {
  // 1) RTX 3060 12 GB on Wi-Fi PC -> hd (2208px) / hevc_10bit / 50 Mbps / 90 Hz / autoBitrate=true.
  const auto get1 = orch_->HandleInvoke("linux:get-optimal-config", json::array());
  ASSERT_TRUE(get1.ok);
  const json& rec1 = get1.value;
  EXPECT_EQ(rec1["gpuTier"], "high");
  EXPECT_EQ(rec1["resolutionPreset"], "hd");
  EXPECT_EQ(rec1["perEyeWidth"], 2208);
  EXPECT_EQ(rec1["codecId"], "hevc_10bit");
  EXPECT_EQ(rec1["bitrateMbps"], 50);
  EXPECT_EQ(rec1["autoBitrate"], true);
  EXPECT_EQ(rec1["refreshRateHz"], 90);
  EXPECT_EQ(rec1["videoBuffer"], true);
  EXPECT_EQ(rec1["superResolution"], false);
  EXPECT_EQ(rec1["asw"], false);
  EXPECT_NEAR(rec1["sharpen"].get<double>(), 0.5, 1e-6);
  EXPECT_NEAR(rec1["desktopSharpen"].get<double>(), 0.25, 1e-6);
  EXPECT_NEAR(rec1["antiFlicker"].get<double>(), 0.2, 1e-6);
  EXPECT_EQ(rec1["audioLatencyMs"], 30);
  EXPECT_EQ(rec1["micDenoise"], true);
  EXPECT_EQ(rec1["desktopSpatialAudio"], true);
  EXPECT_EQ(rec1["transportProfile"], "wifi_wireless_pc");
  EXPECT_EQ(rec1["gpuName"], "NVIDIA GeForce RTX 3060");
  EXPECT_EQ(rec1["gpuVramMib"], 12288);
  EXPECT_EQ(rec1["cpuCores"], 16);
  EXPECT_EQ(rec1["ramMib"], 32768);
  EXPECT_NE(rec1["hardwareSummary"].get<std::string>().find("RTX 3060"), std::string::npos);
  ASSERT_TRUE(rec1["changes"].is_array());
  EXPECT_GE(rec1["changes"].size(), 5U);

  // 2) Apply optimal config -> persists settings.json, pushes ChangeConfigEvent & UI state.
  core_->sent_events_.clear();
  const auto apply1 = orch_->HandleInvoke("linux:apply-optimal-config", json::array());
  ASSERT_TRUE(apply1.ok);
  EXPECT_EQ(apply1.value["applied"], true);
  EXPECT_EQ(apply1.value["changedCount"], rec1["changes"].size());
  EXPECT_TRUE(apply1.value["recommendation"]["changes"].empty());

  const json cur = orch_->CurrentSettings();
  EXPECT_EQ(cur["game"]["resolution"], "hd");
  EXPECT_EQ(cur["game"]["codec"], "hevc");
  EXPECT_EQ(cur["game"]["bitDepth"], 10);
  EXPECT_EQ(cur["game"]["bitrate"]["hd"], 50);
  EXPECT_EQ(cur["game"]["refreshRate"], 90);
  EXPECT_EQ(cur["game"]["sharpenRate"], 50);
  EXPECT_EQ(cur["desktop"]["sharpenRate"], 25);
  EXPECT_NEAR(cur["desktop"]["mipmapBias"].get<double>(), -0.2, 1e-6);
  EXPECT_EQ(cur["audio"]["latency"], 30);

  // Persisted to settings.json on disk.
  const json reloaded = SettingsStore(tmp_.Path() / "config").LoadSettings();
  EXPECT_EQ(reloaded["game"]["resolution"], "hd");
  EXPECT_EQ(reloaded["game"]["codec"], "hevc");
  EXPECT_EQ(reloaded["game"]["bitDepth"], 10);
  EXPECT_EQ(reloaded["game"]["bitrate"]["hd"], 50);

  // Emitted ChangeConfigEvent to daemon and set-settings-state to UI.
  ASSERT_FALSE(core_->sent_events_.empty());
  EXPECT_EQ(core_->sent_events_.back().first, "ChangeConfigEvent");
  ASSERT_TRUE(sink_.HasEvent("set-settings-state"));
  EXPECT_EQ(sink_.LastEventArgs("set-settings-state")[0]["game"]["resolution"], "hd");

  // 3) Re-querying is idempotent (changes == []).
  const auto get2 = orch_->HandleInvoke("linux:get-optimal-config", json::array());
  ASSERT_TRUE(get2.ok);
  EXPECT_TRUE(get2.value["changes"].empty());
  const auto apply2 = orch_->HandleInvoke("linux:apply-optimal-config", json::array());
  ASSERT_TRUE(apply2.ok);
  EXPECT_EQ(apply2.value["changedCount"], 0);

  // 4) Flagship RTX 4090 24 GB + USB PICO 4 Ultra -> uhdplus (3480px) / av1 / 250 Mbps / usb.
  sup_->hw_profile_.gpu_name = "NVIDIA GeForce RTX 4090";
  sup_->hw_profile_.gpu_vram_mib = 24576U;
  sup_->hw_profile_.has_av1 = true;
  const json usb_req = {
      {"connection_type", 3},
      {"hmd_device_info", {{"device_id", "hmd-4u"}, {"device_name", "PICO 4 Ultra"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());

  const auto get_usb = orch_->HandleInvoke("linux:get-optimal-config", json::array());
  ASSERT_TRUE(get_usb.ok);
  EXPECT_EQ(get_usb.value["gpuTier"], "flagship");
  EXPECT_EQ(get_usb.value["resolutionPreset"], "uhdplus");
  EXPECT_EQ(get_usb.value["perEyeWidth"], 3480);
  EXPECT_EQ(get_usb.value["codecId"], "av1");
  EXPECT_EQ(get_usb.value["bitrateMbps"], 250);
  EXPECT_EQ(get_usb.value["autoBitrate"], false);
  EXPECT_EQ(get_usb.value["videoBuffer"], false);
  EXPECT_EQ(get_usb.value["superResolution"], true);
  EXPECT_EQ(get_usb.value["transportProfile"], "usb");

  const auto apply_usb = orch_->HandleInvoke("linux:apply-optimal-config", json::array());
  ASSERT_TRUE(apply_usb.ok);
  EXPECT_GT(apply_usb.value["changedCount"].get<size_t>(), 0U);
  EXPECT_TRUE(apply_usb.value["recommendation"]["changes"].empty());
  EXPECT_EQ(orch_->CurrentSettings()["game"]["resolution"], "uhdplus");
  EXPECT_EQ(orch_->CurrentSettings()["game"]["codec"], "av1");
  EXPECT_EQ(orch_->CurrentSettings()["game"]["bitrate"]["uhdplus"], 250);
  EXPECT_EQ(orch_->CurrentSettings()["game"]["frameBuffer"], false);
}

TEST_F(OrchestratorTest, WirelessConfirmTrustsDeviceAfterFirstApprovalAndRespectsClear) {
  auto make_wifi_req = [](const std::string& dev_id, const std::string& dev_name) {
    return json{
        {"connection_type", "kConnectionTcp"},
        {"local_address", "192.168.1.50"},
        {"peer_address", "192.168.1.9"},
        {"hmd_device_info",
         {{"device_id", dev_id},
          {"device_name", dev_name},
          {"device_os_type", "SPARROW"},
          {"device_version", "5.12"}}},
        {"app_info", {{"app_version_name", "20.6.7"}}},
    };
  };

  const json req_primary = make_wifi_req("PB3210MGLC070181B", "PICO 4 Ultra");

  // 1) First Wi-Fi connect pops the confirmation modal.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req_primary.dump());
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_EQ(sink_.LastEventArgs("wireless-connect-confirm")[0], true);

  // 2) Rejecting does NOT trust the device.
  orch_->HandleSend("wireless-connect-confirm-result", json::array({false}));
  EXPECT_FALSE(orch_->IsHmdConnected());
  EXPECT_TRUE(orch_->CurrentSettings()["general"]["trustedDevices"].empty());

  // 3) Approving persists device_id in settings.json ("general.trustedDevices") and emits settings.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req_primary.dump());
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  orch_->HandleSend("wireless-connect-confirm-result", json::array({true}));
  EXPECT_TRUE(orch_->IsHmdConnected());
  ASSERT_EQ(orch_->CurrentSettings()["general"]["trustedDevices"].size(), 1U);
  EXPECT_EQ(orch_->CurrentSettings()["general"]["trustedDevices"][0], "PB3210MGLC070181B");
  const json persisted = SettingsStore(tmp_.Path() / "config").LoadSettings();
  ASSERT_EQ(persisted["general"]["trustedDevices"].size(), 1U);
  EXPECT_EQ(persisted["general"]["trustedDevices"][0], "PB3210MGLC070181B");
  ASSERT_TRUE(sink_.HasEvent("set-settings-state"));
  EXPECT_EQ(sink_.LastEventArgs("set-settings-state")[0]["general"]["trustedDevices"][0],
            "PB3210MGLC070181B");

  // Disconnect -> discovered device still reports paired=true because it is trusted.
  orch_->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest", "{}");
  EXPECT_FALSE(orch_->IsHmdConnected());
  const auto disc_trusted =
      orch_->HandleInvoke("linux:get-discovered-devices", json::array()).value;
  ASSERT_EQ(disc_trusted.size(), 1U);
  EXPECT_EQ(disc_trusted[0]["id"], "PB3210MGLC070181B");
  EXPECT_EQ(disc_trusted[0]["paired"], true);

  // 4) Second Wi-Fi connect across a FRESH DesktopOrchestrator restart auto-approves with 0 modal!
  orch_->Shutdown();
  orch_.reset();
  auto core2 = std::make_unique<FakeConnectCoreAdapter>();
  auto sup2 = std::make_unique<FakeServiceSupervisor>();
  RecordingUiSink sink2;
  OrchestratorConfig cfg{};
  cfg.config_dir = tmp_.Path() / "config";
  cfg.log_dir = tmp_.Path() / "logs";
  cfg.app_version = "20.6.7";
  auto orch2 = std::make_unique<DesktopOrchestrator>(
      std::make_unique<SettingsStore>(cfg.config_dir), std::move(core2), std::move(sup2), &sink2,
      cfg);
  ASSERT_TRUE(orch2->Start(2000));

  orch2->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req_primary.dump());
  EXPECT_FALSE(orch2->IsWirelessConfirmPending());
  EXPECT_TRUE(orch2->IsHmdConnected());
  EXPECT_FALSE(sink2.HasEvent("wireless-connect-confirm"));

  // Disconnect before testing another unknown device and trust clear.
  orch2->OnReceiveJsonEvent("DisconnectFromPeerDeviceRequest", "{}");
  EXPECT_FALSE(orch2->IsHmdConnected());

  // 5) A DIFFERENT unknown device_id STILL pops the confirmation modal.
  const json req_other = make_wifi_req("PB9999OTHER000001", "Guest PICO 4");
  orch2->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req_other.dump());
  EXPECT_TRUE(orch2->IsWirelessConfirmPending());
  EXPECT_FALSE(orch2->IsHmdConnected());
  EXPECT_EQ(sink2.LastEventArgs("wireless-connect-confirm")[0], true);
  orch2->HandleSend("wireless-connect-confirm-result", json::array({false}));

  // 6) Clearing general.trustedDevices = [] restores confirmation on next connect for primary HMD.
  orch2->HandleSend(
      "update-settings",
      json::array({orch2->CurrentSettings(), "general", json::array({"trustedDevices"}),
                   json::array()}));
  EXPECT_TRUE(orch2->CurrentSettings()["general"]["trustedDevices"].empty());

  orch2->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", req_primary.dump());
  EXPECT_TRUE(orch2->IsWirelessConfirmPending());
  EXPECT_FALSE(orch2->IsHmdConnected());
  orch2->Shutdown();
}

TEST_F(OrchestratorTest, WirelessPairingRejectsHijackDuringConfirmAndActiveSession) {
  auto make_wifi_req = [](const std::string& req_id, const std::string& dev_id,
                          const std::string& dev_name) {
    return json{
        {"request_id", req_id},
        {"connection_type", "kConnectionTcp"},
        {"local_address", "192.168.1.50"},
        {"peer_address", "192.168.1.9"},
        {"hmd_device_info",
         {{"device_id", dev_id},
          {"device_name", dev_name},
          {"device_os_type", "SPARROW"},
          {"device_version", "5.12"}}},
        {"app_info", {{"app_version_name", "20.6.7"}}},
    };
  };

  // 1) Victim initiates wireless pairing -> confirmation modal opens.
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest",
                            make_wifi_req("req-1", "hmd-victim", "Victim PICO").dump());
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  EXPECT_FALSE(orch_->IsHmdConnected());
  const auto confirm_args = sink_.LastEventArgs("wireless-connect-confirm");
  ASSERT_EQ(confirm_args.size(), 2U);
  EXPECT_EQ(confirm_args[1], "Victim PICO");

  // 2) Attacker sends concurrent request while confirm modal is open -> must be rejected
  // immediately and MUST NOT overwrite pending_wireless_confirm_.
  const size_t events_before = core_->sent_events_.size();
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest",
                            make_wifi_req("req-2", "hmd-attacker", "Attacker PICO").dump());
  ASSERT_GT(core_->sent_events_.size(), events_before);
  EXPECT_EQ(core_->sent_events_.back().first, "ConnectToExternalDeviceResponse");
  const json reject_resp = json::parse(core_->sent_events_.back().second);
  EXPECT_EQ(reject_resp["hmd_device_info"]["device_id"], "hmd-attacker");
  EXPECT_EQ(reject_resp["state_type"], "kPICOConnectStateIdle");
  EXPECT_NE(reject_resp["result"]["result_code"], 0);
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());

  // 3) Mismatched confirmation token must be ignored without clearing pending confirm.
  orch_->HandleSend("wireless-connect-confirm-result", json::array({true, "req-2"}));
  EXPECT_TRUE(orch_->IsWirelessConfirmPending());
  EXPECT_FALSE(orch_->IsHmdConnected());

  // 4) User approves victim -> victim connects & is trusted (attacker is NOT trusted).
  orch_->HandleSend("wireless-connect-confirm-result", json::array({true, "req-1"}));
  EXPECT_FALSE(orch_->IsWirelessConfirmPending());
  EXPECT_TRUE(orch_->IsHmdConnected());
  ASSERT_EQ(orch_->CurrentSettings()["general"]["trustedDevices"].size(), 1U);
  EXPECT_EQ(orch_->CurrentSettings()["general"]["trustedDevices"][0], "hmd-victim");

  // 5) Another device attempting to connect while HMD is active must be rejected.
  const size_t before_hijack = core_->sent_events_.size();
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest",
                            make_wifi_req("req-3", "hmd-attacker-2", "Attacker 2").dump());
  ASSERT_GT(core_->sent_events_.size(), before_hijack);
  EXPECT_EQ(core_->sent_events_.back().first, "ConnectToExternalDeviceResponse");
  const json active_reject = json::parse(core_->sent_events_.back().second);
  EXPECT_EQ(active_reject["hmd_device_info"]["device_id"], "hmd-attacker-2");
  EXPECT_EQ(active_reject["state_type"], "kPICOConnectStateIdle");
  EXPECT_NE(active_reject["result"]["result_code"], 0);
  EXPECT_TRUE(orch_->IsHmdConnected());

  // 6) Stale wireless-connect-confirm-result when no confirm is pending is a safe no-op.
  const size_t before_stale = core_->sent_events_.size();
  orch_->HandleSend("wireless-connect-confirm-result", json::array({true}));
  EXPECT_EQ(core_->sent_events_.size(), before_stale);
}

TEST_F(OrchestratorTest, UpdateDevicePoseIsIdempotentAndSuppressesEchoLoop) {
  auto count_ipc = [&](std::string_view ch) {
    size_t n = 0;
    for (const auto& [channel, _] : sink_.ipc_events_) {
      if (channel == ch) ++n;
    }
    return n;
  };
  auto count_sent = [&](std::string_view type) {
    size_t n = 0;
    for (const auto& [evt, _] : core_->sent_events_) {
      if (evt == type) ++n;
    }
    return n;
  };

  const json pose_a = {
      {"x", 1.5}, {"y", -0.5}, {"z", 2.0}, {"pitch", 10.0}, {"yaw", 20.0}, {"roll", 30.0},
  };
  orch_->HandleSend("update-device-pose", json::array({pose_a}));
  const size_t ipc_after_first = count_ipc("update-controller-pose");
  const size_t cfg_after_first = count_sent("ChangeConfigEvent");
  EXPECT_EQ(ipc_after_first, 1U);
  EXPECT_GE(cfg_after_first, 1U);

  // Re-sending the same pose (or sub-epsilon noise) must NOT emit echo or ChangeConfigEvent.
  const json pose_same = {
      {"roll", 30.0}, {"yaw", 20.0}, {"pitch", 10.0},
      {"z", 2.0},     {"y", -0.5},   {"x", 1.50001},
  };
  orch_->HandleSend("update-device-pose", json::array({pose_same}));
  EXPECT_EQ(count_ipc("update-controller-pose"), ipc_after_first);
  EXPECT_EQ(count_sent("ChangeConfigEvent"), cfg_after_first);

  // Sending a genuinely different pose emits again.
  const json pose_b = {
      {"x", 2.5}, {"y", -0.5}, {"z", 2.0}, {"pitch", 10.0}, {"yaw", 20.0}, {"roll", 30.0},
  };
  orch_->HandleSend("update-device-pose", json::array({pose_b}));
  EXPECT_EQ(count_ipc("update-controller-pose"), ipc_after_first + 1U);
  EXPECT_EQ(count_sent("ChangeConfigEvent"), cfg_after_first + 1U);
}

TEST_F(OrchestratorTest, OverflowVersionsExtremeFpsAndDiscoveredDeviceCapAreSafe) {
  EXPECT_FALSE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "99999999999999999999.6.7"));
  EXPECT_FALSE(DesktopOrchestrator::IsAppVersionCompatible("20.6.7", "20.99999999999999999999.7"));

  // Extreme float FPS in linux:add-virtual-display must clamp to 120 without float-cast UB.
  const auto res =
      orch_->HandleInvoke("linux:add-virtual-display", json::array({1920, 1080, 1e30}));
  EXPECT_TRUE(res.ok);
  ASSERT_FALSE(core_->added_vds_.empty());
  EXPECT_EQ(core_->added_vds_.back().first, 120U);

  // Connect one active HMD, then flood 80 unique discovered devices -> capped at 64 and active
  // HMD is never evicted.
  const json usb_req = {
      {"connection_type", "kConnectionUsb"},
      {"hmd_device_info", {{"device_id", "active-hmd"}, {"device_name", "Active PICO"}}},
      {"app_info", {{"app_version_name", "20.6.7"}}},
  };
  orch_->OnReceiveJsonEvent("ConnectToExternalDeviceRequest", usb_req.dump());
  ASSERT_TRUE(orch_->IsHmdConnected());

  json flood = json::array();
  for (int i = 0; i < 80; ++i) {
    flood.push_back({
        {"operation_type", 1},
        {"connection_type", "kConnectionTcp"},
        {"state_type", 1},
        {"device_info",
         {{"device_id", "flood-dev-" + std::to_string(i)}, {"device_name", "Flood HMD"}}},
    });
  }
  orch_->OnReceiveJsonEvent("UpdateExternalDeviceListEvent", json{{"device_list", flood}}.dump());

  const auto devices = orch_->HandleInvoke("linux:get-discovered-devices", json::array()).value;
  ASSERT_TRUE(devices.is_array());
  EXPECT_LE(devices.size(), DesktopOrchestrator::kMaxDiscoveredDevices);
  bool found_active = false;
  for (const auto& d : devices) {
    if (d["id"] == "active-hmd") {
      found_active = true;
      break;
    }
  }
  EXPECT_TRUE(found_active);
}

TEST_F(OrchestratorTest, IncomingChangeConfigPrivacyModeAppliesAndRevertsHonestly) {
  core_->set_privacy_result_ = true;
  core_->privacy_calls_.clear();

  // Incoming HMD ChangeConfigEvent enables privacy -> applies to physical display.
  orch_->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"desktop", {{"privacyMode", true}}}}.dump()}}.dump());
  ASSERT_FALSE(core_->privacy_calls_.empty());
  EXPECT_EQ(core_->privacy_calls_.back().first, 10U);
  EXPECT_EQ(core_->privacy_calls_.back().second, 1);
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], true);

  // Incoming HMD ChangeConfigEvent disables privacy -> restores physical display.
  orch_->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"desktop", {{"privacyMode", false}}}}.dump()}}.dump());
  EXPECT_EQ(core_->privacy_calls_.back().second, 0);
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], false);

  // When hardware privacy declines (e.g. Wayland), incoming enable reverts honestly to false.
  core_->set_privacy_result_ = false;
  orch_->OnReceiveJsonEvent(
      "ChangeConfigEvent",
      json{{"contents", json{{"desktop", {{"privacyMode", true}}}}.dump()}}.dump());
  EXPECT_EQ(orch_->CurrentSettings()["desktop"]["privacyMode"], false);
  EXPECT_EQ(sink_.LastEventArgs("set-settings-state")[0]["desktop"]["privacyMode"], false);
}

TEST(OrchestratorWave2CTest, SteamVrDriverInstallUninstallCapabilitiesDpVrAndEncoderProbe) {
  ScopedTempDir tmp;
  const auto fake_home = tmp.Path() / "home";
  const auto steamvr_root =
      fake_home / ".local" / "share" / "Steam" / "steamapps" / "common" / "SteamVR";
  const auto vrpath_file = fake_home / ".config" / "openvr" / "openvrpaths.vrpath";
  const auto src_driver = tmp.Path() / "src_driver";
  const auto dst_driver = tmp.Path() / "installed" / "driver_openpico_linux";

  std::filesystem::create_directories(steamvr_root / "bin" / "linux64");
  {
    std::ofstream f(steamvr_root / "bin" / "vrstartup.sh");
    f << "#!/bin/sh\n";
  }
  std::filesystem::create_directories(src_driver / "bin" / "linux64");
  {
    std::ofstream f(src_driver / "driver.vrdrivermanifest");
    f << R"({"name":"openpico"})";
  }
  {
    std::ofstream f(src_driver / "bin" / "linux64" / "driver_openpico_linux.so");
    f << "mock-so";
  }

  auto core = std::make_unique<FakeConnectCoreAdapter>();
  auto sup = std::make_unique<FakeServiceSupervisor>();
  auto* sup_ptr = sup.get();

  media::video::GpuEncoderCapability nv_cap{};
  nv_cap.render_node = "/dev/dri/renderD128";
  nv_cap.gpu_name = "NVIDIA RTX 4080";
  nv_cap.driver_name = "nvidia";
  nv_cap.backend = media::video::EncoderBackendType::kNvenc;
  nv_cap.supports_h264 = true;
  nv_cap.supports_hevc_8bit = true;
  nv_cap.supports_hevc_10bit = true;
  nv_cap.supports_av1 = false;
  sup_ptr->system_encoders_ = {nv_cap};

  vr::DpVrConnectorInfo dp_conn{};
  dp_conn.connector_name = "DP-2";
  dp_conn.sysfs_name = "card1-DP-2";
  dp_conn.drm_card_path = "/dev/dri/card1";
  dp_conn.connected = true;
  dp_conn.is_pico_hmd = true;
  dp_conn.preferred_width = 5176U;
  dp_conn.preferred_height = 2804U;
  dp_conn.preferred_refresh_hz = 90.0F;
  vr::EdidInfo edid{};
  edid.manufacturer_id = "PIR";
  edid.product_code = 0x3241U;
  edid.monitor_name = "PICO Space Pro DP";
  dp_conn.edid = edid;
  sup_ptr->dpvr_connectors_ = {dp_conn};
  sup_ptr->wayland_vd_supported_ = true;
  sup_ptr->wayland_pch_supported_ = true;

  RecordingUiSink sink;
  OrchestratorConfig cfg{};
  cfg.config_dir = tmp.Path() / "cfg";
  cfg.log_dir = tmp.Path() / "logs";
  cfg.steamvr_options.home_dir = fake_home;
  cfg.steamvr_options.openvrpaths_override = vrpath_file;
  cfg.steamvr_options.allow_env_overrides = false;
  cfg.steamvr_driver_source_dir = src_driver;
  cfg.steamvr_driver_install_dir = dst_driver;
  cfg.probe_system_encoders = true;

  DesktopOrchestrator orch(std::make_unique<SettingsStore>(cfg.config_dir), std::move(core),
                           std::move(sup), &sink, cfg);
  ASSERT_TRUE(orch.Start(1000));

  // 1. Hardware capability broadcast uses ProbeSystemEncoders() (cached, non-blocking).
  orch.HandleSend("renderer-ready", json::array());
  EXPECT_EQ(sink.LastEventArgs("set-hevc-main10-option-state")[0], true);
  EXPECT_EQ(sink.LastEventArgs("set-av1-option-state")[0], false);
  EXPECT_EQ(sup_ptr->probe_system_encoders_calls_, 1);
  orch.HandleSend("get-settings-state", json::array());
  EXPECT_EQ(sup_ptr->probe_system_encoders_calls_, 1);  // Cached on subsequent calls.

  // 2. check-ft-status reports real built-in VRCFT capability and emits enable-ft-settings.
  const auto ft_res = orch.HandleInvoke("check-ft-status", json::array());
  EXPECT_TRUE(ft_res.ok);
  EXPECT_EQ(ft_res.value, true);
  EXPECT_EQ(sink.LastEventArgs("enable-ft-settings")[0], true);

  // 3. start-steamvr-detect & detect-steamvr-process detect native SteamVR in temp dir.
  orch.HandleSend("start-steamvr-detect", json::array());
  const json detect_evt = sink.LastEventArgs("steamvr-detect-finished");
  ASSERT_TRUE(detect_evt.is_array() && !detect_evt.empty());
  EXPECT_EQ(detect_evt[0]["installed"], true);
  EXPECT_EQ(detect_evt[0]["driverRegistered"], false);
  EXPECT_EQ(detect_evt[0]["path"], steamvr_root.string());
  EXPECT_TRUE(sink.HasEvent("set-restart-button-state"));

  const auto proc_res = orch.HandleInvoke("detect-steamvr-process", json::array());
  EXPECT_TRUE(proc_res.ok);
  EXPECT_EQ(proc_res.value["processExists"], true);
  EXPECT_EQ(proc_res.value["installed"], true);
  EXPECT_EQ(proc_res.value["driverRegistered"], false);

  // 4. installSteamvrDriver registers driver in temp openvrpaths.vrpath; uninstall removes it.
  const auto inst_res = orch.HandleInvoke("linux:install-steamvr-driver", json::array());
  ASSERT_TRUE(inst_res.ok);
  EXPECT_EQ(inst_res.value["ok"], true);
  EXPECT_EQ(inst_res.value["registered"], true);
  EXPECT_TRUE(std::filesystem::exists(vrpath_file));
  EXPECT_TRUE(std::filesystem::exists(dst_driver / "driver.vrdrivermanifest"));

  // Verify linux:get-capabilities reflects installed SteamVR driver, DP-VR, HDR10/AV1, and PCH.
  orch.HandleSend("update-settings",
                  json::array({orch.CurrentSettings(), "linux", json::array({"vrcftOscEnabled"}),
                               true}));
  orch.HandleSend("update-settings",
                  json::array({orch.CurrentSettings(), "linux", json::array({"pchEdge"}), "left"}));
  const auto caps_res = orch.HandleInvoke("linux:get-capabilities", json::array());
  ASSERT_TRUE(caps_res.ok);
  EXPECT_EQ(caps_res.value["steamvrInstalled"], true);
  EXPECT_EQ(caps_res.value["steamvrDriverRegistered"], true);
  EXPECT_EQ(caps_res.value["steamvrPath"], steamvr_root.string());
  EXPECT_EQ(caps_res.value["vrcftOscEnabled"], true);
  EXPECT_EQ(caps_res.value["vrcftOscPort"], 9000);
  EXPECT_EQ(caps_res.value["dpvrDetected"], true);
  EXPECT_EQ(caps_res.value["dpvrDisplayName"], "PICO Space Pro DP");
  EXPECT_EQ(caps_res.value["hdr10Supported"], true);
  EXPECT_EQ(caps_res.value["av1Supported"], false);
  EXPECT_EQ(caps_res.value["waylandVirtualDisplaySupported"], true);
  EXPECT_EQ(caps_res.value["waylandPchSupported"], true);
  EXPECT_EQ(caps_res.value["pchEdge"], "left");

  // 5. probeDpvr & apply-dpvr-cloud-setting emit update-dp-state and set-dpvr-settings-enabled.
  const auto dp_res = orch.HandleInvoke("linux:probe-dpvr", json::array());
  ASSERT_TRUE(dp_res.ok);
  EXPECT_EQ(dp_res.value["detected"], true);
  EXPECT_EQ(dp_res.value["displayName"], "PICO Space Pro DP");
  EXPECT_EQ(dp_res.value["connectorName"], "DP-2");
  EXPECT_EQ(dp_res.value["width"], 5176U);
  EXPECT_EQ(dp_res.value["height"], 2804U);
  EXPECT_EQ(sink.LastEventArgs("update-dp-state")[0], true);
  EXPECT_EQ(sink.LastEventArgs("set-dpvr-settings-enabled")[0], true);

  // 6. uninstallSteamvrDriver unregisters driver cleanly.
  const auto uninst_res = orch.HandleInvoke("linux:uninstall-steamvr-driver", json::array());
  ASSERT_TRUE(uninst_res.ok);
  EXPECT_EQ(uninst_res.value["ok"], true);
  EXPECT_EQ(uninst_res.value["registered"], false);
  const auto caps_after = orch.HandleInvoke("linux:get-capabilities", json::array());
  EXPECT_EQ(caps_after.value["steamvrDriverRegistered"], false);

  orch.Shutdown();
}

TEST_F(OrchestratorTest, HostileAndMalformedJsonPayloadsNeverThrowOrCrash) {
  const std::vector<json> hostile_payloads = {
      nullptr,
      true,
      42,
      -999999999999999LL,
      1.0e300,
      "not-an-array",
      json::object({{"nested", json::array({nullptr, 1.0e300})}}),
      json::array(),
      json::array({nullptr, nullptr, nullptr, nullptr}),
      json::array({1.0e300, -1.0e300, "bad", json::object()}),
      json::array({json::object({{"Waist", 1.0e300}, {"Chest", -1.0e300}}), "bad",
                   json::array({"a", 123, nullptr}), 1.0e300}),
  };

  for (const auto& entry : kInvokeChannels) {
    if (entry.ipc_channel == "export-pc-logs") {
      continue;
    }
    for (const auto& payload : hostile_payloads) {
      EXPECT_NO_THROW({
        const auto res = orch_->HandleInvoke(entry.ipc_channel, payload);
        (void)res;
      }) << "channel="
         << entry.ipc_channel;
    }
  }

  for (const auto& entry : kLinuxExtensionInvokeChannels) {
    if (entry.ipc_channel == "linux:install-steamvr-driver" ||
        entry.ipc_channel == "linux:uninstall-steamvr-driver") {
      continue;
    }
    for (const auto& payload : hostile_payloads) {
      EXPECT_NO_THROW({
        const auto res = orch_->HandleInvoke(entry.ipc_channel, payload);
        (void)res;
      }) << "linux_channel="
         << entry.ipc_channel;
    }
  }

  for (const auto& entry : kFunctionalSendChannels) {
    if (entry.ipc_channel == "close-app" || entry.ipc_channel == "open-external-link") {
      continue;
    }
    for (const auto& payload : hostile_payloads) {
      EXPECT_NO_THROW(orch_->HandleSend(entry.ipc_channel, payload))
          << "send_channel=" << entry.ipc_channel;
    }
  }

  // Strict endpoint validation for linux:connect-manual-ip (rejects trailing garbage / control).
  EXPECT_FALSE(orch_->HandleInvoke("linux:connect-manual-ip", json::array({""})).ok);
  EXPECT_FALSE(
      orch_->HandleInvoke("linux:connect-manual-ip", json::array({"192.168.1.1:80abc"})).ok);
  EXPECT_FALSE(
      orch_->HandleInvoke("linux:connect-manual-ip", json::array({"192.168.1.1:99999"})).ok);
  EXPECT_FALSE(
      orch_->HandleInvoke("linux:connect-manual-ip", json::array({"192.168.1.1\r\nfoo"})).ok);
  EXPECT_FALSE(orch_->HandleInvoke("linux:connect-manual-ip", json::array({"::1:54000"})).ok);
  EXPECT_TRUE(orch_->HandleInvoke("linux:connect-manual-ip", json::array({"[::1]:29722"})).ok);
  {
    const json inner =
        json::parse(json::parse(core_->sent_events_.back().second)["command"].get<std::string>());
    EXPECT_EQ(inner["ip"], "::1");
    EXPECT_EQ(inner["port"], 29722);
  }

  // Strict numeric parsing for linux:remove-virtual-display (trailing garbage must not remove).
  core_->removed_vds_.clear();
  EXPECT_TRUE(
      orch_->HandleInvoke("linux:remove-virtual-display", json::array({"99abc"})).ok);
  EXPECT_TRUE(
      orch_->HandleInvoke("linux:remove-virtual-display", json::array({"-5"})).ok);
  EXPECT_TRUE(core_->removed_vds_.empty());

  // Extreme int64 steamvr_state and bone settings float values never trigger UB or crash.
  EXPECT_NO_THROW(orch_->OnReceiveJsonEvent("UpdateSteamVRStateEvent",
                                            R"({"steamvr_state":9999999999999})"));
  EXPECT_TRUE(orch_->CurrentSettings().is_object());
}

TEST(DesktopOrchestratorConcurrencyTest, ConcurrentEncoderAndDpVrProbesAreThreadSafe) {
  ScopedTempDir tmp;
  const auto cfg_dir = tmp.Path() / "cfg";
  const auto log_dir = tmp.Path() / "logs";
  std::filesystem::create_directories(cfg_dir);
  std::filesystem::create_directories(log_dir);

  auto core = std::make_unique<FakeConnectCoreAdapter>();
  auto sup = std::make_unique<FakeServiceSupervisor>();
  media::video::GpuEncoderCapability nv{};
  nv.backend = media::video::EncoderBackendType::kNvenc;
  nv.supports_h264 = true;
  nv.supports_hevc_8bit = true;
  nv.supports_hevc_10bit = true;
  nv.supports_av1 = false;
  sup->system_encoders_ = {nv};

  vr::DpVrConnectorInfo conn{};
  conn.connector_name = "DP-1";
  conn.drm_card_path = "/dev/dri/card0";
  conn.connected = true;
  conn.is_pico_hmd = true;
  conn.preferred_width = 5176U;
  conn.preferred_height = 2804U;
  conn.preferred_refresh_hz = 90U;
  sup->dpvr_connectors_ = {conn};

  auto* sup_raw = sup.get();
  RecordingUiSink sink;
  OrchestratorConfig cfg{};
  cfg.config_dir = cfg_dir;
  cfg.log_dir = log_dir;
  cfg.probe_system_encoders = true;

  DesktopOrchestrator orch(std::make_unique<SettingsStore>(cfg.config_dir), std::move(core),
                           std::move(sup), &sink, cfg);
  ASSERT_TRUE(orch.Start(1000));

  std::atomic<bool> start{false};
  std::vector<std::thread> workers;
  workers.reserve(4U);

  workers.emplace_back([&]() {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 40; ++i) {
      const auto res = orch.HandleInvoke("linux:get-capabilities", json::array());
      EXPECT_TRUE(res.ok);
      EXPECT_EQ(res.value["hdr10Supported"], true);
    }
  });

  workers.emplace_back([&]() {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 40; ++i) {
      const auto res = orch.HandleInvoke("linux:probe-dpvr", json::array());
      EXPECT_TRUE(res.ok);
      EXPECT_EQ(res.value["detected"], true);
    }
  });

  workers.emplace_back([&]() {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 30; ++i) {
      const auto res = orch.HandleInvoke("linux:get-diagnostics", json::array());
      EXPECT_TRUE(res.ok);
      EXPECT_TRUE(res.value.is_object());
    }
  });

  workers.emplace_back([&]() {
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 40; ++i) {
      orch.Tick(static_cast<int64_t>(i + 1) * 500LL);
      const auto opt = orch.HandleInvoke("linux:get-optimal-config", json::array());
      EXPECT_TRUE(opt.ok);
    }
  });

  start.store(true, std::memory_order_release);
  for (auto& w : workers) {
    w.join();
  }
  EXPECT_GE(sup_raw->probe_system_encoders_calls_.load(), 1);
  EXPECT_GE(sup_raw->probe_dpvr_calls_.load(), 40);
  orch.Shutdown();
}

}  // namespace
}  // namespace openpico::shell
