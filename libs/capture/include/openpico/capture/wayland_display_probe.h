#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/capture/capture_types.h"

namespace openpico::capture {

// Parses `hyprctl -j monitors` JSON output into normalized DisplayInfo entries.
[[nodiscard]] std::vector<DisplayInfo> ParseHyprctlMonitorsJson(std::string_view json_text);

// Parses `swaymsg -t get_outputs` JSON output (including millihertz refresh rates).
[[nodiscard]] std::vector<DisplayInfo> ParseSwayOutputsJson(std::string_view json_text);

// Parses KDE Plasma `kscreen-doctor -j` JSON output (supporting Plasma 5 primary and
// Plasma 6 priority, KScreen rotation bitmasks, and ANSI-prefixed output).
[[nodiscard]] std::vector<DisplayInfo> ParseKscreenDoctorJson(std::string_view json_text);

// Parses generic wlroots `wlr-randr --json` output into normalized DisplayInfo entries.
[[nodiscard]] std::vector<DisplayInfo> ParseWlrRandrJson(std::string_view json_text);

// Zero-dependency Linux kernel DRM sysfs fallback (`/sys/class/drm/card*-*`).
[[nodiscard]] std::vector<DisplayInfo> EnumerateDrmSysfsDisplays(
    const std::filesystem::path& drm_root = "/sys/class/drm");

// Multi-compositor Wayland display enumeration fallback chain (run after GNOME Mutter D-Bus):
// Hyprland -> Sway -> KDE Plasma (kscreen-doctor) -> wlroots (wlr-randr) -> Linux DRM sysfs.
[[nodiscard]] std::vector<DisplayInfo> ProbeWaylandCompositorDisplays();

namespace detail {

// Runs argv directly via fork + execvp + poll with a bounded timeout (no shell/popen).
[[nodiscard]] bool RunDisplayProbeCommand(const char* const argv[], int timeout_ms,
                                          size_t max_bytes, std::string* out);

// Returns true if `executable` resolves to an executable file in PATH (or absolute path).
[[nodiscard]] bool IsExecutableInPath(std::string_view executable);

// Parses an os-release(5) key from text, handling unquoted, single-quoted, and double-quoted
// values (including backslash unescaping inside double quotes and CRLF trimming).
[[nodiscard]] std::string ParseOsReleaseValueFromText(std::string_view content,
                                                      std::string_view key);

// Formats a distro-universal actionable hint for /dev/uinput creation errors.
[[nodiscard]] std::string_view FormatUinputFailureHint(int errnum) noexcept;

}  // namespace detail

}  // namespace openpico::capture
