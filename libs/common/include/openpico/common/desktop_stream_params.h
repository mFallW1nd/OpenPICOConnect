#pragma once

#include <sys/types.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace openpico::common {

inline constexpr uint32_t kDefaultDesktopFps = 60U;
inline constexpr uint32_t kMinDesktopFps = 15U;
inline constexpr uint32_t kMaxDesktopFps = 240U;
inline constexpr uint32_t kMaxDesktopLongEdge = 3840U;
inline constexpr uint32_t kMaxDesktopShortEdge = 2160U;
inline constexpr uint32_t kMinDesktopDimension = 64U;
inline constexpr uint32_t kDefaultDesktopWidth = 1920U;
inline constexpr uint32_t kDefaultDesktopHeight = 1080U;
inline constexpr uint32_t kDesktopSurfaceAlign = 64U;

struct DesktopResolution {
  uint32_t width = kDefaultDesktopWidth;
  uint32_t height = kDefaultDesktopHeight;

  constexpr bool operator==(const DesktopResolution&) const noexcept = default;
};

// Normalizes raw FPS (or millihertz values > 1000 such as 59940 / 90000) into Hz.
// Non-positive values default to 60 Hz; valid results are clamped to [15, 240].
[[nodiscard]] uint32_t NormalizeDesktopFps(int32_t raw_fps) noexcept;

// Unsigned convenience wrapper for display refresh rates (raw Hz or >1000 mHz).
[[nodiscard]] uint32_t NormalizeDisplayRefreshHz(uint32_t raw_refresh) noexcept;

// Clamps requested desktop streaming resolution to hardware-safe bounds:
//   - <= 3840x2160 (landscape / square) or <= 2160x3840 (portrait)
//   - even dimensions >= 64 (unless non-zero physical bounds are smaller)
//   - preserves aspect ratio on downscale
//   - never upscales past non-zero physical monitor dimensions (phys_w, phys_h)
[[nodiscard]] DesktopResolution ClampDesktopResolution(uint32_t w, uint32_t h,
                                                       uint32_t phys_w = 0U,
                                                       uint32_t phys_h = 0U) noexcept;

// Rounds a video surface dimension up to the nearest 64-pixel boundary.
// Returns 0 for 0 and saturates instead of wrapping on near-UINT32_MAX inputs.
[[nodiscard]] constexpr uint32_t AlignDimension64(uint32_t v) noexcept {
  if (v == 0U) {
    return 0U;
  }
  constexpr uint32_t kMaxAlignable =
      std::numeric_limits<uint32_t>::max() - (kDesktopSurfaceAlign - 1U);
  if (v > kMaxAlignable) {
    return kMaxAlignable;
  }
  return ((v + (kDesktopSurfaceAlign - 1U)) / kDesktopSurfaceAlign) * kDesktopSurfaceAlign;
}

// Converts microphone volume percentage [0, 100] to linear gain [0.0, 1.0].
// Rejects values < 0, > 100, NaN, or +/-Inf by returning std::nullopt.
[[nodiscard]] std::optional<float> AudioMicVolumePercentToGain(float pct) noexcept;

// Converts microphone linear gain [0.0, 1.0] to percentage [0, 100].
// Rejects values < 0, > 1, NaN, or +/-Inf by returning std::nullopt.
[[nodiscard]] std::optional<float> AudioMicGainToVolumePercent(float gain) noexcept;

// Pure resolver backing DefaultRuntimeDir(), exposed for deterministic unit testing
// without mutating process-global environment variables.
[[nodiscard]] std::string ResolveRuntimeDir(std::string_view xdg_runtime_dir,
                                            uid_t effective_uid);

// Returns "$XDG_RUNTIME_DIR/openpicoconnect" when XDG_RUNTIME_DIR is a valid absolute
// non-root path, or "/tmp/openpicoconnect_<geteuid()>" otherwise.
[[nodiscard]] std::string DefaultRuntimeDir();

}  // namespace openpico::common
