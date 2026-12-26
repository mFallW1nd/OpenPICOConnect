#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "openpico/cli/ipc_commands.h"

namespace openpico::cli {

struct LogsExportSummary {
  std::string output_path;
  bool archive = false;
  uint32_t exported_files = 0U;
  uint64_t total_bytes = 0U;
  std::vector<std::string> files;
  std::vector<std::string> notes;
};

[[nodiscard]] CommandResult RunLogsExportCommand(const CliOptions& opts,
                                                 const CliRuntimeConfig& runtime = {});

}  // namespace openpico::cli
