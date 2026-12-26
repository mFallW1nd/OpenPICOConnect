#include "openpico/capture/virtual_display_manager.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/capture/wayland_display_probe.h"

#if defined(OPENPICO_HAS_GIO)
#include <gio/gio.h>
#endif

#if defined(OPENPICO_HAS_X11)
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#endif

namespace openpico::capture {
namespace {

constexpr double kResolutionMatchEpsilon = 0.001;
constexpr double kEdgeTouchEpsilon = 1e-6;
constexpr uint32_t kPortalSourceVirtualBit = 4u;
constexpr int kVirtualDisplayCmdTimeoutMs = 2000;
constexpr size_t kVirtualDisplayCmdMaxOutputBytes = 512u * 1024u;
constexpr uint32_t kVirtualDisplayMinPixelDim = 64u;
constexpr int32_t kVirtualDisplayMaxOriginCoord = 65536;
constexpr size_t kMaxCompositorOutputNameLen = 64u;

bool IsSafeCompositorOutputName(std::string_view name) noexcept {
  if (name.empty() || name.size() > kMaxCompositorOutputNameLen) {
    return false;
  }
  for (const char ch : name) {
    const auto u = static_cast<unsigned char>(ch);
    const bool ok = std::isalnum(u) != 0 || ch == '-' || ch == '_' || ch == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool IsSafeSwayHeadlessOutputName(std::string_view name) noexcept {
  return name.starts_with("HEADLESS-") && name.size() > 9u && IsSafeCompositorOutputName(name);
}

bool HasNonEmptyEnvVar(const char* name) noexcept {
  const char* val = std::getenv(name);
  return val != nullptr && *val != '\0';
}

uint32_t SanitizeVirtualFps(uint32_t fps) noexcept {
  if (fps >= 1u && fps <= 240u) return fps;
  return 60u;
}

uint32_t ClampBackingDimension(double logical_dim, double scale, uint32_t max_dim) noexcept {
  const double safe_scale =
      (std::isfinite(scale) && scale > 0.0) ? std::clamp(scale, 0.25, 4.0) : 1.0;
  const double raw = std::isfinite(logical_dim) ? (logical_dim * safe_scale) : 0.0;
  const double clamped = std::clamp(raw, static_cast<double>(kVirtualDisplayMinPixelDim),
                                    static_cast<double>(max_dim));
  return static_cast<uint32_t>(std::lround(clamped));
}

std::string FormatScaleDecimal(double scale) {
  const double clamped =
      (std::isfinite(scale) && scale > 0.0) ? std::clamp(scale, 0.25, 4.0) : 1.0;
  const auto hundredths = static_cast<int32_t>(std::lround(clamped * 100.0));
  const int32_t whole = hundredths / 100;
  const int32_t frac = hundredths % 100;
  if (frac == 0) {
    return std::to_string(whole);
  }
  if ((frac % 10) == 0) {
    return std::to_string(whole) + "." + std::to_string(frac / 10);
  }
  std::string frac_str = std::to_string(frac);
  if (frac < 10) {
    frac_str.insert(frac_str.begin(), '0');
  }
  return std::to_string(whole) + "." + frac_str;
}

bool DefaultRunVirtualDisplayCommand(const std::vector<std::string>& argv, int timeout_ms,
                                     std::string* stdout_out) {
  if (argv.empty()) return false;
  std::vector<const char*> c_argv;
  c_argv.reserve(argv.size() + 1u);
  for (const auto& arg : argv) {
    c_argv.push_back(arg.c_str());
  }
  c_argv.push_back(nullptr);
  std::string ignored;
  std::string* target = stdout_out != nullptr ? stdout_out : &ignored;
  return detail::RunDisplayProbeCommand(c_argv.data(), timeout_ms,
                                        kVirtualDisplayCmdMaxOutputBytes, target);
}

uint32_t QueryScreenCastAvailableSourceTypes() {
#if defined(OPENPICO_HAS_GIO)
  GError* err = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
    err = nullptr;
  }
  if (bus == nullptr) return 0u;

  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", "org.freedesktop.portal.ScreenCast", "AvailableSourceTypes"),
      G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
  g_object_unref(bus);
  if (err != nullptr) {
    g_error_free(err);
    return 0u;
  }
  if (reply == nullptr) return 0u;

  uint32_t value = 0u;
  GVariant* inner = nullptr;
  g_variant_get(reply, "(v)", &inner);
  if (inner != nullptr) {
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
      value = static_cast<uint32_t>(g_variant_get_uint32(inner));
    }
    g_variant_unref(inner);
  }
  g_variant_unref(reply);
  return value;
#else
  return 0u;
#endif
}

std::string ToLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

bool RectsOverlap(double ax, double ay, double aw, double ah, double bx, double by, double bw,
                  double bh) noexcept {
  return (ax + aw > bx + kEdgeTouchEpsilon) && (bx + bw > ax + kEdgeTouchEpsilon) &&
         (ay + ah > by + kEdgeTouchEpsilon) && (by + bh > ay + kEdgeTouchEpsilon);
}

double SharedEdgeLength(double ax, double ay, double aw, double ah, double bx, double by,
                        double bw, double bh) noexcept {
  double shared = 0.0;
  // Vertical shared edge (a right == b left OR b right == a left).
  if (std::abs((ax + aw) - bx) <= kEdgeTouchEpsilon ||
      std::abs((bx + bw) - ax) <= kEdgeTouchEpsilon) {
    const double overlap = std::min(ay + ah, by + bh) - std::max(ay, by);
    if (overlap > 0.0) shared += overlap;
  }
  // Horizontal shared edge (a bottom == b top OR b bottom == a top).
  if (std::abs((ay + ah) - by) <= kEdgeTouchEpsilon ||
      std::abs((by + bh) - ay) <= kEdgeTouchEpsilon) {
    const double overlap = std::min(ax + aw, bx + bw) - std::max(ax, bx);
    if (overlap > 0.0) shared += overlap;
  }
  return shared;
}

class HeadlessVirtualDisplayBackend final : public IVirtualDisplayBackend {
 public:
  [[nodiscard]] std::string_view Name() const noexcept override { return "headless"; }

  bool CreateVirtualDisplay(uint32_t slot_index, std::string_view /*name*/, uint32_t /*fps*/,
                            uint32_t* out_raw_id) override {
    if (out_raw_id == nullptr || slot_index >= kMaxVirtualDisplays) return false;
    *out_raw_id = 0x7000u + slot_index;
    return true;
  }

  bool DestroyVirtualDisplay(uint32_t /*raw_id*/) override { return true; }

  bool ApplyResolution(uint64_t /*display_id*/, double width, double height,
                       double scale) override {
    return width > 0.0 && height > 0.0 && scale > 0.0;
  }

  bool ApplyOrigins(const std::vector<DisplayOrigin>& origins) override { return !origins.empty(); }

  bool ApplyPrivacy(uint64_t display_id, PrivacyState state) override {
    if (state == PrivacyState::kOff) {
      return true;
    }
    // OPENPICO_OPTIONAL_BACKEND: Wayland compositors do not expose physical monitor blanking.
    OPENPICO_LOG_WARN(
        "HeadlessVirtualDisplayBackend: screen privacy (state={}) is unsupported on "
        "Wayland/headless display {}",
        static_cast<int32_t>(state), display_id);
    return false;
  }

  void RestoreAllPrivacy() override {}
};

#if defined(OPENPICO_HAS_X11)
class X11VirtualDisplayBackend final : public IVirtualDisplayBackend {
 public:
  ~X11VirtualDisplayBackend() override { RestoreAllPrivacy(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "x11-xrandr"; }

  bool CreateVirtualDisplay(uint32_t slot_index, std::string_view /*name*/, uint32_t /*fps*/,
                            uint32_t* out_raw_id) override {
    if (out_raw_id == nullptr || slot_index >= kMaxVirtualDisplays) return false;
    *out_raw_id = 0x7100u + slot_index;
    return true;
  }

  bool DestroyVirtualDisplay(uint32_t /*raw_id*/) override { return true; }

  bool ApplyResolution(uint64_t /*display_id*/, double width, double height,
                       double scale) override {
    return width > 0.0 && height > 0.0 && scale > 0.0;
  }

  bool ApplyOrigins(const std::vector<DisplayOrigin>& origins) override { return !origins.empty(); }

  bool ApplyPrivacy(uint64_t display_id, PrivacyState state) override {
    Display* dpy = XOpenDisplay(nullptr);
    if (dpy == nullptr) {
      return state == PrivacyState::kOff || state == PrivacyState::kBlank ||
             state == PrivacyState::kCloseMirror;
    }
    const Window root = DefaultRootWindow(dpy);
    XRRScreenResources* res = XRRGetScreenResourcesCurrent(dpy, root);
    if (res == nullptr) {
      XCloseDisplay(dpy);
      return false;
    }
    const uint32_t raw_id = ExtractRawDisplayId(display_id);
    RRCrtc target_crtc = 0;
    for (int i = 0; i < res->noutput; ++i) {
      if (static_cast<uint32_t>(res->outputs[i]) == raw_id) {
        XRROutputInfo* out_info = XRRGetOutputInfo(dpy, res, res->outputs[i]);
        if (out_info != nullptr) {
          target_crtc = out_info->crtc;
          XRRFreeOutputInfo(out_info);
        }
        break;
      }
    }
    bool ok = true;
    if (target_crtc != 0) {
      if (state == PrivacyState::kOff) {
        auto it = saved_gammas_.find(target_crtc);
        if (it != saved_gammas_.end()) {
          XRRCrtcGamma* gamma = XRRAllocGamma(static_cast<int>(it->second.red.size()));
          if (gamma != nullptr) {
            std::memcpy(gamma->red, it->second.red.data(),
                        it->second.red.size() * sizeof(unsigned short));
            std::memcpy(gamma->green, it->second.green.data(),
                        it->second.green.size() * sizeof(unsigned short));
            std::memcpy(gamma->blue, it->second.blue.data(),
                        it->second.blue.size() * sizeof(unsigned short));
            XRRSetCrtcGamma(dpy, target_crtc, gamma);
            XRRFreeGamma(gamma);
          }
          saved_gammas_.erase(it);
        }
      } else {
        if (!saved_gammas_.contains(target_crtc)) {
          XRRCrtcGamma* cur = XRRGetCrtcGamma(dpy, target_crtc);
          if (cur != nullptr) {
            if (cur->size > 0) {
              SavedGamma sg;
              sg.red.assign(cur->red, cur->red + cur->size);
              sg.green.assign(cur->green, cur->green + cur->size);
              sg.blue.assign(cur->blue, cur->blue + cur->size);
              saved_gammas_.emplace(target_crtc, std::move(sg));
            }
            XRRFreeGamma(cur);
          }
        }
        const int gsize = XRRGetCrtcGammaSize(dpy, target_crtc);
        if (gsize > 0) {
          XRRCrtcGamma* blank = XRRAllocGamma(gsize);
          if (blank != nullptr) {
            std::memset(blank->red, 0, static_cast<size_t>(gsize) * sizeof(unsigned short));
            std::memset(blank->green, 0, static_cast<size_t>(gsize) * sizeof(unsigned short));
            std::memset(blank->blue, 0, static_cast<size_t>(gsize) * sizeof(unsigned short));
            XRRSetCrtcGamma(dpy, target_crtc, blank);
            XRRFreeGamma(blank);
          }
        }
      }
      XSync(dpy, False);
    }
    XRRFreeScreenResources(res);
    XCloseDisplay(dpy);
    return ok;
  }

  void RestoreAllPrivacy() override {
    if (saved_gammas_.empty()) return;
    Display* dpy = XOpenDisplay(nullptr);
    if (dpy == nullptr) {
      saved_gammas_.clear();
      return;
    }
    for (const auto& [crtc, sg] : saved_gammas_) {
      XRRCrtcGamma* gamma = XRRAllocGamma(static_cast<int>(sg.red.size()));
      if (gamma != nullptr) {
        std::memcpy(gamma->red, sg.red.data(), sg.red.size() * sizeof(unsigned short));
        std::memcpy(gamma->green, sg.green.data(), sg.green.size() * sizeof(unsigned short));
        std::memcpy(gamma->blue, sg.blue.data(), sg.blue.size() * sizeof(unsigned short));
        XRRSetCrtcGamma(dpy, crtc, gamma);
        XRRFreeGamma(gamma);
      }
    }
    XSync(dpy, False);
    XCloseDisplay(dpy);
    saved_gammas_.clear();
  }

 private:
  struct SavedGamma {
    std::vector<unsigned short> red;
    std::vector<unsigned short> green;
    std::vector<unsigned short> blue;
  };
  std::unordered_map<RRCrtc, SavedGamma> saved_gammas_;
};
#endif

class WaylandVirtualDisplayBackend final : public IVirtualDisplayBackend {
 public:
  WaylandVirtualDisplayBackend(VirtualDisplayBackendKind kind,
                               VirtualDisplayCommandRunner command_runner)
      : kind_(kind),
        runner_(command_runner ? std::move(command_runner) : DefaultRunVirtualDisplayCommand) {}

  ~WaylandVirtualDisplayBackend() override { CleanupAllOutputs(); }

  [[nodiscard]] std::string_view Name() const noexcept override {
    return VirtualDisplayBackendName(kind_);
  }

  bool CreateVirtualDisplay(uint32_t slot_index, std::string_view name, uint32_t fps,
                            uint32_t* out_raw_id) override {
    if (out_raw_id == nullptr || slot_index >= kMaxVirtualDisplays) return false;

    const uint32_t eff_fps = SanitizeVirtualFps(fps);
    const auto& def_mode = kVirtualDisplayHiDpiModes[0];
    const uint32_t default_w =
        ClampBackingDimension(def_mode.width, def_mode.scale, kVirtualDisplayMaxWidth);
    const uint32_t default_h =
        ClampBackingDimension(def_mode.height, def_mode.scale, kVirtualDisplayMaxHeight);
    const double default_scale = def_mode.scale;

    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t raw_id = RawIdForSlot(slot_index);
    if (active_outputs_.contains(raw_id)) {
      OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend({}): slot {} already active", Name(),
                        slot_index);
      return false;
    }

    if (kind_ == VirtualDisplayBackendKind::kHyprlandHeadless) {
      const std::string output_name = MakeHyprlandVirtualOutputName(slot_index);
      std::string cmd_out;
      if (!runner_(BuildHyprctlCreateOutputArgs(output_name), kVirtualDisplayCmdTimeoutMs,
                   &cmd_out)) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: hyprctl create headless '{}' failed",
                          output_name);
        return false;
      }
      if (!runner_(BuildHyprctlMonitorRuleArgs(output_name, default_w, default_h, eff_fps,
                                               default_scale),
                   kVirtualDisplayCmdTimeoutMs, &cmd_out)) {
        OPENPICO_LOG_WARN(
            "WaylandVirtualDisplayBackend: hyprctl monitor rule failed for '{}'; rolling back",
            output_name);
        (void)runner_(BuildHyprctlRemoveOutputArgs(output_name), kVirtualDisplayCmdTimeoutMs,
                      &cmd_out);
        return false;
      }
      active_outputs_.emplace(
          raw_id, TrackedOutput{slot_index, raw_id, output_name, default_w, default_h, eff_fps,
                                default_scale, std::nullopt});
      *out_raw_id = raw_id;
      OPENPICO_LOG_INFO("WaylandVirtualDisplayBackend: created Hyprland headless '{}' ({}x{}@{})",
                        output_name, default_w, default_h, eff_fps);
      return true;
    }

    if (kind_ == VirtualDisplayBackendKind::kSwayHeadless) {
      std::string before_json;
      if (!runner_(BuildSwayGetOutputsArgs(), kVirtualDisplayCmdTimeoutMs, &before_json)) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: swaymsg get_outputs (before) failed");
        return false;
      }
      const auto before_names = ExtractSwayHeadlessOutputNames(before_json);

      std::string create_out;
      if (!runner_(BuildSwayCreateOutputArgs(), kVirtualDisplayCmdTimeoutMs, &create_out)) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: swaymsg create_output failed");
        return false;
      }

      std::string after_json;
      if (!runner_(BuildSwayGetOutputsArgs(), kVirtualDisplayCmdTimeoutMs, &after_json)) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: swaymsg get_outputs (after) failed");
        return false;
      }
      const auto after_names = ExtractSwayHeadlessOutputNames(after_json);
      const auto created_name = FindNewlyCreatedSwayHeadlessOutput(before_names, after_names);
      if (!created_name.has_value()) {
        OPENPICO_LOG_WARN(
            "WaylandVirtualDisplayBackend: could not identify newly created Sway HEADLESS output");
        return false;
      }

      std::string cfg_out;
      if (!runner_(BuildSwayResolutionArgs(*created_name, default_w, default_h, eff_fps),
                   kVirtualDisplayCmdTimeoutMs, &cfg_out) ||
          !runner_(BuildSwayScaleArgs(*created_name, default_scale), kVirtualDisplayCmdTimeoutMs,
                   &cfg_out)) {
        OPENPICO_LOG_WARN(
            "WaylandVirtualDisplayBackend: Sway mode setup failed for '{}'; unplugging",
            *created_name);
        (void)runner_(BuildSwayUnplugArgs(*created_name), kVirtualDisplayCmdTimeoutMs, &cfg_out);
        return false;
      }

      active_outputs_.emplace(
          raw_id, TrackedOutput{slot_index, raw_id, *created_name, default_w, default_h, eff_fps,
                                default_scale, std::nullopt});
      *out_raw_id = raw_id;
      OPENPICO_LOG_INFO("WaylandVirtualDisplayBackend: created Sway headless '{}' ({}x{}@{})",
                        *created_name, default_w, default_h, eff_fps);
      return true;
    }

    if (kind_ == VirtualDisplayBackendKind::kWaylandVirtualPortal) {
      const std::string slot_name =
          !name.empty() ? std::string(name)
                        : (std::string(kVirtualDisplayNamePrefix) + std::to_string(slot_index));
      active_outputs_.emplace(
          raw_id, TrackedOutput{slot_index, raw_id, slot_name, default_w, default_h, eff_fps,
                                default_scale, std::nullopt});
      *out_raw_id = raw_id;
      OPENPICO_LOG_INFO(
          "WaylandVirtualDisplayBackend: allocated ScreenCast Virtual portal slot {} ('{}', "
          "{}x{}@{}fps)",
          slot_index, slot_name, default_w, default_h, eff_fps);
      return true;
    }

    return false;
  }

  bool DestroyVirtualDisplay(uint32_t raw_id) override {
    std::string output_name;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = active_outputs_.find(raw_id);
      if (it == active_outputs_.end()) return false;
      output_name = std::move(it->second.output_name);
      active_outputs_.erase(it);
    }
    return RemoveOutputByName(output_name);
  }

  bool ApplyResolution(uint64_t display_id, double width, double height, double scale) override {
    if (!std::isfinite(width) || !std::isfinite(height) || !std::isfinite(scale) || width <= 0.0 ||
        height <= 0.0 || scale <= 0.0) {
      return false;
    }
    const uint32_t raw_id = ExtractRawDisplayId(display_id);
    const uint32_t px_w = ClampBackingDimension(width, scale, kVirtualDisplayMaxWidth);
    const uint32_t px_h = ClampBackingDimension(height, scale, kVirtualDisplayMaxHeight);
    const double safe_scale = std::clamp(scale, 0.25, 4.0);

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_outputs_.find(raw_id);
    if (it == active_outputs_.end()) {
      return true;
    }

    TrackedOutput& out = it->second;
    std::string cmd_out;
    bool ok = true;
    if (kind_ == VirtualDisplayBackendKind::kHyprlandHeadless) {
      ok = runner_(BuildHyprctlMonitorRuleArgs(out.output_name, px_w, px_h, out.fps, safe_scale,
                                               out.position),
                   kVirtualDisplayCmdTimeoutMs, &cmd_out);
    } else if (kind_ == VirtualDisplayBackendKind::kSwayHeadless) {
      ok = runner_(BuildSwayResolutionArgs(out.output_name, px_w, px_h, out.fps),
                   kVirtualDisplayCmdTimeoutMs, &cmd_out) &&
           runner_(BuildSwayScaleArgs(out.output_name, safe_scale), kVirtualDisplayCmdTimeoutMs,
                   &cmd_out);
    }
    if (ok) {
      out.width = px_w;
      out.height = px_h;
      out.scale = safe_scale;
    }
    return ok;
  }

  bool ApplyOrigins(const std::vector<DisplayOrigin>& origins) override {
    if (origins.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    bool all_ok = true;
    for (const auto& origin : origins) {
      if (!std::isfinite(origin.x) || !std::isfinite(origin.y)) {
        return false;
      }
      const uint32_t raw_id = ExtractRawDisplayId(origin.id);
      const auto it = active_outputs_.find(raw_id);
      if (it == active_outputs_.end()) continue;

      const auto ix = static_cast<int32_t>(std::clamp<int64_t>(
          std::llround(origin.x), -kVirtualDisplayMaxOriginCoord, kVirtualDisplayMaxOriginCoord));
      const auto iy = static_cast<int32_t>(std::clamp<int64_t>(
          std::llround(origin.y), -kVirtualDisplayMaxOriginCoord, kVirtualDisplayMaxOriginCoord));
      TrackedOutput& out = it->second;
      std::string cmd_out;
      bool step_ok = true;
      if (kind_ == VirtualDisplayBackendKind::kHyprlandHeadless) {
        step_ok = runner_(BuildHyprctlMonitorRuleArgs(out.output_name, out.width, out.height,
                                                      out.fps, out.scale, std::pair{ix, iy}),
                          kVirtualDisplayCmdTimeoutMs, &cmd_out);
      } else if (kind_ == VirtualDisplayBackendKind::kSwayHeadless) {
        step_ok = runner_(BuildSwayPositionArgs(out.output_name, ix, iy),
                          kVirtualDisplayCmdTimeoutMs, &cmd_out);
      }
      if (step_ok) {
        out.position = std::pair{ix, iy};
      } else {
        all_ok = false;
      }
    }
    return all_ok;
  }

  bool ApplyPrivacy(uint64_t display_id, PrivacyState state) override {
    if (state == PrivacyState::kOff) {
      return true;
    }
    // OPENPICO_OPTIONAL_BACKEND: Wayland compositors do not expose physical monitor blanking.
    OPENPICO_LOG_WARN(
        "WaylandVirtualDisplayBackend({}): screen privacy (state={}) is unsupported on display {}",
        Name(), static_cast<int32_t>(state), display_id);
    return false;
  }

  void RestoreAllPrivacy() override {}

 private:
  struct TrackedOutput {
    uint32_t slot_index = 0;
    uint32_t raw_id = 0;
    std::string output_name;
    uint32_t width = 2560;
    uint32_t height = 1440;
    uint32_t fps = 60;
    double scale = 2.0;
    std::optional<std::pair<int32_t, int32_t>> position;
  };

  uint32_t RawIdForSlot(uint32_t slot_index) const noexcept {
    switch (kind_) {
      case VirtualDisplayBackendKind::kHyprlandHeadless:
        return 0x7200u + slot_index;
      case VirtualDisplayBackendKind::kSwayHeadless:
        return 0x7300u + slot_index;
      case VirtualDisplayBackendKind::kWaylandVirtualPortal:
        return 0x7400u + slot_index;
      case VirtualDisplayBackendKind::kX11XRandr:
      case VirtualDisplayBackendKind::kHeadless:
      default:
        return 0x7000u + slot_index;
    }
  }

  bool RemoveOutputByName(std::string_view output_name) {
    if (output_name.empty()) return false;
    std::string cmd_out;
    if (kind_ == VirtualDisplayBackendKind::kHyprlandHeadless) {
      const bool ok = runner_(BuildHyprctlRemoveOutputArgs(output_name),
                              kVirtualDisplayCmdTimeoutMs, &cmd_out);
      if (!ok) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: hyprctl output remove '{}' failed",
                          output_name);
      }
      return ok;
    }
    if (kind_ == VirtualDisplayBackendKind::kSwayHeadless) {
      const bool ok =
          runner_(BuildSwayUnplugArgs(output_name), kVirtualDisplayCmdTimeoutMs, &cmd_out);
      if (!ok) {
        OPENPICO_LOG_WARN("WaylandVirtualDisplayBackend: swaymsg output '{}' unplug failed",
                          output_name);
      }
      return ok;
    }
    return true;
  }

  void CleanupAllOutputs() {
    std::vector<std::string> names;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      names.reserve(active_outputs_.size());
      for (const auto& [raw_id, out] : active_outputs_) {
        (void)raw_id;
        names.push_back(out.output_name);
      }
      active_outputs_.clear();
    }
    for (const auto& name : names) {
      (void)RemoveOutputByName(name);
    }
  }

  VirtualDisplayBackendKind kind_;
  VirtualDisplayCommandRunner runner_;
  mutable std::mutex mutex_;
  std::unordered_map<uint32_t, TrackedOutput> active_outputs_;
};

}  // namespace

std::string_view VirtualDisplayBackendName(VirtualDisplayBackendKind kind) noexcept {
  switch (kind) {
    case VirtualDisplayBackendKind::kX11XRandr:
      return "x11-xrandr";
    case VirtualDisplayBackendKind::kHyprlandHeadless:
      return "hyprland-headless";
    case VirtualDisplayBackendKind::kSwayHeadless:
      return "sway-headless";
    case VirtualDisplayBackendKind::kWaylandVirtualPortal:
      return "wayland-virtual-portal";
    case VirtualDisplayBackendKind::kHeadless:
    default:
      return "headless";
  }
}

VirtualDisplayBackendKind SelectVirtualDisplayBackendKind(
    const VirtualDisplayEnvironment& env) noexcept {
  if (env.has_wayland) {
    if (env.has_hyprland_sig && env.has_hyprctl) {
      return VirtualDisplayBackendKind::kHyprlandHeadless;
    }
    if (env.has_swaysock && env.has_swaymsg) {
      return VirtualDisplayBackendKind::kSwayHeadless;
    }
    if ((env.portal_available_source_types & kPortalSourceVirtualBit) != 0u) {
      return VirtualDisplayBackendKind::kWaylandVirtualPortal;
    }
    return VirtualDisplayBackendKind::kHeadless;
  }
  if (env.has_x11 && env.has_x11_support) {
    return VirtualDisplayBackendKind::kX11XRandr;
  }
  return VirtualDisplayBackendKind::kHeadless;
}

std::string MakeHyprlandVirtualOutputName(uint32_t slot_index) {
  return "PICO-VIRTUAL-" + std::to_string(slot_index);
}

std::vector<std::string> BuildHyprctlCreateOutputArgs(std::string_view output_name) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  return {"hyprctl", "output", "create", "headless", std::string(output_name)};
}

std::vector<std::string> BuildHyprctlMonitorRuleArgs(
    std::string_view output_name, uint32_t width, uint32_t height, uint32_t fps, double scale,
    std::optional<std::pair<int32_t, int32_t>> position) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  const uint32_t eff_fps = SanitizeVirtualFps(fps);
  const std::string pos =
      position.has_value()
          ? (std::to_string(position->first) + "x" + std::to_string(position->second))
          : std::string("auto");
  const std::string rule = std::string(output_name) + "," + std::to_string(width) + "x" +
                           std::to_string(height) + "@" + std::to_string(eff_fps) + "," + pos +
                           "," + FormatScaleDecimal(scale);
  return {"hyprctl", "keyword", "monitor", rule};
}

std::vector<std::string> BuildHyprctlRemoveOutputArgs(std::string_view output_name) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  return {"hyprctl", "output", "remove", std::string(output_name)};
}

std::vector<std::string> BuildSwayCreateOutputArgs() {
  return {"swaymsg", "create_output"};
}

std::vector<std::string> BuildSwayGetOutputsArgs() {
  return {"swaymsg", "-t", "get_outputs"};
}

std::vector<std::string> BuildSwayResolutionArgs(std::string_view output_name, uint32_t width,
                                                 uint32_t height, uint32_t fps) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  const uint32_t eff_fps = SanitizeVirtualFps(fps);
  const std::string mode =
      std::to_string(width) + "x" + std::to_string(height) + "@" + std::to_string(eff_fps) + "Hz";
  return {"swaymsg", "output", std::string(output_name), "resolution", mode};
}

std::vector<std::string> BuildSwayScaleArgs(std::string_view output_name, double scale) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  return {"swaymsg", "output", std::string(output_name), "scale", FormatScaleDecimal(scale)};
}

std::vector<std::string> BuildSwayPositionArgs(std::string_view output_name, int32_t x, int32_t y) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  return {"swaymsg", "output", std::string(output_name), "position", std::to_string(x),
          std::to_string(y)};
}

std::vector<std::string> BuildSwayUnplugArgs(std::string_view output_name) {
  if (!IsSafeCompositorOutputName(output_name)) return {};
  return {"swaymsg", "output", std::string(output_name), "unplug"};
}

std::vector<std::string> ExtractSwayHeadlessOutputNames(std::string_view sway_outputs_json) {
  std::vector<std::string> names;
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(sway_outputs_json);
  } catch (...) {
    return names;
  }
  if (!root.is_array()) return names;
  std::unordered_set<std::string> seen;
  for (const auto& entry : root) {
    if (!entry.is_object()) continue;
    if (!entry.contains("name") || !entry["name"].is_string()) continue;
    const std::string name = entry["name"].get<std::string>();
    if (IsSafeSwayHeadlessOutputName(name) && seen.insert(name).second) {
      names.push_back(name);
    }
  }
  return names;
}

std::optional<std::string> FindNewlyCreatedSwayHeadlessOutput(
    const std::vector<std::string>& before, const std::vector<std::string>& after) {
  std::unordered_set<std::string_view> prior(before.begin(), before.end());
  std::optional<std::string> newest;
  for (const auto& candidate : after) {
    if (IsSafeSwayHeadlessOutputName(candidate) && !prior.contains(candidate)) {
      newest = candidate;
    }
  }
  return newest;
}

bool IsPicoVirtualDisplayName(std::string_view name) noexcept {
  return name.starts_with(kVirtualDisplayNamePrefix);
}

bool IsPicoPhysicalDisplayName(std::string_view name) noexcept {
  const std::string lower = ToLowerAscii(name);
  return lower.find("lt") != std::string::npos || lower.find("lontium") != std::string::npos ||
         lower.find("pico display") != std::string::npos;
}

std::unique_ptr<IVirtualDisplayBackend> CreateHeadlessVirtualDisplayBackend() {
  return std::make_unique<HeadlessVirtualDisplayBackend>();
}

std::unique_ptr<IVirtualDisplayBackend> CreateX11VirtualDisplayBackend() {
#if defined(OPENPICO_HAS_X11)
  return std::make_unique<X11VirtualDisplayBackend>();
#else
  return CreateHeadlessVirtualDisplayBackend();
#endif
}

std::unique_ptr<IVirtualDisplayBackend> CreateWaylandVirtualDisplayBackend(
    VirtualDisplayBackendKind kind, VirtualDisplayCommandRunner command_runner) {
  if (kind == VirtualDisplayBackendKind::kHyprlandHeadless ||
      kind == VirtualDisplayBackendKind::kSwayHeadless ||
      kind == VirtualDisplayBackendKind::kWaylandVirtualPortal) {
    return std::make_unique<WaylandVirtualDisplayBackend>(kind, std::move(command_runner));
  }
  if (kind == VirtualDisplayBackendKind::kX11XRandr) {
    return CreateX11VirtualDisplayBackend();
  }
  return CreateHeadlessVirtualDisplayBackend();
}

std::unique_ptr<IVirtualDisplayBackend> CreateBestVirtualDisplayBackend() {
  VirtualDisplayEnvironment env{};
  env.has_wayland = HasNonEmptyEnvVar("WAYLAND_DISPLAY");
  env.has_x11 = HasNonEmptyEnvVar("DISPLAY");
#if defined(OPENPICO_HAS_X11)
  env.has_x11_support = true;
#endif
  if (env.has_wayland) {
    env.has_hyprland_sig = HasNonEmptyEnvVar("HYPRLAND_INSTANCE_SIGNATURE");
    env.has_hyprctl = env.has_hyprland_sig && detail::IsExecutableInPath("hyprctl");
    env.has_swaysock = HasNonEmptyEnvVar("SWAYSOCK");
    env.has_swaymsg = env.has_swaysock && detail::IsExecutableInPath("swaymsg");
    if (!env.has_hyprctl && !env.has_swaymsg) {
      env.portal_available_source_types = QueryScreenCastAvailableSourceTypes();
    }
  }

  const VirtualDisplayBackendKind kind = SelectVirtualDisplayBackendKind(env);
  OPENPICO_LOG_INFO(
      "CreateBestVirtualDisplayBackend: selected '{}' (wayland={}, hyprland={}, sway={}, "
      "portal_sources={:#x}, x11={})",
      VirtualDisplayBackendName(kind), env.has_wayland, env.has_hyprctl, env.has_swaymsg,
      env.portal_available_source_types, env.has_x11);
  return CreateWaylandVirtualDisplayBackend(kind);
}

size_t EnsureActiveResolution(std::vector<DisplayModeInfo>& modes, double active_w,
                              double active_h, double active_scale) {
  for (size_t i = 0; i < modes.size(); ++i) {
    if (std::abs(modes[i].width - active_w) <= kResolutionMatchEpsilon &&
        std::abs(modes[i].height - active_h) <= kResolutionMatchEpsilon &&
        std::abs(modes[i].scale - active_scale) <= kResolutionMatchEpsilon) {
      return i;
    }
  }
  modes.push_back(DisplayModeInfo{active_w, active_h, false, active_scale});
  return modes.size() - 1;
}

bool NormalizeDisplays(const std::vector<DisplayOrigin>& current,
                       std::vector<DisplayOrigin>* target, double w1, double w2) {
  if (target == nullptr || target->empty() || !std::isfinite(w1) || !std::isfinite(w2)) {
    return false;
  }

  for (const auto& d : *target) {
    if (!std::isfinite(d.width) || !std::isfinite(d.height) || !std::isfinite(d.x) ||
        !std::isfinite(d.y) || d.width <= 0.0 || d.height <= 0.0) {
      return false;
    }
  }

  // Locate primary anchor (display at (0,0) in current, else element 0 in target).
  size_t primary_idx = 0;
  uint64_t primary_id = (*target)[0].id;
  for (const auto& c : current) {
    if (std::abs(c.x) <= kEdgeTouchEpsilon && std::abs(c.y) <= kEdgeTouchEpsilon) {
      primary_id = c.id;
      break;
    }
  }
  for (size_t i = 0; i < target->size(); ++i) {
    if ((*target)[i].id == primary_id) {
      primary_idx = i;
      break;
    }
  }

  // Shift all desired coordinates so the primary anchor sits at (0, 0).
  const double shift_x = (*target)[primary_idx].x;
  const double shift_y = (*target)[primary_idx].y;
  std::vector<DisplayOrigin> desired = *target;
  for (auto& d : desired) {
    d.x -= shift_x;
    d.y -= shift_y;
  }

  std::vector<DisplayOrigin> placed;
  placed.reserve(target->size());
  DisplayOrigin primary = desired[primary_idx];
  primary.x = 0.0;
  primary.y = 0.0;
  placed.push_back(primary);

  std::vector<bool> done(target->size(), false);
  done[primary_idx] = true;

  // Greedily place remaining displays closest to the already-placed set.
  while (placed.size() < target->size()) {
    size_t best_idx = target->size();
    double best_score = std::numeric_limits<double>::infinity();
    double best_x = 0.0;
    double best_y = 0.0;

    for (size_t i = 0; i < target->size(); ++i) {
      if (done[i]) continue;
      const DisplayOrigin& cur = desired[i];

      auto evaluate_candidate = [&](double cx, double cy) {
        for (const auto& p : placed) {
          if (RectsOverlap(cx, cy, cur.width, cur.height, p.x, p.y, p.width, p.height)) {
            return;
          }
        }
        double total_shared = 0.0;
        for (const auto& p : placed) {
          total_shared +=
              SharedEdgeLength(cx, cy, cur.width, cur.height, p.x, p.y, p.width, p.height);
        }
        if (total_shared <= kEdgeTouchEpsilon) return;
        const double score =
            w1 * (std::abs(cx - cur.x) + std::abs(cy - cur.y)) - w2 * total_shared;
        if (score < best_score) {
          best_score = score;
          best_idx = i;
          best_x = cx;
          best_y = cy;
        }
      };

      for (const auto& p : placed) {
        // Attach left or right of p.
        const double clamped_y = std::clamp(cur.y, p.y - cur.height + 1.0, p.y + p.height - 1.0);
        const std::array<double, 4> y_candidates = {
            clamped_y,
            p.y,
            p.y + p.height - cur.height,
            p.y + (p.height - cur.height) * 0.5,
        };
        for (const double cy : y_candidates) {
          evaluate_candidate(p.x + p.width, cy);
          evaluate_candidate(p.x - cur.width, cy);
        }

        // Attach top or bottom of p.
        const double clamped_x = std::clamp(cur.x, p.x - cur.width + 1.0, p.x + p.width - 1.0);
        const std::array<double, 4> x_candidates = {
            clamped_x,
            p.x,
            p.x + p.width - cur.width,
            p.x + (p.width - cur.width) * 0.5,
        };
        for (const double cx : x_candidates) {
          evaluate_candidate(cx, p.y + p.height);
          evaluate_candidate(cx, p.y - cur.height);
        }
      }
    }

    if (best_idx == target->size()) {
      return false;
    }
    DisplayOrigin chosen = desired[best_idx];
    chosen.x = std::round(best_x);
    chosen.y = std::round(best_y);
    placed.push_back(chosen);
    done[best_idx] = true;
  }

  // Write results back in original target order.
  for (auto& dst : *target) {
    for (const auto& p : placed) {
      if (p.id == dst.id) {
        dst.x = p.x;
        dst.y = p.y;
        break;
      }
    }
  }
  return true;
}

bool ArrangeDisplaysHorizontallyGeometry(DisplayOrigin* origins, size_t count) {
  // WP-7 §5.2: accepts 1 <= count <= 4.
  if (origins == nullptr || count == 0 || count > 4) return false;
  for (size_t i = 0; i < count; ++i) {
    if (!std::isfinite(origins[i].width) || !std::isfinite(origins[i].height) ||
        !std::isfinite(origins[i].x) || !std::isfinite(origins[i].y) || origins[i].width <= 0.0 ||
        origins[i].height <= 0.0) {
      return false;
    }
  }
  if (count == 1) {
    origins[0].x = 0.0;
    origins[0].y = 0.0;
    return true;
  }

  double min_cx = std::numeric_limits<double>::infinity();
  double max_cx = -std::numeric_limits<double>::infinity();
  double min_cy = std::numeric_limits<double>::infinity();
  double max_cy = -std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < count; ++i) {
    const double cx = origins[i].x + origins[i].width * 0.5;
    const double cy = origins[i].y + origins[i].height * 0.5;
    min_cx = std::min(min_cx, cx);
    max_cx = std::max(max_cx, cx);
    min_cy = std::min(min_cy, cy);
    max_cy = std::max(max_cy, cy);
  }

  const bool vertical = (max_cy - min_cy) > (max_cx - min_cx);
  std::vector<size_t> order(count);
  for (size_t i = 0; i < count; ++i) order[i] = i;

  std::ranges::sort(order, [&](size_t a, size_t b) {
    if (vertical) {
      const double ca = origins[a].y + origins[a].height * 0.5;
      const double cb = origins[b].y + origins[b].height * 0.5;
      return ca < cb;
    }
    const double ca = origins[a].x + origins[a].width * 0.5;
    const double cb = origins[b].x + origins[b].width * 0.5;
    return ca < cb;
  });

  double cursor = 0.0;
  for (const size_t idx : order) {
    if (vertical) {
      origins[idx].x = 0.0;
      origins[idx].y = cursor;
      cursor += origins[idx].height;
    } else {
      origins[idx].x = cursor;
      origins[idx].y = 0.0;
      cursor += origins[idx].width;
    }
  }
  return true;
}

VirtualDisplayManager::VirtualDisplayManager(std::unique_ptr<IVirtualDisplayBackend> backend)
    : backend_(backend != nullptr ? std::move(backend) : CreateBestVirtualDisplayBackend()) {}

VirtualDisplayManager::~VirtualDisplayManager() {
  RestoreAllPrivacy();
  RemoveAllVirtualDisplays();
}

void VirtualDisplayManager::SetCallbacks(AddedCallback on_added, RemovedCallback on_removed,
                                         ListChangedCallback on_list_changed) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_added_ = std::move(on_added);
  on_removed_ = std::move(on_removed);
  on_list_changed_ = std::move(on_list_changed);
}

void VirtualDisplayManager::UpdatePhysicalDisplays(std::vector<DisplayInfo> physical_displays) {
  ListChangedCallback list_cb;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (physical_displays_.size() != physical_displays.size()) {
      changed = true;
    } else {
      for (size_t i = 0; i < physical_displays_.size(); ++i) {
        if (physical_displays_[i].id != physical_displays[i].id ||
            physical_displays_[i].coord_x != physical_displays[i].coord_x ||
            physical_displays_[i].coord_y != physical_displays[i].coord_y ||
            physical_displays_[i].current_resolution_index !=
                physical_displays[i].current_resolution_index) {
          changed = true;
          break;
        }
      }
    }
    physical_displays_ = std::move(physical_displays);
    if (changed) list_cb = on_list_changed_;
  }
  if (list_cb) list_cb();
}

uint64_t VirtualDisplayManager::AddVirtualDisplay(uint32_t fps, uint64_t internal_id) {
  AddedCallback added_cb;
  ListChangedCallback list_cb;
  uint64_t result_id = kInvalidDisplayId;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    added_cb = on_added_;
    if (virtual_displays_.size() >= kMaxVirtualDisplays) {
      OPENPICO_LOG_WARN("AddVirtualDisplay rejected: max {} virtual displays active",
                        kMaxVirtualDisplays);
    } else {
      std::set<uint32_t> used_slots;
      for (const auto& vd : virtual_displays_) {
        used_slots.insert(vd.slot_index);
      }
      uint32_t slot = 0;
      while (used_slots.contains(slot) && slot < kMaxVirtualDisplays) {
        ++slot;
      }

      const std::string name = std::string(kVirtualDisplayNamePrefix) + std::to_string(slot);
      uint32_t raw_id = 0;
      if (backend_ != nullptr && backend_->CreateVirtualDisplay(slot, name, fps, &raw_id)) {
        const uint64_t obj_id = MakeCaptureObjectId(raw_id, DisplayType::kVirtual);
        VirtualDisplaySlot entry{};
        entry.slot_index = slot;
        entry.raw_id = raw_id;
        entry.object_id = obj_id;
        entry.internal_id = internal_id;

        // Place new virtual display to the right of existing displays.
        double right_edge = 0.0;
        for (const auto& d : physical_displays_) {
          const double w =
              d.current_resolution_index < d.supported_resolutions.size()
                  ? d.supported_resolutions[d.current_resolution_index].width
                  : 1920.0;
          right_edge = std::max(right_edge, d.coord_x + w);
        }
        for (const auto& vd : virtual_displays_) {
          const double w =
              vd.info.current_resolution_index < vd.info.supported_resolutions.size()
                  ? vd.info.supported_resolutions[vd.info.current_resolution_index].width
                  : 1280.0;
          right_edge = std::max(right_edge, vd.info.coord_x + w);
        }

        entry.info.type = DisplayType::kVirtual;
        entry.info.primary = false;
        entry.info.dead = false;
        entry.info.id = obj_id;
        entry.info.coord_x = right_edge;
        entry.info.coord_y = 0.0;
        entry.info.current_resolution_index = 0;  // 1280x720@2x HiDPI default (WP-7 §5.1)
        entry.info.supported_resolutions.assign(kVirtualDisplayHiDpiModes.begin(),
                                                kVirtualDisplayHiDpiModes.end());
        entry.info.name = name;
        entry.info.rotate_deg = 0;
        entry.info.refresh_rate = fps > 0 ? fps : 60u;

        virtual_displays_.push_back(std::move(entry));
        result_id = obj_id;
        list_cb = on_list_changed_;
      }
    }
  }

  if (added_cb) added_cb(internal_id, result_id);
  if (list_cb) list_cb();
  return result_id;
}

bool VirtualDisplayManager::RemoveVirtualDisplay(uint64_t display_id) {
  RemovedCallback removed_cb;
  ListChangedCallback list_cb;
  bool found = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    removed_cb = on_removed_;
    const uint32_t raw_target = ExtractRawDisplayId(display_id);
    for (auto it = virtual_displays_.begin(); it != virtual_displays_.end(); ++it) {
      if (it->object_id == display_id || it->raw_id == raw_target) {
        if (backend_ != nullptr) {
          backend_->DestroyVirtualDisplay(it->raw_id);
        }
        privacy_states_.erase(it->object_id);
        virtual_displays_.erase(it);
        found = true;
        list_cb = on_list_changed_;
        break;
      }
    }
  }

  if (removed_cb) removed_cb(found, display_id);
  if (list_cb) list_cb();
  return found;
}

void VirtualDisplayManager::RemoveAllVirtualDisplays() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& vd : virtual_displays_) {
    if (backend_ != nullptr) {
      backend_->DestroyVirtualDisplay(vd.raw_id);
    }
    privacy_states_.erase(vd.object_id);
  }
  virtual_displays_.clear();
}

bool VirtualDisplayManager::SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) {
  ListChangedCallback list_cb;
  bool ok = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    DisplayInfo* disp = FindDisplayLocked(display_id);
    if (disp == nullptr || res_index >= disp->supported_resolutions.size()) {
      return false;
    }
    const auto& chosen = disp->supported_resolutions[res_index];
    // Pick highest backing scale among modes matching the target logical (w, h) (WP-7 §5.2).
    double best_scale = chosen.scale;
    uint64_t best_idx = res_index;
    for (size_t i = 0; i < disp->supported_resolutions.size(); ++i) {
      const auto& m = disp->supported_resolutions[i];
      if (std::abs(m.width - chosen.width) <= kResolutionMatchEpsilon &&
          std::abs(m.height - chosen.height) <= kResolutionMatchEpsilon && m.scale > best_scale) {
        best_scale = m.scale;
        best_idx = static_cast<uint64_t>(i);
      }
    }
    if (backend_ != nullptr &&
        !backend_->ApplyResolution(disp->id, chosen.width, chosen.height, best_scale)) {
      return false;
    }
    disp->current_resolution_index = best_idx;
    ok = true;
    list_cb = on_list_changed_;
  }
  if (list_cb) list_cb();
  return ok;
}

bool VirtualDisplayManager::SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count) {
  if (origins == nullptr || count == 0 || count > kMaxCaptureObjects) return false;

  ListChangedCallback list_cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DisplayOrigin> target(origins, origins + count);
    const std::vector<DisplayOrigin> current = CurrentOriginsLocked();
    if (!NormalizeDisplays(current, &target, 1.0, 1.0)) {
      return false;
    }
    if (backend_ != nullptr && !backend_->ApplyOrigins(target)) {
      return false;
    }
    for (const auto& t : target) {
      if (DisplayInfo* disp = FindDisplayLocked(t.id); disp != nullptr) {
        disp->coord_x = t.x;
        disp->coord_y = t.y;
      }
    }
    list_cb = on_list_changed_;
  }
  if (list_cb) list_cb();
  return true;
}

bool VirtualDisplayManager::ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count) {
  if (origins == nullptr || count == 0 || count > 4) return false;
  if (!ArrangeDisplaysHorizontallyGeometry(origins, static_cast<size_t>(count))) {
    return false;
  }
  return SetOriginForDisplay(origins, count);
}

bool VirtualDisplayManager::SetPrivacyForDisplay(uint64_t display_id, PrivacyState state) {
  if (state != PrivacyState::kOff && state != PrivacyState::kBlank &&
      state != PrivacyState::kCloseMirror) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const DisplayInfo* disp = FindDisplayLocked(display_id);
  if (disp == nullptr) return false;
  // WP-7 §5.3: reject state==2 (close/mirror) on primary display.
  if (state == PrivacyState::kCloseMirror && disp->primary) {
    OPENPICO_LOG_WARN("SetPrivacyForDisplay: cannot close primary display {}", display_id);
    return false;
  }
  if (backend_ != nullptr && !backend_->ApplyPrivacy(disp->id, state)) {
    return false;
  }
  if (state == PrivacyState::kOff) {
    privacy_states_.erase(disp->id);
  } else {
    privacy_states_[disp->id] = state;
  }
  return true;
}

void VirtualDisplayManager::RestoreAllPrivacy() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ != nullptr) {
    backend_->RestoreAllPrivacy();
  }
  privacy_states_.clear();
}

std::vector<DisplayInfo> VirtualDisplayManager::GetAllDisplays() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DisplayInfo> out = physical_displays_;
  out.reserve(physical_displays_.size() + virtual_displays_.size());
  for (const auto& vd : virtual_displays_) {
    out.push_back(vd.info);
  }
  return out;
}

std::vector<CaptureObject> VirtualDisplayManager::BuildCaptureObjects() const {
  const auto all = GetAllDisplays();
  std::vector<CaptureObject> result;
  const size_t n = std::min<size_t>(all.size(), kMaxCaptureObjects);
  result.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    result.push_back(ToCaptureObject(all[i]));
  }
  return result;
}

size_t VirtualDisplayManager::VirtualDisplayCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return virtual_displays_.size();
}

PrivacyState VirtualDisplayManager::GetPrivacyState(uint64_t display_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto it = privacy_states_.find(display_id); it != privacy_states_.end()) {
    return it->second;
  }
  return PrivacyState::kOff;
}

DisplayInfo* VirtualDisplayManager::FindDisplayLocked(uint64_t display_id) {
  for (auto& d : physical_displays_) {
    if (d.id == display_id) return &d;
  }
  for (auto& vd : virtual_displays_) {
    if (vd.object_id == display_id) return &vd.info;
  }
  return nullptr;
}

const DisplayInfo* VirtualDisplayManager::FindDisplayLocked(uint64_t display_id) const {
  for (const auto& d : physical_displays_) {
    if (d.id == display_id) return &d;
  }
  for (const auto& vd : virtual_displays_) {
    if (vd.object_id == display_id) return &vd.info;
  }
  return nullptr;
}

std::vector<DisplayOrigin> VirtualDisplayManager::CurrentOriginsLocked() const {
  std::vector<DisplayOrigin> out;
  auto append_info = [&out](const DisplayInfo& d) {
    DisplayOrigin o{};
    o.id = d.id;
    o.x = d.coord_x;
    o.y = d.coord_y;
    if (d.current_resolution_index < d.supported_resolutions.size()) {
      o.width = d.supported_resolutions[d.current_resolution_index].width;
      o.height = d.supported_resolutions[d.current_resolution_index].height;
    } else {
      o.width = 1920.0;
      o.height = 1080.0;
    }
    out.push_back(o);
  };
  for (const auto& d : physical_displays_) append_info(d);
  for (const auto& vd : virtual_displays_) append_info(vd.info);
  return out;
}

CaptureObject VirtualDisplayManager::ToCaptureObject(const DisplayInfo& info) {
  CaptureObject obj{};
  obj.type = static_cast<int32_t>(info.type);
  obj.primaryDisplay = info.primary;
  obj.dead = info.dead;
  obj.id = info.id;
  obj.coordX = info.coord_x;
  obj.coordY = info.coord_y;
  obj.currentResolutionIndex = info.current_resolution_index;

  // Default initializer matches addon_arm64.node g_f7a8 (width=0, height=0, preferred=false,
  // scale=1.0).
  for (auto& r : obj.supportedResolutions) {
    r.width = 0.0;
    r.height = 0.0;
    r.preferred = false;
    r.scale = 1.0;
  }
  const size_t res_count =
      std::min<size_t>(info.supported_resolutions.size(), kMaxResolutionsPerDisplay);
  for (size_t i = 0; i < res_count; ++i) {
    obj.supportedResolutions[i].width = info.supported_resolutions[i].width;
    obj.supportedResolutions[i].height = info.supported_resolutions[i].height;
    obj.supportedResolutions[i].preferred = info.supported_resolutions[i].preferred;
    obj.supportedResolutions[i].scale = info.supported_resolutions[i].scale;
  }

  std::memset(obj.name, 0, sizeof(obj.name));
  const size_t copy_len = std::min<size_t>(info.name.size(), 255u);
  if (copy_len > 0) {
    std::memcpy(obj.name, info.name.data(), copy_len);
  }
  obj.rotateDeg = info.rotate_deg;
  // Non-virtual displays clamp refreshRate at 90 Hz; virtual displays are uncapped (WP-7 §4.6).
  obj.refreshRate = (info.type == DisplayType::kVirtual)
                        ? info.refresh_rate
                        : std::min(info.refresh_rate, kMaxPhysicalDisplayRefreshHz);
  return obj;
}

}  // namespace openpico::capture
