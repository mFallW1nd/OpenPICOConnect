#include "openpico/shell/service_supervisor.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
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

#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/system_info.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/capture/wayland_display_probe.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/platform_env.h"
#include "openpico/shell/webkit_ipc_codec.h"
#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/steamvr_manager.h"

namespace openpico::shell {

namespace {

bool ReapChildWithDeadline(pid_t pid,
                           std::chrono::steady_clock::time_point deadline,
                           int* out_status) {
  int status = 0;
  for (;;) {
    const pid_t rc = ::waitpid(pid, &status, WNOHANG);
    if (rc == pid) {
      if (out_status != nullptr) {
        *out_status = status;
      }
      return true;
    }
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      break;
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const auto sleep_ms = std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 10);
    std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
  }

  (void)::kill(pid, SIGTERM);
  const auto grace_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
  for (;;) {
    const pid_t rc = ::waitpid(pid, &status, WNOHANG);
    if (rc == pid) {
      if (out_status != nullptr) {
        *out_status = status;
      }
      return false;
    }
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (std::chrono::steady_clock::now() >= grace_deadline) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  (void)::kill(pid, SIGKILL);
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      break;
    }
  }
  if (out_status != nullptr) {
    *out_status = status;
  }
  return false;
}

int RunCommandNoShell(const std::vector<std::string>& argv, int timeout_ms = 2000) {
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
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
  int status = 0;
  if (!ReapChildWithDeadline(pid, deadline, &status)) {
    return -1;
  }
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  return -1;
}

struct CommandCaptureResult {
  bool ok = false;
  std::string output;
};

CommandCaptureResult CaptureCommandStdoutNoShell(const std::vector<std::string>& argv,
                                                 size_t max_bytes,
                                                 int timeout_ms) {
  CommandCaptureResult res;
  if (argv.empty()) {
    return res;
  }
  int pipefd[2] = {-1, -1};
  if (::pipe2(pipefd, O_CLOEXEC) != 0) {
    return res;
  }
  const int flags = ::fcntl(pipefd[0], F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
  }

  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1);
  for (const auto& arg : argv) {
    c_argv.push_back(const_cast<char*>(arg.c_str()));
  }
  c_argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return res;
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    ::dup2(pipefd[1], STDOUT_FILENO);
    if (pipefd[1] > STDERR_FILENO) {
      ::close(pipefd[1]);
    }
    ::execvp(c_argv[0], c_argv.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
  bool eof = false;
  bool capped = false;
  std::array<char, 8192> buf{};

  while (!eof && !capped) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      break;
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    pollfd pfd{};
    pfd.fd = pipefd[0];
    pfd.events = POLLIN;
    const int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem_ms, 500)));
    if (prc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (prc == 0) {
      continue;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      for (;;) {
        const ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
        if (n > 0) {
          const size_t avail =
              (res.output.size() < max_bytes) ? (max_bytes - res.output.size()) : 0;
          const size_t take = std::min<size_t>(static_cast<size_t>(n), avail);
          if (take > 0) {
            res.output.append(buf.data(), take);
          }
          if (res.output.size() >= max_bytes) {
            capped = true;
            break;
          }
        } else if (n == 0) {
          eof = true;
          break;
        } else {
          if (errno == EINTR) {
            continue;
          }
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          eof = true;
          break;
        }
      }
    }
  }
  ::close(pipefd[0]);

  int status = 0;
  if (!eof) {
    (void)ReapChildWithDeadline(pid, std::chrono::steady_clock::now(), &status);
    res.ok = capped && !res.output.empty();
    return res;
  }

  const bool completed = ReapChildWithDeadline(pid, deadline, &status);
  res.ok = completed && WIFEXITED(status) && (WEXITSTATUS(status) == 0);
  return res;
}

std::string LowerAsciiCopy(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool IsSensitiveKeyName(std::string_view key) {
  const std::string lower = LowerAsciiCopy(key);
  static constexpr std::array<std::string_view, 14> kSensitiveNeedles = {
      "token",        "secret",       "password",   "passwd",
      "verify_code",  "verifycode",   "authorization", "cookie",
      "access_token", "refresh_token", "api_key",   "apikey",
      "private_key",  "credential",
  };
  for (std::string_view needle : kSensitiveNeedles) {
    if (lower.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

void RedactJsonRecursive(nlohmann::json& node) {
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      if (IsSensitiveKeyName(it.key())) {
        it.value() = "[REDACTED]";
      } else {
        RedactJsonRecursive(it.value());
      }
    }
  } else if (node.is_array()) {
    for (auto& elem : node) {
      RedactJsonRecursive(elem);
    }
  }
}

std::string RedactKeyValueLines(std::string_view content) {
  std::string out;
  out.reserve(content.size());
  size_t pos = 0;
  while (pos < content.size()) {
    const size_t nl = content.find('\n', pos);
    const size_t line_end = (nl == std::string_view::npos) ? content.size() : nl;
    std::string_view line = content.substr(pos, line_end - pos);
    const bool has_cr = !line.empty() && line.back() == '\r';
    if (has_cr) {
      line.remove_suffix(1);
    }

    size_t lead = 0;
    while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) {
      ++lead;
    }
    bool redacted_line = false;
    if (lead < line.size() && line[lead] != '#' && line[lead] != ';' && line[lead] != '[') {
      const size_t eq = line.find('=', lead);
      const size_t colon = line.find(':', lead);
      const size_t sep = std::min(eq, colon);
      if (sep != std::string_view::npos && sep > lead) {
        size_t key_end = sep;
        while (key_end > lead && (line[key_end - 1] == ' ' || line[key_end - 1] == '\t')) {
          --key_end;
        }
        const std::string_view key = line.substr(lead, key_end - lead);
        if (IsSensitiveKeyName(key)) {
          out.append(line.substr(0, sep + 1));
          if (line[sep] == ':' || (sep + 1 < line.size() && line[sep + 1] == ' ')) {
            out.push_back(' ');
          }
          out.append("[REDACTED]");
          redacted_line = true;
        }
      }
    }
    if (!redacted_line) {
      out.append(line);
    }
    if (has_cr) {
      out.push_back('\r');
    }
    if (nl != std::string_view::npos) {
      out.push_back('\n');
      pos = nl + 1;
    } else {
      break;
    }
  }
  return out;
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

bool LibeiSocketPresent() {
  const char* ei = std::getenv("LIBEI_SOCKET");
  if (ei == nullptr || *ei == '\0') {
    return false;
  }
  std::error_code ec;
  if (ei[0] == '/') {
    return std::filesystem::exists(ei, ec);
  }
  if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt != nullptr && *rt != '\0') {
    return std::filesystem::exists(std::filesystem::path(rt) / ei, ec);
  }
  return false;
}

bool IsFilteredLanIp(std::string_view ip) {
  if (ip.empty() || ip.starts_with("127.") || ip.starts_with("169.254.")) {
    return true;
  }
  // Filter RFC 2544 benchmarking / fake-IP ranges commonly assigned by FlClash/Mihomo TUN.
  if (ip.starts_with("198.18.") || ip.starts_with("198.19.")) {
    return true;
  }
  return false;
}

bool IsPrivateLanIp(std::string_view ip) {
  if (ip.starts_with("192.168.") || ip.starts_with("10.")) {
    return true;
  }
  if (ip.starts_with("172.")) {
    const size_t dot = ip.find('.', 4);
    if (dot != std::string_view::npos && dot > 4) {
      int octet = 0;
      for (size_t i = 4; i < dot; ++i) {
        if (ip[i] < '0' || ip[i] > '9') return false;
        octet = octet * 10 + (ip[i] - '0');
      }
      return octet >= 16 && octet <= 31;
    }
  }
  return false;
}

std::string TrimAsciiCopy(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) {
    ++b;
  }
  size_t e = sv.size();
  while (e > b &&
         (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) {
    --e;
  }
  return std::string(sv.substr(b, e - b));
}

uint32_t ReadTotalMemoryMib() {
  std::ifstream ifs("/proc/meminfo");
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.starts_with("MemTotal:")) {
      std::istringstream iss(line.substr(9));
      uint64_t kb = 0;
      if (iss >> kb) {
        return static_cast<uint32_t>(std::min<uint64_t>(kb / 1024ULL, UINT32_MAX));
      }
    }
  }
  return 0U;
}

uint32_t DetectLogicalCpuCores() {
  const unsigned int hc = std::thread::hardware_concurrency();
  if (hc > 0U) {
    return static_cast<uint32_t>(hc);
  }
  std::ifstream ifs("/proc/cpuinfo");
  std::string line;
  uint32_t count = 0U;
  while (std::getline(ifs, line)) {
    if (line.starts_with("processor")) {
      ++count;
    }
  }
  return count;
}

uint32_t ReadMaxDrmSysfsVramMib() {
  std::error_code ec;
  const std::filesystem::path drm_root("/sys/class/drm");
  if (!std::filesystem::is_directory(drm_root, ec)) {
    return 0U;
  }
  uint64_t max_bytes = 0ULL;
  for (const auto& entry : std::filesystem::directory_iterator(drm_root, ec)) {
    if (ec) {
      break;
    }
    const std::string name = entry.path().filename().string();
    if (!name.starts_with("card") || name.find('-') != std::string::npos) {
      continue;
    }
    const auto vram_path = entry.path() / "device" / "mem_info_vram_total";
    std::ifstream ifs(vram_path);
    uint64_t bytes = 0ULL;
    if (ifs >> bytes && bytes > max_bytes) {
      max_bytes = bytes;
    }
  }
  return static_cast<uint32_t>(std::min<uint64_t>(max_bytes / (1024ULL * 1024ULL), UINT32_MAX));
}

std::string UpperAsciiCopy(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

bool SupportsNvencHevc10(std::string_view upper_gpu) {
  // Pascal (GTX 10xx) and newer (GTX 16xx, RTX, Ada, Blackwell, Quadro P/RTX, Tesla/L4/A100)
  // support NVENC HEVC Main10; legacy Kepler/Maxwell (GTX 7xx/9xx) do not.
  static constexpr std::array<std::string_view, 15> kHevc10Tokens = {
      "RTX",      "GTX 10", "GTX 16", "TITAN X",  "TITAN V",
      "TITAN",    "QUADRO P", "L4",   "L40",      "T4",
      "A10",      "A40",    "A100",   "H100",     "ADA",
  };
  for (std::string_view tok : kHevc10Tokens) {
    if (upper_gpu.find(tok) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

bool SupportsVaapiHevc10(std::string_view upper_gpu) {
  static constexpr std::array<std::string_view, 15> kHevc10Tokens = {
      "RADEON RX", "RDNA",   "NAVI",    "VEGA",   "780M",
      "680M",      "PHOENIX", "RAPHAEL", "ARC",   "IRIS",
      "UHD",       "XE",     "ALDER",   "RAPTOR", "METEOR",
  };
  for (std::string_view tok : kHevc10Tokens) {
    if (upper_gpu.find(tok) != std::string_view::npos) {
      return true;
    }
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

struct ArchiveCollectionBudget {
  size_t max_total_bytes = LinuxServiceSupervisor::kMaxArchiveTotalBytes;
  size_t max_total_files = LinuxServiceSupervisor::kMaxArchiveTotalFiles;
  size_t total_bytes = 0;
  size_t total_files = 0;
  bool truncated_by_files = false;
  bool truncated_by_bytes = false;
};

void BuildTarBytes(const std::vector<std::pair<std::string, std::string>>& entries,
                   std::string* out_tar) {
  out_tar->clear();
  const auto now_tp = std::chrono::system_clock::now().time_since_epoch();
  const auto now_sec = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(now_tp).count());

  for (const auto& [raw_name, content] : entries) {
    const std::string name = LinuxServiceSupervisor::SanitizeTarEntryPath(raw_name);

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
                           bool redact_sensitive,
                           ArchiveCollectionBudget* budget,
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
    if (budget->total_files >= budget->max_total_files) {
      budget->truncated_by_files = true;
      break;
    }
    if (budget->total_bytes >= budget->max_total_bytes) {
      budget->truncated_by_bytes = true;
      break;
    }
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
    const size_t remaining_bytes = budget->max_total_bytes - budget->total_bytes;
    const size_t sz_size = static_cast<size_t>(sz);
    if (sz_size > remaining_bytes) {
      budget->truncated_by_bytes = true;
    }
    const size_t read_cap = std::min({sz_size, kMaxSingleFileBytes, remaining_bytes});
    std::string content;
    content.resize(read_cap);
    if (!content.empty()) {
      ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
      content.resize(static_cast<size_t>(ifs.gcount()));
    }
    if (redact_sensitive) {
      content = LinuxServiceSupervisor::RedactSensitiveConfigContent(
          entry.path().filename().string(), content);
      if (content.size() > remaining_bytes) {
        content.resize(remaining_bytes);
        budget->truncated_by_bytes = true;
      }
    }
    auto rel = std::filesystem::relative(entry.path(), root, entry_ec);
    const std::string raw_arc_name =
        archive_prefix + "/" +
        (entry_ec ? entry.path().filename().string() : rel.generic_string());
    const std::string arc_name = LinuxServiceSupervisor::SanitizeTarEntryPath(raw_arc_name);
    budget->total_bytes += content.size();
    ++budget->total_files;
    out_entries->emplace_back(arc_name, std::move(content));
    ++(*copied);
  }
}

}  // namespace

int LinuxServiceSupervisor::RunExternalCommand(const std::vector<std::string>& argv,
                                               int timeout_ms) {
  return RunCommandNoShell(argv, timeout_ms);
}

std::string LinuxServiceSupervisor::SanitizeTarEntryPath(std::string_view raw_name) {
  std::vector<std::string> segments;
  size_t pos = 0;
  while (pos < raw_name.size()) {
    size_t next = raw_name.find_first_of("/\\", pos);
    if (next == std::string_view::npos) {
      next = raw_name.size();
    }
    const std::string_view raw_seg = raw_name.substr(pos, next - pos);
    pos = next + 1;
    if (raw_seg.empty() || raw_seg == "." || raw_seg == "..") {
      continue;
    }
    std::string clean;
    clean.reserve(raw_seg.size());
    for (const char c : raw_seg) {
      const unsigned char uc = static_cast<unsigned char>(c);
      if (uc < 0x20U || uc == 0x7FU) {
        continue;
      }
      clean.push_back(c);
    }
    size_t lead = 0;
    while (lead < clean.size() && clean[lead] == '.') {
      ++lead;
    }
    clean.erase(0, lead);
    if (!clean.empty()) {
      segments.push_back(std::move(clean));
    }
  }

  std::string out;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (i > 0) {
      out.push_back('/');
    }
    out += segments[i];
  }
  if (out.empty()) {
    return "PICO_Connect_logs/unnamed";
  }
  if (out.size() > 99U) {
    out.resize(99U);
    while (!out.empty() && out.back() == '/') {
      out.pop_back();
    }
    if (out.empty()) {
      return "PICO_Connect_logs/unnamed";
    }
  }
  return out;
}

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
  if (daemon_unit_.empty() || !HasSystemdUserRuntime()) {
    return false;
  }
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
  if (!daemon_unit_.empty() && HasSystemdUserRuntime()) {
    if (RunCommandNoShell({"systemctl", "--user", "restart", daemon_unit_}, 5000) == 0) {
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

bool LinuxServiceSupervisor::HasAnyDrmRenderNode() {
  std::error_code ec;
  const std::filesystem::path drm_dir("/dev/dri");
  if (!std::filesystem::is_directory(drm_dir, ec)) {
    return false;
  }
  for (const auto& entry : std::filesystem::directory_iterator(drm_dir, ec)) {
    if (ec) {
      break;
    }
    if (entry.path().filename().string().starts_with("renderD")) {
      return true;
    }
  }
  return false;
}

bool LinuxServiceSupervisor::HasDrmRenderNode() const {
  return HasAnyDrmRenderNode();
}

std::pair<std::string, uint32_t> LinuxServiceSupervisor::ParseNvidiaSmiNameAndVram(
    std::string_view output) {
  std::string best_name;
  uint32_t best_vram_mib = 0U;
  size_t pos = 0U;
  while (pos < output.size()) {
    const size_t nl = output.find('\n', pos);
    const std::string_view line =
        (nl == std::string_view::npos) ? output.substr(pos) : output.substr(pos, nl - pos);
    const size_t comma = line.rfind(',');
    if (comma != std::string_view::npos) {
      const std::string name = TrimAsciiCopy(line.substr(0, comma));
      const std::string vram_str = TrimAsciiCopy(line.substr(comma + 1));
      uint64_t mib = 0ULL;
      try {
        if (!vram_str.empty() && std::isdigit(static_cast<unsigned char>(vram_str[0])) != 0) {
          mib = std::stoull(vram_str);
        }
      } catch (...) {
        mib = 0ULL;
      }
      const uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(mib, UINT32_MAX));
      if (!name.empty() && (best_name.empty() || clamped > best_vram_mib)) {
        best_name = name;
        best_vram_mib = clamped;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return {best_name, best_vram_mib};
}

std::string LinuxServiceSupervisor::SelectPreferredGpuName(const std::vector<std::string>& gpus,
                                                           bool prefer_nvidia) {
  if (gpus.empty()) {
    return "Linux GPU";
  }
  if (prefer_nvidia) {
    for (const auto& gpu : gpus) {
      const std::string upper = UpperAsciiCopy(gpu);
      if (upper.find("NVIDIA") != std::string::npos ||
          upper.find("GEFORCE") != std::string::npos || upper.find("RTX") != std::string::npos) {
        return gpu;
      }
    }
  }
  std::string best = gpus.front();
  uint8_t best_rank = static_cast<uint8_t>(common::ClassifyGpuTier(best, 0U, 0U));
  for (size_t i = 1U; i < gpus.size(); ++i) {
    const uint8_t rank = static_cast<uint8_t>(common::ClassifyGpuTier(gpus[i], 0U, 0U));
    if (rank > best_rank) {
      best = gpus[i];
      best_rank = rank;
    }
  }
  return best;
}

common::HardwareProfileInput LinuxServiceSupervisor::ProbeHardwareProfile() {
  common::HardwareProfileInput profile;
  const auto codecs = capture::SystemInfo::ProbeHardwareCodecs();
  const auto gpus = capture::SystemInfo::GetGpus();
  const bool summary_nvenc = codecs.summary.find("nvenc=yes") != std::string::npos;

  std::error_code ec;
  const bool nvidia_dev_present = std::filesystem::exists("/dev/nvidiactl", ec);
  if (summary_nvenc || nvidia_dev_present) {
    const auto cap = CaptureCommandStdoutNoShell(
        {"nvidia-smi", "--query-gpu=name,memory.total", "--format=csv,noheader,nounits"}, 4096U,
        1500);
    if (cap.ok && !cap.output.empty()) {
      auto [nv_name, nv_vram] = ParseNvidiaSmiNameAndVram(cap.output);
      if (!nv_name.empty()) {
        profile.gpu_name = std::move(nv_name);
        profile.gpu_vram_mib = nv_vram;
      }
    }
  }

  if (profile.gpu_name.empty()) {
    profile.gpu_name = SelectPreferredGpuName(gpus, summary_nvenc || nvidia_dev_present);
  }
  if (profile.gpu_vram_mib == 0U) {
    profile.gpu_vram_mib = ReadMaxDrmSysfsVramMib();
  }

  const EncoderCapabilityFlags enc =
      EvaluateEncoderCapabilities(codecs, profile.gpu_name, HasAnyDrmRenderNode());
  profile.has_nvenc = enc.nvenc;
  profile.has_vaapi = enc.vaapi;
  profile.has_hevc_10bit = enc.hevc10;
  profile.has_av1 = enc.av1;
  profile.cpu_cores = DetectLogicalCpuCores();
  profile.ram_mib = ReadTotalMemoryMib();
  profile.pc_wired_ethernet = ProbeLocalNetwork().wired;
  return profile;
}

std::string LinuxServiceSupervisor::RedactSensitiveConfigContent(
    std::string_view filename, std::string_view content) {
  size_t first = 0;
  while (first < content.size() &&
         (content[first] == ' ' || content[first] == '\t' || content[first] == '\r' ||
          content[first] == '\n')) {
    ++first;
  }
  const std::string lower_name = LowerAsciiCopy(filename);
  const bool looks_json = lower_name.ends_with(".json") ||
                          (first < content.size() &&
                           (content[first] == '{' || content[first] == '['));
  if (looks_json) {
    nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
    if (!parsed.is_discarded()) {
      RedactJsonRecursive(parsed);
      return SafeJsonDump(parsed, 2) + "\n";
    }
  }
  return RedactKeyValueLines(content);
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
  const vr::SteamVrInstallation install = vr::SteamVrManager::DiscoverInstallation();
  bool driver_registered = false;
  if (const auto drivers = vr::SteamVrManager::ListRegisteredDrivers(install.openvrpaths_file);
      drivers.has_value()) {
    for (const auto& entry : *drivers) {
      const std::string fname = std::filesystem::path(entry).filename().string();
      if (fname == "driver_openpico_linux" || fname == "openpico") {
        driver_registered = true;
        break;
      }
    }
  }
  std::string_view kind_str = "none";
  switch (install.kind) {
    case vr::SteamVrInstallKind::kCustom:
      kind_str = "custom";
      break;
    case vr::SteamVrInstallKind::kNativeSteam:
      kind_str = "native";
      break;
    case vr::SteamVrInstallKind::kFlatpakSteam:
      kind_str = "flatpak";
      break;
    case vr::SteamVrInstallKind::kNone:
    default:
      kind_str = "none";
      break;
  }
  return nlohmann::json{
      {"installed", install.found},
      {"path", install.steamvr_root.string()},
      {"driverRegistered", driver_registered},
      {"installKind", std::string(kind_str)},
  };
}

std::vector<media::video::GpuEncoderCapability> LinuxServiceSupervisor::ProbeSystemEncoders() {
#if defined(__SANITIZE_THREAD__)
  constexpr bool kUnderTsan = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
  constexpr bool kUnderTsan = true;
#else
  constexpr bool kUnderTsan = false;
#endif
#else
  constexpr bool kUnderTsan = false;
#endif
  if constexpr (kUnderTsan) {
    // Avoid dlopen'ing uninstrumented system GPU drivers under TSan.
    return {};
  } else {
    return media::video::ProbeSystemEncoders();
  }
}

std::vector<vr::DpVrConnectorInfo> LinuxServiceSupervisor::ProbeDpVrDisplays() {
  return vr::DiscoverDpVrDisplays();
}

bool LinuxServiceSupervisor::ProbeWaylandVirtualDisplaySupported() const {
  if (DetectSessionType() != "wayland") {
    return false;
  }
  capture::VirtualDisplayEnvironment env{};
  env.has_wayland = true;
  const char* hypr_sig = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
  env.has_hyprland_sig = (hypr_sig != nullptr && *hypr_sig != '\0');
  env.has_hyprctl = env.has_hyprland_sig && capture::detail::IsExecutableInPath("hyprctl");
  const char* sway_sock = std::getenv("SWAYSOCK");
  env.has_swaysock = (sway_sock != nullptr && *sway_sock != '\0');
  env.has_swaymsg = env.has_swaysock && capture::detail::IsExecutableInPath("swaymsg");
  env.portal_available_source_types = PipeWireSocketPresent() ? 4U : 0U;
  return capture::SelectVirtualDisplayBackendKind(env) !=
         capture::VirtualDisplayBackendKind::kHeadless;
}

bool LinuxServiceSupervisor::ProbeWaylandPchSupported() const {
  return DetectSessionType() == "wayland" &&
         capture::InputCapturePortalBackend::IsCompiledWithSupport();
}

nlohmann::json LinuxServiceSupervisor::ProbeLinuxPermissions() {
  const bool pipewire_ok = PipeWireSocketPresent();
  const bool uinput_ok = (::access("/dev/uinput", R_OK | W_OK) == 0);
  const bool libei_ok = LibeiSocketPresent();
  const bool wayland = (DetectSessionType() == "wayland");
  const char* display = std::getenv("DISPLAY");
  const bool x11_display_ok = (!wayland && display != nullptr && *display != '\0');
  return nlohmann::json{
      {"screenCapture", wayland ? pipewire_ok : x11_display_ok},
      {"accessibility", uinput_ok || libei_ok || x11_display_ok},
      {"serviceMicrophone", pipewire_ok},
  };
}

EncoderCapabilityFlags LinuxServiceSupervisor::EvaluateEncoderCapabilities(
    const capture::CodecSupportReport& codecs, std::string_view gpu_name,
    bool render_node_exists) {
  EncoderCapabilityFlags out{};
  out.software = true;
  out.av1 = codecs.av1;

  const std::string upper_gpu = UpperAsciiCopy(gpu_name);
  const bool has_nvidia = upper_gpu.find("NVIDIA") != std::string::npos ||
                          upper_gpu.find("GEFORCE") != std::string::npos ||
                          upper_gpu.find("RTX") != std::string::npos;

  // Prefer explicit per-backend probe flags emitted by SystemInfo::ProbeHardwareCodecs()
  // ("nvenc=yes/no vaapi=yes/no ...") so NVIDIA-only hosts never report false VA-API support.
  const bool summary_has_nvenc = codecs.summary.find("nvenc=") != std::string::npos;
  const bool summary_has_vaapi = codecs.summary.find("vaapi=") != std::string::npos;
  if (summary_has_nvenc) {
    out.nvenc = codecs.summary.find("nvenc=yes") != std::string::npos;
  } else {
    out.nvenc = has_nvidia && (codecs.avc || codecs.hevc || codecs.av1);
  }
  if (summary_has_vaapi) {
    out.vaapi = codecs.summary.find("vaapi=yes") != std::string::npos;
  } else {
    out.vaapi = render_node_exists && !has_nvidia && (codecs.avc || codecs.hevc || codecs.av1);
  }

  if (codecs.summary.find("hevc10=1") != std::string::npos) {
    out.hevc10 = true;
  } else if (codecs.summary.find("hevc10=0") != std::string::npos) {
    out.hevc10 = false;
  } else if (codecs.hevc) {
    // Every hardware AV1 encoder also supports HEVC Main10; otherwise verify GPU generation.
    out.hevc10 = codecs.av1 ||
                 (out.nvenc && SupportsNvencHevc10(upper_gpu)) ||
                 (out.vaapi && SupportsVaapiHevc10(upper_gpu));
  }
  return out;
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
  const bool libei_ok = LibeiSocketPresent();
  const bool udev_ok = UdevRulesPresent();
  const bool wayland = (session_type == "wayland");
  const bool render_exists = HasAnyDrmRenderNode();
  const EncoderCapabilityFlags enc =
      EvaluateEncoderCapabilities(codecs, gpu_name, render_exists);

  const std::string input_detail =
      uinput_ok ? "/dev/uinput rw"
                : (libei_ok ? "libei socket"
                            : (wayland ? "/dev/uinput unavailable" : "XTest"));
  const bool input_ready = uinput_ok || libei_ok || !wayland;

  nlohmann::json caps = nlohmann::json::array({
      {{"id", "hw-encoder"},
       {"label", "Hardware Video Encoder"},
       {"detail", codecs.summary.empty() ? "Probed local GPU encoders" : codecs.summary},
       {"status", (enc.nvenc || enc.vaapi) ? "ok" : "warn"},
       {"category", "encoder"}},
      {{"id", "display-capture"},
       {"label", wayland ? "Wayland ScreenCast Portal" : "X11 MIT-SHM Capture"},
       {"detail", compositor + " (" + render_node + ")"},
       {"status", (pipewire_ok || !wayland) ? "ok" : "warn"},
       {"category", "display"}},
      {{"id", "audio-pipewire"},
       {"label", "PipeWire Virtual Audio"},
       {"detail", pipewire_ok ? "PipeWire socket active (48 kHz)" : "PipeWire socket not found"},
       {"status", pipewire_ok ? "ok" : "warn"},
       {"category", "audio"}},
      {{"id", "usb-udev"},
       {"label", "USB / Input Permissions"},
       {"detail", std::string(udev_ok ? "99-pico-vr.rules installed" : "udev rules missing") +
                      " | " + input_detail},
       {"status", (udev_ok && input_ready) ? "ok" : "warn"},
       {"category", "usb"}},
  });

  return nlohmann::json{
      {"sessionType", session_type},
      {"compositor", compositor},
      {"gpuName", gpu_name},
      {"renderNode", render_node},
      {"encoders",
       {
           {"nvenc", enc.nvenc},
           {"vaapi", enc.vaapi},
           {"vulkanVideo", enc.vulkan_video},
           {"software", enc.software},
           {"av1", enc.av1},
           {"hevc10", enc.hevc10},
       }},
      {"capabilities", std::move(caps)},
      {"daemonUnit", daemon_unit_},
      {"pipePath", pipe_path_},
  };
}

LocalNetworkSnapshot LinuxServiceSupervisor::SelectBestLocalNetwork(
    const std::vector<base::LocalInterfaceInfo>& interfaces) {
  LocalNetworkSnapshot snap;
  struct IndexedInterface {
    const base::LocalInterfaceInfo* iface = nullptr;
    size_t original_index = 0;
  };
  std::vector<IndexedInterface> usable;
  usable.reserve(interfaces.size());
  for (size_t i = 0; i < interfaces.size(); ++i) {
    if (IsFilteredLanIp(interfaces[i].ipv4)) {
      continue;
    }
    usable.push_back(IndexedInterface{.iface = &interfaces[i], .original_index = i});
  }

  // Prioritize default-route physical Ethernet, then wired private LAN, then Wi-Fi private LAN.
  auto score = [](const base::LocalInterfaceInfo* iface) -> int {
    int s = 0;
    if (iface->is_default_route) s += 8;
    if (!iface->is_wireless) s += 4;
    if (IsPrivateLanIp(iface->ipv4)) s += 2;
    return s;
  };
  std::sort(usable.begin(), usable.end(),
            [&](const IndexedInterface& a, const IndexedInterface& b) {
              const int sa = score(a.iface);
              const int sb = score(b.iface);
              if (sa != sb) return sa > sb;
              if (a.iface->name != b.iface->name) return a.iface->name < b.iface->name;
              return a.original_index < b.original_index;
            });

  for (const auto& item : usable) {
    const auto* iface = item.iface;
    if (std::find(snap.ipv4_addresses.begin(), snap.ipv4_addresses.end(), iface->ipv4) ==
        snap.ipv4_addresses.end()) {
      snap.ipv4_addresses.push_back(iface->ipv4);
    }
    if (snap.interface_or_ssid.empty() && !iface->name.empty()) {
      snap.interface_or_ssid = iface->name;
    }
    if (!iface->is_wireless) {
      snap.wired = true;
    }
  }

  if (snap.interface_or_ssid.empty()) {
    snap.interface_or_ssid = "Local Network";
  }
  return snap;
}

LocalNetworkSnapshot LinuxServiceSupervisor::ProbeLocalNetwork() {
  return SelectBestLocalNetwork(base::GetLocalInterfaces(/*include_virtual=*/false));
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
  if (destination_path.empty()) {
    LogExportResult res;
    res.status = "cancelled";
    return res;
  }
  return ExportLogsArchiveWithDiagnostics(destination_path, config_dir, log_dir,
                                          ProbeLinuxDiagnostics());
}

LogExportResult LinuxServiceSupervisor::ExportLogsArchiveWithDiagnostics(
    const std::filesystem::path& destination_path,
    const std::filesystem::path& config_dir,
    const std::filesystem::path& log_dir,
    const nlohmann::json& diagnostics) const {
  LogExportResult res;
  res.path = destination_path.string();
  if (destination_path.empty()) {
    res.status = "cancelled";
    return res;
  }

  std::vector<std::pair<std::string, std::string>> entries;
  size_t copied = 0;
  size_t failed = 0;
  nlohmann::json issues = nlohmann::json::array();

  ArchiveCollectionBudget budget;
  CollectDirectoryFiles(log_dir, "PICO_Connect_logs/logs", /*redact_sensitive=*/false, &budget,
                        &entries, &copied, &failed);
  CollectDirectoryFiles(config_dir, "PICO_Connect_logs/config", /*redact_sensitive=*/true,
                        &budget, &entries, &copied, &failed);
  if (budget.truncated_by_files) {
    issues.push_back("archive truncated: reached maximum file count (" +
                     std::to_string(budget.max_total_files) + ")");
  }
  if (budget.truncated_by_bytes) {
    issues.push_back("archive truncated: reached maximum total size (" +
                     std::to_string(budget.max_total_bytes / (1024U * 1024U)) + " MiB)");
  }

  constexpr size_t kMaxJournalBytes = 2U * 1024U * 1024U;
  constexpr int kJournalTimeoutMs = 2000;
  const std::string server_unit =
      daemon_unit_.empty() ? std::string("openpico-server.service") : daemon_unit_;
  const std::array<std::pair<std::string, std::string>, 2> journal_targets = {{
      {server_unit, "PICO_Connect_logs/logs/openpico-server.journal.log"},
      {"openpico-connect-gui.service", "PICO_Connect_logs/logs/openpico-connect-gui.journal.log"},
  }};
  if (HasJournalctlRuntime()) {
    for (const auto& [unit, arc_path] : journal_targets) {
      const auto cap = CaptureCommandStdoutNoShell(
          {"journalctl", "--user", "-u", unit, "-n", "2000", "--no-pager"}, kMaxJournalBytes,
          kJournalTimeoutMs);
      if (cap.ok && !cap.output.empty()) {
        entries.emplace_back(arc_path, cap.output);
        ++copied;
      } else {
        issues.push_back("journalctl unavailable or empty for " + unit);
      }
    }
  } else {
    issues.push_back("systemd/journalctl unavailable on this host");
  }

  nlohmann::json file_list = nlohmann::json::array();
  for (const auto& [name, _] : entries) {
    file_list.push_back(name);
  }

  const std::string sysinfo_entry = "PICO_Connect_logs/diagnostics/system_info.json";
  entries.emplace_back(sysinfo_entry, SafeJsonDump(diagnostics, 2) + "\n");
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
      {"issues", std::move(issues)},
  };
  entries.emplace_back("PICO_Connect_logs/manifest.json", SafeJsonDump(manifest, 2) + "\n");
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
