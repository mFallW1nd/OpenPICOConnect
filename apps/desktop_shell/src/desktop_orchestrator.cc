#include "openpico/shell/desktop_orchestrator.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>

#include "openpico/shell/ipc_channels.h"

namespace openpico::shell {

namespace {

using nlohmann::json;

std::string BoundedCString(const char* buf, size_t max_len) {
  if (buf == nullptr) {
    return {};
  }
  const size_t len = strnlen(buf, max_len);
  return std::string(buf, len);
}

std::string JsonStringField(const json& obj, std::string_view key,
                            std::string_view fallback = "") {
  if (!obj.is_object()) {
    return std::string(fallback);
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return std::string(fallback);
  }
  if (it->is_string()) {
    return it->get<std::string>();
  }
  if (it->is_number_integer()) {
    return std::to_string(it->get<int64_t>());
  }
  if (it->is_number_unsigned()) {
    return std::to_string(it->get<uint64_t>());
  }
  return std::string(fallback);
}

int32_t JsonIntField(const json& obj, std::string_view key, int32_t fallback = 0) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_number_integer()) {
    return it->get<int32_t>();
  }
  if (it->is_number_unsigned()) {
    return static_cast<int32_t>(it->get<uint64_t>());
  }
  if (it->is_number_float()) {
    return static_cast<int32_t>(std::llround(it->get<double>()));
  }
  if (it->is_string()) {
    try {
      return std::stoi(it->get<std::string>());
    } catch (...) {
      return fallback;
    }
  }
  return fallback;
}

uint64_t JsonUint64Field(const json& obj, std::string_view key, uint64_t fallback = 0) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_number_unsigned()) {
    return it->get<uint64_t>();
  }
  if (it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    return v >= 0 ? static_cast<uint64_t>(v) : fallback;
  }
  if (it->is_string()) {
    try {
      return std::stoull(it->get<std::string>());
    } catch (...) {
      return fallback;
    }
  }
  return fallback;
}

double JsonDoubleField(const json& obj, std::string_view key, double fallback = 0.0) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_number()) {
    return fallback;
  }
  return it->get<double>();
}

bool JsonBoolField(const json& obj, std::string_view key, bool fallback = false) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_boolean()) {
    return it->get<bool>();
  }
  if (it->is_number_integer()) {
    return it->get<int64_t>() != 0;
  }
  return fallback;
}

std::optional<std::pair<int32_t, int32_t>> ParseMajorMinor(std::string_view version) {
  while (!version.empty() && (version.front() == 'v' || version.front() == 'V' ||
                              version.front() == ' ')) {
    version.remove_prefix(1);
  }
  if (version.empty()) {
    return std::nullopt;
  }
  const size_t dot1 = version.find('.');
  if (dot1 == std::string_view::npos || dot1 == 0) {
    return std::nullopt;
  }
  const std::string_view major_sv = version.substr(0, dot1);
  const std::string_view rest = version.substr(dot1 + 1);
  const size_t dot2 = rest.find('.');
  const std::string_view minor_sv = (dot2 == std::string_view::npos) ? rest : rest.substr(0, dot2);
  if (minor_sv.empty()) {
    return std::nullopt;
  }
  auto parse_digits = [](std::string_view sv) -> std::optional<int32_t> {
    int32_t val = 0;
    for (const char ch : sv) {
      if (ch < '0' || ch > '9') {
        return std::nullopt;
      }
      val = val * 10 + (ch - '0');
    }
    return val;
  };
  const auto maj = parse_digits(major_sv);
  const auto min = parse_digits(minor_sv);
  if (!maj.has_value() || !min.has_value()) {
    return std::nullopt;
  }
  return std::make_pair(*maj, *min);
}

bool IsSafeExternalUrl(std::string_view url) {
  return url.starts_with("https://") || url.starts_with("http://");
}

bool IsNvGpuOnlyMachine(const std::vector<std::string>& gpus) {
  if (gpus.empty()) {
    return false;
  }
  bool saw_nvidia = false;
  for (const auto& name : gpus) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("nvidia") != std::string::npos || lower.find("geforce") != std::string::npos ||
        lower.find("rtx") != std::string::npos || lower.find("quadro") != std::string::npos) {
      saw_nvidia = true;
    } else if (!lower.empty()) {
      return false;
    }
  }
  return saw_nvidia;
}

json FormatVirtualDisplayInfo(const CaptureObject& obj) {
  double width = 1920.0;
  double height = 1080.0;
  if (obj.currentResolutionIndex < capture::kMaxResolutionsPerDisplay &&
      obj.supportedResolutions[obj.currentResolutionIndex].width > 0.0) {
    width = obj.supportedResolutions[obj.currentResolutionIndex].width;
    height = obj.supportedResolutions[obj.currentResolutionIndex].height;
  } else if (obj.supportedResolutions[0].width > 0.0) {
    width = obj.supportedResolutions[0].width;
    height = obj.supportedResolutions[0].height;
  }
  std::string name = BoundedCString(obj.name, sizeof(obj.name));
  if (name.empty()) {
    name = (obj.type == static_cast<int32_t>(capture::DisplayType::kVirtual))
               ? ("Virtual Display " + std::to_string(obj.id))
               : ("Display " + std::to_string(obj.id));
  }
  return {
      {"displayId", std::to_string(obj.id)},
      {"name", name},
      {"width", static_cast<int32_t>(std::llround(width))},
      {"height", static_cast<int32_t>(std::llround(height))},
      {"frameRate", static_cast<int32_t>(obj.refreshRate > 0 ? obj.refreshRate : 60)},
      {"positionX", static_cast<int32_t>(std::llround(obj.coordX))},
      {"positionY", static_cast<int32_t>(std::llround(obj.coordY))},
      {"isVirtual", obj.type == static_cast<int32_t>(capture::DisplayType::kVirtual)},
      {"active", !obj.dead},
  };
}

json BuildVirtualDisplaysJsonArray(const std::vector<CaptureObject>& displays) {
  json arr = json::array();
  for (const auto& obj : displays) {
    if (!obj.dead) {
      arr.push_back(FormatVirtualDisplayInfo(obj));
    }
  }
  return arr;
}

std::string UpperAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

bool ContainsDpDisplay(const std::vector<CaptureObject>& displays) {
  for (const auto& obj : displays) {
    if (obj.dead) {
      continue;
    }
    if (obj.type == static_cast<int32_t>(capture::DisplayType::kPicoPhysical)) {
      return true;
    }
    const std::string name = BoundedCString(obj.name, sizeof(obj.name));
    if (capture::IsPicoPhysicalDisplayName(name)) {
      return true;
    }
  }
  return false;
}

json MakeProtoResult(bool ok, std::string_view description = "") {
  const int32_t code = ok ? 0 : -1;
  const std::string desc =
      description.empty() ? (ok ? "Success" : "Failed") : std::string(description);
  return {{"result_code", code}, {"description", desc}};
}

int32_t ParseConnectionType(const json& obj, std::string_view key, int32_t fallback) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_string()) {
    const std::string s = it->get<std::string>();
    if (s == "kConnectionUdp") return 1;
    if (s == "kConnectionTcp") return 2;
    if (s == "kConnectionUsb") return 3;
    if (s == "kConnectionUndef") return 0;
    try {
      return std::stoi(s);
    } catch (...) {
      return fallback;
    }
  }
  return JsonIntField(obj, key, fallback);
}

std::string ConnectionTypeToProtoEnum(int32_t conn_type) {
  switch (conn_type) {
    case 1:
      return "kConnectionUdp";
    case 2:
      return "kConnectionTcp";
    case 3:
      return "kConnectionUsb";
    default:
      return "kConnectionUndef";
  }
}

std::string DisplayTypeToProtoEnum(int32_t display_type) {
  switch (display_type) {
    case 1:
      return "kDisplayTypePhysical";
    case 2:
      return "kDisplayTypePICOVirtual";
    case 3:
      return "kDisplayTypeWindow";
    case 4:
      return "kDisplayTypePICOPhysical";
    default:
      return "kDisplayTypeUndef";
  }
}

uint64_t ParseUint64Str(const std::string& s) {
  try {
    return std::stoull(s);
  } catch (...) {
    return 0;
  }
}

}  // namespace

DesktopOrchestrator::DesktopOrchestrator(
    std::unique_ptr<SettingsStore> settings_store,
    std::unique_ptr<IConnectCoreAdapter> core_adapter,
    std::unique_ptr<IServiceSupervisor> service_supervisor,
    IUiEventSink* ui_sink,
    OrchestratorConfig config)
    : settings_store_(std::move(settings_store)),
      core_adapter_(std::move(core_adapter)),
      service_supervisor_(std::move(service_supervisor)),
      ui_sink_(ui_sink),
      config_(std::move(config)) {
  if (!settings_store_) {
    const auto cfg_dir =
        config_.config_dir.empty() ? SettingsStore::DefaultConfigDir() : config_.config_dir;
    settings_store_ = std::make_unique<SettingsStore>(cfg_dir);
  }
  if (config_.config_dir.empty()) {
    config_.config_dir = settings_store_->ConfigDir();
  }
  if (config_.log_dir.empty()) {
    config_.log_dir = SettingsStore::DefaultLogDir();
  }
  settings_ = SettingsStore::DefaultSettings();
  bone_settings_ = SettingsStore::DefaultBoneSettings();
}

DesktopOrchestrator::~DesktopOrchestrator() {
  Shutdown();
}

bool DesktopOrchestrator::IsAppVersionCompatible(std::string_view pc_version,
                                                 std::string_view hmd_version) noexcept {
  const auto pc = ParseMajorMinor(pc_version);
  const auto hmd = ParseMajorMinor(hmd_version);
  if (!pc.has_value() || !hmd.has_value()) {
    return false;
  }
  return pc->first == hmd->first && pc->second == hmd->second;
}

json DesktopOrchestrator::FormatDisplayInfo(const CaptureObject& obj) {
  json resolutions = json::array();
  double cur_w = 1920.0;
  double cur_h = 1080.0;
  double cur_scale = 1.0;
  for (size_t i = 0; i < capture::kMaxResolutionsPerDisplay; ++i) {
    const auto& r = obj.supportedResolutions[i];
    if (r.width <= 0.0 || r.height <= 0.0) {
      break;
    }
    resolutions.push_back({
        {"width", r.width},
        {"height", r.height},
        {"scale", r.scale},
    });
    if (i == obj.currentResolutionIndex) {
      cur_w = r.width;
      cur_h = r.height;
      cur_scale = r.scale;
    }
  }
  if (obj.currentResolutionIndex >= resolutions.size() && !resolutions.empty()) {
    cur_w = resolutions[0]["width"].get<double>();
    cur_h = resolutions[0]["height"].get<double>();
    cur_scale = resolutions[0]["scale"].get<double>();
  }
  const int32_t fps = static_cast<int32_t>(obj.refreshRate > 0 ? obj.refreshRate : 60);

  return {
      {"display_id", std::to_string(obj.id)},
      {"display_type", DisplayTypeToProtoEnum(obj.type)},
      {"display_name", BoundedCString(obj.name, sizeof(obj.name))},
      {"refresh_rate_khz", fps * 1000},
      {"main_display", obj.primaryDisplay},
      {"connected", !obj.dead},
      {"capturable", !obj.dead},
      {"origin_x", obj.coordX},
      {"origin_y", obj.coordY},
      {"current_resolution", {{"width", cur_w}, {"height", cur_h}, {"scale", cur_scale}}},
      {"resolution_list", resolutions},
      {"rotation_clockwise_degree", static_cast<int32_t>(obj.rotateDeg)},
  };
}

bool DesktopOrchestrator::Start(int64_t now_ms) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
      return true;
    }
    shutting_down_ = false;
    last_tick_ms_ = now_ms;
    settings_ = settings_store_->LoadSettings();
    bone_settings_ = settings_store_->LoadBoneSettings();
    discovery_mode_ = settings_store_->LoadDiscoveryMode();
    guest_mode_ = settings_store_->LoadGuestMode();
    const std::string saved_version = settings_store_->LoadVersion();
    first_install_flag_ = (saved_version != config_.app_version);
    close_to_tray_prompt_eligible_ = first_install_flag_;
    detect_results_ = settings_store_->LoadDetectResults();
    controller_pose_ = settings_store_->LoadControllerPose();
    started_ = true;
  }

  std::string gpu_model;
  std::string cpu_model;
  if (core_adapter_) {
    const auto gpus = core_adapter_->GetGpus();
    if (!gpus.empty()) {
      gpu_model = gpus.front();
    }
  }
  if (service_supervisor_) {
    cpu_model = service_supervisor_->GetCpuModel();
    if (gpu_model.empty()) {
      const json diag = service_supervisor_->ProbeLinuxDiagnostics();
      gpu_model = JsonStringField(diag, "gpuName", "Linux GPU");
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cached_gpu_model_ = gpu_model;
    cached_cpu_model_ = cpu_model;
  }

  int32_t init_rc = 0;
  if (core_adapter_) {
    const std::string log_prefix = (config_.log_dir / "connect_core").string();
    init_rc = core_adapter_->Initialize(this, log_prefix);
  }
  if (init_rc != 0) {
    spdlog::warn("DesktopOrchestrator: core_adapter_->Initialize returned {}", init_rc);
  }

  ServiceStatusSnapshot svc{};
  if (service_supervisor_) {
    svc = service_supervisor_->ProbeServiceStatus();
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-service-state",
                           json::array({{
                               {"serviceStatus", svc.service_status},
                               {"serviceUpdateRequired", svc.service_update_required},
                           }}));
  }

  if (core_adapter_) {
    const int32_t conn_rc = core_adapter_->ConnectToService();
    if (conn_rc != 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      next_reconnect_ms_ = now_ms + kServiceReconnectIntervalMs;
    }
  }
  return init_rc == 0;
}

void DesktopOrchestrator::Shutdown() {
  bool was_started = false;
  bool was_hmd_connected = false;
  std::string version;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || shutting_down_) {
      return;
    }
    shutting_down_ = true;
    was_started = started_;
    was_hmd_connected = hmd_connected_;
    version = config_.app_version;
    pending_wireless_confirm_.reset();
    virtual_display_queue_.Reset();
    connecting_page_active_ = false;
  }
  if (!was_started) {
    return;
  }

  if (was_hmd_connected) {
    SendDisconnectFromPeer("pc_app_shutdown");
  }
  if (core_adapter_) {
    core_adapter_->StopCaptureAll();
    core_adapter_->StopGpuMonitor();
  }
  RestoreDisplaysAfterSession();
  if (core_adapter_) {
    core_adapter_->DisconnectFromService();
    core_adapter_->Finalize();
  }
  if (settings_store_) {
    (void)settings_store_->SaveVersion(version);
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    service_connected_ = false;
    hmd_connected_ = false;
    streaming_active_ = false;
    steamvr_streaming_ = false;
    active_capture_ids_.clear();
  }
}

void DesktopOrchestrator::Tick(int64_t now_ms) {
  std::optional<PendingConnectRequest> expired_confirm;
  std::optional<VirtualDisplayFlushBatch> vd_batch;
  bool should_reconnect = false;
  bool should_poll_network = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || shutting_down_) {
      return;
    }
    last_tick_ms_ = now_ms;

    if (pending_wireless_confirm_.has_value() &&
        now_ms >= pending_wireless_confirm_->deadline_ms) {
      expired_confirm = *pending_wireless_confirm_;
      pending_wireless_confirm_.reset();
    }

    vd_batch = virtual_display_queue_.Tick(now_ms);

    if (!service_connected_ && next_reconnect_ms_ > 0 && now_ms >= next_reconnect_ms_) {
      should_reconnect = true;
      next_reconnect_ms_ = now_ms + kServiceReconnectIntervalMs;
    }

    if (connecting_page_active_ && now_ms >= next_network_poll_ms_) {
      should_poll_network = true;
      next_network_poll_ms_ = now_ms + kNetworkPollIntervalMs;
    }
  }

  if (expired_confirm.has_value()) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("wireless-connect-confirm", json::array({false}));
    }
    ReplyConnectToExternalDevice(*expired_confirm, false);
  }

  if (vd_batch.has_value()) {
    FlushVirtualDisplayBatch(*vd_batch);
  }

  if (should_reconnect) {
    if (service_supervisor_) {
      const auto svc = service_supervisor_->ProbeServiceStatus();
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("set-service-state",
                               json::array({{
                                   {"serviceStatus", svc.service_status},
                                   {"serviceUpdateRequired", svc.service_update_required},
                               }}));
      }
    }
    if (core_adapter_) {
      (void)core_adapter_->ConnectToService();
    }
  }

  if (should_poll_network) {
    EmitNetworkInterfaceUpdate();
  }
}

void DesktopOrchestrator::HandleWindowCloseRequested() {
  bool connected = false;
  bool show_prompt = false;
  bool close_to_tray = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connected = hmd_connected_ || streaming_active_;
    show_prompt = close_to_tray_prompt_eligible_;
    close_to_tray = JsonBoolField(settings_["general"], "closeToTray", true);
  }

  if (connected) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("close-app-confirm", json::array());
    }
    return;
  }
  if (show_prompt) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("close-with-fiflag", json::array());
    }
    return;
  }
  if (close_to_tray) {
    if (ui_sink_) {
      ui_sink_->OnWindowCommand(ShellWindowCommand::kHideToTray);
    }
    return;
  }
  Shutdown();
  if (ui_sink_) {
    ui_sink_->OnWindowCommand(ShellWindowCommand::kRequestQuit);
  }
}

void DesktopOrchestrator::HandleTrayQuitRequested() {
  Shutdown();
  if (ui_sink_) {
    ui_sink_->OnWindowCommand(ShellWindowCommand::kRequestQuit);
  }
}

void DesktopOrchestrator::TriggerEmergencyKmReleaseHotkey() {
  if (core_adapter_) {
    (void)core_adapter_->SendJsonEvent("UnConnectJsonCommandEvent", "Control+Command+K");
  }
}

bool DesktopOrchestrator::IsStarted() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_;
}

bool DesktopOrchestrator::IsServiceConnected() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return service_connected_;
}

bool DesktopOrchestrator::IsHmdConnected() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return hmd_connected_;
}

bool DesktopOrchestrator::IsWirelessConfirmPending() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_wireless_confirm_.has_value();
}

json DesktopOrchestrator::CurrentSettings() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return settings_;
}

InvokeResult DesktopOrchestrator::HandleInvoke(std::string_view channel,
                                               const json& args_array) {
  if (channel.starts_with("linux:")) {
    return HandleLinuxExtensionInvoke(channel, args_array);
  }

  if (channel == "get-language") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, settings_["general"]["language"], ""};
  }
  if (channel == "get-app-version") {
    return {true, config_.app_version, ""};
  }
  if (channel == "get-feedback-group-link") {
    return {true, "https://github.com/OpenPICOConnect/OpenPICOConnect", ""};
  }
  if (channel == "get-first-install-flag") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, first_install_flag_, ""};
  }
  if (channel == "get-if-open-by-system") {
    return {true, config_.opened_by_system, ""};
  }
  if (channel == "check-site-status") {
    return {true, false, ""};
  }
  if (channel == "get-login-status") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true,
            {{"accountLoginInfo", {{"loginFlag", logged_in_}}}, {"guestMode", guest_mode_}},
            ""};
  }
  if (channel == "apply-dpvr-cloud-setting") {
    return {true, true, ""};
  }
  if (channel == "export-pc-logs") {
    std::string title = "Export Logs";
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      title = args_array[0].get<std::string>();
    }
    std::filesystem::path dest;
    if (ui_sink_) {
      dest = ui_sink_->ChooseLogExportPath(title, "OpenPICOConnect_logs.tar.gz");
    }
    if (dest.empty()) {
      return {true, {{"status", "cancelled"}}, ""};
    }
    LogExportResult res{"error", dest.string(), "Service supervisor unavailable", 0, 0};
    if (service_supervisor_) {
      res = service_supervisor_->ExportLogsArchive(dest, config_.config_dir, config_.log_dir);
    }
    json payload = {{"status", res.status}};
    if (!res.path.empty()) {
      payload["path"] = res.path;
    }
    if (!res.message.empty()) {
      payload["message"] = res.message;
    }
    return {true, payload, ""};
  }
  if (channel == "get-detect-results") {
    json existing;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      existing = detect_results_;
    }
    if (existing.is_object() && existing.contains("systemSpecs") &&
        existing.contains("steamvrInfo")) {
      return {true, existing, ""};
    }
    json hw = {{"detectStatus", "not-detected"}, {"detectItems", json::array()}};
    json svr = {{"installed", false}, {"path", ""}};
    if (service_supervisor_) {
      hw = service_supervisor_->ProbeHardwareDetect();
      svr = service_supervisor_->ProbeSteamVrDetect();
    }
    json combined = {{"systemSpecs", hw}, {"steamvrInfo", svr}};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      detect_results_ = combined;
    }
    return {true, combined, ""};
  }
  if (channel == "get-local-gpu-model") {
    std::string gpu;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      gpu = cached_gpu_model_;
    }
    if (gpu.empty() && core_adapter_) {
      const auto gpus = core_adapter_->GetGpus();
      if (!gpus.empty()) {
        gpu = gpus.front();
      }
    }
    return {true, gpu, ""};
  }
  if (channel == "get-local-cpu-model") {
    std::string cpu;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cpu = cached_cpu_model_;
    }
    if (cpu.empty() && service_supervisor_) {
      cpu = service_supervisor_->GetCpuModel();
    }
    return {true, cpu, ""};
  }
  if (channel == "get-current-wired-network-flag") {
    std::string probe_ip;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      probe_ip = !hmd_state_.local_addr.empty() ? hmd_state_.local_addr : hmd_state_.peer_addr;
    }
    if (!probe_ip.empty() && core_adapter_) {
      const int32_t net_type = core_adapter_->GetSystemNetType(probe_ip);
      if (net_type > 0) {
        // Exact WP-8 rule: SystemInfo.GetSystemNetType(ip) === 6 (Ethernet).
        return {true, net_type == 6, ""};
      }
    }
    if (service_supervisor_) {
      return {true, service_supervisor_->ProbeLocalNetwork().wired, ""};
    }
    return {true, false, ""};
  }
  if (channel == "get-perf-panel-state") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, perf_panel_enabled_, ""};
  }
  if (channel == "get-discovery-mode") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, discovery_mode_, ""};
  }
  if (channel == "update-xr-runtime") {
    std::string runtime = "steamxr";
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      runtime = args_array[0].get<std::string>();
    }
    if (runtime != "steamxr" && runtime != "openxr") {
      return {true, false, ""};
    }
    json game_wire;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_ = SettingsStore::ApplyMutation(settings_, "lab", {"runtime"}, runtime);
      (void)settings_store_->SaveSettings(settings_);
      game_wire = SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
    }
    PushChangeConfig({{"game", game_wire}});
    return {true, true, ""};
  }
  if (channel == "check-ft-status") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, ComputeFaceTrackingEnabledLocked(), ""};
  }
  if (channel == "check-streaming-status") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, streaming_active_ || hmd_connected_, ""};
  }
  if (channel == "detect-steamvr-process") {
    const bool running = service_supervisor_ ? service_supervisor_->CheckSteamVrRunning() : false;
    json snap;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const std::string res = JsonStringField(settings_["game"], "resolution", "ultra");
      const int32_t br = JsonIntField(settings_["game"]["bitrate"], res, 100);
      snap = {
          {"resolution", res},
          {"bitrate", br},
          {"codec", JsonStringField(settings_["game"], "codec", "hevc")},
          {"bitDepth", JsonIntField(settings_["game"], "bitDepth", 8)},
      };
    }
    return {true, {{"processExists", running}, {"defaultStreamingConfig", snap}}, ""};
  }
  if (channel == "desktop-artifact-update-check") {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-upgrade-info",
                             json::array({{
                                 {"needUpdate", false},
                                 {"manifest", {{"linux", {{"version", config_.app_version}}}}},
                             }}));
    }
    return {true, nullptr, ""};
  }

  return {false, nullptr, "Unknown invoke channel: " + std::string(channel)};
}

InvokeResult DesktopOrchestrator::HandleLinuxExtensionInvoke(std::string_view channel,
                                                             const json& args_array) {
  if (channel == "linux:get-discovered-devices") {
    json devices = json::array();
    std::lock_guard<std::mutex> lock(mutex_);
    if (hmd_connected_ && !hmd_state_.device_id.empty()) {
      const bool is_usb = (hmd_state_.connection_type == 3);
      devices.push_back({
          {"id", hmd_state_.device_id},
          {"name", hmd_state_.device_name.empty() ? "PICO Headset" : hmd_state_.device_name},
          {"model",
           hmd_state_.device_platform.empty() ? "SPARROW" : hmd_state_.device_platform},
          {"transport", is_usb ? "usb" : "wifi"},
          {"address",
           is_usb ? "USB" : (hmd_state_.peer_addr.empty() ? "LAN" : hmd_state_.peer_addr)},
          {"appVersion",
           hmd_state_.app_version_name.empty() ? config_.app_version
                                               : hmd_state_.app_version_name},
          {"paired", true},
      });
    }
    return {true, devices, ""};
  }

  if (channel == "linux:connect-device") {
    std::string device_id;
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      device_id = args_array[0].get<std::string>();
    }
    if (!device_id.empty()) {
      const json cmd = {{"action", "connect_device"}, {"device_id", device_id}};
      SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", cmd.dump()}});
    }
    return {true, nullptr, ""};
  }

  if (channel == "linux:connect-manual-ip") {
    std::string ip;
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      ip = args_array[0].get<std::string>();
    }
    if (!ip.empty()) {
      int32_t port = 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        port = manual_detect_port_;
      }
      const json cmd = {{"action", "connect_manual_ip"}, {"ip", ip}, {"port", port}};
      SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", cmd.dump()}});
    }
    return {true, nullptr, ""};
  }

  if (channel == "linux:restart-daemon") {
    ServiceStatusSnapshot svc{};
    if (service_supervisor_) {
      svc = service_supervisor_->RestartOrStartDaemon();
    }
    const json payload = {
        {"serviceStatus", svc.service_status},
        {"serviceUpdateRequired", svc.service_update_required},
    };
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-service-state", json::array({payload}));
    }
    if (core_adapter_ && !IsServiceConnected()) {
      (void)core_adapter_->ConnectToService();
    }
    return {true, payload, ""};
  }

  if (channel == "linux:get-virtual-displays") {
    std::vector<CaptureObject> displays;
    if (core_adapter_) {
      core_adapter_->RefreshCaptureObjectList();
      displays = core_adapter_->GetCaptureObjectList();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    return {true, BuildVirtualDisplaysJsonArray(displays), ""};
  }

  if (channel == "linux:add-virtual-display") {
    uint32_t fps = 60;
    if (args_array.is_array() && args_array.size() >= 3 && args_array[2].is_number()) {
      const int32_t parsed = static_cast<int32_t>(std::llround(args_array[2].get<double>()));
      fps = static_cast<uint32_t>(std::clamp(parsed, 30, 120));
    }
    std::vector<CaptureObject> displays;
    if (core_adapter_) {
      displays = core_adapter_->GetCaptureObjectList();
      size_t virtual_count = 0;
      for (const auto& d : displays) {
        if (!d.dead && d.type == static_cast<int32_t>(capture::DisplayType::kVirtual)) {
          ++virtual_count;
        }
      }
      if (virtual_count < capture::kMaxVirtualDisplays) {
        uint64_t internal_id = 0;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          internal_id = next_virtual_internal_id_++;
        }
        core_adapter_->AddVirtualDisplay(fps, internal_id);
        core_adapter_->RefreshCaptureObjectList();
        displays = core_adapter_->GetCaptureObjectList();
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    EmitVirtualDisplaysUpdate();
    return {true, BuildVirtualDisplaysJsonArray(displays), ""};
  }

  if (channel == "linux:remove-virtual-display") {
    uint64_t display_id = 0;
    if (args_array.is_array() && !args_array.empty()) {
      if (args_array[0].is_string()) {
        try {
          display_id = std::stoull(args_array[0].get<std::string>());
        } catch (...) {
          display_id = 0;
        }
      } else if (args_array[0].is_number_unsigned()) {
        display_id = args_array[0].get<uint64_t>();
      }
    }
    std::vector<CaptureObject> displays;
    if (core_adapter_) {
      if (display_id != 0) {
        core_adapter_->RemoveVirtualDisplay(display_id);
      }
      core_adapter_->RefreshCaptureObjectList();
      displays = core_adapter_->GetCaptureObjectList();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    EmitVirtualDisplaysUpdate();
    return {true, BuildVirtualDisplaysJsonArray(displays), ""};
  }

  if (channel == "linux:arrange-displays-horizontally") {
    std::vector<CaptureObject> displays;
    if (core_adapter_) {
      displays = core_adapter_->GetCaptureObjectList();
      std::vector<DisplayOrigin> origins;
      origins.reserve(displays.size());
      for (const auto& d : displays) {
        if (d.dead) {
          continue;
        }
        double w = 1920.0;
        double h = 1080.0;
        if (d.currentResolutionIndex < capture::kMaxResolutionsPerDisplay &&
            d.supportedResolutions[d.currentResolutionIndex].width > 0.0) {
          w = d.supportedResolutions[d.currentResolutionIndex].width;
          h = d.supportedResolutions[d.currentResolutionIndex].height;
        }
        origins.push_back(DisplayOrigin{d.id, d.coordX, d.coordY, w, h});
      }
      if (!origins.empty() && core_adapter_->ArrangeDisplaysHorizontally(&origins)) {
        (void)core_adapter_->SetOriginForDisplay(origins);
      }
      core_adapter_->RefreshCaptureObjectList();
      displays = core_adapter_->GetCaptureObjectList();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    EmitVirtualDisplaysUpdate();
    return {true, BuildVirtualDisplaysJsonArray(displays), ""};
  }

  if (channel == "linux:set-privacy-screen") {
    const bool enabled =
        args_array.is_array() && !args_array.empty() && args_array[0].is_boolean() &&
        args_array[0].get<bool>();
    json settings_copy;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      privacy_mode_active_ = enabled;
      settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, enabled);
      (void)settings_store_->SaveSettings(settings_);
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
    }
    if (core_adapter_) {
      const auto displays = core_adapter_->GetCaptureObjectList();
      for (const auto& d : displays) {
        if (!d.dead && d.type == static_cast<int32_t>(capture::DisplayType::kPhysical)) {
          (void)core_adapter_->SetPrivacyForDisplay(d.id, enabled ? 1 : 0);
        }
      }
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({settings_copy, logged_in, guest_mode}));
    }
    return {true, enabled, ""};
  }

  if (channel == "linux:get-diagnostics") {
    json diag = service_supervisor_ ? service_supervisor_->ProbeLinuxDiagnostics() : json::object();
    if (core_adapter_) {
      const auto report = core_adapter_->ProbeHardwareCodecs();
      if (!diag.contains("encoders") || !diag["encoders"].is_object()) {
        diag["encoders"] = json::object();
      }
      diag["encoders"]["software"] = true;
      diag["encoders"]["av1"] = report.av1;
      diag["encoders"]["hevc10"] = report.hevc;
    }
    return {true, diag, ""};
  }

  return {false, nullptr, "Unknown linux invoke channel: " + std::string(channel)};
}

void DesktopOrchestrator::HandleSend(std::string_view channel, const json& args_array) {
  // 38 upstream telemetry channels: explicit zero-overhead no-ops.
  if (IsTelemetryChannel(channel)) {
    return;
  }

  if (channel == "open-external-link") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      const std::string url = args_array[0].get<std::string>();
      if (IsSafeExternalUrl(url) && ui_sink_) {
        ui_sink_->OpenExternalUrl(url);
      }
    }
    return;
  }

  if (channel == "renderer-ready") {
    bool logged_in = false;
    bool guest_mode = true;
    bool perf_panel = false;
    bool hmd_connected = false;
    int32_t hmd_conn_type = 0;
    std::string hmd_name;
    json bones;
    ControllerPose pose;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      perf_panel = perf_panel_enabled_;
      hmd_connected = hmd_connected_;
      hmd_conn_type = hmd_state_.connection_type;
      hmd_name = hmd_state_.device_name;
      bones = bone_settings_;
      pose = controller_pose_.left;
    }
    ServiceStatusSnapshot svc{};
    if (service_supervisor_) {
      svc = service_supervisor_->ProbeServiceStatus();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-close-type-modal-state", json::array({false}));
      ui_sink_->EmitIpcEvent("update-account-info", json::array({logged_in, nullptr, guest_mode}));
      ui_sink_->EmitIpcEvent("set-login-reminder-state", json::array({logged_in, guest_mode}));
      ui_sink_->EmitIpcEvent("set-service-state",
                             json::array({{
                                 {"serviceStatus", svc.service_status},
                                 {"serviceUpdateRequired", svc.service_update_required},
                             }}));
      ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({perf_panel}));
    }
    EmitSettingsAndCodecState();
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-controller-pose-state",
                             json::array({{
                                 {"x", pose.x},
                                 {"y", pose.y},
                                 {"z", pose.z},
                                 {"pitch", pose.pitch},
                                 {"yaw", pose.yaw},
                                 {"roll", pose.roll},
                             }}));
      ui_sink_->EmitIpcEvent("set-bone-settings-state", json::array({bones}));
      ui_sink_->EmitIpcEvent(
          "set-device-name-state",
          json::array({hmd_name.empty() ? "PICO 4 ULTRA" : hmd_name}));
      ui_sink_->EmitIpcEvent("set-swift-tab-state", json::array({true}));
      if (hmd_connected) {
        ui_sink_->EmitIpcEvent("hmd-connect", json::array({hmd_conn_type, hmd_name}));
      }
    }
    return;
  }

  if (channel == "close-app-check") {
    HandleWindowCloseRequested();
    return;
  }

  if (channel == "close-app-to-tray") {
    const bool to_tray = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    json settings_copy;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      close_to_tray_prompt_eligible_ = false;
      settings_ = SettingsStore::ApplyMutation(settings_, "general", {"closeToTray"}, to_tray);
      (void)settings_store_->SaveSettings(settings_);
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({settings_copy, logged_in, guest_mode}));
    }
    if (to_tray) {
      if (ui_sink_) {
        ui_sink_->OnWindowCommand(ShellWindowCommand::kHideToTray);
      }
    } else {
      Shutdown();
      if (ui_sink_) {
        ui_sink_->OnWindowCommand(ShellWindowCommand::kRequestQuit);
      }
    }
    return;
  }

  if (channel == "close-app") {
    Shutdown();
    if (ui_sink_) {
      ui_sink_->OnWindowCommand(ShellWindowCommand::kRequestQuit);
    }
    return;
  }

  if (channel == "app-minimize") {
    if (ui_sink_) {
      ui_sink_->OnWindowCommand(ShellWindowCommand::kMinimize);
    }
    return;
  }

  if (channel == "save-rate-info" || channel == "on-page-scroll" ||
      channel == "show-discovery-mode-modal") {
    return;
  }

  if (channel == "save-version") {
    if (settings_store_) {
      (void)settings_store_->SaveVersion(config_.app_version);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    first_install_flag_ = false;
    return;
  }

  if (channel == "set-current-page") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      std::lock_guard<std::mutex> lock(mutex_);
      current_page_ = args_array[0].get<std::string>();
    }
    return;
  }

  if (channel == "set-current-overlay-page") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      std::lock_guard<std::mutex> lock(mutex_);
      current_overlay_tab_ = args_array[0].get<std::string>();
    }
    return;
  }

  if (channel == "update-game-env-state") {
    const json svr = service_supervisor_ ? service_supervisor_->ProbeSteamVrDetect()
                                         : json{{"installed", false}, {"path", ""}};
    const bool installed = JsonBoolField(svr, "installed", false);
    SendJsonEventThroughQueue(
        "UpdateGameEnvStateEvent",
        {{"result", MakeProtoResult(installed, installed ? "Success" : "NotInstalled")}});
    return;
  }

  if (channel == "login") {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("show-login-frame", json::array({"manual"}));
    }
    return;
  }

  if (channel == "update-guest-mode") {
    const bool enabled = !args_array.is_array() || args_array.empty() ||
                         !args_array[0].is_boolean() || args_array[0].get<bool>();
    bool logged_in = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      guest_mode_ = enabled;
      if (guest_mode_) {
        logged_in_ = false;
      }
      logged_in = logged_in_;
      (void)settings_store_->SaveGuestMode(guest_mode_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-account-info", json::array({logged_in, nullptr, enabled}));
      ui_sink_->EmitIpcEvent("set-login-reminder-state", json::array({logged_in, enabled}));
    }
    PushConnectVerificationConfig();
    return;
  }

  if (channel == "check-account-info") {
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      logged_in = logged_in_;
      guest_mode = guest_mode_;
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-account-info",
                             json::array({logged_in, nullptr, guest_mode}));
      ui_sink_->EmitIpcEvent("set-login-reminder-state", json::array({logged_in, guest_mode}));
    }
    return;
  }

  if (channel == "account-logout") {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      logged_in_ = false;
      guest_mode_ = true;
      (void)settings_store_->SaveGuestMode(true);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-account-info", json::array({false, nullptr, true}));
      ui_sink_->EmitIpcEvent("account-logout-complete", json::array());
    }
    PushConnectVerificationConfig();
    return;
  }

  if (channel == "save-detect-results") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_object()) {
      std::lock_guard<std::mutex> lock(mutex_);
      detect_results_ = args_array[0];
      (void)settings_store_->SaveDetectResults(detect_results_);
    }
    return;
  }

  if (channel == "start-hardware-detect") {
    const json res = service_supervisor_
                         ? service_supervisor_->ProbeHardwareDetect()
                         : json{{"detectStatus", "error"}, {"detectItems", json::array()}};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!detect_results_.is_object()) {
        detect_results_ = json::object();
      }
      detect_results_["systemSpecs"] = res;
      (void)settings_store_->SaveDetectResults(detect_results_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("hardware-detect-finished", json::array({res}));
    }
    return;
  }

  if (channel == "start-steamvr-detect") {
    const json res = service_supervisor_ ? service_supervisor_->ProbeSteamVrDetect()
                                         : json{{"installed", false}, {"path", ""}};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!detect_results_.is_object()) {
        detect_results_ = json::object();
      }
      detect_results_["steamvrInfo"] = res;
      (void)settings_store_->SaveDetectResults(detect_results_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({res}));
    }
    return;
  }

  if (channel == "start-software-detect") {
    ServiceStatusSnapshot svc{};
    if (service_supervisor_) {
      svc = service_supervisor_->ProbeServiceStatus();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-service-state",
                             json::array({{
                                 {"serviceStatus", svc.service_status},
                                 {"serviceUpdateRequired", svc.service_update_required},
                             }}));
    }
    return;
  }

  if (channel == "start-permission-detect" || channel == "ask-for-accessibility-permission" ||
      channel == "ask-for-microphone-permission") {
    const json perm = service_supervisor_
                          ? service_supervisor_->ProbeLinuxPermissions()
                          : json{{"screenCapture", true},
                                 {"accessibility", true},
                                 {"serviceMicrophone", true}};
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-permission-state", json::array({perm}));
    }
    return;
  }

  if (channel == "ask-for-screen-permission") {
    if (core_adapter_) {
      core_adapter_->RequestScreenCapturePermission(false);
    }
    const json perm = service_supervisor_
                          ? service_supervisor_->ProbeLinuxPermissions()
                          : json{{"screenCapture", true},
                                 {"accessibility", true},
                                 {"serviceMicrophone", true}};
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-permission-state", json::array({perm}));
    }
    return;
  }

  if (channel == "reinstall-service") {
    ServiceStatusSnapshot svc{};
    if (service_supervisor_) {
      svc = service_supervisor_->RestartOrStartDaemon();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-service-state",
                             json::array({{
                                 {"serviceStatus", svc.service_status},
                                 {"serviceUpdateRequired", svc.service_update_required},
                             }}));
    }
    if (core_adapter_ && !IsServiceConnected()) {
      (void)core_adapter_->ConnectToService();
    }
    return;
  }

  if (channel == "select-steamvr-path") {
    std::string current;
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      current = args_array[0].get<std::string>();
    }
    std::filesystem::path chosen;
    if (ui_sink_) {
      chosen = ui_sink_->ChooseSteamVrDirectory(current);
    }
    if (!chosen.empty()) {
      const std::string chosen_str = chosen.string();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!detect_results_.is_object()) {
          detect_results_ = json::object();
        }
        detect_results_["steamvrInfo"] = {{"installed", true}, {"path", chosen_str}};
        (void)settings_store_->SaveDetectResults(detect_results_);
      }
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("steamvr-path-selected", json::array({chosen_str}));
      }
    }
    return;
  }

  if (channel == "start-connecting") {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      connecting_page_active_ = true;
      next_network_poll_ms_ = last_tick_ms_;
      last_network_signature_.clear();
    }
    EmitNetworkInterfaceUpdate();
    const json cmd = {{"action", "start_connecting"}, {"ready", true}};
    SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", cmd.dump()}});
    return;
  }

  if (channel == "stop-connecting") {
    bool was_connected = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      connecting_page_active_ = false;
      was_connected = hmd_connected_;
    }
    if (was_connected) {
      SendDisconnectFromPeer("user_disconnect");
      RunDisconnectCleanup();
    } else if (ui_sink_) {
      ui_sink_->EmitIpcEvent("hmd-disconnect", json::array());
    }
    return;
  }

  if (channel == "wireless-connect-confirm-result") {
    const bool allow = args_array.is_array() && !args_array.empty() &&
                       args_array[0].is_boolean() && args_array[0].get<bool>();
    std::optional<PendingConnectRequest> pending;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending = pending_wireless_confirm_;
      pending_wireless_confirm_.reset();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("wireless-connect-confirm", json::array({false}));
    }
    if (pending.has_value()) {
      if (allow) {
        ApproveHmdConnection(*pending);
      } else {
        ReplyConnectToExternalDevice(*pending, false);
      }
    }
    return;
  }

  if (channel == "save-discovery-mode") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      const std::string mode = args_array[0].get<std::string>();
      if (mode == "public" || mode == "private") {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          discovery_mode_ = mode;
          (void)settings_store_->SaveDiscoveryMode(mode);
        }
        PushChangeConfig({{"connect", {{"discoveryMode", mode}}}});
      }
    }
    return;
  }

  if (channel == "update-perf-panel-state") {
    const bool enabled = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    json game_wire;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      perf_panel_enabled_ = enabled;
      game_wire = SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({enabled}));
    }
    PushChangeConfig({{"game", game_wire}});
    return;
  }

  if (channel == "log-renderer-streaming-payload") {
    if (args_array.is_array() && !args_array.empty()) {
      spdlog::debug("renderer-streaming-payload: {}", args_array.dump());
    }
    return;
  }

  if (channel == "get-settings-state") {
    EmitSettingsAndCodecState();
    return;
  }

  if (channel == "update-settings") {
    if (!args_array.is_array() || args_array.size() < 4) {
      return;
    }
    const std::string section =
        args_array[1].is_string() ? args_array[1].get<std::string>() : "";
    std::vector<std::string> key_path;
    if (args_array[2].is_array()) {
      for (const auto& k : args_array[2]) {
        if (k.is_string()) {
          key_path.push_back(k.get<std::string>());
        }
      }
    }
    const json& value = args_array[3];

    json change_payload = json::object();
    bool privacy_changed = false;
    bool new_privacy = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (args_array[0].is_object() && !args_array[0].empty()) {
        settings_ = SettingsStore::ValidateAndNormalizeSettings(args_array[0]);
      }
      settings_ = SettingsStore::ApplyMutation(settings_, section, key_path, value);
      (void)settings_store_->SaveSettings(settings_);

      if (section == "game" || section == "lab") {
        change_payload["game"] =
            SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
      } else if (section == "desktop") {
        change_payload["desktop"] = SettingsStore::BuildDesktopConfigWire(settings_);
        if (key_path.size() == 1 && key_path[0] == "privacyMode") {
          privacy_changed = true;
          new_privacy = JsonBoolField(settings_["desktop"], "privacyMode", false);
          privacy_mode_active_ = new_privacy;
        }
      } else if (section == "audio") {
        change_payload["audio"] = SettingsStore::BuildAudioConfigWire(settings_);
      } else if (section == "general") {
        change_payload["connect"] = SettingsStore::BuildConnectConfigWire(settings_, guest_mode_);
      }
    }
    if (!change_payload.empty()) {
      PushChangeConfig(change_payload);
    }
    if (privacy_changed && core_adapter_) {
      const auto displays = core_adapter_->GetCaptureObjectList();
      for (const auto& d : displays) {
        if (!d.dead && d.type == static_cast<int32_t>(capture::DisplayType::kPhysical)) {
          (void)core_adapter_->SetPrivacyForDisplay(d.id, new_privacy ? 1 : 0);
        }
      }
    }
    return;
  }

  if (channel == "update-multi-settings") {
    if (!args_array.is_array() || args_array.empty() || !args_array[0].is_object()) {
      return;
    }
    json change_payload;
    json settings_copy;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_ = SettingsStore::ValidateAndNormalizeSettings(args_array[0]);
      (void)settings_store_->SaveSettings(settings_);
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      change_payload = {
          {"game", SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_)},
          {"desktop", SettingsStore::BuildDesktopConfigWire(settings_)},
          {"audio", SettingsStore::BuildAudioConfigWire(settings_)},
          {"connect", SettingsStore::BuildConnectConfigWire(settings_, guest_mode_)},
      };
    }
    PushChangeConfig(change_payload);
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({settings_copy, logged_in, guest_mode}));
    }
    return;
  }

  if (channel == "update-auto-connect-setting") {
    const bool enabled = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_ = SettingsStore::ApplyMutation(settings_, "general", {"autoConnect"}, enabled);
      (void)settings_store_->SaveSettings(settings_);
    }
    PushConnectVerificationConfig();
    return;
  }

  if (channel == "change-language") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      const std::string locale = args_array[0].get<std::string>();
      json settings_copy;
      bool logged_in = false;
      bool guest_mode = true;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = SettingsStore::ApplyMutation(settings_, "general", {"language"}, locale);
        (void)settings_store_->SaveSettings(settings_);
        settings_copy = settings_;
        logged_in = logged_in_;
        guest_mode = guest_mode_;
      }
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("change-language",
                               json::array({settings_copy["general"]["language"]}));
        ui_sink_->EmitIpcEvent("set-settings-state",
                               json::array({settings_copy, logged_in, guest_mode}));
      }
    }
    return;
  }

  if (channel == "update-login-item-settings") {
    const bool enabled = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = SettingsStore::ApplyMutation(settings_, "general", {"loginItem"}, enabled);
    (void)settings_store_->SaveSettings(settings_);
    return;
  }

  if (channel == "restart-steamvr") {
    json snap;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const std::string res = JsonStringField(settings_["game"], "resolution", "ultra");
      snap = {
          {"resolution", res},
          {"bitrate", JsonIntField(settings_["game"]["bitrate"], res, 100)},
          {"codec", JsonStringField(settings_["game"], "codec", "hevc")},
          {"bitDepth", JsonIntField(settings_["game"], "bitDepth", 8)},
      };
    }
    const json cmd = {{"action", "restart_steamvr"}};
    SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", cmd.dump()}});
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-restart-button-state", json::array({true, snap}));
    }
    return;
  }

  if (channel == "show-upgrade-modal") {
    const bool auto_dl = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("show-upgrade-modal", json::array({auto_dl}));
    }
    return;
  }

  if (channel == "download-latest-release" || channel == "redownload-latest-release") {
    // Offline open-source Linux build: updates are handled via distro packages / releases.
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("upgrade-download-error", json::array());
    }
    return;
  }

  if (channel == "install-latest-release") {
    return;
  }

  if (channel == "submit-feedback") {
    // Offline-first Linux build: save local feedback draft instead of proprietary upload.
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_object()) {
      (void)SettingsStore::WriteFileAtomic(config_.config_dir / "feedback_draft.json",
                                           args_array[0].dump(2) + "\n");
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("feedback-result", json::array({{{"label", "success"}}}));
    }
    return;
  }

  if (channel == "update-device-pose") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_object()) {
      const json& p = args_array[0];
      ControllerPose pose{};
      pose.x = JsonDoubleField(p, "x", 0.0);
      pose.y = JsonDoubleField(p, "y", 0.0);
      pose.z = JsonDoubleField(p, "z", 0.0);
      pose.pitch = JsonDoubleField(p, "pitch", 0.0);
      pose.yaw = JsonDoubleField(p, "yaw", 0.0);
      pose.roll = JsonDoubleField(p, "roll", 0.0);
      {
        std::lock_guard<std::mutex> lock(mutex_);
        controller_pose_.left = pose;
        controller_pose_.right = pose;
        (void)settings_store_->SaveControllerPose("default", controller_pose_);
      }
      PushChangeConfig({{"game", {{"controllerOffset", {{"left", p}, {"right", p}}}}}});
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("update-controller-pose", json::array({p}));
      }
    }
    return;
  }

  if (channel == "get-bone-settings-state") {
    json bones;
    std::string device_name;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      bones = bone_settings_;
      device_name = hmd_state_.device_name.empty() ? "PICO 4 ULTRA" : hmd_state_.device_name;
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-bone-settings-state", json::array({bones}));
      ui_sink_->EmitIpcEvent("set-device-name-state", json::array({device_name}));
    }
    return;
  }

  if (channel == "update-bone-settings") {
    if (!args_array.is_array() || args_array.size() < 2 || !args_array[0].is_array()) {
      return;
    }
    const int32_t flag =
        (args_array[1].is_boolean() && args_array[1].get<bool>()) ? 1 : 0;
    json bones_copy;
    json wire;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& item : args_array[0]) {
        if (!item.is_string()) {
          continue;
        }
        const std::string key = item.get<std::string>();
        if (bone_settings_.contains(key)) {
          bone_settings_[key] = flag;
        }
      }
      (void)settings_store_->SaveBoneSettings(bone_settings_);
      bones_copy = bone_settings_;
      wire = SettingsStore::BuildBodyTrackerWire(bone_settings_);
    }
    PushChangeConfig({{"game", {{"bodyTracker", wire}}}});
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-bone-settings-state", json::array({bones_copy}));
    }
    return;
  }

  spdlog::debug("DesktopOrchestrator: unhandled send channel '{}'", channel);
}

// -----------------------------------------------------------------------------
// IConnectCoreCallbacks
// -----------------------------------------------------------------------------

void DesktopOrchestrator::OnConnectToService(int32_t err, std::string_view client_id) {
  if (err != 0) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      service_connected_ = false;
      next_reconnect_ms_ = last_tick_ms_ + kServiceReconnectIntervalMs;
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-service-state",
                             json::array({{{"serviceStatus", 3},
                                           {"serviceUpdateRequired", false}}}));
    }
    return;
  }

  json settings_copy;
  json bones_copy;
  bool guest_mode = true;
  std::string gpu_model;
  std::string cpu_model;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    service_connected_ = true;
    pc_client_id_ = std::string(client_id);
    next_reconnect_ms_ = 0;
    settings_copy = settings_;
    bones_copy = bone_settings_;
    guest_mode = guest_mode_;
    gpu_model = cached_gpu_model_;
    cpu_model = cached_cpu_model_;
  }

  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-service-state",
                           json::array({{{"serviceStatus", 0},
                                         {"serviceUpdateRequired", false}}}));
  }

  const auto vds = settings_store_->LoadVirtualDisplays("0");
  const int32_t mem_gb = service_supervisor_ ? service_supervisor_->GetTotalMemoryGb() : 16;
  const json init_evt = SettingsStore::BuildInitializeInfoEvent(
      settings_copy, bones_copy, vds, guest_mode, "", "Linux", cpu_model, mem_gb, gpu_model);
  SendJsonEventThroughQueue("InitializePICOConnectInfoEvent", init_evt);

  if (core_adapter_) {
    core_adapter_->RefreshCaptureObjectList();
    const auto displays = core_adapter_->GetCaptureObjectList();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
      dp_cable_connected_ = ContainsDpDisplay(displays);
    }
  }
}

void DesktopOrchestrator::OnDisconnectFromService(int32_t /*err*/) {
  bool was_hmd = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    service_connected_ = false;
    was_hmd = hmd_connected_;
    next_reconnect_ms_ = last_tick_ms_ + kServiceReconnectIntervalMs;
  }
  if (was_hmd) {
    RunDisconnectCleanup();
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-service-state",
                           json::array({{{"serviceStatus", 3},
                                         {"serviceUpdateRequired", false}}}));
  }
}

void DesktopOrchestrator::OnReceiveJsonEvent(std::string_view event_type,
                                             std::string_view json_payload) {
  json req = json::object();
  if (!json_payload.empty()) {
    try {
      req = json::parse(json_payload);
    } catch (const std::exception& ex) {
      spdlog::warn("DesktopOrchestrator: malformed JSON for {}: {}", event_type, ex.what());
      return;
    }
  }

  if (event_type == "ConnectToExternalDeviceRequest") {
    HandleConnectRequest(req);
  } else if (event_type == "CancelWifiConnectConfirmRequest") {
    HandleCancelWifiConfirm();
  } else if (event_type == "UpdateDesktopStreamingStatisticsEvent") {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-desktop-streaming-statistics", json::array({req}));
    }
  } else if (event_type == "DesktopStreamingHmdEvent") {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-desktop-streaming-hmd-event", json::array({req}));
    }
  } else if (event_type == "DisconnectFromPeerDeviceRequest") {
    HandleDisconnectFromPeerRequest(req);
  } else if (event_type == "SetPrivacyModeRequest") {
    HandleSetPrivacyModeRequest(req);
  } else if (event_type == "CaptureObjectListChanged") {
    if (core_adapter_) {
      const auto displays = core_adapter_->GetCaptureObjectList();
      bool dp_connected = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_displays_ = displays;
        dp_connected = ContainsDpDisplay(displays);
        dp_cable_connected_ = dp_connected;
      }
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("update-dp-state", json::array({dp_connected}));
      }
      EmitVirtualDisplaysUpdate();
    }
  } else if (event_type == "StartDisplayDetectRequest") {
    HandleStartDisplayDetectRequest(req);
  } else if (event_type == "StopDisplayDetectRequest") {
    HandleStopDisplayDetectRequest(req);
  } else if (event_type == "LaunchDisplayRequest") {
    HandleLaunchDisplayRequest(req);
  } else if (event_type == "CloseDisplayRequest") {
    HandleCloseDisplayRequest(req);
  } else if (event_type == "StartDisplayStreamingRequest") {
    HandleStartDisplayStreamingRequest(req);
  } else if (event_type == "StopDisplayStreamingRequest") {
    HandleStopDisplayStreamingRequest(req);
  } else if (event_type == "AddVirtualDisplayRequest") {
    HandleAddVirtualDisplayRequest(req);
  } else if (event_type == "ChangeDisplayStreamingParamRequest") {
    HandleChangeDisplayStreamingParamRequest(req);
  } else if (event_type == "ChangeDisplayWindowLayoutEvent") {
    HandleChangeDisplayWindowLayoutEvent(req);
  } else if (event_type == "SetDisplayResolutionRequest") {
    HandleSetDisplayResolutionRequest(req);
  } else if (event_type == "DeviceBatteryVolumesEvent") {
    HandleDeviceBatteryVolumesEvent(req);
  } else if (event_type == "GetSteamVRStateRequest") {
    HandleGetSteamVrStateRequest(req);
  } else if (event_type == "OperateGameEnvCheckEvent") {
    const json svr = service_supervisor_ ? service_supervisor_->ProbeSteamVrDetect()
                                         : json{{"installed", false}, {"path", ""}};
    const bool installed = JsonBoolField(svr, "installed", false);
    SendJsonEventThroughQueue(
        "UpdateGameEnvStateEvent",
        {{"result", MakeProtoResult(installed, installed ? "Success" : "NotInstalled")}});
  } else if (event_type == "LaunchSteamVRRequest") {
    HandleLaunchSteamVrRequest(req);
  } else if (event_type == "UpdateSteamVRStateEvent") {
    HandleUpdateSteamVrStateEvent(req);
  } else if (event_type == "StopStreamingRequest") {
    HandleStopStreamingRequest(req);
  } else if (event_type == "ChangeConfigEvent") {
    HandleIncomingChangeConfigEvent(req);
  } else if (event_type == "StartSteamVRStreamingRequest") {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      steamvr_streaming_ = true;
      streaming_active_ = true;
    }
    SendJsonEventThroughQueue("StartSteamVRStreamingResponse",
                              {{"request_id", JsonStringField(req, "request_id", "")},
                               {"result", MakeProtoResult(true)}});
  } else if (event_type == "StopSteamVRStreamingRequest") {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      steamvr_streaming_ = false;
      streaming_active_ = !active_capture_ids_.empty();
    }
    SendJsonEventThroughQueue("StopSteamVRStreamingResponse",
                              {{"request_id", JsonStringField(req, "request_id", "")},
                               {"result", MakeProtoResult(true)}});
  } else if (event_type == "UpdateBodyTrackerStateEvent") {
    HandleUpdateBodyTrackerStateEvent(req);
  } else if (event_type == "DynamicCommandEvent") {
    HandleDynamicCommandEvent(req);
  } else if (event_type == "ManualDetectInfoEvent") {
    HandleManualDetectInfoEvent(req);
  } else if (event_type == "UsbFaultEvent" || event_type == "ServiceDiscoveryTrack") {
    spdlog::debug("DesktopOrchestrator: received {} payload={}", event_type, req.dump());
  }
}

void DesktopOrchestrator::OnVirtualDisplayAdded(uint64_t internal_id, uint64_t display_id) {
  std::optional<VirtualDisplayFlushBatch> batch;
  std::optional<CaptureObject> matched_obj;
  if (core_adapter_) {
    core_adapter_->RefreshCaptureObjectList();
    const auto displays = core_adapter_->GetCaptureObjectList();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    for (const auto& d : displays) {
      if (d.id == display_id) {
        matched_obj = d;
        break;
      }
    }
  }

  const bool ok = (display_id != 0 && display_id != capture::kInvalidDisplayId);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto& inflight = virtual_display_queue_.CurrentInFlight();
    if (!inflight.has_value()) {
      return;
    }
    if (inflight->internal_id != 0 && inflight->internal_id != internal_id) {
      return;
    }
    json resp = {
        {"request_id", inflight->request_id},
        {"result", MakeProtoResult(ok)},
    };
    if (matched_obj.has_value()) {
      resp["display_info"] = FormatDisplayInfo(*matched_obj);
      VirtualDisplayCacheEntry entry{};
      entry.display_id = std::to_string(display_id);
      if (matched_obj->supportedResolutions[0].width > 0.0) {
        entry.width =
            static_cast<int32_t>(std::llround(matched_obj->supportedResolutions[0].width));
        entry.height =
            static_cast<int32_t>(std::llround(matched_obj->supportedResolutions[0].height));
      }
      entry.frame_rate = static_cast<int32_t>(matched_obj->refreshRate > 0
                                                  ? matched_obj->refreshRate
                                                  : inflight->frame_rate);
      entry.position_x = static_cast<int32_t>(std::llround(matched_obj->coordX));
      entry.position_y = static_cast<int32_t>(std::llround(matched_obj->coordY));
      (void)settings_store_->UpsertVirtualDisplay("0", entry);
    }
    batch = virtual_display_queue_.OnAddCompleted(resp.dump(), ok, last_tick_ms_);
  }

  if (batch.has_value()) {
    FlushVirtualDisplayBatch(*batch);
  }
  EmitVirtualDisplaysUpdate();
}

void DesktopOrchestrator::OnVirtualDisplayRemoved(bool ok, uint64_t display_id) {
  std::string request_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = pending_close_display_requests_.find(display_id);
    if (it != pending_close_display_requests_.end()) {
      request_id = it->second;
      pending_close_display_requests_.erase(it);
    }
  }
  (void)settings_store_->RemoveVirtualDisplay("0", std::to_string(display_id));
  if (!request_id.empty()) {
    SendJsonEventThroughQueue("CloseDisplayResponse",
                              {{"request_id", request_id},
                               {"result", MakeProtoResult(ok)},
                               {"display_id", json::array({std::to_string(display_id)})}});
  }
  if (core_adapter_) {
    core_adapter_->RefreshCaptureObjectList();
    const auto displays = core_adapter_->GetCaptureObjectList();
    std::lock_guard<std::mutex> lock(mutex_);
    cached_displays_ = displays;
  }
  EmitVirtualDisplaysUpdate();
}

void DesktopOrchestrator::OnCaptureSourceSizeChange(double /*width*/, double /*height*/,
                                                    uint64_t /*object_id*/) {
  // WP-8 §5.3 #5: no outgoing JSON event emitted on capture source size changes.
}

void DesktopOrchestrator::OnCaptureErrorStopped(uint64_t object_id) {
  bool was_connected = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    active_capture_ids_.erase(
        std::remove(active_capture_ids_.begin(), active_capture_ids_.end(), object_id),
        active_capture_ids_.end());
    streaming_active_ = steamvr_streaming_ || !active_capture_ids_.empty();
    was_connected = hmd_connected_;
  }
  // WP-8 §5.3 #6: capture error stop disconnects the active peer session cleanly.
  if (was_connected) {
    SendDisconnectFromPeer("on capture error stop");
    RunDisconnectCleanup();
  }
}

void DesktopOrchestrator::OnUpdateGpuUtilization(const GPUUtilization& util) {
  std::lock_guard<std::mutex> lock(mutex_);
  latest_gpu_util_ = util;
}

void DesktopOrchestrator::OnUpdateClipboard(std::string_view mime, std::string_view /*tag*/,
                                            const uint8_t* /*data*/, size_t len) {
  // CoreHandler::OnClipboardUpdate fires on remote HMD -> PC updates after already writing
  // the host clipboard with echo suppression; never echo remote updates back to the HMD.
  spdlog::debug("DesktopOrchestrator: remote clipboard update mime='{}' bytes={}", mime, len);
}

void DesktopOrchestrator::OnPcUserActivityChanged(std::string_view /*s0*/, std::string_view /*s1*/,
                                                  uint64_t /*u2*/, int64_t /*i3*/) {}

// -----------------------------------------------------------------------------
// Private Queue & Event Dispatch Helpers
// -----------------------------------------------------------------------------

void DesktopOrchestrator::SendJsonEventThroughQueue(std::string_view event_type,
                                                    const json& payload) {
  const std::string dumped = payload.dump();
  std::optional<VirtualDisplayFlushBatch> flush_batch;
  bool intercepted = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (virtual_display_queue_.IsBuffering() &&
        VirtualDisplayQueue::IsBufferedDisplayEventType(event_type)) {
      intercepted = true;
      flush_batch = virtual_display_queue_.InterceptEvent(event_type, dumped);
    }
  }
  if (intercepted) {
    if (flush_batch.has_value()) {
      FlushVirtualDisplayBatch(*flush_batch);
    }
    return;
  }
  if (core_adapter_) {
    (void)core_adapter_->SendJsonEvent(event_type, dumped);
  }
}

void DesktopOrchestrator::FlushVirtualDisplayBatch(const VirtualDisplayFlushBatch& batch) {
  if (core_adapter_) {
    if (batch.response_event.has_value()) {
      (void)core_adapter_->SendJsonEvent(batch.response_event->type,
                                         batch.response_event->contents);
    }
    for (const auto& evt : batch.ordered_events) {
      (void)core_adapter_->SendJsonEvent(evt.type, evt.contents);
    }
    if (batch.next_dispatch.has_value()) {
      core_adapter_->AddVirtualDisplay(batch.next_dispatch->frame_rate,
                                       batch.next_dispatch->internal_id);
    }
  }
}

void DesktopOrchestrator::HandleConnectRequest(const json& req) {
  const json& hmd_info =
      (req.contains("hmd_device_info") && req["hmd_device_info"].is_object())
          ? req["hmd_device_info"]
          : req;
  const json& app_info =
      (req.contains("app_info") && req["app_info"].is_object()) ? req["app_info"] : req;

  PendingConnectRequest pending{};
  pending.request_id = JsonStringField(req, "request_id", "");
  pending.raw_request_json = req.dump();
  pending.connection_type = ParseConnectionType(
      req, "connection_type", ParseConnectionType(hmd_info, "connection_type", 2));
  pending.device_id =
      JsonStringField(hmd_info, "device_id", JsonStringField(req, "device_id", "pico-hmd"));
  pending.device_name =
      JsonStringField(hmd_info, "device_name", JsonStringField(req, "device_name", "PICO Headset"));
  pending.device_platform = JsonStringField(
      hmd_info, "device_os_type",
      JsonStringField(hmd_info, "device_platform", JsonStringField(req, "device_platform", "")));
  pending.device_version =
      JsonStringField(hmd_info, "device_version", JsonStringField(req, "device_version", ""));
  pending.app_version_name = JsonStringField(
      app_info, "app_version_name",
      JsonStringField(hmd_info, "app_version_name",
                      JsonStringField(req, "app_version_name",
                                      JsonStringField(req, "hmd_app_version", ""))));
  pending.local_addr =
      JsonStringField(req, "local_address", JsonStringField(req, "local_addr", ""));
  pending.peer_addr =
      JsonStringField(req, "peer_address", JsonStringField(req, "peer_addr", ""));

  if (!pending.app_version_name.empty() &&
      !IsAppVersionCompatible(config_.app_version, pending.app_version_name)) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("app-version-mismatch", json::array());
    }
    ReplyConnectToExternalDevice(pending, false);
    return;
  }

  bool needs_confirm = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool confirm_setting =
        JsonBoolField(settings_["general"], "confirmWirelessConnect", true);
    const bool is_wired = (pending.connection_type == 3 || pending.connection_type == 4);
    if (guest_mode_ && confirm_setting && !is_wired) {
      needs_confirm = true;
      pending.deadline_ms = last_tick_ms_ + kWirelessConfirmTimeoutMs;
      pending_wireless_confirm_ = pending;
    }
  }

  if (needs_confirm) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("wireless-connect-confirm",
                             json::array({true, pending.device_name}));
    }
    return;
  }

  ApproveHmdConnection(pending);
}

void DesktopOrchestrator::HandleCancelWifiConfirm() {
  bool had_pending = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    had_pending = pending_wireless_confirm_.has_value();
    pending_wireless_confirm_.reset();
  }
  if (had_pending && ui_sink_) {
    ui_sink_->EmitIpcEvent("wireless-connect-confirm", json::array({false}));
  }
}

void DesktopOrchestrator::HandleDisconnectFromPeerRequest(const json& req) {
  json hmd_info;
  int32_t conn_type = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    conn_type = ParseConnectionType(req, "connection_type", hmd_state_.connection_type);
    if (req.contains("hmd_device_info") && req["hmd_device_info"].is_object()) {
      hmd_info = req["hmd_device_info"];
    } else {
      hmd_info = {
          {"device_id", hmd_state_.device_id},
          {"device_name", hmd_state_.device_name},
          {"device_os_type", hmd_state_.device_platform},
          {"device_version", hmd_state_.device_version},
      };
    }
  }
  SendJsonEventThroughQueue("DisconnectFromPeerDeviceResponse",
                            {{"result", MakeProtoResult(true)},
                             {"hmd_device_info", hmd_info},
                             {"external_device_info", BuildExternalDeviceInfo()},
                             {"connection_type", ConnectionTypeToProtoEnum(conn_type)}});
  RunDisconnectCleanup();
}

void DesktopOrchestrator::HandleSetPrivacyModeRequest(const json& req) {
  int32_t privacy_mode = 0;
  if (req.contains("privacy_mode") && req["privacy_mode"].is_number()) {
    privacy_mode = JsonIntField(req, "privacy_mode", 0);
  } else if (JsonBoolField(req, "enable", JsonBoolField(req, "privacy_mode", false))) {
    privacy_mode = 1;
  }
  const bool enabled = (privacy_mode != 0);
  const std::string request_id = JsonStringField(req, "request_id", "");
  const uint64_t display_id = JsonUint64Field(req, "display_id", 0);
  bool ok = true;
  if (core_adapter_) {
    if (display_id != 0) {
      ok = core_adapter_->SetPrivacyForDisplay(display_id, privacy_mode);
    } else {
      const auto displays = core_adapter_->GetCaptureObjectList();
      for (const auto& d : displays) {
        if (!d.dead && d.type == static_cast<int32_t>(capture::DisplayType::kPhysical)) {
          ok = core_adapter_->SetPrivacyForDisplay(d.id, privacy_mode) && ok;
        }
      }
    }
  }
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    privacy_mode_active_ = enabled;
    settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, enabled);
    (void)settings_store_->SaveSettings(settings_);
    settings_copy = settings_;
    logged_in = logged_in_;
    guest_mode = guest_mode_;
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-settings-state",
                           json::array({settings_copy, logged_in, guest_mode}));
  }
  SendJsonEventThroughQueue("SetPrivacyModeResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(ok)},
                             {"privacy_mode", privacy_mode}});
}

void DesktopOrchestrator::HandleStartDisplayDetectRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  std::vector<CaptureObject> displays;
  if (core_adapter_) {
    core_adapter_->RefreshCaptureObjectList();
    displays = core_adapter_->GetCaptureObjectList();
  }
  json list = json::array();
  for (const auto& d : displays) {
    if (!d.dead) {
      list.push_back(FormatDisplayInfo(d));
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cached_displays_ = displays;
  }
  SendJsonEventThroughQueue("StartDisplayDetectResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(true)},
                             {"display_infos", list}});
}

void DesktopOrchestrator::HandleStopDisplayDetectRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  SendJsonEventThroughQueue("StopDisplayDetectResponse",
                            {{"request_id", request_id}, {"result", MakeProtoResult(true)}});
}

void DesktopOrchestrator::HandleLaunchDisplayRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  const uint64_t display_id = JsonUint64Field(req, "display_id", 0);
  json resp = {{"request_id", request_id}, {"result", MakeProtoResult(true)}};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& d : cached_displays_) {
      if (d.id == display_id) {
        resp["display_info"] = FormatDisplayInfo(d);
        break;
      }
    }
  }
  SendJsonEventThroughQueue("LaunchDisplayResponse", resp);
}

void DesktopOrchestrator::HandleCloseDisplayRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  std::vector<uint64_t> display_ids;
  if (req.contains("display_id") && req["display_id"].is_array()) {
    for (const auto& entry : req["display_id"]) {
      uint64_t did = 0;
      if (entry.is_string()) {
        did = ParseUint64Str(entry.get<std::string>());
      } else if (entry.is_number_unsigned()) {
        did = entry.get<uint64_t>();
      }
      if (did != 0) {
        display_ids.push_back(did);
      }
    }
  } else {
    const uint64_t single = JsonUint64Field(req, "display_id", 0);
    if (single != 0) {
      display_ids.push_back(single);
    }
  }
  if (display_ids.empty()) {
    SendJsonEventThroughQueue(
        "CloseDisplayResponse",
        {{"request_id", request_id},
         {"result", MakeProtoResult(false)},
         {"display_id", json::array()}});
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const uint64_t did : display_ids) {
      pending_close_display_requests_[did] = request_id;
    }
  }
  if (core_adapter_) {
    for (const uint64_t did : display_ids) {
      core_adapter_->StopCapture(did);
      core_adapter_->RemoveVirtualDisplay(did);
    }
  }
}

void DesktopOrchestrator::HandleStartDisplayStreamingRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  json params_in = json::array();
  if (req.contains("streaming_params") && req["streaming_params"].is_array()) {
    params_in = req["streaming_params"];
  } else if (req.contains("display_id")) {
    params_in.push_back({
        {"display_id", JsonStringField(req, "display_id", "0")},
        {"resolution",
         {{"width", JsonDoubleField(req, "width", 1920.0)},
          {"height", JsonDoubleField(req, "height", 1080.0)},
          {"scale", 1.0}}},
        {"frame_rate", JsonIntField(req, "frame_rate", JsonIntField(req, "fps", 60))},
    });
  }

  json params_out = json::array();
  bool any_ok = false;
  for (const auto& p : params_in) {
    if (!p.is_object()) {
      continue;
    }
    const uint64_t display_id = JsonUint64Field(p, "display_id", 0);
    const json& res_obj =
        (p.contains("resolution") && p["resolution"].is_object()) ? p["resolution"] : p;
    const double width = JsonDoubleField(res_obj, "width", 1920.0);
    const double height = JsonDoubleField(res_obj, "height", 1080.0);
    const double scale = JsonDoubleField(res_obj, "scale", 1.0);
    const int32_t fps = JsonIntField(p, "frame_rate", 60);
    const int32_t bitrate = JsonIntField(p, "bitrate_kbps", 0);
    const int32_t rot = JsonIntField(p, "rotation_clockwise_degree", 0);

    bool ok = false;
    if (core_adapter_ && display_id != 0) {
      ok = core_adapter_->StartCapture(display_id, width, height, fps);
      if (ok) {
        GPUInfo gpu_info{};
        core_adapter_->StartGpuMonitor(&gpu_info);
      }
    }
    if (ok) {
      any_ok = true;
      std::lock_guard<std::mutex> lock(mutex_);
      if (std::find(active_capture_ids_.begin(), active_capture_ids_.end(), display_id) ==
          active_capture_ids_.end()) {
        active_capture_ids_.push_back(display_id);
      }
      streaming_active_ = true;
    }
    params_out.push_back({
        {"display_id", std::to_string(display_id)},
        {"resolution", {{"width", width}, {"height", height}, {"scale", scale}}},
        {"frame_rate", fps},
        {"bitrate_kbps", bitrate},
        {"reason", MakeProtoResult(ok)},
        {"rotation_clockwise_degree", rot},
    });
  }

  SendJsonEventThroughQueue("StartDisplayStreamingResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(any_ok)},
                             {"streaming_params", params_out}});
}

void DesktopOrchestrator::HandleStopDisplayStreamingRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  const bool stop_all = JsonBoolField(req, "stop_all_flag", false);
  std::vector<uint64_t> ids;
  if (!stop_all && req.contains("display_ids") && req["display_ids"].is_array()) {
    for (const auto& entry : req["display_ids"]) {
      const uint64_t did = entry.is_string() ? ParseUint64Str(entry.get<std::string>())
                                             : (entry.is_number_unsigned()
                                                    ? entry.get<uint64_t>()
                                                    : uint64_t{0});
      if (did != 0) {
        ids.push_back(did);
      }
    }
  } else if (!stop_all) {
    const uint64_t single = JsonUint64Field(req, "display_id", 0);
    if (single != 0) {
      ids.push_back(single);
    }
  }

  const bool effective_all = stop_all || ids.empty();
  if (core_adapter_) {
    if (effective_all) {
      core_adapter_->StopCaptureAll();
    } else {
      for (const uint64_t did : ids) {
        core_adapter_->StopCapture(did);
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (effective_all) {
      active_capture_ids_.clear();
    } else {
      for (const uint64_t did : ids) {
        active_capture_ids_.erase(
            std::remove(active_capture_ids_.begin(), active_capture_ids_.end(), did),
            active_capture_ids_.end());
      }
    }
    streaming_active_ = steamvr_streaming_ || !active_capture_ids_.empty();
  }
  SendJsonEventThroughQueue("StopDisplayStreamingResponse",
                            {{"request_id", request_id}, {"result", MakeProtoResult(true)}});
}

void DesktopOrchestrator::HandleAddVirtualDisplayRequest(const json& req) {
  VirtualDisplayRequestItem item{};
  item.request_id = JsonStringField(req, "request_id", "");
  const int32_t fps = JsonIntField(req, "frame_rate", 60);
  item.frame_rate = static_cast<uint32_t>(std::clamp(fps, 30, 120));
  item.nv_gpu_only = core_adapter_ ? IsNvGpuOnlyMachine(core_adapter_->GetGpus()) : false;

  std::optional<VirtualDisplayRequestItem> dispatch_now;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    item.internal_id = next_virtual_internal_id_++;
    dispatch_now = virtual_display_queue_.Enqueue(std::move(item));
  }
  if (dispatch_now.has_value() && core_adapter_) {
    core_adapter_->AddVirtualDisplay(dispatch_now->frame_rate, dispatch_now->internal_id);
  }
}

void DesktopOrchestrator::HandleChangeDisplayStreamingParamRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  json params_in = json::array();
  if (req.contains("streaming_params") && req["streaming_params"].is_array()) {
    params_in = req["streaming_params"];
  } else if (req.contains("display_id")) {
    params_in.push_back({
        {"display_id", JsonStringField(req, "display_id", "0")},
        {"resolution",
         {{"width", JsonDoubleField(req, "width", 1920.0)},
          {"height", JsonDoubleField(req, "height", 1080.0)},
          {"scale", 1.0}}},
        {"frame_rate", JsonIntField(req, "frame_rate", 60)},
    });
  }

  json params_out = json::array();
  bool any_ok = false;
  for (const auto& p : params_in) {
    if (!p.is_object()) {
      continue;
    }
    const uint64_t display_id = JsonUint64Field(p, "display_id", 0);
    const json& res_obj =
        (p.contains("resolution") && p["resolution"].is_object()) ? p["resolution"] : p;
    const double width = JsonDoubleField(res_obj, "width", 1920.0);
    const double height = JsonDoubleField(res_obj, "height", 1080.0);
    const double scale = JsonDoubleField(res_obj, "scale", 1.0);
    const int32_t fps = JsonIntField(p, "frame_rate", 60);
    bool ok = false;
    if (core_adapter_ && display_id != 0) {
      ok = core_adapter_->StartCapture(display_id, width, height, fps);
    }
    any_ok = any_ok || ok;
    params_out.push_back({
        {"display_id", std::to_string(display_id)},
        {"resolution", {{"width", width}, {"height", height}, {"scale", scale}}},
        {"frame_rate", fps},
        {"reason", MakeProtoResult(ok)},
    });
  }
  SendJsonEventThroughQueue("ChangeDisplayStreamingParamResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(any_ok)},
                             {"streaming_params", params_out}});
}

void DesktopOrchestrator::HandleChangeDisplayWindowLayoutEvent(const json& req) {
  if (!core_adapter_) {
    return;
  }
  const json* arr = nullptr;
  if (req.contains("window_layouts") && req["window_layouts"].is_array()) {
    arr = &req["window_layouts"];
  } else if (req.contains("displays") && req["displays"].is_array()) {
    arr = &req["displays"];
  }
  if (arr == nullptr) {
    return;
  }
  std::vector<DisplayOrigin> origins;
  for (const auto& item : *arr) {
    if (!item.is_object()) {
      continue;
    }
    DisplayOrigin o{};
    o.id = JsonUint64Field(item, "display_id", 0);
    o.x = JsonDoubleField(item, "origin_x", 0.0);
    o.y = JsonDoubleField(item, "origin_y", 0.0);
    o.width = JsonDoubleField(item, "width", 1920.0);
    o.height = JsonDoubleField(item, "height", 1080.0);
    if (o.id != 0) {
      origins.push_back(o);
    }
  }
  if (!origins.empty()) {
    (void)core_adapter_->SetOriginForDisplay(origins);
  }
}

void DesktopOrchestrator::HandleSetDisplayResolutionRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  const uint64_t display_id = JsonUint64Field(req, "display_id", 0);
  uint64_t res_index = JsonUint64Field(req, "resolution_index", 0);
  json out_res = {{"width", 1920.0}, {"height", 1080.0}, {"scale", 1.0}};

  if (req.contains("resolution") && req["resolution"].is_object()) {
    const double req_w = JsonDoubleField(req["resolution"], "width", 0.0);
    const double req_h = JsonDoubleField(req["resolution"], "height", 0.0);
    const double req_scale = JsonDoubleField(req["resolution"], "scale", 1.0);
    out_res = {{"width", req_w}, {"height", req_h}, {"scale", req_scale}};
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& d : cached_displays_) {
      if (d.id != display_id) {
        continue;
      }
      for (size_t i = 0; i < capture::kMaxResolutionsPerDisplay; ++i) {
        const auto& r = d.supportedResolutions[i];
        if (r.width <= 0.0 || r.height <= 0.0) {
          break;
        }
        if (std::abs(r.width - req_w) < 1.0 && std::abs(r.height - req_h) < 1.0) {
          res_index = static_cast<uint64_t>(i);
          break;
        }
      }
      break;
    }
  }

  bool ok = false;
  if (core_adapter_ && display_id != 0) {
    ok = core_adapter_->SetResolutionForDisplay(display_id, res_index);
  }
  SendJsonEventThroughQueue("SetDisplayResolutionResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(ok)},
                             {"display_id", std::to_string(display_id)},
                             {"resolution", out_res}});
}

void DesktopOrchestrator::HandleDeviceBatteryVolumesEvent(const json& req) {
  if (!ui_sink_) {
    return;
  }
  const json* arr = nullptr;
  if (req.contains("device_battery_volume") && req["device_battery_volume"].is_array()) {
    arr = &req["device_battery_volume"];
  } else if (req.contains("devices") && req["devices"].is_array()) {
    arr = &req["devices"];
  }
  if (arr != nullptr) {
    for (const auto& dev : *arr) {
      if (!dev.is_object()) {
        continue;
      }
      const std::string dev_type = JsonStringField(dev, "device_type", "kDeviceTypeHead");
      const std::string side =
          JsonStringField(dev, "hand_side", JsonStringField(dev, "side", ""));
      const int32_t pct = JsonIntField(
          dev, "battery_percent",
          JsonIntField(dev, "battery_volume", JsonIntField(dev, "percentage", 0)));
      ui_sink_->EmitIpcEvent("update-battery-info", json::array({dev_type, side, pct}));
    }
    return;
  }
  if (req.contains("device_type")) {
    const std::string dev_type = JsonStringField(req, "device_type", "kDeviceTypeHead");
    const std::string side =
        JsonStringField(req, "hand_side", JsonStringField(req, "side", ""));
    const int32_t pct = JsonIntField(
        req, "battery_percent",
        JsonIntField(req, "battery_volume", JsonIntField(req, "percentage", 0)));
    ui_sink_->EmitIpcEvent("update-battery-info", json::array({dev_type, side, pct}));
  }
}

void DesktopOrchestrator::HandleGetSteamVrStateRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  const bool running = service_supervisor_ ? service_supervisor_->CheckSteamVrRunning() : false;
  const json svr = service_supervisor_ ? service_supervisor_->ProbeSteamVrDetect()
                                       : json{{"installed", false}, {"path", ""}};
  const bool installed = JsonBoolField(svr, "installed", false);
  std::string state = "kSteamVRStateUndef";
  if (running) {
    state = "kSteamVRStateConnected";
  } else if (installed) {
    state = "kSteamVRStateInstalled";
  }
  SendJsonEventThroughQueue("GetSteamVRStateResponse",
                            {{"request_id", request_id},
                             {"result", MakeProtoResult(true)},
                             {"state", state}});
}

void DesktopOrchestrator::HandleLaunchSteamVrRequest(const json& req) {
  const std::string request_id = JsonStringField(req, "request_id", "");
  SendJsonEventThroughQueue("LaunchSteamVRResponse",
                            {{"request_id", request_id}, {"result", MakeProtoResult(true)}});
}

void DesktopOrchestrator::HandleUpdateSteamVrStateEvent(const json& req) {
  bool running = false;
  if (req.contains("steamvr_state")) {
    if (req["steamvr_state"].is_string()) {
      const std::string s = req["steamvr_state"].get<std::string>();
      running = (s == "kSteamVRStateConnected" || s == "kSteamVRStateStreaming");
    } else if (req["steamvr_state"].is_number_integer()) {
      const int32_t v = req["steamvr_state"].get<int32_t>();
      running = (v == 2 || v == 3);
    }
  } else {
    running = JsonBoolField(req, "running", JsonBoolField(req, "steamvr_running", false));
  }
  json snap;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string res = JsonStringField(settings_["game"], "resolution", "ultra");
    snap = {
        {"resolution", res},
        {"bitrate", JsonIntField(settings_["game"]["bitrate"], res, 100)},
        {"codec", JsonStringField(settings_["game"], "codec", "hevc")},
        {"bitDepth", JsonIntField(settings_["game"], "bitDepth", 8)},
    };
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-restart-button-state", json::array({running, snap}));
  }
}

void DesktopOrchestrator::HandleStopStreamingRequest(const json& /*req*/) {
  if (core_adapter_) {
    core_adapter_->StopCaptureAll();
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    active_capture_ids_.clear();
    steamvr_streaming_ = false;
    streaming_active_ = false;
  }
}

void DesktopOrchestrator::HandleIncomingChangeConfigEvent(const json& req) {
  json parsed_contents;
  if (req.contains("contents") && req["contents"].is_string()) {
    parsed_contents = json::parse(req["contents"].get<std::string>(), nullptr, false);
    if (parsed_contents.is_discarded() || !parsed_contents.is_object()) {
      return;
    }
  } else if (req.contains("contents") && req["contents"].is_object()) {
    parsed_contents = req["contents"];
  } else {
    parsed_contents = req;
  }
  const json& contents = parsed_contents;
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (contents.contains("desktop") && contents["desktop"].is_object()) {
      const json& d = contents["desktop"];
      if (d.contains("clipboard") && d["clipboard"].is_boolean()) {
        settings_ =
            SettingsStore::ApplyMutation(settings_, "desktop", {"clipboard"}, d["clipboard"]);
        changed = true;
      }
      if (d.contains("privacyMode") && d["privacyMode"].is_boolean()) {
        settings_ =
            SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, d["privacyMode"]);
        changed = true;
      }
    }
    if (contents.contains("audio") && contents["audio"].is_object()) {
      const json& a = contents["audio"];
      if (a.contains("mic") && a["mic"].is_boolean()) {
        settings_ = SettingsStore::ApplyMutation(settings_, "audio", {"mic"}, a["mic"]);
        changed = true;
      }
      if (a.contains("micVolume") && a["micVolume"].is_number()) {
        settings_ = SettingsStore::ApplyMutation(settings_, "audio", {"volume"}, a["micVolume"]);
        changed = true;
      }
    }
    if (contents.contains("game") && contents["game"].is_object()) {
      const json& g = contents["game"];
      if (g.contains("performancePanel") && g["performancePanel"].is_boolean()) {
        perf_panel_enabled_ = g["performancePanel"].get<bool>();
      }
    }
    if (changed) {
      (void)settings_store_->SaveSettings(settings_);
    }
    settings_copy = settings_;
    logged_in = logged_in_;
    guest_mode = guest_mode_;
  }
  if (changed && ui_sink_) {
    ui_sink_->EmitIpcEvent("set-settings-state",
                           json::array({settings_copy, logged_in, guest_mode}));
  }
}

void DesktopOrchestrator::HandleUpdateBodyTrackerStateEvent(const json& req) {
  bool enabled = false;
  if (req.contains("connected_tracker_id") && req["connected_tracker_id"].is_array()) {
    enabled = !req["connected_tracker_id"].empty();
  } else if (req.contains("motion_tracker_mode")) {
    enabled = JsonIntField(req, "motion_tracker_mode", 0) > 0;
  } else {
    enabled = JsonBoolField(req, "connected", JsonBoolField(req, "enabled", true));
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-swift-tab-state", json::array({enabled}));
  }
}

void DesktopOrchestrator::HandleDynamicCommandEvent(const json& req) {
  const std::string cmd = JsonStringField(req, "command", "");
  if (cmd == "refresh_displays" && core_adapter_) {
    core_adapter_->RefreshCaptureObjectList();
    const auto displays = core_adapter_->GetCaptureObjectList();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cached_displays_ = displays;
    }
    EmitVirtualDisplaysUpdate();
  }
}

void DesktopOrchestrator::HandleManualDetectInfoEvent(const json& req) {
  const int32_t port = JsonIntField(req, "port", 0);
  if (port > 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_detect_port_ = port;
  }
}

void DesktopOrchestrator::ApproveHmdConnection(const PendingConnectRequest& req) {
  ReplyConnectToExternalDevice(req, true);

  json change_payload;
  bool ft_enabled = false;
  bool dpvr_enabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hmd_connected_ = true;
    hmd_state_.connection_type = req.connection_type;
    hmd_state_.device_id = req.device_id;
    hmd_state_.device_name = req.device_name;
    hmd_state_.device_platform = req.device_platform;
    hmd_state_.device_version = req.device_version;
    hmd_state_.app_version_name = req.app_version_name;
    hmd_state_.local_addr = req.local_addr;
    hmd_state_.peer_addr = req.peer_addr;
    hmd_state_.raw_hmd_device_info_json = req.raw_request_json;

    ft_enabled = ComputeFaceTrackingEnabledLocked();
    dpvr_enabled = (req.connection_type == 4);
    json game_cfg = SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
    game_cfg["bodyTracker"] = SettingsStore::BuildBodyTrackerWire(bone_settings_);
    change_payload = {
        {"game", std::move(game_cfg)},
        {"desktop", SettingsStore::BuildDesktopConfigWire(settings_)},
        {"audio", SettingsStore::BuildAudioConfigWire(settings_)},
    };
  }

  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("hmd-connect", json::array({req.connection_type, req.device_name}));
    ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({ft_enabled}));
    ui_sink_->EmitIpcEvent("set-dpvr-settings-enabled", json::array({dpvr_enabled}));
    ui_sink_->EmitIpcEvent("set-device-name-state", json::array({req.device_name}));
    ui_sink_->OnTrayStateChanged(true, req.connection_type == 3, req.device_name);
  }
  PushChangeConfig(change_payload);
}

void DesktopOrchestrator::ReplyConnectToExternalDevice(const PendingConnectRequest& req,
                                                       bool agree) {
  const json hmd_dev = {
      {"device_id", req.device_id},
      {"device_name", req.device_name},
      {"device_os_type", req.device_platform},
      {"device_version", req.device_version},
  };
  const json resp = {
      {"result", MakeProtoResult(agree)},
      {"hmd_device_info", hmd_dev},
      {"external_device_info", BuildExternalDeviceInfo()},
      {"connection_type", ConnectionTypeToProtoEnum(req.connection_type)},
      {"state_type", agree ? "kPICOConnectStateConnected" : "kPICOConnectStateIdle"},
      {"config_json_str", ""},
  };
  SendJsonEventThroughQueue("ConnectToExternalDeviceResponse", resp);
}

void DesktopOrchestrator::SendDisconnectFromPeer(std::string_view description) {
  json hmd_dev;
  int32_t conn_type = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hmd_dev = {
        {"device_id", hmd_state_.device_id},
        {"device_name", hmd_state_.device_name},
        {"device_os_type", hmd_state_.device_platform},
        {"device_version", hmd_state_.device_version},
    };
    conn_type = hmd_state_.connection_type;
  }
  SendJsonEventThroughQueue("DisconnectFromPeerDeviceRequest",
                            {{"hmd_device_info", hmd_dev},
                             {"external_device_info", BuildExternalDeviceInfo()},
                             {"connection_type", ConnectionTypeToProtoEnum(conn_type)},
                             {"reason",
                              {{"result_code", 1}, {"description", std::string(description)}}}});
}

void DesktopOrchestrator::RunDisconnectCleanup() {
  if (core_adapter_) {
    core_adapter_->StopCaptureAll();
    core_adapter_->StopGpuMonitor();
  }
  RestoreDisplaysAfterSession();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hmd_connected_ = false;
    streaming_active_ = false;
    steamvr_streaming_ = false;
    hmd_state_ = HmdDeviceState{};
    active_capture_ids_.clear();
    pending_wireless_confirm_.reset();
    virtual_display_queue_.Reset();
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({false}));
    ui_sink_->EmitIpcEvent("set-dpvr-settings-enabled", json::array({true}));
    ui_sink_->EmitIpcEvent("hmd-disconnect", json::array());
    ui_sink_->OnTrayStateChanged(false, false, "");
  }
}

void DesktopOrchestrator::RestoreDisplaysAfterSession() {
  if (!core_adapter_) {
    return;
  }
  const auto displays = core_adapter_->GetCaptureObjectList();
  for (const auto& d : displays) {
    if (d.dead) {
      continue;
    }
    if (d.type == static_cast<int32_t>(capture::DisplayType::kPhysical)) {
      (void)core_adapter_->SetPrivacyForDisplay(d.id, 0);
    } else if (d.type == static_cast<int32_t>(capture::DisplayType::kVirtual)) {
      core_adapter_->RemoveVirtualDisplay(d.id);
    }
  }
}

void DesktopOrchestrator::PushChangeConfig(const json& partial_config) {
  if (!partial_config.is_object() || partial_config.empty()) {
    return;
  }
  SendJsonEventThroughQueue("ChangeConfigEvent", {{"contents", partial_config.dump()}});
}

void DesktopOrchestrator::PushConnectVerificationConfig() {
  json connect_wire;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connect_wire = SettingsStore::BuildConnectConfigWire(settings_, guest_mode_);
  }
  PushChangeConfig({{"connect", connect_wire}});
}

void DesktopOrchestrator::EmitSettingsAndCodecState() {
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_copy = settings_;
    logged_in = logged_in_;
    guest_mode = guest_mode_;
  }
  const bool av1 = ComputeAv1OptionEnabledLocked();
  const bool hevc10 = ComputeHevc10OptionEnabledLocked();
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-av1-option-state", json::array({av1}));
    ui_sink_->EmitIpcEvent("set-hevc-main10-option-state", json::array({hevc10}));
    ui_sink_->EmitIpcEvent("set-settings-state",
                           json::array({settings_copy, logged_in, guest_mode}));
  }
}

void DesktopOrchestrator::EmitNetworkInterfaceUpdate() {
  if (!service_supervisor_ || !ui_sink_) {
    return;
  }
  const auto net = service_supervisor_->ProbeLocalNetwork();
  std::string sig = net.interface_or_ssid + "|";
  for (const auto& ip : net.ipv4_addresses) {
    sig += ip + ",";
  }
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sig != last_network_signature_) {
      last_network_signature_ = sig;
      changed = true;
    }
  }
  if (changed) {
    ui_sink_->EmitIpcEvent("update-network-interface",
                           json::array({net.interface_or_ssid, net.ipv4_addresses}));
  }
  if (core_adapter_) {
    const bool dp = ContainsDpDisplay(core_adapter_->GetCaptureObjectList());
    bool dp_changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (dp != dp_cable_connected_) {
        dp_cable_connected_ = dp;
        dp_changed = true;
      }
    }
    if (dp_changed) {
      ui_sink_->EmitIpcEvent("update-dp-state", json::array({dp}));
    }
  }
}

void DesktopOrchestrator::EmitVirtualDisplaysUpdate() {
  if (!ui_sink_) {
    return;
  }
  json arr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    arr = BuildVirtualDisplaysJsonArray(cached_displays_);
  }
  ui_sink_->EmitLinuxEvent("displays-updated", arr);
}

json DesktopOrchestrator::BuildExternalDeviceInfo() const {
  const std::string host = service_supervisor_ ? service_supervisor_->GetHostname() : "linux-host";
  std::string client_id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client_id = pc_client_id_;
  }
  return {
      {"device_id", client_id.empty() ? host : client_id},
      {"device_name", host},
      {"device_os_type", "Linux"},
      {"device_version", config_.app_version},
  };
}

bool DesktopOrchestrator::ComputeAv1OptionEnabledLocked() const {
  if (!core_adapter_) {
    return false;
  }
  return core_adapter_->CheckCodecSupport(capture::CodecType::kAv1);
}

bool DesktopOrchestrator::ComputeHevc10OptionEnabledLocked() const {
  if (!core_adapter_) {
    return false;
  }
  return core_adapter_->ProbeHardwareCodecs().hevc;
}

bool DesktopOrchestrator::ComputeFaceTrackingEnabledLocked() const {
  const std::string plat = UpperAscii(hmd_state_.device_platform);
  const std::string name = UpperAscii(hmd_state_.device_name);
  if (plat.find("PRO") != std::string::npos || plat.find("ENTERPRISE") != std::string::npos ||
      plat.find("SPARROW") != std::string::npos || name.find("PRO") != std::string::npos ||
      name.find("ULTRA") != std::string::npos) {
    return true;
  }
  return !hmd_connected_;
}

}  // namespace openpico::shell
