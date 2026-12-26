#include "openpico/common/remote_config_store.h"

#include <fstream>
#include <mutex>
#include <sstream>

#include <nlohmann/json.hpp>

namespace openpico::common {
namespace {

void FlattenJsonObject(const nlohmann::json& node, const std::string& prefix,
                       std::unordered_map<std::string, std::string>& out) {
  if (node.is_object()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      std::string next_key =
          prefix.empty() ? it.key() : (prefix + RemoteConfigStore::kPathDelimiter + it.key());
      FlattenJsonObject(it.value(), next_key, out);
    }
    return;
  }
  if (!prefix.empty()) {
    out[prefix] = node.dump();
  }
}

}  // namespace

RemoteConfigStore& RemoteConfigStore::GetInstance() {
  static RemoteConfigStore instance;
  return instance;
}

std::string RemoteConfigStore::JoinPath(std::span<const std::string_view> parts) {
  std::string result;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0u) {
      result.push_back(kPathDelimiter);
    }
    result.append(parts[i]);
  }
  return result;
}

bool RemoteConfigStore::UpdateFromJsonString(std::string_view json_text) {
  const nlohmann::json parsed =
      nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  const auto data_it = parsed.find("data");
  if (data_it == parsed.end() || !data_it->is_object()) {
    return false;
  }
  const auto settings_it = data_it->find("settings");
  if (settings_it == data_it->end() || !settings_it->is_object()) {
    return false;
  }

  std::unordered_map<std::string, std::string> next_flat;
  std::unordered_map<std::string, bool> next_switches;

  FlattenJsonObject(*settings_it, "", next_flat);

  const auto sw_it = settings_it->find(std::string(kCodeSwitchPath));
  if (sw_it != settings_it->end() && sw_it->is_object()) {
    for (auto it = sw_it->begin(); it != sw_it->end(); ++it) {
      if (it.value().is_boolean()) {
        next_switches[it.key()] = it.value().get<bool>();
      }
    }
  }

  std::unique_lock lock(mutex_);
  flattened_values_ = std::move(next_flat);
  code_switches_ = std::move(next_switches);
  return true;
}

bool RemoteConfigStore::UpdateFromFile(const std::filesystem::path& file_path) {
  std::ifstream ifs(file_path, std::ios::in | std::ios::binary);
  if (!ifs.is_open()) {
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return UpdateFromJsonString(oss.str());
}

void RemoteConfigStore::Clear() {
  std::unique_lock lock(mutex_);
  flattened_values_.clear();
  code_switches_.clear();
}

std::string RemoteConfigStore::GetJsonValue(std::string_view pipe_path,
                                            std::string_view default_val) const {
  std::shared_lock lock(mutex_);
  const auto it = flattened_values_.find(std::string(pipe_path));
  if (it == flattened_values_.end()) {
    return std::string(default_val);
  }
  return it->second;
}

std::string RemoteConfigStore::GetJsonValue(std::span<const std::string_view> path_parts,
                                            std::string_view default_val) const {
  return GetJsonValue(JoinPath(path_parts), default_val);
}

bool RemoteConfigStore::GetBool(std::string_view pipe_path, bool default_val) const {
  const std::string raw = GetJsonValue(pipe_path);
  if (raw.empty()) {
    return default_val;
  }
  const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_boolean()) {
    return parsed.get<bool>();
  }
  return default_val;
}

int64_t RemoteConfigStore::GetInt(std::string_view pipe_path, int64_t default_val) const {
  const std::string raw = GetJsonValue(pipe_path);
  if (raw.empty()) {
    return default_val;
  }
  const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_number_integer()) {
    return parsed.get<int64_t>();
  }
  return default_val;
}

double RemoteConfigStore::GetDouble(std::string_view pipe_path, double default_val) const {
  const std::string raw = GetJsonValue(pipe_path);
  if (raw.empty()) {
    return default_val;
  }
  const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_number()) {
    return parsed.get<double>();
  }
  return default_val;
}

std::string RemoteConfigStore::GetString(std::string_view pipe_path,
                                         std::string_view default_val) const {
  const std::string raw = GetJsonValue(pipe_path);
  if (raw.empty()) {
    return std::string(default_val);
  }
  const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_string()) {
    return parsed.get<std::string>();
  }
  return std::string(default_val);
}

bool RemoteConfigStore::IsCodeSwitchEnabled(std::string_view key, bool default_val) const {
  std::shared_lock lock(mutex_);
  const auto it = code_switches_.find(std::string(key));
  if (it == code_switches_.end()) {
    return default_val;
  }
  return it->second;
}

RemoteConfigStore::Snapshot RemoteConfigStore::GetSnapshot() const {
  std::shared_lock lock(mutex_);
  return Snapshot{
      .flattened_values = flattened_values_,
      .code_switches = code_switches_,
  };
}

}  // namespace openpico::common
