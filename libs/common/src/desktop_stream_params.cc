#include "openpico/common/desktop_stream_params.h"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace openpico::common {

uint32_t NormalizeDesktopFps(int32_t raw_fps) noexcept {
  if (raw_fps <= 0) {
    return kDefaultDesktopFps;
  }
  int64_t fps = static_cast<int64_t>(raw_fps);
  if (fps > 1000) {
    fps = (fps + 500) / 1000;
  }
  return static_cast<uint32_t>(std::clamp<int64_t>(
      fps, static_cast<int64_t>(kMinDesktopFps), static_cast<int64_t>(kMaxDesktopFps)));
}

uint32_t NormalizeDisplayRefreshHz(uint32_t raw_refresh) noexcept {
  if (raw_refresh == 0U) {
    return kDefaultDesktopFps;
  }
  uint64_t hz = static_cast<uint64_t>(raw_refresh);
  if (hz > 1000ULL) {
    hz = (hz + 500ULL) / 1000ULL;
  }
  return static_cast<uint32_t>(std::clamp<uint64_t>(
      hz, static_cast<uint64_t>(kMinDesktopFps), static_cast<uint64_t>(kMaxDesktopFps)));
}

DesktopResolution ClampDesktopResolution(uint32_t w, uint32_t h, uint32_t phys_w,
                                         uint32_t phys_h) noexcept {
  const bool has_phys = (phys_w > 0U && phys_h > 0U);
  double req_w = static_cast<double>(w);
  double req_h = static_cast<double>(h);

  if (w == 0U || h == 0U) {
    if (has_phys) {
      req_w = static_cast<double>(phys_w);
      req_h = static_cast<double>(phys_h);
    } else {
      req_w = static_cast<double>(kDefaultDesktopWidth);
      req_h = static_cast<double>(kDefaultDesktopHeight);
    }
  }

  const bool landscape = (req_w >= req_h);
  const uint32_t hw_max_w = landscape ? kMaxDesktopLongEdge : kMaxDesktopShortEdge;
  const uint32_t hw_max_h = landscape ? kMaxDesktopShortEdge : kMaxDesktopLongEdge;
  const uint32_t max_w = has_phys ? std::min(phys_w, hw_max_w) : hw_max_w;
  const uint32_t max_h = has_phys ? std::min(phys_h, hw_max_h) : hw_max_h;

  if (req_w > static_cast<double>(max_w) || req_h > static_cast<double>(max_h)) {
    const double scale = std::min(static_cast<double>(max_w) / req_w,
                                  static_cast<double>(max_h) / req_h);
    req_w *= scale;
    req_h *= scale;
  }

  const auto round_even_clamped = [](double val, uint32_t max_limit) noexcept -> uint32_t {
    const uint32_t max_even = std::max<uint32_t>(2U, (max_limit / 2U) * 2U);
    const uint32_t min_even = std::min<uint32_t>(kMinDesktopDimension, max_even);
    const long long half_rounded = std::llround(val / 2.0);
    const uint32_t rounded =
        (half_rounded <= 0) ? 0U : static_cast<uint32_t>(half_rounded) * 2U;
    return std::clamp<uint32_t>(rounded, min_even, max_even);
  };

  return DesktopResolution{
      .width = round_even_clamped(req_w, max_w),
      .height = round_even_clamped(req_h, max_h),
  };
}

std::optional<float> AudioMicVolumePercentToGain(float pct) noexcept {
  if (!std::isfinite(pct) || pct < 0.0f || pct > 100.0f) {
    return std::nullopt;
  }
  return pct / 100.0f;
}

std::optional<float> AudioMicGainToVolumePercent(float gain) noexcept {
  if (!std::isfinite(gain) || gain < 0.0f || gain > 1.0f) {
    return std::nullopt;
  }
  return gain * 100.0f;
}

std::string ResolveRuntimeDir(std::string_view xdg_runtime_dir, uid_t effective_uid) {
  if (!xdg_runtime_dir.empty() && xdg_runtime_dir.front() == '/') {
    std::string candidate(xdg_runtime_dir);
    while (candidate.size() > 1U && candidate.back() == '/') {
      candidate.pop_back();
    }
    if (candidate.size() > 1U) {
      candidate += "/openpicoconnect";
      return candidate;
    }
  }
  return "/tmp/openpicoconnect_" + std::to_string(effective_uid);
}

std::string DefaultRuntimeDir() {
  const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
  return ResolveRuntimeDir(runtime_dir != nullptr ? std::string_view(runtime_dir)
                                                  : std::string_view{},
                           ::geteuid());
}

}  // namespace openpico::common
