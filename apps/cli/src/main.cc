#include <cstdlib>
#include <iostream>
#include <string_view>
#include <vector>

#include <spdlog/spdlog.h>

#include "openpico/base/log.h"
#include "openpico/cli/cli_app.h"

int main(int argc, char** argv) {
  // Silence noisy libva driver-load info banners on stderr unless user overrides.
  (void)::setenv("LIBVA_MESSAGING_LEVEL", "0", 0);

  // Route BOTH openpico::base::GetLogger() (OPENPICO_LOG_*) and spdlog::default_logger()
  // to stderr at error level so stdout and --json stderr stay clean of INFO/WARN noise.
  openpico::base::InitLogging("openpico_cli_stderr", spdlog::level::err);
  spdlog::set_default_logger(openpico::base::GetLogger());
  spdlog::set_level(spdlog::level::err);

  std::vector<std::string_view> args;
  if (argc > 1) {
    args.reserve(static_cast<size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
      args.emplace_back(argv[i]);
    }
  }

  openpico::cli::CliRuntimeConfig runtime{};
  if (argc > 0 && argv[0] != nullptr) {
    runtime.argv0 = argv[0];
  }
  return openpico::cli::RunCli(args, openpico::cli::CliIo{&std::cout, &std::cerr}, runtime);
}
