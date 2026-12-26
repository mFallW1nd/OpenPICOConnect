#pragma once

#include <cstdint>
#include <filesystem>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace openpico::common {

// Thread-safe store mirroring upstream ps_common::RemoteConfigStore (WP-1 §4.4):
// - Parses JSON envelope { "data": { "settings": { ... } } }
// - Flattens nested objects with '|' delimiter (e.g. "a|b|c") storing nlohmann::json::dump()
// - Extracts boolean entries under "CodeSwitchFlag" into both code_switches_ and flattened map.
class RemoteConfigStore {
 public:
  static constexpr std::string_view kCodeSwitchPath = "CodeSwitchFlag";
  static constexpr char kPathDelimiter = '|';

  struct Snapshot {
    std::unordered_map<std::string, std::string> flattened_values;
    std::unordered_map<std::string, bool> code_switches;
  };

  RemoteConfigStore() = default;

  static RemoteConfigStore& GetInstance();

  // Atomically replaces stored snapshot on valid { "data": { "settings": { ... } } } JSON.
  bool UpdateFromJsonString(std::string_view json_text);
  bool UpdateFromFile(const std::filesystem::path& file_path);
  void Clear();

  [[nodiscard]] static std::string JoinPath(std::span<const std::string_view> parts);

  // Raw JSON-dumped value lookup (accepts already '|'-joined path or path segments).
  [[nodiscard]] std::string GetJsonValue(std::string_view pipe_path,
                                         std::string_view default_val = {}) const;
  [[nodiscard]] std::string GetJsonValue(std::span<const std::string_view> path_parts,
                                         std::string_view default_val = {}) const;

  // Typed getters parsing stored JSON scalar values with fallback defaults.
  [[nodiscard]] bool GetBool(std::string_view pipe_path, bool default_val = false) const;
  [[nodiscard]] int64_t GetInt(std::string_view pipe_path, int64_t default_val = 0) const;
  [[nodiscard]] double GetDouble(std::string_view pipe_path, double default_val = 0.0) const;
  [[nodiscard]] std::string GetString(std::string_view pipe_path,
                                      std::string_view default_val = {}) const;

  [[nodiscard]] bool IsCodeSwitchEnabled(std::string_view key, bool default_val = false) const;

  [[nodiscard]] Snapshot GetSnapshot() const;

 private:
  mutable std::shared_mutex mutex_;
  std::unordered_map<std::string, std::string> flattened_values_;
  std::unordered_map<std::string, bool> code_switches_;
};

}  // namespace openpico::common
