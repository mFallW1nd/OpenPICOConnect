#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "openpico/base/log.h"
#include "openpico/server/server_cli.h"
#include "openpico/server/streaming_service_daemon.h"

namespace {

volatile std::sig_atomic_t g_shutdown_requested = 0;

void HandleSignal(int /*sig*/) {
  g_shutdown_requested = 1;
}

}  // namespace

int main(int argc, char* argv[]) {
  const char* env_region = std::getenv("PICO_REGION");
  auto parsed = openpico::server::ParseServerCliArgs(
      argc, argv, env_region != nullptr ? std::string_view(env_region) : std::string_view{});
  if (!parsed) {
    std::cerr << "Error: " << parsed.error() << "\n\n"
              << openpico::server::FormatServerHelpText();
    return 2;
  }

  const auto& opts = *parsed;
  if (opts.show_help) {
    std::cout << openpico::server::FormatServerHelpText();
    return 0;
  }
  if (opts.show_version) {
    std::cout << openpico::server::FormatServerVersionText();
    return 0;
  }

  openpico::base::InitLogging("openpico-server", opts.log_level);

  auto cfg = openpico::server::StreamingServiceDaemonConfig::FromCliOptions(opts);
  cfg.acquire_instance_lock = true;

  openpico::server::StreamingServiceDaemon daemon(std::move(cfg));
  const auto start_res = daemon.Start();
  if (!start_res.ok()) {
    OPENPICO_LOG_ERROR("openpico-server failed to start: {}", start_res.ToString());
    return 1;
  }

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);
  std::signal(SIGPIPE, SIG_IGN);

  OPENPICO_LOG_INFO("openpico-server listening on {} (frame_ipc={}, region={}, service_id={})",
                    daemon.ResolvedPipePath(),
                    daemon.ResolvedFrameSocketPath().empty() ? "disabled"
                                                             : daemon.ResolvedFrameSocketPath(),
                    opts.region, daemon.LocalServiceId());

  while (g_shutdown_requested == 0 && daemon.IsRunning()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  OPENPICO_LOG_INFO("openpico-server shutting down cleanly...");
  daemon.Stop();
  return 0;
}
