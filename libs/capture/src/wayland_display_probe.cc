#include "openpico/capture/wayland_display_probe.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/time_util.h"

namespace openpico::capture {
namespace {

constexpr uint32_t kProbeMaxDim = 16384u;
constexpr int kProbeTimeoutMs = 1500;
constexpr size_t kProbeMaxOutputBytes = 2u * 1024u * 1024u;
constexpr int64_t kProbeSigtermGraceMs = 100;
constexpr int64_t kProbeSigkillGraceMs = 200;

std::string TrimWhitespace(std::string_view s) {
  size_t begin = 0;
  while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin])) != 0) {
    ++begin;
  }
  size_t end = s.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1u])) != 0) {
    --end;
  }
  return std::string(s.substr(begin, end - begin));
}

bool HasNonEmptyEnv(const char* name) noexcept {
  const char* val = std::getenv(name);
  return val != nullptr && *val != '\0';
}

bool ContainsAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
  if (needle.empty() || needle.size() > haystack.size()) return false;
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      const auto a = static_cast<unsigned char>(haystack[i + j]);
      const auto b = static_cast<unsigned char>(needle[j]);
      if (std::tolower(a) != std::tolower(b)) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

DisplayType ClassifyDisplayType(std::string_view name) noexcept {
  if (IsPicoVirtualDisplayName(name)) return DisplayType::kVirtual;
  if (IsPicoPhysicalDisplayName(name)) return DisplayType::kPicoPhysical;
  return DisplayType::kPhysical;
}

uint32_t SanitizeRefreshHz(double raw_hz, bool allow_millihertz) noexcept {
  if (!std::isfinite(raw_hz) || raw_hz <= 0.0) return 60u;
  double hz = raw_hz;
  if (allow_millihertz && hz >= 1000.0) {
    hz /= 1000.0;
  }
  if (!std::isfinite(hz) || hz < 1.0 || hz > 1000.0) return 60u;
  return static_cast<uint32_t>(std::lround(hz));
}

double SanitizeScale(double raw_scale) noexcept {
  if (!std::isfinite(raw_scale) || raw_scale <= 0.0 || raw_scale > 16.0) return 1.0;
  return raw_scale;
}

bool IsValidDim(double w, double h) noexcept {
  return std::isfinite(w) && std::isfinite(h) && w >= 1.0 && h >= 1.0 &&
         w <= static_cast<double>(kProbeMaxDim) && h <= static_cast<double>(kProbeMaxDim);
}

uint32_t ParseTransformDegrees(const nlohmann::json& j) noexcept {
  if (j.is_number_integer()) {
    const int64_t t = j.get<int64_t>();
    switch (t & 3) {
      case 1:
        return 90u;
      case 2:
        return 180u;
      case 3:
        return 270u;
      default:
        return 0u;
    }
  }
  if (j.is_string()) {
    const std::string s = j.get<std::string>();
    if (s == "90" || s == "flipped-90") return 90u;
    if (s == "180" || s == "flipped-180") return 180u;
    if (s == "270" || s == "flipped-270") return 270u;
  }
  return 0u;
}

uint32_t ParseKscreenRotationDegrees(const nlohmann::json& j) noexcept {
  if (!j.is_number_integer()) return 0u;
  const int64_t rot = j.get<int64_t>();
  switch (rot) {
    case 2:
    case 90:
      return 90u;
    case 4:
    case 180:
      return 180u;
    case 8:
    case 270:
      return 270u;
    default:
      return 0u;
  }
}

std::string JsonIdToString(const nlohmann::json& j) {
  if (j.is_string()) return j.get<std::string>();
  if (j.is_number_integer()) return std::to_string(j.get<int64_t>());
  if (j.is_number_unsigned()) return std::to_string(j.get<uint64_t>());
  return {};
}

bool ParseModeString(std::string_view line, uint32_t* out_w, uint32_t* out_h,
                     double* out_hz = nullptr) noexcept {
  if (out_w == nullptr || out_h == nullptr) return false;
  const std::string trimmed = TrimWhitespace(line);
  if (trimmed.empty()) return false;
  const size_t x_pos = trimmed.find_first_of("xX");
  if (x_pos == std::string::npos || x_pos == 0u || x_pos + 1u >= trimmed.size()) return false;

  const std::string w_str = trimmed.substr(0u, x_pos);
  for (char c : w_str) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  }

  size_t h_end = x_pos + 1u;
  while (h_end < trimmed.size() && std::isdigit(static_cast<unsigned char>(trimmed[h_end])) != 0) {
    ++h_end;
  }
  if (h_end == x_pos + 1u) return false;
  const std::string h_str = trimmed.substr(x_pos + 1u, h_end - (x_pos + 1u));

  const unsigned long w_ul = std::strtoul(w_str.c_str(), nullptr, 10);
  const unsigned long h_ul = std::strtoul(h_str.c_str(), nullptr, 10);
  if (w_ul == 0ul || h_ul == 0ul || w_ul > kProbeMaxDim || h_ul > kProbeMaxDim) return false;

  *out_w = static_cast<uint32_t>(w_ul);
  *out_h = static_cast<uint32_t>(h_ul);

  if (out_hz != nullptr) {
    *out_hz = 0.0;
    const size_t at_pos = trimmed.find('@', h_end);
    if (at_pos != std::string::npos && at_pos + 1u < trimmed.size()) {
      char* end_ptr = nullptr;
      const double parsed_hz = std::strtod(trimmed.c_str() + at_pos + 1u, &end_ptr);
      if (end_ptr != trimmed.c_str() + at_pos + 1u && std::isfinite(parsed_hz) &&
          parsed_hz >= 1.0 && parsed_hz <= 1000.0) {
        *out_hz = parsed_hz;
      }
    }
  }
  return true;
}

size_t AddOrUpdateUniqueMode(std::vector<DisplayModeInfo>* modes, double w, double h,
                             bool preferred, double scale) {
  for (size_t i = 0; i < modes->size(); ++i) {
    if ((*modes)[i].width == w && (*modes)[i].height == h) {
      if (preferred) (*modes)[i].preferred = true;
      return i;
    }
  }
  if (modes->size() >= kMaxResolutionsPerDisplay) {
    return modes->size() - 1u;
  }
  modes->push_back(DisplayModeInfo{w, h, preferred, scale});
  return modes->size() - 1u;
}

std::string StripAnsiEscapes(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\x1b' && i + 1u < text.size() && text[i + 1u] == '[') {
      i += 2u;
      while (i < text.size() &&
             (std::isdigit(static_cast<unsigned char>(text[i])) != 0 || text[i] == ';')) {
        ++i;
      }
      continue;
    }
    out.push_back(text[i]);
  }
  return out;
}

std::string ReadFirstLineTrimmed(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) return {};
  std::string line;
  std::getline(in, line);
  return TrimWhitespace(line);
}

bool WaitAndReapProbeChild(pid_t pid, int64_t grace_ms, bool force_kill, int* out_status) {
  int status = 0;
  auto try_reap = [&]() -> int {
    while (true) {
      const pid_t r = ::waitpid(pid, &status, WNOHANG);
      if (r == pid) return 1;
      if (r == 0) return 0;
      if (errno == EINTR) continue;
      return -1;
    }
  };

  if (!force_kill) {
    const int64_t deadline = base::TimestampMs() + std::max<int64_t>(0, grace_ms);
    while (true) {
      const int rc = try_reap();
      if (rc == 1) {
        if (out_status != nullptr) *out_status = status;
        return true;
      }
      if (rc < 0) return false;
      if (base::TimestampMs() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    (void)::kill(pid, SIGTERM);
    const int64_t term_deadline = base::TimestampMs() + kProbeSigtermGraceMs;
    while (true) {
      const int rc = try_reap();
      if (rc != 0) {
        if (rc == 1 && out_status != nullptr) *out_status = status;
        return false;
      }
      if (base::TimestampMs() >= term_deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  (void)::kill(pid, SIGKILL);
  const int64_t kill_deadline = base::TimestampMs() + kProbeSigkillGraceMs;
  while (true) {
    const int rc = try_reap();
    if (rc != 0) {
      if (rc == 1 && out_status != nullptr) *out_status = status;
      return false;
    }
    if (base::TimestampMs() >= kill_deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

void EnsurePrimaryDisplay(std::vector<DisplayInfo>* displays) {
  if (displays == nullptr || displays->empty()) return;
  for (const auto& d : *displays) {
    if (d.primary) return;
  }
  for (auto& d : *displays) {
    if (d.coord_x == 0.0 && d.coord_y == 0.0) {
      d.primary = true;
      return;
    }
  }
  (*displays)[0].primary = true;
}

bool IsDrmConnectorDirName(std::string_view fname, std::string* out_connector) {
  if (!fname.starts_with("card")) return false;
  const size_t dash = fname.find('-');
  if (dash == std::string_view::npos || dash <= 4u || dash + 1u >= fname.size()) return false;
  for (size_t i = 4u; i < dash; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(fname[i]))) return false;
  }
  const std::string_view connector = fname.substr(dash + 1u);
  if (ContainsAsciiCaseInsensitive(connector, "writeback")) return false;
  if (out_connector != nullptr) {
    *out_connector = std::string(connector);
  }
  return true;
}

}  // namespace

std::vector<DisplayInfo> ParseHyprctlMonitorsJson(std::string_view json_text) {
  std::vector<DisplayInfo> displays;
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json_text);
  } catch (...) {
    return displays;
  }
  if (!root.is_array()) return displays;

  bool any_primary = false;
  for (const auto& mon : root) {
    if (!mon.is_object()) continue;
    if (mon.value("disabled", false)) continue;

    const double w = mon.value("width", 0.0);
    const double h = mon.value("height", 0.0);
    if (!IsValidDim(w, h)) continue;

    std::string label = mon.value("model", std::string{});
    if (label.empty()) label = mon.value("description", std::string{});
    if (label.empty()) label = mon.value("name", std::string{});
    if (label.empty()) label = "Hyprland Display " + std::to_string(displays.size() + 1u);

    DisplayInfo d{};
    d.name = std::move(label);
    d.type = ClassifyDisplayType(d.name);
    d.id = MakeCaptureObjectId(static_cast<uint32_t>(displays.size() + 1u), d.type);
    d.coord_x = mon.value("x", 0.0);
    d.coord_y = mon.value("y", 0.0);
    if (!std::isfinite(d.coord_x)) d.coord_x = 0.0;
    if (!std::isfinite(d.coord_y)) d.coord_y = 0.0;
    d.refresh_rate = SanitizeRefreshHz(mon.value("refreshRate", 60.0), false);
    if (mon.contains("transform")) {
      d.rotate_deg = ParseTransformDegrees(mon["transform"]);
    }
    const double scale = SanitizeScale(mon.value("scale", 1.0));
    if (!any_primary && mon.value("focused", false)) {
      d.primary = true;
      any_primary = true;
    }

    if (mon.contains("availableModes") && mon["availableModes"].is_array()) {
      for (const auto& entry : mon["availableModes"]) {
        if (!entry.is_string()) continue;
        uint32_t mw = 0;
        uint32_t mh = 0;
        if (ParseModeString(entry.get<std::string>(), &mw, &mh)) {
          (void)AddOrUpdateUniqueMode(&d.supported_resolutions, static_cast<double>(mw),
                                      static_cast<double>(mh), d.supported_resolutions.empty(),
                                      1.0);
        }
      }
    }

    const size_t cur_idx = AddOrUpdateUniqueMode(&d.supported_resolutions, w, h, true, scale);
    d.current_resolution_index = static_cast<uint64_t>(cur_idx);
    d.supported_resolutions[cur_idx].scale = scale;
    displays.push_back(std::move(d));
  }

  EnsurePrimaryDisplay(&displays);
  return displays;
}

std::vector<DisplayInfo> ParseSwayOutputsJson(std::string_view json_text) {
  std::vector<DisplayInfo> displays;
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json_text);
  } catch (...) {
    return displays;
  }
  if (!root.is_array()) return displays;

  size_t focused_idx = std::numeric_limits<size_t>::max();
  bool any_primary = false;
  for (const auto& out : root) {
    if (!out.is_object()) continue;
    if (out.contains("active") && out["active"].is_boolean() && !out["active"].get<bool>()) {
      continue;
    }

    const double scale = SanitizeScale(out.value("scale", 1.0));
    double cur_w = 0.0;
    double cur_h = 0.0;
    uint32_t refresh_hz = 60u;
    if (out.contains("current_mode") && out["current_mode"].is_object()) {
      const auto& cm = out["current_mode"];
      cur_w = cm.value("width", 0.0);
      cur_h = cm.value("height", 0.0);
      refresh_hz = SanitizeRefreshHz(cm.value("refresh", 60000.0), true);
    }

    double coord_x = 0.0;
    double coord_y = 0.0;
    if (out.contains("rect") && out["rect"].is_object()) {
      const auto& r = out["rect"];
      coord_x = r.value("x", 0.0);
      coord_y = r.value("y", 0.0);
      if (!IsValidDim(cur_w, cur_h)) {
        cur_w = std::round(r.value("width", 0.0) * scale);
        cur_h = std::round(r.value("height", 0.0) * scale);
      }
    }
    if (!IsValidDim(cur_w, cur_h)) continue;

    std::string label = out.value("model", std::string{});
    if (label.empty() || label == "Unknown") label = out.value("name", std::string{});
    if (label.empty()) label = "Sway Display " + std::to_string(displays.size() + 1u);

    DisplayInfo d{};
    d.name = std::move(label);
    d.type = ClassifyDisplayType(d.name);
    d.id = MakeCaptureObjectId(static_cast<uint32_t>(displays.size() + 1u), d.type);
    d.coord_x = std::isfinite(coord_x) ? coord_x : 0.0;
    d.coord_y = std::isfinite(coord_y) ? coord_y : 0.0;
    d.refresh_rate = refresh_hz;
    if (out.contains("transform")) {
      d.rotate_deg = ParseTransformDegrees(out["transform"]);
    }
    if (!any_primary && out.value("primary", false)) {
      d.primary = true;
      any_primary = true;
    }
    if (focused_idx == std::numeric_limits<size_t>::max() && out.value("focused", false)) {
      focused_idx = displays.size();
    }

    if (out.contains("modes") && out["modes"].is_array()) {
      for (const auto& m : out["modes"]) {
        if (!m.is_object()) continue;
        const double mw = m.value("width", 0.0);
        const double mh = m.value("height", 0.0);
        if (IsValidDim(mw, mh)) {
          (void)AddOrUpdateUniqueMode(&d.supported_resolutions, mw, mh,
                                      d.supported_resolutions.empty(), 1.0);
        }
      }
    }

    const size_t cur_idx = AddOrUpdateUniqueMode(&d.supported_resolutions, cur_w, cur_h, true,
                                                 scale);
    d.current_resolution_index = static_cast<uint64_t>(cur_idx);
    d.supported_resolutions[cur_idx].scale = scale;
    displays.push_back(std::move(d));
  }

  if (!any_primary && focused_idx < displays.size()) {
    displays[focused_idx].primary = true;
  }
  EnsurePrimaryDisplay(&displays);
  return displays;
}

std::vector<DisplayInfo> ParseKscreenDoctorJson(std::string_view json_text) {
  std::vector<DisplayInfo> displays;
  const std::string cleaned = StripAnsiEscapes(json_text);
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(cleaned);
  } catch (...) {
    return displays;
  }
  if (!root.is_object() || !root.contains("outputs") || !root["outputs"].is_array()) {
    return displays;
  }

  bool any_primary = false;
  int64_t best_priority = std::numeric_limits<int64_t>::max();
  size_t best_priority_idx = std::numeric_limits<size_t>::max();

  for (const auto& out : root["outputs"]) {
    if (!out.is_object()) continue;
    if (out.contains("connected") && out["connected"].is_boolean() &&
        !out["connected"].get<bool>()) {
      continue;
    }
    if (out.contains("enabled") && out["enabled"].is_boolean() && !out["enabled"].get<bool>()) {
      continue;
    }

    const double scale = SanitizeScale(out.value("scale", 1.0));
    const std::string cur_mode_id =
        out.contains("currentModeId") ? JsonIdToString(out["currentModeId"]) : std::string{};
    std::vector<std::string> pref_ids;
    if (out.contains("preferredModes") && out["preferredModes"].is_array()) {
      for (const auto& pid : out["preferredModes"]) {
        if (std::string id_s = JsonIdToString(pid); !id_s.empty()) {
          pref_ids.push_back(std::move(id_s));
        }
      }
    }

    std::vector<DisplayModeInfo> modes;
    double active_w = 0.0;
    double active_h = 0.0;
    uint32_t refresh_hz = 60u;
    size_t current_idx = 0u;
    bool found_current = false;

    if (out.contains("modes") && out["modes"].is_array()) {
      for (const auto& m : out["modes"]) {
        if (!m.is_object() || !m.contains("size") || !m["size"].is_object()) continue;
        const double mw = m["size"].value("width", 0.0);
        const double mh = m["size"].value("height", 0.0);
        if (!IsValidDim(mw, mh)) continue;

        const std::string mid = m.contains("id") ? JsonIdToString(m["id"]) : std::string{};
        const bool is_pref =
            !mid.empty() && std::find(pref_ids.begin(), pref_ids.end(), mid) != pref_ids.end();
        const size_t idx = AddOrUpdateUniqueMode(&modes, mw, mh, is_pref, 1.0);
        if (!cur_mode_id.empty() && mid == cur_mode_id) {
          active_w = mw;
          active_h = mh;
          refresh_hz = SanitizeRefreshHz(m.value("refreshRate", 60.0), false);
          current_idx = idx;
          found_current = true;
        }
      }
    }

    if (!found_current && out.contains("size") && out["size"].is_object()) {
      const double sw = out["size"].value("width", 0.0);
      const double sh = out["size"].value("height", 0.0);
      if (IsValidDim(sw, sh)) {
        active_w = sw;
        active_h = sh;
        current_idx = AddOrUpdateUniqueMode(&modes, sw, sh, true, scale);
        found_current = true;
      }
    }
    if (!found_current && !modes.empty()) {
      active_w = modes[0].width;
      active_h = modes[0].height;
      current_idx = 0u;
      found_current = true;
    }
    if (!found_current || !IsValidDim(active_w, active_h)) continue;

    modes[current_idx].scale = scale;

    std::string label = out.value("name", std::string{});
    if (label.empty()) label = "KDE Display " + std::to_string(displays.size() + 1u);

    DisplayInfo d{};
    d.name = std::move(label);
    d.type = ClassifyDisplayType(d.name);
    d.id = MakeCaptureObjectId(static_cast<uint32_t>(displays.size() + 1u), d.type);
    if (out.contains("pos") && out["pos"].is_object()) {
      const double px = out["pos"].value("x", 0.0);
      const double py = out["pos"].value("y", 0.0);
      d.coord_x = std::isfinite(px) ? px : 0.0;
      d.coord_y = std::isfinite(py) ? py : 0.0;
    }
    if (out.contains("rotation")) {
      d.rotate_deg = ParseKscreenRotationDegrees(out["rotation"]);
    }
    d.refresh_rate = refresh_hz;
    d.current_resolution_index = static_cast<uint64_t>(current_idx);
    d.supported_resolutions = std::move(modes);

    if (!any_primary && out.value("primary", false)) {
      d.primary = true;
      any_primary = true;
    }
    if (out.contains("priority") && out["priority"].is_number_integer()) {
      const int64_t prio = out["priority"].get<int64_t>();
      if (prio > 0 && prio < best_priority) {
        best_priority = prio;
        best_priority_idx = displays.size();
      }
    }
    displays.push_back(std::move(d));
  }

  if (!any_primary && best_priority_idx < displays.size()) {
    displays[best_priority_idx].primary = true;
  }
  EnsurePrimaryDisplay(&displays);
  return displays;
}

std::vector<DisplayInfo> ParseWlrRandrJson(std::string_view json_text) {
  std::vector<DisplayInfo> displays;
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json_text);
  } catch (...) {
    return displays;
  }
  if (!root.is_array()) return displays;

  for (const auto& out : root) {
    if (!out.is_object()) continue;
    if (out.contains("enabled") && out["enabled"].is_boolean() && !out["enabled"].get<bool>()) {
      continue;
    }

    const double scale = SanitizeScale(out.value("scale", 1.0));
    std::vector<DisplayModeInfo> modes;
    size_t current_idx = 0u;
    bool found_current = false;
    uint32_t refresh_hz = 60u;

    if (out.contains("modes") && out["modes"].is_array()) {
      for (const auto& m : out["modes"]) {
        if (!m.is_object()) continue;
        const double mw = m.value("width", 0.0);
        const double mh = m.value("height", 0.0);
        if (!IsValidDim(mw, mh)) continue;

        const bool is_pref = m.value("preferred", false);
        const bool is_cur = m.value("current", false);
        const size_t idx = AddOrUpdateUniqueMode(&modes, mw, mh, is_pref, 1.0);
        if (is_cur) {
          current_idx = idx;
          found_current = true;
          refresh_hz = SanitizeRefreshHz(m.value("refresh", 60.0), false);
        }
      }
    }
    if (modes.empty()) continue;
    if (!found_current) {
      current_idx = 0u;
    }
    modes[current_idx].scale = scale;

    std::string label = out.value("model", std::string{});
    if (label.empty()) label = out.value("description", std::string{});
    if (label.empty()) label = out.value("name", std::string{});
    if (label.empty()) label = "Wayland Output " + std::to_string(displays.size() + 1u);

    DisplayInfo d{};
    d.name = std::move(label);
    d.type = ClassifyDisplayType(d.name);
    d.id = MakeCaptureObjectId(static_cast<uint32_t>(displays.size() + 1u), d.type);
    if (out.contains("position") && out["position"].is_object()) {
      const double px = out["position"].value("x", 0.0);
      const double py = out["position"].value("y", 0.0);
      d.coord_x = std::isfinite(px) ? px : 0.0;
      d.coord_y = std::isfinite(py) ? py : 0.0;
    }
    if (out.contains("transform")) {
      d.rotate_deg = ParseTransformDegrees(out["transform"]);
    }
    d.refresh_rate = refresh_hz;
    d.current_resolution_index = static_cast<uint64_t>(current_idx);
    d.supported_resolutions = std::move(modes);
    displays.push_back(std::move(d));
  }

  EnsurePrimaryDisplay(&displays);
  return displays;
}

std::vector<DisplayInfo> EnumerateDrmSysfsDisplays(const std::filesystem::path& drm_root) {
  std::vector<DisplayInfo> displays;
  std::error_code ec;
  if (drm_root.empty() || !std::filesystem::exists(drm_root, ec)) return displays;

  struct ConnectorEntry {
    std::string fname;
    std::string connector_name;
    std::filesystem::path path;
  };
  std::vector<ConnectorEntry> entries;
  for (const auto& entry : std::filesystem::directory_iterator(drm_root, ec)) {
    const std::string fname = entry.path().filename().string();
    std::string connector;
    if (IsDrmConnectorDirName(fname, &connector)) {
      entries.push_back(ConnectorEntry{fname, std::move(connector), entry.path()});
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const ConnectorEntry& a, const ConnectorEntry& b) { return a.fname < b.fname; });

  double next_coord_x = 0.0;
  for (const auto& entry : entries) {
    const std::string status = ReadFirstLineTrimmed(entry.path / "status");
    if (status != "connected") continue;

    const std::filesystem::path enabled_path = entry.path / "enabled";
    if (std::filesystem::exists(enabled_path, ec)) {
      const std::string enabled = ReadFirstLineTrimmed(enabled_path);
      if (!enabled.empty() && enabled != "enabled") continue;
    }

    std::ifstream modes_in(entry.path / "modes");
    if (!modes_in.is_open()) continue;

    std::vector<DisplayModeInfo> modes;
    uint32_t refresh_hz = 60u;
    bool got_refresh = false;
    std::string line;
    while (std::getline(modes_in, line)) {
      uint32_t mw = 0;
      uint32_t mh = 0;
      double hz = 0.0;
      if (ParseModeString(line, &mw, &mh, &hz)) {
        const bool is_first = modes.empty();
        (void)AddOrUpdateUniqueMode(&modes, static_cast<double>(mw), static_cast<double>(mh),
                                    is_first, 1.0);
        if (!got_refresh && hz >= 1.0) {
          refresh_hz = SanitizeRefreshHz(hz, false);
          got_refresh = true;
        }
      }
    }
    if (modes.empty()) continue;

    DisplayInfo d{};
    d.name = entry.connector_name;
    d.type = ClassifyDisplayType(d.name);
    d.id = MakeCaptureObjectId(static_cast<uint32_t>(displays.size() + 1u), d.type);
    d.primary = displays.empty();
    d.coord_x = next_coord_x;
    d.coord_y = 0.0;
    d.refresh_rate = refresh_hz;
    d.current_resolution_index = 0u;
    next_coord_x += modes[0].width;
    d.supported_resolutions = std::move(modes);
    displays.push_back(std::move(d));
  }

  EnsurePrimaryDisplay(&displays);
  return displays;
}

std::vector<DisplayInfo> ProbeWaylandCompositorDisplays() {
  std::string output;

  // 1. Hyprland (HYPRLAND_INSTANCE_SIGNATURE set -> `hyprctl -j monitors`).
  if (HasNonEmptyEnv("HYPRLAND_INSTANCE_SIGNATURE") && detail::IsExecutableInPath("hyprctl")) {
    const char* const argv[] = {"hyprctl", "-j", "monitors", nullptr};
    if (detail::RunDisplayProbeCommand(argv, kProbeTimeoutMs, kProbeMaxOutputBytes, &output)) {
      if (auto displays = ParseHyprctlMonitorsJson(output); !displays.empty()) {
        return displays;
      }
    }
  }

  // 2. Sway / i3-compat (SWAYSOCK set -> `swaymsg -t get_outputs`).
  if (HasNonEmptyEnv("SWAYSOCK") && detail::IsExecutableInPath("swaymsg")) {
    const char* const argv[] = {"swaymsg", "-t", "get_outputs", nullptr};
    if (detail::RunDisplayProbeCommand(argv, kProbeTimeoutMs, kProbeMaxOutputBytes, &output)) {
      if (auto displays = ParseSwayOutputsJson(output); !displays.empty()) {
        return displays;
      }
    }
  }

  // 3. KDE Plasma 6 / KWin (`kscreen-doctor -j` when desktop is KDE/Plasma or tool exists).
  const char* desktop_env = std::getenv("XDG_CURRENT_DESKTOP");
  const std::string_view desktop = desktop_env != nullptr ? std::string_view(desktop_env) : "";
  const bool prefer_kde = ContainsAsciiCaseInsensitive(desktop, "kde") ||
                          ContainsAsciiCaseInsensitive(desktop, "plasma");
  if ((prefer_kde || detail::IsExecutableInPath("kscreen-doctor")) &&
      detail::IsExecutableInPath("kscreen-doctor")) {
    const char* const argv[] = {"kscreen-doctor", "-j", nullptr};
    if (detail::RunDisplayProbeCommand(argv, kProbeTimeoutMs, kProbeMaxOutputBytes, &output)) {
      if (auto displays = ParseKscreenDoctorJson(output); !displays.empty()) {
        return displays;
      }
    }
  }

  // 4. Generic wlroots (`wlr-randr --json`).
  if (detail::IsExecutableInPath("wlr-randr")) {
    const char* const argv[] = {"wlr-randr", "--json", nullptr};
    if (detail::RunDisplayProbeCommand(argv, kProbeTimeoutMs, kProbeMaxOutputBytes, &output)) {
      if (auto displays = ParseWlrRandrJson(output); !displays.empty()) {
        return displays;
      }
    }
  }

  // 5. Zero-dependency Linux kernel DRM sysfs fallback (COSMIC, NixOS, SteamOS, minimal WMs).
  return EnumerateDrmSysfsDisplays("/sys/class/drm");
}

namespace detail {

bool IsExecutableInPath(std::string_view executable) {
  if (executable.empty()) return false;
  if (executable.find('/') != std::string_view::npos) {
    const std::string full(executable);
    struct stat st{};
    return ::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
           ::access(full.c_str(), X_OK) == 0;
  }
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr || *path_env == '\0') return false;

  const std::string_view paths(path_env);
  size_t pos = 0;
  while (pos <= paths.size()) {
    const size_t colon = paths.find(':', pos);
    const std::string_view dir =
        (colon == std::string_view::npos) ? paths.substr(pos) : paths.substr(pos, colon - pos);
    if (!dir.empty()) {
      std::string candidate(dir);
      if (candidate.back() != '/') candidate.push_back('/');
      candidate.append(executable.data(), executable.size());
      struct stat st{};
      if (::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          ::access(candidate.c_str(), X_OK) == 0) {
        return true;
      }
    }
    if (colon == std::string_view::npos) break;
    pos = colon + 1u;
  }
  return false;
}

bool RunDisplayProbeCommand(const char* const argv[], int timeout_ms, size_t max_bytes,
                            std::string* out) {
  if (argv == nullptr || argv[0] == nullptr || out == nullptr || timeout_ms <= 0 ||
      max_bytes == 0u) {
    return false;
  }
  int pipe_fd[2] = {-1, -1};
  if (::pipe2(pipe_fd, O_CLOEXEC) != 0) return false;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipe_fd[0]);
    ::close(pipe_fd[1]);
    return false;
  }
  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    (void)::dup2(pipe_fd[1], STDOUT_FILENO);
    ::close(pipe_fd[0]);
    ::close(pipe_fd[1]);
    ::execvp(argv[0], const_cast<char* const*>(argv));
    ::_exit(127);
  }

  ::close(pipe_fd[1]);
  const int flags = ::fcntl(pipe_fd[0], F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(pipe_fd[0], F_SETFL, flags | O_NONBLOCK);
  }

  std::string buf;
  bool timed_out = false;
  bool overflow = false;
  const int64_t deadline = base::TimestampMs() + static_cast<int64_t>(timeout_ms);
  char chunk[4096];

  while (true) {
    const int64_t rem_ms = deadline - base::TimestampMs();
    if (rem_ms <= 0) {
      timed_out = true;
      break;
    }
    pollfd pfd{};
    pfd.fd = pipe_fd[0];
    pfd.events = POLLIN;
    const int prc = ::poll(&pfd, 1, static_cast<int>(rem_ms));
    if (prc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (prc == 0) {
      timed_out = true;
      break;
    }
    const ssize_t n = ::read(pipe_fd[0], chunk, sizeof(chunk));
    if (n > 0) {
      if (buf.size() + static_cast<size_t>(n) > max_bytes) {
        overflow = true;
        break;
      }
      buf.append(chunk, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      break;
    }
  }
  ::close(pipe_fd[0]);

  int status = 0;
  const int64_t exit_grace_ms = std::max<int64_t>(50, deadline - base::TimestampMs());
  const bool reaped = WaitAndReapProbeChild(pid, exit_grace_ms, timed_out || overflow, &status);
  if (timed_out || overflow || !reaped) return false;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return false;
  *out = std::move(buf);
  return true;
}

std::string ParseOsReleaseValueFromText(std::string_view content, std::string_view key) {
  if (key.empty()) return {};
  const std::string prefix = std::string(key) + "=";
  size_t pos = 0;
  while (pos < content.size()) {
    const size_t nl = content.find('\n', pos);
    std::string_view line =
        (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1u);
    }
    if (line.starts_with(prefix)) {
      std::string_view raw = line.substr(prefix.size());
      if (raw.size() >= 2u && raw.front() == '"' && raw.back() == '"') {
        raw = raw.substr(1u, raw.size() - 2u);
        std::string unescaped;
        unescaped.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
          if (raw[i] == '\\' && i + 1u < raw.size()) {
            const char next = raw[i + 1u];
            if (next == '"' || next == '\\' || next == '$' || next == '`') {
              unescaped.push_back(next);
              ++i;
              continue;
            }
          }
          unescaped.push_back(raw[i]);
        }
        return unescaped;
      }
      if (raw.size() >= 2u && raw.front() == '\'' && raw.back() == '\'') {
        return std::string(raw.substr(1u, raw.size() - 2u));
      }
      return std::string(raw);
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1u;
  }
  return {};
}

std::string_view FormatUinputFailureHint(int errnum) noexcept {
  if (errnum == ENOENT || errnum == ENODEV) {
    return " (hint: load the uinput kernel module via 'sudo modprobe uinput' and install "
           "openpico-uinput.conf in /usr/lib/modules-load.d/)";
  }
  if (errnum == EACCES || errnum == EPERM) {
    return " (hint: install/reload 99-pico-vr.rules via 'sudo udevadm control --reload-rules && "
           "sudo udevadm trigger /dev/uinput' or verify /dev/uinput uaccess ACL)";
  }
  return {};
}

}  // namespace detail
}  // namespace openpico::capture
