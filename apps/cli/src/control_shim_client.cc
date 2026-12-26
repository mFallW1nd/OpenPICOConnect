#include "openpico/cli/control_shim_client.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <string>

#include "openpico/base/unique_handle.h"

namespace openpico::cli {

namespace {

constexpr size_t kMaxShimReplyBytes = 65536U;

int RemainingTimeoutMs(std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return 0;
  }
  const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
  return static_cast<int>(std::clamp<int64_t>(rem, 1, 60000));
}

bool WaitForFd(int fd, short events, std::chrono::steady_clock::time_point deadline) {
  while (true) {
    const int rem_ms = RemainingTimeoutMs(deadline);
    if (rem_ms <= 0) {
      return false;
    }
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int rc = ::poll(&pfd, 1, rem_ms);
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

std::string JsonStringOrEmpty(const nlohmann::json& j, const char* key) {
  const auto it = j.find(key);
  if (it != j.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return {};
}

uint32_t JsonUint32OrZero(const nlohmann::json& j, const char* key) {
  const auto it = j.find(key);
  if (it != j.end() && it->is_number_unsigned()) {
    const uint64_t v = it->get<uint64_t>();
    if (v <= 0xFFFFFFFFULL) {
      return static_cast<uint32_t>(v);
    }
    return 0U;
  }
  if (it != j.end() && it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    if (v >= 0 && v <= 0xFFFFFFFFLL) {
      return static_cast<uint32_t>(v);
    }
  }
  return 0U;
}

bool JsonBoolOrDefault(const nlohmann::json& j, const char* key, bool fallback) {
  const auto it = j.find(key);
  if (it != j.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return fallback;
}

}  // namespace

std::optional<ControlShimStatus> QueryControlShimStatus(std::string_view socket_path,
                                                        std::chrono::milliseconds timeout) {
  sockaddr_un addr{};
  if (socket_path.empty() || socket_path.size() >= sizeof(addr.sun_path)) {
    return std::nullopt;
  }

  base::UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!fd.Valid()) {
    return std::nullopt;
  }

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
  addr.sun_path[socket_path.size()] = '\0';

  const auto clamped_timeout =
      std::chrono::milliseconds{std::clamp<int64_t>(timeout.count(), 50, 10000)};
  const auto deadline = std::chrono::steady_clock::now() + clamped_timeout;

  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    if (errno != EINPROGRESS && errno != EAGAIN) {
      return std::nullopt;
    }
    if (!WaitForFd(fd.Get(), POLLOUT, deadline)) {
      return std::nullopt;
    }
    int sock_err = 0;
    socklen_t sock_err_len = sizeof(sock_err);
    if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &sock_err, &sock_err_len) != 0 ||
        sock_err != 0) {
      return std::nullopt;
    }
  }

  constexpr std::string_view kQuery = "status\n";
  size_t sent = 0U;
  while (sent < kQuery.size()) {
    const ssize_t n =
        ::send(fd.Get(), kQuery.data() + sent, kQuery.size() - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!WaitForFd(fd.Get(), POLLOUT, deadline)) {
        return std::nullopt;
      }
      continue;
    }
    return std::nullopt;
  }

  std::string reply;
  std::array<char, 4096> chunk{};
  while (reply.size() < kMaxShimReplyBytes) {
    const ssize_t n = ::recv(fd.Get(), chunk.data(), chunk.size(), 0);
    if (n > 0) {
      const size_t take = std::min(static_cast<size_t>(n), kMaxShimReplyBytes - reply.size());
      reply.append(chunk.data(), take);
      if (reply.find('\n') != std::string::npos) {
        break;
      }
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (!WaitForFd(fd.Get(), POLLIN, deadline)) {
        return std::nullopt;
      }
      continue;
    }
    return std::nullopt;
  }

  const size_t nl = reply.find('\n');
  if (nl != std::string::npos) {
    reply.resize(nl);
  }
  while (!reply.empty() && (reply.back() == '\r' || reply.back() == ' ')) {
    reply.pop_back();
  }
  if (reply.empty()) {
    return std::nullopt;
  }

  const auto parsed = nlohmann::json::parse(reply.begin(), reply.end(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::nullopt;
  }

  ControlShimStatus st{};
  st.running = JsonBoolOrDefault(parsed, "running", false);
  st.service_id = JsonStringOrEmpty(parsed, "service_id");
  st.service_version = JsonStringOrEmpty(parsed, "service_version");
  st.server_version = JsonStringOrEmpty(parsed, "server_version");
  st.region = JsonStringOrEmpty(parsed, "region");
  st.pipe_path = JsonStringOrEmpty(parsed, "pipe_path");
  st.frame_socket_path = JsonStringOrEmpty(parsed, "frame_socket_path");
  st.manual_detect_port = JsonUint32OrZero(parsed, "manual_detect_port");
  st.major_service_port = JsonUint32OrZero(parsed, "major_service_port");
  st.local_clients = JsonUint32OrZero(parsed, "local_clients");
  st.connected_peers = JsonUint32OrZero(parsed, "connected_peers");
  st.session_active = JsonBoolOrDefault(parsed, "session_active", false);
  st.primary_client_attached =
      JsonBoolOrDefault(parsed, "primary_client_attached", st.local_clients > 0U);
  st.connect_state = JsonStringOrEmpty(parsed, "connect_state");
  st.encoder_backend = JsonStringOrEmpty(parsed, "encoder_backend");
  if (const auto it = parsed.find("peers"); it != parsed.end() && it->is_array()) {
    st.peers = *it;
    if (st.connected_peers == 0U && !st.peers.empty()) {
      st.connected_peers = static_cast<uint32_t>(st.peers.size());
    }
  }
  st.raw_json = parsed;
  return st;
}

}  // namespace openpico::cli
