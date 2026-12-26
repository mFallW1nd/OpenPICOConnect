#pragma once

#include <nlohmann/json.hpp>

#include "openpico/cli/cli_types.h"

namespace openpico::cli {

struct CommandResult {
  int exit_code = kExitOk;
  std::string human_output;
  nlohmann::json json_output = nlohmann::json::object();
};

// Executes daemon IPC subcommands via ControlShimServer / PICOConnectExternal.
[[nodiscard]] CommandResult RunStatusCommand(const CliOptions& opts,
                                             const CliRuntimeConfig& runtime = {});
[[nodiscard]] CommandResult RunConnectCommand(const CliOptions& opts);
[[nodiscard]] CommandResult RunDisconnectCommand(const CliOptions& opts);
[[nodiscard]] CommandResult RunPairCommand(const CliOptions& opts);
[[nodiscard]] CommandResult RunStreamCommand(const CliOptions& opts);
[[nodiscard]] CommandResult RunAudioCommand(const CliOptions& opts);
[[nodiscard]] CommandResult RunSendEventCommand(const CliOptions& opts);

// Builds exact ChangeAudioConfig JSON payload (WP-6 §3 & AudioDeviceManager parity).
[[nodiscard]] nlohmann::json BuildAudioConfigJson(const CliOptions& opts);

// Builds exact ChangeConfigEvent JSON payload for stream codec/bitrate updates (WP-8/WP-9).
[[nodiscard]] nlohmann::json BuildStreamConfigJson(const CliOptions& opts);

}  // namespace openpico::cli
