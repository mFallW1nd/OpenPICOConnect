// SPDX-License-Identifier: Apache-2.0
#include "openpico/cli/vr_commands.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/unique_handle.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/cli/control_shim_client.h"
#include "openpico/vr/vrcft_osc_server.h"

#if defined(OPENPICO_CLI_HAS_GIO)
#include <gio/gio.h>
#endif

namespace openpico::cli {

namespace {

constexpr int kPortalDbusTimeoutMs = 400;
constexpr int kOscQueryProbeTimeoutMs = 150;
constexpr size_t kMaxHttpProbeBytes = 16384U;

std::string ReadEnvOrEmpty(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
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

std::filesystem::path ResolveCurrentExePath(std::string_view argv0) {
  if (!argv0.empty()) {
    const std::filesystem::path p(argv0);
    if (p.has_parent_path()) {
      std::error_code ec;
      const auto canon = std::filesystem::weakly_canonical(p, ec);
      return (!ec && !canon.empty()) ? canon : p;
    }
  }
  std::array<char, 4096> buf{};
  const ssize_t len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1U);
  if (len > 0) {
    buf[static_cast<size_t>(len)] = '\0';
    return std::filesystem::path(buf.data());
  }
  return {};
}

std::string NormalizePathString(const std::filesystem::path& p) {
  if (p.empty()) {
    return {};
  }
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(p, ec);
  if (!ec && !canon.empty()) {
    return canon.string();
  }
  return p.lexically_normal().string();
}

bool IsOpenPicoDriverEntry(std::string_view entry, std::string_view source_norm) {
  if (!source_norm.empty() && entry == source_norm) {
    return true;
  }
  const std::filesystem::path p(entry);
  if (!source_norm.empty() && NormalizePathString(p) == source_norm) {
    return true;
  }
  const std::string fname = p.filename().string();
  return fname == "driver_openpico_linux" || fname == "openpico";
}

std::filesystem::path ResolveUserSteamVrInstallDir(const vr::SteamVrDiscoveryOptions& disc_opts,
                                                   vr::SteamVrInstallKind kind) {
  std::filesystem::path home = disc_opts.home_dir;
  if (home.empty()) {
    const std::string env_home = ReadEnvOrEmpty("HOME");
    if (!env_home.empty()) {
      home = env_home;
    }
  }
  if (kind == vr::SteamVrInstallKind::kFlatpakSteam && !home.empty()) {
    return home / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" /
           "openpicoconnect" / "steamvr" / "driver_openpico_linux";
  }
  if (disc_opts.allow_env_overrides) {
    const std::string xdg_data = ReadEnvOrEmpty("XDG_DATA_HOME");
    if (!xdg_data.empty()) {
      return std::filesystem::path(xdg_data) / "openpicoconnect" / "steamvr" /
             "driver_openpico_linux";
    }
  }
  if (!home.empty()) {
    return home / ".local" / "share" / "openpicoconnect" / "steamvr" / "driver_openpico_linux";
  }
  return std::filesystem::temp_directory_path() / "openpicoconnect" / "steamvr" /
         "driver_openpico_linux";
}

#if defined(OPENPICO_CLI_HAS_GIO)
bool IsDbusAddressSocketReachable(std::string_view addr) {
  if (addr.empty()) {
    return false;
  }
  constexpr std::string_view kUnixPathPrefix = "unix:path=";
  if (addr.starts_with(kUnixPathPrefix)) {
    std::string_view rest = addr.substr(kUnixPathPrefix.size());
    const size_t delim = rest.find_first_of(",;");
    if (delim != std::string_view::npos) {
      rest = rest.substr(0U, delim);
    }
    if (rest.empty()) {
      return false;
    }
    const std::string path(rest);
    return ::access(path.c_str(), F_OK) == 0;
  }
  return true;
}

bool QueryPortalUint32Property(GDBusConnection* bus, const char* interface_name,
                               const char* prop_name, uint32_t* out_val) {
  if (bus == nullptr || interface_name == nullptr || prop_name == nullptr || out_val == nullptr) {
    return false;
  }
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", interface_name, prop_name), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, kPortalDbusTimeoutMs, nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
    return false;
  }
  if (reply == nullptr) {
    return false;
  }
  bool ok = false;
  GVariant* inner = nullptr;
  g_variant_get(reply, "(v)", &inner);
  if (inner != nullptr) {
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
      *out_val = static_cast<uint32_t>(g_variant_get_uint32(inner));
      ok = true;
    }
    g_variant_unref(inner);
  }
  g_variant_unref(reply);
  return ok;
}
#endif

struct OscQueryProbeResult {
  bool reachable = false;
  nlohmann::json host_info = nullptr;
};

int RemainingMs(std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return 0;
  }
  const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
  return static_cast<int>(std::clamp<int64_t>(rem, 1, 5000));
}

bool WaitSocketReady(int fd, short events, std::chrono::steady_clock::time_point deadline) {
  while (true) {
    const int rem = RemainingMs(deadline);
    if (rem <= 0) {
      return false;
    }
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int rc = ::poll(&pfd, 1, rem);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (rc == 0) {
      return false;
    }
    return (pfd.revents & (events | POLLHUP | POLLERR)) != 0;
  }
}

OscQueryProbeResult ProbeOscQueryHostInfo(std::string_view host, uint16_t port, int timeout_ms) {
  OscQueryProbeResult res{};
  if (host.empty() || port == 0U) {
    return res;
  }

  const std::string host_str(host);
  sockaddr_storage ss{};
  socklen_t ss_len = 0;
  int family = AF_INET;
  sockaddr_in addr4{};
  sockaddr_in6 addr6{};
  if (::inet_pton(AF_INET, host_str.c_str(), &addr4.sin_addr) == 1) {
    addr4.sin_family = AF_INET;
    addr4.sin_port = htons(port);
    std::memcpy(&ss, &addr4, sizeof(addr4));
    ss_len = sizeof(addr4);
    family = AF_INET;
  } else if (::inet_pton(AF_INET6, host_str.c_str(), &addr6.sin6_addr) == 1) {
    addr6.sin6_family = AF_INET6;
    addr6.sin6_port = htons(port);
    std::memcpy(&ss, &addr6, sizeof(addr6));
    ss_len = sizeof(addr6);
    family = AF_INET6;
  } else {
    return res;
  }

  base::UniqueFd fd(::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd.Valid()) {
    return res;
  }

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(timeout_ms, 50, 500));

  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&ss), ss_len) != 0) {
    if (errno != EINPROGRESS && errno != EAGAIN) {
      return res;
    }
    if (!WaitSocketReady(fd.Get(), POLLOUT, deadline)) {
      return res;
    }
    int sock_err = 0;
    socklen_t err_len = sizeof(sock_err);
    if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &sock_err, &err_len) != 0 || sock_err != 0) {
      return res;
    }
  }

  const std::string host_header =
      (host_str.find(':') != std::string::npos) ? ("[" + host_str + "]") : host_str;
  const std::string req = "GET /?HOST_INFO HTTP/1.1\r\nHost: " + host_header + ":" +
                          std::to_string(port) + "\r\nConnection: close\r\n\r\n";
  size_t sent = 0U;
  while (sent < req.size()) {
    const ssize_t n = ::send(fd.Get(), req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!WaitSocketReady(fd.Get(), POLLOUT, deadline)) {
        return res;
      }
      continue;
    }
    return res;
  }

  std::string raw_resp;
  std::array<char, 2048> chunk{};
  while (raw_resp.size() < kMaxHttpProbeBytes) {
    const ssize_t n = ::recv(fd.Get(), chunk.data(), chunk.size(), 0);
    if (n > 0) {
      const size_t take = std::min(static_cast<size_t>(n), kMaxHttpProbeBytes - raw_resp.size());
      raw_resp.append(chunk.data(), take);
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (!WaitSocketReady(fd.Get(), POLLIN, deadline)) {
        break;
      }
      continue;
    }
    break;
  }

  if (raw_resp.empty()) {
    return res;
  }
  const size_t hdr_end = raw_resp.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    return res;
  }
  const std::string_view status_line = std::string_view(raw_resp).substr(0U, raw_resp.find('\r'));
  if (!status_line.starts_with("HTTP/1.")) {
    return res;
  }
  const size_t sp = status_line.find(' ');
  if (sp == std::string_view::npos) {
    return res;
  }
  const std::string_view status_tail = status_line.substr(sp + 1U);
  if (!(status_tail == "200" || status_tail.starts_with("200 "))) {
    return res;
  }
  res.reachable = true;
  const std::string_view body = std::string_view(raw_resp).substr(hdr_end + 4U);
  const auto parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (!parsed.is_discarded() && parsed.is_object()) {
    res.host_info = parsed;
  }
  return res;
}

std::string FormatHexU16(uint16_t v) {
  char buf[16] = {};
  std::snprintf(buf, sizeof(buf), "0x%04X", static_cast<unsigned>(v));
  return std::string(buf);
}

nlohmann::json ConnectorToJson(const vr::DpVrConnectorInfo& c) {
  nlohmann::json edid_json = nullptr;
  if (c.edid.has_value()) {
    const auto& e = *c.edid;
    edid_json = {
        {"manufacturer_id", e.manufacturer_id},
        {"product_code", e.product_code},
        {"product_code_hex", FormatHexU16(e.product_code)},
        {"monitor_name", e.monitor_name},
        {"serial_string", e.serial_string},
        {"edid_version", e.edid_version},
        {"edid_revision", e.edid_revision},
        {"preferred_from_displayid", e.preferred_timing.from_displayid},
        {"timing_count", e.timings.size()},
    };
  }
  return {
      {"connector_name", c.connector_name},
      {"sysfs_name", c.sysfs_name},
      {"drm_card_path", c.drm_card_path},
      {"connected", c.connected},
      {"is_pico_hmd", c.is_pico_hmd},
      {"matched_override", c.matched_override},
      {"preferred_width", c.preferred_width},
      {"preferred_height", c.preferred_height},
      {"preferred_refresh_hz", c.preferred_refresh_hz},
      {"edid", std::move(edid_json)},
  };
}

}  // namespace

std::string_view SteamVrInstallKindToString(vr::SteamVrInstallKind kind) noexcept {
  switch (kind) {
    case vr::SteamVrInstallKind::kNone:
      return "none";
    case vr::SteamVrInstallKind::kCustom:
      return "custom";
    case vr::SteamVrInstallKind::kNativeSteam:
      return "native";
    case vr::SteamVrInstallKind::kFlatpakSteam:
      return "flatpak";
  }
  return "none";
}

bool IsValidSteamVrDriverBundleDir(const std::filesystem::path& dir) {
  if (dir.empty()) {
    return false;
  }
  std::error_code ec;
  const bool has_manifest = std::filesystem::is_regular_file(dir / "driver.vrdrivermanifest", ec);
  ec.clear();
  const bool has_so =
      std::filesystem::is_regular_file(dir / "bin" / "linux64" / "driver_openpico_linux.so", ec);
  return has_manifest && has_so;
}

std::filesystem::path LocateSteamVrDriverSourceDir(std::string_view explicit_driver_dir,
                                                   std::string_view argv0) {
  if (!explicit_driver_dir.empty()) {
    return std::filesystem::path(explicit_driver_dir);
  }

  std::vector<std::filesystem::path> candidates;
  const std::filesystem::path exe_path = ResolveCurrentExePath(argv0);
  if (!exe_path.empty() && exe_path.has_parent_path()) {
    const std::filesystem::path bin_dir = exe_path.parent_path();
    candidates.push_back(bin_dir.parent_path() / "share" / "openpicoconnect" / "steamvr" /
                         "driver_openpico_linux");
    candidates.push_back(bin_dir / "steamvr" / "driver_openpico_linux");
  }

  candidates.emplace_back("/usr/share/openpicoconnect/steamvr/driver_openpico_linux");
  candidates.emplace_back("/usr/local/share/openpicoconnect/steamvr/driver_openpico_linux");

  const std::string xdg_data = ReadEnvOrEmpty("XDG_DATA_HOME");
  if (!xdg_data.empty()) {
    candidates.push_back(std::filesystem::path(xdg_data) / "openpicoconnect" / "steamvr" /
                         "driver_openpico_linux");
  }
  const std::string home = ReadEnvOrEmpty("HOME");
  if (!home.empty()) {
    candidates.push_back(std::filesystem::path(home) / ".local" / "share" / "openpicoconnect" /
                         "steamvr" / "driver_openpico_linux");
  }

  for (const auto& cand : candidates) {
    if (IsValidSteamVrDriverBundleDir(cand)) {
      std::error_code ec;
      const auto canon = std::filesystem::weakly_canonical(cand, ec);
      return (!ec && !canon.empty()) ? canon : cand.lexically_normal();
    }
  }
  return {};
}

PortalCapabilitiesSnapshot ProbePortalCapabilities(bool skip_hw_probe,
                                                   const CliRuntimeConfig& runtime) {
  PortalCapabilitiesSnapshot snap{};
  if (runtime.portal_probe_override.has_value()) {
    const auto& ov = *runtime.portal_probe_override;
    snap.session_type = ov.session_type.empty() ? "headless" : ov.session_type;
    snap.desktop_env = ov.desktop_env;
    snap.has_wayland = (snap.session_type == "wayland");
    snap.has_x11 = (snap.session_type == "x11");
    snap.has_dbus_session = ov.has_dbus_session;
    snap.has_hyprland_sig = ov.has_hyprland_sig;
    snap.has_hyprctl = ov.has_hyprctl;
    snap.has_swaysock = ov.has_swaysock;
    snap.has_swaymsg = ov.has_swaymsg;
    snap.has_x11_support = ov.has_x11_support;
    snap.screencast_source_types = ov.screencast_source_types;
    snap.input_capture_compiled = ov.input_capture_compiled;
    snap.input_capture_portal_available = ov.input_capture_portal_available;
    snap.input_capture_portal_version = ov.input_capture_portal_version;
    snap.input_capture_supported_caps = ov.input_capture_supported_caps;
  } else {
    const BuildFeatures features = GetCompiledBuildFeatures();
    snap.desktop_env = ReadEnvOrEmpty("XDG_CURRENT_DESKTOP");
    snap.has_wayland = !ReadEnvOrEmpty("WAYLAND_DISPLAY").empty();
    snap.has_x11 = !ReadEnvOrEmpty("DISPLAY").empty();
    snap.session_type = ReadEnvOrEmpty("XDG_SESSION_TYPE");
    if (snap.session_type.empty()) {
      if (snap.has_wayland) {
        snap.session_type = "wayland";
      } else if (snap.has_x11) {
        snap.session_type = "x11";
      } else {
        snap.session_type = "headless";
      }
    }
    if (snap.session_type == "wayland") {
      snap.has_wayland = true;
    }

    const std::string dbus_addr = ReadEnvOrEmpty("DBUS_SESSION_BUS_ADDRESS");
    snap.has_dbus_session = !dbus_addr.empty();
    snap.has_hyprland_sig = !ReadEnvOrEmpty("HYPRLAND_INSTANCE_SIGNATURE").empty();
    snap.has_hyprctl = snap.has_hyprland_sig && !FindExecutableInPath("hyprctl").empty();
    snap.has_swaysock = !ReadEnvOrEmpty("SWAYSOCK").empty();
    snap.has_swaymsg = snap.has_swaysock && !FindExecutableInPath("swaymsg").empty();
    snap.has_x11_support = features.has_x11;
    snap.input_capture_compiled = capture::InputCapturePortalBackend::IsCompiledWithSupport();

#if defined(OPENPICO_CLI_HAS_GIO)
    if (!skip_hw_probe && snap.has_wayland && IsDbusAddressSocketReachable(dbus_addr)) {
      GError* err = nullptr;
      GDBusConnection* bus = g_dbus_connection_new_for_address_sync(
          dbus_addr.c_str(),
          static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
          nullptr, nullptr, &err);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (bus != nullptr) {
        uint32_t sc_types = 0U;
        if (QueryPortalUint32Property(bus, "org.freedesktop.portal.ScreenCast",
                                      "AvailableSourceTypes", &sc_types)) {
          snap.screencast_source_types = sc_types;
        }
        uint32_t ic_version = 0U;
        uint32_t ic_caps = 0U;
        const bool got_ver = QueryPortalUint32Property(bus, "org.freedesktop.portal.InputCapture",
                                                       "version", &ic_version);
        const bool got_caps = QueryPortalUint32Property(bus, "org.freedesktop.portal.InputCapture",
                                                        "SupportedCapabilities", &ic_caps);
        if (got_ver || got_caps) {
          snap.input_capture_portal_available = true;
          snap.input_capture_portal_version = ic_version;
          snap.input_capture_supported_caps = ic_caps;
        }
        (void)g_dbus_connection_close_sync(bus, nullptr, &err);
        if (err != nullptr) {
          g_error_free(err);
        }
        g_object_unref(bus);
      }
    }
#else
    (void)skip_hw_probe;
#endif
  }

  capture::VirtualDisplayEnvironment vd_env{};
  vd_env.has_wayland = snap.has_wayland;
  vd_env.has_x11 = snap.has_x11;
  vd_env.has_hyprland_sig = snap.has_hyprland_sig;
  vd_env.has_hyprctl = snap.has_hyprctl;
  vd_env.has_swaysock = snap.has_swaysock;
  vd_env.has_swaymsg = snap.has_swaymsg;
  vd_env.portal_available_source_types = snap.screencast_source_types;
  vd_env.has_x11_support = snap.has_x11_support;

  const capture::VirtualDisplayBackendKind kind = capture::SelectVirtualDisplayBackendKind(vd_env);
  snap.virtual_display_backend = std::string(capture::VirtualDisplayBackendName(kind));
  snap.virtual_display_supported = (kind != capture::VirtualDisplayBackendKind::kHeadless);
  return snap;
}

DpVrProbeSnapshot ProbeDpVrState(bool skip_hw_probe, const CliRuntimeConfig& runtime) {
  DpVrProbeSnapshot snap{};
  if (runtime.dpvr_probe_override.has_value()) {
    const auto& ov = *runtime.dpvr_probe_override;
    snap.connectors = ov.connectors;
    snap.drm_lease_compiled = ov.drm_lease_compiled;
    snap.drm_lease_available = ov.drm_lease_available;
    snap.leasable_connectors = ov.leasable_connectors;
    snap.drm_lease_diagnostic = ov.drm_lease_diagnostic;
    snap.vulkan_probe = ov.vulkan_probe;
  } else {
    snap.drm_lease_compiled = vr::WaylandDrmLeaseManager::IsCompiledWithWaylandDrmLease();
    const bool using_sysfs_override = !runtime.sysfs_drm_root_override.empty();

    if (!skip_hw_probe || using_sysfs_override) {
      vr::DpVrDiscoveryOptions disc_opts{};
      if (using_sysfs_override) {
        disc_opts.sysfs_drm_root = runtime.sysfs_drm_root_override;
        disc_opts.allow_env_override = false;
      }
      snap.connectors = vr::DiscoverDpVrDisplays(disc_opts);
    }

    if (skip_hw_probe) {
      snap.drm_lease_diagnostic = "Hardware probe skipped";
      snap.vulkan_probe.diagnostic_message = "Hardware probe skipped";
    } else if (using_sysfs_override) {
      snap.drm_lease_diagnostic = "Sysfs override active; Wayland lease probe skipped";
      snap.vulkan_probe.diagnostic_message = "Sysfs override active; Vulkan probe skipped";
    } else {
      if (!snap.drm_lease_compiled) {
        snap.drm_lease_diagnostic = "Built without Wayland wp_drm_lease_v1 protocol support";
      } else if (ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
        snap.drm_lease_diagnostic = "WAYLAND_DISPLAY unset (not running inside a Wayland session)";
      } else {
        auto leased = vr::WaylandDrmLeaseManager::EnumerateLeasableConnectors();
        if (leased.has_value()) {
          snap.drm_lease_available = true;
          snap.leasable_connectors = std::move(*leased);
          snap.drm_lease_diagnostic = "Wayland compositor advertises wp_drm_lease_v1";
        } else {
          snap.drm_lease_available = false;
          snap.drm_lease_diagnostic = std::string(leased.error().description());
        }
      }
      snap.vulkan_probe = vr::ProbeVulkanDirectDisplay();
    }
  }

  for (const auto& c : snap.connectors) {
    if (c.connected) {
      snap.connected_dp_count += 1U;
      if (c.is_pico_hmd) {
        snap.pico_hmd_count += 1U;
      }
    }
  }
  return snap;
}

SteamVrStatusSnapshot ProbeSteamVrStatus(std::string_view custom_steamvr_dir,
                                         std::string_view explicit_driver_dir,
                                         const CliRuntimeConfig& runtime, std::string* out_error) {
  SteamVrStatusSnapshot snap{};
  vr::SteamVrDiscoveryOptions disc_opts =
      runtime.steamvr_discovery_override.value_or(vr::SteamVrDiscoveryOptions{});
  if (!custom_steamvr_dir.empty()) {
    disc_opts.custom_steamvr_path = std::filesystem::path(custom_steamvr_dir);
  }

  snap.installation = vr::SteamVrManager::DiscoverInstallation(disc_opts);
  if (!custom_steamvr_dir.empty() &&
      (snap.installation.kind != vr::SteamVrInstallKind::kCustom ||
       snap.installation.steamvr_root != std::filesystem::path(custom_steamvr_dir))) {
    snap.installation.found = false;
    snap.installation.kind = vr::SteamVrInstallKind::kNone;
    snap.installation.steamvr_root.clear();
  }
  std::error_code ec;
  snap.openvrpaths_exists =
      !snap.installation.openvrpaths_file.empty() &&
      std::filesystem::is_regular_file(snap.installation.openvrpaths_file, ec);

  snap.driver_source_dir = LocateSteamVrDriverSourceDir(explicit_driver_dir, runtime.argv0);
  snap.driver_source_found = IsValidSteamVrDriverBundleDir(snap.driver_source_dir);

  const auto listed = vr::SteamVrManager::ListRegisteredDrivers(snap.installation.openvrpaths_file);
  if (!listed.has_value()) {
    if (out_error != nullptr) {
      *out_error = std::string(listed.error().description());
    }
    return snap;
  }

  snap.registered_drivers = *listed;
  const std::string src_norm =
      snap.driver_source_found ? NormalizePathString(snap.driver_source_dir) : std::string{};
  for (const auto& entry : snap.registered_drivers) {
    if (IsOpenPicoDriverEntry(entry, src_norm)) {
      snap.driver_registered = true;
      snap.registered_driver_dir = entry;
      snap.registered_driver_exists = IsValidSteamVrDriverBundleDir(entry);
      snap.registered_driver_version = vr::SteamVrManager::ReadDriverVersionStamp(entry);
      break;
    }
  }
  return snap;
}

CommandResult RunSteamVrCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const BuildFeatures features = GetCompiledBuildFeatures();
  vr::SteamVrDiscoveryOptions disc_opts =
      runtime.steamvr_discovery_override.value_or(vr::SteamVrDiscoveryOptions{});
  if (!opts.steamvr_dir.empty()) {
    disc_opts.custom_steamvr_path = std::filesystem::path(opts.steamvr_dir);
  }

  if (opts.steamvr_action == SteamVrAction::kStatus) {
    std::string probe_err;
    const SteamVrStatusSnapshot snap =
        ProbeSteamVrStatus(opts.steamvr_dir, opts.steamvr_driver_dir, runtime, &probe_err);

    CommandResult out{};
    if (!probe_err.empty()) {
      out.exit_code = kExitError;
      out.json_output = {
          {"ok", false},
          {"command", "steamvr"},
          {"action", "status"},
          {"openvrpaths_file", snap.installation.openvrpaths_file.string()},
          {"error", probe_err},
      };
      out.human_output = "Error: failed reading SteamVR configuration '" +
                         snap.installation.openvrpaths_file.string() + "': " + probe_err + "\n";
      return out;
    }

    const std::string kind_str(SteamVrInstallKindToString(snap.installation.kind));
    out.exit_code = kExitOk;
    out.json_output = {
        {"ok", true},
        {"command", "steamvr"},
        {"action", "status"},
        {"steamvr_found", snap.installation.found},
        {"steamvr_kind", kind_str},
        {"steamvr_root", snap.installation.steamvr_root.string()},
        {"openvrpaths_file", snap.installation.openvrpaths_file.string()},
        {"openvrpaths_exists", snap.openvrpaths_exists},
        {"driver_source_found", snap.driver_source_found},
        {"driver_source_dir", snap.driver_source_dir.string()},
        {"driver_registered", snap.driver_registered},
        {"registered_driver_dir", snap.registered_driver_dir},
        {"registered_driver_exists", snap.registered_driver_exists},
        {"registered_driver_version", snap.registered_driver_version.value_or("")},
        {"registered_drivers", snap.registered_drivers},
    };

    std::ostringstream oss;
    oss << "SteamVR Status : "
        << (snap.installation.found ? ("DETECTED (" + kind_str + ")") : "NOT FOUND") << "\n";
    if (snap.installation.found) {
      oss << "SteamVR Root   : " << snap.installation.steamvr_root.string() << "\n";
    }
    oss << "vrpaths File   : " << snap.installation.openvrpaths_file.string()
        << (snap.openvrpaths_exists ? "" : " (not yet created)") << "\n"
        << "Driver Bundle  : "
        << (snap.driver_source_found ? snap.driver_source_dir.string() : "not found") << "\n"
        << "Driver Status  : "
        << (snap.driver_registered
                ? ("REGISTERED (" + snap.registered_driver_dir +
                   (snap.registered_driver_version.has_value()
                        ? (", v" + *snap.registered_driver_version)
                        : "") +
                   ")")
                : "NOT REGISTERED")
        << "\n";
    if (snap.driver_registered && !snap.registered_driver_exists) {
      oss << "Warning        : Registered driver directory is missing manifest or .so binary.\n";
    }
    out.human_output = oss.str();
    return out;
  }

  if (opts.steamvr_action == SteamVrAction::kInstall) {
    vr::SteamVrInstallation install = vr::SteamVrManager::DiscoverInstallation(disc_opts);
    const bool explicit_steamvr_mismatch =
        !opts.steamvr_dir.empty() &&
        (!install.found || install.kind != vr::SteamVrInstallKind::kCustom ||
         install.steamvr_root != std::filesystem::path(opts.steamvr_dir));
    if (explicit_steamvr_mismatch) {
      CommandResult out{};
      out.exit_code = kExitError;
      out.json_output = {
          {"ok", false},
          {"command", "steamvr"},
          {"action", "install"},
          {"steamvr_found", false},
          {"steamvr_dir", opts.steamvr_dir},
          {"error", "SteamVR installation not found at specified --steamvr-dir"},
      };
      out.human_output =
          "Error: SteamVR installation not found at '" + opts.steamvr_dir +
          "' (expected bin/vrstartup.sh, bin/linux64/vrserver, drivers/, or resources/).\n";
      return out;
    }

    const std::filesystem::path source_dir =
        LocateSteamVrDriverSourceDir(opts.steamvr_driver_dir, runtime.argv0);
    if (!IsValidSteamVrDriverBundleDir(source_dir)) {
      CommandResult out{};
      out.exit_code = kExitError;
      const std::string detail =
          opts.steamvr_driver_dir.empty()
              ? "driver_openpico_linux bundle not found in standard paths; pass --driver-dir <path>"
              : ("Invalid --driver-dir '" + opts.steamvr_driver_dir +
                 "': missing driver.vrdrivermanifest or bin/linux64/driver_openpico_linux.so");
      out.json_output = {
          {"ok", false},
          {"command", "steamvr"},
          {"action", "install"},
          {"driver_source_dir", source_dir.string()},
          {"error", detail},
      };
      out.human_output = "Error: " + detail + "\n";
      return out;
    }

    const bool force_copy_dir = !runtime.steamvr_install_dir_override.empty();
    const bool source_writable = (::access(source_dir.c_str(), W_OK) == 0);
    const bool need_copy =
        force_copy_dir || !source_writable ||
        install.kind == vr::SteamVrInstallKind::kFlatpakSteam;

    std::filesystem::path registered_dir = source_dir;
    bool refreshed_files = false;
    std::filesystem::path vrpath_file = install.openvrpaths_file;

    if (need_copy) {
      const std::filesystem::path target_dir =
          force_copy_dir ? std::filesystem::path(runtime.steamvr_install_dir_override)
                         : ResolveUserSteamVrInstallDir(disc_opts, install.kind);
      if (NormalizePathString(source_dir) != NormalizePathString(target_dir)) {
        const auto res = vr::SteamVrManager::InstallOrRefreshDriver(source_dir, target_dir,
                                                                    features.version, disc_opts);
        if (!res.has_value()) {
          CommandResult out{};
          out.exit_code = kExitError;
          out.json_output = {
              {"ok", false},
              {"command", "steamvr"},
              {"action", "install"},
              {"driver_source_dir", source_dir.string()},
              {"target_driver_dir", target_dir.string()},
              {"error", std::string(res.error().description())},
          };
          out.human_output = "Error: failed to install SteamVR driver: " +
                             std::string(res.error().description()) + "\n";
          return out;
        }
        registered_dir = res->installed_driver_dir;
        refreshed_files = res->refreshed_files;
        vrpath_file = res->openvrpaths_file;
      } else {
        const common::Result reg =
            vr::SteamVrManager::RegisterDriver(source_dir, features.version, disc_opts);
        if (!reg.ok()) {
          CommandResult out{};
          out.exit_code = kExitError;
          out.json_output = {
              {"ok", false},
              {"command", "steamvr"},
              {"action", "install"},
              {"driver_source_dir", source_dir.string()},
              {"error", std::string(reg.description())},
          };
          out.human_output = "Error: failed to register SteamVR driver: " +
                             std::string(reg.description()) + "\n";
          return out;
        }
      }
    } else {
      const common::Result reg =
          vr::SteamVrManager::RegisterDriver(source_dir, features.version, disc_opts);
      if (!reg.ok()) {
        CommandResult out{};
        out.exit_code = kExitError;
        out.json_output = {
            {"ok", false},
            {"command", "steamvr"},
            {"action", "install"},
            {"driver_source_dir", source_dir.string()},
            {"error", std::string(reg.description())},
        };
        out.human_output = "Error: failed to register SteamVR driver: " +
                           std::string(reg.description()) + "\n";
        return out;
      }
    }

    const std::string kind_str(SteamVrInstallKindToString(install.kind));
    CommandResult out{};
    out.exit_code = kExitOk;
    out.json_output = {
        {"ok", true},
        {"command", "steamvr"},
        {"action", "install"},
        {"steamvr_found", install.found},
        {"steamvr_kind", kind_str},
        {"steamvr_root", install.steamvr_root.string()},
        {"driver_source_dir", source_dir.string()},
        {"registered_driver_dir", NormalizePathString(registered_dir)},
        {"driver_version", features.version},
        {"refreshed_files", refreshed_files},
        {"openvrpaths_file", vrpath_file.string()},
    };

    std::ostringstream oss;
    oss << "Registered OpenPICO SteamVR driver (v" << features.version << ")\n"
        << "Driver Path    : " << NormalizePathString(registered_dir) << "\n"
        << "vrpaths File   : " << vrpath_file.string() << "\n"
        << "SteamVR Install: "
        << (install.found ? (install.steamvr_root.string() + " (" + kind_str + ")")
                          : "not detected yet (registered for future launch)")
        << "\n";
    out.human_output = oss.str();
    return out;
  }

  // uninstall
  std::string probe_err;
  const SteamVrStatusSnapshot before =
      ProbeSteamVrStatus(opts.steamvr_dir, opts.steamvr_driver_dir, runtime, &probe_err);
  if (!probe_err.empty()) {
    CommandResult out{};
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "steamvr"},
        {"action", "uninstall"},
        {"openvrpaths_file", before.installation.openvrpaths_file.string()},
        {"error", probe_err},
    };
    out.human_output = "Error: failed reading openvrpaths.vrpath: " + probe_err + "\n";
    return out;
  }

  const common::Result unreg =
      vr::SteamVrManager::UnregisterDriver(opts.steamvr_driver_dir, disc_opts);
  if (!unreg.ok()) {
    CommandResult out{};
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "steamvr"},
        {"action", "uninstall"},
        {"openvrpaths_file", before.installation.openvrpaths_file.string()},
        {"error", std::string(unreg.description())},
    };
    out.human_output = "Error: failed to unregister SteamVR driver: " +
                       std::string(unreg.description()) + "\n";
    return out;
  }

  const auto remaining =
      vr::SteamVrManager::ListRegisteredDrivers(before.installation.openvrpaths_file);
  const std::vector<std::string> remaining_list =
      remaining.has_value() ? *remaining : std::vector<std::string>{};
  const std::string remaining_warn =
      remaining.has_value() ? "" : std::string(remaining.error().description());

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "steamvr"},
      {"action", "uninstall"},
      {"was_registered", before.driver_registered},
      {"openvrpaths_file", before.installation.openvrpaths_file.string()},
      {"remaining_drivers", remaining_list},
  };
  if (!remaining_warn.empty()) {
    out.json_output["warning"] = remaining_warn;
  }
  std::ostringstream oss;
  if (before.driver_registered) {
    oss << "Unregistered OpenPICO SteamVR driver from "
        << before.installation.openvrpaths_file.string() << "\n";
  } else {
    oss << "OpenPICO SteamVR driver was not registered in "
        << before.installation.openvrpaths_file.string() << "\n";
  }
  if (!remaining_warn.empty()) {
    oss << "Warning: failed to re-read remaining drivers: " << remaining_warn << "\n";
  }
  out.human_output = oss.str();
  return out;
}

CommandResult RunVrcftCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const std::string host_display = (opts.vrcft_host.find(':') != std::string::npos)
                                       ? ("[" + opts.vrcft_host + "]")
                                       : opts.vrcft_host;
  if (opts.vrcft_action == VrcftAction::kStatus) {
    const std::string shim_path = runtime.control_shim_override.empty()
                                      ? std::string(kDefaultControlShimPath)
                                      : runtime.control_shim_override;
    const auto shim =
        QueryControlShimStatus(shim_path, std::chrono::milliseconds{opts.timeout_ms});
    const bool daemon_online = shim.has_value() && shim->running;

    nlohmann::json daemon_vrcft = nullptr;
    if (daemon_online && shim->raw_json.is_object()) {
      if (const auto it = shim->raw_json.find("vrcft"); it != shim->raw_json.end()) {
        daemon_vrcft = *it;
      } else {
        nlohmann::json extracted = nlohmann::json::object();
        for (const auto& [k, v] : shim->raw_json.items()) {
          if (k.starts_with("vrcft_")) {
            extracted[k] = v;
          }
        }
        if (!extracted.empty()) {
          daemon_vrcft = std::move(extracted);
        }
      }
    }

    const int probe_timeout_ms =
        static_cast<int>(std::clamp<uint32_t>(opts.timeout_ms, 50U, 500U));
    const OscQueryProbeResult query_probe =
        ProbeOscQueryHostInfo(opts.vrcft_host, opts.vrcft_query_port,
                              std::min(probe_timeout_ms, kOscQueryProbeTimeoutMs));
    const size_t param_count = vr::VrcftParamCatalog().size();

    CommandResult out{};
    out.exit_code = kExitOk;
    out.json_output = {
        {"ok", true},
        {"command", "vrcft"},
        {"action", "status"},
        {"osc_supported", true},
        {"oscquery_supported", true},
        {"protocol", "OSC 1.0 + OSCQuery (Unified Expressions v2)"},
        {"parameter_count", param_count},
        {"host", opts.vrcft_host},
        {"port", opts.vrcft_port},
        {"query_port", opts.vrcft_query_port},
        {"oscquery_reachable", query_probe.reachable},
        {"oscquery_host_info", query_probe.host_info},
        {"daemon_online", daemon_online},
        {"daemon_service_id", daemon_online ? shim->service_id : ""},
        {"daemon_session_active", daemon_online && shim->session_active},
        {"daemon_connected_peers", daemon_online ? shim->connected_peers : 0U},
        {"daemon_vrcft", daemon_vrcft},
    };

    std::ostringstream oss;
    oss << "VRCFT OSC      : built-in OSC 1.0 + OSCQuery (" << param_count
        << " Unified Expressions v2 params)\n"
        << "OSC Target     : udp://" << host_display << ":" << opts.vrcft_port << "\n"
        << "OSCQuery HTTP  : http://" << host_display << ":" << opts.vrcft_query_port << " ("
        << (query_probe.reachable ? "ONLINE" : "not listening") << ")\n"
        << "Daemon Status  : "
        << (daemon_online ? ("ONLINE (service_id=" + shim->service_id + ", peers=" +
                             std::to_string(shim->connected_peers) + ")")
                          : "OFFLINE")
        << "\n";
    if (!daemon_vrcft.is_null()) {
      oss << "Daemon VRCFT   : " << daemon_vrcft.dump() << "\n";
    }
    out.human_output = oss.str();
    return out;
  }

  // vrcft test: encode, round-trip verify, and send a real UDP OSC 1.0 test packet.
  vr::OscMessage test_msg{};
  test_msg.address = "/avatar/parameters/FT/v2/EyeLidLeft";
  test_msg.arguments = {1.0F};

  const auto encoded = vr::EncodeOscMessage(test_msg);
  if (!encoded.has_value()) {
    CommandResult out{};
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "vrcft"},
        {"action", "test"},
        {"error", std::string(encoded.error().description())},
    };
    out.human_output = "Error: failed encoding OSC test message: " +
                       std::string(encoded.error().description()) + "\n";
    return out;
  }

  const auto decoded = vr::DecodeOscMessage(*encoded);
  const bool decode_verified = decoded.has_value() && (*decoded == test_msg);
  if (!decode_verified) {
    CommandResult out{};
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "vrcft"},
        {"action", "test"},
        {"decode_verified", false},
        {"error", "OSC round-trip decode verification failed"},
    };
    out.human_output = "Error: OSC round-trip decode verification failed.\n";
    return out;
  }

  vr::VrcftOscConfig cfg{};
  cfg.target_host = opts.vrcft_host;
  cfg.target_port = opts.vrcft_port;
  cfg.local_osc_port = opts.vrcft_query_port;
  cfg.enable_oscquery_http = false;

  vr::VrcftOscServer osc_server(cfg);
  const common::Result start_res = osc_server.Start();
  if (!start_res.ok()) {
    CommandResult out{};
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "vrcft"},
        {"action", "test"},
        {"host", opts.vrcft_host},
        {"port", opts.vrcft_port},
        {"query_port", opts.vrcft_query_port},
        {"error", std::string(start_res.description())},
    };
    out.human_output = "Error: failed starting VrcftOscServer: " +
                       std::string(start_res.description()) + "\n";
    return out;
  }

  const common::Result send_res = osc_server.SendRawMessage(test_msg);
  const vr::VrcftOscStats stats = osc_server.Stats();
  osc_server.Stop();

  CommandResult out{};
  if (!send_res.ok()) {
    out.exit_code = kExitError;
    out.json_output = {
        {"ok", false},
        {"command", "vrcft"},
        {"action", "test"},
        {"host", opts.vrcft_host},
        {"port", opts.vrcft_port},
        {"query_port", opts.vrcft_query_port},
        {"address", test_msg.address},
        {"encoded_bytes", encoded->size()},
        {"decode_verified", decode_verified},
        {"packets_sent", stats.packets_sent},
        {"send_errors", stats.send_errors},
        {"error", std::string(send_res.description())},
    };
    out.human_output = "Error: failed sending OSC test packet to " + opts.vrcft_host + ":" +
                       std::to_string(opts.vrcft_port) + ": " +
                       std::string(send_res.description()) + "\n";
    return out;
  }

  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "vrcft"},
      {"action", "test"},
      {"host", opts.vrcft_host},
      {"port", opts.vrcft_port},
      {"query_port", opts.vrcft_query_port},
      {"address", test_msg.address},
      {"test_value", 1.0},
      {"encoded_bytes", encoded->size()},
      {"decode_verified", decode_verified},
      {"packets_sent", stats.packets_sent},
      {"send_errors", stats.send_errors},
  };

  std::ostringstream oss;
  oss << "VRCFT OSC Test : PASS\n"
      << "Destination    : udp://" << opts.vrcft_host << ":" << opts.vrcft_port << "\n"
      << "OSC Address    : " << test_msg.address << " = 1.0 (float32)\n"
      << "Packet Size    : " << encoded->size() << " bytes (decode round-trip verified)\n"
      << "Packets Sent   : " << stats.packets_sent << "\n";
  out.human_output = oss.str();
  return out;
}

CommandResult RunDpVrCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const DpVrProbeSnapshot snap = ProbeDpVrState(/*skip_hw_probe=*/false, runtime);
  const bool is_probe = (opts.dpvr_action == DpVrAction::kProbe);

  bool daemon_online = false;
  nlohmann::json daemon_dpvr = nullptr;
  if (!is_probe) {
    const std::string shim_path = runtime.control_shim_override.empty()
                                      ? std::string(kDefaultControlShimPath)
                                      : runtime.control_shim_override;
    const auto shim =
        QueryControlShimStatus(shim_path, std::chrono::milliseconds{opts.timeout_ms});
    if (shim.has_value() && shim->running) {
      daemon_online = true;
      if (const auto it = shim->raw_json.find("dpvr"); it != shim->raw_json.end()) {
        daemon_dpvr = *it;
      }
    }
  }

  nlohmann::json connectors_json = nlohmann::json::array();
  for (const auto& c : snap.connectors) {
    connectors_json.push_back(ConnectorToJson(c));
  }

  nlohmann::json leasable_json = nlohmann::json::array();
  for (const auto& lc : snap.leasable_connectors) {
    leasable_json.push_back({
        {"name", lc.name},
        {"description", lc.description},
        {"drm_connector_id", lc.drm_connector_id},
    });
  }

  nlohmann::json vk_displays = nlohmann::json::array();
  for (const auto& d : snap.vulkan_probe.direct_displays) {
    vk_displays.push_back({
        {"display_name", d.display_name},
        {"resolution_width", d.resolution_width},
        {"resolution_height", d.resolution_height},
        {"physical_width_mm", d.physical_width_mm},
        {"physical_height_mm", d.physical_height_mm},
    });
  }

  const bool direct_mode_ready =
      snap.drm_lease_available || snap.vulkan_probe.has_ext_acquire_drm_display;

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "dpvr"},
      {"action", is_probe ? "probe" : "status"},
      {"pico_hmd_detected", snap.pico_hmd_count > 0U},
      {"pico_hmd_count", snap.pico_hmd_count},
      {"connected_dp_count", snap.connected_dp_count},
      {"total_dp_connectors", snap.connectors.size()},
      {"direct_mode_ready", direct_mode_ready},
      {"drm_lease",
       {
           {"compiled", snap.drm_lease_compiled},
           {"available", snap.drm_lease_available},
           {"leasable_connectors", std::move(leasable_json)},
           {"diagnostic", snap.drm_lease_diagnostic},
       }},
      {"vulkan_direct_display",
       {
           {"loader_available", snap.vulkan_probe.vulkan_loader_available},
           {"has_khr_display", snap.vulkan_probe.has_khr_display},
           {"has_ext_direct_mode_display", snap.vulkan_probe.has_ext_direct_mode_display},
           {"has_ext_acquire_drm_display", snap.vulkan_probe.has_ext_acquire_drm_display},
           {"physical_devices", snap.vulkan_probe.physical_device_names},
           {"direct_displays", std::move(vk_displays)},
           {"diagnostic", snap.vulkan_probe.diagnostic_message},
       }},
      {"connectors", std::move(connectors_json)},
  };
  if (!is_probe) {
    out.json_output["daemon_online"] = daemon_online;
    out.json_output["daemon_dpvr"] = daemon_dpvr;
  }

  std::ostringstream oss;
  oss << "DP-VR Direct Mode (" << (is_probe ? "probe" : "status") << ")\n"
      << "PICO HMD Found : "
      << (snap.pico_hmd_count > 0U ? ("YES (" + std::to_string(snap.pico_hmd_count) + ")") : "no")
      << "\n"
      << "DP Connectors  : " << snap.connected_dp_count << " connected / " << snap.connectors.size()
      << " total\n"
      << "DRM Lease v1   : "
      << (snap.drm_lease_available
              ? ("available (" + std::to_string(snap.leasable_connectors.size()) + " leasable)")
              : (snap.drm_lease_compiled ? "unavailable" : "not compiled"))
      << (snap.drm_lease_diagnostic.empty() ? "" : (" — " + snap.drm_lease_diagnostic)) << "\n"
      << "Vulkan Direct  : VK_KHR_display=" << (snap.vulkan_probe.has_khr_display ? "yes" : "no")
      << ", VK_EXT_acquire_drm_display="
      << (snap.vulkan_probe.has_ext_acquire_drm_display ? "yes" : "no") << "\n";
  if (!is_probe) {
    oss << "Daemon Status  : " << (daemon_online ? "ONLINE" : "OFFLINE") << "\n";
  }

  if (!snap.connectors.empty()) {
    oss << "\nDisplayPort Connectors:\n";
    for (const auto& c : snap.connectors) {
      oss << "  - " << c.sysfs_name << " (" << c.drm_card_path << ") "
          << (c.connected ? "connected" : "disconnected");
      if (c.is_pico_hmd) {
        oss << " [PICO DP-VR HMD]";
      }
      if (c.preferred_width > 0U && c.preferred_height > 0U) {
        oss << " " << c.preferred_width << "x" << c.preferred_height;
        if (c.preferred_refresh_hz > 0.0F) {
          oss << "@" << std::fixed << std::setprecision(1) << c.preferred_refresh_hz << "Hz";
        }
      }
      if (c.edid.has_value()) {
        oss << " EDID[" << c.edid->manufacturer_id << ":" << FormatHexU16(c.edid->product_code);
        if (!c.edid->monitor_name.empty()) {
          oss << " \"" << c.edid->monitor_name << "\"";
        }
        oss << "]";
      }
      oss << "\n";
    }
  }

  out.human_output = oss.str();
  return out;
}

CommandResult RunPchCommand(const CliOptions& /*opts*/, const CliRuntimeConfig& runtime) {
  const BuildFeatures features = GetCompiledBuildFeatures();
  const PortalCapabilitiesSnapshot snap = ProbePortalCapabilities(/*skip_hw_probe=*/false, runtime);

  const bool supports_keyboard =
      (snap.input_capture_supported_caps & capture::kInputCaptureCapKeyboard) != 0U;
  const bool supports_pointer =
      (snap.input_capture_supported_caps & capture::kInputCaptureCapPointer) != 0U;
  const bool supports_touchscreen =
      (snap.input_capture_supported_caps & capture::kInputCaptureCapTouchscreen) != 0U;

  bool pch_ready = false;
  std::string backend = "unavailable";
  std::string summary;
  if (snap.has_wayland) {
    if (snap.input_capture_compiled && snap.input_capture_portal_available &&
        (supports_keyboard || supports_pointer)) {
      pch_ready = true;
      backend = "wayland-input-capture-libei";
      summary = "Wayland PCH ready (org.freedesktop.portal.InputCapture v" +
                std::to_string(snap.input_capture_portal_version) + " + libei-1.0)";
    } else if (!snap.input_capture_compiled) {
      summary = "Wayland PCH unavailable: built without GIO or libei-1.0";
    } else if (!snap.has_dbus_session) {
      summary = "Wayland PCH unavailable: DBUS_SESSION_BUS_ADDRESS is unset";
    } else {
      summary = "Wayland PCH unavailable: compositor does not advertise "
                "org.freedesktop.portal.InputCapture";
    }
  } else if (snap.has_x11) {
    pch_ready = true;
    backend = "x11";
    summary = "X11 session active (Wayland InputCapture portal not required)";
  } else {
    summary = "Headless session: no Wayland or X11 display available for PCH";
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "pch"},
      {"action", "status"},
      {"session_type", snap.session_type},
      {"desktop_env", snap.desktop_env},
      {"wayland_session", snap.has_wayland},
      {"dbus_session_available", snap.has_dbus_session},
      {"compiled_with_support", snap.input_capture_compiled},
      {"portal_gio_compiled", features.has_portal_gio},
      {"libei_compiled", features.has_libei},
      {"portal_available", snap.input_capture_portal_available},
      {"portal_version", snap.input_capture_portal_version},
      {"supported_capabilities", snap.input_capture_supported_caps},
      {"supports_keyboard", supports_keyboard},
      {"supports_pointer", supports_pointer},
      {"supports_touchscreen", supports_touchscreen},
      {"pch_ready", pch_ready},
      {"backend", backend},
      {"emergency_escape_key", "Ctrl+Alt+Esc"},
      {"toggle_shortcut", "Ctrl+Super+K"},
      {"default_edge", "right"},
      {"summary", summary},
  };

  std::ostringstream oss;
  oss << "PCH Status     : " << (pch_ready ? "READY" : "UNAVAILABLE") << " (" << backend << ")\n"
      << "Session Type   : " << snap.session_type
      << (snap.desktop_env.empty() ? "" : (" (" + snap.desktop_env + ")")) << "\n"
      << "Compiled Stack : GIO=" << (features.has_portal_gio ? "yes" : "no")
      << ", libei-1.0=" << (features.has_libei ? "yes" : "no")
      << ", InputCapture=" << (snap.input_capture_compiled ? "yes" : "no") << "\n"
      << "Portal Status  : "
      << (snap.input_capture_portal_available
              ? ("org.freedesktop.portal.InputCapture v" +
                 std::to_string(snap.input_capture_portal_version) + " (keyboard=" +
                 (supports_keyboard ? "yes" : "no") + ", pointer=" +
                 (supports_pointer ? "yes" : "no") + ")")
              : "not advertised")
      << "\n"
      << "Escape Key     : Ctrl+Alt+Esc (immediately releases cursor/keyboard back to PC)\n"
      << "Toggle Shortcut: Ctrl+Super+K (default trigger edge: right)\n"
      << "Detail         : " << summary << "\n";
  out.human_output = oss.str();
  return out;
}

}  // namespace openpico::cli
