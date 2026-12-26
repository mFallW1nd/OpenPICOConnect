#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/core_handler.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/input_backend.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/shell/client_sdk_service_bridge.h"
#include "openpico/shell/connect_core_adapter.h"
#include "openpico/shell/desktop_orchestrator.h"
#include "openpico/shell/ipc_channels.h"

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
    return true;
  }
  bool StartCapture(uint64_t object_id, double /*w*/, double /*h*/, int32_t /*fps*/) override {
    std::lock_guard<std::mutex> lock(mu_);
    started_captures_.push_back(object_id);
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
  std::vector<uint64_t> stopped_captures_;
  std::vector<std::pair<std::string, size_t>> clipboard_sends_;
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

  LogExportResult ExportLogsArchive(const std::filesystem::path& destination_path,
                                    const std::filesystem::path& /*config_dir*/,
                                    const std::filesystem::path& /*log_dir*/) override {
    const bool ok = LinuxServiceSupervisor::WriteTarGzArchive(
        destination_path, {{"manifest.json", R"({"ok":true})"}});
    return {ok ? "success" : "error", destination_path.string(), "", 1, 0};
  }

  ServiceStatusSnapshot service_status_{0, false, true, true};
  bool steamvr_running_ = true;
  int32_t restart_calls_ = 0;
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

}  // namespace
}  // namespace openpico::shell
