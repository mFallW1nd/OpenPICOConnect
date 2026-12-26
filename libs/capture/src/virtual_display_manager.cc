#include "openpico/capture/virtual_display_manager.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <utility>

#include "openpico/base/log.h"

#if defined(OPENPICO_HAS_X11)
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#endif

namespace openpico::capture {
namespace {

constexpr double kResolutionMatchEpsilon = 0.001;
constexpr double kEdgeTouchEpsilon = 1e-6;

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

}  // namespace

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

std::unique_ptr<IVirtualDisplayBackend> CreateBestVirtualDisplayBackend() {
#if defined(OPENPICO_HAS_X11)
  if (std::getenv("DISPLAY") != nullptr && std::getenv("WAYLAND_DISPLAY") == nullptr) {
    return CreateX11VirtualDisplayBackend();
  }
#endif
  return CreateHeadlessVirtualDisplayBackend();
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
  if (target == nullptr || target->empty()) return false;

  for (const auto& d : *target) {
    if (d.width <= 0.0 || d.height <= 0.0) return false;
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
    if (origins[i].width <= 0.0 || origins[i].height <= 0.0) return false;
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
  if (origins == nullptr || count == 0) return false;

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
