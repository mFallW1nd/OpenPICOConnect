#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "openpico/cli/ipc_commands.h"

namespace openpico::cli {

inline constexpr uint32_t kDefaultMaxLogExportFiles = 500U;
inline constexpr uint64_t kDefaultMaxLogExportBytes = 32ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kMaxSingleLogFileBytes = 8ULL * 1024ULL * 1024ULL;

struct LogsExportSummary {
  std::string output_path;
  bool archive = false;
  bool truncated = false;
  uint32_t exported_files = 0U;
  uint64_t total_bytes = 0U;
  std::vector<std::string> files;
  std::vector<std::string> notes;
};

[[nodiscard]] CommandResult RunLogsExportCommand(const CliOptions& opts,
                                                 const CliRuntimeConfig& runtime = {});

}  // namespace openpico::cli
