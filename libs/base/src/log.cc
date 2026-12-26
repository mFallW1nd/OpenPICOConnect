#include "openpico/base/log.h"

#include <mutex>
#include <string>

#include <spdlog/sinks/stdout_color_sinks.h>

namespace openpico::base {
namespace {

std::mutex& LoggerMutex() {
  static std::mutex mtx;
  return mtx;
}

std::shared_ptr<spdlog::logger>& LoggerSlot() {
  static std::shared_ptr<spdlog::logger> logger;
  return logger;
}

std::shared_ptr<spdlog::logger> CreateDefaultLogger(std::string_view name,
                                                    spdlog::level::level_enum level) {
  std::string logger_name(name.empty() ? "openpico" : name);
  auto existing = spdlog::get(logger_name);
  if (existing != nullptr) {
    existing->set_level(level);
    return existing;
  }
  auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
  auto logger = std::make_shared<spdlog::logger>(logger_name, std::move(sink));
  logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%n] [%^%l%$] [t:%t] %v");
  logger->set_level(level);
  spdlog::register_logger(logger);
  return logger;
}

}  // namespace

void InitLogging(std::string_view logger_name, spdlog::level::level_enum level) {
  std::lock_guard<std::mutex> lock(LoggerMutex());
  LoggerSlot() = CreateDefaultLogger(logger_name, level);
}

std::shared_ptr<spdlog::logger> GetLogger() {
  std::lock_guard<std::mutex> lock(LoggerMutex());
  auto& slot = LoggerSlot();
  if (slot == nullptr) {
    slot = CreateDefaultLogger("openpico", spdlog::level::info);
  }
  return slot;
}

void SetLogLevel(spdlog::level::level_enum level) {
  GetLogger()->set_level(level);
}

}  // namespace openpico::base
