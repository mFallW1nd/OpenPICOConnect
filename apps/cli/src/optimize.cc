#include "openpico/cli/optimize.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "openpico/base/net_utils.h"
#include "openpico/base/unique_handle.h"
#include "openpico/capture/system_info.h"
#include "openpico/cli/control_shim_client.h"
#include "openpico/common/enums.h"
#include "openpico/media/video/encoder_probe.h"
#include "subprocess_utils.h"

namespace openpico::cli {

namespace {

std::atomic<uint64_t> g_atomic_write_seq{0U};

constexpr double kFloatDiffEpsilon = 0.005;

std::string ReadEnvOrEmpty(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
}

std::string TrimWhitespace(std::string_view raw) {
  size_t begin = 0U;
  size_t end = raw.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(raw[begin])) != 0) {
    ++begin;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(raw[end - 1U])) != 0) {
    --end;
  }
  return std::string(raw.substr(begin, end - begin));
}

std::string LowerAscii(std::string_view raw) {
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string FindExecutableInPath(std::string_view name) {
  const std::string path_env = ReadEnvOrEmpty("PATH");
  if (path_env.empty()) {
    return {};
  }
  size_t pos = 0U;
  while (pos <= path_env.size()) {
    const size_t colon = path_env.find(':', pos);
    const std::string dir = (colon == std::string::npos) ? path_env.substr(pos)
                                                         : path_env.substr(pos, colon - pos);
    if (!dir.empty()) {
      const std::filesystem::path cand = std::filesystem::path(dir) / std::string(name);
      if (::access(cand.c_str(), X_OK) == 0) {
        return cand.string();
      }
    }
    if (colon == std::string::npos) {
      break;
    }
    pos = colon + 1U;
  }
  return {};
}

// Async-signal-safe fork/execv stdout capture with non-blocking poll() and bounded timeout.
std::optional<std::string> CaptureStdoutNoShell(const std::vector<std::string>& args,
                                                int timeout_ms, size_t max_bytes) {
  if (args.empty()) {
    return std::nullopt;
  }
  int pipefd[2] = {-1, -1};
  if (::pipe2(pipefd, O_CLOEXEC) != 0) {
    return std::nullopt;
  }

  // Build argv strings strictly before fork() (PIT-IMPL-11).
  std::vector<std::string> arg_storage = args;
  std::vector<char*> argv;
  argv.reserve(arg_storage.size() + 1U);
  for (auto& s : arg_storage) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    (void)::close(pipefd[0]);
    (void)::close(pipefd[1]);
    return std::nullopt;
  }

  if (pid == 0) {
    (void)::dup2(pipefd[1], STDOUT_FILENO);
    const int dev_null = ::open("/dev/null", O_RDWR);
    if (dev_null >= 0) {
      (void)::dup2(dev_null, STDIN_FILENO);
      (void)::dup2(dev_null, STDERR_FILENO);
      if (dev_null > STDERR_FILENO) {
        (void)::close(dev_null);
      }
    }
    (void)::close(pipefd[0]);
    (void)::close(pipefd[1]);
    ::execv(argv[0], argv.data());
    ::_exit(127);
  }

  (void)::close(pipefd[1]);
  base::UniqueFd read_fd(pipefd[0]);
  const int flags = ::fcntl(read_fd.Get(), F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(read_fd.Get(), F_SETFL, flags | O_NONBLOCK);
  }

  std::string out;
  std::array<char, 4096> buf{};
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, timeout_ms));
  bool timed_out = false;

  while (read_fd.Valid()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const int rem_ms = static_cast<int>(std::clamp<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(), 1, 5000));
    pollfd pfd{};
    pfd.fd = read_fd.Get();
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, rem_ms);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      timed_out = true;
      break;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      const ssize_t n = ::read(read_fd.Get(), buf.data(), buf.size());
      if (n > 0) {
        if (out.size() < max_bytes) {
          const size_t take = std::min(static_cast<size_t>(n), max_bytes - out.size());
          out.append(buf.data(), take);
        }
      } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        read_fd.Reset();
      }
    }
  }
  read_fd.Reset();

  int status = 0;
  if (!detail::WaitChildBounded(pid, deadline, timed_out, &status)) {
    return std::nullopt;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return std::nullopt;
  }
  return out;
}

struct NvidiaSmiGpuInfo {
  std::string name;
  uint32_t vram_mib = 0U;
};

std::optional<NvidiaSmiGpuInfo> ProbeNvidiaSmiGpu() {
  const std::string bin = FindExecutableInPath("nvidia-smi");
  if (bin.empty()) {
    return std::nullopt;
  }
  const auto output = CaptureStdoutNoShell(
      {bin, "--query-gpu=name,memory.total", "--format=csv,noheader,nounits"},
      /*timeout_ms=*/1500, /*max_bytes=*/16384U);
  if (!output.has_value() || output->empty()) {
    return std::nullopt;
  }

  std::istringstream iss(*output);
  std::string line;
  std::optional<NvidiaSmiGpuInfo> best;
  while (std::getline(iss, line)) {
    const std::string trimmed = TrimWhitespace(line);
    if (trimmed.empty()) {
      continue;
    }
    const size_t comma = trimmed.rfind(',');
    if (comma == std::string::npos) {
      continue;
    }
    NvidiaSmiGpuInfo info{};
    info.name = TrimWhitespace(std::string_view(trimmed).substr(0U, comma));
    const std::string vram_str = TrimWhitespace(std::string_view(trimmed).substr(comma + 1U));
    try {
      const unsigned long parsed = std::stoul(vram_str);
      if (parsed <= 1048576UL) {
        info.vram_mib = static_cast<uint32_t>(parsed);
      }
    } catch (...) {
      info.vram_mib = 0U;
    }
    if (!info.name.empty() && (!best.has_value() || info.vram_mib > best->vram_mib)) {
      best = std::move(info);
    }
  }
  return best;
}

uint32_t ProbeMaxDrmSysfsVramMib() {
  uint32_t max_mib = 0U;
  std::error_code ec;
  const std::filesystem::path drm_root("/sys/class/drm");
  if (!std::filesystem::exists(drm_root, ec)) {
    return 0U;
  }
  for (const auto& entry : std::filesystem::directory_iterator(drm_root, ec)) {
    const std::string fname = entry.path().filename().string();
    if (!fname.starts_with("card") || fname.find('-') != std::string::npos) {
      continue;
    }
    std::ifstream in(entry.path() / "device" / "mem_info_vram_total");
    if (!in.is_open()) {
      continue;
    }
    uint64_t bytes = 0ULL;
    if (in >> bytes) {
      const uint64_t mib = bytes / (1024ULL * 1024ULL);
      if (mib <= 1048576ULL && static_cast<uint32_t>(mib) > max_mib) {
        max_mib = static_cast<uint32_t>(mib);
      }
    }
  }
  return max_mib;
}

uint32_t ProbeCpuLogicalCores() {
  const unsigned hw = std::thread::hardware_concurrency();
  if (hw > 0U) {
    return static_cast<uint32_t>(hw);
  }
  std::ifstream in("/proc/cpuinfo");
  if (!in.is_open()) {
    return 1U;
  }
  uint32_t count = 0U;
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with("processor")) {
      ++count;
    }
  }
  return count > 0U ? count : 1U;
}

uint32_t ProbeSystemRamMib() {
  std::ifstream in("/proc/meminfo");
  if (!in.is_open()) {
    return 0U;
  }
  std::string line;
  while (std::getline(in, line)) {
    if (!line.starts_with("MemTotal:")) {
      continue;
    }
    std::istringstream iss(line.substr(9U));
    uint64_t kib = 0ULL;
    if (iss >> kib) {
      return static_cast<uint32_t>(kib / 1024ULL);
    }
    break;
  }
  return 0U;
}

bool ProbePcWiredEthernet() {
  const auto phys_ifaces = base::GetLocalInterfaces(/*include_virtual=*/false);
  if (phys_ifaces.empty()) {
    return false;
  }
  const std::string default_iface = base::GetDefaultRouteInterface();
  for (const auto& iface : phys_ifaces) {
    if ((!default_iface.empty() && iface.name == default_iface) || iface.is_default_route) {
      return !iface.is_wireless;
    }
  }
  // When the default route points to a VPN/TUN (e.g. FlClash), inspect active physical NICs.
  for (const auto& iface : phys_ifaces) {
    if (!iface.is_wireless) {
      return true;
    }
  }
  return false;
}

bool LooksLikeIntegratedGpuName(std::string_view name) {
  const std::string lower = LowerAscii(name);
  return lower.find("radeon graphics") != std::string::npos ||
         lower.find("radeon(tm) graphics") != std::string::npos ||
         lower.find("uhd") != std::string::npos || lower.find("iris") != std::string::npos ||
         lower.find("vega") != std::string::npos;
}

bool LooksLikeNvidiaName(std::string_view name) {
  const std::string lower = LowerAscii(name);
  return lower.find("nvidia") != std::string::npos || lower.find("geforce") != std::string::npos ||
         lower.find("rtx") != std::string::npos || lower.find("gtx") != std::string::npos ||
         lower.find("quadro") != std::string::npos;
}

void ApplyLivePeerDetection(const CliOptions& opts, const CliRuntimeConfig& runtime,
                            common::HardwareProfileInput* profile) {
  if (profile == nullptr) {
    return;
  }
  const bool query_shim = !runtime.control_shim_override.empty() ||
                          (!runtime.hardware_profile_override.has_value() &&
                           opts.pipe_path.empty() && opts.tcp_endpoint.empty());
  if (!query_shim) {
    return;
  }

  const std::string shim_path = runtime.control_shim_override.empty()
                                    ? std::string(kDefaultControlShimPath)
                                    : runtime.control_shim_override;
  const uint32_t shim_timeout_ms = std::min<uint32_t>(opts.timeout_ms, 500U);
  const auto shim =
      QueryControlShimStatus(shim_path, std::chrono::milliseconds{shim_timeout_ms});
  if (!shim.has_value() || !shim->running || !shim->peers.is_array()) {
    return;
  }

  std::string detected_model;
  for (const auto& peer : shim->peers) {
    if (!peer.is_object()) {
      continue;
    }
    bool is_usb = false;
    if (const auto it = peer.find("connection_type"); it != peer.end()) {
      if (it->is_number_integer()) {
        is_usb = (it->get<int>() == static_cast<int>(common::ConnectionType::kUsb));
      } else if (it->is_string()) {
        is_usb = (LowerAscii(it->get<std::string>()) == "usb");
      }
    }
    std::string dev_name;
    if (const auto it = peer.find("device_name"); it != peer.end() && it->is_string()) {
      dev_name = TrimWhitespace(it->get<std::string>());
    }
    if (is_usb) {
      profile->hmd_usb_connected = true;
      if (!dev_name.empty()) {
        detected_model = dev_name;
      }
      break;
    }
    if (detected_model.empty() && !dev_name.empty()) {
      detected_model = dev_name;
    }
  }

  if (profile->hmd_model.empty() && !detected_model.empty()) {
    profile->hmd_model = std::move(detected_model);
  }
}

int32_t DefaultBitrateForTier(std::string_view tier) noexcept {
  if (tier == "smooth") return 20;
  if (tier == "sd") return 60;
  if (tier == "hd") return 100;
  return 150;
}

nlohmann::json DefaultBitrateMap() {
  return nlohmann::json{
      {"smooth", 20},  {"sd", 60},      {"hd", 100},     {"ultra", 150},
      {"uhd", 150},    {"uhdplus", 150}, {"legend", 150}, {"legendplus", 150},
  };
}

nlohmann::json DefaultSettingsSkeleton() {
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
  };
}

std::string ReadStringOr(const nlohmann::json& obj, const char* key, std::string_view fallback) {
  if (!obj.is_object()) {
    return std::string(fallback);
  }
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) {
    return std::string(fallback);
  }
  return it->get<std::string>();
}

bool ReadBoolOr(const nlohmann::json& obj, const char* key, bool fallback) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_boolean()) {
    return fallback;
  }
  return it->get<bool>();
}

double ReadDoubleOr(const nlohmann::json& obj, const char* key, double fallback) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) {
    return fallback;
  }
  const double v = it->get<double>();
  return std::isfinite(v) ? v : fallback;
}

int32_t SafeDoubleToInt32(double v, int32_t fallback) noexcept {
  constexpr double kMinI32 = static_cast<double>(std::numeric_limits<int32_t>::min());
  constexpr double kMaxI32 = static_cast<double>(std::numeric_limits<int32_t>::max());
  if (!std::isfinite(v) || v < kMinI32 || v > kMaxI32) {
    return fallback;
  }
  return static_cast<int32_t>(std::llround(v));
}

int32_t ReadIntOr(const nlohmann::json& obj, const char* key, int32_t fallback) {
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) {
    return fallback;
  }
  return SafeDoubleToInt32(it->get<double>(), fallback);
}

int32_t ReadTierBitrate(const nlohmann::json& game, std::string_view tier) {
  const int32_t fallback = DefaultBitrateForTier(tier);
  if (!game.is_object()) {
    return fallback;
  }
  const auto br_it = game.find("bitrate");
  if (br_it == game.end() || !br_it->is_object()) {
    return fallback;
  }
  const auto tier_it = br_it->find(std::string(tier));
  if (tier_it == br_it->end() || !tier_it->is_number()) {
    return fallback;
  }
  return SafeDoubleToInt32(tier_it->get<double>(), fallback);
}

double RoundTwoDecimals(double v) noexcept { return std::round(v * 100.0) / 100.0; }

std::vector<OptimalConfigChange> ComputeSettingsDiff(
    const nlohmann::json& current_doc, const common::OptimalStreamingRecommendation& rec,
    std::string_view target_res_key) {
  std::vector<OptimalConfigChange> changes;
  const nlohmann::json empty = nlohmann::json::object();
  const nlohmann::json& game =
      (current_doc.contains("game") && current_doc.at("game").is_object())
          ? current_doc.at("game")
          : empty;
  const nlohmann::json& desktop =
      (current_doc.contains("desktop") && current_doc.at("desktop").is_object())
          ? current_doc.at("desktop")
          : empty;
  const nlohmann::json& audio =
      (current_doc.contains("audio") && current_doc.at("audio").is_object())
          ? current_doc.at("audio")
          : empty;

  const std::string cur_res = ReadStringOr(game, "resolution", "sd");
  if (cur_res != target_res_key) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "resolution",
        .current_value = cur_res,
        .recommended_value = std::string(target_res_key),
    });
  }

  const std::string raw_codec = ReadStringOr(game, "codec", "avc");
  const int32_t cur_bit_depth = ReadIntOr(game, "bitDepth", 8);
  const std::string cur_codec =
      (raw_codec == "hevc" && cur_bit_depth == 10) ? "hevc_10bit" : raw_codec;
  if (cur_codec != rec.codec_id) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "codec",
        .current_value = cur_codec,
        .recommended_value = rec.codec_id,
    });
  }

  const int32_t cur_active_bitrate = ReadTierBitrate(game, cur_res);
  const int32_t cur_target_bitrate = ReadTierBitrate(game, target_res_key);
  if (cur_active_bitrate != rec.bitrate_mbps || cur_target_bitrate != rec.bitrate_mbps) {
    const int32_t displayed_current =
        (cur_active_bitrate != rec.bitrate_mbps) ? cur_active_bitrate : cur_target_bitrate;
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "bitrate",
        .current_value = displayed_current,
        .recommended_value = rec.bitrate_mbps,
    });
  }

  const bool cur_auto_bitrate = ReadBoolOr(game, "autoBitrate", true);
  if (cur_auto_bitrate != rec.auto_bitrate) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "autoBitrate",
        .current_value = cur_auto_bitrate,
        .recommended_value = rec.auto_bitrate,
    });
  }

  const int32_t cur_refresh = ReadIntOr(game, "refreshRate", 72);
  if (cur_refresh != rec.refresh_rate_hz) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "refreshRate",
        .current_value = cur_refresh,
        .recommended_value = rec.refresh_rate_hz,
    });
  }

  const bool cur_video_buffer = ReadBoolOr(game, "frameBuffer", true);
  if (cur_video_buffer != rec.video_buffer) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "videoBuffer",
        .current_value = cur_video_buffer,
        .recommended_value = rec.video_buffer,
    });
  }

  const bool cur_super_res = ReadBoolOr(game, "superResolution", false);
  if (cur_super_res != rec.super_resolution) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "superResolution",
        .current_value = cur_super_res,
        .recommended_value = rec.super_resolution,
    });
  }

  const bool cur_asw = ReadBoolOr(game, "asw", false);
  if (cur_asw != rec.asw) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "asw",
        .current_value = cur_asw,
        .recommended_value = rec.asw,
    });
  }

  const double cur_sharpen = RoundTwoDecimals(ReadDoubleOr(game, "sharpenRate", 75.0) / 100.0);
  if (std::fabs(cur_sharpen - rec.sharpen) > kFloatDiffEpsilon) {
    changes.push_back(OptimalConfigChange{
        .section = "game",
        .key = "sharpen",
        .current_value = cur_sharpen,
        .recommended_value = RoundTwoDecimals(rec.sharpen),
    });
  }

  const double cur_desktop_sharpen =
      RoundTwoDecimals(ReadDoubleOr(desktop, "sharpenRate", 0.0) / 100.0);
  if (std::fabs(cur_desktop_sharpen - rec.desktop_sharpen) > kFloatDiffEpsilon) {
    changes.push_back(OptimalConfigChange{
        .section = "desktop",
        .key = "desktopSharpen",
        .current_value = cur_desktop_sharpen,
        .recommended_value = RoundTwoDecimals(rec.desktop_sharpen),
    });
  }

  const double cur_anti_flicker =
      RoundTwoDecimals(std::fabs(ReadDoubleOr(desktop, "mipmapBias", -0.25)));
  if (std::fabs(cur_anti_flicker - rec.anti_flicker) > kFloatDiffEpsilon) {
    changes.push_back(OptimalConfigChange{
        .section = "desktop",
        .key = "antiFlicker",
        .current_value = cur_anti_flicker,
        .recommended_value = RoundTwoDecimals(rec.anti_flicker),
    });
  }

  const int32_t cur_latency = ReadIntOr(audio, "latency", 30);
  if (cur_latency != rec.audio_latency_ms) {
    changes.push_back(OptimalConfigChange{
        .section = "audio",
        .key = "latency",
        .current_value = cur_latency,
        .recommended_value = rec.audio_latency_ms,
    });
  }

  const bool cur_mic_denoise = ReadBoolOr(audio, "micDenoise", true);
  if (cur_mic_denoise != rec.mic_denoise) {
    changes.push_back(OptimalConfigChange{
        .section = "audio",
        .key = "micDenoise",
        .current_value = cur_mic_denoise,
        .recommended_value = rec.mic_denoise,
    });
  }

  const bool cur_spatial = ReadBoolOr(audio, "desktopSpatialAudioEnabled", true);
  if (cur_spatial != rec.desktop_spatial_audio) {
    changes.push_back(OptimalConfigChange{
        .section = "audio",
        .key = "desktopSpatialAudioEnabled",
        .current_value = cur_spatial,
        .recommended_value = rec.desktop_spatial_audio,
    });
  }

  return changes;
}

void ApplyRecommendationToSettingsJson(nlohmann::json* doc,
                                       const common::OptimalStreamingRecommendation& rec,
                                       std::string_view target_res_key) {
  if (doc == nullptr || !doc->is_object()) {
    return;
  }

  if (!doc->contains("game") || !doc->at("game").is_object()) {
    (*doc)["game"] = DefaultSettingsSkeleton()["game"];
  }
  if (!doc->contains("desktop") || !doc->at("desktop").is_object()) {
    (*doc)["desktop"] = DefaultSettingsSkeleton()["desktop"];
  }
  if (!doc->contains("audio") || !doc->at("audio").is_object()) {
    (*doc)["audio"] = DefaultSettingsSkeleton()["audio"];
  }

  auto& game = (*doc)["game"];
  game["resolution"] = std::string(target_res_key);

  std::string wire_codec = rec.codec_id;
  int32_t bit_depth = 8;
  if (rec.codec_id == "hevc_10bit") {
    wire_codec = "hevc";
    bit_depth = 10;
  }
  game["codec"] = wire_codec;
  game["bitDepth"] = bit_depth;

  if (!game.contains("bitrate") || !game["bitrate"].is_object()) {
    game["bitrate"] = DefaultBitrateMap();
  }
  const int32_t max_br =
      (wire_codec == "avc" && target_res_key != "smooth" && target_res_key != "sd") ? 1000 : 600;
  game["bitrate"][std::string(target_res_key)] = std::clamp(rec.bitrate_mbps, 20, max_br);

  game["autoBitrate"] = rec.auto_bitrate;
  game["refreshRate"] = rec.refresh_rate_hz;
  game["frameBuffer"] = rec.video_buffer;
  game["superResolution"] = rec.super_resolution;
  game["asw"] = rec.asw;
  game["sharpenRate"] =
      static_cast<int32_t>(std::lround(std::clamp(rec.sharpen, 0.0, 1.0) * 100.0));

  auto& desktop = (*doc)["desktop"];
  desktop["sharpenRate"] =
      static_cast<int32_t>(std::lround(std::clamp(rec.desktop_sharpen, 0.0, 1.0) * 100.0));
  const double clamped_af = std::clamp(RoundTwoDecimals(rec.anti_flicker), 0.0, 1.0);
  desktop["mipmapBias"] = (clamped_af == 0.0) ? 0.0 : -clamped_af;

  auto& audio = (*doc)["audio"];
  audio["latency"] = std::clamp(rec.audio_latency_ms, 0, 200);
  audio["micDenoise"] = rec.mic_denoise;
  audio["desktopSpatialAudioEnabled"] = rec.desktop_spatial_audio;
}

uint64_t GenerateRandomToken64() {
  uint64_t val = 0ULL;
  if (::getrandom(&val, sizeof(val), 0) == static_cast<ssize_t>(sizeof(val))) {
    return val;
  }
  std::random_device rd;
  return (static_cast<uint64_t>(rd()) << 32U) ^ static_cast<uint64_t>(rd());
}

bool EnsureSecureUidOwnedDir0700(const std::filesystem::path& dir) {
  if (dir.empty()) {
    return false;
  }
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    return false;
  }
  base::UniqueFd dir_fd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (!dir_fd.Valid()) {
    return false;
  }
  struct stat st {};
  if (::fstat(dir_fd.Get(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
    return false;
  }
  if ((st.st_mode & 0777) != 0700 && ::fchmod(dir_fd.Get(), 0700) != 0) {
    return false;
  }
  return true;
}

bool ReadRegularFileNoFollow(const std::filesystem::path& path, size_t max_bytes,
                             std::string* out_content, std::string* out_error) {
  base::UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd.Valid()) {
    if (out_error != nullptr) {
      *out_error = (errno == ELOOP)
                       ? ("Refusing to read symlink settings file: " + path.string())
                       : ("Failed to open settings file: " + path.string());
    }
    return false;
  }
  struct stat st {};
  if (::fstat(fd.Get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    if (out_error != nullptr) {
      *out_error = "Settings path is not a regular file: " + path.string();
    }
    return false;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
    if (out_error != nullptr) {
      *out_error = "Settings file exceeds maximum supported size: " + path.string();
    }
    return false;
  }

  out_content->clear();
  out_content->reserve(static_cast<size_t>(st.st_size));
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      if (out_content->size() + static_cast<size_t>(n) > max_bytes) {
        if (out_error != nullptr) {
          *out_error = "Settings file exceeds maximum supported size: " + path.string();
        }
        return false;
      }
      out_content->append(buf.data(), static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      if (out_error != nullptr) {
        *out_error = "Failed while reading settings file: " + path.string();
      }
      return false;
    }
  }
  return true;
}

bool WriteFileAtomic0600(const std::filesystem::path& path, std::string_view content) {
  struct stat target_st {};
  if (::lstat(path.c_str(), &target_st) == 0) {
    if (S_ISLNK(target_st.st_mode) || !S_ISREG(target_st.st_mode)) {
      return false;
    }
  }

  std::error_code ec;
  if (path.has_parent_path()) {
    const std::filesystem::path parent = path.parent_path();
    struct stat parent_st {};
    if (::lstat(parent.c_str(), &parent_st) == 0 && S_ISLNK(parent_st.st_mode)) {
      return false;
    }
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return false;
    }
  }

  // Create unpredictable 0600 temp file with O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC.
  std::filesystem::path tmp_path;
  int fd = -1;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const uint64_t seq = g_atomic_write_seq.fetch_add(1U, std::memory_order_relaxed);
    const uint64_t rand_tok = GenerateRandomToken64();
    char suffix[64] = {};
    std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu.%016llx",
                  static_cast<long>(::getpid()), static_cast<unsigned long long>(seq),
                  static_cast<unsigned long long>(rand_tok));
    tmp_path = path;
    tmp_path += suffix;
    fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
      break;
    }
    if (errno != EEXIST) {
      return false;
    }
  }
  if (fd < 0) {
    return false;
  }

  struct stat tmp_st {};
  if (::fstat(fd, &tmp_st) != 0 || !S_ISREG(tmp_st.st_mode) || tmp_st.st_uid != ::geteuid()) {
    (void)::close(fd);
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  (void)::fchmod(fd, 0600);

  size_t written = 0U;
  while (written < content.size()) {
    const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      (void)::close(fd);
      (void)::unlink(tmp_path.c_str());
      return false;
    }
    written += static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) {
    (void)::close(fd);
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  if (::close(fd) != 0) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }

  if (::lstat(path.c_str(), &target_st) == 0 && S_ISLNK(target_st.st_mode)) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }

  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  return true;
}

std::string FormatValueForHuman(std::string_view key, const nlohmann::json& val) {
  if (val.is_boolean()) {
    return val.get<bool>() ? "on" : "off";
  }
  if (val.is_string()) {
    return val.get<std::string>();
  }
  if (val.is_number_integer()) {
    const int64_t n = val.get<int64_t>();
    if (key == "bitrate") return std::to_string(n) + " Mbps";
    if (key == "refreshRate") return std::to_string(n) + " Hz";
    if (key == "latency") return std::to_string(n) + " ms";
    return std::to_string(n);
  }
  if (val.is_number_float()) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << val.get<double>();
    return oss.str();
  }
  return val.dump();
}

std::string FormatOptimizeHuman(const common::HardwareProfileInput& profile,
                                const common::OptimalStreamingRecommendation& rec,
                                std::string_view target_res_key,
                                const std::vector<OptimalConfigChange>& changes,
                                const std::string& settings_path, bool dry_run, bool applied) {
  std::ostringstream oss;
  oss << "OpenPICOConnect Hardware Auto-Optimize\n";
  oss << "Hardware  : " << rec.hardware_summary;
  if (profile.cpu_cores > 0U || profile.ram_mib > 0U) {
    oss << " (";
    if (profile.cpu_cores > 0U) {
      oss << profile.cpu_cores << " cores";
    }
    if (profile.ram_mib > 0U) {
      if (profile.cpu_cores > 0U) {
        oss << ", ";
      }
      const uint32_t ram_gb = (profile.ram_mib + 512U) / 1024U;
      oss << ram_gb << " GB RAM";
    }
    oss << ")";
  }
  oss << "\n";
  oss << "Profile   : tier=" << rec.tier_id << ", preset=" << target_res_key << " ("
      << rec.per_eye_width << "px/eye), codec=" << rec.codec_id << ", bitrate=" << rec.bitrate_mbps
      << " Mbps, refresh=" << rec.refresh_rate_hz << " Hz\n";
  oss << "Transport : " << rec.transport_profile;
  if (!profile.hmd_model.empty()) {
    oss << " (HMD: " << profile.hmd_model << ")";
  }
  oss << "\n";
  oss << "Config    : " << settings_path << "\n\n";

  if (changes.empty()) {
    oss << "Changes   : None (settings already match the optimal profile for this hardware)\n";
  } else {
    oss << "Recommended Changes (" << changes.size() << "):\n";
    oss << "  " << std::left << std::setw(9) << "Section" << std::setw(28) << "Setting"
        << std::setw(18) << "Current" << "Recommended\n";
    oss << "  " << std::left << std::setw(9) << "-------" << std::setw(28) << "-------"
        << std::setw(18) << "-------" << "-----------\n";
    for (const auto& ch : changes) {
      oss << "  " << std::left << std::setw(9) << ch.section << std::setw(28) << ch.key
          << std::setw(18) << FormatValueForHuman(ch.key, ch.current_value) << "-> "
          << FormatValueForHuman(ch.key, ch.recommended_value) << "\n";
    }
  }

  oss << "\nStatus    : ";
  if (dry_run) {
    oss << "Dry-run (no changes written; re-run without --dry-run to apply)\n";
  } else if (applied && !changes.empty()) {
    oss << "Applied " << changes.size() << " change(s) atomically to " << settings_path << "\n";
  } else if (applied) {
    oss << "Already optimal (no changes needed)\n";
  } else {
    oss << "Failed to write " << settings_path << "\n";
  }
  return oss.str();
}

}  // namespace

std::string ResolveDefaultSettingsPath() {
  if (const std::string xdg = ReadEnvOrEmpty("XDG_CONFIG_HOME"); !xdg.empty()) {
    return (std::filesystem::path(xdg) / "openpicoconnect" / "settings.json").string();
  }
  if (const std::string home = ReadEnvOrEmpty("HOME"); !home.empty()) {
    return (std::filesystem::path(home) / ".config" / "openpicoconnect" / "settings.json")
        .string();
  }
  std::error_code ec;
  std::filesystem::path tmp_root = std::filesystem::temp_directory_path(ec);
  if (ec || tmp_root.empty()) {
    tmp_root = "/tmp";
  }
  const std::string uid_str = std::to_string(static_cast<unsigned long>(::geteuid()));
  const std::filesystem::path secure_dir = tmp_root / ("openpicoconnect-config-" + uid_str);
  if (!EnsureSecureUidOwnedDir0700(secure_dir)) {
    return {};
  }
  return (secure_dir / "settings.json").string();
}

std::string NormalizeResolutionForSettings(
    const common::OptimalStreamingRecommendation& rec) noexcept {
  switch (rec.per_eye_width) {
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
    default:
      break;
  }
  if (rec.resolution_preset == "ultra_plus") {
    return "uhdplus";
  }
  return rec.resolution_preset.empty() ? std::string("sd") : rec.resolution_preset;
}

common::HardwareProfileInput ProbeLiveHardwareProfile(const CliOptions& opts,
                                                      const CliRuntimeConfig& runtime) {
  common::HardwareProfileInput profile{};
  if (runtime.hardware_profile_override.has_value()) {
    profile = *runtime.hardware_profile_override;
  } else {
    profile.cpu_cores = ProbeCpuLogicalCores();
    profile.ram_mib = ProbeSystemRamMib();
    profile.pc_wired_ethernet = ProbePcWiredEthernet();

    // 1. Hardware encoder probe (prefers discrete NVENC over VA-API iGPU on dual-GPU hosts).
    const auto encoders = media::video::ProbeSystemEncoders();
    bool nv_hevc10 = false;
    bool nv_av1 = false;
    std::string nv_enc_name;
    bool va_hevc10 = false;
    bool va_av1 = false;
    std::string va_enc_name;
    for (const auto& enc : encoders) {
      if (enc.backend == media::video::EncoderBackendType::kNvenc) {
        profile.has_nvenc = true;
        nv_hevc10 = nv_hevc10 || enc.supports_hevc_10bit;
        nv_av1 = nv_av1 || enc.supports_av1;
        if (nv_enc_name.empty() && !enc.gpu_name.empty()) {
          nv_enc_name = enc.gpu_name;
        }
      } else if (enc.backend == media::video::EncoderBackendType::kVaapi) {
        profile.has_vaapi = true;
        va_hevc10 = va_hevc10 || enc.supports_hevc_10bit;
        va_av1 = va_av1 || enc.supports_av1;
        if (va_enc_name.empty() && !enc.gpu_name.empty()) {
          va_enc_name = enc.gpu_name;
        }
      }
    }

    if (profile.has_nvenc) {
      profile.has_hevc_10bit = nv_hevc10;
      profile.has_av1 = nv_av1;
    } else if (profile.has_vaapi) {
      profile.has_hevc_10bit = va_hevc10;
      profile.has_av1 = va_av1;
    } else {
      const auto codec_report = capture::SystemInfo::ProbeHardwareCodecs();
      if (codec_report.summary.find("nvenc=yes") != std::string::npos) {
        profile.has_nvenc = true;
      }
      if (codec_report.summary.find("vaapi=yes") != std::string::npos) {
        profile.has_vaapi = true;
      }
      profile.has_av1 = codec_report.av1;
    }

    // 2. GPU name & real VRAM MiB (nvidia-smi + DRM sysfs + SystemInfo::GetGpus).
    const auto nv_smi = ProbeNvidiaSmiGpu();
    const uint32_t drm_vram_mib = ProbeMaxDrmSysfsVramMib();
    const auto gpus = capture::SystemInfo::GetGpus();

    if (profile.has_nvenc || nv_smi.has_value()) {
      if (nv_smi.has_value() && !nv_smi->name.empty()) {
        profile.gpu_name = nv_smi->name;
      } else if (!nv_enc_name.empty() && nv_enc_name != "NVIDIA NVENC GPU") {
        profile.gpu_name = nv_enc_name;
      } else {
        for (const auto& g : gpus) {
          if (LooksLikeNvidiaName(g)) {
            profile.gpu_name = g;
            break;
          }
        }
        if (profile.gpu_name.empty()) {
          profile.gpu_name = nv_enc_name;
        }
      }
      profile.gpu_vram_mib =
          (nv_smi.has_value() && nv_smi->vram_mib > 0U) ? nv_smi->vram_mib : drm_vram_mib;
    } else {
      for (const auto& g : gpus) {
        if (!LooksLikeIntegratedGpuName(g)) {
          profile.gpu_name = g;
          break;
        }
      }
      if (profile.gpu_name.empty() && !gpus.empty()) {
        profile.gpu_name = gpus.front();
      }
      if (profile.gpu_name.empty()) {
        profile.gpu_name = va_enc_name;
      }
      profile.gpu_vram_mib = drm_vram_mib;
    }
  }

  // 3. Auto-detect live connected USB peer & HMD model from openpico-server ControlShim.
  ApplyLivePeerDetection(opts, runtime, &profile);

  // 4. Explicit CLI flag overrides always win.
  if (opts.optimize_usb) {
    profile.hmd_usb_connected = true;
  }
  if (!opts.optimize_hmd_model.empty()) {
    profile.hmd_model = opts.optimize_hmd_model;
  }

  return profile;
}

CommandResult RunOptimizeCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const std::string settings_path_str = opts.optimize_config_path.empty()
                                            ? ResolveDefaultSettingsPath()
                                            : opts.optimize_config_path;
  if (settings_path_str.empty()) {
    CommandResult err{};
    err.exit_code = kExitError;
    err.json_output = {
        {"applied", false},
        {"dryRun", opts.optimize_dry_run},
        {"changedCount", 0U},
        {"settings_path", ""},
        {"error", "Failed to verify secure UID-owned fallback config directory"},
    };
    err.human_output = "Error: failed to verify secure UID-owned fallback config directory\n";
    return err;
  }
  const std::filesystem::path settings_path(settings_path_str);

  const common::HardwareProfileInput profile = ProbeLiveHardwareProfile(opts, runtime);
  const common::OptimalStreamingRecommendation rec = common::ComputeOptimalStreamingConfig(profile);
  const std::string target_res_key = NormalizeResolutionForSettings(rec);

  // Load existing settings.json safely (refusing symlinks & preserving unrelated keys).
  struct stat target_st {};
  const bool file_exists = (::lstat(settings_path.c_str(), &target_st) == 0);
  nlohmann::json settings_doc = DefaultSettingsSkeleton();
  if (file_exists) {
    std::string raw_json;
    std::string read_err;
    if (!ReadRegularFileNoFollow(settings_path, 1024U * 1024U, &raw_json, &read_err)) {
      CommandResult err{};
      err.exit_code = kExitError;
      err.json_output = {
          {"applied", false},
          {"dryRun", opts.optimize_dry_run},
          {"changedCount", 0U},
          {"settings_path", settings_path_str},
          {"error", read_err},
      };
      err.human_output = "Error: " + read_err + "\n";
      return err;
    }
    auto parsed = nlohmann::json::parse(raw_json.begin(), raw_json.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      CommandResult err{};
      err.exit_code = kExitError;
      err.json_output = {
          {"applied", false},
          {"dryRun", opts.optimize_dry_run},
          {"changedCount", 0U},
          {"settings_path", settings_path_str},
          {"error", "Invalid JSON object in settings file: " + settings_path_str},
      };
      err.human_output = "Error: invalid JSON in '" + settings_path_str +
                         "' (refusing to overwrite corrupt config)\n";
      return err;
    }
    settings_doc = std::move(parsed);
  }

  const std::vector<OptimalConfigChange> changes =
      ComputeSettingsDiff(settings_doc, rec, target_res_key);

  bool applied = false;
  std::string write_error;
  if (!opts.optimize_dry_run) {
    if (!changes.empty() || !file_exists) {
      ApplyRecommendationToSettingsJson(&settings_doc, rec, target_res_key);
      const std::string serialized =
          settings_doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
      if (WriteFileAtomic0600(settings_path, serialized)) {
        applied = true;
      } else {
        write_error = "Failed to atomically write settings file: " + settings_path_str;
      }
    } else {
      applied = true;
    }
  }

  nlohmann::json changes_json = nlohmann::json::array();
  for (const auto& ch : changes) {
    changes_json.push_back({
        {"section", ch.section},
        {"key", ch.key},
        {"currentValue", ch.current_value},
        {"recommendedValue", ch.recommended_value},
    });
  }

  CommandResult out{};
  out.exit_code = (!opts.optimize_dry_run && !applied) ? kExitError : kExitOk;
  out.json_output = {
      {"gpuTier", rec.tier_id},
      {"resolutionPreset", target_res_key},
      {"perEyeWidth", rec.per_eye_width},
      {"codecId", rec.codec_id},
      {"bitrateMbps", rec.bitrate_mbps},
      {"autoBitrate", rec.auto_bitrate},
      {"refreshRateHz", rec.refresh_rate_hz},
      {"videoBuffer", rec.video_buffer},
      {"superResolution", rec.super_resolution},
      {"asw", rec.asw},
      {"sharpen", RoundTwoDecimals(rec.sharpen)},
      {"desktopSharpen", RoundTwoDecimals(rec.desktop_sharpen)},
      {"antiFlicker", RoundTwoDecimals(rec.anti_flicker)},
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
      {"changes", std::move(changes_json)},
      {"applied", applied},
      {"dryRun", opts.optimize_dry_run},
      {"changedCount", changes.size()},
      {"settings_path", settings_path_str},
  };
  if (!write_error.empty()) {
    out.json_output["error"] = write_error;
  }

  out.human_output = FormatOptimizeHuman(profile, rec, target_res_key, changes, settings_path_str,
                                         opts.optimize_dry_run, applied);
  return out;
}

}  // namespace openpico::cli
