#include "openpico/base/net_utils.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>

#include <boost/asio/error.hpp>

namespace openpico::base {
namespace {

bool IsTransientPosixErrno(int err) noexcept {
  switch (err) {
    case EPIPE:
    case ENETDOWN:
    case ENETUNREACH:
    case ECONNABORTED:
    case ECONNRESET:
    case ENOTCONN:
    case ETIMEDOUT:
    case EHOSTDOWN:
    case EHOSTUNREACH:
    case ECANCELED:
      return true;
    default:
      return false;
  }
}

bool IsWirelessInterface(std::string_view name) {
  if (name.empty() || name == "." || name == ".." ||
      name.find('/') != std::string_view::npos) {
    return false;
  }
  return IsWirelessSysfsDir(std::filesystem::path("/sys/class/net") / name);
}

}  // namespace

bool IsWirelessSysfsDir(const std::filesystem::path& iface_sysfs_dir) {
  if (iface_sysfs_dir.empty()) {
    return false;
  }
  std::error_code ec;
  if (std::filesystem::exists(iface_sysfs_dir / "wireless", ec)) {
    return true;
  }
  ec.clear();
  if (std::filesystem::exists(iface_sysfs_dir / "phy80211", ec)) {
    return true;
  }
  std::ifstream uevent(iface_sysfs_dir / "uevent");
  if (!uevent.is_open()) {
    return false;
  }
  std::string line;
  while (std::getline(uevent, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line == "DEVTYPE=wlan") {
      return true;
    }
  }
  return false;
}

bool IsVirtualInterfaceName(std::string_view name) {
  std::string lower;
  lower.reserve(name.size());
  for (char ch : name) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  static constexpr std::array<std::string_view, 45> kVirtualPrefixes = {
      "lo",        "tun",        "tap",      "wg",      "utun",      "docker",   "br-",
      "virbr",     "lxc",        "lxd",      "podman",  "veth",      "cni",      "flannel",
      "kube",      "flclash",    "clash",    "mihomo",  "tailscale", "zt",       "nordlynx",
      "mullvad",   "proton",     "singbox",  "sing-box", "xray",     "v2ray",    "nekoray",
      "meta",      "warp",       "cloudflare", "cscotun", "ppp",     "vboxnet",  "vmnet",
      "incusbr",   "waydroid",   "anbox",    "cilium",  "cali",      "weave",    "dummy",
      "sit",       "ip6tnl",     "gre",
  };
  for (std::string_view prefix : kVirtualPrefixes) {
    if (lower.starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

std::string GetDefaultRouteInterface() {
  std::ifstream route_file("/proc/net/route");
  if (!route_file.is_open()) {
    return {};
  }
  std::string line;
  // Skip header row.
  if (!std::getline(route_file, line)) {
    return {};
  }
  while (std::getline(route_file, line)) {
    std::istringstream iss(line);
    std::string iface;
    std::string destination;
    if ((iss >> iface >> destination) && destination == "00000000") {
      return iface;
    }
  }
  return {};
}

std::error_code MakeWatchdogNoDataError() noexcept {
  return std::error_code(kWatchdogNoDataErrorCode, std::generic_category());
}

bool IsTransientNetworkError(const std::error_code& ec, bool is_client) noexcept {
  if (!ec) {
    return false;
  }
  // Synthetic watchdog error_code(123, generic_category()) is ALWAYS non-transient.
  if (ec.value() == kWatchdogNoDataErrorCode && ec.category() == std::generic_category()) {
    return false;
  }
  const std::error_code asio_eof = boost::system::error_code(boost::asio::error::eof);
  if (ec == asio_eof || (ec.value() == static_cast<int>(boost::asio::error::eof) &&
                         std::string_view(ec.category().name()) == "asio.misc")) {
    return true;
  }
  if (ec.category() == std::system_category() || ec.category() == std::generic_category()) {
    if (IsTransientPosixErrno(ec.value())) {
      return true;
    }
  }
  // Preserve client-side Windows/Boost cancellation compatibility if mapped numerically.
  if (is_client && ec.value() == ECANCELED) {
    return true;
  }
  return false;
}

bool IsTransientNetworkError(const boost::system::error_code& ec, bool is_client) noexcept {
  if (!ec) {
    return false;
  }
  if (ec.value() == kWatchdogNoDataErrorCode &&
      ec.category() == boost::system::generic_category()) {
    return false;
  }
  if (ec == boost::asio::error::eof) {
    return true;
  }
  if (ec.category() == boost::system::system_category() ||
      ec.category() == boost::system::generic_category()) {
    if (IsTransientPosixErrno(ec.value())) {
      return true;
    }
  }
  if (is_client && ec == boost::asio::error::operation_aborted) {
    return true;
  }
  return false;
}

std::vector<LocalInterfaceInfo> GetLocalInterfaces(bool include_virtual) {
  std::vector<LocalInterfaceInfo> result;

  ifaddrs* raw_list = nullptr;
  if (::getifaddrs(&raw_list) != 0 || raw_list == nullptr) {
    return result;
  }
  const std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> guard(raw_list, &::freeifaddrs);
  const std::string default_iface = GetDefaultRouteInterface();

  for (const ifaddrs* ifa = raw_list; ifa != nullptr; ifa = ifa->ifa_next) {
    if (ifa->ifa_name == nullptr || ifa->ifa_addr == nullptr) {
      continue;
    }
    if (ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }
    if ((ifa->ifa_flags & IFF_UP) == 0) {
      continue;
    }

    const std::string_view name(ifa->ifa_name);
    if (!include_virtual) {
      if ((ifa->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0) {
        continue;
      }
      if (IsVirtualInterfaceName(name)) {
        continue;
      }
    }

    char ip_buf[INET_ADDRSTRLEN] = {};
    const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
    if (::inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
      continue;
    }

    std::string broadcast_ip;
    if ((ifa->ifa_flags & IFF_BROADCAST) != 0 && (ifa->ifa_flags & IFF_POINTOPOINT) == 0 &&
        ifa->ifa_broadaddr != nullptr && ifa->ifa_broadaddr->sa_family == AF_INET) {
      char bcast_buf[INET_ADDRSTRLEN] = {};
      const auto* bsin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_broadaddr);
      if (::inet_ntop(AF_INET, &bsin->sin_addr, bcast_buf, sizeof(bcast_buf)) != nullptr) {
        const std::string_view candidate(bcast_buf);
        if (!candidate.empty() && candidate != "0.0.0.0") {
          broadcast_ip = std::string(candidate);
        }
      }
    }

    result.push_back(LocalInterfaceInfo{
        .name = std::string(name),
        .ipv4 = std::string(ip_buf),
        .broadcast_address = std::move(broadcast_ip),
        .is_wireless = IsWirelessInterface(name),
        .is_default_route = (!default_iface.empty() && name == default_iface),
    });
  }

  return result;
}

std::vector<std::string> GetLocalIps(bool include_virtual) {
  const auto interfaces = GetLocalInterfaces(include_virtual);
  std::vector<std::string> ips;
  ips.reserve(interfaces.size());
  for (const auto& info : interfaces) {
    ips.push_back(info.ipv4);
  }
  return ips;
}

std::vector<std::string> GetLocalBroadcastAddresses(bool include_virtual) {
  const auto interfaces = GetLocalInterfaces(include_virtual);
  std::vector<std::string> addresses;
  std::unordered_set<std::string> seen;
  addresses.reserve(interfaces.size());
  for (const auto& info : interfaces) {
    if (info.broadcast_address.empty() || info.broadcast_address == "0.0.0.0") {
      continue;
    }
    if (seen.insert(info.broadcast_address).second) {
      addresses.push_back(info.broadcast_address);
    }
  }
  return addresses;
}

}  // namespace openpico::base
