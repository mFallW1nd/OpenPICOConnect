#include "openpico/cli/doctor.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/unique_handle.h"
#include "openpico/base/usb2_transport.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/system_info.h"
#include "openpico/cli/control_shim_client.h"
#include "openpico/cli/vr_commands.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/pipewire_audio_backend.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "subprocess_utils.h"

namespace openpico::cli {

namespace {

std::string ReadEnvOrEmpty(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
}

std::string_view TrimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1U);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1U);
  }
  return s;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return out;
}

std::string UnquoteShellValue(std::string_view raw) {
  const std::string_view trimmed = TrimAscii(raw);
  if (trimmed.size() >= 2U && trimmed.front() == '\'' && trimmed.back() == '\'') {
    return std::string(trimmed.substr(1U, trimmed.size() - 2U));
  }
  if (trimmed.size() >= 2U && trimmed.front() == '"' && trimmed.back() == '"') {
    const std::string_view inner = trimmed.substr(1U, trimmed.size() - 2U);
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0U; i < inner.size(); ++i) {
      if (inner[i] == '\\' && i + 1U < inner.size()) {
        const char next = inner[i + 1U];
        if (next == '"' || next == '\\' || next == '$' || next == '`') {
          out.push_back(next);
          ++i;
          continue;
        }
      }
      out.push_back(inner[i]);
    }
    return out;
  }
  return std::string(trimmed);
}

LinuxDistroFamily ClassifyDistroToken(std::string_view tok) {
  if (tok == "debian" || tok == "ubuntu" || tok == "pop" || tok == "linuxmint" ||
      tok == "mint" || tok == "elementary" || tok == "zorin" || tok == "kali" ||
      tok == "raspbian" || tok == "neon" || tok == "mx" || tok == "deepin") {
    return LinuxDistroFamily::kDebianUbuntu;
  }
  if (tok == "fedora" || tok == "rhel" || tok == "centos" || tok == "rocky" ||
      tok == "almalinux" || tok == "alma" || tok == "bazzite" || tok == "nobara" ||
      tok == "silverblue" || tok == "kinoite" || tok == "ol" || tok == "amzn" ||
      tok == "redhat") {
    return LinuxDistroFamily::kFedoraRhel;
  }
  if (tok == "arch" || tok == "archlinux" || tok == "cachyos" || tok == "endeavouros" ||
      tok == "manjaro" || tok == "steamos" || tok == "garuda" || tok == "artix" ||
      tok == "arco" || tok == "arcolinux" || tok == "chimeraos") {
    return LinuxDistroFamily::kArch;
  }
  if (tok == "suse" || tok == "opensuse" || tok.starts_with("opensuse") ||
      tok.starts_with("sles") || tok.starts_with("sled")) {
    return LinuxDistroFamily::kOpenSuse;
  }
  if (tok == "nixos") {
    return LinuxDistroFamily::kNixOs;
  }
  if (tok == "alpine") {
    return LinuxDistroFamily::kAlpine;
  }
  return LinuxDistroFamily::kUnknown;
}

std::string ReadSmallTextFile(const std::filesystem::path& path, size_t max_bytes = 65536U) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return {};
  }
  base::UniqueFd guard(fd);
  struct stat st {};
  if (::fstat(guard.Get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return {};
  }
  std::string out;
  std::array<char, 4096> buf{};
  while (out.size() < max_bytes) {
    const size_t want = std::min(buf.size(), max_bytes - out.size());
    const ssize_t n = ::read(guard.Get(), buf.data(), want);
    if (n > 0) {
      out.append(buf.data(), static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      break;
    }
  }
  return out;
}

bool RunSubprocessStdoutBounded(const std::string& bin_path,
                                const std::vector<std::string>& args, uint32_t timeout_ms,
                                std::string* out_stdout, int* out_exit_code) {
  if (bin_path.empty() || out_stdout == nullptr) {
    return false;
  }
  out_stdout->clear();
  if (out_exit_code != nullptr) {
    *out_exit_code = -1;
  }

  int out_pipe[2] = {-1, -1};
  if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
    return false;
  }

  // Construct argv strings strictly BEFORE fork() (async-signal safety).
  std::vector<std::string> arg_storage;
  arg_storage.reserve(args.size() + 1U);
  arg_storage.push_back(bin_path);
  for (const auto& a : args) {
    arg_storage.push_back(a);
  }
  std::vector<char*> argv;
  argv.reserve(arg_storage.size() + 1U);
  for (auto& s : arg_storage) {
    argv.push_back(s.data());
  }
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    return false;
  }

  if (pid == 0) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::execv(argv[0], argv.data());
    ::_exit(127);
  }

  ::close(out_pipe[1]);
  base::UniqueFd read_fd(out_pipe[0]);
  const int fl = ::fcntl(read_fd.Get(), F_GETFL, 0);
  if (fl >= 0) {
    (void)::fcntl(read_fd.Get(), F_SETFL, fl | O_NONBLOCK);
  }

  constexpr size_t kMaxCaptureBytes = 65536U;
  const auto bounded_ms = std::clamp<uint32_t>(timeout_ms, 50U, 1000U);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(bounded_ms);
  bool timed_out = false;
  std::array<char, 4096> rbuf{};

  while (read_fd.Valid()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const int rem_ms = static_cast<int>(std::clamp<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(), 1, 1000));
    pollfd pfd{};
    pfd.fd = read_fd.Get();
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, rem_ms);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      timed_out = true;
      break;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      const ssize_t n = ::read(read_fd.Get(), rbuf.data(), rbuf.size());
      if (n > 0) {
        if (out_stdout->size() < kMaxCaptureBytes) {
          const size_t take =
              std::min(static_cast<size_t>(n), kMaxCaptureBytes - out_stdout->size());
          out_stdout->append(rbuf.data(), take);
        }
      } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        read_fd.Reset();
      }
    }
  }
  read_fd.Reset();

  int status = 0;
  if (!detail::WaitChildBounded(pid, deadline, timed_out, &status)) {
    return false;
  }
  if (!WIFEXITED(status)) {
    return false;
  }
  if (out_exit_code != nullptr) {
    *out_exit_code = WEXITSTATUS(status);
  }
  return true;
}

bool ParsePortNumber(std::string_view text, uint32_t* out_port) {
  if (text.empty() || out_port == nullptr) {
    return false;
  }
  uint32_t val = 0U;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val);
  if (ec != std::errc{} || ptr != end || val == 0U || val > 65535U) {
    return false;
  }
  *out_port = val;
  return true;
}

std::vector<std::filesystem::path> DefaultPortalSearchDirs() {
  return {
      std::filesystem::path("/usr/share/xdg-desktop-portal/portals"),
      std::filesystem::path("/run/current-system/sw/share/xdg-desktop-portal/portals"),
      std::filesystem::path("/usr/local/share/xdg-desktop-portal/portals"),
  };
}

void RecordCheck(DoctorReport* report, DoctorCheck check) {
  if (check.status == "ok") {
    report->ok_count += 1U;
  } else if (check.status == "warn") {
    report->warn_count += 1U;
  } else {
    report->error_count += 1U;
  }
  report->checks.push_back(std::move(check));
}

bool LineMatchesUdevAttr(std::string_view line, std::string_view key,
                         std::string_view hex_val) {
  const std::string attr_pat =
      "ATTR{" + std::string(key) + "}==\"" + std::string(hex_val) + "\"";
  const std::string attrs_pat =
      "ATTRS{" + std::string(key) + "}==\"" + std::string(hex_val) + "\"";
  return line.find(attr_pat) != std::string_view::npos ||
         line.find(attrs_pat) != std::string_view::npos;
}

uint32_t CountMatchedUdevRules(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return 0U;
  }

  std::vector<std::string> rule_lines;
  std::string line;
  while (std::getline(in, line)) {
    const size_t first = line.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || line[first] == '#') {
      continue;
    }
    rule_lines.push_back(line.substr(first));
  }

  uint32_t matched = 0U;
  char vid_hex[8] = {};
  char pid_hex[8] = {};
  for (const auto& entry : base::kDefaultUsbDeviceDescriptorInfoList) {
    std::snprintf(vid_hex, sizeof(vid_hex), "%04x", static_cast<unsigned>(entry.vendor_id));
    std::snprintf(pid_hex, sizeof(pid_hex), "%04x", static_cast<unsigned>(entry.product_id));
    for (const auto& rline : rule_lines) {
      if (LineMatchesUdevAttr(rline, "idVendor", vid_hex) &&
          LineMatchesUdevAttr(rline, "idProduct", pid_hex)) {
        matched += 1U;
        break;
      }
    }
  }
  return matched;
}

std::string ResolveEndpointDisplay(const CliOptions& opts) {
  if (!opts.tcp_endpoint.empty()) {
    return "tcp://" + opts.tcp_host + ":" + std::to_string(opts.tcp_port);
  }
  if (!opts.pipe_path.empty()) {
    return base::ResolveLocalStreamPath(opts.pipe_path);
  }
  return std::string(protocol::ipc_constants::kLocalStreamPath);
}

// Queries Linux kernel FIB (including policy routing rules like VPN/TUN tables)
// for the source IPv4 used to send UDP broadcasts to 255.255.255.255:61537.
// Sends zero packets on the wire.
std::string ProbeBroadcastRouteSourceIp() {
  base::UniqueFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  if (!fd.Valid()) {
    return {};
  }
  int enable = 1;
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable));

  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(61537U);
  dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) != 0) {
    return {};
  }

  sockaddr_in local{};
  socklen_t len = sizeof(local);
  if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&local), &len) != 0) {
    return {};
  }
  char buf[INET_ADDRSTRLEN] = {};
  if (::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)) == nullptr) {
    return {};
  }
  return std::string(buf);
}

std::string ReadProcDefaultRouteInterface() {
  std::ifstream in("/proc/net/route");
  if (!in.is_open()) {
    return {};
  }
  std::string line;
  std::getline(in, line);  // header
  std::string best_iface;
  uint32_t best_metric = 0xFFFFFFFFU;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string iface;
    std::string dest_hex;
    std::string gw_hex;
    std::string flags_hex;
    uint32_t refcnt = 0U;
    uint32_t use = 0U;
    uint32_t metric = 0U;
    if (!(iss >> iface >> dest_hex >> gw_hex >> flags_hex >> refcnt >> use >> metric)) {
      continue;
    }
    if (dest_hex != "00000000") {
      continue;
    }
    unsigned long flags = std::strtoul(flags_hex.c_str(), nullptr, 16);
    if ((flags & 0x1UL) == 0UL) {  // RTF_UP
      continue;
    }
    if (best_iface.empty() || metric < best_metric) {
      best_iface = iface;
      best_metric = metric;
    }
  }
  return best_iface;
}

std::string JoinStrings(const std::vector<std::string>& items, std::string_view sep) {
  std::ostringstream oss;
  for (size_t i = 0U; i < items.size(); ++i) {
    if (i > 0U) {
      oss << sep;
    }
    oss << items[i];
  }
  return oss.str();
}

bool CheckUnixSocketReady(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) {
    return false;
  }
  return ::access(path.c_str(), R_OK | W_OK) == 0;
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

enum class FfmpegDecodeStatus {
  kOk = 0,
  kNotFound = 1,
  kFailed = 2,
};

bool SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// Decodes a single H.264 Annex-B frame to raw RGB24 using ffmpeg via async-signal-safe
// fork/execv with non-deadlocking poll() I/O and a bounded 5-second deadline.
FfmpegDecodeStatus DecodeH264FrameWithFfmpeg(std::span<const std::byte> annex_b, uint32_t width,
                                             uint32_t height, std::vector<uint8_t>* out_rgb) {
  if (annex_b.empty() || out_rgb == nullptr) {
    return FfmpegDecodeStatus::kFailed;
  }
  const std::string ffmpeg_bin = FindExecutableInPath("ffmpeg");
  if (ffmpeg_bin.empty()) {
    return FfmpegDecodeStatus::kNotFound;
  }

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  if (::pipe2(in_pipe, O_CLOEXEC) != 0) {
    return FfmpegDecodeStatus::kFailed;
  }
  if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    return FfmpegDecodeStatus::kFailed;
  }

  // Construct argv strings strictly BEFORE fork() (async-signal safety, PIT-IMPL-11).
  std::array<std::string, 15> arg_storage = {
      ffmpeg_bin,  "-hide_banner", "-loglevel", "error",   "-f",
      "h264",      "-i",           "pipe:0",    "-frames:v", "1",
      "-f",        "rawvideo",     "-pix_fmt",  "rgb24",   "pipe:1",
  };
  std::array<char*, 16> argv{};
  for (size_t i = 0U; i < arg_storage.size(); ++i) {
    argv[i] = arg_storage[i].data();
  }
  argv[arg_storage.size()] = nullptr;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    return FfmpegDecodeStatus::kFailed;
  }

  if (pid == 0) {
    (void)::dup2(in_pipe[0], STDIN_FILENO);
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::execv(argv[0], argv.data());
    ::_exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  base::UniqueFd write_fd(in_pipe[1]);
  base::UniqueFd read_fd(out_pipe[0]);
  (void)SetNonBlocking(write_fd.Get());
  (void)SetNonBlocking(read_fd.Get());

  const size_t expected_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 3U;
  out_rgb->clear();
  out_rgb->reserve(expected_bytes);

  size_t written = 0U;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool timed_out = false;
  std::array<uint8_t, 16384> rbuf{};

  while (read_fd.Valid() || write_fd.Valid()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const int rem_ms = static_cast<int>(std::clamp<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(), 1, 5000));

    pollfd pfds[2] = {};
    nfds_t nfds = 0U;
    int write_idx = -1;
    int read_idx = -1;
    if (write_fd.Valid()) {
      write_idx = static_cast<int>(nfds);
      pfds[nfds].fd = write_fd.Get();
      pfds[nfds].events = POLLOUT;
      ++nfds;
    }
    if (read_fd.Valid()) {
      read_idx = static_cast<int>(nfds);
      pfds[nfds].fd = read_fd.Get();
      pfds[nfds].events = POLLIN;
      ++nfds;
    }

    const int rc = ::poll(pfds, nfds, rem_ms);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      timed_out = true;
      break;
    }

    if (write_idx >= 0 && (pfds[write_idx].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
      const ssize_t n =
          ::write(write_fd.Get(), annex_b.data() + written, annex_b.size() - written);
      if (n > 0) {
        written += static_cast<size_t>(n);
        if (written >= annex_b.size()) {
          write_fd.Reset();
        }
      } else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
        write_fd.Reset();
      }
    }

    if (read_idx >= 0 && (pfds[read_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      const ssize_t n = ::read(read_fd.Get(), rbuf.data(), rbuf.size());
      if (n > 0) {
        const size_t avail = static_cast<size_t>(n);
        if (out_rgb->size() < expected_bytes) {
          const size_t take = std::min(avail, expected_bytes - out_rgb->size());
          out_rgb->insert(out_rgb->end(), rbuf.begin(),
                          rbuf.begin() + static_cast<std::ptrdiff_t>(take));
        }
      } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        read_fd.Reset();
      }
    }
  }

  write_fd.Reset();
  read_fd.Reset();

  int status = 0;
  if (!detail::WaitChildBounded(pid, deadline, timed_out, &status)) {
    return FfmpegDecodeStatus::kFailed;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return FfmpegDecodeStatus::kFailed;
  }
  if (out_rgb->size() != expected_bytes) {
    return FfmpegDecodeStatus::kFailed;
  }
  return FfmpegDecodeStatus::kOk;
}

struct RgbAvg {
  double r = 0.0;
  double g = 0.0;
  double b = 0.0;
};

RgbAvg AverageRgbRect(const std::vector<uint8_t>& rgb, uint32_t width, uint32_t x0, uint32_t y0,
                      uint32_t x1, uint32_t y1) {
  double sum_r = 0.0;
  double sum_g = 0.0;
  double sum_b = 0.0;
  uint64_t count = 0U;
  for (uint32_t y = y0; y < y1; ++y) {
    const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(width) * 3U;
    for (uint32_t x = x0; x < x1; ++x) {
      const size_t off = row_off + static_cast<size_t>(x) * 3U;
      sum_r += static_cast<double>(rgb[off]);
      sum_g += static_cast<double>(rgb[off + 1U]);
      sum_b += static_cast<double>(rgb[off + 2U]);
      ++count;
    }
  }
  if (count == 0U) {
    return {};
  }
  const double denom = static_cast<double>(count);
  return RgbAvg{sum_r / denom, sum_g / denom, sum_b / denom};
}

void RunDeepHardwareEncodeCheck(DoctorReport* report) {
  report->deep_encode_ran = true;
  constexpr uint32_t kWidth = 640U;
  constexpr uint32_t kHeight = 384U;

  media::video::VideoEncoderParams params{};
  params.codec = common::VideoCodecType::kH264;
  params.bit_depth = common::VideoBitDepth::k8Bit;
  params.width = kWidth;
  params.height = kHeight;
  params.fps = 60U;
  params.target_kbps = 10000U;
  params.low_latency = true;
  params.allow_software_fallback = false;

  auto encoder = media::video::CreateBestEncoder(params);
  if (encoder == nullptr) {
    RecordCheck(report,
                DoctorCheck{
                    .id = "deep_video_encode",
                    .category = "video",
                    .status = "error",
                    .summary = "Deep HW encode failed: no active hardware encoder initialized",
                    .detail = "NVENC and VA-API both failed to initialize 640x384 H.264",
                    .remediation = "Verify NVIDIA NVENC or Mesa VA-API drivers and /dev/dri.",
                });
    return;
  }

  const std::string backend_tag(media::video::ToString(encoder->BackendType()));
  const std::string dev_name = encoder->DeviceName();
  if (dev_name.empty()) {
    report->deep_encode_backend = backend_tag;
  } else if (dev_name.rfind(backend_tag, 0U) == 0U) {
    report->deep_encode_backend = dev_name;
  } else {
    report->deep_encode_backend = backend_tag + " (" + dev_name + ")";
  }

  // Build 4-quadrant high-contrast BGRA test pattern (Red / Green / Blue / White).
  std::vector<uint8_t> bgra(static_cast<size_t>(kWidth) * kHeight * 4U);
  for (uint32_t y = 0U; y < kHeight; ++y) {
    for (uint32_t x = 0U; x < kWidth; ++x) {
      uint8_t r = 10U;
      uint8_t g = 10U;
      uint8_t b = 10U;
      if (y < kHeight / 2U && x < kWidth / 2U) {
        r = 240U;  // Top-left: Red
      } else if (y < kHeight / 2U && x >= kWidth / 2U) {
        g = 240U;  // Top-right: Green
      } else if (y >= kHeight / 2U && x < kWidth / 2U) {
        b = 240U;  // Bottom-left: Blue
      } else {
        r = 240U;
        g = 240U;
        b = 240U;  // Bottom-right: White
      }
      const size_t off = (static_cast<size_t>(y) * kWidth + x) * 4U;
      bgra[off + 0U] = b;
      bgra[off + 1U] = g;
      bgra[off + 2U] = r;
      bgra[off + 3U] = 255U;
    }
  }

  media::video::RawVideoSurface surface{};
  surface.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
  surface.plane_data[0] = bgra.data();
  surface.stride[0] = kWidth * 4U;
  surface.width = kWidth;
  surface.height = kHeight;

  // Encode 3 frames: f0 (IDR), f1 (P), f2 (forced mid-stream IDR — validates NV_ENC_PIC_FLAGS!).
  const auto t0 = std::chrono::steady_clock::now();
  surface.frame_index = 0U;
  surface.timestamp_ns = 0;
  const auto f0 = encoder->Encode(surface, /*force_idr=*/true);
  surface.frame_index = 1U;
  surface.timestamp_ns = 16666667;
  const auto f1 = encoder->Encode(surface, /*force_idr=*/false);
  surface.frame_index = 2U;
  surface.timestamp_ns = 33333333;
  const auto f2 = encoder->Encode(surface, /*force_idr=*/true);
  const auto t1 = std::chrono::steady_clock::now();
  encoder->Shutdown();

  report->deep_encode_ms =
      std::chrono::duration<double, std::milli>(t1 - t0).count() / 3.0;

  if (!f0.has_value() || !f1.has_value() || !f2.has_value() || f0->bitstream.empty() ||
      f2->bitstream.empty() || !f0->is_closed_rap || !f2->is_closed_rap) {
    std::ostringstream detail;
    detail << "backend=" << report->deep_encode_backend
           << ", f0_ok=" << f0.has_value()
           << ", f0_rap=" << (f0.has_value() && f0->is_closed_rap)
           << ", f2_ok=" << f2.has_value()
           << ", f2_forced_rap=" << (f2.has_value() && f2->is_closed_rap);
    RecordCheck(report, DoctorCheck{
                            .id = "deep_video_encode",
                            .category = "video",
                            .status = "error",
                            .summary = "Deep HW encode failed closed-RAP / forced-IDR verification",
                            .detail = detail.str(),
                            .remediation = "Inspect GPU encoder driver / NV_ENC_PIC_FLAGS ABI.",
                        });
    return;
  }

  report->deep_encode_ok = true;

  std::vector<uint8_t> rgb;
  const FfmpegDecodeStatus dec_status =
      DecodeH264FrameWithFfmpeg(f2->bitstream, kWidth, kHeight, &rgb);
  if (dec_status == FfmpegDecodeStatus::kNotFound) {
    std::ostringstream detail;
    detail << std::fixed << std::setprecision(2) << report->deep_encode_backend
           << " avg=" << report->deep_encode_ms << " ms/frame, forced-IDR=" << f2->bitstream.size()
           << " B (install ffmpeg for pixel decode verification)";
    RecordCheck(report, DoctorCheck{
                            .id = "deep_video_encode",
                            .category = "video",
                            .status = "warn",
                            .summary = "HW closed-RAP & forced-IDR OK (ffmpeg not installed)",
                            .detail = detail.str(),
                            .remediation =
                                "Install ffmpeg for pixel decode checks: " +
                                FormatPackageInstallHint(report->distro.family, "ffmpeg"),
                        });
    return;
  }
  if (dec_status != FfmpegDecodeStatus::kOk) {
    RecordCheck(report, DoctorCheck{
                            .id = "deep_video_encode",
                            .category = "video",
                            .status = "error",
                            .summary = "ffmpeg failed to decode HW-encoded H.264 bitstream",
                            .detail = "backend=" + report->deep_encode_backend +
                                      ", bytes=" + std::to_string(f2->bitstream.size()),
                            .remediation = "Encoded Annex-B stream is invalid or missing SPS/PPS.",
                        });
    return;
  }

  // Verify interior center of all 4 quadrants (margin 32px avoids chroma subsampling border).
  const RgbAvg tl = AverageRgbRect(rgb, kWidth, 32U, 32U, kWidth / 2U - 32U, kHeight / 2U - 32U);
  const RgbAvg tr =
      AverageRgbRect(rgb, kWidth, kWidth / 2U + 32U, 32U, kWidth - 32U, kHeight / 2U - 32U);
  const RgbAvg bl =
      AverageRgbRect(rgb, kWidth, 32U, kHeight / 2U + 32U, kWidth / 2U - 32U, kHeight - 32U);
  const RgbAvg br = AverageRgbRect(rgb, kWidth, kWidth / 2U + 32U, kHeight / 2U + 32U,
                                   kWidth - 32U, kHeight - 32U);

  const bool colors_ok = (tl.r > 160.0 && tl.g < 80.0 && tl.b < 80.0) &&
                         (tr.g > 160.0 && tr.r < 80.0 && tr.b < 80.0) &&
                         (bl.b > 160.0 && bl.r < 80.0 && bl.g < 80.0) &&
                         (br.r > 160.0 && br.g > 160.0 && br.b > 160.0);

  std::ostringstream detail;
  detail << std::fixed << std::setprecision(2) << report->deep_encode_backend
         << ", avg=" << report->deep_encode_ms << " ms/frame, forced-IDR=" << f2->bitstream.size()
         << " B, decoded RGB TL=(" << static_cast<int>(tl.r) << "," << static_cast<int>(tl.g)
         << "," << static_cast<int>(tl.b) << ") BR=(" << static_cast<int>(br.r) << ","
         << static_cast<int>(br.g) << "," << static_cast<int>(br.b) << ")";

  if (!colors_ok) {
    RecordCheck(report, DoctorCheck{
                            .id = "deep_video_encode",
                            .category = "video",
                            .status = "error",
                            .summary = "Decoded HW video pixels mismatched (black/gray/corrupt)",
                            .detail = detail.str(),
                            .remediation = "Check BGRA->NV12 CSC / NVENC surface upload path.",
                        });
    return;
  }

  report->deep_decode_verified = true;
  RecordCheck(report, DoctorCheck{
                          .id = "deep_video_encode",
                          .category = "video",
                          .status = "ok",
                          .summary = "Live HW encode + forced-IDR + ffmpeg RGB pixel decode PASS",
                          .detail = detail.str(),
                          .remediation = "",
                      });
}

}  // namespace

std::string_view DistroFamilyToString(LinuxDistroFamily family) noexcept {
  switch (family) {
    case LinuxDistroFamily::kDebianUbuntu:
      return "debian/ubuntu";
    case LinuxDistroFamily::kFedoraRhel:
      return "fedora/rhel";
    case LinuxDistroFamily::kArch:
      return "arch";
    case LinuxDistroFamily::kOpenSuse:
      return "opensuse";
    case LinuxDistroFamily::kNixOs:
      return "nixos";
    case LinuxDistroFamily::kAlpine:
      return "alpine";
    case LinuxDistroFamily::kUnknown:
      return "unknown";
  }
  return "unknown";
}

DistroInfo ParseOsReleaseContent(std::string_view content) {
  DistroInfo info{};
  std::string name_fallback;

  size_t pos = 0U;
  while (pos <= content.size()) {
    const size_t nl = content.find('\n', pos);
    const std::string_view raw_line =
        (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
    const std::string_view line = TrimAscii(raw_line);
    if (!line.empty() && line.front() != '#') {
      const size_t eq = line.find('=');
      if (eq != std::string_view::npos && eq > 0U) {
        const std::string_view key = TrimAscii(line.substr(0U, eq));
        const std::string val = UnquoteShellValue(line.substr(eq + 1U));
        if (key == "ID") {
          info.id = ToLowerAscii(val);
        } else if (key == "ID_LIKE") {
          info.id_like = ToLowerAscii(val);
        } else if (key == "PRETTY_NAME") {
          info.pretty_name = val;
        } else if (key == "NAME") {
          name_fallback = val;
        } else if (key == "VERSION_ID") {
          info.version_id = val;
        }
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }

  if (info.pretty_name.empty()) {
    if (!name_fallback.empty()) {
      info.pretty_name =
          info.version_id.empty() ? name_fallback : (name_fallback + " " + info.version_id);
    } else if (!info.id.empty()) {
      info.pretty_name = info.id;
    } else {
      info.pretty_name = "Linux";
    }
  }

  info.family = ClassifyDistroToken(info.id);
  if (info.family == LinuxDistroFamily::kUnknown && !info.id_like.empty()) {
    size_t tpos = 0U;
    while (tpos < info.id_like.size()) {
      while (tpos < info.id_like.size() &&
             std::isspace(static_cast<unsigned char>(info.id_like[tpos])) != 0) {
        ++tpos;
      }
      if (tpos >= info.id_like.size()) {
        break;
      }
      size_t tend = tpos;
      while (tend < info.id_like.size() &&
             std::isspace(static_cast<unsigned char>(info.id_like[tend])) == 0) {
        ++tend;
      }
      const std::string_view tok(info.id_like.data() + tpos, tend - tpos);
      const LinuxDistroFamily matched = ClassifyDistroToken(tok);
      if (matched != LinuxDistroFamily::kUnknown) {
        info.family = matched;
        break;
      }
      tpos = tend;
    }
  }

  return info;
}

std::string FormatPackageInstallHint(LinuxDistroFamily family, std::string_view logical_pkg) {
  auto format_cmd = [&](std::string_view apt_pkgs, std::string_view dnf_pkgs,
                        std::string_view pacman_pkgs, std::string_view zypper_pkgs,
                        std::string_view nix_hint, std::string_view apk_pkgs,
                        std::string_view fallback) -> std::string {
    switch (family) {
      case LinuxDistroFamily::kDebianUbuntu:
        return "sudo apt install " + std::string(apt_pkgs);
      case LinuxDistroFamily::kFedoraRhel:
        return "sudo dnf install " + std::string(dnf_pkgs);
      case LinuxDistroFamily::kArch:
        return "sudo pacman -S " + std::string(pacman_pkgs);
      case LinuxDistroFamily::kOpenSuse:
        return "sudo zypper install " + std::string(zypper_pkgs);
      case LinuxDistroFamily::kNixOs:
        return std::string(nix_hint);
      case LinuxDistroFamily::kAlpine:
        return "sudo apk add " + std::string(apk_pkgs);
      case LinuxDistroFamily::kUnknown:
        return std::string(fallback);
    }
    return std::string(fallback);
  };

  if (logical_pkg == "pipewire") {
    return format_cmd("pipewire wireplumber", "pipewire wireplumber", "pipewire wireplumber",
                      "pipewire wireplumber",
                      "Enable services.pipewire = { enable = true; wireplumber.enable = true; }; "
                      "in configuration.nix",
                      "pipewire wireplumber",
                      "Install pipewire and wireplumber via your distribution package manager");
  }
  if (logical_pkg == "xdg-portal-gnome") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-gnome",
                      "xdg-desktop-portal xdg-desktop-portal-gnome",
                      "xdg-desktop-portal xdg-desktop-portal-gnome",
                      "xdg-desktop-portal xdg-desktop-portal-gnome",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.xdg-desktop-portal-gnome ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-gnome",
                      "Install xdg-desktop-portal and xdg-desktop-portal-gnome");
  }
  if (logical_pkg == "xdg-portal-kde") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-kde",
                      "xdg-desktop-portal xdg-desktop-portal-kde",
                      "xdg-desktop-portal xdg-desktop-portal-kde",
                      "xdg-desktop-portal xdg-desktop-portal-kde",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.kdePackages.xdg-desktop-portal-kde ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-kde",
                      "Install xdg-desktop-portal and xdg-desktop-portal-kde");
  }
  if (logical_pkg == "xdg-portal-hyprland") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-hyprland",
                      "xdg-desktop-portal xdg-desktop-portal-hyprland",
                      "xdg-desktop-portal xdg-desktop-portal-hyprland",
                      "xdg-desktop-portal xdg-desktop-portal-hyprland",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.xdg-desktop-portal-hyprland ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-hyprland",
                      "Install xdg-desktop-portal and xdg-desktop-portal-hyprland");
  }
  if (logical_pkg == "xdg-portal-wlr") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-wlr",
                      "xdg-desktop-portal xdg-desktop-portal-wlr",
                      "xdg-desktop-portal xdg-desktop-portal-wlr",
                      "xdg-desktop-portal xdg-desktop-portal-wlr",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.xdg-desktop-portal-wlr ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-wlr",
                      "Install xdg-desktop-portal and xdg-desktop-portal-wlr");
  }
  if (logical_pkg == "xdg-portal-cosmic") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-cosmic",
                      "xdg-desktop-portal xdg-desktop-portal-cosmic",
                      "xdg-desktop-portal xdg-desktop-portal-cosmic",
                      "xdg-desktop-portal xdg-desktop-portal-cosmic",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.xdg-desktop-portal-cosmic ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-cosmic",
                      "Install xdg-desktop-portal and xdg-desktop-portal-cosmic");
  }
  if (logical_pkg == "xdg-portal-gtk") {
    return format_cmd("xdg-desktop-portal xdg-desktop-portal-gtk",
                      "xdg-desktop-portal xdg-desktop-portal-gtk",
                      "xdg-desktop-portal xdg-desktop-portal-gtk",
                      "xdg-desktop-portal xdg-desktop-portal-gtk",
                      "Enable xdg.portal = { enable = true; extraPortals = [ "
                      "pkgs.xdg-desktop-portal-gtk ]; }; in configuration.nix",
                      "xdg-desktop-portal xdg-desktop-portal-gtk",
                      "Install xdg-desktop-portal and a desktop portal backend");
  }
  if (logical_pkg == "wl-clipboard") {
    return format_cmd("wl-clipboard", "wl-clipboard", "wl-clipboard", "wl-clipboard",
                      "Add pkgs.wl-clipboard to environment.systemPackages in configuration.nix",
                      "wl-clipboard",
                      "Install wl-clipboard via your distribution package manager");
  }
  if (logical_pkg == "xclip") {
    return format_cmd("xclip", "xclip", "xclip", "xclip",
                      "Add pkgs.xclip to environment.systemPackages in configuration.nix",
                      "xclip", "Install xclip via your distribution package manager");
  }
  if (logical_pkg == "libva") {
    return format_cmd("mesa-va-drivers libva2", "mesa-va-drivers libva",
                      "libva-mesa-driver libva", "Mesa-libva libva2",
                      "Enable hardware.graphics.enable = true; (with VA-API drivers) in "
                      "configuration.nix",
                      "mesa-va-gallium libva",
                      "Install Mesa VA-API / Intel media-driver and libva");
  }
  if (logical_pkg == "libusb") {
    return format_cmd("libusb-1.0-0", "libusb1", "libusb", "libusb-1_0-0",
                      "Add pkgs.libusb1 to environment.systemPackages in configuration.nix",
                      "libusb", "Install libusb-1.0 via your distribution package manager");
  }
  if (logical_pkg == "avahi") {
    return format_cmd("avahi-daemon", "avahi", "avahi", "avahi",
                      "Enable services.avahi.enable = true; in configuration.nix", "avahi",
                      "Install avahi-daemon via your distribution package manager");
  }
  if (logical_pkg == "ffmpeg") {
    return format_cmd("ffmpeg", "ffmpeg-free", "ffmpeg", "ffmpeg",
                      "Add pkgs.ffmpeg to environment.systemPackages in configuration.nix",
                      "ffmpeg", "Install ffmpeg via your distribution package manager");
  }

  const std::string pkg(logical_pkg);
  return format_cmd(pkg, pkg, pkg, pkg,
                    "Add pkgs." + pkg + " to environment.systemPackages in configuration.nix",
                    pkg, "Install " + pkg + " via your distribution package manager");
}

bool ParseUfwEnabledConfig(std::string_view ufw_conf_content) {
  size_t pos = 0U;
  while (pos <= ufw_conf_content.size()) {
    const size_t nl = ufw_conf_content.find('\n', pos);
    const std::string_view raw_line = (nl == std::string_view::npos)
                                          ? ufw_conf_content.substr(pos)
                                          : ufw_conf_content.substr(pos, nl - pos);
    const std::string_view line = TrimAscii(raw_line);
    if (!line.empty() && line.front() != '#') {
      const size_t eq = line.find('=');
      if (eq != std::string_view::npos && eq > 0U) {
        const std::string key = ToLowerAscii(TrimAscii(line.substr(0U, eq)));
        if (key == "enabled") {
          const std::string val = ToLowerAscii(UnquoteShellValue(line.substr(eq + 1U)));
          return val == "yes" || val == "true" || val == "1";
        }
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return false;
}

bool ParseUfwRulesAllowDiscovery(std::string_view ufw_rules_content) {
  size_t pos = 0U;
  while (pos <= ufw_rules_content.size()) {
    const size_t nl = ufw_rules_content.find('\n', pos);
    const std::string_view raw_line = (nl == std::string_view::npos)
                                          ? ufw_rules_content.substr(pos)
                                          : ufw_rules_content.substr(pos, nl - pos);
    const std::string lower = ToLowerAscii(TrimAscii(raw_line));
    if (lower.find("61537") != std::string::npos) {
      const bool has_udp_or_any =
          lower.find("udp") != std::string::npos || lower.find("allow any") != std::string::npos;
      const bool is_allow = lower.find("accept") != std::string::npos ||
                            lower.find("allow ") != std::string::npos;
      const bool is_deny = lower.find("drop") != std::string::npos ||
                           lower.find("reject") != std::string::npos ||
                           lower.find("deny ") != std::string::npos;
      if (has_udp_or_any && is_allow && !is_deny) {
        return true;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  return false;
}

bool FirewalldPortsAllowDiscovery(std::string_view firewalld_ports_output) {
  constexpr uint32_t kDiscoveryPort = 61537U;
  size_t pos = 0U;
  while (pos < firewalld_ports_output.size()) {
    while (pos < firewalld_ports_output.size() &&
           std::isspace(static_cast<unsigned char>(firewalld_ports_output[pos])) != 0) {
      ++pos;
    }
    if (pos >= firewalld_ports_output.size()) {
      break;
    }
    size_t end = pos;
    while (end < firewalld_ports_output.size() &&
           std::isspace(static_cast<unsigned char>(firewalld_ports_output[end])) == 0) {
      ++end;
    }
    const std::string tok = ToLowerAscii(firewalld_ports_output.substr(pos, end - pos));
    pos = end;

    const size_t slash = tok.find('/');
    if (slash == std::string::npos || tok.substr(slash + 1U) != "udp") {
      continue;
    }
    const std::string_view port_spec(tok.data(), slash);
    const size_t dash = port_spec.find('-');
    if (dash == std::string_view::npos) {
      uint32_t port = 0U;
      if (ParsePortNumber(port_spec, &port) && port == kDiscoveryPort) {
        return true;
      }
    } else {
      uint32_t lo = 0U;
      uint32_t hi = 0U;
      if (ParsePortNumber(port_spec.substr(0U, dash), &lo) &&
          ParsePortNumber(port_spec.substr(dash + 1U), &hi) && lo <= kDiscoveryPort &&
          kDiscoveryPort <= hi) {
        return true;
      }
    }
  }
  return false;
}

ExpectedPortalBackend SelectExpectedPortalBackend(std::string_view xdg_current_desktop) {
  const std::string lower = ToLowerAscii(xdg_current_desktop);
  size_t pos = 0U;
  while (pos <= lower.size()) {
    const size_t colon = lower.find(':', pos);
    const std::string_view tok = TrimAscii(
        (colon == std::string::npos) ? std::string_view(lower).substr(pos)
                                     : std::string_view(lower).substr(pos, colon - pos));
    if (tok == "cosmic") {
      return ExpectedPortalBackend{
          .backend_name = "cosmic",
          .portal_file = "cosmic.portal",
          .logical_pkg = "xdg-portal-cosmic",
      };
    }
    if (tok == "hyprland") {
      return ExpectedPortalBackend{
          .backend_name = "hyprland",
          .portal_file = "hyprland.portal",
          .logical_pkg = "xdg-portal-hyprland",
      };
    }
    if (tok == "kde" || tok == "plasma") {
      return ExpectedPortalBackend{
          .backend_name = "kde",
          .portal_file = "kde.portal",
          .logical_pkg = "xdg-portal-kde",
      };
    }
    if (tok == "gnome" || tok == "ubuntu" || tok == "gnome-classic" || tok == "budgie" ||
        tok == "pantheon") {
      return ExpectedPortalBackend{
          .backend_name = "gnome",
          .portal_file = "gnome.portal",
          .logical_pkg = "xdg-portal-gnome",
      };
    }
    if (tok == "sway" || tok == "wlroots" || tok == "river" || tok == "wayfire" ||
        tok == "labwc" || tok == "niri" || tok == "dwl") {
      return ExpectedPortalBackend{
          .backend_name = "wlr",
          .portal_file = "wlr.portal",
          .logical_pkg = "xdg-portal-wlr",
      };
    }
    if (colon == std::string::npos) {
      break;
    }
    pos = colon + 1U;
  }
  return ExpectedPortalBackend{
      .backend_name = "gtk",
      .portal_file = "gtk.portal",
      .logical_pkg = "xdg-portal-gtk",
  };
}

bool HasInstalledPortalBackend(std::string_view portal_filename,
                               const std::vector<std::filesystem::path>& search_dirs) {
  if (portal_filename.empty()) {
    return false;
  }
  std::error_code ec;
  for (const auto& dir : search_dirs) {
    const std::filesystem::path candidate = dir / std::string(portal_filename);
    if (std::filesystem::is_regular_file(candidate, ec)) {
      return true;
    }
    ec.clear();
  }
  return false;
}

DoctorReport RunDoctor(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  DoctorReport report{};
  const BuildFeatures features = GetCompiledBuildFeatures();
  report.cli_version = features.version;
  report.protocol_target = std::string(kProtocolTarget);

  // 1. OS, Distro, Kernel, and Desktop Session
  report.os_name = capture::SystemInfo::GetOsName();
  report.os_version = capture::SystemInfo::GetOsVersion();
  {
    std::string os_rel = ReadSmallTextFile("/etc/os-release");
    if (os_rel.empty()) {
      os_rel = ReadSmallTextFile("/usr/lib/os-release");
    }
    report.distro = ParseOsReleaseContent(os_rel);
  }
  utsname uts{};
  if (::uname(&uts) == 0) {
    report.kernel_release = uts.release;
    report.architecture = uts.machine;
  }
  report.session_type = ReadEnvOrEmpty("XDG_SESSION_TYPE");
  if (report.session_type.empty()) {
    if (!ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
      report.session_type = "wayland";
    } else if (!ReadEnvOrEmpty("DISPLAY").empty()) {
      report.session_type = "x11";
    } else {
      report.session_type = "headless";
    }
  }
  report.desktop_env = ReadEnvOrEmpty("XDG_CURRENT_DESKTOP");

  RecordCheck(
      &report,
      DoctorCheck{
          .id = "linux_distro",
          .category = "system",
          .status = "ok",
          .summary = report.distro.pretty_name + " [" +
                     std::string(DistroFamilyToString(report.distro.family)) + "]",
          .detail = "kernel=" + report.kernel_release + ", session=" + report.session_type +
                    (report.desktop_env.empty() ? "" : ", desktop=" + report.desktop_env),
          .remediation = "",
      });

  RecordCheck(
      &report,
      DoctorCheck{
          .id = "os_session",
          .category = "system",
          .status = "ok",
          .summary = report.os_name + " (" + report.kernel_release + ", " + report.session_type +
                     ")",
          .detail = "arch=" + report.architecture +
                    (report.desktop_env.empty() ? "" : ", desktop=" + report.desktop_env),
          .remediation = "",
      });

  // 2. GPUs & Live GPU Monitor
  report.gpus = capture::SystemInfo::GetGpus();
  report.gpu_driver_version = capture::SystemInfo::GetGpuDriverVersion();
  if (!opts.skip_hw_probe) {
    auto monitor = capture::CreateBestGpuMonitorBackend();
    if (monitor != nullptr) {
      report.gpu_monitor_backend = std::string(monitor->Name());
      if (monitor->Initialize()) {
        const auto sample = monitor->QueryMetrics();
        report.gpu_metrics_valid = sample.valid;
        report.gpu_percent_3d = sample.percent_3d;
        report.gpu_percent_encode = sample.percent_encode;
        report.gpu_percent_memory = sample.percent_memory;
        if (report.gpu_driver_version.empty() && !sample.driver_version.empty()) {
          report.gpu_driver_version = sample.driver_version;
        }
        monitor->Shutdown();
      }
    }
  }

  if (!report.gpus.empty()) {
    std::ostringstream detail;
    detail << "driver=" << (report.gpu_driver_version.empty() ? "unknown"
                                                              : report.gpu_driver_version);
    if (report.gpu_metrics_valid) {
      detail << ", monitor=" << report.gpu_monitor_backend
             << " (3d=" << static_cast<int>(report.gpu_percent_3d)
             << "%, enc=" << static_cast<int>(report.gpu_percent_encode)
             << "%, mem=" << static_cast<int>(report.gpu_percent_memory) << "%)";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "gpu",
                             .category = "gpu",
                             .status = "ok",
                             .summary = std::to_string(report.gpus.size()) + " GPU(s): " +
                                        report.gpus.front(),
                             .detail = detail.str(),
                             .remediation = "",
                         });
  } else {
    RecordCheck(&report,
                DoctorCheck{
                    .id = "gpu",
                    .category = "gpu",
                    .status = "warn",
                    .summary = "No GPU detected via DRM/NVML",
                    .detail = "Hardware encoding unavailable without GPU access",
                    .remediation = "Verify GPU kernel drivers and /dev/dri permissions.",
                });
  }

  // 3. Hardware Video Encoders (report scaffolded VulkanVideo honestly!)
  bool any_hw_h264 = false;
  bool any_hw_hevc = false;
  bool any_hw_hevc10 = false;
  bool any_hw_av1 = false;
  if (!opts.skip_hw_probe) {
    const auto probed = media::video::ProbeSystemEncoders();
    for (const auto& cap : probed) {
      DoctorEncoderEntry entry{};
      entry.render_node = cap.render_node;
      entry.gpu_name = cap.gpu_name;
      entry.driver_name = cap.driver_name;
      entry.backend = std::string(media::video::ToString(cap.backend));
      if (cap.backend == media::video::EncoderBackendType::kNvenc ||
          cap.backend == media::video::EncoderBackendType::kVaapi) {
        entry.implemented = true;
        entry.status = "active";
        entry.h264 = cap.supports_h264;
        entry.hevc_8bit = cap.supports_hevc_8bit;
        entry.hevc_10bit = cap.supports_hevc_10bit;
        entry.av1 = cap.supports_av1;
        any_hw_h264 = any_hw_h264 || entry.h264;
        any_hw_hevc = any_hw_hevc || entry.hevc_8bit;
        any_hw_hevc10 = any_hw_hevc10 || entry.hevc_10bit;
        any_hw_av1 = any_hw_av1 || entry.av1;
        if (entry.hevc_10bit) {
          report.hdr10_hevc10_backends.push_back(entry.backend + " (" + entry.gpu_name + ")");
        }
        if (entry.av1) {
          report.av1_backends.push_back(entry.backend + " (" + entry.gpu_name + ")");
        }
      } else if (cap.backend == media::video::EncoderBackendType::kVulkanVideo) {
        entry.implemented = false;
        entry.status = "scaffold (not enabled)";
      } else {
        entry.implemented = false;
        entry.status = "stub (test only)";
      }
      report.encoders.push_back(std::move(entry));
    }
  }
  {
    std::ostringstream summary;
    summary << "Active HW codecs: H.264=" << (any_hw_h264 ? "yes" : "no")
            << ", HEVC=" << (any_hw_hevc ? "yes" : "no")
            << ", HEVC-10=" << (any_hw_hevc10 ? "yes" : "no")
            << ", AV1=" << (any_hw_av1 ? "yes" : "no");
    RecordCheck(
        &report,
        DoctorCheck{
            .id = "video_encoders",
            .category = "video",
            .status = (any_hw_h264 || any_hw_hevc || opts.skip_hw_probe) ? "ok" : "warn",
            .summary = opts.skip_hw_probe ? "Hardware encoder probe skipped" : summary.str(),
            .detail = std::to_string(report.encoders.size()) + " encoder backend entry(ies) probed",
            .remediation = (any_hw_h264 || any_hw_hevc || opts.skip_hw_probe)
                               ? ""
                               : ("Install NVIDIA NVENC driver or Mesa VA-API (" +
                                  FormatPackageInstallHint(report.distro.family, "libva") + ")."),
        });
  }

  report.hw_hdr10_hevc10_available = any_hw_hevc10;
  report.hw_av1_available = any_hw_av1;
  {
    std::ostringstream detail;
    if (!report.hdr10_hevc10_backends.empty()) {
      detail << "HEVC-10: " << JoinStrings(report.hdr10_hevc10_backends, ", ");
    }
    if (!report.av1_backends.empty()) {
      if (!detail.str().empty()) {
        detail << "; ";
      }
      detail << "AV1: " << JoinStrings(report.av1_backends, ", ");
    }
    if (detail.str().empty()) {
      detail << (opts.skip_hw_probe ? "Skipped via --skip-hw-probe"
                                    : "8-bit H.264/HEVC SDR remains available");
    }
    RecordCheck(
        &report,
        DoctorCheck{
            .id = "hdr10_av1_codecs",
            .category = "video",
            .status = (any_hw_hevc10 || any_hw_av1 || opts.skip_hw_probe) ? "ok" : "warn",
            .summary = opts.skip_hw_probe
                           ? "HDR10 HEVC Main10 & AV1 hardware probe skipped"
                           : (std::string("HDR10 HEVC Main10=") + (any_hw_hevc10 ? "yes" : "no") +
                              ", AV1=" + (any_hw_av1 ? "yes" : "no")),
            .detail = detail.str(),
            .remediation =
                (any_hw_hevc10 || any_hw_av1 || opts.skip_hw_probe)
                    ? ""
                    : "HDR10 (HEVC Main10) requires Pascal+/Mesa VA-API 10-bit; AV1 requires "
                      "RTX 40+/RDNA3+/Arc GPU drivers.",
        });
  }

  // Optional --deep live hardware encode + ffmpeg RGB pixel-decode round-trip check
  if (opts.deep && !opts.skip_hw_probe) {
    RunDeepHardwareEncodeCheck(&report);
  }

  // 4. PipeWire Audio Daemon
  report.pipewire_compiled = media::audio::PipeWireAudioBackend::IsCompiledWithPipeWire();
  if (report.pipewire_compiled && !opts.skip_hw_probe) {
    media::audio::PipeWireBackendOptions pw_opts{};
    pw_opts.allow_default_switching = false;
    pw_opts.connect_timeout_ms = 500U;
    media::audio::PipeWireAudioBackend pw(pw_opts);
    const common::Result init_res = pw.Initialize();
    if (init_res.ok()) {
      report.pipewire_available = true;
      const auto speakers = pw.GetSpeakers();
      const auto mics = pw.GetMicrophones();
      report.pipewire_speakers = static_cast<uint32_t>(speakers.size());
      report.pipewire_microphones = static_cast<uint32_t>(mics.size());
      report.default_speaker_id = pw.GetDefaultSpeakerId();
      report.default_mic_id = pw.GetDefaultMicrophoneId();
      pw.Shutdown();
    }
  }
  RecordCheck(
      &report,
      DoctorCheck{
          .id = "pipewire",
          .category = "audio",
          .status = report.pipewire_available ? "ok" : "warn",
          .summary = report.pipewire_available
                         ? ("PipeWire online (" + std::to_string(report.pipewire_speakers) +
                            " sink(s), " + std::to_string(report.pipewire_microphones) +
                            " source(s))")
                         : (report.pipewire_compiled ? "PipeWire daemon unreachable"
                                                     : "Built without libpipewire-0.3"),
          .detail = report.default_speaker_id.empty()
                        ? ""
                        : ("default_sink=" + report.default_speaker_id),
          .remediation = report.pipewire_available
                             ? ""
                             : ("Ensure PipeWire is installed (" +
                                FormatPackageInstallHint(report.distro.family, "pipewire") +
                                ") and running: systemctl --user start pipewire wireplumber"),
      });

  // 5. Device ACLs (/dev/uinput and /dev/dri/*)
  int uinput_errno = 0;
  if (::access("/dev/uinput", R_OK | W_OK) == 0) {
    report.uinput_rw = true;
    report.uinput_status = "ok";
  } else {
    uinput_errno = errno;
    report.uinput_rw = false;
    if (uinput_errno == ENOENT) {
      report.uinput_status = "missing";
    } else if (uinput_errno == EACCES || uinput_errno == EPERM) {
      report.uinput_status = "permission_denied";
    } else {
      report.uinput_status = "error";
    }
  }
  {
    std::error_code ec;
    const std::filesystem::path dri_dir("/dev/dri");
    if (std::filesystem::exists(dri_dir, ec)) {
      for (const auto& entry : std::filesystem::directory_iterator(dri_dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("renderD", 0U) != 0U && name.rfind("card", 0U) != 0U) {
          continue;
        }
        const std::string dev = entry.path().string();
        if (::access(dev.c_str(), R_OK | W_OK) == 0) {
          report.dri_nodes_rw.push_back(dev);
        } else {
          report.dri_nodes_denied.push_back(dev);
        }
      }
      std::sort(report.dri_nodes_rw.begin(), report.dri_nodes_rw.end());
      std::sort(report.dri_nodes_denied.begin(), report.dri_nodes_denied.end());
    }
  }
  {
    std::string uinput_summary = "/dev/uinput readable & writable";
    std::string uinput_detail =
        "Required for Wayland/X11 uinput virtual keyboard & pointer injection";
    std::string uinput_fix;
    if (!report.uinput_rw) {
      if (uinput_errno == ENOENT) {
        uinput_summary = "/dev/uinput missing (uinput kernel module not loaded)";
        uinput_detail =
            "Kernel module 'uinput' is not loaded; required for virtual keyboard & pointer";
        uinput_fix =
            "Run 'sudo modprobe uinput' and install /usr/lib/modules-load.d/openpico-uinput.conf "
            "to load automatically at boot.";
      } else if (uinput_errno == EACCES || uinput_errno == EPERM) {
        uinput_summary = "/dev/uinput permission denied for current user";
        uinput_detail =
            "Node exists without rw ACL; check udev uaccess session ACL or 'input' group";
        uinput_fix =
            "Install 99-pico-vr.rules and reload udev ('sudo udevadm control --reload-rules && "
            "sudo udevadm trigger --subsystem-match=misc') or check uaccess/input group.";
      } else {
        uinput_summary = "/dev/uinput not writable (" + std::string(std::strerror(uinput_errno)) +
                         ")";
        uinput_fix =
            "Load uinput ('sudo modprobe uinput') and install 99-pico-vr.rules for /dev/uinput.";
      }
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "uinput_acl",
                             .category = "input",
                             .status = report.uinput_rw ? "ok" : "warn",
                             .summary = std::move(uinput_summary),
                             .detail = std::move(uinput_detail),
                             .remediation = std::move(uinput_fix),
                         });
  }
  RecordCheck(&report,
              DoctorCheck{
                  .id = "dri_acl",
                  .category = "gpu",
                  .status = !report.dri_nodes_rw.empty() ? "ok" : "warn",
                  .summary = std::to_string(report.dri_nodes_rw.size()) +
                             " /dev/dri node(s) rw-accessible",
                  .detail = report.dri_nodes_denied.empty()
                                ? ""
                                : (std::to_string(report.dri_nodes_denied.size()) +
                                   " node(s) denied"),
                  .remediation = !report.dri_nodes_rw.empty()
                                     ? ""
                                     : "Add user to 'render' and 'video' groups.",
              });

  // 6. USB Transport (libusb-1.0.so.0 runtime dlopen + 99-pico-vr.rules)
  base::LibusbDynamicLoader usb_loader;
  report.libusb_loaded = usb_loader.Load("libusb-1.0.so.0");
  {
    std::vector<std::filesystem::path> rule_candidates;
    if (!runtime.udev_rules_override.empty()) {
      rule_candidates.emplace_back(runtime.udev_rules_override);
    } else {
      rule_candidates.emplace_back("/etc/udev/rules.d/99-pico-vr.rules");
      rule_candidates.emplace_back("/usr/lib/udev/rules.d/99-pico-vr.rules");
      rule_candidates.emplace_back("/lib/udev/rules.d/99-pico-vr.rules");
    }
    std::error_code ec;
    for (const auto& cand : rule_candidates) {
      if (std::filesystem::is_regular_file(cand, ec)) {
        report.udev_rules_installed = true;
        report.udev_rules_path = cand.string();
        report.udev_rules_matched_count = CountMatchedUdevRules(cand);
        break;
      }
    }
  }
  RecordCheck(
      &report,
      DoctorCheck{
          .id = "usb_transport",
          .category = "usb",
          .status = (report.libusb_loaded && report.udev_rules_installed &&
                     report.udev_rules_matched_count ==
                         base::kDefaultUsbDeviceDescriptorInfoList.size())
                        ? "ok"
                        : "warn",
          .summary = std::string("libusb-1.0=") + (report.libusb_loaded ? "loaded" : "missing") +
                     ", udev_rules=" +
                     (report.udev_rules_installed
                          ? (std::to_string(report.udev_rules_matched_count) + "/30 VID:PIDs")
                          : "not installed"),
          .detail = report.udev_rules_path,
          .remediation =
              (report.libusb_loaded && report.udev_rules_installed &&
               report.udev_rules_matched_count == base::kDefaultUsbDeviceDescriptorInfoList.size())
                  ? ""
                  : ("Install libusb (" + FormatPackageInstallHint(report.distro.family, "libusb") +
                     ") and run packaging/scripts/install-system-integration.sh for "
                     "99-pico-vr.rules."),
      });

  // 7. Network Interfaces & VPN/TUN Broadcast-Hijack Check
  const auto phys_ifaces = base::GetLocalInterfaces(/*include_virtual=*/false);
  const auto all_ifaces = base::GetLocalInterfaces(/*include_virtual=*/true);
  report.directed_broadcast_addresses = base::GetLocalBroadcastAddresses(/*include_virtual=*/false);
  for (const auto& iface : phys_ifaces) {
    report.network_interfaces.push_back(DoctorNetworkInterface{
        .name = iface.name,
        .ipv4 = iface.ipv4,
        .wireless = iface.is_wireless,
        .default_route = iface.is_default_route,
    });
  }
  RecordCheck(&report,
              DoctorCheck{
                  .id = "network",
                  .category = "network",
                  .status = !report.network_interfaces.empty() ? "ok" : "warn",
                  .summary = !report.network_interfaces.empty()
                                 ? (std::to_string(report.network_interfaces.size()) +
                                    " active LAN IPv4 interface(s): " +
                                    report.network_interfaces.front().name + " (" +
                                    report.network_interfaces.front().ipv4 + ")")
                                 : "No active physical IPv4 interface detected",
                  .detail = "Excludes loopback, TUN VPNs, and Docker/LXC bridges",
                  .remediation = !report.network_interfaces.empty()
                                     ? ""
                                     : "Connect to Wi-Fi/Ethernet for wireless HMD discovery.",
              });

  {
    report.broadcast_route_source_ip = ProbeBroadcastRouteSourceIp();
    for (const auto& iface : all_ifaces) {
      if (!report.broadcast_route_source_ip.empty() &&
          iface.ipv4 == report.broadcast_route_source_ip) {
        report.broadcast_route_interface = iface.name;
        break;
      }
    }
    if (report.broadcast_route_interface.empty()) {
      report.broadcast_route_interface = ReadProcDefaultRouteInterface();
    }

    auto is_physical = [&phys_ifaces](std::string_view name) {
      for (const auto& p : phys_ifaces) {
        if (p.name == name) {
          return true;
        }
      }
      return false;
    };
    const bool route_is_virtual = !report.broadcast_route_interface.empty() &&
                                  !is_physical(report.broadcast_route_interface);
    report.vpn_broadcast_hijacked = route_is_virtual;

    const std::string bcast_list = report.directed_broadcast_addresses.empty()
                                       ? "(none)"
                                       : JoinStrings(report.directed_broadcast_addresses, ", ");
    if (route_is_virtual) {
      RecordCheck(
          &report,
          DoctorCheck{
              .id = "vpn_route",
              .category = "network",
              .status = "warn",
              .summary = "255.255.255.255 routes via VPN/virtual interface '" +
                         report.broadcast_route_interface + "'" +
                         (report.broadcast_route_source_ip.empty()
                              ? ""
                              : (" (" + report.broadcast_route_source_ip + ")")),
              .detail = "Directed subnet broadcast targets active: " + bcast_list +
                        " (bypasses TUN for LAN UDP 61537 discovery)",
              .remediation = "If HMD discovery fails, bypass LAN subnets & UDP 61537 in your VPN.",
          });
    } else {
      RecordCheck(
          &report,
          DoctorCheck{
              .id = "vpn_route",
              .category = "network",
              .status = "ok",
              .summary = report.broadcast_route_interface.empty()
                             ? "No VPN/TUN broadcast hijack detected"
                             : ("UDP broadcast routes via physical interface '" +
                                report.broadcast_route_interface + "'"),
              .detail = "Directed subnet broadcast targets: " + bcast_list,
              .remediation = "",
          });
    }
  }

  // 7b. Host Firewall Diagnostics (firewalld / ufw, non-invasive, zero sudo, <= 1000 ms)
  {
    const uint32_t fw_timeout_ms =
        (runtime.subprocess_timeout_ms_override > 0U)
            ? std::min<uint32_t>(runtime.subprocess_timeout_ms_override, 1000U)
            : 800U;
    bool handled_fw = false;

    const std::string fw_cmd = FindExecutableInPath("firewall-cmd");
    if (!fw_cmd.empty()) {
      std::string state_out;
      int state_exit = -1;
      if (RunSubprocessStdoutBounded(fw_cmd, {"--state"}, fw_timeout_ms, &state_out, &state_exit) &&
          state_exit == 0 && ToLowerAscii(TrimAscii(state_out)) == "running") {
        handled_fw = true;
        report.firewall_backend = "firewalld";
        report.firewall_active = true;
        std::string ports_out;
        int ports_exit = -1;
        const bool ports_ok = RunSubprocessStdoutBounded(fw_cmd, {"--list-ports"}, fw_timeout_ms,
                                                         &ports_out, &ports_exit) &&
                              ports_exit == 0 && FirewalldPortsAllowDiscovery(ports_out);
        report.firewall_discovery_allowed = ports_ok;
        RecordCheck(
            &report,
            DoctorCheck{
                .id = "firewall",
                .category = "network",
                .status = ports_ok ? "ok" : "warn",
                .summary = ports_ok
                               ? "firewalld running and allows UDP 61537 discovery"
                               : "firewalld active without 61537/udp rule (may block Wi-Fi HMD)",
                .detail = "PICO wireless discovery uses UDP 61537 plus ephemeral TCP/UDP ports",
                .remediation =
                    ports_ok
                        ? ""
                        : "sudo firewall-cmd --add-port=61537/udp --permanent && "
                          "sudo firewall-cmd --reload",
            });
      }
    }

    if (!handled_fw) {
      const std::string ufw_conf = ReadSmallTextFile("/etc/ufw/ufw.conf");
      if (ParseUfwEnabledConfig(ufw_conf)) {
        handled_fw = true;
        report.firewall_backend = "ufw";
        report.firewall_active = true;
        const std::string ufw_rules = ReadSmallTextFile("/etc/ufw/user.rules");
        const bool rules_allow = !ufw_rules.empty() && ParseUfwRulesAllowDiscovery(ufw_rules);
        report.firewall_discovery_allowed = rules_allow;
        RecordCheck(
            &report,
            DoctorCheck{
                .id = "firewall",
                .category = "network",
                .status = rules_allow ? "ok" : "warn",
                .summary = rules_allow
                               ? "ufw enabled and allows UDP 61537 discovery"
                               : "ufw enabled in /etc/ufw/ufw.conf (verify UDP 61537 + LAN ports)",
                .detail = ufw_rules.empty()
                              ? "/etc/ufw/user.rules requires root to inspect; verify rules allow "
                                "UDP 61537 and LAN streaming"
                              : "UDP 61537 allow rule not detected in /etc/ufw/user.rules",
                .remediation = rules_allow
                                   ? ""
                                   : "sudo ufw allow 61537/udp (and allow your LAN subnet for "
                                     "TCP/UDP streaming ports)",
            });
      }
    }

    if (!handled_fw) {
      report.firewall_backend = "none";
      report.firewall_active = false;
      report.firewall_discovery_allowed = true;
      RecordCheck(&report, DoctorCheck{
                               .id = "firewall",
                               .category = "network",
                               .status = "ok",
                               .summary = "No blocking ufw/firewalld detected",
                               .detail = "LAN discovery uses UDP 61537 plus ephemeral streaming "
                                         "ports",
                               .remediation = "",
                           });
    }
  }

  // 8. Wayland XDG Desktop Portal Backend Check
  if (report.session_type == "wayland" || !ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
    const bool has_dbus = !ReadEnvOrEmpty("DBUS_SESSION_BUS_ADDRESS").empty();
    const ExpectedPortalBackend expected = SelectExpectedPortalBackend(report.desktop_env);
    report.expected_portal_backend = expected.portal_file;
    const auto portal_dirs = DefaultPortalSearchDirs();
    bool portal_found = HasInstalledPortalBackend(expected.portal_file, portal_dirs);
    std::string matched_portal = expected.portal_file;
    if (!portal_found && expected.backend_name == "gtk") {
      for (const std::string_view fallback_portal :
           {"gnome.portal", "kde.portal", "hyprland.portal", "wlr.portal", "cosmic.portal"}) {
        if (HasInstalledPortalBackend(fallback_portal, portal_dirs)) {
          portal_found = true;
          matched_portal = std::string(fallback_portal);
          break;
        }
      }
    }
    report.portal_backend_installed = portal_found;

    if (!has_dbus) {
      RecordCheck(&report,
                  DoctorCheck{
                      .id = "xdg_portal",
                      .category = "capture",
                      .status = "warn",
                      .summary = "DBUS_SESSION_BUS_ADDRESS unset in Wayland session",
                      .detail = "Expected portal backend=" + expected.portal_file +
                                " (installed=" + (portal_found ? "yes" : "no") + ")",
                      .remediation = "Run inside a standard graphical user session with "
                                     "xdg-desktop-portal running.",
                  });
    } else if (!portal_found) {
      RecordCheck(&report,
                  DoctorCheck{
                      .id = "xdg_portal",
                      .category = "capture",
                      .status = "warn",
                      .summary = "Missing Wayland XDG Desktop Portal backend (" +
                                 expected.portal_file + ")",
                      .detail = "ScreenCast + RemoteDesktop portals require a backend matching "
                                "XDG_CURRENT_DESKTOP=" +
                                (report.desktop_env.empty() ? "(unset)" : report.desktop_env),
                      .remediation =
                          FormatPackageInstallHint(report.distro.family, expected.logical_pkg),
                  });
    } else {
      RecordCheck(&report,
                  DoctorCheck{
                      .id = "xdg_portal",
                      .category = "capture",
                      .status = "ok",
                      .summary = "Wayland XDG Desktop Portal ready (" + matched_portal + ")",
                      .detail = "D-Bus session active; ScreenCast + RemoteDesktop portals "
                                "available",
                      .remediation = "",
                  });
    }
  }

  // 8b. Cross-Device Clipboard CLI Tools (wl-clipboard on Wayland, xclip/xsel on X11)
  {
    const bool has_wl_copy = !FindExecutableInPath("wl-copy").empty();
    const bool has_wl_paste = !FindExecutableInPath("wl-paste").empty();
    const bool has_xclip = !FindExecutableInPath("xclip").empty();
    const bool has_xsel = !FindExecutableInPath("xsel").empty();
    if (report.session_type == "wayland") {
      report.clipboard_backend = "wl-clipboard";
      if (!has_wl_copy) report.clipboard_missing_tools.emplace_back("wl-copy");
      if (!has_wl_paste) report.clipboard_missing_tools.emplace_back("wl-paste");
      report.clipboard_ready = has_wl_copy && has_wl_paste;
      RecordCheck(
          &report,
          DoctorCheck{
              .id = "clipboard",
              .category = "clipboard",
              .status = report.clipboard_ready ? "ok" : "warn",
              .summary = report.clipboard_ready
                             ? "Wayland clipboard tools ready (wl-copy, wl-paste)"
                             : ("Missing Wayland clipboard tool(s): " +
                                JoinStrings(report.clipboard_missing_tools, ", ")),
              .detail = "Used by LinuxClipboardBackend when cross-device clipboard sync is enabled",
              .remediation = report.clipboard_ready
                                 ? ""
                                 : FormatPackageInstallHint(report.distro.family, "wl-clipboard"),
          });
    } else if (report.session_type == "x11") {
      report.clipboard_ready = has_xclip || has_xsel;
      report.clipboard_backend = has_xclip ? "xclip" : (has_xsel ? "xsel" : "xclip");
      if (!report.clipboard_ready) {
        report.clipboard_missing_tools = {"xclip", "xsel"};
      }
      RecordCheck(
          &report,
          DoctorCheck{
              .id = "clipboard",
              .category = "clipboard",
              .status = report.clipboard_ready ? "ok" : "warn",
              .summary = report.clipboard_ready
                             ? ("X11 clipboard tool ready (" + report.clipboard_backend + ")")
                             : "Missing X11 clipboard tool (xclip or xsel)",
              .detail = "Used by LinuxClipboardBackend when cross-device clipboard sync is enabled",
              .remediation = report.clipboard_ready
                                 ? ""
                                 : FormatPackageInstallHint(report.distro.family, "xclip"),
          });
    } else {
      if (has_wl_copy && has_wl_paste) {
        report.clipboard_backend = "wl-clipboard";
        report.clipboard_ready = true;
      } else if (has_xclip) {
        report.clipboard_backend = "xclip";
        report.clipboard_ready = true;
      } else if (has_xsel) {
        report.clipboard_backend = "xsel";
        report.clipboard_ready = true;
      } else {
        report.clipboard_backend = "none";
        report.clipboard_missing_tools = {"wl-copy", "wl-paste", "xclip", "xsel"};
      }
      RecordCheck(
          &report,
          DoctorCheck{
              .id = "clipboard",
              .category = "clipboard",
              .status = report.clipboard_ready ? "ok" : "warn",
              .summary = report.clipboard_ready
                             ? ("Clipboard tool available (" + report.clipboard_backend + ")")
                             : "No Linux clipboard CLI tool found (wl-clipboard / xclip / xsel)",
              .detail = "Headless session; install wl-clipboard (Wayland) or xclip/xsel (X11)",
              .remediation =
                  report.clipboard_ready
                      ? ""
                      : (FormatPackageInstallHint(report.distro.family, "wl-clipboard") + " / " +
                         FormatPackageInstallHint(report.distro.family, "xclip")),
          });
    }
  }

  // 8c. Wayland Virtual Display & PCH (InputCapture + libei-1.0) Capabilities
  {
    const PortalCapabilitiesSnapshot portal_caps =
        ProbePortalCapabilities(opts.skip_hw_probe, runtime);
    report.virtual_display_backend = portal_caps.virtual_display_backend;
    report.virtual_display_supported = portal_caps.virtual_display_supported;
    report.screencast_source_types = portal_caps.screencast_source_types;
    report.pch_compiled = portal_caps.input_capture_compiled;
    report.pch_portal_available = portal_caps.input_capture_portal_available;
    report.pch_portal_version = portal_caps.input_capture_portal_version;
    report.pch_supported_caps = portal_caps.input_capture_supported_caps;

    const bool vd_skipped = opts.skip_hw_probe && !runtime.portal_probe_override.has_value();
    std::string vd_summary;
    std::string vd_detail;
    std::string vd_fix;
    if (vd_skipped) {
      vd_summary = "Virtual display probe skipped (backend=" + report.virtual_display_backend + ")";
      vd_detail = "Pass doctor without --skip-hw-probe to query ScreenCast SourceType=4";
    } else if (report.virtual_display_supported) {
      if (report.virtual_display_backend == "wayland-virtual-portal") {
        vd_summary = "Wayland ScreenCast Virtual SourceType=4 ready";
      } else if (report.virtual_display_backend == "hyprland-headless") {
        vd_summary = "Hyprland headless virtual display ready (hyprctl)";
      } else if (report.virtual_display_backend == "sway-headless") {
        vd_summary = "Sway headless virtual display ready (swaymsg)";
      } else {
        vd_summary = "Virtual display backend ready (" + report.virtual_display_backend + ")";
      }
      vd_detail = "backend=" + report.virtual_display_backend +
                  ", screencast_source_types=" + std::to_string(report.screencast_source_types);
    } else {
      vd_summary = "No compositor virtual display backend active (headless fallback)";
      vd_detail = "session=" + portal_caps.session_type +
                  ", screencast_source_types=" + std::to_string(report.screencast_source_types);
      vd_fix = "Use GNOME/KDE xdg-desktop-portal with ScreenCast Virtual (SourceType=4), "
               "Hyprland (hyprctl), Sway (swaymsg), or X11 RandR.";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "virtual_display",
                             .category = "capture",
                             .status = (vd_skipped || report.virtual_display_supported) ? "ok"
                                                                                        : "warn",
                             .summary = std::move(vd_summary),
                             .detail = std::move(vd_detail),
                             .remediation = std::move(vd_fix),
                         });

    const bool has_kb_ptr =
        (report.pch_supported_caps & capture::kInputCaptureCapKeyboardPointer) != 0U;
    std::string pch_status = "warn";
    std::string pch_summary;
    std::string pch_detail = "Emergency escape key: Ctrl+Alt+Esc (toggle: Ctrl+Super+K)";
    std::string pch_fix;
    if (vd_skipped) {
      pch_status = "ok";
      pch_summary = std::string("Wayland PCH probe skipped (GIO+libei=") +
                    (report.pch_compiled ? "yes" : "no") + ")";
    } else if (portal_caps.has_wayland) {
      if (report.pch_compiled && report.pch_portal_available && has_kb_ptr) {
        pch_status = "ok";
        pch_summary = "Wayland PCH ready (InputCapture v" +
                      std::to_string(report.pch_portal_version) + " + libei-1.0)";
        pch_detail = "caps=" + std::to_string(report.pch_supported_caps) +
                     "; emergency escape: Ctrl+Alt+Esc";
      } else if (!report.pch_compiled) {
        pch_summary = "Wayland PCH unavailable (built without GIO or libei-1.0)";
        pch_fix = "Rebuild with gio-2.0 and libei-1.0 development packages.";
      } else if (!portal_caps.has_dbus_session) {
        pch_summary = "Wayland PCH unavailable (DBUS_SESSION_BUS_ADDRESS unset)";
        pch_fix = "Run inside a graphical Wayland user session with xdg-desktop-portal.";
      } else {
        pch_summary = "Wayland InputCapture portal not advertised by compositor";
        pch_fix = "Requires GNOME 45+/KDE Plasma 6.1+/wlroots portal supporting "
                  "org.freedesktop.portal.InputCapture and libei-1.0.";
      }
    } else if (portal_caps.has_x11) {
      pch_status = "ok";
      pch_summary = "X11 session (Wayland InputCapture portal not required)";
    } else {
      pch_summary = "Headless session; Wayland PCH InputCapture portal inactive";
      pch_fix = "Run inside a Wayland desktop session with InputCapture portal + libei-1.0.";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "wayland_pch",
                             .category = "input",
                             .status = std::move(pch_status),
                             .summary = std::move(pch_summary),
                             .detail = std::move(pch_detail),
                             .remediation = std::move(pch_fix),
                         });
  }

  // 8d. SteamVR Installation & driver_openpico_linux Registration Status
  {
    std::string svr_err;
    const SteamVrStatusSnapshot svr = ProbeSteamVrStatus({}, {}, runtime, &svr_err);
    report.steamvr_found = svr.installation.found;
    report.steamvr_kind = std::string(SteamVrInstallKindToString(svr.installation.kind));
    report.steamvr_root = svr.installation.steamvr_root.string();
    report.steamvr_openvrpaths_file = svr.installation.openvrpaths_file.string();
    report.steamvr_driver_registered = svr.driver_registered;
    report.steamvr_registered_driver_dir = svr.registered_driver_dir;
    report.steamvr_driver_bundle_found = svr.driver_source_found;
    report.steamvr_driver_bundle_dir = svr.driver_source_dir.string();

    std::string status = "warn";
    std::string summary;
    std::string detail;
    std::string fix;
    if (!svr_err.empty()) {
      summary = "SteamVR openvrpaths.vrpath unreadable or malformed";
      detail = report.steamvr_openvrpaths_file + " (" + svr_err + ")";
      fix = "Inspect or repair openvrpaths.vrpath and re-run 'openpico-cli steamvr install'.";
    } else if (report.steamvr_found && report.steamvr_driver_registered) {
      status = svr.registered_driver_exists ? "ok" : "warn";
      summary = "SteamVR (" + report.steamvr_kind + ") detected; driver_openpico_linux registered";
      detail = "root=" + report.steamvr_root + ", driver=" + report.steamvr_registered_driver_dir;
      if (!svr.registered_driver_exists) {
        fix = "Registered driver files missing on disk; run 'openpico-cli steamvr install'.";
      }
    } else if (report.steamvr_found) {
      summary =
          "SteamVR (" + report.steamvr_kind + ") detected; driver_openpico_linux not registered";
      detail = "root=" + report.steamvr_root +
               (report.steamvr_driver_bundle_found
                    ? (", bundle=" + report.steamvr_driver_bundle_dir)
                    : ", bundle=not found");
      fix = "Run 'openpico-cli steamvr install' to register driver_openpico_linux.";
    } else {
      summary = "SteamVR not detected (optional for desktop streaming)";
      detail = "vrpaths=" + report.steamvr_openvrpaths_file +
               (report.steamvr_driver_registered ? " (driver pre-registered)" : "");
      fix = "Install SteamVR via Steam (native or Flatpak), then run 'openpico-cli steamvr "
            "install'.";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "steamvr",
                             .category = "vr",
                             .status = std::move(status),
                             .summary = std::move(summary),
                             .detail = std::move(detail),
                             .remediation = std::move(fix),
                         });
  }

  // 8e. DP-VR Direct Mode (wp_drm_lease_v1 / VK_KHR_display / DRM connectors)
  {
    const DpVrProbeSnapshot dpvr = ProbeDpVrState(opts.skip_hw_probe, runtime);
    report.dpvr_drm_lease_compiled = dpvr.drm_lease_compiled;
    report.dpvr_drm_lease_available = dpvr.drm_lease_available;
    report.dpvr_vulkan_direct_mode = dpvr.vulkan_probe.has_ext_acquire_drm_display;
    report.dpvr_connector_count = static_cast<uint32_t>(dpvr.connectors.size());
    report.dpvr_connected_count = dpvr.connected_dp_count;
    report.dpvr_pico_hmd_count = dpvr.pico_hmd_count;
    report.dpvr_leasable_count = static_cast<uint32_t>(dpvr.leasable_connectors.size());

    const bool dpvr_skipped = opts.skip_hw_probe && !runtime.dpvr_probe_override.has_value() &&
                              runtime.sysfs_drm_root_override.empty();
    const bool direct_ready = report.dpvr_drm_lease_available || report.dpvr_vulkan_direct_mode;
    std::string status = (dpvr_skipped || direct_ready) ? "ok" : "warn";
    std::string summary;
    std::string detail;
    std::string fix;
    if (dpvr_skipped) {
      summary = std::string("DP-VR Direct Mode probe skipped (wp_drm_lease_v1 compiled=") +
                (report.dpvr_drm_lease_compiled ? "yes" : "no") + ")";
      detail = "Run 'openpico-cli dpvr probe' for live DisplayPort/EDID & lease diagnostics";
    } else if (report.dpvr_pico_hmd_count > 0U && direct_ready) {
      summary = "PICO DP-VR HMD detected with Direct Mode ready";
      detail = "hmds=" + std::to_string(report.dpvr_pico_hmd_count) +
               ", wp_drm_lease_v1=" + (report.dpvr_drm_lease_available ? "yes" : "no") +
               ", VK_EXT_acquire_drm_display=" + (report.dpvr_vulkan_direct_mode ? "yes" : "no");
    } else if (direct_ready) {
      summary = "DP-VR Direct Mode ready (no PICO DP-VR HMD attached)";
      detail = "dp_connectors=" + std::to_string(report.dpvr_connected_count) + "/" +
               std::to_string(report.dpvr_connector_count) +
               ", wp_drm_lease_v1=" + (report.dpvr_drm_lease_available ? "yes" : "no") +
               ", VK_KHR_display=" + (dpvr.vulkan_probe.has_khr_display ? "yes" : "no");
    } else {
      summary = "DP-VR Direct Mode inactive (wp_drm_lease_v1 & VK_EXT_acquire_drm_display off)";
      detail = "dp_connectors=" + std::to_string(report.dpvr_connected_count) + "/" +
               std::to_string(report.dpvr_connector_count) + "; " + dpvr.drm_lease_diagnostic;
      fix = "Use a compositor with wp_drm_lease_v1 (KDE Plasma/Sway/Hyprland/GNOME 46+) or "
            "Vulkan ICD with VK_EXT_acquire_drm_display.";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "dpvr_direct_mode",
                             .category = "vr",
                             .status = std::move(status),
                             .summary = std::move(summary),
                             .detail = std::move(detail),
                             .remediation = std::move(fix),
                         });
  }

  // 9. Daemon Reachability (prefer read-only ControlShimServer so live GUI stays undisturbed)
  report.daemon_endpoint = ResolveEndpointDisplay(opts);
  std::string shim_frame_sock;
  {
    const bool try_shim = !runtime.control_shim_override.empty() ||
                          (opts.tcp_endpoint.empty() && opts.pipe_path.empty());
    bool queried_shim = false;
    if (try_shim) {
      const std::string shim_path = runtime.control_shim_override.empty()
                                        ? std::string(kDefaultControlShimPath)
                                        : runtime.control_shim_override;
      const auto shim =
          QueryControlShimStatus(shim_path, std::chrono::milliseconds{opts.timeout_ms});
      if (shim.has_value() && shim->running) {
        queried_shim = true;
        report.daemon_online = true;
        report.daemon_primary_client_busy = shim->primary_client_attached;
        report.daemon_service_id = shim->service_id;
        report.daemon_service_version = shim->service_version;
        report.daemon_connected_peers = shim->connected_peers;
        if (!shim->pipe_path.empty()) {
          report.daemon_endpoint = shim->pipe_path;
        }
        shim_frame_sock = shim->frame_socket_path;
      }
    }

    if (!queried_shim) {
      client::PicoConnectExternalConfig cfg{};
      if (!opts.tcp_endpoint.empty()) {
        cfg.client_config.mode = client::StreamingClientMode::kTcp;
        cfg.client_config.endpoint_host = opts.tcp_host;
        cfg.client_config.endpoint_port = opts.tcp_port;
      } else {
        cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
        if (!opts.pipe_path.empty()) {
          cfg.client_config.endpoint_host = opts.pipe_path;
        }
      }
      cfg.client_config.connect_timeout = std::chrono::milliseconds{opts.timeout_ms};
      client::PICOConnectExternal ext(std::move(cfg));
      const common::Result conn_res =
          ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
      if (conn_res.ok()) {
        report.daemon_online = true;
        report.daemon_service_id = ext.GetServiceId();
        report.daemon_service_version = ext.GetServiceVersion();
        (void)ext.DisconnectFromService();
      } else if (conn_res == common::errors::service::kClientExisted) {
        report.daemon_online = true;
        report.daemon_primary_client_busy = true;
      }
    }
  }
  {
    std::ostringstream detail;
    if (report.daemon_online) {
      if (!report.daemon_service_id.empty()) {
        detail << "service_id=" << report.daemon_service_id;
      }
      if (!report.daemon_service_version.empty()) {
        if (!detail.str().empty()) detail << ", ";
        detail << "version=" << report.daemon_service_version;
      }
      if (report.daemon_primary_client_busy) {
        if (!detail.str().empty()) detail << ", ";
        detail << "primary_gui=attached";
      }
      if (report.daemon_connected_peers > 0U) {
        if (!detail.str().empty()) detail << ", ";
        detail << "peers=" << report.daemon_connected_peers;
      }
    }
    RecordCheck(&report,
                DoctorCheck{
                    .id = "daemon",
                    .category = "daemon",
                    .status = report.daemon_online ? "ok" : "warn",
                    .summary = report.daemon_online
                                   ? ("openpico-server online at " + report.daemon_endpoint)
                                   : ("openpico-server not reachable at " + report.daemon_endpoint),
                    .detail = detail.str(),
                    .remediation = report.daemon_online
                                       ? ""
                                       : "Start daemon via 'systemctl --user start "
                                         "openpico-server.service' or run 'openpico-server'.",
                });
  }

  // 10. Desktop Frame IPC Socket ($XDG_RUNTIME_DIR/openpicoconnect/frames.sock)
  if (!runtime.frame_socket_override.empty()) {
    report.frame_socket_path = runtime.frame_socket_override;
  } else if (!shim_frame_sock.empty()) {
    report.frame_socket_path = shim_frame_sock;
  } else {
    report.frame_socket_path = common::DefaultFrameSocketPath();
  }
  report.frame_socket_ready = CheckUnixSocketReady(report.frame_socket_path);
  RecordCheck(&report,
              DoctorCheck{
                  .id = "frame_ipc",
                  .category = "daemon",
                  .status = report.frame_socket_ready ? "ok" : "warn",
                  .summary = report.frame_socket_ready
                                 ? ("Desktop frame IPC socket ready at " + report.frame_socket_path)
                                 : ("Desktop frame IPC socket not found at " +
                                    report.frame_socket_path),
                  .detail = "AF_UNIX SOCK_SEQPACKET zero-copy memfd channel for Wayland/X11 video",
                  .remediation =
                      report.frame_socket_ready
                          ? ""
                          : "Start or restart openpico-server.service to create frames.sock.",
              });

  return report;
}

nlohmann::json DoctorReportToJson(const DoctorReport& report) {
  nlohmann::json encoders = nlohmann::json::array();
  for (const auto& enc : report.encoders) {
    encoders.push_back({
        {"render_node", enc.render_node},
        {"gpu_name", enc.gpu_name},
        {"driver_name", enc.driver_name},
        {"backend", enc.backend},
        {"implemented", enc.implemented},
        {"status", enc.status},
        {"h264", enc.h264},
        {"hevc_8bit", enc.hevc_8bit},
        {"hevc_10bit", enc.hevc_10bit},
        {"av1", enc.av1},
    });
  }

  nlohmann::json net = nlohmann::json::array();
  for (const auto& iface : report.network_interfaces) {
    net.push_back({
        {"name", iface.name},
        {"ipv4", iface.ipv4},
        {"wireless", iface.wireless},
        {"default_route", iface.default_route},
    });
  }

  nlohmann::json checks = nlohmann::json::array();
  for (const auto& chk : report.checks) {
    checks.push_back({
        {"id", chk.id},
        {"category", chk.category},
        {"status", chk.status},
        {"summary", chk.summary},
        {"detail", chk.detail},
        {"remediation", chk.remediation},
    });
  }

  return nlohmann::json{
      {"cli_version", report.cli_version},
      {"protocol_target", report.protocol_target},
      {"system",
       {
           {"os_name", report.os_name},
           {"os_version", report.os_version},
           {"distro_id", report.distro.id},
           {"distro_family", std::string(DistroFamilyToString(report.distro.family))},
           {"distro_pretty_name", report.distro.pretty_name},
           {"kernel_release", report.kernel_release},
           {"architecture", report.architecture},
           {"session_type", report.session_type},
           {"desktop_env", report.desktop_env},
       }},
      {"gpu",
       {
           {"devices", report.gpus},
           {"driver_version", report.gpu_driver_version},
           {"monitor_backend", report.gpu_monitor_backend},
           {"metrics_valid", report.gpu_metrics_valid},
           {"percent_3d", report.gpu_percent_3d},
           {"percent_encode", report.gpu_percent_encode},
           {"percent_memory", report.gpu_percent_memory},
       }},
      {"encoders", encoders},
      {"hdr10_av1",
       {
           {"hevc_10bit_available", report.hw_hdr10_hevc10_available},
           {"av1_available", report.hw_av1_available},
           {"hevc_10bit_backends", report.hdr10_hevc10_backends},
           {"av1_backends", report.av1_backends},
       }},
      {"deep_encode",
       {
           {"ran", report.deep_encode_ran},
           {"ok", report.deep_encode_ok},
           {"decode_verified", report.deep_decode_verified},
           {"backend", report.deep_encode_backend},
           {"avg_encode_ms", report.deep_encode_ms},
       }},
      {"audio",
       {
           {"pipewire_compiled", report.pipewire_compiled},
           {"pipewire_available", report.pipewire_available},
           {"speakers", report.pipewire_speakers},
           {"microphones", report.pipewire_microphones},
           {"default_speaker_id", report.default_speaker_id},
           {"default_mic_id", report.default_mic_id},
       }},
      {"devices",
       {
           {"uinput_rw", report.uinput_rw},
           {"uinput_status", report.uinput_status},
           {"dri_nodes_rw", report.dri_nodes_rw},
           {"dri_nodes_denied", report.dri_nodes_denied},
       }},
      {"usb",
       {
           {"libusb_loaded", report.libusb_loaded},
           {"udev_rules_installed", report.udev_rules_installed},
           {"udev_rules_path", report.udev_rules_path},
           {"udev_rules_matched", report.udev_rules_matched_count},
           {"udev_rules_expected", base::kDefaultUsbDeviceDescriptorInfoList.size()},
       }},
      {"network_interfaces", net},
      {"vpn_route",
       {
           {"broadcast_hijacked", report.vpn_broadcast_hijacked},
           {"broadcast_interface", report.broadcast_route_interface},
           {"broadcast_source_ip", report.broadcast_route_source_ip},
           {"directed_broadcast_addresses", report.directed_broadcast_addresses},
       }},
      {"frame_ipc",
       {
           {"socket_path", report.frame_socket_path},
           {"ready", report.frame_socket_ready},
       }},
      {"firewall",
       {
           {"backend", report.firewall_backend},
           {"active", report.firewall_active},
           {"discovery_allowed", report.firewall_discovery_allowed},
       }},
      {"xdg_portal",
       {
           {"expected_backend", report.expected_portal_backend},
           {"installed", report.portal_backend_installed},
       }},
      {"virtual_display",
       {
           {"backend", report.virtual_display_backend},
           {"supported", report.virtual_display_supported},
           {"screencast_source_types", report.screencast_source_types},
       }},
      {"wayland_pch",
       {
           {"compiled", report.pch_compiled},
           {"portal_available", report.pch_portal_available},
           {"portal_version", report.pch_portal_version},
           {"supported_capabilities", report.pch_supported_caps},
           {"escape_key", "Ctrl+Alt+Esc"},
       }},
      {"steamvr",
       {
           {"found", report.steamvr_found},
           {"kind", report.steamvr_kind},
           {"root", report.steamvr_root},
           {"openvrpaths_file", report.steamvr_openvrpaths_file},
           {"driver_registered", report.steamvr_driver_registered},
           {"registered_driver_dir", report.steamvr_registered_driver_dir},
           {"driver_bundle_found", report.steamvr_driver_bundle_found},
           {"driver_bundle_dir", report.steamvr_driver_bundle_dir},
       }},
      {"dpvr",
       {
           {"drm_lease_compiled", report.dpvr_drm_lease_compiled},
           {"drm_lease_available", report.dpvr_drm_lease_available},
           {"vulkan_direct_mode", report.dpvr_vulkan_direct_mode},
           {"connector_count", report.dpvr_connector_count},
           {"connected_count", report.dpvr_connected_count},
           {"pico_hmd_count", report.dpvr_pico_hmd_count},
           {"leasable_count", report.dpvr_leasable_count},
       }},
      {"clipboard",
       {
           {"ready", report.clipboard_ready},
           {"backend", report.clipboard_backend},
           {"missing_tools", report.clipboard_missing_tools},
       }},
      {"daemon",
       {
           {"endpoint", report.daemon_endpoint},
           {"online", report.daemon_online},
           {"primary_client_busy", report.daemon_primary_client_busy},
           {"service_id", report.daemon_service_id},
           {"service_version", report.daemon_service_version},
           {"connected_peers", report.daemon_connected_peers},
       }},
      {"summary",
       {
           {"ok", report.ok_count},
           {"warn", report.warn_count},
           {"error", report.error_count},
       }},
      {"checks", checks},
  };
}

std::string FormatDoctorReportHuman(const DoctorReport& report) {
  std::ostringstream oss;
  oss << "OpenPICOConnect Environment Doctor (v" << report.cli_version << ")\n";
  oss << "Protocol Target : " << report.protocol_target << "\n\n";

  for (const auto& chk : report.checks) {
    const std::string tag =
        chk.status == "ok" ? "[ OK ]" : (chk.status == "warn" ? "[WARN]" : "[FAIL]");
    oss << tag << " " << std::left << std::setw(18) << chk.id << " " << chk.summary << "\n";
    if (!chk.detail.empty()) {
      oss << "                          " << chk.detail << "\n";
    }
    if (!chk.remediation.empty()) {
      oss << "                          -> Fix: " << chk.remediation << "\n";
    }
  }

  if (!report.encoders.empty()) {
    oss << "\nProbed Video Encoders:\n";
    for (const auto& enc : report.encoders) {
      oss << "  - " << enc.render_node << " [" << enc.backend << "] " << enc.gpu_name
          << " (driver=" << enc.driver_name << "): ";
      if (!enc.implemented) {
        oss << enc.status << "\n";
      } else {
        oss << "H.264=" << (enc.h264 ? "Y" : "N")
            << " HEVC=" << (enc.hevc_8bit ? "Y" : "N")
            << " HEVC10=" << (enc.hevc_10bit ? "Y" : "N")
            << " AV1=" << (enc.av1 ? "Y" : "N") << "\n";
      }
    }
  }

  oss << "\nSummary: " << report.ok_count << " ok, " << report.warn_count << " warn, "
      << report.error_count << " error\n";
  return oss.str();
}

}  // namespace openpico::cli
