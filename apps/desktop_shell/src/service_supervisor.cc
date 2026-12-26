#include "openpico/shell/service_supervisor.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef OPENPICO_HAS_ZLIB
#include <zlib.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#include "openpico/capture/system_info.h"
#include "openpico/shell/ipc_channels.h"

namespace openpico::shell {

namespace {

int RunCommandNoShell(const std::vector<std::string>& argv) {
  if (argv.empty()) return -1;
  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1);
  for (const auto& arg : argv) {
    c_argv.push_back(const_cast<char*>(arg.c_str()));
  }
  c_argv.push_back(nullptr);

  pid_t pid = ::fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::execvp(c_argv[0], c_argv.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return -1;
  }
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  return -1;
}

bool SpawnDetachedNoShell(const std::filesystem::path& exe_path,
                          const std::string& pipe_path) {
  if (exe_path.empty()) return false;
  std::string exe_str = exe_path.string();
  std::string pipe_flag = "--pipe-path";
  std::string pipe_val = pipe_path;
  std::vector<char*> argv;
  argv.push_back(exe_str.data());
  if (!pipe_val.empty()) {
    argv.push_back(pipe_flag.data());
    argv.push_back(pipe_val.data());
  }
  argv.push_back(nullptr);

  pid_t first = ::fork();
  if (first < 0) return false;
  if (first == 0) {
    ::setsid();
    pid_t second = ::fork();
    if (second < 0) ::_exit(127);
    if (second > 0) ::_exit(0);

    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::execv(exe_str.c_str(), argv.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(first, &status, 0) < 0) {
    if (errno != EINTR) break;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string FindFirstRenderNode() {
  std::error_code ec;
  const std::filesystem::path drm_dir("/dev/dri");
  std::vector<std::string> nodes;
  if (std::filesystem::is_directory(drm_dir, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(drm_dir, ec)) {
      const std::string name = entry.path().filename().string();
      if (name.starts_with("renderD")) {
        nodes.push_back(entry.path().string());
      }
    }
  }
  std::sort(nodes.begin(), nodes.end());
  return nodes.empty() ? std::string("/dev/dri/renderD128") : nodes.front();
}

std::string DetectSessionType() {
  if (const char* s = std::getenv("XDG_SESSION_TYPE"); s != nullptr && *s) {
    std::string v(s);
    std::transform(v.begin(), v.end(), v.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (v == "wayland" || v == "x11") return v;
  }
  if (const char* wd = std::getenv("WAYLAND_DISPLAY"); wd != nullptr && *wd) {
    return "wayland";
  }
  return "x11";
}

std::string DetectCompositor() {
  if (const char* d = std::getenv("XDG_CURRENT_DESKTOP"); d != nullptr && *d) {
    return std::string(d);
  }
  if (const char* s = std::getenv("DESKTOP_SESSION"); s != nullptr && *s) {
    return std::string(s);
  }
  return "Linux Desktop";
}

bool PipeWireSocketPresent() {
  std::error_code ec;
  if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt != nullptr && *rt) {
    return std::filesystem::exists(std::filesystem::path(rt) / "pipewire-0", ec);
  }
  const auto fallback =
      std::filesystem::path("/run/user") / std::to_string(::geteuid()) / "pipewire-0";
  return std::filesystem::exists(fallback, ec);
}

bool UdevRulesPresent() {
  std::error_code ec;
  const std::array<std::string_view, 3> paths = {
      "/etc/udev/rules.d/99-pico-vr.rules",
      "/usr/lib/udev/rules.d/99-pico-vr.rules",
      "/lib/udev/rules.d/99-pico-vr.rules",
  };
  for (auto p : paths) {
    if (std::filesystem::exists(p, ec)) return true;
  }
  return false;
}

void WriteOctalField(char* dst, size_t width, uint64_t value) {
  std::memset(dst, '0', width);
  if (width >= 2) {
    dst[width - 1] = '\0';
    size_t idx = width - 2;
    uint64_t v = value;
    while (v > 0) {
      dst[idx] = static_cast<char>('0' + (v & 7ULL));
      v >>= 3U;
      if (idx == 0) break;
      --idx;
    }
  }
}

void BuildTarBytes(const std::vector<std::pair<std::string, std::string>>& entries,
                   std::string* out_tar) {
  out_tar->clear();
  const auto now_tp = std::chrono::system_clock::now().time_since_epoch();
  const auto now_sec = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(now_tp).count());

  for (const auto& [raw_name, content] : entries) {
    std::string name = raw_name;
    if (name.size() > 99) {
      name = name.substr(name.size() - 99);
    }

    std::array<char, 512> hdr{};
    std::memcpy(hdr.data(), name.data(), name.size());
    WriteOctalField(hdr.data() + 100, 8, 0644);
    WriteOctalField(hdr.data() + 108, 8, 0);
    WriteOctalField(hdr.data() + 116, 8, 0);
    WriteOctalField(hdr.data() + 124, 12, static_cast<uint64_t>(content.size()));
    WriteOctalField(hdr.data() + 136, 12, now_sec);
    std::memset(hdr.data() + 148, ' ', 8);
    hdr[156] = '0';  // Regular file
    std::memcpy(hdr.data() + 257, "ustar", 6);
    std::memcpy(hdr.data() + 263, "00", 2);

    uint64_t chksum = 0;
    for (char c : hdr) {
      chksum += static_cast<unsigned char>(c);
    }
    WriteOctalField(hdr.data() + 148, 7, chksum);
    hdr[155] = ' ';

    out_tar->append(hdr.data(), hdr.size());
    out_tar->append(content);
    const size_t rem = content.size() % 512U;
    if (rem != 0) {
      out_tar->append(512U - rem, '\0');
    }
  }
  // Two 512-byte NUL blocks mark EOF in USTAR.
  out_tar->append(1024, '\0');
}

void CollectDirectoryFiles(const std::filesystem::path& root,
                           const std::string& archive_prefix,
                           std::vector<std::pair<std::string, std::string>>* out_entries,
                           size_t* copied,
                           size_t* failed) {
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec)) {
    return;
  }
  constexpr size_t kMaxSingleFileBytes = 8U * 1024U * 1024U;
  auto opts = std::filesystem::directory_options::skip_permission_denied;
  std::filesystem::recursive_directory_iterator it(root, opts, ec);
  std::filesystem::recursive_directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    const auto& entry = *it;
    std::error_code entry_ec;
    if (entry.is_symlink(entry_ec) || entry_ec) continue;
    if (!entry.is_regular_file(entry_ec) || entry_ec) continue;
    std::ifstream ifs(entry.path(), std::ios::binary);
    if (!ifs.is_open()) {
      ++(*failed);
      continue;
    }
    const auto sz = entry.file_size(entry_ec);
    if (entry_ec) {
      ++(*failed);
      continue;
    }
    std::string content;
    content.resize(std::min<size_t>(static_cast<size_t>(sz), kMaxSingleFileBytes));
    if (!content.empty()) {
      ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
      content.resize(static_cast<size_t>(ifs.gcount()));
    }
    auto rel = std::filesystem::relative(entry.path(), root, entry_ec);
    const std::string arc_name =
        archive_prefix + "/" +
        (entry_ec ? entry.path().filename().string() : rel.generic_string());
    out_entries->emplace_back(arc_name, std::move(content));
    ++(*copied);
  }
}

}  // namespace

LinuxServiceSupervisor::LinuxServiceSupervisor(std::string pipe_path, std::string daemon_unit)
    : pipe_path_(std::move(pipe_path)), daemon_unit_(std::move(daemon_unit)) {}

bool LinuxServiceSupervisor::IsPipeConnectable() const {
  if (pipe_path_.empty() || pipe_path_.size() >= sizeof(sockaddr_un::sun_path)) {
    return false;
  }
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, pipe_path_.data(), pipe_path_.size());

  const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  const int err = errno;
  ::close(fd);
  return rc == 0 || err == EINPROGRESS;
}

bool LinuxServiceSupervisor::IsSystemdUnitActive() const {
  if (daemon_unit_.empty()) return false;
  return RunCommandNoShell({"systemctl", "--user", "is-active", "--quiet", daemon_unit_}) == 0;
}

std::filesystem::path LinuxServiceSupervisor::FindDaemonBinary() const {
  std::error_code ec;
  if (const char* env_bin = std::getenv("OPENPICO_SERVER_BIN"); env_bin != nullptr && *env_bin) {
    if (std::filesystem::is_regular_file(env_bin, ec)) {
      return env_bin;
    }
  }
  // Check sibling directory of current executable (build tree or /usr/bin).
  auto self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !self_exe.empty()) {
    auto dir = self_exe.parent_path();
    const std::array<std::filesystem::path, 3> candidates = {
        dir / "openpico-server",
        dir.parent_path() / "daemons" / "server" / "openpico-server",
        dir.parent_path().parent_path() / "daemons" / "server" / "openpico-server",
    };
    for (const auto& c : candidates) {
      if (std::filesystem::is_regular_file(c, ec)) return c;
    }
  }
  const std::array<std::filesystem::path, 2> sys_paths = {
      "/usr/bin/openpico-server",
      "/usr/local/bin/openpico-server",
  };
  for (const auto& p : sys_paths) {
    if (std::filesystem::is_regular_file(p, ec)) return p;
  }
  return {};
}

ServiceStatusSnapshot LinuxServiceSupervisor::ProbeServiceStatus() {
  ServiceStatusSnapshot snap;
  snap.daemon_unit = daemon_unit_;
  snap.pipe_path = pipe_path_;
  snap.pipe_reachable = IsPipeConnectable();
  snap.systemd_unit_active = snap.pipe_reachable || IsSystemdUnitActive();

  if (snap.pipe_reachable || snap.systemd_unit_active) {
    snap.service_status = 0;
  } else if (!FindDaemonBinary().empty()) {
    snap.service_status = 3;  // Installed, not running
  } else {
    snap.service_status = 1;  // Not installed
  }
  snap.service_update_required = false;
  return snap;
}

ServiceStatusSnapshot LinuxServiceSupervisor::RestartOrStartDaemon() {
  bool started = false;
  if (!daemon_unit_.empty()) {
    if (RunCommandNoShell({"systemctl", "--user", "restart", daemon_unit_}) == 0) {
      started = true;
    }
  }
  if (!started) {
    auto bin = FindDaemonBinary();
    if (!bin.empty()) {
      started = SpawnDetachedNoShell(bin, pipe_path_);
    }
  }
  if (started) {
    for (int i = 0; i < 10; ++i) {
      if (IsPipeConnectable()) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }
  return ProbeServiceStatus();
}

std::string LinuxServiceSupervisor::GetCpuModel() {
  std::ifstream ifs("/proc/cpuinfo");
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.starts_with("model name")) {
      const size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string val = line.substr(colon + 1);
        size_t pos = val.find_first_not_of(" \t");
        if (pos != std::string::npos) return val.substr(pos);
      }
    }
  }
  return "Linux CPU";
}

int32_t LinuxServiceSupervisor::GetTotalMemoryGb() {
  std::ifstream ifs("/proc/meminfo");
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.starts_with("MemTotal:")) {
      std::istringstream iss(line.substr(9));
      uint64_t kb = 0;
      if (iss >> kb) {
        return std::max<int32_t>(1, static_cast<int32_t>((kb + 524288ULL) / 1048576ULL));
      }
    }
  }
  return 16;
}

std::string LinuxServiceSupervisor::GetHostname() {
  std::array<char, 256> buf{};
  if (::gethostname(buf.data(), buf.size() - 1) == 0 && buf[0] != '\0') {
    return std::string(buf.data());
  }
  return "openpico-linux";
}

nlohmann::json LinuxServiceSupervisor::ProbeHardwareDetect() {
  const auto gpus = capture::SystemInfo::GetGpus();
  const std::string gpu_desc = gpus.empty() ? "Unknown Linux GPU" : gpus.front();
  const std::string driver = capture::SystemInfo::GetGpuDriverVersion();
  const std::string cpu = GetCpuModel();
  const int32_t mem_gb = GetTotalMemoryGb();
  const std::string os_desc =
      capture::SystemInfo::GetOsName() + " " + capture::SystemInfo::GetOsVersion();
  const auto codecs = capture::SystemInfo::ProbeHardwareCodecs();

  const std::string gpu_res =
      (codecs.hevc || codecs.av1) ? "ultra-qualified" : (codecs.avc ? "qualified" : "unknown");
  const std::string mem_res = mem_gb >= 16 ? "ultra-qualified"
                                           : (mem_gb >= 8 ? "qualified" : "unqualified");

  return nlohmann::json{
      {"detectStatus", mem_gb >= 8 ? "passed" : "warning"},
      {"detectItems",
       nlohmann::json::array({
           {{"key", "gpu"}, {"id", "gpu"}, {"desc", gpu_desc}, {"result", gpu_res}},
           {{"key", "gpu_driver"},
            {"id", "gpu_driver"},
            {"desc", driver.empty() ? "Linux DRM / Mesa / NVIDIA" : driver},
            {"result", "qualified"}},
           {{"key", "cpu"}, {"id", "cpu"}, {"desc", cpu}, {"result", "qualified"}},
           {{"key", "memory"},
            {"id", "memory"},
            {"desc", std::to_string(mem_gb) + " GB"},
            {"result", mem_res}},
           {{"key", "os"}, {"id", "os"}, {"desc", os_desc}, {"result", "qualified"}},
       })},
  };
}

nlohmann::json LinuxServiceSupervisor::ProbeSteamVrDetect() {
  std::error_code ec;
  std::string found_path;
  if (const char* home = std::getenv("HOME"); home != nullptr && *home) {
    const std::array<std::filesystem::path, 2> candidates = {
        std::filesystem::path(home) / ".local" / "share" / "Steam" / "steamapps" / "common" /
            "SteamVR",
        std::filesystem::path(home) / ".steam" / "steam" / "steamapps" / "common" / "SteamVR",
    };
    for (const auto& c : candidates) {
      if (std::filesystem::is_directory(c, ec)) {
        found_path = c.string();
        break;
      }
    }
  }
  return nlohmann::json{
      {"installed", !found_path.empty()},
      {"path", found_path},
  };
}

nlohmann::json LinuxServiceSupervisor::ProbeLinuxPermissions() {
  const bool pipewire_ok = PipeWireSocketPresent();
  const bool uinput_ok = (::access("/dev/uinput", R_OK | W_OK) == 0);
  const bool wayland = (DetectSessionType() == "wayland");
  return nlohmann::json{
      {"screenCapture", pipewire_ok || !wayland},
      {"accessibility", uinput_ok || wayland},
      {"serviceMicrophone", pipewire_ok},
  };
}

nlohmann::json LinuxServiceSupervisor::ProbeLinuxDiagnostics() {
  const auto gpus = capture::SystemInfo::GetGpus();
  const std::string gpu_name = gpus.empty() ? "Linux GPU" : gpus.front();
  const auto codecs = capture::SystemInfo::ProbeHardwareCodecs();
  const std::string render_node = FindFirstRenderNode();
  const std::string session_type = DetectSessionType();
  const std::string compositor = DetectCompositor();
  const bool pipewire_ok = PipeWireSocketPresent();
  const bool uinput_ok = (::access("/dev/uinput", R_OK | W_OK) == 0);
  const bool udev_ok = UdevRulesPresent();

  std::string upper_gpu = gpu_name;
  std::transform(upper_gpu.begin(), upper_gpu.end(), upper_gpu.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  const bool has_nvidia = upper_gpu.find("NVIDIA") != std::string::npos;
  const bool has_vaapi = std::filesystem::exists(render_node);

  nlohmann::json caps = nlohmann::json::array({
      {{"id", "hw-encoder"},
       {"label", "Hardware Video Encoder"},
       {"detail", codecs.summary.empty() ? "Probed local GPU encoders" : codecs.summary},
       {"status", (codecs.avc || codecs.hevc || codecs.av1) ? "ok" : "warn"},
       {"category", "encoder"}},
      {{"id", "display-capture"},
       {"label", session_type == "wayland" ? "Wayland ScreenCast Portal" : "X11 MIT-SHM Capture"},
       {"detail", compositor + " (" + render_node + ")"},
       {"status", (pipewire_ok || session_type == "x11") ? "ok" : "warn"},
       {"category", "display"}},
      {{"id", "audio-pipewire"},
       {"label", "PipeWire Virtual Audio"},
       {"detail", pipewire_ok ? "PipeWire socket active (48 kHz)" : "PipeWire socket not found"},
       {"status", pipewire_ok ? "ok" : "warn"},
       {"category", "audio"}},
      {{"id", "usb-udev"},
       {"label", "USB / Input Permissions"},
       {"detail", std::string(udev_ok ? "99-pico-vr.rules installed" : "udev rules optional") +
                      (uinput_ok ? " | /dev/uinput rw" : " | libei/portal input")},
       {"status", (udev_ok || uinput_ok) ? "ok" : "warn"},
       {"category", "usb"}},
  });

  return nlohmann::json{
      {"sessionType", session_type},
      {"compositor", compositor},
      {"gpuName", gpu_name},
      {"renderNode", render_node},
      {"encoders",
       {
           {"nvenc", has_nvidia && (codecs.avc || codecs.hevc)},
           {"vaapi", has_vaapi && (codecs.avc || codecs.hevc)},
           {"vulkanVideo", false},
           {"software", true},
           {"av1", codecs.av1},
           {"hevc10", codecs.hevc},
       }},
      {"capabilities", std::move(caps)},
      {"daemonUnit", daemon_unit_},
      {"pipePath", pipe_path_},
  };
}

LocalNetworkSnapshot LinuxServiceSupervisor::ProbeLocalNetwork() {
  LocalNetworkSnapshot snap;
  ifaddrs* ifaddr = nullptr;
  if (::getifaddrs(&ifaddr) != 0 || ifaddr == nullptr) {
    snap.interface_or_ssid = "Local Network";
    return snap;
  }

  for (ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }
    if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
      continue;
    }
    std::array<char, INET_ADDRSTRLEN> ip_buf{};
    const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
    if (::inet_ntop(AF_INET, &sin->sin_addr, ip_buf.data(), ip_buf.size()) == nullptr) {
      continue;
    }
    const std::string ip(ip_buf.data());
    if (ip.starts_with("127.")) continue;

    snap.ipv4_addresses.push_back(ip);
    if (snap.interface_or_ssid.empty() && ifa->ifa_name != nullptr) {
      snap.interface_or_ssid = ifa->ifa_name;
    }
    if (!snap.wired &&
        capture::SystemInfo::GetSystemNetType(ip) == capture::kNetTypeEthernet) {
      snap.wired = true;
    }
  }
  ::freeifaddrs(ifaddr);

  if (snap.interface_or_ssid.empty()) {
    snap.interface_or_ssid = "Local Network";
  }
  return snap;
}

bool LinuxServiceSupervisor::CheckSteamVrRunning() {
  std::error_code ec;
  const std::filesystem::path proc_dir("/proc");
  for (const auto& entry : std::filesystem::directory_iterator(proc_dir, ec)) {
    if (ec) break;
    const std::string pid_name = entry.path().filename().string();
    if (pid_name.empty() || !std::all_of(pid_name.begin(), pid_name.end(), [](unsigned char c) {
          return std::isdigit(c) != 0;
        })) {
      continue;
    }
    std::ifstream comm(entry.path() / "comm");
    std::string proc_name;
    if (std::getline(comm, proc_name) &&
        (proc_name == "vrserver" || proc_name == "vrcompositor")) {
      return true;
    }
  }
  return false;
}

bool LinuxServiceSupervisor::WriteTarGzArchive(
    const std::filesystem::path& destination_path,
    const std::vector<std::pair<std::string, std::string>>& entries) {
  std::error_code ec;
  if (destination_path.has_parent_path()) {
    std::filesystem::create_directories(destination_path.parent_path(), ec);
    if (ec) return false;
  }

  std::string tar_data;
  BuildTarBytes(entries, &tar_data);

#ifdef OPENPICO_HAS_ZLIB
  gzFile gz = ::gzopen(destination_path.c_str(), "wb6");
  if (gz == nullptr) {
    return false;
  }
  size_t offset = 0;
  while (offset < tar_data.size()) {
    const unsigned int chunk =
        static_cast<unsigned int>(std::min<size_t>(tar_data.size() - offset, 65536U));
    const int n = ::gzwrite(gz, tar_data.data() + offset, chunk);
    if (n <= 0) {
      ::gzclose(gz);
      return false;
    }
    offset += static_cast<size_t>(n);
  }
  return ::gzclose(gz) == Z_OK;
#else
  std::ofstream ofs(destination_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return false;
  ofs.write(tar_data.data(), static_cast<std::streamsize>(tar_data.size()));
  return ofs.good();
#endif
}

LogExportResult LinuxServiceSupervisor::ExportLogsArchive(
    const std::filesystem::path& destination_path,
    const std::filesystem::path& config_dir,
    const std::filesystem::path& log_dir) {
  LogExportResult res;
  res.path = destination_path.string();
  if (destination_path.empty()) {
    res.status = "cancelled";
    return res;
  }

  std::vector<std::pair<std::string, std::string>> entries;
  size_t copied = 0;
  size_t failed = 0;

  CollectDirectoryFiles(log_dir, "PICO_Connect_logs/logs", &entries, &copied, &failed);
  CollectDirectoryFiles(config_dir, "PICO_Connect_logs/config", &entries, &copied, &failed);

  nlohmann::json file_list = nlohmann::json::array();
  for (const auto& [name, _] : entries) {
    file_list.push_back(name);
  }

  nlohmann::json diagnostics = ProbeLinuxDiagnostics();
  const std::string sysinfo_entry = "PICO_Connect_logs/diagnostics/system_info.json";
  entries.emplace_back(sysinfo_entry, diagnostics.dump(2) + "\n");
  file_list.push_back(sysinfo_entry);
  ++copied;

  utsname uts{};
  std::string arch = (::uname(&uts) == 0) ? std::string(uts.machine) : "x86_64";
  nlohmann::json manifest{
      {"app_version", std::string(kAppVersion)},
      {"project_version", std::string(kProjectVersion)},
      {"platform", "linux"},
      {"arch", arch},
      {"files", file_list},
      {"issues", nlohmann::json::array()},
  };
  entries.emplace_back("PICO_Connect_logs/manifest.json", manifest.dump(2) + "\n");
  ++copied;

  if (!WriteTarGzArchive(destination_path, entries)) {
    res.status = "error";
    res.message = "Failed to write diagnostic log archive";
    res.copied_files = copied;
    res.failed_files = failed + 1;
    return res;
  }

  res.status = "success";
  res.copied_files = copied;
  res.failed_files = failed;
  return res;
}

}  // namespace openpico::shell
