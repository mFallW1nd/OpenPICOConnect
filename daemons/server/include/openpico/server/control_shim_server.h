#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/strand.hpp>

#include "openpico/base/task_queue.h"

namespace openpico::server {

// Linux compatibility shim for upstream macOS ControlServer (/tmp/ps_server_control_swan).
// Serves line-oriented ASCII commands over AF_UNIX/SOCK_STREAM with chmod 0600:
//   - "check_permission microphone"   -> "authorized\n"
//   - "request_permission microphone" -> "success\n"
//   - "status"                        -> JSON status summary from status_provider
//   - unknown                         -> "failed command-not-implement\n"
class ControlShimServer {
 public:
  using StatusProviderFn = std::function<std::string()>;

  explicit ControlShimServer(std::string socket_path,
                             std::shared_ptr<base::TaskQueue> task_queue = nullptr,
                             StatusProviderFn status_provider = {});
  ~ControlShimServer();

  ControlShimServer(const ControlShimServer&) = delete;
  ControlShimServer& operator=(const ControlShimServer&) = delete;

  bool Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }

  // Pure line handler exposed for direct unit tests.
  [[nodiscard]] std::string HandleCommandLine(std::string_view line) const;

 private:
  struct SharedState {
    SharedState(std::string path, std::shared_ptr<base::TaskQueue> tq, bool owns_tq,
                StatusProviderFn provider);

    std::string socket_path;
    bool owns_task_queue = false;
    std::shared_ptr<base::TaskQueue> task_queue;
    boost::asio::strand<boost::asio::any_io_executor> strand;
    boost::asio::local::stream_protocol::acceptor acceptor;
    StatusProviderFn status_provider;
    std::atomic<bool> running{false};
  };

  static void StartAccept(const std::shared_ptr<SharedState>& state);
  static void HandleClientSocket(
      const std::shared_ptr<SharedState>& state,
      std::shared_ptr<boost::asio::local::stream_protocol::socket> socket);
  static std::string EvaluateCommand(const StatusProviderFn& provider, std::string_view line);

  std::string socket_path_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::server
