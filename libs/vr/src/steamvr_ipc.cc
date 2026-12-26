// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/steamvr_ipc.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/desktop_stream_params.h"
#include "openpico/common/error_codes.h"

namespace openpico::vr {

namespace {

constexpr size_t kMaxPacketBytes = sizeof(SteamVrIpcHeader) + sizeof(SteamVrTrackingSnapshot) + 64U;
constexpr size_t kMaxSteamVrClients = 8U;
constexpr int kSocketBufBytes = 256 * 1024;
constexpr uint32_t kMaxSteamVrFrameDim = 16384U;
constexpr int kRequiredMemfdSeals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

bool ValidateSubmittedFrameDesc(const SteamVrSubmittedFrameDesc& desc) noexcept {
  if (desc.width == 0U || desc.height == 0U || desc.width > kMaxSteamVrFrameDim ||
      desc.height > kMaxSteamVrFrameDim) {
    return false;
  }
  if (desc.eye > 2U || desc.is_dmabuf > 1U) {
    return false;
  }
  if (desc.size_bytes == 0ULL || desc.size_bytes > kMaxSteamVrFrameBytes) {
    return false;
  }
  uint64_t min_stride = 0ULL;
  uint64_t required_bytes = 0ULL;
  if (!common::ComputeDesktopFrameLayout(desc.width, desc.height, desc.stride, desc.format,
                                         &min_stride, &required_bytes)) {
    return false;
  }
  if (desc.stride != 0U && static_cast<uint64_t>(desc.stride) < min_stride) {
    return false;
  }
  return required_bytes <= desc.size_bytes;
}

bool FillUnixAddress(std::string_view path, sockaddr_un* out_addr, socklen_t* out_len) noexcept {
  if (out_addr == nullptr || out_len == nullptr || path.empty() ||
      path.size() >= sizeof(out_addr->sun_path)) {
    return false;
  }
  std::memset(out_addr, 0, sizeof(*out_addr));
  out_addr->sun_family = AF_UNIX;
  std::memcpy(out_addr->sun_path, path.data(), path.size());
  out_addr->sun_path[path.size()] = '\0';
  *out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1U);
  return true;
}

bool EnsureSecureParentDir(const std::string& socket_path) {
  std::error_code ec;
  const std::filesystem::path parent = std::filesystem::path(socket_path).parent_path();
  if (parent.empty() || parent == "/tmp" || parent == "/") {
    return true;
  }
  struct stat st {};
  if (::lstat(parent.c_str(), &st) == 0) {
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
      return false;
    }
    (void)::chmod(parent.c_str(), 0700);
    return true;
  }
  std::filesystem::create_directories(parent, ec);
  if (ec) {
    return false;
  }
  (void)::chmod(parent.c_str(), 0700);
  return true;
}

int SendSeqpacketMsg(int sock_fd, SteamVrIpcMessageType type, std::span<const uint8_t> payload,
                     int optional_fd) noexcept {
  if (sock_fd < 0 || payload.size() > (kMaxPacketBytes - sizeof(SteamVrIpcHeader))) {
    return -EINVAL;
  }
  SteamVrIpcHeader hdr{};
  hdr.type = static_cast<uint16_t>(type);
  hdr.payload_bytes = static_cast<uint32_t>(payload.size());

  std::array<struct iovec, 2> iov{};
  iov[0].iov_base = &hdr;
  iov[0].iov_len = sizeof(hdr);
  size_t iov_count = 1U;
  if (!payload.empty()) {
    iov[1].iov_base = const_cast<uint8_t*>(payload.data());
    iov[1].iov_len = payload.size();
    iov_count = 2U;
  }

  struct msghdr msg {};
  msg.msg_iov = iov.data();
  msg.msg_iovlen = iov_count;

  alignas(struct cmsghdr) std::array<uint8_t, CMSG_SPACE(sizeof(int))> cmsg_buf{};
  if (optional_fd >= 0) {
    msg.msg_control = cmsg_buf.data();
    msg.msg_controllen = cmsg_buf.size();
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &optional_fd, sizeof(int));
  }

  for (;;) {
    const ssize_t sent = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent >= 0) {
      return (static_cast<size_t>(sent) == sizeof(hdr) + payload.size()) ? 0 : -EIO;
    }
    if (errno == EINTR) {
      continue;
    }
    return -errno;
  }
}

struct RecvPacketResult {
  int status = 0;  // 0 = ok, 1 = EAGAIN, -1 = closed/error
  SteamVrIpcHeader header{};
  std::vector<uint8_t> payload;
  base::UniqueFd received_fd;
};

RecvPacketResult RecvSeqpacketMsg(int sock_fd) {
  RecvPacketResult out{};
  std::array<uint8_t, kMaxPacketBytes> buf{};
  struct iovec iov {};
  iov.iov_base = buf.data();
  iov.iov_len = buf.size();

  alignas(struct cmsghdr) std::array<uint8_t, CMSG_SPACE(sizeof(int) * 4U)> cmsg_buf{};
  struct msghdr msg {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1U;
  msg.msg_control = cmsg_buf.data();
  msg.msg_controllen = cmsg_buf.size();

  ssize_t got = -1;
  for (;;) {
    got = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (got >= 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      out.status = 1;
      return out;
    }
    out.status = -1;
    return out;
  }

  // Extract any received SCM_RIGHTS FDs (take at most one; close all extras immediately).
  bool extra_fds_received = false;
  for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
       cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
      const size_t fd_count =
          (static_cast<size_t>(cmsg->cmsg_len) - CMSG_LEN(0U)) / sizeof(int);
      for (size_t i = 0U; i < fd_count; ++i) {
        int fd = -1;
        std::memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
        if (fd >= 0) {
          if (!out.received_fd) {
            out.received_fd.Reset(fd);
          } else {
            extra_fds_received = true;
            ::close(fd);
          }
        }
      }
    }
  }

  if (got == 0 || extra_fds_received) {
    out.received_fd.Reset();
    out.status = -1;
    return out;
  }
  if ((msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
      static_cast<size_t>(got) < sizeof(SteamVrIpcHeader)) {
    out.received_fd.Reset();
    out.status = -1;
    return out;
  }

  std::memcpy(&out.header, buf.data(), sizeof(SteamVrIpcHeader));
  if (!out.header.IsValid() || out.header.reserved != 0U) {
    out.received_fd.Reset();
    out.status = -1;
    return out;
  }
  const size_t payload_bytes = static_cast<size_t>(got) - sizeof(SteamVrIpcHeader);
  if (payload_bytes != out.header.payload_bytes) {
    out.received_fd.Reset();
    out.status = -1;
    return out;
  }
  out.payload.assign(buf.data() + sizeof(SteamVrIpcHeader),
                     buf.data() + sizeof(SteamVrIpcHeader) + payload_bytes);
  out.status = 0;
  return out;
}

bool ReadVerifiedSealedMemfd(int fd, uint64_t expected_size, std::vector<uint8_t>& out_pixels) {
  if (fd < 0 || expected_size == 0ULL || expected_size > kMaxSteamVrFrameBytes) {
    return false;
  }
  const int seals = ::fcntl(fd, F_GET_SEALS);
  if (seals < 0 || (seals & kRequiredMemfdSeals) != kRequiredMemfdSeals) {
    OPENPICO_LOG_WARN("SteamVrIpc rejected insufficiently sealed CPU memfd (seals={:#x})",
                      static_cast<unsigned>(seals));
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) < expected_size) {
    return false;
  }
  void* mapped = ::mmap(nullptr, static_cast<size_t>(expected_size), PROT_READ, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED) {
    return false;
  }
  out_pixels.resize(static_cast<size_t>(expected_size));
  std::memcpy(out_pixels.data(), mapped, static_cast<size_t>(expected_size));
  (void)::munmap(mapped, static_cast<size_t>(expected_size));
  return true;
}

}  // namespace

std::string DefaultSteamVrSocketPath() {
  const std::string primary = common::DefaultRuntimeDir() + "/steamvr.sock";
  sockaddr_un addr{};
  if (primary.size() < sizeof(addr.sun_path)) {
    return primary;
  }
  return "/tmp/pico_connect_steamvr_" + std::to_string(::geteuid()) + ".sock";
}

base::UniqueFd CreateSealedSteamVrMemfd(std::string_view name, std::span<const uint8_t> data) {
  if (data.empty() || data.size() > kMaxSteamVrFrameBytes) {
    return {};
  }
  const std::string name_str(name.empty() ? "openpico-steamvr-frame" : name);
  base::UniqueFd fd(::memfd_create(name_str.c_str(), MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (!fd) {
    return {};
  }
  if (::ftruncate(fd.Get(), static_cast<off_t>(data.size())) != 0) {
    return {};
  }
  void* mapped =
      ::mmap(nullptr, data.size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd.Get(), 0);
  if (mapped == MAP_FAILED) {
    return {};
  }
  std::memcpy(mapped, data.data(), data.size());
  (void)::munmap(mapped, data.size());
  if (::fcntl(fd.Get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
    return {};
  }
  return fd;
}

// -----------------------------------------------------------------------------
// SteamVrIpcServer
// -----------------------------------------------------------------------------

SteamVrIpcServer::SteamVrIpcServer(std::string socket_path)
    : socket_path_(socket_path.empty() ? DefaultSteamVrSocketPath() : std::move(socket_path)),
      expected_peer_uid_(::geteuid()) {}

SteamVrIpcServer::~SteamVrIpcServer() { Stop(); }

void SteamVrIpcServer::SetClientHelloCallback(ClientHelloCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  hello_cb_ = std::move(cb);
}

void SteamVrIpcServer::SetHapticCallback(HapticCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  haptic_cb_ = std::move(cb);
}

void SteamVrIpcServer::SetEyeFrameCallback(EyeFrameCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  frame_cb_ = std::move(cb);
}

common::Result SteamVrIpcServer::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return common::Result::Ok();
  }

  sockaddr_un addr{};
  socklen_t addr_len = 0U;
  if (!FillUnixAddress(socket_path_, &addr, &addr_len)) {
    return common::Result(common::kDomainEngine, 0x03EEU, "SteamVR IPC socket path invalid");
  }
  if (!EnsureSecureParentDir(socket_path_)) {
    return common::Result(common::kDomainEngine, 0x03EEU, "SteamVR IPC parent dir insecure");
  }
  if (!common::SafeUnlinkSocketIfStale(socket_path_)) {
    return common::Result(common::kDomainEngine, 0x03EEU,
                          "SteamVR IPC socket path exists and is not a socket");
  }

  base::UniqueFd sock(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!sock) {
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create SteamVR IPC socket");
  }
  (void)::setsockopt(sock.Get(), SOL_SOCKET, SO_SNDBUF, &kSocketBufBytes, sizeof(kSocketBufBytes));
  (void)::setsockopt(sock.Get(), SOL_SOCKET, SO_RCVBUF, &kSocketBufBytes, sizeof(kSocketBufBytes));
  // Pre-bind fchmod(0600) creates the socket inode with owner-only perms without touching umask.
  (void)::fchmod(sock.Get(), 0600);

  if (::bind(sock.Get(), reinterpret_cast<const sockaddr*>(&addr), addr_len) != 0) {
    const int bind_err = errno;
    OPENPICO_LOG_ERROR("SteamVrIpcServer bind('{}') failed: {}", socket_path_,
                       std::strerror(bind_err));
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to bind SteamVR IPC socket");
  }
  (void)::chmod(socket_path_.c_str(), 0600);

  if (::listen(sock.Get(), static_cast<int>(kMaxSteamVrClients)) != 0) {
    (void)common::SafeUnlinkSocketIfStale(socket_path_);
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to listen on SteamVR IPC socket");
  }

  base::UniqueFd wakeup(::eventfd(0U, EFD_NONBLOCK | EFD_CLOEXEC));
  if (!wakeup) {
    (void)common::SafeUnlinkSocketIfStale(socket_path_);
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create SteamVR IPC eventfd");
  }

  listen_fd_ = std::move(sock);
  wakeup_fd_ = std::move(wakeup);
  bound_socket_ = true;
  stop_requested_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  worker_ = std::jthread([this](std::stop_token) { WorkerLoop(); });
  OPENPICO_LOG_INFO("SteamVrIpcServer listening on {}", socket_path_);
  return common::Result::Ok();
}

void SteamVrIpcServer::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  stop_requested_.store(true, std::memory_order_release);
  WakeWorker();
  if (worker_.joinable()) {
    worker_.join();
  }
  {
    std::lock_guard<std::mutex> clock(clients_mutex_);
    clients_.clear();
    connected_clients_.store(0U, std::memory_order_release);
  }
  listen_fd_.Reset();
  wakeup_fd_.Reset();
  if (bound_socket_) {
    (void)common::SafeUnlinkSocketIfStale(socket_path_);
    bound_socket_ = false;
  }
}

void SteamVrIpcServer::WakeWorker() noexcept {
  const int fd = wakeup_fd_.Get();
  if (fd >= 0) {
    const uint64_t one = 1ULL;
    const ssize_t ignored = ::write(fd, &one, sizeof(one));
    (void)ignored;
  }
}

void SteamVrIpcServer::AcceptPendingClients() {
  for (;;) {
    base::UniqueFd client(
        ::accept4(listen_fd_.Get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (!client) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        break;
      }
      break;
    }

    uid_t peer_uid = 0;
    const uid_t expected_uid = expected_peer_uid_.load(std::memory_order_acquire);
    if (!common::VerifyPeerUid(client.Get(), expected_uid, &peer_uid)) {
      rejected_peers_.fetch_add(1U, std::memory_order_relaxed);
      OPENPICO_LOG_WARN("SteamVrIpcServer rejected peer uid {} (expected {})", peer_uid,
                        expected_uid);
      continue;
    }

    std::lock_guard<std::mutex> lock(clients_mutex_);
    if (clients_.size() >= kMaxSteamVrClients) {
      rejected_peers_.fetch_add(1U, std::memory_order_relaxed);
      continue;
    }
    const int fd_num = client.Get();
    clients_.emplace(fd_num, std::move(client));
    connected_clients_.store(clients_.size(), std::memory_order_release);
  }
}

bool SteamVrIpcServer::HandleClientReadable(int client_fd) {
  for (;;) {
    RecvPacketResult pkt = RecvSeqpacketMsg(client_fd);
    if (pkt.status == 1) {
      return true;  // Drained all pending messages
    }
    if (pkt.status < 0) {
      return false;  // Peer closed or invalid framing
    }

    switch (pkt.header.MessageType()) {
      case SteamVrIpcMessageType::kClientHello: {
        if (pkt.received_fd.Valid() || pkt.payload.size() != sizeof(SteamVrClientHello)) {
          break;
        }
        SteamVrClientHello hello{};
        std::memcpy(&hello, pkt.payload.data(), sizeof(hello));
        hello.driver_version[sizeof(hello.driver_version) - 1U] = '\0';
        ClientHelloCallback cb;
        {
          std::lock_guard<std::mutex> lock(callback_mutex_);
          cb = hello_cb_;
        }
        if (cb) {
          cb(hello);
        }
        break;
      }
      case SteamVrIpcMessageType::kHapticEvent: {
        if (pkt.received_fd.Valid() || pkt.payload.size() != sizeof(SteamVrHapticEvent)) {
          break;
        }
        SteamVrHapticEvent haptic{};
        std::memcpy(&haptic, pkt.payload.data(), sizeof(haptic));
        if (haptic.side > 1U || !std::isfinite(haptic.amplitude) ||
            !std::isfinite(haptic.duration_sec) || !std::isfinite(haptic.frequency_hz)) {
          break;
        }
        haptic.amplitude = std::clamp(haptic.amplitude, 0.0F, 1.0F);
        haptic.duration_sec = std::clamp(haptic.duration_sec, 0.0F, 10.0F);
        haptic.frequency_hz = std::clamp(haptic.frequency_hz, 0.0F, 2000.0F);
        HapticCallback cb;
        {
          std::lock_guard<std::mutex> lock(callback_mutex_);
          cb = haptic_cb_;
        }
        if (cb) {
          cb(haptic);
        }
        break;
      }
      case SteamVrIpcMessageType::kSubmitEyeFrame: {
        if (pkt.payload.size() != sizeof(SteamVrSubmittedFrameDesc) || !pkt.received_fd.Valid()) {
          break;
        }
        ReceivedSteamVrEyeFrame frame{};
        std::memcpy(&frame.desc, pkt.payload.data(), sizeof(frame.desc));
        if (!ValidateSubmittedFrameDesc(frame.desc)) {
          OPENPICO_LOG_WARN(
              "SteamVrIpcServer rejected invalid eye frame desc ({}x{}, stride={}, size={}, "
              "eye={}, dmabuf={})",
              frame.desc.width, frame.desc.height, frame.desc.stride, frame.desc.size_bytes,
              frame.desc.eye, frame.desc.is_dmabuf);
          break;
        }
        frame.fd = std::move(pkt.received_fd);
        if (frame.desc.is_dmabuf == 0U) {
          if (!ReadVerifiedSealedMemfd(frame.fd.Get(), frame.desc.size_bytes, frame.cpu_pixels)) {
            break;
          }
        }
        EyeFrameCallback cb;
        {
          std::lock_guard<std::mutex> lock(callback_mutex_);
          cb = frame_cb_;
        }
        if (cb) {
          cb(std::move(frame));
        }
        break;
      }
      default:
        return false;
    }
  }
}

void SteamVrIpcServer::WorkerLoop() {
  std::vector<struct pollfd> pfds;
  std::vector<int> dead_clients;

  while (!stop_requested_.load(std::memory_order_acquire)) {
    pfds.clear();
    pfds.push_back({wakeup_fd_.Get(), POLLIN, 0});
    pfds.push_back({listen_fd_.Get(), POLLIN, 0});

    {
      std::lock_guard<std::mutex> lock(clients_mutex_);
      for (const auto& [fd, _] : clients_) {
        pfds.push_back({fd, POLLIN, 0});
      }
    }

    const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      continue;
    }

    if ((pfds[0].revents & POLLIN) != 0) {
      uint64_t drained = 0ULL;
      const ssize_t ignored = ::read(wakeup_fd_.Get(), &drained, sizeof(drained));
      (void)ignored;
      if (stop_requested_.load(std::memory_order_acquire)) {
        break;
      }
    }
    if ((pfds[1].revents & POLLIN) != 0) {
      AcceptPendingClients();
    }

    dead_clients.clear();
    for (size_t i = 2U; i < pfds.size(); ++i) {
      if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        if (!HandleClientReadable(pfds[i].fd)) {
          dead_clients.push_back(pfds[i].fd);
        }
      }
    }
    if (!dead_clients.empty()) {
      std::lock_guard<std::mutex> lock(clients_mutex_);
      for (const int fd : dead_clients) {
        clients_.erase(fd);
      }
      connected_clients_.store(clients_.size(), std::memory_order_release);
    }
  }
}

size_t SteamVrIpcServer::BroadcastPacket(SteamVrIpcMessageType type,
                                         std::span<const uint8_t> payload) {
  std::lock_guard<std::mutex> lock(clients_mutex_);
  size_t sent_count = 0U;
  for (const auto& [fd, _] : clients_) {
    if (SendSeqpacketMsg(fd, type, payload, -1) == 0) {
      ++sent_count;
    }
  }
  return sent_count;
}

size_t SteamVrIpcServer::BroadcastConfig(const SteamVrDisplayConfig& config) {
  return BroadcastPacket(
      SteamVrIpcMessageType::kServerConfig,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&config), sizeof(config)));
}

size_t SteamVrIpcServer::BroadcastTracking(const SteamVrTrackingSnapshot& tracking) {
  return BroadcastPacket(
      SteamVrIpcMessageType::kTrackingUpdate,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&tracking), sizeof(tracking)));
}

size_t SteamVrIpcServer::BroadcastFrameAck(const SteamVrFrameAck& ack) {
  return BroadcastPacket(
      SteamVrIpcMessageType::kFrameAck,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&ack), sizeof(ack)));
}

// -----------------------------------------------------------------------------
// SteamVrIpcClient
// -----------------------------------------------------------------------------

SteamVrIpcClient::SteamVrIpcClient(std::string socket_path)
    : socket_path_(socket_path.empty() ? DefaultSteamVrSocketPath() : std::move(socket_path)) {}

SteamVrIpcClient::~SteamVrIpcClient() { Disconnect(); }

bool SteamVrIpcClient::IsConnected() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return sock_fd_.Valid();
}

bool SteamVrIpcClient::Connect() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (sock_fd_.Valid()) {
    return true;
  }

  sockaddr_un addr{};
  socklen_t addr_len = 0U;
  if (!FillUnixAddress(socket_path_, &addr, &addr_len)) {
    return false;
  }

  base::UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd) {
    return false;
  }
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_SNDBUF, &kSocketBufBytes, sizeof(kSocketBufBytes));
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_RCVBUF, &kSocketBufBytes, sizeof(kSocketBufBytes));

  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), addr_len) != 0) {
    return false;
  }

  if (!common::VerifyPeerSameUid(fd.Get())) {
    OPENPICO_LOG_WARN("SteamVrIpcClient rejected server socket owned by different UID");
    return false;
  }

  sock_fd_ = std::move(fd);
  return true;
}

void SteamVrIpcClient::Disconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  sock_fd_.Reset();
  has_config_ = false;
  has_tracking_ = false;
}

bool SteamVrIpcClient::SendPacketLocked(SteamVrIpcMessageType type,
                                        std::span<const uint8_t> payload, int optional_fd) {
  if (!sock_fd_.Valid()) {
    return false;
  }
  const int rc = SendSeqpacketMsg(sock_fd_.Get(), type, payload, optional_fd);
  if (rc == 0) {
    return true;
  }
  if (rc != -EAGAIN && rc != -EWOULDBLOCK) {
    sock_fd_.Reset();
    has_config_ = false;
    has_tracking_ = false;
  }
  return false;
}

bool SteamVrIpcClient::SendHello(const SteamVrClientHello& hello) {
  std::lock_guard<std::mutex> lock(mutex_);
  return SendPacketLocked(
      SteamVrIpcMessageType::kClientHello,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&hello), sizeof(hello)), -1);
}

bool SteamVrIpcClient::SendHaptic(const SteamVrHapticEvent& haptic) {
  std::lock_guard<std::mutex> lock(mutex_);
  return SendPacketLocked(
      SteamVrIpcMessageType::kHapticEvent,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&haptic), sizeof(haptic)), -1);
}

bool SteamVrIpcClient::SubmitEyeFrame(const SteamVrSubmittedFrameDesc& desc, int optional_fd) {
  if (!ValidateSubmittedFrameDesc(desc) || optional_fd < 0) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  return SendPacketLocked(
      SteamVrIpcMessageType::kSubmitEyeFrame,
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&desc), sizeof(desc)),
      optional_fd);
}

bool SteamVrIpcClient::SubmitCpuEyeFrame(const SteamVrSubmittedFrameDesc& desc_in,
                                         std::span<const uint8_t> pixels) {
  if (pixels.empty() || pixels.size() > kMaxSteamVrFrameBytes) {
    return false;
  }
  base::UniqueFd memfd = CreateSealedSteamVrMemfd("openpico-steamvr-eye", pixels);
  if (!memfd) {
    return false;
  }
  SteamVrSubmittedFrameDesc desc = desc_in;
  desc.size_bytes = static_cast<uint64_t>(pixels.size());
  desc.is_dmabuf = 0U;
  return SubmitEyeFrame(desc, memfd.Get());
}

int SteamVrIpcClient::PollIncoming(int timeout_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!sock_fd_.Valid()) {
    return -1;
  }
  if (timeout_ms > 0) {
    struct pollfd pfd {};
    pfd.fd = sock_fd_.Get();
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1U, timeout_ms);
    if (rc < 0) {
      return (errno == EINTR) ? 0 : -1;
    }
    if (rc == 0) {
      return 0;
    }
  }

  int count = 0;
  for (;;) {
    RecvPacketResult pkt = RecvSeqpacketMsg(sock_fd_.Get());
    if (pkt.status == 1) {
      return count;
    }
    if (pkt.status < 0) {
      sock_fd_.Reset();
      has_config_ = false;
      has_tracking_ = false;
      return (count > 0) ? count : -1;
    }

    if (pkt.received_fd.Valid()) {
      // Server-to-client messages never carry SCM_RIGHTS FDs; drop cleanly.
      pkt.received_fd.Reset();
      continue;
    }

    switch (pkt.header.MessageType()) {
      case SteamVrIpcMessageType::kServerConfig:
        if (pkt.payload.size() == sizeof(SteamVrDisplayConfig)) {
          std::memcpy(&latest_config_, pkt.payload.data(), sizeof(latest_config_));
          latest_config_.model_name[sizeof(latest_config_.model_name) - 1U] = '\0';
          latest_config_.serial_number[sizeof(latest_config_.serial_number) - 1U] = '\0';
          has_config_ = true;
          ++count;
        }
        break;
      case SteamVrIpcMessageType::kTrackingUpdate:
        if (pkt.payload.size() == sizeof(SteamVrTrackingSnapshot)) {
          std::memcpy(&latest_tracking_, pkt.payload.data(), sizeof(latest_tracking_));
          latest_tracking_.tracker_count = static_cast<uint8_t>(
              std::min<uint32_t>(latest_tracking_.tracker_count, kMaxSteamVrTrackers));
          has_tracking_ = true;
          ++count;
        }
        break;
      case SteamVrIpcMessageType::kFrameAck:
        if (pkt.payload.size() == sizeof(SteamVrFrameAck)) {
          std::memcpy(&latest_ack_, pkt.payload.data(), sizeof(latest_ack_));
          ++count;
        }
        break;
      default:
        break;
    }
  }
}

bool SteamVrIpcClient::HasConfig() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return has_config_;
}

SteamVrDisplayConfig SteamVrIpcClient::LatestConfig() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_config_;
}

bool SteamVrIpcClient::HasTracking() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return has_tracking_;
}

SteamVrTrackingSnapshot SteamVrIpcClient::LatestTracking() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_tracking_;
}

SteamVrFrameAck SteamVrIpcClient::LatestFrameAck() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_ack_;
}

}  // namespace openpico::vr
