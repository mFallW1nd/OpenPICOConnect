#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "openpico/cli/cli_types.h"
#include "openpico/cli/ipc_commands.h"
#include "openpico/common/hardware_auto_tune.h"

namespace openpico::cli {

struct OptimalConfigChange {
  std::string section;
  std::string key;
  nlohmann::json current_value;
  nlohmann::json recommended_value;
};

// Probes local host GPU, VRAM, CPU cores, RAM, hardware video encoders, LAN/Wi-Fi link,
// and active ControlShim peer state (applying --usb / --hmd overrides).
[[nodiscard]] common::HardwareProfileInput ProbeLiveHardwareProfile(
    const CliOptions& opts, const CliRuntimeConfig& runtime = {});

// Resolves default settings.json path ($XDG_CONFIG_HOME/openpicoconnect/settings.json
// or ~/.config/openpicoconnect/settings.json).
[[nodiscard]] std::string ResolveDefaultSettingsPath();

// Maps OptimalStreamingRecommendation to canonical SettingsStore resolution tier key
// ("smooth"|"sd"|"hd"|"ultra"|"uhd"|"uhdplus") matching ResolutionToPerEyePixels().
[[nodiscard]] std::string NormalizeResolutionForSettings(
    const common::OptimalStreamingRecommendation& rec) noexcept;

// Executes `openpico-cli optimize [--dry-run] [--json] [--usb] [--hmd <model>] [--config <path>]`.
[[nodiscard]] CommandResult RunOptimizeCommand(const CliOptions& opts,
                                               const CliRuntimeConfig& runtime = {});

}  // namespace openpico::cli
