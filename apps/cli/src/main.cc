#include <cstdlib>
#include <iostream>
#include <string_view>
#include <vector>

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "openpico/cli/cli_app.h"

int main(int argc, char** argv) {
  // Silence noisy libva driver-load info banners on stderr unless user overrides.
  (void)::setenv("LIBVA_MESSAGING_LEVEL", "0", 0);

  // Route internal library logs to stderr at error level so stdout stays strictly
  // clean for both human tables and machine-readable `--json` output.
  auto err_logger = spdlog::stderr_color_mt("openpico_cli_stderr");
  err_logger->set_level(spdlog::level::err);
  spdlog::set_default_logger(err_logger);
  spdlog::set_level(spdlog::level::err);

  std::vector<std::string_view> args;
  if (argc > 1) {
    args.reserve(static_cast<size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
      args.emplace_back(argv[i]);
    }
  }

  return openpico::cli::RunCli(args, openpico::cli::CliIo{&std::cout, &std::cerr});
}
