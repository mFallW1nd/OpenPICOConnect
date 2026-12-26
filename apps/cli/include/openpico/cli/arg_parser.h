#pragma once

#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "openpico/cli/cli_types.h"

namespace openpico::cli {

struct ParseError {
  std::string message;
  std::string hint;
};

// Parses CLI arguments (excluding argv[0]) into validated CliOptions.
// Returns ParseError on unknown commands/flags or invalid argument values (exit code 2).
[[nodiscard]] std::expected<CliOptions, ParseError> ParseCliArgs(
    std::span<const std::string_view> args);

// Formats full or subcommand-specific usage text.
[[nodiscard]] std::string FormatUsage(std::string_view topic = {});

}  // namespace openpico::cli
