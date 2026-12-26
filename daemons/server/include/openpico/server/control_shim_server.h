#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/task_queue.h"

namespace openpico::server {

inline constexpr size_t kMaxControlShimClients = 16U;
inline constexpr auto kDefaultControlShimIoTimeout = std::chrono::milliseconds(1000);
inline constexpr auto kControlShimAcceptBackoff = std::chrono::milliseconds(50);

// Linux compatibility shim for upstream macOS ControlServer (/tmp/ps_server_control_swan).
// Serves line-oriented ASCII commands over AF_UNIX/SOCK_STREAM with chmod 0600:
//   - "check_permission microphone"   -> "authorized\n"
//   - "request_permission microphone" -> "success\n"
//   - "status"                        -> JSON status summary from status_provider
//   - unknown                         -> "failed command-not-implement\n"
class ControlShimServer {
 public:
  using StatusProviderFn = std::function<std::string()>;

  explicit ControlShimServer(
      std::string socket_path, std::shared_ptr<base::TaskQueue> task_queue = nullptr,
      StatusProviderFn status_provider = {},
      std::chrono::milliseconds client_io_timeout = kDefaultControlShimIoTimeout);
  ~ControlShimServer();

  ControlShimServer(const ControlShimServer&) = delete;
  ControlShimServer& operator=(const ControlShimServer&) = delete;

  bool Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] size_t ActiveClientCount() const noexcept;
  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }

  // Pure line handler exposed for direct unit tests.
  [[nodiscard]] std::string HandleCommandLine(std::string_view line) const;

 private:
  using UnixSocket = boost::asio::local::stream_protocol::socket;

  struct SharedState {
    SharedState(std::string path, std::shared_ptr<base::TaskQueue> tq, bool owns_tq,
                StatusProviderFn provider, std::chrono::milliseconds io_timeout);

    std::string socket_path;
    bool owns_task_queue = false;
    std::shared_ptr<base::TaskQueue> task_queue;
    boost::asio::strand<boost::asio::any_io_executor> strand;
    mutable std::mutex io_mutex;
    boost::asio::local::stream_protocol::acceptor acceptor;
    boost::asio::steady_timer accept_retry_timer;
    std::unordered_set<std::shared_ptr<UnixSocket>> active_clients;
    StatusProviderFn status_provider;
    std::chrono::milliseconds client_io_timeout;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> cap_reject_count{0U};
  };

  static void CloseAll(const std::shared_ptr<SharedState>& state);
  static void StartAccept(const std::shared_ptr<SharedState>& state);
  static void HandleClientSocket(const std::shared_ptr<SharedState>& state,
                                 std::shared_ptr<UnixSocket> socket);
  static std::string EvaluateCommand(const StatusProviderFn& provider, std::string_view line);

  std::string socket_path_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::server
