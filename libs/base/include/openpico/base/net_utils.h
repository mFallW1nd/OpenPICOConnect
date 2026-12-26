#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <boost/system/error_code.hpp>

namespace openpico::base {

// Synthetic non-transient watchdog error code used by TCP3 (3.5s) and LocalStream (2.0s)
// receive watchdogs (WP-2 §2.5 / PIT-WIRE-04).
inline constexpr int kWatchdogNoDataErrorCode = 123;

struct NetworkEndpoint {
  std::string host;  // IPv4/IPv6 string, "broadcast", or Unix socket name/path
  uint16_t port = 0;

  [[nodiscard]] bool IsValid() const noexcept { return !host.empty() && port != 0; }
  bool operator==(const NetworkEndpoint&) const = default;
};

using NetworkAddress = NetworkEndpoint;

struct LocalInterfaceInfo {
  std::string name;
  std::string ipv4;
  std::string broadcast_address;
  bool is_wireless = false;
  bool is_default_route = false;
};

using NetworkInterfaceInfo = LocalInterfaceInfo;

// Linux symbolic errno classifier replacing macOS raw numeric table (WP-2 §2.5, PIT-WIRE-04).
// Always returns false for synthetic watchdog error_code(123, generic_category()).
[[nodiscard]] bool IsTransientNetworkError(const std::error_code& ec,
                                           bool is_client = false) noexcept;
[[nodiscard]] bool IsTransientNetworkError(const boost::system::error_code& ec,
                                           bool is_client = false) noexcept;

// Builds the synthetic non-transient watchdog error_code(123, generic_category()).
[[nodiscard]] std::error_code MakeWatchdogNoDataError() noexcept;

// Enumerates active IPv4 local network interfaces via getifaddrs() + freeifaddrs() (no leak).
// When include_virtual == false, filters loopback, TUN/point-to-point, and container bridges.
[[nodiscard]] std::vector<LocalInterfaceInfo> GetLocalInterfaces(bool include_virtual = false);

// Convenience wrapper returning just IPv4 address strings (replaces broken macOS stub).
[[nodiscard]] std::vector<std::string> GetLocalIps(bool include_virtual = false);

// Returns unique directed IPv4 broadcast addresses across active non-loopback,
// non-POINTOPOINT, non-TUN/bridge interfaces (for VPN-safe LAN discovery broadcasts).
[[nodiscard]] std::vector<std::string> GetLocalBroadcastAddresses(bool include_virtual = false);

// Returns the Linux IPv4 default-route interface name from /proc/net/route (or empty).
[[nodiscard]] std::string GetDefaultRouteInterface();

// Classifies whether a Linux sysfs interface directory (/sys/class/net/<iface>) represents a
// wireless (IEEE 802.11) device, supporting both WEXT and modern WEXT-less kernels
// (wireless/, phy80211/, or DEVTYPE=wlan inside uevent).
[[nodiscard]] bool IsWirelessSysfsDir(const std::filesystem::path& iface_sysfs_dir);

// Case-insensitive virtual/VPN/proxy/VM/container interface name classifier (lo, tun*, wg*,
// docker*, br-*, FlClash, clash*, mihomo*, tailscale*, nordlynx*, mullvad*, proton*, singbox*,
// warp*, vboxnet*, vmnet*, incusbr*, waydroid*, cilium*, dummy*, sit*, gre*, etc.).
[[nodiscard]] bool IsVirtualInterfaceName(std::string_view name);

}  // namespace openpico::base
