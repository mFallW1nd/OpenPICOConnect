#include "openpico/shell/desktop_orchestrator.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <unordered_set>
#include <utility>

#include "openpico/common/desktop_stream_params.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/webkit_ipc_codec.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/steamvr_manager.h"
#include "openpico/vr/vrcft_osc_server.h"

namespace openpico::shell {

namespace {

using nlohmann::json;

double Round2Decimals(double value) noexcept {
  return std::round(value * 100.0) / 100.0;
}

bool HasControlOrWhitespace(std::string_view sv) noexcept {
  for (const char ch : sv) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc <= 0x20U || uc == 0x7FU) {
      return true;
    }
  }
  return false;
}

bool ParseStrictUint64(std::string_view sv, uint64_t* out) noexcept {
  if (sv.empty() || out == nullptr) {
    return false;
  }
  uint64_t value = 0ULL;
  const char* begin = sv.data();
  const char* end = sv.data() + sv.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseStrictPort(std::string_view sv, int32_t* out_port) noexcept {
  uint64_t raw = 0ULL;
  if (!ParseStrictUint64(sv, &raw) || raw == 0ULL || raw > 65535ULL) {
    return false;
  }
  *out_port = static_cast<int32_t>(raw);
  return true;
}

std::string CanonicalResolutionPresetForPixels(uint32_t per_eye_width,
                                               std::string_view fallback_preset) {
  switch (per_eye_width) {
    case 1728U:
      return "smooth";
    case 1920U:
      return "sd";
    case 2208U:
      return "hd";
    case 2592U:
      return "ultra";
    case 3120U:
      return "uhd";
    case 3480U:
      return "uhdplus";
    case 4320U:
      return "legend";
    case 5184U:
      return "legendplus";
    default:
      break;
  }
  if (fallback_preset == "ultra_plus") {
    return "uhdplus";
  }
  return std::string(fallback_preset.empty() ? "sd" : fallback_preset);
}

std::pair<std::string, int32_t> CodecIdToStoredCodecAndDepth(std::string_view codec_id) {
  if (codec_id == "hevc_10bit" || codec_id == "hevc10") {
    return {"hevc", 10};
  }
  if (codec_id == "hevc") {
    return {"hevc", 8};
  }
  if (codec_id == "av1") {
    return {"av1", 8};
  }
  return {"avc", 8};
}

std::string StoredCodecToCodecId(std::string_view codec, int32_t bit_depth) {
  if (codec == "hevc" && bit_depth == 10) {
    return "hevc_10bit";
  }
  return std::string(codec);
}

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
  constexpr int64_t kMinI32 = std::numeric_limits<int32_t>::min();
  constexpr int64_t kMaxI32 = std::numeric_limits<int32_t>::max();
  if (it->is_number_unsigned()) {
    const uint64_t v = it->get<uint64_t>();
    return static_cast<int32_t>(std::min<uint64_t>(v, static_cast<uint64_t>(kMaxI32)));
  }
  if (it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    return static_cast<int32_t>(std::clamp(v, kMinI32, kMaxI32));
  }
  if (it->is_number_float()) {
    const double d = it->get<double>();
    if (!std::isfinite(d)) {
      return fallback;
    }
    const double clamped =
        std::clamp(d, static_cast<double>(kMinI32), static_cast<double>(kMaxI32));
    const double rounded = std::clamp(std::round(clamped), static_cast<double>(kMinI32),
                                      static_cast<double>(kMaxI32));
    return static_cast<int32_t>(rounded);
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
  const double v = it->get<double>();
  return std::isfinite(v) ? v : fallback;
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
    if (sv.empty()) {
      return std::nullopt;
    }
    int64_t val = 0;
    for (const char ch : sv) {
      if (ch < '0' || ch > '9') {
        return std::nullopt;
      }
      val = val * 10 + (ch - '0');
      if (val > std::numeric_limits<int32_t>::max()) {
        return std::nullopt;
      }
    }
    return static_cast<int32_t>(val);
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

constexpr size_t kMaxRawReqLogChars = 512U;

std::string TruncateForLog(const std::string& text) {
  if (text.size() <= kMaxRawReqLogChars) {
    return text;
  }
  return text.substr(0, kMaxRawReqLogChars) + "...";
}

int32_t NormalizeDisplayRefreshHz(uint32_t raw_refresh) {
  return static_cast<int32_t>(common::NormalizeDisplayRefreshHz(raw_refresh));
}

int32_t NormalizeStreamFps(int32_t raw_fps) {
  return static_cast<int32_t>(common::NormalizeDesktopFps(raw_fps));
}

uint32_t SafeDimToUint32(double v) {
  if (!std::isfinite(v) || v <= 0.0) {
    return 0U;
  }
  return static_cast<uint32_t>(std::llround(std::min(v, 1000000.0)));
}

int32_t SafeLogDim(double v) {
  return static_cast<int32_t>(SafeDimToUint32(v));
}

struct DisplayGeometry {
  double width = 0.0;
  double height = 0.0;
  int32_t rotate_deg = 0;
  bool found = false;
};

DisplayGeometry LookupDisplayGeometry(const std::vector<CaptureObject>& displays,
                                      uint64_t display_id) {
  DisplayGeometry out{};
  for (const auto& d : displays) {
    if (d.id != display_id) {
      continue;
    }
    out.found = true;
    out.rotate_deg = static_cast<int32_t>(d.rotateDeg);
    const size_t idx =
        (d.currentResolutionIndex < capture::kMaxResolutionsPerDisplay &&
         d.supportedResolutions[d.currentResolutionIndex].width > 0.0 &&
         d.supportedResolutions[d.currentResolutionIndex].height > 0.0)
            ? static_cast<size_t>(d.currentResolutionIndex)
            : 0U;
    if (d.supportedResolutions[idx].width > 0.0 &&
        d.supportedResolutions[idx].height > 0.0) {
      out.width = d.supportedResolutions[idx].width;
      out.height = d.supportedResolutions[idx].height;
    }
    break;
  }
  return out;
}

struct ClampedResolution {
  int32_t width = 1920;
  int32_t height = 1080;
};

ClampedResolution ClampDesktopStreamResolution(double req_w, double req_h,
                                               double phys_w, double phys_h) {
  const auto res = common::ClampDesktopResolution(
      SafeDimToUint32(req_w), SafeDimToUint32(req_h),
      SafeDimToUint32(phys_w), SafeDimToUint32(phys_h));
  return ClampedResolution{static_cast<int32_t>(res.width), static_cast<int32_t>(res.height)};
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
      {"frameRate", NormalizeDisplayRefreshHz(obj.refreshRate)},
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

std::string FindDpDisplayName(const std::vector<CaptureObject>& displays) {
  for (const auto& obj : displays) {
    if (obj.dead) {
      continue;
    }
    const std::string name = BoundedCString(obj.name, sizeof(obj.name));
    if (obj.type == static_cast<int32_t>(capture::DisplayType::kPicoPhysical) ||
        capture::IsPicoPhysicalDisplayName(name)) {
      return name.empty() ? std::string("PICO DP-VR") : name;
    }
  }
  return {};
}

std::string SteamVrInstallKindToString(vr::SteamVrInstallKind kind) {
  switch (kind) {
    case vr::SteamVrInstallKind::kCustom:
      return "custom";
    case vr::SteamVrInstallKind::kNativeSteam:
      return "native";
    case vr::SteamVrInstallKind::kFlatpakSteam:
      return "flatpak";
    case vr::SteamVrInstallKind::kNone:
    default:
      return "none";
  }
}

bool HasOpenPicoDriverInList(const std::vector<std::string>& drivers,
                             const std::filesystem::path& install_dir) {
  std::error_code ec;
  const std::filesystem::path norm_install =
      install_dir.empty() ? std::filesystem::path{}
                          : std::filesystem::weakly_canonical(install_dir, ec);
  for (const auto& entry : drivers) {
    const std::filesystem::path p(entry);
    const std::string fname = p.filename().string();
    if (fname == "driver_openpico_linux" || fname == "openpico") {
      return true;
    }
    if (!norm_install.empty()) {
      const std::filesystem::path norm_entry = std::filesystem::weakly_canonical(p, ec);
      if (!ec && norm_entry == norm_install) {
        return true;
      }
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

int32_t ParseConnectStateType(const json& obj, std::string_view key, int32_t fallback = 0) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_string()) {
    const std::string s = it->get<std::string>();
    if (s == "kPICOConnectStateIdle") return 1;
    if (s == "kPICOConnectStateConnecting") return 2;
    if (s == "kPICOConnectStateConnected") return 3;
    if (s == "kPICOConnectStateUndef") return 0;
    try {
      return std::stoi(s);
    } catch (...) {
      return fallback;
    }
  }
  return JsonIntField(obj, key, fallback);
}

int32_t ParseListOperationType(const json& obj, std::string_view key, int32_t fallback = 1) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(std::string(key));
  if (it == obj.end()) {
    return fallback;
  }
  if (it->is_string()) {
    const std::string s = it->get<std::string>();
    if (s == "kListOperationAdd") return 1;
    if (s == "kListOperationRemove") return 2;
    if (s == "kListOperationUpdate") return 3;
    if (s == "kListOperationUndef") return 0;
    try {
      return std::stoi(s);
    } catch (...) {
      return fallback;
    }
  }
  return JsonIntField(obj, key, fallback);
}

std::string TrimAscii(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b])) != 0) {
    ++b;
  }
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) {
    --e;
  }
  return std::string(sv.substr(b, e - b));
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
  // Upstream PICO Connect sends `refresh_rate_khz` in Hz (matching obj.refreshRate directly);
  // multiplying by 1000 causes HMDs to echo 90000 as `frame_rate` in StartDisplayStreamingRequest.
  const int32_t fps = NormalizeDisplayRefreshHz(obj.refreshRate);

  return {
      {"display_id", std::to_string(obj.id)},
      {"display_type", DisplayTypeToProtoEnum(obj.type)},
      {"display_name", BoundedCString(obj.name, sizeof(obj.name))},
      {"refresh_rate_khz", fps},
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
  bool clipboard_enabled = false;
  bool saved_dark_theme = false;
  std::string saved_language = "zh-Hans-CN";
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
    perf_panel_enabled_ = JsonBoolField(settings_["game"], "performancePanel", false);
    clipboard_enabled = JsonBoolField(settings_["desktop"], "clipboard", false);
    saved_language = JsonStringField(settings_["general"], "language", "zh-Hans-CN");
    saved_dark_theme = (JsonStringField(settings_["general"], "theme", "light") == "dark");
    detect_results_ = settings_store_->LoadDetectResults();
    controller_pose_ = settings_store_->LoadControllerPose();
    started_ = true;
  }

  const bool steamvr_running =
      service_supervisor_ ? service_supervisor_->CheckSteamVrRunning() : false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    (void)SyncSteamVrSnapshotLocked(steamvr_running);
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
    core_adapter_->SetClipboardSyncEnabled(clipboard_enabled);
  }
  if (init_rc != 0) {
    spdlog::warn("DesktopOrchestrator: core_adapter_->Initialize returned {}", init_rc);
  }

  ServiceStatusSnapshot svc{};
  if (service_supervisor_) {
    svc = service_supervisor_->ProbeServiceStatus();
  }
  if (ui_sink_) {
    ui_sink_->OnLanguageChanged(saved_language);
    ui_sink_->OnThemeBackgroundChanged(saved_dark_theme);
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
    steamvr_was_running_ = false;
    steamvr_launch_config_.reset();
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

int32_t DesktopOrchestrator::VirtualKeyboardState() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return virtual_keyboard_state_;
}

json DesktopOrchestrator::CurrentSettings() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return settings_;
}

InvokeResult DesktopOrchestrator::HandleInvoke(std::string_view channel,
                                               const json& args_array) {
  try {
    if (channel.starts_with("linux:")) {
      return HandleLinuxExtensionInvoke(channel, args_array);
    }

    if (channel == "get-language") {
      std::lock_guard<std::mutex> lock(mutex_);
      const json empty_obj = json::object();
      const json& gen =
          (settings_.contains("general") && settings_["general"].is_object())
              ? settings_["general"]
              : empty_obj;
      return {true, JsonStringField(gen, "language", "zh-Hans-CN"), ""};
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
    (void)ProbeDpVrDisplayState(/*emit_events=*/true, /*force_emit_dp_state=*/true);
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
    if (runtime == "steamxr") {
      const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
      const json res = {
          {"installed", svr.installed},
          {"path", svr.path},
          {"driverRegistered", svr.driver_registered},
          {"installKind", svr.install_kind},
      };
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!detect_results_.is_object()) {
          detect_results_ = json::object();
        }
        detect_results_["steamvrInfo"] = res;
      }
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({res}));
      }
    }
    return {true, true, ""};
  }
  if (channel == "check-ft-status") {
    bool enabled = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      enabled = ComputeFaceTrackingEnabledLocked();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({enabled}));
    }
    return {true, enabled, ""};
  }
  if (channel == "check-streaming-status") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, streaming_active_ || hmd_connected_, ""};
  }
  if (channel == "detect-steamvr-process") {
    const bool running = service_supervisor_ ? service_supervisor_->CheckSteamVrRunning() : false;
    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
    json snap;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snap = SyncSteamVrSnapshotLocked(running);
    }
    return {true,
            {{"processExists", running},
             {"defaultStreamingConfig", snap},
             {"installed", svr.installed},
             {"driverRegistered", svr.driver_registered},
             {"path", svr.path}},
            ""};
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
  } catch (const json::exception& ex) {
    spdlog::warn("DesktopOrchestrator: JSON exception in HandleInvoke('{}'): {}", channel,
                 ex.what());
    return {false, nullptr, std::string("Invalid IPC payload: ") + ex.what()};
  }
}

InvokeResult DesktopOrchestrator::HandleLinuxExtensionInvoke(std::string_view channel,
                                                             const json& args_array) {
  if (channel == "linux:get-discovered-devices") {
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, BuildDiscoveredDevicesJsonLocked(), ""};
  }

  if (channel == "linux:connect-device") {
    std::string device_id;
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      device_id = TrimAscii(args_array[0].get<std::string>());
    }
    if (!device_id.empty()) {
      std::optional<PendingConnectRequest> matched_pending;
      std::string addr;
      std::string transport = "wifi";
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_wireless_confirm_.has_value() &&
            pending_wireless_confirm_->device_id == device_id) {
          matched_pending = pending_wireless_confirm_;
          pending_wireless_confirm_.reset();
        }
        const auto it = discovered_devices_.find(device_id);
        if (it != discovered_devices_.end()) {
          addr = it->second.address;
          transport = it->second.transport;
        }
      }
      if (matched_pending.has_value()) {
        if (ui_sink_) {
          ui_sink_->EmitIpcEvent("wireless-connect-confirm", json::array({false}));
        }
        ApproveHmdConnection(*matched_pending, /*trust_wireless_device=*/true);
      } else {
        spdlog::info("DesktopOrchestrator: linux:connect-device id={} transport={} addr={}",
                     device_id, transport, addr);
        const json cmd = {
            {"command", "connect_device"},
            {"action", "connect_device"},
            {"device_id", device_id},
            {"transport", transport},
            {"address", addr},
        };
        SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", SafeJsonDump(cmd)}});
      }
    }
    return {true, nullptr, ""};
  }

  if (channel == "linux:connect-manual-ip") {
    std::string raw_ip;
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      raw_ip = TrimAscii(args_array[0].get<std::string>());
    }
    if (raw_ip.empty() || HasControlOrWhitespace(raw_ip)) {
      return {false, nullptr, "Invalid manual IP endpoint"};
    }
    std::string host;
    int32_t port = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      port = manual_detect_port_;
    }
    if (raw_ip.front() == '[') {
      const size_t close = raw_ip.find(']');
      if (close == std::string::npos || close <= 1U) {
        return {false, nullptr, "Invalid bracketed IPv6 endpoint"};
      }
      host = raw_ip.substr(1U, close - 1U);
      if (close + 1U < raw_ip.size()) {
        if (raw_ip[close + 1U] != ':') {
          return {false, nullptr, "Invalid endpoint port separator"};
        }
        int32_t parsed_port = 0;
        if (!ParseStrictPort(std::string_view(raw_ip).substr(close + 2U), &parsed_port)) {
          return {false, nullptr, "Invalid endpoint port"};
        }
        port = parsed_port;
      }
    } else {
      const size_t first_colon = raw_ip.find(':');
      if (first_colon == std::string::npos) {
        host = raw_ip;
      } else if (raw_ip.rfind(':') != first_colon) {
        return {false, nullptr, "Unbracketed IPv6 endpoint requires [addr]:port"};
      } else {
        host = raw_ip.substr(0U, first_colon);
        int32_t parsed_port = 0;
        if (host.empty() ||
            !ParseStrictPort(std::string_view(raw_ip).substr(first_colon + 1U), &parsed_port)) {
          return {false, nullptr, "Invalid endpoint host or port"};
        }
        port = parsed_port;
      }
    }
    spdlog::info("DesktopOrchestrator: linux:connect-manual-ip ip={} port={}", host, port);
    const json cmd = {
        {"command", "connect_manual_ip"},
        {"action", "connect_manual_ip"},
        {"ip", host},
        {"port", port},
    };
    SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", SafeJsonDump(cmd)}});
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
    double req_w = 0.0;
    double req_h = 0.0;
    uint32_t fps = 60;
    if (args_array.is_array()) {
      if (args_array.size() >= 2 && args_array[0].is_number() && args_array[1].is_number()) {
        const double w = args_array[0].get<double>();
        const double h = args_array[1].get<double>();
        if (std::isfinite(w) && std::isfinite(h)) {
          req_w = w;
          req_h = h;
        }
      }
      if (args_array.size() >= 3 && args_array[2].is_number()) {
        const double raw_fps = args_array[2].get<double>();
        if (std::isfinite(raw_fps)) {
          const double clamped = std::clamp(raw_fps, 30.0, 120.0);
          fps = static_cast<uint32_t>(std::lround(clamped));
        }
      }
    }
    std::vector<CaptureObject> displays;
    if (core_adapter_) {
      displays = core_adapter_->GetCaptureObjectList();
      std::unordered_set<uint64_t> prev_ids;
      size_t virtual_count = 0;
      for (const auto& d : displays) {
        prev_ids.insert(d.id);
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
        if (req_w > 0.0 && req_h > 0.0) {
          for (const auto& d : displays) {
            if (d.dead || d.type != static_cast<int32_t>(capture::DisplayType::kVirtual) ||
                prev_ids.contains(d.id)) {
              continue;
            }
            for (size_t idx = 0; idx < capture::kMaxResolutionsPerDisplay; ++idx) {
              const auto& r = d.supportedResolutions[idx];
              if (r.width <= 0.0 || r.height <= 0.0) {
                break;
              }
              if (std::abs(r.width - req_w) < 1.0 && std::abs(r.height - req_h) < 1.0) {
                if (idx != d.currentResolutionIndex) {
                  (void)core_adapter_->SetResolutionForDisplay(d.id, static_cast<uint64_t>(idx));
                  core_adapter_->RefreshCaptureObjectList();
                  displays = core_adapter_->GetCaptureObjectList();
                }
                break;
              }
            }
            break;
          }
        }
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
    uint64_t display_id = 0ULL;
    if (args_array.is_array() && !args_array.empty()) {
      if (args_array[0].is_string()) {
        const std::string trimmed = TrimAscii(args_array[0].get<std::string>());
        uint64_t parsed = 0ULL;
        if (ParseStrictUint64(trimmed, &parsed)) {
          display_id = parsed;
        }
      } else if (args_array[0].is_number_unsigned()) {
        display_id = args_array[0].get<uint64_t>();
      } else if (args_array[0].is_number_integer()) {
        const int64_t raw = args_array[0].get<int64_t>();
        if (raw > 0) {
          display_id = static_cast<uint64_t>(raw);
        }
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
    const bool applied = ApplyPrivacyToPhysicalDisplays(enabled);
    const bool effective = enabled && applied;
    json settings_copy;
    json desktop_wire;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      privacy_mode_active_ = effective;
      settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, effective);
      (void)settings_store_->SaveSettings(settings_);
      settings_copy = settings_;
      desktop_wire = SettingsStore::BuildDesktopConfigWire(settings_);
      logged_in = logged_in_;
      guest_mode = guest_mode_;
    }
    PushChangeConfig({{"desktop", desktop_wire}});
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({settings_copy, logged_in, guest_mode}));
    }
    return {true, effective, ""};
  }

  if (channel == "linux:get-diagnostics") {
    RefreshCachedCodecSupport(/*force_refresh=*/true);
    json diag = service_supervisor_ ? service_supervisor_->ProbeLinuxDiagnostics() : json::object();
    const bool render_node_exists = service_supervisor_
                                        ? service_supervisor_->HasDrmRenderNode()
                                        : LinuxServiceSupervisor::HasAnyDrmRenderNode();
    if (core_adapter_) {
      capture::CodecSupportReport report{};
      std::string gpu_model;
      bool av1 = false;
      bool hevc10 = false;
      bool has_sys_enc = false;
      bool sys_nvenc = false;
      bool sys_vaapi = false;
      bool sys_vulkan = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        report = cached_codec_report_;
        gpu_model = cached_gpu_model_;
        av1 = cached_av1_supported_;
        hevc10 = cached_hevc10_supported_;
        has_sys_enc = has_system_encoder_probe_;
        sys_nvenc = cached_nvenc_supported_;
        sys_vaapi = cached_vaapi_supported_;
        sys_vulkan = cached_vulkan_video_supported_;
      }
      const auto flags = LinuxServiceSupervisor::EvaluateEncoderCapabilities(
          report, gpu_model, render_node_exists);
      if (!diag.contains("encoders") || !diag["encoders"].is_object()) {
        diag["encoders"] = json::object();
      }
      diag["encoders"]["software"] = true;
      diag["encoders"]["av1"] = av1;
      diag["encoders"]["hevc10"] = hevc10;
      if (has_sys_enc) {
        diag["encoders"]["nvenc"] = sys_nvenc;
        diag["encoders"]["vaapi"] = sys_vaapi;
        diag["encoders"]["vulkanVideo"] = sys_vulkan;
      } else {
        if (report.summary.find("nvenc=") != std::string::npos) {
          diag["encoders"]["nvenc"] = flags.nvenc;
        }
        if (report.summary.find("vaapi=") != std::string::npos) {
          diag["encoders"]["vaapi"] = flags.vaapi;
        }
      }
    }
    return {true, diag, ""};
  }

  if (channel == "linux:get-optimal-config") {
    const common::HardwareProfileInput profile = CollectOptimalConfigProfile();
    const common::OptimalStreamingRecommendation rec =
        common::ComputeOptimalStreamingConfig(profile);
    std::lock_guard<std::mutex> lock(mutex_);
    return {true, SerializeOptimalConfigRecommendationLocked(profile, rec), ""};
  }

  if (channel == "linux:apply-optimal-config") {
    const common::HardwareProfileInput profile = CollectOptimalConfigProfile();
    const common::OptimalStreamingRecommendation rec =
        common::ComputeOptimalStreamingConfig(profile);
    const std::string target_res =
        CanonicalResolutionPresetForPixels(rec.per_eye_width, rec.resolution_preset);
    const auto [target_codec, target_bit_depth] = CodecIdToStoredCodecAndDepth(rec.codec_id);
    const int32_t target_game_sharpen =
        static_cast<int32_t>(std::lround(std::clamp(rec.sharpen, 0.0, 1.0) * 100.0));
    const int32_t target_desktop_sharpen =
        static_cast<int32_t>(std::lround(std::clamp(rec.desktop_sharpen, 0.0, 1.0) * 100.0));
    const double target_mipmap_bias =
        Round2Decimals(-std::clamp(rec.anti_flicker, 0.0, 1.0));

    size_t changed_count = 0U;
    json change_payload;
    json settings_copy;
    json after_json;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const json before_json = SerializeOptimalConfigRecommendationLocked(profile, rec);
      changed_count = before_json["changes"].size();
      if (changed_count > 0U) {
        json next = settings_;
        next = SettingsStore::ApplyMutation(next, "game", {"resolution"}, target_res);
        next = SettingsStore::ApplyMutation(
            next, "game", {"codec", "bitDepth"}, json::array({target_codec, target_bit_depth}));
        next = SettingsStore::ApplyMutation(next, "game", {"bitrate", target_res},
                                            rec.bitrate_mbps);
        next = SettingsStore::ApplyMutation(next, "game", {"autoBitrate"}, rec.auto_bitrate);
        next = SettingsStore::ApplyMutation(next, "game", {"refreshRate"}, rec.refresh_rate_hz);
        next = SettingsStore::ApplyMutation(next, "game", {"frameBuffer"}, rec.video_buffer);
        next =
            SettingsStore::ApplyMutation(next, "game", {"superResolution"}, rec.super_resolution);
        next = SettingsStore::ApplyMutation(next, "game", {"asw"}, rec.asw);
        next = SettingsStore::ApplyMutation(next, "game", {"sharpenRate"}, target_game_sharpen);
        next =
            SettingsStore::ApplyMutation(next, "desktop", {"sharpenRate"}, target_desktop_sharpen);
        next = SettingsStore::ApplyMutation(next, "desktop", {"mipmapBias"}, target_mipmap_bias);
        next = SettingsStore::ApplyMutation(next, "audio", {"latency"}, rec.audio_latency_ms);
        next = SettingsStore::ApplyMutation(next, "audio", {"micDenoise"}, rec.mic_denoise);
        next = SettingsStore::ApplyMutation(next, "audio", {"desktopSpatialAudioEnabled"},
                                            rec.desktop_spatial_audio);
        settings_ = std::move(next);
        (void)settings_store_->SaveSettings(settings_);
        settings_copy = settings_;
        logged_in = logged_in_;
        guest_mode = guest_mode_;
        change_payload = {
            {"game", SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_)},
            {"desktop", SettingsStore::BuildDesktopConfigWire(settings_)},
            {"audio", SettingsStore::BuildAudioConfigWire(settings_)},
        };
      }
      after_json = SerializeOptimalConfigRecommendationLocked(profile, rec);
    }

    if (changed_count > 0U) {
      PushChangeConfig(change_payload);
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("set-settings-state",
                               json::array({settings_copy, logged_in, guest_mode}));
      }
    }
    return {true,
            {{"applied", true},
             {"changedCount", changed_count},
             {"recommendation", std::move(after_json)}},
            ""};
  }

  if (channel == "linux:get-capabilities") {
    RefreshCachedCodecSupport(/*force_refresh=*/false);
    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
    const DpVrProbeSnapshot dp = ProbeDpVrDisplayState(/*emit_events=*/false);
    const bool wayland_vd =
        service_supervisor_ ? service_supervisor_->ProbeWaylandVirtualDisplaySupported() : false;
    const bool wayland_pch =
        service_supervisor_ ? service_supervisor_->ProbeWaylandPchSupported() : false;

    bool vrcft_enabled = false;
    int32_t vrcft_port = 9000;
    bool hdr10_supported = false;
    bool av1_supported = false;
    std::string pch_edge = "disabled";
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const json empty_obj = json::object();
      const json& lx = settings_.contains("linux") && settings_["linux"].is_object()
                           ? settings_["linux"]
                           : empty_obj;
      vrcft_enabled = JsonBoolField(lx, "vrcftOscEnabled", false);
      vrcft_port = JsonIntField(lx, "vrcftOscPort", 9000);
      pch_edge = JsonStringField(lx, "pchEdge", "disabled");
      hdr10_supported = cached_hevc10_supported_;
      av1_supported = cached_av1_supported_;
    }
    return {true,
            {{"steamvrInstalled", svr.installed},
             {"steamvrDriverRegistered", svr.driver_registered},
             {"steamvrPath", svr.path},
             {"vrcftOscEnabled", vrcft_enabled},
             {"vrcftOscPort", vrcft_port},
             {"dpvrDetected", dp.detected},
             {"dpvrDisplayName", dp.display_name},
             {"hdr10Supported", hdr10_supported},
             {"av1Supported", av1_supported},
             {"waylandVirtualDisplaySupported", wayland_vd},
             {"waylandPchSupported", wayland_pch},
             {"pchEdge", pch_edge}},
            ""};
  }

  if (channel == "linux:install-steamvr-driver") {
    vr::SteamVrDiscoveryOptions opts{};
    std::filesystem::path install_dir;
    std::filesystem::path source_dir;
    bool explicit_source = false;
    bool explicit_install = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      opts = BuildSteamVrDiscoveryOptionsLocked();
      install_dir = ResolveSteamVrDriverInstallDirLocked(opts);
      source_dir = FindSteamVrDriverSourceDirLocked();
      explicit_source = !config_.steamvr_driver_source_dir.empty();
      explicit_install = !config_.steamvr_driver_install_dir.empty();
    }

    bool ok = false;
    std::string message;
    std::error_code ec;
    if (!source_dir.empty() && std::filesystem::is_directory(source_dir, ec)) {
      const auto res = vr::SteamVrManager::InstallOrRefreshDriver(
          source_dir, install_dir, kProjectVersion, opts);
      if (res.has_value()) {
        ok = true;
        message = "Registered SteamVR driver at " + res->installed_driver_dir.string();
      } else {
        const std::string_view desc = res.error().description();
        message = desc.empty() ? "Failed to install SteamVR driver" : std::string(desc);
      }
    } else if (explicit_source) {
      message = "Source SteamVR driver directory does not exist";
    } else if (explicit_install ||
               std::filesystem::exists(install_dir / "driver.vrdrivermanifest", ec)) {
      const auto res = vr::SteamVrManager::RegisterDriver(install_dir, kProjectVersion, opts);
      if (res.ok()) {
        ok = true;
        message = "Registered SteamVR driver at " + install_dir.string();
      } else {
        const std::string_view desc = res.description();
        message = desc.empty() ? "Failed to register SteamVR driver" : std::string(desc);
      }
    } else {
      message = "OpenPICO SteamVR driver bundle not found on this system";
    }

    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
    const json detect_payload = {
        {"installed", svr.installed},
        {"path", svr.path},
        {"driverRegistered", svr.driver_registered},
        {"installKind", svr.install_kind},
    };
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!detect_results_.is_object()) {
        detect_results_ = json::object();
      }
      detect_results_["steamvrInfo"] = detect_payload;
      (void)settings_store_->SaveDetectResults(detect_results_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({detect_payload}));
    }
    return {true,
            {{"ok", ok}, {"message", message}, {"registered", svr.driver_registered}},
            ""};
  }

  if (channel == "linux:uninstall-steamvr-driver") {
    vr::SteamVrDiscoveryOptions opts{};
    std::filesystem::path install_dir;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      opts = BuildSteamVrDiscoveryOptionsLocked();
      install_dir = ResolveSteamVrDriverInstallDirLocked(opts);
    }
    const auto res = vr::SteamVrManager::UnregisterDriver(install_dir, opts);
    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
    const json detect_payload = {
        {"installed", svr.installed},
        {"path", svr.path},
        {"driverRegistered", svr.driver_registered},
        {"installKind", svr.install_kind},
    };
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!detect_results_.is_object()) {
        detect_results_ = json::object();
      }
      detect_results_["steamvrInfo"] = detect_payload;
      (void)settings_store_->SaveDetectResults(detect_results_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({detect_payload}));
    }
    const bool ok = res.ok();
    const std::string_view desc = res.description();
    const std::string message =
        ok ? "Unregistered SteamVR driver"
           : (desc.empty() ? "Failed to unregister SteamVR driver" : std::string(desc));
    return {true,
            {{"ok", ok}, {"message", message}, {"registered", svr.driver_registered}},
            ""};
  }

  if (channel == "linux:probe-dpvr") {
    const DpVrProbeSnapshot dp =
        ProbeDpVrDisplayState(/*emit_events=*/true, /*force_emit_dp_state=*/true);
    return {true, BuildDpVrProbeJson(dp), ""};
  }

  return {false, nullptr, "Unknown linux invoke channel: " + std::string(channel)};
}

void DesktopOrchestrator::HandleSend(std::string_view channel, const json& args_array) {
  // 38 upstream telemetry channels: explicit zero-overhead no-ops.
  if (IsTelemetryChannel(channel)) {
    return;
  }

  try {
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
    bool close_modal_eligible = false;
    bool hmd_connected = false;
    bool dark_theme = false;
    int32_t hmd_conn_type = 0;
    std::string hmd_name;
    std::string saved_language = "zh-Hans-CN";
    json bones;
    ControllerPose pose;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      perf_panel = perf_panel_enabled_;
      close_modal_eligible = close_to_tray_prompt_eligible_;
      hmd_connected = hmd_connected_;
      hmd_conn_type = hmd_state_.connection_type;
      hmd_name = hmd_state_.device_name;
      saved_language = JsonStringField(settings_["general"], "language", "zh-Hans-CN");
      dark_theme = (JsonStringField(settings_["general"], "theme", "light") == "dark");
      bones = bone_settings_;
      pose = controller_pose_.left;
    }
    ServiceStatusSnapshot svc{};
    if (service_supervisor_) {
      svc = service_supervisor_->ProbeServiceStatus();
    }
    if (ui_sink_) {
      ui_sink_->OnLanguageChanged(saved_language);
      ui_sink_->OnThemeBackgroundChanged(dark_theme);
      ui_sink_->EmitIpcEvent("set-close-type-modal-state", json::array({close_modal_eligible}));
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
      ui_sink_->EmitIpcEvent("set-close-type-modal-state", json::array({false}));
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

  if (channel == "window-start-drag") {
    if (ui_sink_) {
      ui_sink_->OnWindowCommand(ShellWindowCommand::kStartWindowDrag);
    }
    return;
  }

  if (channel == "set-theme-background") {
    bool dark = false;
    if (args_array.is_array() && !args_array.empty()) {
      if (args_array[0].is_string()) {
        dark = (args_array[0].get<std::string>() == "dark");
      } else if (args_array[0].is_boolean()) {
        dark = args_array[0].get<bool>();
      }
    }
    if (ui_sink_) {
      ui_sink_->OnThemeBackgroundChanged(dark);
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
    RefreshCachedCodecSupport(/*force_refresh=*/true);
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
    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
    const json res = {
        {"installed", svr.installed},
        {"path", svr.path},
        {"driverRegistered", svr.driver_registered},
        {"installKind", svr.install_kind},
    };
    const bool running = service_supervisor_ ? service_supervisor_->CheckSteamVrRunning() : false;
    json snap;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!detect_results_.is_object()) {
        detect_results_ = json::object();
      }
      detect_results_["steamvrInfo"] = res;
      (void)settings_store_->SaveDetectResults(detect_results_);
      snap = SyncSteamVrSnapshotLocked(running);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({res}));
      ui_sink_->EmitIpcEvent("set-restart-button-state", json::array({running, snap}));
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
        custom_steamvr_path_ = chosen;
      }
      const SteamVrStatusSnapshot svr = ProbeSteamVrStatus();
      const json res = {
          {"installed", true},
          {"path", chosen_str},
          {"driverRegistered", svr.driver_registered},
          {"installKind", svr.installed ? svr.install_kind : std::string("custom")},
      };
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!detect_results_.is_object()) {
          detect_results_ = json::object();
        }
        detect_results_["steamvrInfo"] = res;
        (void)settings_store_->SaveDetectResults(detect_results_);
      }
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("steamvr-path-selected", json::array({chosen_str}));
        ui_sink_->EmitIpcEvent("steamvr-detect-finished", json::array({res}));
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
    const json cmd = {{"command", "start_connecting"},
                      {"action", "start_connecting"},
                      {"ready", true}};
    SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", SafeJsonDump(cmd)}});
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
    const std::string target_token =
        (args_array.is_array() && args_array.size() >= 2 && args_array[1].is_string())
            ? args_array[1].get<std::string>()
            : std::string{};
    std::optional<PendingConnectRequest> pending;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pending_wireless_confirm_.has_value()) {
        return;
      }
      if (!target_token.empty() && target_token != pending_wireless_confirm_->request_id &&
          target_token != pending_wireless_confirm_->confirm_token &&
          target_token != pending_wireless_confirm_->device_id) {
        spdlog::warn("DesktopOrchestrator: ignoring mismatched wireless-connect-confirm-result "
                     "token='{}' while pending device='{}'",
                     target_token, pending_wireless_confirm_->device_id);
        return;
      }
      pending = pending_wireless_confirm_;
      pending_wireless_confirm_.reset();
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("wireless-connect-confirm", json::array({false}));
    }
    if (allow) {
      ApproveHmdConnection(*pending, /*trust_wireless_device=*/true);
    } else {
      ReplyConnectToExternalDevice(*pending, false);
    }
    return;
  }

  if (channel == "save-discovery-mode") {
    if (args_array.is_array() && !args_array.empty() && args_array[0].is_string()) {
      const std::string mode = args_array[0].get<std::string>();
      if (mode == "public" || mode == "private") {
        json connect_wire;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          discovery_mode_ = mode;
          (void)settings_store_->SaveDiscoveryMode(mode);
          connect_wire =
              SettingsStore::BuildConnectConfigWire(settings_, guest_mode_, "", discovery_mode_);
        }
        PushChangeConfig({{"connect", connect_wire}});
      }
    }
    return;
  }

  if (channel == "update-perf-panel-state" || channel == "set-perf-panel") {
    const bool enabled = args_array.is_array() && !args_array.empty() &&
                         args_array[0].is_boolean() && args_array[0].get<bool>();
    json game_wire;
    json settings_copy;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      perf_panel_enabled_ = enabled;
      settings_ = SettingsStore::ApplyMutation(settings_, "game", {"performancePanel"}, enabled);
      (void)settings_store_->SaveSettings(settings_);
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      game_wire = SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({enabled}));
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({settings_copy, logged_in, guest_mode}));
    }
    PushChangeConfig({{"game", game_wire}});
    return;
  }

  if (channel == "log-renderer-streaming-payload") {
    if (args_array.is_array() && !args_array.empty()) {
      spdlog::debug("renderer-streaming-payload: {}", SafeJsonDump(args_array));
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
    bool clipboard_changed = false;
    bool new_clipboard = false;
    bool perf_panel_changed = false;
    bool new_perf_panel = false;
    bool theme_changed = false;
    bool new_dark_theme = false;
    bool lang_changed = false;
    std::string new_language;
    bool autostart_changed = false;
    bool new_autostart = false;
    bool trusted_devices_changed = false;
    bool ft_state_changed = false;
    bool new_ft_enabled = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (args_array[0].is_object() && !args_array[0].empty()) {
        settings_ = SettingsStore::ValidateAndNormalizeSettings(args_array[0]);
      }
      settings_ = SettingsStore::ApplyMutation(settings_, section, key_path, value);
      (void)settings_store_->SaveSettings(settings_);

      if (section == "game" || section == "lab") {
        if (section == "game" && key_path.size() == 1 && key_path[0] == "performancePanel") {
          perf_panel_enabled_ = JsonBoolField(settings_["game"], "performancePanel", false);
          perf_panel_changed = true;
          new_perf_panel = perf_panel_enabled_;
        }
        change_payload["game"] =
            SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
      } else if (section == "desktop") {
        change_payload["desktop"] = SettingsStore::BuildDesktopConfigWire(settings_);
        clipboard_changed = true;
        new_clipboard = JsonBoolField(settings_["desktop"], "clipboard", false);
        if (key_path.size() == 1 && key_path[0] == "privacyMode") {
          privacy_changed = true;
          new_privacy = JsonBoolField(settings_["desktop"], "privacyMode", false);
          privacy_mode_active_ = new_privacy;
        }
      } else if (section == "audio") {
        change_payload["audio"] = SettingsStore::BuildAudioConfigWire(settings_);
      } else if (section == "general") {
        change_payload["connect"] =
            SettingsStore::BuildConnectConfigWire(settings_, guest_mode_, "", discovery_mode_);
        if (key_path.size() == 1 &&
            (key_path[0] == "loginItem" || key_path[0] == "launchOnStartup") &&
            value.is_boolean()) {
          autostart_changed = true;
          new_autostart = value.get<bool>();
        } else if (key_path.size() == 1 && key_path[0] == "theme") {
          theme_changed = true;
          new_dark_theme = (JsonStringField(settings_["general"], "theme", "light") == "dark");
        } else if (key_path.size() == 1 && key_path[0] == "language") {
          lang_changed = true;
          new_language = JsonStringField(settings_["general"], "language", "zh-Hans-CN");
        } else if (key_path.size() == 1 && key_path[0] == "trustedDevices") {
          trusted_devices_changed = true;
        }
      } else if (section == "linux") {
        change_payload["linux"] = SettingsStore::BuildLinuxConfigWire(settings_);
        if (key_path.size() == 1 && key_path[0] == "vrcftOscEnabled") {
          ft_state_changed = true;
          new_ft_enabled = ComputeFaceTrackingEnabledLocked();
        }
      }
    }
    if (autostart_changed) {
      ApplyAutostartDesktopEntry(new_autostart);
    }
    if (trusted_devices_changed) {
      EmitDiscoveredDevicesUpdate();
    }
    if (ft_state_changed && ui_sink_) {
      ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({new_ft_enabled}));
    }
    if (clipboard_changed && core_adapter_) {
      core_adapter_->SetClipboardSyncEnabled(new_clipboard);
    }
    if (theme_changed && ui_sink_) {
      ui_sink_->OnThemeBackgroundChanged(new_dark_theme);
    }
    if (lang_changed && ui_sink_) {
      ui_sink_->OnLanguageChanged(new_language);
    }
    if (perf_panel_changed && ui_sink_) {
      ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({new_perf_panel}));
    }
    if (privacy_changed) {
      const bool applied = ApplyPrivacyToPhysicalDisplays(new_privacy);
      if (new_privacy && !applied) {
        json reverted_settings;
        bool logged_in = false;
        bool guest_mode = true;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          privacy_mode_active_ = false;
          settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, false);
          (void)settings_store_->SaveSettings(settings_);
          change_payload["desktop"] = SettingsStore::BuildDesktopConfigWire(settings_);
          reverted_settings = settings_;
          logged_in = logged_in_;
          guest_mode = guest_mode_;
        }
        if (ui_sink_) {
          ui_sink_->EmitIpcEvent("set-settings-state",
                                 json::array({reverted_settings, logged_in, guest_mode}));
        }
      }
    }
    if (!change_payload.empty()) {
      PushChangeConfig(change_payload);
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
    bool perf_panel = false;
    bool clipboard_enabled = false;
    bool dark_theme = false;
    std::string language = "zh-Hans-CN";
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_ = SettingsStore::ValidateAndNormalizeSettings(args_array[0]);
      (void)settings_store_->SaveSettings(settings_);
      perf_panel_enabled_ = JsonBoolField(settings_["game"], "performancePanel", false);
      perf_panel = perf_panel_enabled_;
      clipboard_enabled = JsonBoolField(settings_["desktop"], "clipboard", false);
      dark_theme = (JsonStringField(settings_["general"], "theme", "light") == "dark");
      language = JsonStringField(settings_["general"], "language", "zh-Hans-CN");
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      change_payload = {
          {"game", SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_)},
          {"desktop", SettingsStore::BuildDesktopConfigWire(settings_)},
          {"audio", SettingsStore::BuildAudioConfigWire(settings_)},
          {"connect",
           SettingsStore::BuildConnectConfigWire(settings_, guest_mode_, "", discovery_mode_)},
          {"linux", SettingsStore::BuildLinuxConfigWire(settings_)},
      };
    }
    if (core_adapter_) {
      core_adapter_->SetClipboardSyncEnabled(clipboard_enabled);
    }
    PushChangeConfig(change_payload);
    if (ui_sink_) {
      ui_sink_->OnLanguageChanged(language);
      ui_sink_->OnThemeBackgroundChanged(dark_theme);
      ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({perf_panel}));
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
        const std::string normalized_lang =
            JsonStringField(settings_copy["general"], "language", "zh-Hans-CN");
        ui_sink_->OnLanguageChanged(normalized_lang);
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
    {
      std::lock_guard<std::mutex> lock(mutex_);
      settings_ = SettingsStore::ApplyMutation(settings_, "general", {"loginItem"}, enabled);
      (void)settings_store_->SaveSettings(settings_);
    }
    ApplyAutostartDesktopEntry(enabled);
    return;
  }

  if (channel == "restart-steamvr") {
    json snap;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snap = BuildCurrentSteamVrConfigSnapshotLocked();
      steamvr_launch_config_ = snap;
      steamvr_was_running_ = true;
    }
    const json cmd = {{"command", "restart_steamvr"}, {"action", "restart_steamvr"}};
    SendJsonEventThroughQueue("DynamicCommandEvent", {{"command", SafeJsonDump(cmd)}});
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
                                           SafeJsonDump(args_array[0], 2) + "\n");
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
      auto poses_equal = [](const ControllerPose& a, const ControllerPose& b) noexcept {
        constexpr double kEps = 1e-4;
        return std::abs(a.x - b.x) <= kEps && std::abs(a.y - b.y) <= kEps &&
               std::abs(a.z - b.z) <= kEps && std::abs(a.pitch - b.pitch) <= kEps &&
               std::abs(a.yaw - b.yaw) <= kEps && std::abs(a.roll - b.roll) <= kEps;
      };
      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!poses_equal(controller_pose_.left, pose) ||
            !poses_equal(controller_pose_.right, pose)) {
          controller_pose_.left = pose;
          controller_pose_.right = pose;
          (void)settings_store_->SaveControllerPose("default", controller_pose_);
          changed = true;
        }
      }
      if (!changed) {
        return;
      }
      const json canonical = {
          {"x", pose.x},         {"y", pose.y},     {"z", pose.z},
          {"pitch", pose.pitch}, {"yaw", pose.yaw}, {"roll", pose.roll},
      };
      PushChangeConfig(
          {{"game", {{"controllerOffset", {{"left", canonical}, {"right", canonical}}}}}});
      if (ui_sink_) {
        ui_sink_->EmitIpcEvent("update-controller-pose", json::array({canonical}));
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
  } catch (const json::exception& ex) {
    spdlog::warn("DesktopOrchestrator: JSON exception in HandleSend('{}'): {}", channel,
                 ex.what());
  }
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
  bool clipboard_enabled = false;
  std::string discovery_mode = "public";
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
    clipboard_enabled = JsonBoolField(settings_["desktop"], "clipboard", false);
    discovery_mode = discovery_mode_;
    gpu_model = cached_gpu_model_;
    cpu_model = cached_cpu_model_;
  }

  if (core_adapter_) {
    core_adapter_->SetClipboardSyncEnabled(clipboard_enabled);
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-service-state",
                           json::array({{{"serviceStatus", 0},
                                         {"serviceUpdateRequired", false}}}));
  }

  const auto vds = settings_store_->LoadVirtualDisplays("0");
  const int32_t mem_gb = service_supervisor_ ? service_supervisor_->GetTotalMemoryGb() : 16;
  const json init_evt = SettingsStore::BuildInitializeInfoEvent(
      settings_copy, bones_copy, vds, guest_mode, "", "Linux", cpu_model, mem_gb, gpu_model,
      discovery_mode);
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
    const std::string usb_spd = JsonStringField(req, "usb_speed", "");
    const std::string wifi_freq = JsonStringField(req, "wireless_frequency", "");
    if (!usb_spd.empty() || !wifi_freq.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!hmd_state_.device_id.empty()) {
        auto it = discovered_devices_.find(hmd_state_.device_id);
        if (it != discovered_devices_.end()) {
          if (!usb_spd.empty()) it->second.usb_speed = usb_spd;
          if (!wifi_freq.empty()) it->second.band = wifi_freq;
        }
      }
    }
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("update-desktop-streaming-hmd-event", json::array({req}));
    }
  } else if (event_type == "UpdateExternalDeviceListEvent") {
    HandleUpdateExternalDeviceListEvent(req);
  } else if (event_type == "UpdateDeviceStateEvent") {
    HandleUpdateDeviceStateEvent(req);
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
  } else if (event_type == "ToggleVirtualKeyboardEvent") {
    const int32_t vk_state = JsonIntField(req, "state", 0);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      virtual_keyboard_state_ = vk_state;
    }
    spdlog::info("DesktopOrchestrator: ToggleVirtualKeyboardEvent state={}", vk_state);
  } else if (event_type == "UsbFaultEvent" || event_type == "ServiceDiscoveryTrack") {
    spdlog::debug("DesktopOrchestrator: received {} payload={}", event_type, SafeJsonDump(req));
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
    batch = virtual_display_queue_.OnAddCompleted(SafeJsonDump(resp), ok, last_tick_ms_);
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
  bool clipboard_enabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    clipboard_enabled = JsonBoolField(settings_["desktop"], "clipboard", false);
  }
  if (!clipboard_enabled) {
    spdlog::trace("DesktopOrchestrator: ignoring clipboard update while desktop.clipboard=false");
    return;
  }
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
  const std::string dumped = SafeJsonDump(payload);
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
  pending.raw_request_json = SafeJsonDump(req);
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

  bool reject_busy = false;
  bool version_mismatch = false;
  bool needs_confirm = false;
  bool auto_approved_trusted = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (hmd_connected_ || pending_wireless_confirm_.has_value()) {
      reject_busy = true;
    } else if (!pending.app_version_name.empty() &&
               !IsAppVersionCompatible(config_.app_version, pending.app_version_name)) {
      version_mismatch = true;
    } else {
      const bool confirm_setting =
          JsonBoolField(settings_["general"], "confirmWirelessConnect", true);
      const bool is_wired = (pending.connection_type == 3 || pending.connection_type == 4);
      if (guest_mode_ && confirm_setting && !is_wired) {
        if (IsTrustedDeviceLocked(pending.device_id)) {
          auto_approved_trusted = true;
        } else {
          pending.confirm_token =
              !pending.request_id.empty()
                  ? pending.request_id
                  : ("confirm-" + std::to_string(++next_confirm_request_seq_));
          needs_confirm = true;
          pending.deadline_ms = last_tick_ms_ + kWirelessConfirmTimeoutMs;
          pending_wireless_confirm_ = pending;
        }
      }
    }
  }

  if (reject_busy) {
    spdlog::warn("DesktopOrchestrator: rejecting ConnectToExternalDeviceRequest from '{}' "
                 "while session or confirmation prompt is active",
                 pending.device_id);
    ReplyConnectToExternalDevice(pending, false);
    return;
  }

  if (version_mismatch) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("app-version-mismatch", json::array());
    }
    ReplyConnectToExternalDevice(pending, false);
    return;
  }

  if (needs_confirm) {
    if (ui_sink_) {
      ui_sink_->EmitIpcEvent("wireless-connect-confirm",
                             json::array({true, pending.device_name}));
    }
    return;
  }

  if (auto_approved_trusted) {
    spdlog::info("DesktopOrchestrator: auto-approving trusted wireless device '{}'",
                 pending.device_id);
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
      ok = ApplyPrivacyToPhysicalDisplays(enabled);
    }
  }
  const bool effective = enabled && ok;
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    privacy_mode_active_ = effective;
    settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, effective);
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
                             {"privacy_mode", effective ? privacy_mode : 0}});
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
  spdlog::info("DesktopOrchestrator: StartDisplayStreamingRequest raw={}",
               TruncateForLog(SafeJsonDump(req)));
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

  bool refreshed_displays = false;
  auto lookup_display = [&](uint64_t display_id) -> DisplayGeometry {
    DisplayGeometry geom{};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      geom = LookupDisplayGeometry(cached_displays_, display_id);
    }
    if (!geom.found && !refreshed_displays && core_adapter_ && display_id != 0) {
      refreshed_displays = true;
      const auto displays = core_adapter_->GetCaptureObjectList();
      if (!displays.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_displays_ = displays;
        geom = LookupDisplayGeometry(cached_displays_, display_id);
      }
    }
    return geom;
  };

  json params_out = json::array();
  bool any_ok = false;
  for (const auto& p : params_in) {
    if (!p.is_object()) {
      continue;
    }
    const uint64_t display_id = JsonUint64Field(p, "display_id", 0);
    const json& res_obj =
        (p.contains("resolution") && p["resolution"].is_object()) ? p["resolution"] : p;
    double req_w = JsonDoubleField(res_obj, "width", 0.0);
    double req_h = JsonDoubleField(res_obj, "height", 0.0);
    double scale = JsonDoubleField(res_obj, "scale", 1.0);
    if (p.contains("capture_resolution") && p["capture_resolution"].is_object()) {
      const double cap_res_w = JsonDoubleField(p["capture_resolution"], "width", 0.0);
      const double cap_res_h = JsonDoubleField(p["capture_resolution"], "height", 0.0);
      if (cap_res_w > 0.0 && cap_res_h > 0.0 &&
          (req_w <= 0.0 || req_h <= 0.0 || cap_res_w < req_w || cap_res_h < req_h)) {
        req_w = cap_res_w;
        req_h = cap_res_h;
        scale = JsonDoubleField(p["capture_resolution"], "scale", scale);
      }
    }
    const DisplayGeometry geom = lookup_display(display_id);
    const ClampedResolution clamped =
        ClampDesktopStreamResolution(req_w, req_h, geom.width, geom.height);
    const double cap_w = static_cast<double>(clamped.width);
    const double cap_h = static_cast<double>(clamped.height);

    const int32_t raw_fps = JsonIntField(p, "frame_rate", 60);
    const int32_t cap_fps = NormalizeStreamFps(raw_fps);
    const int32_t bitrate = JsonIntField(p, "bitrate_kbps", 0);
    const int32_t rot =
        p.contains("rotation_clockwise_degree")
            ? JsonIntField(p, "rotation_clockwise_degree", geom.rotate_deg)
            : geom.rotate_deg;

    spdlog::info(
        "DesktopOrchestrator: StartDisplayStreamingRequest request_id={} display_id={} "
        "req={}x{}@{} clamped={}x{}@{} phys={}x{}",
        request_id, display_id, SafeLogDim(req_w), SafeLogDim(req_h), raw_fps, clamped.width,
        clamped.height, cap_fps, SafeLogDim(geom.width), SafeLogDim(geom.height));

    bool ok = false;
    if (core_adapter_ && display_id != 0) {
      ok = core_adapter_->StartCapture(display_id, cap_w, cap_h, cap_fps);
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

    spdlog::info(
        "DesktopOrchestrator: StartDisplayStreamingResponse request_id={} display_id={} "
        "req={}x{}@{} clamped={}x{}@{} phys={}x{} capture_ok={}",
        request_id, display_id, SafeLogDim(req_w), SafeLogDim(req_h), raw_fps, clamped.width,
        clamped.height, cap_fps, SafeLogDim(geom.width), SafeLogDim(geom.height), ok);

    const json res_json = {{"width", cap_w}, {"height", cap_h}, {"scale", scale}};
    params_out.push_back({
        {"display_id", std::to_string(display_id)},
        {"resolution", res_json},
        {"capture_resolution", res_json},
        {"frame_rate", cap_fps},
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
  const int32_t fps = NormalizeStreamFps(JsonIntField(req, "frame_rate", 60));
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
  spdlog::info("DesktopOrchestrator: ChangeDisplayStreamingParamRequest raw={}",
               TruncateForLog(SafeJsonDump(req)));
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

  bool refreshed_displays = false;
  auto lookup_display = [&](uint64_t display_id) -> DisplayGeometry {
    DisplayGeometry geom{};
    {
      std::lock_guard<std::mutex> lock(mutex_);
      geom = LookupDisplayGeometry(cached_displays_, display_id);
    }
    if (!geom.found && !refreshed_displays && core_adapter_ && display_id != 0) {
      refreshed_displays = true;
      const auto displays = core_adapter_->GetCaptureObjectList();
      if (!displays.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_displays_ = displays;
        geom = LookupDisplayGeometry(cached_displays_, display_id);
      }
    }
    return geom;
  };

  json params_out = json::array();
  bool any_ok = false;
  for (const auto& p : params_in) {
    if (!p.is_object()) {
      continue;
    }
    const uint64_t display_id = JsonUint64Field(p, "display_id", 0);
    const json& res_obj =
        (p.contains("resolution") && p["resolution"].is_object()) ? p["resolution"] : p;
    double req_w = JsonDoubleField(res_obj, "width", 0.0);
    double req_h = JsonDoubleField(res_obj, "height", 0.0);
    double scale = JsonDoubleField(res_obj, "scale", 1.0);
    if (p.contains("capture_resolution") && p["capture_resolution"].is_object()) {
      const double cap_res_w = JsonDoubleField(p["capture_resolution"], "width", 0.0);
      const double cap_res_h = JsonDoubleField(p["capture_resolution"], "height", 0.0);
      if (cap_res_w > 0.0 && cap_res_h > 0.0 &&
          (req_w <= 0.0 || req_h <= 0.0 || cap_res_w < req_w || cap_res_h < req_h)) {
        req_w = cap_res_w;
        req_h = cap_res_h;
        scale = JsonDoubleField(p["capture_resolution"], "scale", scale);
      }
    }
    const DisplayGeometry geom = lookup_display(display_id);
    const ClampedResolution clamped =
        ClampDesktopStreamResolution(req_w, req_h, geom.width, geom.height);
    const double cap_w = static_cast<double>(clamped.width);
    const double cap_h = static_cast<double>(clamped.height);

    const int32_t raw_fps = JsonIntField(p, "frame_rate", 60);
    const int32_t cap_fps = NormalizeStreamFps(raw_fps);
    const int32_t bitrate = JsonIntField(p, "bitrate_kbps", 0);
    const int32_t rot =
        p.contains("rotation_clockwise_degree")
            ? JsonIntField(p, "rotation_clockwise_degree", geom.rotate_deg)
            : geom.rotate_deg;

    spdlog::info(
        "DesktopOrchestrator: ChangeDisplayStreamingParamRequest request_id={} display_id={} "
        "req={}x{}@{} clamped={}x{}@{} phys={}x{}",
        request_id, display_id, SafeLogDim(req_w), SafeLogDim(req_h), raw_fps, clamped.width,
        clamped.height, cap_fps, SafeLogDim(geom.width), SafeLogDim(geom.height));

    bool ok = false;
    if (core_adapter_ && display_id != 0) {
      ok = core_adapter_->StartCapture(display_id, cap_w, cap_h, cap_fps);
    }
    any_ok = any_ok || ok;

    spdlog::info(
        "DesktopOrchestrator: ChangeDisplayStreamingParamResponse request_id={} display_id={} "
        "req={}x{}@{} clamped={}x{}@{} phys={}x{} capture_ok={}",
        request_id, display_id, SafeLogDim(req_w), SafeLogDim(req_h), raw_fps, clamped.width,
        clamped.height, cap_fps, SafeLogDim(geom.width), SafeLogDim(geom.height), ok);

    const json res_json = {{"width", cap_w}, {"height", cap_h}, {"scale", scale}};
    params_out.push_back({
        {"display_id", std::to_string(display_id)},
        {"resolution", res_json},
        {"capture_resolution", res_json},
        {"frame_rate", cap_fps},
        {"bitrate_kbps", bitrate},
        {"reason", MakeProtoResult(ok)},
        {"rotation_clockwise_degree", rot},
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
      if (dev_type == "kDeviceTypeHead") {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!hmd_state_.device_id.empty()) {
        auto it = discovered_devices_.find(hmd_state_.device_id);
        if (it != discovered_devices_.end()) {
          it->second.battery_pct = pct;
        }
      }
    }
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
    if (dev_type == "kDeviceTypeHead") {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!hmd_state_.device_id.empty()) {
        auto it = discovered_devices_.find(hmd_state_.device_id);
        if (it != discovered_devices_.end()) {
          it->second.battery_pct = pct;
        }
      }
    }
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
      const int32_t v = JsonIntField(req, "steamvr_state", 0);
      running = (v == 2 || v == 3);
    }
  } else {
    running = JsonBoolField(req, "running", JsonBoolField(req, "steamvr_running", false));
  }
  json snap;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    snap = SyncSteamVrSnapshotLocked(running);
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
  bool clipboard_changed = false;
  bool new_clipboard = false;
  bool privacy_changed = false;
  bool new_privacy = false;
  bool perf_panel_changed = false;
  bool new_perf_panel = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (contents.contains("desktop") && contents["desktop"].is_object()) {
      const json& d = contents["desktop"];
      if (d.contains("clipboard") && d["clipboard"].is_boolean()) {
        new_clipboard = d["clipboard"].get<bool>();
        clipboard_changed = true;
        settings_ =
            SettingsStore::ApplyMutation(settings_, "desktop", {"clipboard"}, new_clipboard);
        changed = true;
      }
      if (d.contains("privacyMode") && d["privacyMode"].is_boolean()) {
        new_privacy = d["privacyMode"].get<bool>();
        privacy_changed = true;
        settings_ =
            SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, new_privacy);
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
        new_perf_panel = g["performancePanel"].get<bool>();
        perf_panel_enabled_ = new_perf_panel;
        perf_panel_changed = true;
        settings_ = SettingsStore::ApplyMutation(settings_, "game", {"performancePanel"},
                                                 new_perf_panel);
        changed = true;
      }
    }
    if (changed) {
      (void)settings_store_->SaveSettings(settings_);
    }
    settings_copy = settings_;
    logged_in = logged_in_;
    guest_mode = guest_mode_;
  }
  if (clipboard_changed && core_adapter_) {
    core_adapter_->SetClipboardSyncEnabled(new_clipboard);
  }
  if (privacy_changed) {
    const bool applied = ApplyPrivacyToPhysicalDisplays(new_privacy);
    std::lock_guard<std::mutex> lock(mutex_);
    if (new_privacy) {
      if (applied) {
        privacy_mode_active_ = true;
      } else {
        privacy_mode_active_ = false;
        settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, false);
        (void)settings_store_->SaveSettings(settings_);
        settings_copy = settings_;
      }
    } else {
      privacy_mode_active_ = false;
    }
  }
  if (perf_panel_changed && ui_sink_) {
    ui_sink_->EmitIpcEvent("set-perf-panel-state", json::array({new_perf_panel}));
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
  const std::string host = JsonStringField(req, "host", "");
  const int32_t port = JsonIntField(req, "port", 0);
  if (port > 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_detect_port_ = port;
  }
  spdlog::info("DesktopOrchestrator: ManualDetectInfoEvent host={} port={}", host, port);
}

void DesktopOrchestrator::HandleUpdateExternalDeviceListEvent(const json& req) {
  if (!req.contains("device_list") || !req["device_list"].is_array()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& item : req["device_list"]) {
      if (!item.is_object()) {
        continue;
      }
      const json& dev =
          (item.contains("device_info") && item["device_info"].is_object()) ? item["device_info"]
                                                                            : item;
      const std::string dev_id = JsonStringField(dev, "device_id", "");
      if (dev_id.empty()) {
        continue;
      }
      const int32_t op = ParseListOperationType(item, "operation_type", 1);
      if (op == 2) {
        discovered_devices_.erase(dev_id);
        continue;
      }
      auto& entry = UpsertDiscoveredDeviceLocked(dev_id);
      entry.id = dev_id;
      const std::string dev_name = JsonStringField(dev, "device_name", "");
      if (!dev_name.empty()) {
        entry.name = dev_name;
      } else if (entry.name.empty()) {
        entry.name = "PICO Headset";
      }
      const std::string model = JsonStringField(dev, "device_os_type", "");
      if (!model.empty()) {
        entry.model = model;
      } else if (entry.model.empty()) {
        entry.model = "SPARROW";
      }
      const int32_t conn_type = ParseConnectionType(item, "connection_type", 0);
      if (conn_type == 3) {
        entry.transport = "usb";
      } else if (conn_type != 0 || entry.transport.empty()) {
        entry.transport = "wifi";
      }
      const std::string detail = JsonStringField(item, "connection_detail", "");
      if (!detail.empty()) {
        entry.address = detail;
      } else if (entry.address.empty() || entry.address == "LAN" || entry.address == "USB") {
        entry.address = (entry.transport == "usb") ? "USB" : "LAN";
      }
      if (item.contains("app_info") && item["app_info"].is_object()) {
        const std::string ver = JsonStringField(item["app_info"], "app_version_name", "");
        if (!ver.empty()) {
          entry.app_version = ver;
        }
      }
      if (entry.app_version.empty()) {
        entry.app_version = config_.app_version;
      }
      const int32_t state = ParseConnectStateType(item, "state_type", entry.state_type);
      entry.state_type = state;
      entry.paired = (state == 3) || JsonBoolField(item, "access_permission", entry.paired);
    }
  }
  EmitDiscoveredDevicesUpdate();
}

void DesktopOrchestrator::HandleUpdateDeviceStateEvent(const json& req) {
  const json empty_obj = json::object();
  const json& hmd_dev =
      (req.contains("hmd_device_info") && req["hmd_device_info"].is_object())
          ? req["hmd_device_info"]
          : empty_obj;
  const std::string dev_id = JsonStringField(hmd_dev, "device_id", "");
  const std::string dev_name = JsonStringField(hmd_dev, "device_name", "");
  const std::string dev_os = JsonStringField(hmd_dev, "device_os_type", "");
  const std::string dev_ver = JsonStringField(hmd_dev, "device_version", "");
  const int32_t conn_type = ParseConnectionType(req, "connection_type", 0);
  const int32_t state = ParseConnectStateType(req, "state_type", 0);

  bool emit_connected = false;
  bool emit_disconnected = false;
  bool ft_enabled = false;
  bool dpvr_enabled = false;
  std::string ui_dev_name;
  int32_t ui_conn_type = conn_type;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!dev_id.empty()) {
      auto& entry = UpsertDiscoveredDeviceLocked(dev_id);
      entry.id = dev_id;
      if (!dev_name.empty()) {
        entry.name = dev_name;
      } else if (entry.name.empty()) {
        entry.name = "PICO Headset";
      }
      if (!dev_os.empty()) {
        entry.model = dev_os;
      } else if (entry.model.empty()) {
        entry.model = "SPARROW";
      }
      if (conn_type == 3) {
        entry.transport = "usb";
        entry.address = "USB";
      } else if (conn_type != 0) {
        entry.transport = "wifi";
        if (entry.address.empty() || entry.address == "USB") {
          entry.address = "LAN";
        }
      }
      if (entry.app_version.empty()) {
        entry.app_version = config_.app_version;
      }
      entry.state_type = state;
      entry.paired = (state == 3);
    }

    if (state == 3 && !hmd_connected_) {
      hmd_connected_ = true;
      hmd_state_.connection_type = (conn_type != 0) ? conn_type : 2;
      if (!dev_id.empty()) hmd_state_.device_id = dev_id;
      hmd_state_.device_name = dev_name.empty() ? "PICO Headset" : dev_name;
      if (!dev_os.empty()) hmd_state_.device_platform = dev_os;
      if (!dev_ver.empty()) hmd_state_.device_version = dev_ver;
      ft_enabled = ComputeFaceTrackingEnabledLocked();
      dpvr_enabled = (hmd_state_.connection_type == 4);
      ui_dev_name = hmd_state_.device_name;
      ui_conn_type = hmd_state_.connection_type;
      emit_connected = true;
    } else if (state == 1 && hmd_connected_ &&
               (dev_id.empty() || hmd_state_.device_id.empty() ||
                dev_id == hmd_state_.device_id)) {
      emit_disconnected = true;
    }
  }

  if (emit_connected && ui_sink_) {
    ui_sink_->EmitIpcEvent("hmd-connect", json::array({ui_conn_type, ui_dev_name}));
    ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({ft_enabled}));
    ui_sink_->EmitIpcEvent("set-dpvr-settings-enabled", json::array({dpvr_enabled}));
    ui_sink_->EmitIpcEvent("set-device-name-state", json::array({ui_dev_name}));
    ui_sink_->OnTrayStateChanged(true, ui_conn_type == 3, ui_dev_name);
  } else if (emit_disconnected) {
    RunDisconnectCleanup();
  }
  EmitDiscoveredDevicesUpdate();
}

bool DesktopOrchestrator::IsTrustedDeviceLocked(std::string_view device_id) const {
  const std::string trimmed = TrimAscii(device_id);
  if (trimmed.empty() || trimmed == "pico-hmd") {
    return false;
  }
  if (!settings_.is_object() || !settings_.contains("general") ||
      !settings_["general"].is_object() || !settings_["general"].contains("trustedDevices") ||
      !settings_["general"]["trustedDevices"].is_array()) {
    return false;
  }
  for (const auto& item : settings_["general"]["trustedDevices"]) {
    if (item.is_string() && item.get<std::string>() == trimmed) {
      return true;
    }
  }
  return false;
}

bool DesktopOrchestrator::TrustDeviceLocked(std::string_view device_id) {
  const std::string trimmed = TrimAscii(device_id);
  if (trimmed.empty() || trimmed == "pico-hmd" || IsTrustedDeviceLocked(trimmed)) {
    return false;
  }
  json trusted = (settings_.contains("general") && settings_["general"].is_object() &&
                  settings_["general"].contains("trustedDevices") &&
                  settings_["general"]["trustedDevices"].is_array())
                     ? settings_["general"]["trustedDevices"]
                     : json::array();
  trusted.push_back(trimmed);
  settings_ = SettingsStore::ApplyMutation(settings_, "general", {"trustedDevices"}, trusted);
  if (settings_store_) {
    (void)settings_store_->SaveSettings(settings_);
  }
  return true;
}

void DesktopOrchestrator::ApproveHmdConnection(const PendingConnectRequest& req,
                                               bool trust_wireless_device) {
  ReplyConnectToExternalDevice(req, true);

  json change_payload;
  json trusted_settings_copy;
  bool emit_trusted_settings = false;
  bool trusted_logged_in = false;
  bool trusted_guest_mode = true;
  bool ft_enabled = false;
  bool dpvr_enabled = false;
  bool want_privacy = false;
  bool clipboard_enabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool is_wired = (req.connection_type == 3 || req.connection_type == 4);
    if (trust_wireless_device && !is_wired && TrustDeviceLocked(req.device_id)) {
      emit_trusted_settings = true;
      trusted_settings_copy = settings_;
      trusted_logged_in = logged_in_;
      trusted_guest_mode = guest_mode_;
    }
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

    if (!req.device_id.empty()) {
      auto& entry = UpsertDiscoveredDeviceLocked(req.device_id);
      entry.id = req.device_id;
      entry.name = req.device_name.empty() ? "PICO Headset" : req.device_name;
      entry.model = req.device_platform.empty() ? "SPARROW" : req.device_platform;
      entry.transport = (req.connection_type == 3) ? "usb" : "wifi";
      entry.address = (req.connection_type == 3)
                          ? "USB"
                          : (req.peer_addr.empty() ? "LAN" : req.peer_addr);
      entry.app_version =
          req.app_version_name.empty() ? config_.app_version : req.app_version_name;
      entry.paired = true;
      entry.state_type = 3;
    }

    ft_enabled = ComputeFaceTrackingEnabledLocked();
    dpvr_enabled = (req.connection_type == 4);
    want_privacy = JsonBoolField(settings_["desktop"], "privacyMode", false);
    clipboard_enabled = JsonBoolField(settings_["desktop"], "clipboard", false);
    json game_cfg = SettingsStore::BuildGameConfigWire(settings_, perf_panel_enabled_);
    game_cfg["bodyTracker"] = SettingsStore::BuildBodyTrackerWire(bone_settings_);
    change_payload = {
        {"game", std::move(game_cfg)},
        {"desktop", SettingsStore::BuildDesktopConfigWire(settings_)},
        {"audio", SettingsStore::BuildAudioConfigWire(settings_)},
    };
  }

  if (core_adapter_) {
    core_adapter_->SetClipboardSyncEnabled(clipboard_enabled);
  }
  if (want_privacy) {
    const bool applied = ApplyPrivacyToPhysicalDisplays(true);
    json reverted_settings;
    bool logged_in = false;
    bool guest_mode = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (applied) {
        privacy_mode_active_ = true;
      } else {
        privacy_mode_active_ = false;
        settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, false);
        (void)settings_store_->SaveSettings(settings_);
        change_payload["desktop"] = SettingsStore::BuildDesktopConfigWire(settings_);
        reverted_settings = settings_;
        logged_in = logged_in_;
        guest_mode = guest_mode_;
      }
    }
    if (!applied && ui_sink_) {
      ui_sink_->EmitIpcEvent("set-settings-state",
                             json::array({reverted_settings, logged_in, guest_mode}));
    }
  }

  if (emit_trusted_settings && ui_sink_) {
    ui_sink_->EmitIpcEvent("set-settings-state",
                           json::array({trusted_settings_copy, trusted_logged_in,
                                        trusted_guest_mode}));
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("hmd-connect", json::array({req.connection_type, req.device_name}));
    ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({ft_enabled}));
    ui_sink_->EmitIpcEvent("set-dpvr-settings-enabled", json::array({dpvr_enabled}));
    ui_sink_->EmitIpcEvent("set-device-name-state", json::array({req.device_name}));
    ui_sink_->OnTrayStateChanged(true, req.connection_type == 3, req.device_name);
  }
  PushChangeConfig(change_payload);
  EmitDiscoveredDevicesUpdate();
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
    if (!hmd_state_.device_id.empty()) {
      auto it = discovered_devices_.find(hmd_state_.device_id);
      if (it != discovered_devices_.end()) {
        it->second.paired = false;
        it->second.state_type = 1;
      }
    }
    hmd_connected_ = false;
    streaming_active_ = false;
    steamvr_streaming_ = false;
    virtual_keyboard_state_ = 0;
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
  EmitDiscoveredDevicesUpdate();
}

void DesktopOrchestrator::RestoreDisplaysAfterSession() {
  if (core_adapter_) {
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
  bool emit_settings = false;
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    privacy_mode_active_ = false;
    if (!shutting_down_ && JsonBoolField(settings_["desktop"], "privacyMode", false)) {
      settings_ = SettingsStore::ApplyMutation(settings_, "desktop", {"privacyMode"}, false);
      if (settings_store_) {
        (void)settings_store_->SaveSettings(settings_);
      }
      settings_copy = settings_;
      logged_in = logged_in_;
      guest_mode = guest_mode_;
      emit_settings = true;
    }
  }
  if (emit_settings && ui_sink_) {
    ui_sink_->EmitIpcEvent("set-settings-state",
                           json::array({settings_copy, logged_in, guest_mode}));
  }
}

void DesktopOrchestrator::PushChangeConfig(const json& partial_config) {
  if (!partial_config.is_object() || partial_config.empty()) {
    return;
  }
  SendJsonEventThroughQueue("ChangeConfigEvent", {{"contents", SafeJsonDump(partial_config)}});
}

DesktopOrchestrator::DiscoveredDeviceEntry& DesktopOrchestrator::UpsertDiscoveredDeviceLocked(
    const std::string& dev_id) {
  if (auto it = discovered_devices_.find(dev_id); it != discovered_devices_.end()) {
    it->second.last_seen_seq = ++next_discovered_seq_;
    return it->second;
  }
  while (discovered_devices_.size() >= kMaxDiscoveredDevices) {
    auto victim = discovered_devices_.end();
    int best_tier = 4;
    uint64_t best_seq = std::numeric_limits<uint64_t>::max();
    for (auto it = discovered_devices_.begin(); it != discovered_devices_.end(); ++it) {
      const bool is_active_hmd = hmd_connected_ && (it->first == hmd_state_.device_id);
      const bool is_protected =
          is_active_hmd || it->second.state_type == 3 || it->second.paired ||
          IsTrustedDeviceLocked(it->first);
      int tier = 0;
      if (!is_protected) {
        tier = 0;
      } else if (!is_active_hmd) {
        tier = 1;
      } else {
        tier = 2;
      }
      if (tier < best_tier || (tier == best_tier && it->second.last_seen_seq < best_seq)) {
        best_tier = tier;
        best_seq = it->second.last_seen_seq;
        victim = it;
      }
    }
    if (victim == discovered_devices_.end()) {
      break;
    }
    discovered_devices_.erase(victim);
  }
  auto& entry = discovered_devices_[dev_id];
  entry.id = dev_id;
  entry.last_seen_seq = ++next_discovered_seq_;
  return entry;
}

void DesktopOrchestrator::PushConnectVerificationConfig() {
  json connect_wire;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connect_wire =
        SettingsStore::BuildConnectConfigWire(settings_, guest_mode_, "", discovery_mode_);
  }
  PushChangeConfig({{"connect", connect_wire}});
}

void DesktopOrchestrator::EmitSettingsAndCodecState() {
  RefreshCachedCodecSupport(/*force_refresh=*/false);
  json settings_copy;
  bool logged_in = false;
  bool guest_mode = true;
  bool av1 = false;
  bool hevc10 = false;
  bool ft_enabled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_copy = settings_;
    logged_in = logged_in_;
    guest_mode = guest_mode_;
    av1 = cached_av1_supported_;
    hevc10 = cached_hevc10_supported_;
    ft_enabled = ComputeFaceTrackingEnabledLocked();
  }
  if (ui_sink_) {
    ui_sink_->EmitIpcEvent("set-av1-option-state", json::array({av1}));
    ui_sink_->EmitIpcEvent("set-hevc-main10-option-state", json::array({hevc10}));
    ui_sink_->EmitIpcEvent("enable-ft-settings", json::array({ft_enabled}));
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
  (void)ProbeDpVrDisplayState(/*emit_events=*/true);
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

json DesktopOrchestrator::BuildDiscoveredDevicesJsonLocked() const {
  json devices = json::array();
  bool saw_connected = false;
  for (const auto& [id, entry] : discovered_devices_) {
    if (hmd_connected_ && id == hmd_state_.device_id) {
      saw_connected = true;
    }
    json item = {
        {"id", entry.id},
        {"name", entry.name.empty() ? "PICO Headset" : entry.name},
        {"model", entry.model.empty() ? "SPARROW" : entry.model},
        {"transport", entry.transport.empty() ? "wifi" : entry.transport},
        {"address", entry.address.empty() ? "LAN" : entry.address},
        {"appVersion", entry.app_version.empty() ? config_.app_version : entry.app_version},
        {"paired", entry.paired || IsTrustedDeviceLocked(id) ||
                       (hmd_connected_ && id == hmd_state_.device_id)},
    };
    if (!entry.usb_speed.empty()) {
      item["usbSpeed"] = entry.usb_speed;
    }
    if (!entry.band.empty()) {
      item["band"] = entry.band;
    }
    if (entry.battery_pct.has_value()) {
      item["batteryPct"] = *entry.battery_pct;
    }
    devices.push_back(std::move(item));
  }
  if (hmd_connected_ && !hmd_state_.device_id.empty() && !saw_connected) {
    const bool is_usb = (hmd_state_.connection_type == 3);
    devices.push_back({
        {"id", hmd_state_.device_id},
        {"name", hmd_state_.device_name.empty() ? "PICO Headset" : hmd_state_.device_name},
        {"model", hmd_state_.device_platform.empty() ? "SPARROW" : hmd_state_.device_platform},
        {"transport", is_usb ? "usb" : "wifi"},
        {"address",
         is_usb ? "USB" : (hmd_state_.peer_addr.empty() ? "LAN" : hmd_state_.peer_addr)},
        {"appVersion",
         hmd_state_.app_version_name.empty() ? config_.app_version
                                             : hmd_state_.app_version_name},
        {"paired", true},
    });
  }
  return devices;
}

void DesktopOrchestrator::EmitDiscoveredDevicesUpdate() {
  if (!ui_sink_) {
    return;
  }
  json devices;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    devices = BuildDiscoveredDevicesJsonLocked();
  }
  ui_sink_->EmitLinuxEvent("devices-updated", devices);
}

void DesktopOrchestrator::RefreshCachedCodecSupport(bool force_refresh) {
  std::string gpu_model;
  bool allow_sys_probe = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (codec_probe_cached_ && !force_refresh) {
      return;
    }
    gpu_model = cached_gpu_model_;
    allow_sys_probe = config_.probe_system_encoders;
  }
  capture::CodecSupportReport report{};
  if (core_adapter_) {
    report = core_adapter_->ProbeHardwareCodecs();
  }
  const bool render_node_exists = service_supervisor_
                                      ? service_supervisor_->HasDrmRenderNode()
                                      : LinuxServiceSupervisor::HasAnyDrmRenderNode();
  const auto enc = LinuxServiceSupervisor::EvaluateEncoderCapabilities(
      report, gpu_model, render_node_exists);

  bool has_sys_hw = false;
  bool sys_nvenc = false;
  bool sys_vaapi = false;
  bool sys_vulkan = false;
  bool sys_hevc10 = false;
  bool sys_av1 = false;
  if (allow_sys_probe && service_supervisor_) {
    const auto sys_encoders = service_supervisor_->ProbeSystemEncoders();
    for (const auto& cap : sys_encoders) {
      if (cap.backend == media::video::EncoderBackendType::kSoftware) {
        continue;
      }
      has_sys_hw = true;
      const bool any_codec = cap.supports_h264 || cap.supports_hevc_8bit ||
                             cap.supports_hevc_10bit || cap.supports_av1;
      if (cap.backend == media::video::EncoderBackendType::kNvenc && any_codec) {
        sys_nvenc = true;
      } else if (cap.backend == media::video::EncoderBackendType::kVaapi && any_codec) {
        sys_vaapi = true;
      } else if (cap.backend == media::video::EncoderBackendType::kVulkanVideo && any_codec) {
        sys_vulkan = true;
      }
      if (cap.supports_hevc_10bit) {
        sys_hevc10 = true;
      }
      if (cap.supports_av1) {
        sys_av1 = true;
      }
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  cached_codec_report_ = std::move(report);
  has_system_encoder_probe_ = has_sys_hw;
  if (has_sys_hw) {
    cached_nvenc_supported_ = sys_nvenc;
    cached_vaapi_supported_ = sys_vaapi;
    cached_vulkan_video_supported_ = sys_vulkan;
    cached_av1_supported_ = sys_av1;
    cached_hevc10_supported_ = sys_hevc10;
  } else {
    cached_nvenc_supported_ = enc.nvenc;
    cached_vaapi_supported_ = enc.vaapi;
    cached_vulkan_video_supported_ = enc.vulkan_video;
    cached_av1_supported_ = enc.av1;
    cached_hevc10_supported_ = enc.hevc10;
  }
  codec_probe_cached_ = true;
}

json DesktopOrchestrator::BuildCurrentSteamVrConfigSnapshotLocked() const {
  const std::string res = JsonStringField(settings_["game"], "resolution", "ultra");
  return {
      {"resolution", res},
      {"bitrate", JsonIntField(settings_["game"]["bitrate"], res, 100)},
      {"codec", JsonStringField(settings_["game"], "codec", "hevc")},
      {"bitDepth", JsonIntField(settings_["game"], "bitDepth", 8)},
  };
}

json DesktopOrchestrator::SyncSteamVrSnapshotLocked(bool running) {
  if (running) {
    if (!steamvr_was_running_ || !steamvr_launch_config_.has_value()) {
      steamvr_launch_config_ = BuildCurrentSteamVrConfigSnapshotLocked();
    }
    steamvr_was_running_ = true;
    return *steamvr_launch_config_;
  }
  steamvr_was_running_ = false;
  steamvr_launch_config_.reset();
  return BuildCurrentSteamVrConfigSnapshotLocked();
}

bool DesktopOrchestrator::ApplyPrivacyToPhysicalDisplays(bool enabled) {
  if (!core_adapter_) {
    return !enabled;
  }
  const auto displays = core_adapter_->GetCaptureObjectList();
  size_t physical_count = 0;
  size_t applied_count = 0;
  for (const auto& d : displays) {
    if (!d.dead && d.type == static_cast<int32_t>(capture::DisplayType::kPhysical)) {
      ++physical_count;
      if (core_adapter_->SetPrivacyForDisplay(d.id, enabled ? 1 : 0)) {
        ++applied_count;
      }
    }
  }
  if (!enabled) {
    return true;
  }
  return physical_count == 0 || applied_count > 0;
}

common::HardwareProfileInput DesktopOrchestrator::CollectOptimalConfigProfile() {
  common::HardwareProfileInput profile =
      service_supervisor_ ? service_supervisor_->ProbeHardwareProfile()
                          : common::HardwareProfileInput{};
  std::lock_guard<std::mutex> lock(mutex_);
  profile.hmd_usb_connected = hmd_connected_ && (hmd_state_.connection_type == 3);
  if (hmd_connected_ && !hmd_state_.device_name.empty()) {
    profile.hmd_model = hmd_state_.device_name;
  }
  return profile;
}

json DesktopOrchestrator::SerializeOptimalConfigRecommendationLocked(
    const common::HardwareProfileInput& profile,
    const common::OptimalStreamingRecommendation& rec) const {
  constexpr double kFloatDiffEpsilon = 0.005;
  const std::string target_res =
      CanonicalResolutionPresetForPixels(rec.per_eye_width, rec.resolution_preset);
  const double target_sharpen = Round2Decimals(rec.sharpen);
  const double target_desktop_sharpen = Round2Decimals(rec.desktop_sharpen);
  const double target_anti_flicker = Round2Decimals(rec.anti_flicker);

  const json& game = settings_["game"];
  const json& desktop = settings_["desktop"];
  const json& audio = settings_["audio"];

  const std::string cur_res = JsonStringField(game, "resolution", "sd");
  const std::string cur_codec = StoredCodecToCodecId(JsonStringField(game, "codec", "avc"),
                                                     JsonIntField(game, "bitDepth", 8));
  const int32_t cur_bitrate = JsonIntField(game["bitrate"], cur_res, 60);
  const bool cur_auto_bitrate = JsonBoolField(game, "autoBitrate", true);
  const int32_t cur_refresh = JsonIntField(game, "refreshRate", 72);
  const bool cur_video_buffer = JsonBoolField(game, "frameBuffer", true);
  const bool cur_super_res = JsonBoolField(game, "superResolution", false);
  const bool cur_asw = JsonBoolField(game, "asw", false);
  const double cur_sharpen =
      Round2Decimals(static_cast<double>(JsonIntField(game, "sharpenRate", 75)) / 100.0);
  const double cur_desktop_sharpen =
      Round2Decimals(static_cast<double>(JsonIntField(desktop, "sharpenRate", 0)) / 100.0);
  const double cur_anti_flicker =
      Round2Decimals(std::abs(JsonDoubleField(desktop, "mipmapBias", -0.25)));
  const int32_t cur_latency = JsonIntField(audio, "latency", 30);
  const bool cur_mic_denoise = JsonBoolField(audio, "micDenoise", true);
  const bool cur_spatial = JsonBoolField(audio, "desktopSpatialAudioEnabled", true);

  json changes = json::array();
  auto push_change = [&](const char* section, const char* key, json cur_v, json rec_v) {
    changes.push_back({{"section", section},
                       {"key", key},
                       {"currentValue", std::move(cur_v)},
                       {"recommendedValue", std::move(rec_v)}});
  };

  if (cur_res != target_res) {
    push_change("game", "resolution", cur_res, target_res);
  }
  if (cur_codec != rec.codec_id) {
    push_change("game", "codec", cur_codec, rec.codec_id);
  }
  if (cur_bitrate != rec.bitrate_mbps) {
    push_change("game", "bitrate", cur_bitrate, rec.bitrate_mbps);
  }
  if (cur_auto_bitrate != rec.auto_bitrate) {
    push_change("game", "autoBitrate", cur_auto_bitrate, rec.auto_bitrate);
  }
  if (cur_refresh != rec.refresh_rate_hz) {
    push_change("game", "refreshRate", cur_refresh, rec.refresh_rate_hz);
  }
  if (cur_video_buffer != rec.video_buffer) {
    push_change("game", "videoBuffer", cur_video_buffer, rec.video_buffer);
  }
  if (cur_super_res != rec.super_resolution) {
    push_change("game", "superResolution", cur_super_res, rec.super_resolution);
  }
  if (cur_asw != rec.asw) {
    push_change("game", "asw", cur_asw, rec.asw);
  }
  if (std::abs(cur_sharpen - target_sharpen) > kFloatDiffEpsilon) {
    push_change("game", "sharpen", cur_sharpen, target_sharpen);
  }
  if (std::abs(cur_desktop_sharpen - target_desktop_sharpen) > kFloatDiffEpsilon) {
    push_change("desktop", "desktopSharpen", cur_desktop_sharpen, target_desktop_sharpen);
  }
  if (std::abs(cur_anti_flicker - target_anti_flicker) > kFloatDiffEpsilon) {
    push_change("desktop", "antiFlicker", cur_anti_flicker, target_anti_flicker);
  }
  if (cur_latency != rec.audio_latency_ms) {
    push_change("audio", "latency", cur_latency, rec.audio_latency_ms);
  }
  if (cur_mic_denoise != rec.mic_denoise) {
    push_change("audio", "micDenoise", cur_mic_denoise, rec.mic_denoise);
  }
  if (cur_spatial != rec.desktop_spatial_audio) {
    push_change("audio", "desktopSpatialAudioEnabled", cur_spatial, rec.desktop_spatial_audio);
  }

  return {
      {"gpuTier", rec.tier_id},
      {"resolutionPreset", target_res},
      {"perEyeWidth", rec.per_eye_width},
      {"codecId", rec.codec_id},
      {"bitrateMbps", rec.bitrate_mbps},
      {"autoBitrate", rec.auto_bitrate},
      {"refreshRateHz", rec.refresh_rate_hz},
      {"videoBuffer", rec.video_buffer},
      {"superResolution", rec.super_resolution},
      {"asw", rec.asw},
      {"sharpen", target_sharpen},
      {"desktopSharpen", target_desktop_sharpen},
      {"antiFlicker", target_anti_flicker},
      {"audioLatencyMs", rec.audio_latency_ms},
      {"micDenoise", rec.mic_denoise},
      {"desktopSpatialAudio", rec.desktop_spatial_audio},
      {"transportProfile", rec.transport_profile},
      {"hardwareSummary", rec.hardware_summary},
      {"gpuName", profile.gpu_name},
      {"gpuVramMib", profile.gpu_vram_mib},
      {"cpuCores", profile.cpu_cores},
      {"ramMib", profile.ram_mib},
      {"reasonCodes", rec.reason_codes},
      {"changes", std::move(changes)},
  };
}

std::filesystem::path DesktopOrchestrator::ResolveAutostartDesktopPath() const {
  if (!config_.autostart_dir.empty()) {
    return config_.autostart_dir / "openpico-connect.desktop";
  }
  const auto default_cfg = SettingsStore::DefaultConfigDir();
  if (!config_.config_dir.empty() && config_.config_dir != default_cfg &&
      config_.config_dir.has_parent_path()) {
    return config_.config_dir.parent_path() / "autostart" / "openpico-connect.desktop";
  }
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0') {
    return std::filesystem::path(xdg) / "autostart" / "openpico-connect.desktop";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".config" / "autostart" / "openpico-connect.desktop";
  }
  return config_.config_dir / "autostart" / "openpico-connect.desktop";
}

void DesktopOrchestrator::ApplyAutostartDesktopEntry(bool enabled) const {
  const std::filesystem::path desktop_path = ResolveAutostartDesktopPath();
  std::error_code ec;
  if (!enabled) {
    const bool removed = std::filesystem::remove(desktop_path, ec);
    if (ec) {
      spdlog::warn("DesktopOrchestrator: failed to remove autostart '{}': {}",
                   desktop_path.string(), ec.message());
    } else if (removed) {
      spdlog::info("DesktopOrchestrator: removed autostart entry '{}'", desktop_path.string());
    }
    return;
  }

  std::string exec_bin = config_.executable_path.empty() ? "/usr/bin/openpico-connect"
                                                         : config_.executable_path.string();
  if (exec_bin.find(' ') != std::string::npos) {
    exec_bin = "\"" + exec_bin + "\"";
  }
  const std::string content =
      "[Desktop Entry]\n"
      "Type=Application\n"
      "Version=1.0\n"
      "Name=OpenPICOConnect\n"
      "Comment=Open-source Linux desktop and VR streaming client for PICO headsets\n"
      "Exec=" + exec_bin + " --open-as-hidden\n"
      "Icon=openpico-connect\n"
      "Terminal=false\n"
      "Categories=Utility;Network;\n"
      "X-GNOME-Autostart-enabled=true\n";
  if (SettingsStore::WriteFileAtomic(desktop_path, content)) {
    spdlog::info("DesktopOrchestrator: wrote autostart entry '{}'", desktop_path.string());
  } else {
    spdlog::warn("DesktopOrchestrator: failed to write autostart entry '{}'",
                 desktop_path.string());
  }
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
  return cached_av1_supported_;
}

bool DesktopOrchestrator::ComputeHevc10OptionEnabledLocked() const {
  return cached_hevc10_supported_;
}

bool DesktopOrchestrator::ComputeFaceTrackingEnabledLocked() const {
  const bool builtin_vrcft = !vr::VrcftParamCatalog().empty();
  const bool vrcft_osc_on =
      settings_.contains("linux") && settings_["linux"].is_object() &&
      JsonBoolField(settings_["linux"], "vrcftOscEnabled", false);
  if (builtin_vrcft && vrcft_osc_on) {
    return true;
  }
  const std::string plat = UpperAscii(hmd_state_.device_platform);
  const std::string name = UpperAscii(hmd_state_.device_name);
  if (plat.find("PRO") != std::string::npos || plat.find("ENTERPRISE") != std::string::npos ||
      plat.find("SPARROW") != std::string::npos || plat.find("SWAN") != std::string::npos ||
      name.find("PRO") != std::string::npos || name.find("ULTRA") != std::string::npos ||
      name.find("SWAN") != std::string::npos) {
    return true;
  }
  return builtin_vrcft && !hmd_connected_;
}

vr::SteamVrDiscoveryOptions DesktopOrchestrator::BuildSteamVrDiscoveryOptionsLocked() const {
  vr::SteamVrDiscoveryOptions opts = config_.steamvr_options;
  if (opts.custom_steamvr_path.empty() && !custom_steamvr_path_.empty()) {
    opts.custom_steamvr_path = custom_steamvr_path_;
  }
  return opts;
}

std::filesystem::path DesktopOrchestrator::ResolveSteamVrDriverInstallDirLocked(
    const vr::SteamVrDiscoveryOptions& opts) const {
  if (!config_.steamvr_driver_install_dir.empty()) {
    return config_.steamvr_driver_install_dir;
  }
  if (!opts.home_dir.empty()) {
    return opts.home_dir / ".local" / "share" / "openpicoconnect" / "driver_openpico_linux";
  }
  if (const char* xdg_data = std::getenv("XDG_DATA_HOME");
      xdg_data != nullptr && *xdg_data != '\0') {
    return std::filesystem::path(xdg_data) / "openpicoconnect" / "driver_openpico_linux";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
    return std::filesystem::path(home) / ".local" / "share" / "openpicoconnect" /
           "driver_openpico_linux";
  }
  return config_.config_dir / "driver_openpico_linux";
}

std::filesystem::path DesktopOrchestrator::FindSteamVrDriverSourceDirLocked() const {
  std::error_code ec;
  if (!config_.steamvr_driver_source_dir.empty()) {
    if (std::filesystem::is_directory(config_.steamvr_driver_source_dir, ec)) {
      return config_.steamvr_driver_source_dir;
    }
    return {};
  }
  std::vector<std::filesystem::path> candidates;
  if (!config_.executable_path.empty()) {
    const auto exe_dir = config_.executable_path.parent_path();
    candidates.push_back(exe_dir / "steamvr_driver");
    candidates.push_back(exe_dir.parent_path() / "share" / "openpicoconnect" / "steamvr_driver");
    candidates.push_back(exe_dir.parent_path().parent_path() / "steamvr_driver");
  }
  candidates.push_back("/usr/share/openpicoconnect/steamvr_driver");
  candidates.push_back("/usr/local/share/openpicoconnect/steamvr_driver");
  candidates.push_back("/usr/lib/openpicoconnect/steamvr_driver");
  for (const auto& dir : candidates) {
    if (std::filesystem::is_directory(dir, ec) &&
        std::filesystem::exists(dir / "driver.vrdrivermanifest", ec)) {
      return dir;
    }
  }
  return {};
}

DesktopOrchestrator::SteamVrStatusSnapshot DesktopOrchestrator::ProbeSteamVrStatus() {
  vr::SteamVrDiscoveryOptions opts{};
  std::filesystem::path install_dir;
  bool use_direct_manager = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    opts = BuildSteamVrDiscoveryOptionsLocked();
    install_dir = ResolveSteamVrDriverInstallDirLocked(opts);
    use_direct_manager = !opts.home_dir.empty() || !opts.xdg_config_home.empty() ||
                         !opts.custom_steamvr_path.empty() || !opts.openvrpaths_override.empty() ||
                         !opts.allow_env_overrides || !service_supervisor_;
  }

  SteamVrStatusSnapshot snap{};
  if (use_direct_manager) {
    const vr::SteamVrInstallation inst = vr::SteamVrManager::DiscoverInstallation(opts);
    snap.installed = inst.found;
    snap.path = inst.steamvr_root.string();
    snap.install_kind = SteamVrInstallKindToString(inst.kind);
    snap.openvrpaths_file = inst.openvrpaths_file;
    if (const auto drivers = vr::SteamVrManager::ListRegisteredDrivers(inst.openvrpaths_file);
        drivers.has_value()) {
      snap.driver_registered = HasOpenPicoDriverInList(*drivers, install_dir);
    }
    return snap;
  }

  const json probed = service_supervisor_->ProbeSteamVrDetect();
  snap.installed = JsonBoolField(probed, "installed", false);
  snap.path = JsonStringField(probed, "path", "");
  snap.driver_registered = JsonBoolField(probed, "driverRegistered", false);
  snap.install_kind = JsonStringField(probed, "installKind", snap.installed ? "native" : "none");
  return snap;
}

DesktopOrchestrator::DpVrProbeSnapshot DesktopOrchestrator::ProbeDpVrDisplayState(
    bool emit_events, bool force_emit_dp_state) {
  std::filesystem::path sysfs_override;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sysfs_override = config_.dpvr_sysfs_drm_root;
  }

  std::vector<vr::DpVrConnectorInfo> connectors;
  if (!sysfs_override.empty()) {
    vr::DpVrDiscoveryOptions dp_opts{};
    dp_opts.sysfs_drm_root = sysfs_override;
    dp_opts.allow_env_override = false;
    connectors = vr::DiscoverDpVrDisplays(dp_opts);
  } else if (service_supervisor_) {
    connectors = service_supervisor_->ProbeDpVrDisplays();
  }

  DpVrProbeSnapshot snap{};
  snap.wayland_drm_lease_compiled = vr::WaylandDrmLeaseManager::IsCompiledWithWaylandDrmLease();
  for (const auto& conn : connectors) {
    if (conn.connected && conn.is_pico_hmd) {
      snap.detected = true;
      snap.connector_name = conn.connector_name;
      snap.drm_card_path = conn.drm_card_path;
      snap.width = conn.preferred_width;
      snap.height = conn.preferred_height;
      snap.refresh_hz = conn.preferred_refresh_hz;
      if (conn.edid.has_value() && !conn.edid->monitor_name.empty()) {
        snap.display_name = conn.edid->monitor_name;
      } else if (!conn.connector_name.empty()) {
        snap.display_name = "PICO DP-VR (" + conn.connector_name + ")";
      } else {
        snap.display_name = "PICO DP-VR";
      }
      break;
    }
  }

  if (!snap.detected && core_adapter_) {
    const auto displays = core_adapter_->GetCaptureObjectList();
    if (ContainsDpDisplay(displays)) {
      snap.detected = true;
      snap.display_name = FindDpDisplayName(displays);
    }
  }

  bool dp_changed = false;
  bool dpvr_controls_enabled = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    dp_changed = (snap.detected != dp_cable_connected_);
    dp_cable_connected_ = snap.detected;
    last_dpvr_probe_ = snap;
    dpvr_controls_enabled = !streaming_active_ || (hmd_state_.connection_type == 4);
  }
  if (emit_events && ui_sink_) {
    if (dp_changed || force_emit_dp_state) {
      ui_sink_->EmitIpcEvent("update-dp-state", json::array({snap.detected}));
    }
    ui_sink_->EmitIpcEvent("set-dpvr-settings-enabled", json::array({dpvr_controls_enabled}));
  }
  return snap;
}

json DesktopOrchestrator::BuildDpVrProbeJson(const DpVrProbeSnapshot& snap) {
  return {
      {"detected", snap.detected},
      {"displayName", snap.display_name},
      {"connectorName", snap.connector_name},
      {"drmCardPath", snap.drm_card_path},
      {"width", snap.width},
      {"height", snap.height},
      {"refreshHz", snap.refresh_hz},
      {"waylandDrmLeaseCompiled", snap.wayland_drm_lease_compiled},
  };
}

}  // namespace openpico::shell
