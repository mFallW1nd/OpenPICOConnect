// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/unique_handle.h"
#include "openpico/common/result.h"

namespace openpico::vr {

inline constexpr std::string_view kPicoEdidManufacturerId = "PIR";
inline constexpr uint16_t kPicoSpaceProProductCode = 0x3241U;
inline constexpr uint32_t kPicoDpVrNativeWidth = 5176U;
inline constexpr uint32_t kPicoDpVrNativeHeight = 2804U;
inline constexpr float kPicoDpVrNativeRefreshHz = 90.0F;

struct EdidTiming {
  uint32_t width = 0U;
  uint32_t height = 0U;
  float refresh_hz = 0.0F;
  uint64_t pixel_clock_hz = 0ULL;
  bool from_displayid = false;
  bool preferred = false;

  friend bool operator==(const EdidTiming&, const EdidTiming&) = default;
};

struct EdidInfo {
  std::string manufacturer_id;
  uint16_t product_code = 0U;
  uint32_t serial_number = 0U;
  uint8_t manufacture_week = 0U;
  uint16_t manufacture_year = 0U;
  uint8_t edid_version = 0U;
  uint8_t edid_revision = 0U;
  uint8_t physical_width_cm = 0U;
  uint8_t physical_height_cm = 0U;
  std::string monitor_name;
  std::string serial_string;
  std::vector<EdidTiming> timings;
  EdidTiming preferred_timing{};
};

// Clean-room VESA EDID 1.4 + DisplayID 1.3/2.0 & CEA-861 extension parser.
[[nodiscard]] common::StatusOr<EdidInfo> ParseEdidBlock(std::span<const uint8_t> edid);

// Returns true if the parsed EDID identifies a PICO DP-VR headset (PNP "PIR" / product 0x3241).
[[nodiscard]] bool IsPicoDpVrEdid(const EdidInfo& info) noexcept;

struct DpVrConnectorInfo {
  std::string connector_name;  // e.g. "DP-1"
  std::string sysfs_name;      // e.g. "card1-DP-1"
  std::string drm_card_path;   // e.g. "/dev/dri/card1"
  bool connected = false;
  bool is_pico_hmd = false;
  bool matched_override = false;
  uint32_t preferred_width = 0U;
  uint32_t preferred_height = 0U;
  float preferred_refresh_hz = 0.0F;
  std::optional<EdidInfo> edid;
};

struct DpVrDiscoveryOptions {
  std::filesystem::path sysfs_drm_root = "/sys/class/drm";
  std::string connector_override;  // Empty -> checks PICO_DP_CONNECTOR env if allow_env_override
  bool allow_env_override = true;
};

// Discovers DisplayPort connectors under sysfs_drm_root, parses EDIDs, and detects PICO DP-VR
// headsets (honoring explicit or PICO_DP_CONNECTOR environment override).
[[nodiscard]] std::vector<DpVrConnectorInfo> DiscoverDpVrDisplays(
    const DpVrDiscoveryOptions& options = {});

// -----------------------------------------------------------------------------
// Wayland wp_drm_lease_v1 Direct-Mode DRM Lease Manager
// -----------------------------------------------------------------------------

struct LeasableConnectorInfo {
  std::string name;
  std::string description;
  uint32_t drm_connector_id = 0U;
  bool withdrawn = false;
};

class DrmLeaseHandle {
 public:
  struct Impl;

  DrmLeaseHandle() noexcept = default;
  explicit DrmLeaseHandle(std::unique_ptr<Impl> impl) noexcept;
  ~DrmLeaseHandle();

  DrmLeaseHandle(const DrmLeaseHandle&) = delete;
  DrmLeaseHandle& operator=(const DrmLeaseHandle&) = delete;
  DrmLeaseHandle(DrmLeaseHandle&&) noexcept;
  DrmLeaseHandle& operator=(DrmLeaseHandle&&) noexcept;

  [[nodiscard]] bool Valid() const noexcept;
  [[nodiscard]] int LeasedFd() const noexcept;
  [[nodiscard]] const LeasableConnectorInfo& Connector() const noexcept;
  void Release() noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

class WaylandDrmLeaseManager {
 public:
  [[nodiscard]] static bool IsCompiledWithWaylandDrmLease() noexcept;

  [[nodiscard]] static common::StatusOr<std::vector<LeasableConnectorInfo>>
  EnumerateLeasableConnectors(std::string_view wayland_display = {});

  [[nodiscard]] static common::StatusOr<DrmLeaseHandle> AcquireLease(
      std::string_view connector_name, std::string_view wayland_display = {});
};

// -----------------------------------------------------------------------------
// Vulkan VK_KHR_display / VK_EXT_acquire_drm_display Probe Helper
// -----------------------------------------------------------------------------

struct VulkanDirectDisplayInfo {
  std::string display_name;
  uint32_t physical_width_mm = 0U;
  uint32_t physical_height_mm = 0U;
  uint32_t resolution_width = 0U;
  uint32_t resolution_height = 0U;
};

struct VulkanDirectDisplayProbeResult {
  bool vulkan_loader_available = false;
  bool has_khr_display = false;
  bool has_ext_direct_mode_display = false;
  bool has_ext_acquire_drm_display = false;
  std::vector<std::string> physical_device_names;
  std::vector<VulkanDirectDisplayInfo> direct_displays;
  std::string diagnostic_message;
};

// Runtime-probes libvulkan.so.1 for direct-mode display extensions and available displays.
[[nodiscard]] VulkanDirectDisplayProbeResult ProbeVulkanDirectDisplay();

}  // namespace openpico::vr
