#include "openpico/shell/settings_store.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "openpico/shell/ipc_channels.h"

namespace openpico::shell {

namespace {

std::atomic<uint64_t> g_atomic_write_seq{0};

constexpr std::array<std::string_view, 8> kResolutionTiers = {
    "smooth", "sd", "hd", "ultra", "uhd", "uhdplus", "legend", "legendplus",
};

constexpr std::array<std::string_view, 3> kAllowedCodecs = {"hevc", "avc", "av1"};
constexpr std::array<std::string_view, 4> kAllowedColorModes = {
    "none", "default", "rec2020", "hsv1_4",
};
constexpr std::array<std::string_view, 3> kAllowedAudioOutputs = {"hmd", "pc", "both"};
constexpr std::array<std::string_view, 2> kAllowedRuntimes = {"steamxr", "openxr"};
constexpr std::array<std::string_view, 2> kAllowedThemes = {"light", "dark"};

template <size_t N>
bool ContainsString(const std::array<std::string_view, N>& list, std::string_view val) noexcept {
  for (auto item : list) {
    if (item == val) return true;
  }
  return false;
}

std::string Trim(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
    ++b;
  }
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
    --e;
  }
  return std::string(s.substr(b, e - b));
}

nlohmann::json DefaultVstChromaKey() {
  return nlohmann::json{
      {"enabled", false},
      {"algorithm", 3},
      {"applyStage", 1},
      {"keyColor", nlohmann::json::array({1.0, 0.35, 0.37})},
      {"similarity", 0.1},
      {"smoothness", 0.03},
      {"spill", 0.0},
      {"saturationGuard", 0.18},
      {"svWeight", 0.25},
      {"transparency", 1.0},
      {"debugView", 0},
      {"historyColors", nlohmann::json::array()},
      {"edgeSmoothing", true},
  };
}

nlohmann::json DefaultBitrateMap() {
  return nlohmann::json{
      {"smooth", 20},
      {"sd", 60},
      {"hd", 100},
      {"ultra", 150},
      {"uhd", 150},
      {"uhdplus", 150},
      {"legend", 150},
      {"legendplus", 150},
  };
}

nlohmann::json PoseToJson(const ControllerPose& p) {
  return nlohmann::json{
      {"x", p.x},
      {"y", p.y},
      {"z", p.z},
      {"pitch", p.pitch},
      {"yaw", p.yaw},
      {"roll", p.roll},
  };
}

ControllerPose JsonToPose(const nlohmann::json& j, const ControllerPose& fallback) {
  if (!j.is_object()) return fallback;
  ControllerPose p = fallback;
  if (j.contains("x") && j.at("x").is_number()) p.x = j.at("x").get<double>();
  if (j.contains("y") && j.at("y").is_number()) p.y = j.at("y").get<double>();
  if (j.contains("z") && j.at("z").is_number()) p.z = j.at("z").get<double>();
  if (j.contains("pitch") && j.at("pitch").is_number()) p.pitch = j.at("pitch").get<double>();
  if (j.contains("yaw") && j.at("yaw").is_number()) p.yaw = j.at("yaw").get<double>();
  if (j.contains("roll") && j.at("roll").is_number()) p.roll = j.at("roll").get<double>();
  return p;
}

double ReadNumberOr(const nlohmann::json& obj, std::string_view key, double def_val) {
  if (!obj.is_object()) return def_val;
  auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_number()) return def_val;
  return it->get<double>();
}

bool ReadBoolOr(const nlohmann::json& obj, std::string_view key, bool def_val) {
  if (!obj.is_object()) return def_val;
  auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_boolean()) return def_val;
  return it->get<bool>();
}

std::string ReadStringOr(const nlohmann::json& obj, std::string_view key,
                         std::string_view def_val) {
  if (!obj.is_object()) return std::string(def_val);
  auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_string()) return std::string(def_val);
  return it->get<std::string>();
}

}  // namespace

SettingsStore::SettingsStore(std::filesystem::path config_dir)
    : config_dir_(std::move(config_dir)) {
  if (config_dir_.empty()) {
    config_dir_ = DefaultConfigDir();
  }
  std::error_code ec;
  std::filesystem::create_directories(config_dir_, ec);
}

std::filesystem::path SettingsStore::DefaultConfigDir() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg) {
    return std::filesystem::path(xdg) / "openpicoconnect";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home) {
    return std::filesystem::path(home) / ".config" / "openpicoconnect";
  }
  return std::filesystem::temp_directory_path() / "openpicoconnect-config";
}

std::filesystem::path SettingsStore::DefaultLogDir() {
  if (const char* xdg_state = std::getenv("XDG_STATE_HOME"); xdg_state != nullptr && *xdg_state) {
    return std::filesystem::path(xdg_state) / "openpicoconnect" / "logs";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && *home) {
    return std::filesystem::path(home) / ".local" / "state" / "openpicoconnect" / "logs";
  }
  return std::filesystem::temp_directory_path() / "openpicoconnect-logs";
}

bool SettingsStore::WriteFileAtomic(const std::filesystem::path& path,
                                    std::string_view content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
  }

  const uint64_t seq = g_atomic_write_seq.fetch_add(1, std::memory_order_relaxed);
  auto tmp_path = path;
  tmp_path += ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq);

  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }

  size_t written = 0;
  while (written < content.size()) {
    const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      std::filesystem::remove(tmp_path, ec);
      return false;
    }
    written += static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) {
    ::close(fd);
    std::filesystem::remove(tmp_path, ec);
    return false;
  }

  if (::close(fd) != 0) {
    std::filesystem::remove(tmp_path, ec);
    return false;
  }

  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    return false;
  }
  return true;
}

std::optional<std::string> SettingsStore::ReadFileString(
    const std::filesystem::path& path) const {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (ifs.bad()) {
    return std::nullopt;
  }
  return ss.str();
}

int32_t SettingsStore::DefaultBitrateForTier(std::string_view tier) noexcept {
  if (tier == "smooth") return 20;
  if (tier == "sd") return 60;
  if (tier == "hd") return 100;
  return 150;
}

double SettingsStore::ClampOrDefault(double val, double min_val, double max_val,
                                     double def_val) noexcept {
  if (!std::isfinite(val) || val < min_val || val > max_val) {
    return def_val;
  }
  return val;
}

int32_t SettingsStore::MaxBitrateMbps(std::string_view codec,
                                      std::string_view resolution) noexcept {
  if (codec == "avc" && resolution != "smooth" && resolution != "sd") {
    return 1000;
  }
  return 600;
}

int32_t SettingsStore::ResolutionToPerEyePixels(std::string_view resolution) noexcept {
  if (resolution == "smooth") return 1728;
  if (resolution == "sd") return 1920;
  if (resolution == "hd") return 2208;
  if (resolution == "ultra") return 2592;
  if (resolution == "uhd") return 3120;
  if (resolution == "uhdplus") return 3480;
  if (resolution == "legend") return 4320;
  if (resolution == "legendplus") return 5184;
  return 2592;
}

std::pair<int32_t, int32_t> SettingsStore::DpvrClarityToDimensions(
    int32_t clarity_mode) noexcept {
  if (clarity_mode == 1) return {2800, 2588};
  if (clarity_mode == 3) return {5600, 5176};
  return {4200, 3882};
}

double SettingsStore::NormalizeSharpenRateForWire(double percent) noexcept {
  if (!std::isfinite(percent)) return 0.0;
  const double clamped = std::clamp(percent, 0.0, 100.0);
  return clamped < 95.0 ? (clamped / 100.0) : 0.95;
}

double SettingsStore::NormalizeGammaForWire(const nlohmann::json& settings) {
  const auto& lab = settings.contains("lab") && settings.at("lab").is_object()
                        ? settings.at("lab")
                        : nlohmann::json::object();
  if (ReadBoolOr(lab, "dpvrMode", false)) {
    return ClampOrDefault(ReadNumberOr(lab, "dpvrGamma", 1.0), 0.5, 1.5, 1.0);
  }
  const auto& game = settings.contains("game") && settings.at("game").is_object()
                         ? settings.at("game")
                         : nlohmann::json::object();
  return 0.9 * ClampOrDefault(ReadNumberOr(game, "gamma", 1.0), 0.5, 1.5, 1.0);
}

int32_t SettingsStore::NormalizeControllerSensitivityForWire(double percent) noexcept {
  if (!std::isfinite(percent)) return 25;
  const double clamped = std::clamp(percent, 0.0, 100.0);
  return static_cast<int32_t>(std::lround(0.5 * clamped));
}

nlohmann::json SettingsStore::DefaultSettings() {
  return nlohmann::json{
      {"game",
       {
           {"resolution", "sd"},
           {"bitrate", DefaultBitrateMap()},
           {"autoBitrate", true},
           {"refreshRate", 72},
           {"frameBuffer", true},
           {"codec", "avc"},
           {"bitDepth", 8},
           {"asw", false},
           {"sharpenRate", 75},
           {"superResolution", false},
           {"gamma", 1.0},
           {"colorMode", "default"},
           {"handTracking", false},
           {"performancePanel", false},
       }},
      {"desktop",
       {
           {"sharpenRate", 0},
           {"mipmapBias", -0.25},
           {"clipboard", false},
           {"privacyMode", false},
       }},
      {"video",
       {
           {"resolution", "sd"},
           {"bitrate", DefaultBitrateMap()},
           {"autoBitrate", true},
           {"refreshRate90Hz", false},
           {"frameBuffer", true},
           {"codec", "hevc"},
           {"asw", false},
           {"sharpenRate", 75},
       }},
      {"audio",
       {
           {"mic", true},
           {"volume", 80},
           {"output", "both"},
           {"latency", 30},
           {"changeDefaultMic", true},
           {"micDenoise", true},
           {"desktopSpatialAudioEnabled", true},
       }},
      {"general",
       {
           {"autoConnect", true},
           {"language", "zh-Hans-CN"},
           {"theme", "light"},
           {"loginItem", true},
           {"closeToTray", true},
           {"confirmWirelessConnect", true},
           {"trustedDevices", nlohmann::json::array()},
           {"autoKmReverseControl", false},
       }},
      {"lab",
       {
           {"quic", false},
           {"faceTrackingMode", 0},
           {"faceTrackingTransferProtocol", 0},
           {"bodyTracking", false},
           {"controllerSensitivity", 50},
           {"superResolution", false},
           {"gamma", 1.0},
           {"runtime", "steamxr"},
           {"developerMode", false},
           {"alpha", true},
           {"depth", false},
           {"dpvrMode", false},
           {"dpvrClarityMode", 3},
           {"dpvrColorMode", "default"},
           {"dpvrGamma", 1.0},
           {"vstChromaKey", DefaultVstChromaKey()},
       }},
  };
}

nlohmann::json SettingsStore::ValidateAndNormalizeSettings(nlohmann::json raw) {
  nlohmann::json out = DefaultSettings();
  if (!raw.is_object()) {
    return out;
  }

  // Legacy migration (WP-8 `T` SFI#82249): if `game` absent but `video` present, clone `video`.
  const nlohmann::json src_lab =
      (raw.contains("lab") && raw.at("lab").is_object()) ? raw.at("lab") : nlohmann::json::object();
  nlohmann::json src_game;
  if (raw.contains("game") && raw.at("game").is_object()) {
    src_game = raw.at("game");
  } else if (raw.contains("video") && raw.at("video").is_object()) {
    src_game = raw.at("video");
    if (src_lab.contains("superResolution") && src_lab.at("superResolution").is_boolean()) {
      src_game["superResolution"] = src_lab.at("superResolution");
    }
    if (src_lab.contains("gamma") && src_lab.at("gamma").is_number()) {
      src_game["gamma"] = src_lab.at("gamma");
    }
  } else {
    src_game = nlohmann::json::object();
  }

  // Validate `game`.
  {
    auto& g = out["game"];
    std::string res = ReadStringOr(src_game, "resolution", "sd");
    g["resolution"] = ContainsString(kResolutionTiers, res) ? res : "sd";

    std::string codec = ReadStringOr(src_game, "codec", "avc");
    g["codec"] = ContainsString(kAllowedCodecs, codec) ? codec : "avc";

    int32_t bit_depth = static_cast<int32_t>(ReadNumberOr(src_game, "bitDepth", 8));
    if (g["codec"] != "hevc" || (bit_depth != 8 && bit_depth != 10)) {
      bit_depth = 8;
    }
    g["bitDepth"] = bit_depth;

    const nlohmann::json src_br =
        (src_game.contains("bitrate") && src_game.at("bitrate").is_object())
            ? src_game.at("bitrate")
            : nlohmann::json::object();
    const std::string codec_str = g["codec"].get<std::string>();
    for (auto tier : kResolutionTiers) {
      const int32_t def_br = DefaultBitrateForTier(tier);
      const int32_t max_br = MaxBitrateMbps(codec_str, tier);
      const double v = ReadNumberOr(src_br, tier, static_cast<double>(def_br));
      g["bitrate"][std::string(tier)] = static_cast<int32_t>(
          std::lround(ClampOrDefault(v, 20.0, static_cast<double>(max_br),
                                     static_cast<double>(def_br))));
    }

    int32_t rr = static_cast<int32_t>(ReadNumberOr(src_game, "refreshRate", 72));
    if (rr != 72 && rr != 90 && rr != 120) rr = 72;
    g["refreshRate"] = rr;

    g["autoBitrate"] = ReadBoolOr(src_game, "autoBitrate", true);
    g["frameBuffer"] = ReadBoolOr(src_game, "frameBuffer", true);
    g["asw"] = ReadBoolOr(src_game, "asw", false);
    g["sharpenRate"] = static_cast<int32_t>(
        std::lround(ClampOrDefault(ReadNumberOr(src_game, "sharpenRate", 75.0), 0.0, 100.0, 75.0)));
    g["superResolution"] =
        ReadBoolOr(src_game, "superResolution", ReadBoolOr(src_lab, "superResolution", false));
    g["gamma"] = ClampOrDefault(
        ReadNumberOr(src_game, "gamma", ReadNumberOr(src_lab, "gamma", 1.0)), 0.5, 1.5, 1.0);
    std::string cm = ReadStringOr(src_game, "colorMode", "default");
    g["colorMode"] = ContainsString(kAllowedColorModes, cm) ? cm : "default";
    g["handTracking"] = ReadBoolOr(src_game, "handTracking", false);
    g["performancePanel"] = ReadBoolOr(src_game, "performancePanel", false);
  }

  // Validate `desktop`.
  if (raw.contains("desktop") && raw.at("desktop").is_object()) {
    const auto& src_d = raw.at("desktop");
    auto& d = out["desktop"];
    d["sharpenRate"] = static_cast<int32_t>(
        std::lround(ClampOrDefault(ReadNumberOr(src_d, "sharpenRate", 0.0), 0.0, 100.0, 0.0)));
    d["mipmapBias"] = ClampOrDefault(ReadNumberOr(src_d, "mipmapBias", -0.25), -1.0, 0.5, -0.25);
    d["clipboard"] = ReadBoolOr(src_d, "clipboard", false);
    d["privacyMode"] = ReadBoolOr(src_d, "privacyMode", false);
  }

  // Validate `video` (legacy mirror).
  if (raw.contains("video") && raw.at("video").is_object()) {
    const auto& src_v = raw.at("video");
    auto& v = out["video"];
    std::string res = ReadStringOr(src_v, "resolution", "sd");
    v["resolution"] = ContainsString(kResolutionTiers, res) ? res : "sd";
    std::string codec = ReadStringOr(src_v, "codec", "hevc");
    v["codec"] = ContainsString(kAllowedCodecs, codec) ? codec : "hevc";
    v["autoBitrate"] = ReadBoolOr(src_v, "autoBitrate", true);
    v["refreshRate90Hz"] = ReadBoolOr(src_v, "refreshRate90Hz", false);
    v["frameBuffer"] = ReadBoolOr(src_v, "frameBuffer", true);
    v["asw"] = ReadBoolOr(src_v, "asw", false);
    v["sharpenRate"] = static_cast<int32_t>(
        std::lround(ClampOrDefault(ReadNumberOr(src_v, "sharpenRate", 75.0), 0.0, 100.0, 75.0)));
    if (src_v.contains("bitrate") && src_v.at("bitrate").is_object()) {
      for (auto tier : kResolutionTiers) {
        int32_t def_br = DefaultBitrateForTier(tier);
        double bv = ReadNumberOr(src_v.at("bitrate"), tier, static_cast<double>(def_br));
        v["bitrate"][std::string(tier)] = static_cast<int32_t>(
            std::lround(ClampOrDefault(bv, 20.0, 600.0, static_cast<double>(def_br))));
      }
    }
  }

  // Validate `audio`.
  if (raw.contains("audio") && raw.at("audio").is_object()) {
    const auto& src_a = raw.at("audio");
    auto& a = out["audio"];
    a["mic"] = ReadBoolOr(src_a, "mic", true);
    a["volume"] = static_cast<int32_t>(
        std::lround(ClampOrDefault(ReadNumberOr(src_a, "volume", 80.0), 0.0, 100.0, 80.0)));
    std::string route = ReadStringOr(src_a, "output", "both");
    a["output"] = ContainsString(kAllowedAudioOutputs, route) ? route : "both";
    a["latency"] = static_cast<int32_t>(
        std::lround(ClampOrDefault(ReadNumberOr(src_a, "latency", 30.0), 0.0, 200.0, 30.0)));
    a["changeDefaultMic"] = ReadBoolOr(src_a, "changeDefaultMic", true);
    a["micDenoise"] = ReadBoolOr(src_a, "micDenoise", true);
    a["desktopSpatialAudioEnabled"] = ReadBoolOr(src_a, "desktopSpatialAudioEnabled", true);
  }

  // Validate `general`.
  if (raw.contains("general") && raw.at("general").is_object()) {
    const auto& src_gen = raw.at("general");
    auto& gen = out["general"];
    if (src_gen.contains("autoConnect")) {
      const auto& ac = src_gen.at("autoConnect");
      if (ac.is_boolean()) {
        gen["autoConnect"] = ac.get<bool>();
      } else if (ac.is_string()) {
        gen["autoConnect"] = (ac.get<std::string>() != "off");
      }
    }
    std::string lang = ReadStringOr(src_gen, "language", "zh-Hans-CN");
    gen["language"] = (lang.empty() || lang == "unknown") ? "zh-Hans-CN" : lang;
    std::string theme = ReadStringOr(src_gen, "theme", "light");
    gen["theme"] = ContainsString(kAllowedThemes, theme) ? theme : "light";
    gen["loginItem"] = ReadBoolOr(src_gen, "loginItem", true);
    gen["closeToTray"] = ReadBoolOr(src_gen, "closeToTray", true);
    gen["confirmWirelessConnect"] = ReadBoolOr(src_gen, "confirmWirelessConnect", true);
    nlohmann::json trusted = nlohmann::json::array();
    if (src_gen.contains("trustedDevices") && src_gen.at("trustedDevices").is_array()) {
      constexpr size_t kMaxTrustedDevices = 32U;
      for (const auto& item : src_gen.at("trustedDevices")) {
        if (!item.is_string()) {
          continue;
        }
        const std::string id = Trim(item.get<std::string>());
        if (id.empty() || id == "pico-hmd") {
          continue;
        }
        bool dup = false;
        for (const auto& existing : trusted) {
          if (existing.get<std::string>() == id) {
            dup = true;
            break;
          }
        }
        if (!dup) {
          trusted.push_back(id);
          if (trusted.size() >= kMaxTrustedDevices) {
            break;
          }
        }
      }
    }
    gen["trustedDevices"] = std::move(trusted);
    gen["autoKmReverseControl"] = ReadBoolOr(src_gen, "autoKmReverseControl", false);
  }

  // Validate `lab`.
  {
    auto& l = out["lab"];
    l["quic"] = ReadBoolOr(src_lab, "quic", false);
    int32_t ft_mode = static_cast<int32_t>(ReadNumberOr(src_lab, "faceTrackingMode", 0));
    if (ft_mode != 0 && ft_mode != 1 && ft_mode != 4) ft_mode = 0;
    l["faceTrackingMode"] = ft_mode;
    int32_t ft_proto =
        static_cast<int32_t>(ReadNumberOr(src_lab, "faceTrackingTransferProtocol", 0));
    if (ft_proto != 0 && ft_proto != 2) ft_proto = 0;
    l["faceTrackingTransferProtocol"] = ft_proto;
    l["bodyTracking"] = ReadBoolOr(src_lab, "bodyTracking", false);
    l["controllerSensitivity"] = static_cast<int32_t>(std::lround(
        ClampOrDefault(ReadNumberOr(src_lab, "controllerSensitivity", 50.0), 0.0, 100.0, 50.0)));
    l["superResolution"] = ReadBoolOr(src_lab, "superResolution", false);
    l["gamma"] = ClampOrDefault(ReadNumberOr(src_lab, "gamma", 1.0), 0.5, 1.5, 1.0);
    std::string rt = ReadStringOr(src_lab, "runtime", "steamxr");
    l["runtime"] = ContainsString(kAllowedRuntimes, rt) ? rt : "steamxr";
    l["developerMode"] = ReadBoolOr(src_lab, "developerMode", false);
    l["alpha"] = ReadBoolOr(src_lab, "alpha", true);
    l["depth"] = ReadBoolOr(src_lab, "depth", false);
    l["dpvrMode"] = ReadBoolOr(src_lab, "dpvrMode", false);
    int32_t dpvr_clarity = static_cast<int32_t>(ReadNumberOr(src_lab, "dpvrClarityMode", 3));
    if (dpvr_clarity != 1 && dpvr_clarity != 2 && dpvr_clarity != 3) dpvr_clarity = 3;
    l["dpvrClarityMode"] = dpvr_clarity;
    std::string dpvr_cm = ReadStringOr(src_lab, "dpvrColorMode", "default");
    l["dpvrColorMode"] = ContainsString(kAllowedColorModes, dpvr_cm) ? dpvr_cm : "default";
    l["dpvrGamma"] = ClampOrDefault(ReadNumberOr(src_lab, "dpvrGamma", 1.0), 0.5, 1.5, 1.0);

    if (src_lab.contains("vstChromaKey") && src_lab.at("vstChromaKey").is_object()) {
      nlohmann::json vst = DefaultVstChromaKey();
      const auto& sv = src_lab.at("vstChromaKey");
      for (auto it = sv.begin(); it != sv.end(); ++it) {
        vst[it.key()] = it.value();
      }
      l["vstChromaKey"] = std::move(vst);
    }
  }

  return out;
}

nlohmann::json SettingsStore::LoadSettings() {
  const auto path = config_dir_ / "settings.json";
  auto raw_str = ReadFileString(path);
  if (!raw_str.has_value()) {
    auto def = DefaultSettings();
    SaveSettings(def);
    return def;
  }
  auto parsed = nlohmann::json::parse(*raw_str, nullptr, false);
  auto normalized = ValidateAndNormalizeSettings(parsed.is_discarded() ? nlohmann::json{} : parsed);
  if (parsed.is_discarded() || parsed != normalized) {
    SaveSettings(normalized);
  }
  return normalized;
}

bool SettingsStore::SaveSettings(const nlohmann::json& settings) {
  auto normalized = ValidateAndNormalizeSettings(settings);
  return WriteFileAtomic(config_dir_ / "settings.json", normalized.dump(2) + "\n");
}

nlohmann::json SettingsStore::ApplyMutation(const nlohmann::json& current,
                                            std::string_view section,
                                            const std::vector<std::string>& key_path,
                                            const nlohmann::json& value) {
  nlohmann::json next = ValidateAndNormalizeSettings(current);
  if (key_path.empty()) {
    return next;
  }

  if (section == "game") {
    auto& g = next["game"];
    if (key_path.size() >= 2 && key_path[0] == "bitrate" && value.is_number()) {
      const std::string& tier = key_path[1];
      if (ContainsString(kResolutionTiers, tier)) {
        const int32_t max_br = MaxBitrateMbps(g["codec"].get<std::string>(), tier);
        const int32_t clamped = static_cast<int32_t>(
            std::lround(std::clamp(value.get<double>(), 20.0, static_cast<double>(max_br))));
        g["bitrate"][tier] = clamped;
      }
    } else if (key_path.size() == 2 && key_path[0] == "codec" && key_path[1] == "bitDepth" &&
               value.is_array() && value.size() >= 2) {
      g["codec"] = value[0];
      g["bitDepth"] = value[1];
    } else if (key_path.size() == 2 && key_path[0] == "colorMode" && key_path[1] == "gamma" &&
               value.is_array() && value.size() >= 2) {
      g["colorMode"] = value[0];
      g["gamma"] = value[1];
    } else {
      g[key_path[0]] = value;
    }
  } else if (section == "desktop") {
    next["desktop"][key_path[0]] = value;
  } else if (section == "audio") {
    next["audio"][key_path[0]] = value;
  } else if (section == "general") {
    next["general"][key_path[0]] = value;
  } else if (section == "lab") {
    auto& l = next["lab"];
    if (key_path.size() == 2 && key_path[0] == "faceTrackingMode" &&
        key_path[1] == "faceTrackingTransferProtocol" && value.is_array() && value.size() >= 2) {
      l["faceTrackingMode"] = value[0];
      l["faceTrackingTransferProtocol"] = value[1];
    } else {
      l[key_path[0]] = value;
    }
  }

  return ValidateAndNormalizeSettings(std::move(next));
}

std::string SettingsStore::LoadDiscoveryMode() {
  auto raw = ReadFileString(config_dir_ / "discovery.json");
  if (!raw.has_value()) {
    SaveDiscoveryMode("public");
    return "public";
  }
  auto parsed = nlohmann::json::parse(*raw, nullptr, false);
  std::string mode = ReadStringOr(parsed, "discoveryMode", "public");
  if (mode != "public" && mode != "private") {
    mode = "public";
  }
  return mode;
}

bool SettingsStore::SaveDiscoveryMode(std::string_view mode) {
  const std::string normalized = (mode == "private") ? "private" : "public";
  nlohmann::json obj = {{"discoveryMode", normalized}};
  return WriteFileAtomic(config_dir_ / "discovery.json", obj.dump(2) + "\n");
}

bool SettingsStore::LoadGuestMode() {
  auto raw = ReadFileString(config_dir_ / "security.json");
  if (!raw.has_value()) {
    // Offline-first Linux default: guestMode = true (WP-8 §9.1 / ADR-0004).
    SaveGuestMode(true);
    return true;
  }
  auto parsed = nlohmann::json::parse(*raw, nullptr, false);
  return ReadBoolOr(parsed, "guestMode", true);
}

bool SettingsStore::SaveGuestMode(bool guest_mode) {
  nlohmann::json obj = {{"guestMode", guest_mode}};
  return WriteFileAtomic(config_dir_ / "security.json", obj.dump(2) + "\n");
}

std::string SettingsStore::LoadVersion() {
  auto raw = ReadFileString(config_dir_ / "version.txt");
  if (!raw.has_value()) {
    return {};
  }
  return Trim(*raw);
}

bool SettingsStore::SaveVersion(std::string_view version) {
  return WriteFileAtomic(config_dir_ / "version.txt", std::string(version) + "\n");
}

nlohmann::json SettingsStore::LoadDetectResults() {
  auto raw = ReadFileString(config_dir_ / "detect_results.json");
  if (raw.has_value()) {
    auto parsed = nlohmann::json::parse(*raw, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      return parsed;
    }
  }
  return nlohmann::json{
      {"detectPassed", false},
      {"hardware", {{"detectStatus", "not-detected"}, {"detectItems", nlohmann::json::array()}}},
      {"software", {{"detectFinished", false}, {"detectStatus", -2}, {"serviceStatus", 3}}},
      {"steamvr",
       {{"detectFinished", false}, {"detectStatus", -2}, {"installed", false}, {"path", ""}}},
      {"permission",
       {{"detectStatus", -2},
        {"detectFinished", false},
        {"screenCapture", true},
        {"accessibility", true},
        {"serviceMicrophone", true}}},
  };
}

bool SettingsStore::SaveDetectResults(const nlohmann::json& results) {
  return WriteFileAtomic(config_dir_ / "detect_results.json", results.dump(2) + "\n");
}

nlohmann::json SettingsStore::DefaultBoneSettings() {
  nlohmann::json bones = nlohmann::json::object();
  for (const auto& j : kBodyJointDescriptors) {
    bones[std::string(j.key)] = j.default_enabled;
  }
  return bones;
}

nlohmann::json SettingsStore::LoadBoneSettings() {
  nlohmann::json bones = DefaultBoneSettings();
  auto raw = ReadFileString(config_dir_ / "swift.ini");
  if (!raw.has_value()) {
    SaveBoneSettings(bones);
    return bones;
  }

  std::istringstream iss(*raw);
  std::string line;
  bool in_tracker_section = false;
  while (std::getline(iss, line)) {
    std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
      continue;
    }
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      in_tracker_section = (trimmed == "[tracker]");
      continue;
    }
    if (!in_tracker_section) {
      continue;
    }
    const size_t eq = trimmed.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = Trim(std::string_view(trimmed).substr(0, eq));
    const std::string val = Trim(std::string_view(trimmed).substr(eq + 1));
    if (bones.contains(key)) {
      bones[key] = (val == "1" || val == "true") ? 1 : 0;
    }
  }
  return bones;
}

bool SettingsStore::SaveBoneSettings(const nlohmann::json& bones) {
  nlohmann::json normalized = DefaultBoneSettings();
  if (bones.is_object()) {
    for (const auto& j : kBodyJointDescriptors) {
      const std::string key(j.key);
      if (bones.contains(key)) {
        const auto& v = bones.at(key);
        if (v.is_boolean()) {
          normalized[key] = v.get<bool>() ? 1 : 0;
        } else if (v.is_number()) {
          normalized[key] = (v.get<int>() != 0) ? 1 : 0;
        }
      }
    }
  }

  std::ostringstream ini;
  ini << "[tracker]\n";
  for (const auto& j : kBodyJointDescriptors) {
    const std::string key(j.key);
    ini << key << "=" << normalized[key].get<int>() << "\n";
  }
  return WriteFileAtomic(config_dir_ / "swift.ini", ini.str());
}

std::vector<VirtualDisplayCacheEntry> SettingsStore::LoadVirtualDisplays(std::string_view uid) {
  std::vector<VirtualDisplayCacheEntry> result;
  auto raw = ReadFileString(config_dir_ / "user_virtual_displays.json");
  if (!raw.has_value()) {
    return result;
  }
  auto parsed = nlohmann::json::parse(*raw, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_array()) {
    return result;
  }
  for (const auto& bucket : parsed) {
    if (!bucket.is_object() || ReadStringOr(bucket, "uid", "") != uid) {
      continue;
    }
    if (!bucket.contains("vDisplayInfos") || !bucket.at("vDisplayInfos").is_array()) {
      break;
    }
    for (const auto& item : bucket.at("vDisplayInfos")) {
      if (!item.is_object()) continue;
      VirtualDisplayCacheEntry entry;
      entry.display_id = ReadStringOr(item, "displayId", "");
      entry.width = static_cast<int32_t>(ReadNumberOr(item, "width", 2560));
      entry.height = static_cast<int32_t>(ReadNumberOr(item, "height", 1440));
      entry.frame_rate = static_cast<int32_t>(ReadNumberOr(item, "frameRate", 60));
      entry.position_x = static_cast<int32_t>(ReadNumberOr(item, "positionX", 0));
      entry.position_y = static_cast<int32_t>(ReadNumberOr(item, "positionY", 0));
      entry.rotation = static_cast<int32_t>(ReadNumberOr(item, "rotation", 0));
      if (!entry.display_id.empty()) {
        result.push_back(std::move(entry));
      }
    }
    break;
  }
  return result;
}

bool SettingsStore::SaveVirtualDisplays(std::string_view uid,
                                        const std::vector<VirtualDisplayCacheEntry>& displays) {
  nlohmann::json root = nlohmann::json::array();
  if (auto raw = ReadFileString(config_dir_ / "user_virtual_displays.json"); raw.has_value()) {
    auto parsed = nlohmann::json::parse(*raw, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_array()) {
      root = std::move(parsed);
    }
  }

  nlohmann::json arr = nlohmann::json::array();
  for (const auto& d : displays) {
    arr.push_back(nlohmann::json{
        {"displayId", d.display_id},
        {"width", d.width},
        {"height", d.height},
        {"frameRate", d.frame_rate},
        {"positionX", d.position_x},
        {"positionY", d.position_y},
        {"rotation", d.rotation},
    });
  }

  bool updated = false;
  for (auto& bucket : root) {
    if (bucket.is_object() && ReadStringOr(bucket, "uid", "") == uid) {
      bucket["vDisplayInfos"] = arr;
      updated = true;
      break;
    }
  }
  if (!updated) {
    root.push_back(nlohmann::json{{"uid", std::string(uid)}, {"vDisplayInfos", arr}});
  }

  return WriteFileAtomic(config_dir_ / "user_virtual_displays.json", root.dump(2) + "\n");
}

bool SettingsStore::UpsertVirtualDisplay(std::string_view uid,
                                         const VirtualDisplayCacheEntry& entry) {
  auto list = LoadVirtualDisplays(uid);
  bool found = false;
  for (auto& existing : list) {
    if (existing.display_id == entry.display_id) {
      existing = entry;
      found = true;
      break;
    }
  }
  if (!found) {
    list.push_back(entry);
  }
  return SaveVirtualDisplays(uid, list);
}

bool SettingsStore::RemoveVirtualDisplay(std::string_view uid, std::string_view display_id) {
  auto list = LoadVirtualDisplays(uid);
  list.erase(std::remove_if(list.begin(), list.end(),
                            [&](const VirtualDisplayCacheEntry& e) {
                              return e.display_id == display_id;
                            }),
             list.end());
  return SaveVirtualDisplays(uid, list);
}

bool SettingsStore::ClearVirtualDisplays(std::string_view uid) {
  return SaveVirtualDisplays(uid, {});
}

ControllerPosePair SettingsStore::BuiltinPosePreset(std::string_view preset_id,
                                                    std::string_view device_family) {
  const bool neo3 = (device_family == "neo3");
  if (preset_id == "rr") {
    ControllerPose p{0.0, -0.01, -0.04, 24.0, 0.0, 0.0};
    return {p, p};
  }
  if (preset_id == "nr") {
    if (neo3) {
      ControllerPose p{0.0, 0.0, -0.08, 5.6, 0.0, 0.0};
      return {p, p};
    }
    return {ControllerPose{0.039, 0.0, -0.068, 12.7, 0.0, 0.0},
            ControllerPose{-0.039, 0.0, -0.068, 12.7, 0.0, 0.0}};
  }
  if (preset_id == "ir") {
    if (neo3) {
      ControllerPose p{0.0, 0.028, -0.088, 43.0, 0.0, 0.0};
      return {p, p};
    }
    ControllerPose p{0.0, 0.028, -0.07, 38.0, 0.0, 0.0};
    return {p, p};
  }
  if (preset_id == "sr") {
    ControllerPose p{0.0, 0.0, 0.0, 28.0, 0.0, 0.0};
    return {p, p};
  }
  // Default "tr" preset (WP-8 §8.3 cp[376]).
  if (neo3) {
    return {ControllerPose{-0.006, 0.007, -0.077, 28.0, 0.0, 0.0},
            ControllerPose{0.006, 0.007, -0.077, 28.0, 0.0, 0.0}};
  }
  return {ControllerPose{-0.002, 0.007, -0.075, 33.0, -3.0, 0.0},
          ControllerPose{0.002, 0.007, -0.075, 33.0, 3.0, 0.0}};
}

ControllerPosePair SettingsStore::LoadControllerPose(std::string_view app_id,
                                                     std::string_view device_family) {
  ControllerPosePair def = BuiltinPosePreset("tr", device_family);
  auto raw = ReadFileString(config_dir_ / "controller_pose.json");
  if (!raw.has_value()) {
    return def;
  }
  auto parsed = nlohmann::json::parse(*raw, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return def;
  }
  auto it = parsed.find(std::string(app_id));
  if (it == parsed.end() || !it->is_object()) {
    return def;
  }
  ControllerPosePair pair;
  pair.left = JsonToPose(it->value("left", nlohmann::json::object()), def.left);
  pair.right = JsonToPose(it->value("right", nlohmann::json::object()), def.right);
  return pair;
}

bool SettingsStore::SaveControllerPose(std::string_view app_id, const ControllerPosePair& pose) {
  nlohmann::json root = nlohmann::json::object();
  if (auto raw = ReadFileString(config_dir_ / "controller_pose.json"); raw.has_value()) {
    auto parsed = nlohmann::json::parse(*raw, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      root = std::move(parsed);
    }
  }
  root[std::string(app_id)] = {
      {"left", PoseToJson(pose.left)},
      {"right", PoseToJson(pose.right)},
  };
  return WriteFileAtomic(config_dir_ / "controller_pose.json", root.dump(2) + "\n");
}

nlohmann::json SettingsStore::BuildGameConfigWire(const nlohmann::json& settings,
                                                  bool perf_panel_enabled) {
  const auto norm = ValidateAndNormalizeSettings(settings);
  const auto& game = norm.at("game");
  const auto& lab = norm.at("lab");

  const bool dpvr = lab.at("dpvrMode").get<bool>();
  const std::string res_id = game.at("resolution").get<std::string>();
  nlohmann::json resolution_obj;
  if (dpvr) {
    const auto [w, h] = DpvrClarityToDimensions(lab.at("dpvrClarityMode").get<int32_t>());
    resolution_obj = {{"width", w}, {"height", h}};
  } else {
    const int32_t px = ResolutionToPerEyePixels(res_id);
    resolution_obj = {{"width", px}, {"height", px}};
  }

  const bool dev_mode = lab.at("developerMode").get<bool>();
  return nlohmann::json{
      {"resolution", resolution_obj},
      {"bitrateMbps", game.at("bitrate").at(res_id).get<int32_t>()},
      {"autoBitrate", game.at("autoBitrate").get<bool>()},
      {"refreshRate", game.at("refreshRate").get<int32_t>()},
      {"codec", game.at("codec").get<std::string>()},
      {"bitDepth", game.at("bitDepth").get<int32_t>()},
      {"bright", 1},
      {"saturation", 1.2},
      {"contrast", 1},
      {"sharpenRate", NormalizeSharpenRateForWire(game.at("sharpenRate").get<double>())},
      {"colorMode", dpvr ? lab.at("dpvrColorMode").get<std::string>()
                         : game.at("colorMode").get<std::string>()},
      {"gamma", NormalizeGammaForWire(norm)},
      {"frameBuffer", game.at("frameBuffer").get<bool>()},
      {"asw", game.at("asw").get<bool>()},
      {"superResolution", game.at("superResolution").get<bool>()},
      {"dpMode", dpvr ? lab.at("dpvrClarityMode").get<int32_t>() : 0},
      {"quic", lab.at("quic").get<bool>()},
      {"faceTrackingMode", lab.at("faceTrackingMode").get<int32_t>()},
      {"faceTrackingTransferProtocol", lab.at("faceTrackingTransferProtocol").get<int32_t>()},
      {"bodyTracking", lab.at("bodyTracking").get<bool>()},
      {"runtime", lab.at("runtime").get<std::string>()},
      {"controllerSensitivity",
       NormalizeControllerSensitivityForWire(lab.at("controllerSensitivity").get<double>())},
      {"hmdSensitivity", 33},
      {"performancePanel", perf_panel_enabled},
      {"handTracking", game.at("handTracking").get<bool>()},
      {"alpha_extension", dev_mode && lab.at("alpha").get<bool>()},
      {"depth_extension", dev_mode && lab.at("depth").get<bool>()},
      {"vstChromaKey", lab.at("vstChromaKey")},
  };
}

nlohmann::json SettingsStore::BuildDesktopConfigWire(const nlohmann::json& settings) {
  const auto norm = ValidateAndNormalizeSettings(settings);
  const auto& desktop = norm.at("desktop");
  return nlohmann::json{
      {"sharpenRate", NormalizeSharpenRateForWire(desktop.at("sharpenRate").get<double>())},
      {"mipmapBias", desktop.at("mipmapBias").get<double>()},
      {"clipboard", desktop.at("clipboard").get<bool>()},
      {"privacyMode", desktop.at("privacyMode").get<bool>()},
  };
}

nlohmann::json SettingsStore::BuildAudioConfigWire(const nlohmann::json& settings) {
  const auto norm = ValidateAndNormalizeSettings(settings);
  const auto& audio = norm.at("audio");
  return nlohmann::json{
      {"mic", audio.at("mic").get<bool>()},
      {"micVolume", audio.at("volume").get<int32_t>()},
      {"output", audio.at("output").get<std::string>()},
      {"latency", audio.at("latency").get<int32_t>()},
      {"changeDefaultMic", audio.at("changeDefaultMic").get<bool>()},
      {"micDenoise", audio.at("micDenoise").get<bool>()},
      {"desktopSpatialAudioEnabled", audio.at("desktopSpatialAudioEnabled").get<bool>()},
  };
}

nlohmann::json SettingsStore::BuildConnectConfigWire(const nlohmann::json& settings,
                                                     bool guest_mode,
                                                     std::string_view token,
                                                     std::string_view discovery_mode) {
  const auto norm = ValidateAndNormalizeSettings(settings);
  const auto& general = norm.at("general");
  const bool verification = !guest_mode;
  const std::string normalized_mode = (discovery_mode == "private") ? "private" : "public";
  return nlohmann::json{
      {"autoConnect", general.at("autoConnect").get<bool>()},
      {"verification", verification},
      {"token", verification ? std::string(token) : std::string("")},
      {"confirmWirelessConnect", general.at("confirmWirelessConnect").get<bool>()},
      {"autoKmReverseControl", general.at("autoKmReverseControl").get<bool>()},
      {"discoveryMode", normalized_mode},
  };
}

nlohmann::json SettingsStore::BuildBodyTrackerWire(const nlohmann::json& bones) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& j : kBodyJointDescriptors) {
    bool enabled = (j.default_enabled != 0);
    const std::string key(j.key);
    if (bones.is_object() && bones.contains(key)) {
      const auto& v = bones.at(key);
      if (v.is_boolean()) {
        enabled = v.get<bool>();
      } else if (v.is_number()) {
        enabled = (v.get<int>() == 1);
      }
    }
    arr.push_back(nlohmann::json{{"jointType", j.joint_type}, {"enableFlag", enabled}});
  }
  return arr;
}

nlohmann::json SettingsStore::BuildInitializeInfoEvent(
    const nlohmann::json& settings,
    const nlohmann::json& bones,
    const std::vector<VirtualDisplayCacheEntry>& virtual_displays,
    bool guest_mode,
    std::string_view token,
    std::string_view os_version,
    std::string_view cpu_model,
    int32_t memory_gb,
    std::string_view gpu_model,
    std::string_view discovery_mode) {
  const auto norm = ValidateAndNormalizeSettings(settings);
  const bool perf_panel = norm.at("game").value("performancePanel", false);

  nlohmann::json game_cfg = BuildGameConfigWire(norm, perf_panel);
  game_cfg["bodyTracker"] = BuildBodyTrackerWire(bones);

  nlohmann::json vd_arr = nlohmann::json::array();
  for (const auto& d : virtual_displays) {
    vd_arr.push_back(nlohmann::json{
        {"displayId", d.display_id},
        {"width", d.width},
        {"height", d.height},
        {"frameRate", d.frame_rate},
        {"positionX", d.position_x},
        {"positionY", d.position_y},
        {"rotation", d.rotation},
    });
  }

  nlohmann::json config_obj{
      {"game", std::move(game_cfg)},
      {"desktop", BuildDesktopConfigWire(norm)},
      {"audio", BuildAudioConfigWire(norm)},
      {"connect", BuildConnectConfigWire(norm, guest_mode, token, discovery_mode)},
      {"virtualDisplays", std::move(vd_arr)},
  };

  return nlohmann::json{
      {"app_info",
       {
           {"app_version_code", kAppVersionCode},
           {"app_version_name", std::string(kAppVersion)},
           {"platform_type", "linux"},
           {"platform_version_name", std::string(os_version)},
           {"cpu_model", std::string(cpu_model)},
           {"memory_size", std::to_string(memory_gb) + " GB"},
           {"graphics_card", std::string(gpu_model)},
       }},
      {"config_json_string", config_obj.dump()},
  };
}

}  // namespace openpico::shell
