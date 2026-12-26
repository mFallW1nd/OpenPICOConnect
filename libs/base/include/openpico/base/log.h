#pragma once

#include <memory>
#include <string_view>

#include <spdlog/spdlog.h>

namespace openpico::base {

// Initializes (or reconfigures) the default process logger. Thread-safe.
void InitLogging(std::string_view logger_name = "openpico",
                 spdlog::level::level_enum level = spdlog::level::info);

// Returns the shared process logger (lazily created on first use).
std::shared_ptr<spdlog::logger> GetLogger();

// Adjusts runtime verbosity on the shared logger.
void SetLogLevel(spdlog::level::level_enum level);

}  // namespace openpico::base

#define OPENPICO_LOG_TRACE(...) ::openpico::base::GetLogger()->trace(__VA_ARGS__)
#define OPENPICO_LOG_DEBUG(...) ::openpico::base::GetLogger()->debug(__VA_ARGS__)
#define OPENPICO_LOG_INFO(...) ::openpico::base::GetLogger()->info(__VA_ARGS__)
#define OPENPICO_LOG_WARN(...) ::openpico::base::GetLogger()->warn(__VA_ARGS__)
#define OPENPICO_LOG_ERROR(...) ::openpico::base::GetLogger()->error(__VA_ARGS__)
#define OPENPICO_LOG_CRITICAL(...) ::openpico::base::GetLogger()->critical(__VA_ARGS__)
