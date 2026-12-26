#pragma once

#include <span>
#include <string_view>

#include "openpico/cli/cli_types.h"

namespace openpico::cli {

// Main testable entrypoint for openpico-cli (args exclude argv[0]).
[[nodiscard]] int RunCli(std::span<const std::string_view> args, CliIo io = {},
                         const CliRuntimeConfig& runtime = {});

}  // namespace openpico::cli
