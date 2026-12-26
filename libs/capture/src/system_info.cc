#include "openpico/capture/system_info.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/wayland_display_probe.h"

#if defined(OPENPICO_HAS_LIBVA) && defined(OPENPICO_HAS_LIBVA_DRM)
#include <va/va.h>
#include <va/va_drm.h>
#endif

namespace openpico::capture {
namespace {

std::string ReadFirstLine(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) return {};
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) {
    line.pop_back();
  }
  return line;
}

std::string ParseOsReleaseKey(std::string_view key) {
  std::ifstream in("/etc/os-release");
  if (!in.is_open()) return {};
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return detail::ParseOsReleaseValueFromText(content, key);
}

bool UeventHasWlanDevtype(const std::filesystem::path& uevent_path) {
  std::ifstream in(uevent_path);
  if (!in.is_open()) return false;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "DEVTYPE=wlan") return true;
  }
  return false;
}

// Runtime NVML architecture probe for accurate NVENC codec capability reporting (ADR-0003 §4.1).
// NVML_DEVICE_ARCH_TURING=6, AMPERE=7, HOPPER=8, ADA=9, BLACKWELL=10.
bool ProbeNvencCodecs(bool* avc, bool* hevc, bool* av1) {
  void* nvenc_lib = dlopen("libnvidia-encode.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (nvenc_lib == nullptr) return false;
  dlclose(nvenc_lib);

  void* nvml = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (nvml == nullptr) return false;

  using FnInit = int (*)();
  using FnShut = int (*)();
  using FnCount = int (*)(unsigned int*);
  using FnHandle = int (*)(unsigned int, void**);
  using FnArch = int (*)(void*, unsigned int*);

  const auto init_fn = reinterpret_cast<FnInit>(dlsym(nvml, "nvmlInit_v2"));
  const auto shut_fn = reinterpret_cast<FnShut>(dlsym(nvml, "nvmlShutdown"));
  const auto count_fn = reinterpret_cast<FnCount>(dlsym(nvml, "nvmlDeviceGetCount_v2"));
  const auto handle_fn = reinterpret_cast<FnHandle>(dlsym(nvml, "nvmlDeviceGetHandleByIndex_v2"));
  const auto arch_fn = reinterpret_cast<FnArch>(dlsym(nvml, "nvmlDeviceGetArchitecture"));

  bool found = false;
  if (init_fn != nullptr && shut_fn != nullptr && count_fn != nullptr && handle_fn != nullptr &&
      init_fn() == 0) {
    unsigned int count = 0;
    if (count_fn(&count) == 0 && count > 0) {
      for (unsigned int i = 0; i < count; ++i) {
        void* dev = nullptr;
        if (handle_fn(i, &dev) != 0 || dev == nullptr) continue;
        found = true;
        *avc = true;
        *hevc = true;
        if (arch_fn != nullptr) {
          unsigned int arch = 0;
          if (arch_fn(dev, &arch) == 0 && arch >= 9u) {
            // Ada Lovelace (9) / Blackwell (10+) support hardware AV1 NVENC.
            *av1 = true;
          }
        }
      }
    }
    (void)shut_fn();
  }
  dlclose(nvml);
  return found;
}

#if defined(OPENPICO_HAS_LIBVA) && defined(OPENPICO_HAS_LIBVA_DRM)
bool ProbeVaapiCodecs(bool* avc, bool* hevc, bool* av1) {
  bool any = false;
  const std::filesystem::path dri_dir("/dev/dri");
  std::error_code ec;
  if (!std::filesystem::exists(dri_dir, ec)) return false;

  for (const auto& entry : std::filesystem::directory_iterator(dri_dir, ec)) {
    const std::string fname = entry.path().filename().string();
    if (!fname.starts_with("renderD")) continue;

    const int fd = ::open(entry.path().c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) continue;

    VADisplay va_dpy = vaGetDisplayDRM(fd);
    if (va_dpy == nullptr) {
      ::close(fd);
      continue;
    }

    // Silence libva stderr chatter on NVIDIA render nodes that lack a VA-API driver.
    vaSetInfoCallback(
        va_dpy, [](void*, const char*) {}, nullptr);
    vaSetErrorCallback(
        va_dpy, [](void*, const char*) {}, nullptr);

    int major = 0;
    int minor = 0;
    if (vaInitialize(va_dpy, &major, &minor) == VA_STATUS_SUCCESS) {
      const int max_profiles = vaMaxNumProfiles(va_dpy);
      const int max_eps = vaMaxNumEntrypoints(va_dpy);
      if (max_profiles > 0 && max_eps > 0) {
        std::vector<VAProfile> profiles(static_cast<size_t>(max_profiles));
        int num_profiles = 0;
        if (vaQueryConfigProfiles(va_dpy, profiles.data(), &num_profiles) == VA_STATUS_SUCCESS) {
          std::vector<VAEntrypoint> eps(static_cast<size_t>(max_eps));
          for (int p = 0; p < num_profiles; ++p) {
            int num_eps = 0;
            if (vaQueryConfigEntrypoints(va_dpy, profiles[static_cast<size_t>(p)], eps.data(),
                                         &num_eps) != VA_STATUS_SUCCESS) {
              continue;
            }
            bool has_enc = false;
            for (int e = 0; e < num_eps; ++e) {
              const auto ep = eps[static_cast<size_t>(e)];
              if (ep == VAEntrypointEncSlice || ep == VAEntrypointEncSliceLP) {
                has_enc = true;
                break;
              }
            }
            if (!has_enc) continue;
            any = true;
            (void)av1;
            switch (profiles[static_cast<size_t>(p)]) {
              case VAProfileH264Main:
              case VAProfileH264High:
              case VAProfileH264ConstrainedBaseline:
                *avc = true;
                break;
              case VAProfileHEVCMain:
              case VAProfileHEVCMain10:
                *hevc = true;
                break;
#if VA_CHECK_VERSION(1, 8, 0)
              case VAProfileAV1Profile0:
              case VAProfileAV1Profile1:
                *av1 = true;
                break;
#endif
              default:
                break;
            }
          }
        }
      }
    }
    vaTerminate(va_dpy);
    ::close(fd);
  }
  return any;
}
#endif

}  // namespace

std::string SystemInfo::GetOsName() {
  if (auto pretty = ParseOsReleaseKey("PRETTY_NAME"); !pretty.empty()) return pretty;
  if (auto name = ParseOsReleaseKey("NAME"); !name.empty()) return name;
  utsname u{};
  if (uname(&u) == 0) return std::string(u.sysname);
  return "Linux";
}

std::string SystemInfo::GetOsVersion() {
  if (auto ver = ParseOsReleaseKey("VERSION_ID"); !ver.empty()) return ver;
  utsname u{};
  if (uname(&u) == 0) return std::string(u.release);
  return {};
}

std::vector<std::string> SystemInfo::GetGpus() {
  std::vector<std::string> gpus;

  // 1. Query NVML first for exact NVIDIA product names (e.g. "NVIDIA GeForce RTX 3060").
  if (auto nvml = CreateNvmlGpuMonitorBackend(); nvml != nullptr && nvml->Initialize()) {
    const auto sample = nvml->QueryMetrics();
    if (sample.valid && !sample.gpu_name.empty()) {
      gpus.push_back(sample.gpu_name);
    }
    nvml->Shutdown();
  }

  // 2. Scan /sys/class/drm/card* for non-NVIDIA (AMD/Intel) GPUs or fallback if NVML absent.
  const std::filesystem::path drm_root("/sys/class/drm");
  std::error_code ec;
  if (std::filesystem::exists(drm_root, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(drm_root, ec)) {
      const std::string fname = entry.path().filename().string();
      if (!fname.starts_with("card") || fname.find('-') != std::string::npos) continue;
      const auto dev_dir = entry.path() / "device";
      const std::string vendor = ReadFirstLine(dev_dir / "vendor");
      const std::string device = ReadFirstLine(dev_dir / "device");
      if (vendor.empty()) continue;
      if (vendor == "0x10de" && !gpus.empty()) continue;  // Already reported via NVML
      std::string vlabel = vendor;
      if (vendor == "0x10de") {
        vlabel = "NVIDIA";
      } else if (vendor == "0x1002") {
        vlabel = "AMD Radeon";
      } else if (vendor == "0x8086") {
        vlabel = "Intel";
      }
      gpus.push_back(vlabel + " (" + vendor + ":" + device + ")");
    }
  }
  return gpus;
}

std::string SystemInfo::GetGpuDriverVersion() {
  if (auto nvml = CreateNvmlGpuMonitorBackend(); nvml != nullptr && nvml->Initialize()) {
    const auto sample = nvml->QueryMetrics();
    nvml->Shutdown();
    if (!sample.driver_version.empty()) return sample.driver_version;
  }
  if (auto amd = ReadFirstLine("/sys/module/amdgpu/version"); !amd.empty()) return amd;
  utsname u{};
  if (uname(&u) == 0) return std::string(u.release);
  return {};
}

int32_t SystemInfo::GetSystemPowerType() {
  const std::filesystem::path ps_root("/sys/class/power_supply");
  std::error_code ec;
  if (!std::filesystem::exists(ps_root, ec)) {
    return static_cast<int32_t>(SystemPowerType::kAc);
  }

  bool saw_any_supply = false;
  bool saw_battery = false;
  bool ac_online = false;
  bool battery_discharging = false;

  for (const auto& entry : std::filesystem::directory_iterator(ps_root, ec)) {
    saw_any_supply = true;
    const std::string type = ReadFirstLine(entry.path() / "type");
    if (type == "Mains" || type == "USB" || type == "USB_PD") {
      if (ReadFirstLine(entry.path() / "online") == "1") {
        ac_online = true;
      }
    } else if (type == "Battery") {
      saw_battery = true;
      if (ReadFirstLine(entry.path() / "status") == "Discharging") {
        battery_discharging = true;
      }
    }
  }

  // Desktop PCs with empty /sys/class/power_supply are mains-powered (AC = 1).
  if (!saw_any_supply || ac_online || !saw_battery) {
    return static_cast<int32_t>(SystemPowerType::kAc);
  }
  return battery_discharging ? static_cast<int32_t>(SystemPowerType::kBattery)
                             : static_cast<int32_t>(SystemPowerType::kAc);
}

int32_t SystemInfo::GetSystemNetType(std::string_view ip) {
  ifaddrs* ifa_list = nullptr;
  if (getifaddrs(&ifa_list) != 0) {
    // WP-7 §8.1 row 36 (verified #47/#49): returns -1 ONLY when getifaddrs() fails.
    return kNetTypeError;
  }

  std::string matched_ifname;
  for (ifaddrs* it = ifa_list; it != nullptr; it = it->ifa_next) {
    if (it->ifa_addr == nullptr || it->ifa_name == nullptr) continue;
    const int family = it->ifa_addr->sa_family;
    if (family != AF_INET && family != AF_INET6) continue;

    char addr_buf[INET6_ADDRSTRLEN] = {};
    const void* src =
        (family == AF_INET)
            ? static_cast<const void*>(
                  &reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr)
            : static_cast<const void*>(
                  &reinterpret_cast<const sockaddr_in6*>(it->ifa_addr)->sin6_addr);
    if (inet_ntop(family, src, addr_buf, sizeof(addr_buf)) != nullptr) {
      if (ip == addr_buf) {
        matched_ifname = it->ifa_name;
        break;
      }
    }
  }
  freeifaddrs(ifa_list);

  // WP-7 §8.1 row 36: IP not found returns 1 (does not return -1 / throw).
  if (matched_ifname.empty()) {
    return kNetTypeOtherOrWifi;
  }

  const std::filesystem::path net_dir = std::filesystem::path("/sys/class/net") / matched_ifname;
  std::error_code ec;
  if (std::filesystem::exists(net_dir / "wireless", ec) ||
      std::filesystem::exists(net_dir / "phy80211", ec) ||
      UeventHasWlanDevtype(net_dir / "uevent")) {
    return kNetTypeOtherOrWifi;
  }

  // ARPHRD_ETHER == 1, excluding loopback (772), TUN/point-to-point (65534), and virtual bridges.
  const std::string arptype = ReadFirstLine(net_dir / "type");
  const bool is_virtual = matched_ifname.starts_with("docker") ||
                          matched_ifname.starts_with("br-") || matched_ifname.starts_with("veth") ||
                          matched_ifname.starts_with("lxc") || matched_ifname == "lo";
  if (arptype == "1" && !is_virtual) {
    return kNetTypeEthernet;
  }
  return kNetTypeOtherOrWifi;
}

CodecSupportReport SystemInfo::ProbeHardwareCodecs() {
  CodecSupportReport report{};
  const bool nv_ok = ProbeNvencCodecs(&report.avc, &report.hevc, &report.av1);
  bool va_ok = false;
#if defined(OPENPICO_HAS_LIBVA) && defined(OPENPICO_HAS_LIBVA_DRM)
  va_ok = ProbeVaapiCodecs(&report.avc, &report.hevc, &report.av1);
#endif
  report.summary = std::string("nvenc=") + (nv_ok ? "yes" : "no") +
                   " vaapi=" + (va_ok ? "yes" : "no") + " avc=" + (report.avc ? "1" : "0") +
                   " hevc=" + (report.hevc ? "1" : "0") + " av1=" + (report.av1 ? "1" : "0");
  return report;
}

bool SystemInfo::CheckCodecSupport(CodecType codec) {
  const auto report = ProbeHardwareCodecs();
  switch (codec) {
    case CodecType::kAvc:
      return report.avc;
    case CodecType::kHevc:
      return report.hevc;
    case CodecType::kAv1:
      return report.av1;
    default:
      return false;
  }
}

}  // namespace openpico::capture
