// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/dp_vr_display.h"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <string>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"

#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
#include <wayland-client.h>

#include "drm-lease-v1-client-protocol.h"
#endif

#if defined(OPENPICO_HAS_VULKAN) && OPENPICO_HAS_VULKAN
#include <vulkan/vulkan.h>
#endif

namespace openpico::vr {

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kRunningUnderSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kRunningUnderSanitizer = true;
#else
constexpr bool kRunningUnderSanitizer = false;
#endif
#else
constexpr bool kRunningUnderSanitizer = false;
#endif

constexpr std::array<uint8_t, 8> kEdidHeader{0x00U, 0xFFU, 0xFFU, 0xFFU,
                                             0xFFU, 0xFFU, 0xFFU, 0x00U};

bool VerifyChecksum128(std::span<const uint8_t> block) noexcept {
  if (block.size() < 128U) {
    return false;
  }
  uint32_t sum = 0U;
  for (size_t i = 0U; i < 128U; ++i) {
    sum += block[i];
  }
  return (sum & 0xFFU) == 0U;
}

std::string TrimEdidAscii(std::span<const uint8_t> bytes) {
  std::string out;
  out.reserve(bytes.size());
  for (const uint8_t b : bytes) {
    if (b == 0x0AU || b == 0x00U) {
      break;
    }
    if (b >= 0x20U && b <= 0x7EU) {
      out.push_back(static_cast<char>(b));
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

bool ParseDtd18(std::span<const uint8_t> d, EdidTiming* out) noexcept {
  if (d.size() < 18U || out == nullptr) {
    return false;
  }
  const uint32_t pclk_10khz =
      static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8U);
  if (pclk_10khz == 0U) {
    return false;
  }
  const uint32_t h_active =
      static_cast<uint32_t>(d[2]) | ((static_cast<uint32_t>(d[4]) & 0xF0U) << 4U);
  const uint32_t h_blank =
      static_cast<uint32_t>(d[3]) | ((static_cast<uint32_t>(d[4]) & 0x0FU) << 8U);
  const uint32_t v_active =
      static_cast<uint32_t>(d[5]) | ((static_cast<uint32_t>(d[7]) & 0xF0U) << 4U);
  const uint32_t v_blank =
      static_cast<uint32_t>(d[6]) | ((static_cast<uint32_t>(d[7]) & 0x0FU) << 8U);

  const uint64_t h_total = static_cast<uint64_t>(h_active) + static_cast<uint64_t>(h_blank);
  const uint64_t v_total = static_cast<uint64_t>(v_active) + static_cast<uint64_t>(v_blank);
  if (h_active == 0U || v_active == 0U || h_total == 0ULL || v_total == 0ULL) {
    return false;
  }
  const uint64_t pclk_hz = static_cast<uint64_t>(pclk_10khz) * 10000ULL;
  const double refresh =
      static_cast<double>(pclk_hz) / (static_cast<double>(h_total) * static_cast<double>(v_total));
  if (!std::isfinite(refresh) || refresh <= 0.0 || refresh > 1000.0) {
    return false;
  }

  out->width = h_active;
  out->height = v_active;
  out->pixel_clock_hz = pclk_hz;
  out->refresh_hz = static_cast<float>(refresh);
  out->from_displayid = false;
  out->preferred = false;
  return true;
}

constexpr size_t kMaxEdidTimings = 256U;

void ParseDisplayIdExtension(std::span<const uint8_t> ext, EdidInfo& info) {
  if (ext.size() < 128U || ext[0] != 0x70U || !VerifyChecksum128(ext)) {
    return;
  }
  const size_t payload_len = ext[2];
  if (payload_len == 0U || (5U + payload_len) > 127U) {
    return;
  }

  size_t pos = 5U;
  const size_t end = 5U + payload_len;
  while (pos + 3U <= end) {
    const uint8_t tag = ext[pos];
    const size_t block_len = ext[pos + 2U];
    pos += 3U;
    if (block_len > (end - pos)) {
      break;
    }

    if (tag == 0x03U || tag == 0x22U) {
      // DisplayID 1.3 Type I (0x03, 10 kHz clock) or DisplayID 2.0 Type VII (0x22, 1 kHz clock).
      const uint64_t clock_unit_hz = (tag == 0x22U) ? 1000ULL : 10000ULL;
      for (size_t off = 0U; off + 20U <= block_len && info.timings.size() < kMaxEdidTimings;
           off += 20U) {
        const uint8_t* b = ext.data() + pos + off;
        const uint32_t raw_clk = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8U) |
                                 (static_cast<uint32_t>(b[2]) << 16U);
        const uint64_t pclk_hz = (static_cast<uint64_t>(raw_clk) + 1ULL) * clock_unit_hz;
        const bool preferred = (b[3] & 0x80U) != 0U;
        const uint32_t h_active =
            (static_cast<uint32_t>(b[4]) | (static_cast<uint32_t>(b[5]) << 8U)) + 1U;
        const uint32_t h_blank =
            (static_cast<uint32_t>(b[6]) | (static_cast<uint32_t>(b[7]) << 8U)) + 1U;
        const uint32_t v_active =
            (static_cast<uint32_t>(b[12]) | (static_cast<uint32_t>(b[13]) << 8U)) + 1U;
        const uint32_t v_blank =
            (static_cast<uint32_t>(b[14]) | (static_cast<uint32_t>(b[15]) << 8U)) + 1U;

        const uint64_t h_total = static_cast<uint64_t>(h_active) + static_cast<uint64_t>(h_blank);
        const uint64_t v_total = static_cast<uint64_t>(v_active) + static_cast<uint64_t>(v_blank);
        if (h_total == 0ULL || v_total == 0ULL) {
          continue;
        }
        const double refresh = static_cast<double>(pclk_hz) /
                               (static_cast<double>(h_total) * static_cast<double>(v_total));
        if (!std::isfinite(refresh) || refresh <= 0.0 || refresh > 1000.0) {
          continue;
        }
        EdidTiming timing{};
        timing.width = h_active;
        timing.height = v_active;
        timing.pixel_clock_hz = pclk_hz;
        timing.refresh_hz = static_cast<float>(refresh);
        timing.from_displayid = true;
        timing.preferred = preferred;
        info.timings.push_back(timing);
      }
    }
    pos += block_len;
  }
}

void ParseCeaExtension(std::span<const uint8_t> ext, EdidInfo& info) {
  if (ext.size() < 128U || ext[0] != 0x02U || !VerifyChecksum128(ext)) {
    return;
  }
  const size_t dtd_start = ext[2];
  if (dtd_start < 4U || dtd_start > 127U) {
    return;
  }
  for (size_t off = dtd_start; off + 18U <= 127U && info.timings.size() < kMaxEdidTimings;
       off += 18U) {
    EdidTiming timing{};
    if (ParseDtd18(ext.subspan(off, 18U), &timing)) {
      info.timings.push_back(timing);
    }
  }
}

std::string ReadSmallTextFile(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return {};
  }
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
    line.pop_back();
  }
  return line;
}

std::vector<uint8_t> ReadBinaryFile(const std::filesystem::path& path, size_t max_bytes) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  std::vector<uint8_t> out;
  out.reserve(256U);
  std::array<char, 512> chunk{};
  while (out.size() < max_bytes && in.good()) {
    const size_t to_read = std::min(chunk.size(), max_bytes - out.size());
    in.read(chunk.data(), static_cast<std::streamsize>(to_read));
    const std::streamsize got = in.gcount();
    if (got <= 0) {
      break;
    }
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(chunk.data()),
               reinterpret_cast<const uint8_t*>(chunk.data() + got));
  }
  return out;
}

bool ParseModeWxH(std::string_view mode, uint32_t* out_w, uint32_t* out_h) noexcept {
  if (out_w == nullptr || out_h == nullptr) {
    return false;
  }
  const size_t xpos = mode.find('x');
  if (xpos == std::string_view::npos || xpos == 0U || xpos + 1U >= mode.size()) {
    return false;
  }
  constexpr uint64_t kMaxModeDim = 65535U;
  uint64_t w = 0U;
  uint64_t h = 0U;
  for (size_t i = 0U; i < xpos; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(mode[i]))) {
      return false;
    }
    const auto digit = static_cast<uint64_t>(static_cast<unsigned char>(mode[i]) -
                                             static_cast<unsigned char>('0'));
    w = w * uint64_t{10} + digit;
    if (w > kMaxModeDim) {
      return false;
    }
  }
  bool saw_h_digit = false;
  for (size_t i = xpos + 1U; i < mode.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(mode[i]))) {
      break;
    }
    saw_h_digit = true;
    const auto digit = static_cast<uint64_t>(static_cast<unsigned char>(mode[i]) -
                                             static_cast<unsigned char>('0'));
    h = h * uint64_t{10} + digit;
    if (h > kMaxModeDim) {
      return false;
    }
  }
  if (!saw_h_digit || w == 0U || h == 0U) {
    return false;
  }
  *out_w = static_cast<uint32_t>(w);
  *out_h = static_cast<uint32_t>(h);
  return true;
}

bool ContainsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
  if (needle.empty() || haystack.size() < needle.size()) {
    return false;
  }
  for (size_t i = 0U; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (size_t j = 0U; j < needle.size(); ++j) {
      if (std::toupper(static_cast<unsigned char>(haystack[i + j])) !=
          std::toupper(static_cast<unsigned char>(needle[j]))) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

}  // namespace

// -----------------------------------------------------------------------------
// EDID 1.4 + DisplayID Parser
// -----------------------------------------------------------------------------

common::StatusOr<EdidInfo> ParseEdidBlock(std::span<const uint8_t> edid) {
  if (edid.size() < 128U) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "EDID buffer shorter than 128 bytes"));
  }
  if (!std::equal(kEdidHeader.begin(), kEdidHeader.end(), edid.begin())) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "EDID header magic mismatch"));
  }
  if (!VerifyChecksum128(edid.subspan(0U, 128U))) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "EDID base block checksum invalid"));
  }

  const uint16_t raw_mfg =
      static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8U) | edid[9]);
  const uint8_t c0 = static_cast<uint8_t>((raw_mfg >> 10U) & 0x1FU);
  const uint8_t c1 = static_cast<uint8_t>((raw_mfg >> 5U) & 0x1FU);
  const uint8_t c2 = static_cast<uint8_t>(raw_mfg & 0x1FU);
  if (c0 < 1U || c0 > 26U || c1 < 1U || c1 > 26U || c2 < 1U || c2 > 26U) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "EDID PNP manufacturer ID invalid"));
  }

  EdidInfo info{};
  info.manufacturer_id.push_back(static_cast<char>('@' + c0));
  info.manufacturer_id.push_back(static_cast<char>('@' + c1));
  info.manufacturer_id.push_back(static_cast<char>('@' + c2));
  info.product_code = static_cast<uint16_t>(static_cast<uint16_t>(edid[10]) |
                                            (static_cast<uint16_t>(edid[11]) << 8U));
  info.serial_number = static_cast<uint32_t>(edid[12]) | (static_cast<uint32_t>(edid[13]) << 8U) |
                       (static_cast<uint32_t>(edid[14]) << 16U) |
                       (static_cast<uint32_t>(edid[15]) << 24U);
  info.manufacture_week = edid[16];
  info.manufacture_year = static_cast<uint16_t>(1990U + static_cast<uint16_t>(edid[17]));
  info.edid_version = edid[18];
  info.edid_revision = edid[19];
  info.physical_width_cm = edid[21];
  info.physical_height_cm = edid[22];

  // Parse 4 18-byte descriptor slots at bytes 54..125.
  for (size_t slot = 0U; slot < 4U; ++slot) {
    const auto desc = edid.subspan(54U + slot * 18U, 18U);
    if (desc[0] == 0U && desc[1] == 0U && desc[2] == 0U) {
      if (desc[3] == 0xFCU) {
        info.monitor_name = TrimEdidAscii(desc.subspan(5U, 13U));
      } else if (desc[3] == 0xFFU) {
        info.serial_string = TrimEdidAscii(desc.subspan(5U, 13U));
      }
    } else {
      EdidTiming timing{};
      if (ParseDtd18(desc, &timing)) {
        if (slot == 0U) {
          timing.preferred = true;
        }
        info.timings.push_back(timing);
      }
    }
  }

  // Parse extension blocks (DisplayID 1.3/2.0 & CEA-861) when present.
  const size_t ext_count = edid[126];
  const size_t avail_exts = (edid.size() - 128U) / 128U;
  const size_t to_parse = std::min(ext_count, avail_exts);
  for (size_t i = 0U; i < to_parse; ++i) {
    const auto ext = edid.subspan(128U + i * 128U, 128U);
    if (ext[0] == 0x70U) {
      ParseDisplayIdExtension(ext, info);
    } else if (ext[0] == 0x02U) {
      ParseCeaExtension(ext, info);
    }
  }

  // Select preferred timing: prefer DisplayID preferred timing (supports >4095 px DSC modes like
  // 5176x2804@90Hz), else DisplayID largest mode, else base EDID slot 0 DTD.
  const EdidTiming* best = nullptr;
  for (const auto& t : info.timings) {
    if (t.from_displayid && t.preferred) {
      best = &t;
      break;
    }
  }
  if (best == nullptr) {
    for (const auto& t : info.timings) {
      if (t.from_displayid) {
        if (best == nullptr ||
            (static_cast<uint64_t>(t.width) * t.height >
             static_cast<uint64_t>(best->width) * best->height)) {
          best = &t;
        }
      }
    }
  }
  if (best == nullptr && !info.timings.empty()) {
    best = &info.timings.front();
  }
  if (best != nullptr) {
    info.preferred_timing = *best;
  }

  return info;
}

bool IsPicoDpVrEdid(const EdidInfo& info) noexcept {
  if (info.manufacturer_id == kPicoEdidManufacturerId) {
    return true;
  }
  if (info.product_code == kPicoSpaceProProductCode &&
      ContainsCaseInsensitive(info.monitor_name, "PICO")) {
    return true;
  }
  return ContainsCaseInsensitive(info.monitor_name, "PICO Space Pro") ||
         ContainsCaseInsensitive(info.monitor_name, "PICO DP");
}

// -----------------------------------------------------------------------------
// DRM Sysfs Connector Discovery
// -----------------------------------------------------------------------------

std::vector<DpVrConnectorInfo> DiscoverDpVrDisplays(const DpVrDiscoveryOptions& options) {
  std::vector<DpVrConnectorInfo> results;

  std::string override_conn = options.connector_override;
  if (override_conn.empty() && options.allow_env_override) {
    if (const char* env_val = std::getenv("PICO_DP_CONNECTOR");
        env_val != nullptr && env_val[0] != '\0') {
      override_conn = env_val;
    }
  }

  std::error_code ec;
  if (!std::filesystem::exists(options.sysfs_drm_root, ec) ||
      !std::filesystem::is_directory(options.sysfs_drm_root, ec)) {
    return results;
  }

  std::filesystem::directory_iterator it(options.sysfs_drm_root, ec);
  const std::filesystem::directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    const auto& entry = *it;
    const std::string name = entry.path().filename().string();
    if (!name.starts_with("card")) {
      continue;
    }
    const size_t dash = name.find('-');
    if (dash == std::string::npos || dash + 1U >= name.size()) {
      continue;
    }
    const std::string card_part = name.substr(0U, dash);
    const std::string conn_part = name.substr(dash + 1U);

    const bool is_dp = conn_part.starts_with("DP-") || conn_part.starts_with("eDP-");
    const bool matches_override =
        !override_conn.empty() && (override_conn == conn_part || override_conn == name);
    if (!is_dp && !matches_override) {
      continue;
    }

    DpVrConnectorInfo info{};
    info.sysfs_name = name;
    info.connector_name = conn_part;
    info.drm_card_path = "/dev/dri/" + card_part;
    info.matched_override = matches_override;

    const std::string status = ReadSmallTextFile(entry.path() / "status");
    info.connected = (status == "connected");

    const std::vector<uint8_t> edid_bytes = ReadBinaryFile(entry.path() / "edid", 4096U);
    if (!edid_bytes.empty()) {
      if (auto parsed = ParseEdidBlock(edid_bytes); parsed) {
        info.preferred_width = parsed->preferred_timing.width;
        info.preferred_height = parsed->preferred_timing.height;
        info.preferred_refresh_hz = parsed->preferred_timing.refresh_hz;
        info.is_pico_hmd = IsPicoDpVrEdid(*parsed) || matches_override;
        info.edid = std::move(*parsed);
      }
    }

    if (info.preferred_width == 0U || info.preferred_height == 0U) {
      const std::string first_mode = ReadSmallTextFile(entry.path() / "modes");
      uint32_t mw = 0U;
      uint32_t mh = 0U;
      if (ParseModeWxH(first_mode, &mw, &mh)) {
        info.preferred_width = mw;
        info.preferred_height = mh;
      }
    }
    if (matches_override) {
      info.is_pico_hmd = true;
    }

    results.push_back(std::move(info));
  }

  std::sort(results.begin(), results.end(),
            [](const DpVrConnectorInfo& a, const DpVrConnectorInfo& b) {
              if (a.matched_override != b.matched_override) {
                return a.matched_override > b.matched_override;
              }
              if (a.is_pico_hmd != b.is_pico_hmd) {
                return a.is_pico_hmd > b.is_pico_hmd;
              }
              if (a.connected != b.connected) {
                return a.connected > b.connected;
              }
              return a.sysfs_name < b.sysfs_name;
            });

  return results;
}

// -----------------------------------------------------------------------------
// Wayland wp_drm_lease_v1 Direct-Mode DRM Lease Manager
// -----------------------------------------------------------------------------

struct DrmLeaseHandle::Impl {
  base::UniqueFd leased_fd;
  LeasableConnectorInfo connector{};
#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
  wl_display* display = nullptr;
  wl_registry* registry = nullptr;
  wp_drm_lease_device_v1* lease_device = nullptr;
  wp_drm_lease_v1* lease = nullptr;
#endif

  ~Impl() { Release(); }

  void Release() noexcept {
    leased_fd.Reset();
#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
    if (lease != nullptr) {
      wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(lease), nullptr);
      wp_drm_lease_v1_destroy(lease);
      lease = nullptr;
    }
    if (lease_device != nullptr) {
      wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(lease_device), nullptr);
      wp_drm_lease_device_v1_release(lease_device);
      if (display != nullptr) {
        (void)wl_display_roundtrip(display);
      }
      wp_drm_lease_device_v1_destroy(lease_device);
      lease_device = nullptr;
    }
    if (registry != nullptr) {
      wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(registry), nullptr);
      wl_registry_destroy(registry);
      registry = nullptr;
    }
    if (display != nullptr) {
      wl_display_disconnect(display);
      display = nullptr;
    }
#endif
  }
};

DrmLeaseHandle::DrmLeaseHandle(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
DrmLeaseHandle::~DrmLeaseHandle() = default;
DrmLeaseHandle::DrmLeaseHandle(DrmLeaseHandle&&) noexcept = default;
DrmLeaseHandle& DrmLeaseHandle::operator=(DrmLeaseHandle&&) noexcept = default;

bool DrmLeaseHandle::Valid() const noexcept { return impl_ != nullptr && impl_->leased_fd.Valid(); }

int DrmLeaseHandle::LeasedFd() const noexcept {
  return impl_ != nullptr ? impl_->leased_fd.Get() : -1;
}

const LeasableConnectorInfo& DrmLeaseHandle::Connector() const noexcept {
  static const LeasableConnectorInfo kEmpty{};
  return impl_ != nullptr ? impl_->connector : kEmpty;
}

void DrmLeaseHandle::Release() noexcept {
  if (impl_ != nullptr) {
    impl_->Release();
    impl_.reset();
  }
}

bool WaylandDrmLeaseManager::IsCompiledWithWaylandDrmLease() noexcept {
#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
  return true;
#else
  return false;
#endif
}

#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
namespace {

struct ConnectorOffer {
  wp_drm_lease_connector_v1* proxy = nullptr;
  LeasableConnectorInfo info{};
  bool done = false;
};

struct LeaseDeviceSession {
  wp_drm_lease_device_v1* proxy = nullptr;
  base::UniqueFd non_master_drm_fd;
  std::vector<std::unique_ptr<ConnectorOffer>> connectors;
  bool done = false;
  bool released = false;
};

struct WaylandLeaseClientState {
  std::vector<std::unique_ptr<LeaseDeviceSession>> devices;
};

void OnConnectorName(void* data, wp_drm_lease_connector_v1*, const char* name) {
  auto* offer = static_cast<ConnectorOffer*>(data);
  if (offer != nullptr && name != nullptr) {
    offer->info.name = name;
  }
}

void OnConnectorDescription(void* data, wp_drm_lease_connector_v1*, const char* desc) {
  auto* offer = static_cast<ConnectorOffer*>(data);
  if (offer != nullptr && desc != nullptr) {
    offer->info.description = desc;
  }
}

void OnConnectorId(void* data, wp_drm_lease_connector_v1*, uint32_t connector_id) {
  auto* offer = static_cast<ConnectorOffer*>(data);
  if (offer != nullptr) {
    offer->info.drm_connector_id = connector_id;
  }
}

void OnConnectorDone(void* data, wp_drm_lease_connector_v1*) {
  auto* offer = static_cast<ConnectorOffer*>(data);
  if (offer != nullptr) {
    offer->done = true;
  }
}

void OnConnectorWithdrawn(void* data, wp_drm_lease_connector_v1*) {
  auto* offer = static_cast<ConnectorOffer*>(data);
  if (offer != nullptr) {
    offer->info.withdrawn = true;
  }
}

const wp_drm_lease_connector_v1_listener kConnectorListener{
    OnConnectorName, OnConnectorDescription, OnConnectorId, OnConnectorDone, OnConnectorWithdrawn,
};

void OnDeviceDrmFd(void* data, wp_drm_lease_device_v1*, int32_t fd) {
  auto* dev = static_cast<LeaseDeviceSession*>(data);
  if (dev != nullptr) {
    dev->non_master_drm_fd.Reset(fd);
  } else if (fd >= 0) {
    ::close(fd);
  }
}

void OnDeviceConnector(void* data, wp_drm_lease_device_v1*, wp_drm_lease_connector_v1* id) {
  auto* dev = static_cast<LeaseDeviceSession*>(data);
  if (dev == nullptr) {
    wp_drm_lease_connector_v1_destroy(id);
    return;
  }
  auto offer = std::make_unique<ConnectorOffer>();
  offer->proxy = id;
  wp_drm_lease_connector_v1_add_listener(id, &kConnectorListener, offer.get());
  dev->connectors.push_back(std::move(offer));
}

void OnDeviceDone(void* data, wp_drm_lease_device_v1*) {
  auto* dev = static_cast<LeaseDeviceSession*>(data);
  if (dev != nullptr) {
    dev->done = true;
  }
}

void OnDeviceReleased(void* data, wp_drm_lease_device_v1*) {
  auto* dev = static_cast<LeaseDeviceSession*>(data);
  if (dev != nullptr) {
    dev->released = true;
  }
}

const wp_drm_lease_device_v1_listener kDeviceListener{
    OnDeviceDrmFd, OnDeviceConnector, OnDeviceDone, OnDeviceReleased,
};

void OnRegistryGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface,
                      uint32_t version) {
  auto* state = static_cast<WaylandLeaseClientState*>(data);
  if (state == nullptr || interface == nullptr) {
    return;
  }
  if (std::strcmp(interface, wp_drm_lease_device_v1_interface.name) == 0) {
    const uint32_t bind_ver = std::min(version, 1U);
    auto* dev_proxy = static_cast<wp_drm_lease_device_v1*>(
        wl_registry_bind(registry, name, &wp_drm_lease_device_v1_interface, bind_ver));
    if (dev_proxy != nullptr) {
      auto dev = std::make_unique<LeaseDeviceSession>();
      dev->proxy = dev_proxy;
      wp_drm_lease_device_v1_add_listener(dev_proxy, &kDeviceListener, dev.get());
      state->devices.push_back(std::move(dev));
    }
  }
}

void OnRegistryGlobalRemove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener{OnRegistryGlobal, OnRegistryGlobalRemove};

struct LeaseOutcome {
  base::UniqueFd leased_fd;
  bool finished = false;
};

void OnLeaseFd(void* data, wp_drm_lease_v1*, int32_t fd) {
  auto* out = static_cast<LeaseOutcome*>(data);
  if (out != nullptr) {
    out->leased_fd.Reset(fd);
  } else if (fd >= 0) {
    ::close(fd);
  }
}

void OnLeaseFinished(void* data, wp_drm_lease_v1*) {
  auto* out = static_cast<LeaseOutcome*>(data);
  if (out != nullptr) {
    out->finished = true;
  }
}

const wp_drm_lease_v1_listener kLeaseListener{OnLeaseFd, OnLeaseFinished};

void DestroyTemporaryDevices(WaylandLeaseClientState& state, wl_display* display,
                             wl_registry* registry, wp_drm_lease_device_v1* keep_device) noexcept {
  // Detach registry listener first so hotplug globals cannot bind new proxies during teardown.
  if (registry != nullptr) {
    wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(registry), nullptr);
  }
  std::vector<wp_drm_lease_device_v1*> releasing;
  releasing.reserve(state.devices.size());
  for (auto& dev : state.devices) {
    for (auto& offer : dev->connectors) {
      if (offer->proxy != nullptr) {
        wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(offer->proxy), nullptr);
        wp_drm_lease_connector_v1_destroy(offer->proxy);
        offer->proxy = nullptr;
      }
    }
    dev->connectors.clear();
    dev->non_master_drm_fd.Reset();
    if (dev->proxy != nullptr && dev->proxy != keep_device) {
      // wp_drm_lease_device_v1.release is NOT a Wayland protocol destructor; wait for the
      // compositor's `released` event via roundtrip and then destroy the client wl_proxy.
      wp_drm_lease_device_v1_release(dev->proxy);
      releasing.push_back(dev->proxy);
      dev->proxy = nullptr;
    }
  }
  if (display != nullptr) {
    (void)wl_display_roundtrip(display);
  }
  // Destroy any late-arriving connector offers or DRM FDs delivered before `released`.
  for (auto& dev : state.devices) {
    for (auto& offer : dev->connectors) {
      if (offer->proxy != nullptr) {
        wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(offer->proxy), nullptr);
        wp_drm_lease_connector_v1_destroy(offer->proxy);
        offer->proxy = nullptr;
      }
    }
    dev->connectors.clear();
    dev->non_master_drm_fd.Reset();
  }
  for (wp_drm_lease_device_v1* proxy : releasing) {
    wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(proxy), nullptr);
    wp_drm_lease_device_v1_destroy(proxy);
  }
  if (keep_device != nullptr) {
    wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(keep_device), nullptr);
  }
}

}  // namespace
#endif

common::StatusOr<std::vector<LeasableConnectorInfo>>
WaylandDrmLeaseManager::EnumerateLeasableConnectors(std::string_view wayland_display) {
#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
  const std::string disp_str(wayland_display);
  wl_display* display = wl_display_connect(disp_str.empty() ? nullptr : disp_str.c_str());
  if (display == nullptr) {
    OPENPICO_LOG_WARN("WaylandDrmLeaseManager could not connect to Wayland display '{}'",
                      disp_str.empty() ? "<default>" : disp_str);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EDU, "Wayland display unavailable"));
  }

  wl_registry* registry = wl_display_get_registry(display);
  if (registry == nullptr) {
    wl_display_disconnect(display);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EDU, "Failed to obtain Wayland registry"));
  }

  WaylandLeaseClientState state{};
  wl_registry_add_listener(registry, &kRegistryListener, &state);
  (void)wl_display_roundtrip(display);  // Discover globals
  (void)wl_display_roundtrip(display);  // Receive drm_fd + connectors
  (void)wl_display_roundtrip(display);  // Receive connector properties + done

  std::vector<LeasableConnectorInfo> connectors;
  for (const auto& dev : state.devices) {
    for (const auto& offer : dev->connectors) {
      if (!offer->info.withdrawn) {
        connectors.push_back(offer->info);
      }
    }
  }

  const bool had_device = !state.devices.empty();
  DestroyTemporaryDevices(state, display, registry, nullptr);
  wl_registry_destroy(registry);
  wl_display_disconnect(display);

  if (!had_device) {
    return std::unexpected(common::Result(
        common::kDomainEngine, 0x03EDU, "Wayland compositor does not advertise wp_drm_lease_v1"));
  }
  return connectors;
#else
  (void)wayland_display;
  OPENPICO_LOG_WARN("WaylandDrmLeaseManager built without wp_drm_lease_v1 protocol support");
  return std::unexpected(common::Result(
      common::kDomainEngine, 0x03EDU, "Built without Wayland wp_drm_lease_v1 protocol support"));
#endif
}

common::StatusOr<DrmLeaseHandle> WaylandDrmLeaseManager::AcquireLease(
    std::string_view connector_name, std::string_view wayland_display) {
#if defined(OPENPICO_HAS_WAYLAND_DRM_LEASE) && OPENPICO_HAS_WAYLAND_DRM_LEASE
  const std::string disp_str(wayland_display);
  wl_display* display = wl_display_connect(disp_str.empty() ? nullptr : disp_str.c_str());
  if (display == nullptr) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EDU, "Wayland display unavailable"));
  }

  wl_registry* registry = wl_display_get_registry(display);
  if (registry == nullptr) {
    wl_display_disconnect(display);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EDU, "Failed to obtain Wayland registry"));
  }

  WaylandLeaseClientState state{};
  wl_registry_add_listener(registry, &kRegistryListener, &state);
  (void)wl_display_roundtrip(display);
  (void)wl_display_roundtrip(display);
  (void)wl_display_roundtrip(display);

  LeaseDeviceSession* target_dev = nullptr;
  ConnectorOffer* target_offer = nullptr;
  for (auto& dev : state.devices) {
    for (auto& offer : dev->connectors) {
      if (offer->info.withdrawn) {
        continue;
      }
      if (connector_name.empty() || offer->info.name == connector_name) {
        target_dev = dev.get();
        target_offer = offer.get();
        break;
      }
    }
    if (target_offer != nullptr) {
      break;
    }
  }

  if (target_dev == nullptr || target_offer == nullptr) {
    const bool had_device = !state.devices.empty();
    DestroyTemporaryDevices(state, display, registry, nullptr);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return std::unexpected(common::Result(
        common::kDomainEngine, 0x03EDU,
        had_device ? "Requested leasable DRM connector not advertised by compositor"
                   : "Wayland compositor does not advertise wp_drm_lease_v1"));
  }

  const LeasableConnectorInfo chosen_info = target_offer->info;
  wp_drm_lease_request_v1* req = wp_drm_lease_device_v1_create_lease_request(target_dev->proxy);
  if (req == nullptr) {
    DestroyTemporaryDevices(state, display, registry, nullptr);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "Failed to create wp_drm_lease_request_v1"));
  }
  wp_drm_lease_request_v1_request_connector(req, target_offer->proxy);
  wp_drm_lease_v1* lease = wp_drm_lease_request_v1_submit(req);
  if (lease == nullptr) {
    DestroyTemporaryDevices(state, display, registry, nullptr);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "Failed to submit wp_drm_lease_request_v1"));
  }

  LeaseOutcome outcome{};
  wp_drm_lease_v1_add_listener(lease, &kLeaseListener, &outcome);
  (void)wl_display_roundtrip(display);
  // Detach stack-local LeaseOutcome pointer before leaving scope so late events cannot UAF.
  wl_proxy_set_user_data(reinterpret_cast<wl_proxy*>(lease), nullptr);

  if (!outcome.leased_fd.Valid() || outcome.finished) {
    wp_drm_lease_v1_destroy(lease);
    DestroyTemporaryDevices(state, display, registry, nullptr);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EDU, "Compositor declined DRM lease request"));
  }

  // Keep the owning Wayland display & lease proxy alive inside DrmLeaseHandle so the compositor
  // preserves the lease until the caller explicitly releases or destroys the handle.
  wp_drm_lease_device_v1* kept_device = target_dev->proxy;
  DestroyTemporaryDevices(state, display, registry, kept_device);

  auto impl = std::make_unique<DrmLeaseHandle::Impl>();
  impl->leased_fd = std::move(outcome.leased_fd);
  impl->connector = chosen_info;
  impl->display = display;
  impl->registry = registry;
  impl->lease_device = kept_device;
  impl->lease = lease;
  return DrmLeaseHandle(std::move(impl));
#else
  (void)connector_name;
  (void)wayland_display;
  return std::unexpected(common::Result(
      common::kDomainEngine, 0x03EDU, "Built without Wayland wp_drm_lease_v1 protocol support"));
#endif
}

// -----------------------------------------------------------------------------
// Vulkan VK_KHR_display / VK_EXT_acquire_drm_display Probe Helper
// -----------------------------------------------------------------------------

VulkanDirectDisplayProbeResult ProbeVulkanDirectDisplay() {
  VulkanDirectDisplayProbeResult result{};
  if (kRunningUnderSanitizer) {
    result.diagnostic_message = "Vulkan ICD probe skipped under sanitizer runtime";
    return result;
  }
#if defined(OPENPICO_HAS_VULKAN) && OPENPICO_HAS_VULKAN
  base::UniqueDlHandle vk_lib = base::UniqueDlHandle::Open("libvulkan.so.1");
  if (!vk_lib) {
    result.diagnostic_message = "libvulkan.so.1 not available on this host";
    return result;
  }

  const auto get_inst_proc = vk_lib.LoadSymbol<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
  if (get_inst_proc == nullptr) {
    result.diagnostic_message = "vkGetInstanceProcAddr missing in libvulkan.so.1";
    return result;
  }
  result.vulkan_loader_available = true;

  const auto enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
      get_inst_proc(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
  const auto create_inst = reinterpret_cast<PFN_vkCreateInstance>(
      get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance"));
  if (enum_inst_ext == nullptr || create_inst == nullptr) {
    result.diagnostic_message = "Vulkan loader missing core instance entrypoints";
    return result;
  }

  uint32_t ext_count = 0U;
  if (enum_inst_ext(nullptr, &ext_count, nullptr) != VK_SUCCESS) {
    result.diagnostic_message = "vkEnumerateInstanceExtensionProperties failed";
    return result;
  }
  std::vector<VkExtensionProperties> exts(ext_count);
  if (ext_count > 0U && enum_inst_ext(nullptr, &ext_count, exts.data()) == VK_SUCCESS) {
    for (const auto& ext : exts) {
      const std::string_view name(ext.extensionName);
      if (name == "VK_KHR_display") {
        result.has_khr_display = true;
      } else if (name == "VK_EXT_direct_mode_display") {
        result.has_ext_direct_mode_display = true;
      } else if (name == "VK_EXT_acquire_drm_display") {
        result.has_ext_acquire_drm_display = true;
      }
    }
  }

  std::vector<const char*> enabled_exts;
  if (result.has_khr_display) {
    enabled_exts.push_back("VK_KHR_display");
  }
  if (result.has_ext_direct_mode_display) {
    enabled_exts.push_back("VK_EXT_direct_mode_display");
  }
  if (result.has_ext_acquire_drm_display) {
    enabled_exts.push_back("VK_EXT_acquire_drm_display");
  }

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "OpenPICOConnect-DPVR-Probe";
  app_info.apiVersion = VK_API_VERSION_1_1;

  VkInstanceCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ci.pApplicationInfo = &app_info;
  ci.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
  ci.ppEnabledExtensionNames = enabled_exts.empty() ? nullptr : enabled_exts.data();

  VkInstance instance = VK_NULL_HANDLE;
  if (create_inst(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
    result.diagnostic_message = "vkCreateInstance failed (no usable Vulkan ICD)";
    return result;
  }

  const auto destroy_inst =
      reinterpret_cast<PFN_vkDestroyInstance>(get_inst_proc(instance, "vkDestroyInstance"));
  const auto enum_phys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
      get_inst_proc(instance, "vkEnumeratePhysicalDevices"));
  const auto get_phys_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
      get_inst_proc(instance, "vkGetPhysicalDeviceProperties"));
  const auto get_display_props = reinterpret_cast<PFN_vkGetPhysicalDeviceDisplayPropertiesKHR>(
      get_inst_proc(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR"));

  if (enum_phys != nullptr && get_phys_props != nullptr) {
    uint32_t dev_count = 0U;
    if (enum_phys(instance, &dev_count, nullptr) == VK_SUCCESS && dev_count > 0U) {
      std::vector<VkPhysicalDevice> devs(dev_count);
      if (enum_phys(instance, &dev_count, devs.data()) == VK_SUCCESS) {
        for (VkPhysicalDevice dev : devs) {
          VkPhysicalDeviceProperties props{};
          get_phys_props(dev, &props);
          result.physical_device_names.emplace_back(props.deviceName);

          if (result.has_khr_display && get_display_props != nullptr) {
            uint32_t disp_count = 0U;
            if (get_display_props(dev, &disp_count, nullptr) == VK_SUCCESS && disp_count > 0U) {
              std::vector<VkDisplayPropertiesKHR> disps(disp_count);
              if (get_display_props(dev, &disp_count, disps.data()) == VK_SUCCESS) {
                for (const auto& d : disps) {
                  VulkanDirectDisplayInfo di{};
                  di.display_name = d.displayName != nullptr ? d.displayName : "";
                  di.physical_width_mm = d.physicalDimensions.width;
                  di.physical_height_mm = d.physicalDimensions.height;
                  di.resolution_width = d.physicalResolution.width;
                  di.resolution_height = d.physicalResolution.height;
                  result.direct_displays.push_back(std::move(di));
                }
              }
            }
          }
        }
      }
    }
  }

  if (destroy_inst != nullptr) {
    destroy_inst(instance, nullptr);
  }

  result.diagnostic_message = result.has_ext_acquire_drm_display
                                  ? "Vulkan direct-mode DRM display acquisition supported"
                                  : "Vulkan available; VK_EXT_acquire_drm_display not advertised";
#else
  result.diagnostic_message = "Built without Vulkan headers";
#endif
  return result;
}

}  // namespace openpico::vr
