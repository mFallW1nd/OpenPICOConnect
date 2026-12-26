#include "openpico/protocol/remote_config_manager.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"

namespace openpico::protocol {
namespace {

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs) noexcept {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t i = 0; i < lhs.size(); ++i) {
    const auto a = static_cast<unsigned char>(lhs[i]);
    const auto b = static_cast<unsigned char>(rhs[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool IsUnreservedQueryChar(unsigned char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
         ch == '-' || ch == '_' || ch == '.' || ch == '~';
}

}  // namespace

std::string_view GetRemoteConfigBaseUrl(std::string_view region) noexcept {
  if (EqualsIgnoreCaseAscii(region, "CN")) {
    return kRemoteConfigBaseUrlCn;
  }
  if (EqualsIgnoreCaseAscii(region, "TTP")) {
    return kRemoteConfigBaseUrlTtp;
  }
  return kRemoteConfigBaseUrlGlobal;
}

bool IsValidRemoteConfigIdentity(std::string_view value) noexcept {
  return !value.empty() && value != "0" && value != "invalid";
}

std::string ValidatePublishVersion(std::string_view publish_version) {
  if (publish_version.empty()) {
    return std::string(kRemoteConfigDefaultPublishVersion);
  }

  int dot_count = 0;
  size_t segment_len = 0;
  for (char ch : publish_version) {
    if (ch == '.') {
      if (segment_len == 0U) {
        return std::string(kRemoteConfigDefaultPublishVersion);
      }
      ++dot_count;
      segment_len = 0U;
    } else if (ch >= '0' && ch <= '9') {
      ++segment_len;
    } else {
      return std::string(kRemoteConfigDefaultPublishVersion);
    }
  }

  if (dot_count != 3 || segment_len == 0U) {
    return std::string(kRemoteConfigDefaultPublishVersion);
  }
  return std::string(publish_version);
}

std::string EncodeQueryValue(std::string_view value) {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size());

  for (char raw : value) {
    const auto ch = static_cast<unsigned char>(raw);
    if (IsUnreservedQueryChar(ch)) {
      out.push_back(raw);
    } else {
      out.push_back('%');
      out.push_back(kHexDigits[(ch >> 4U) & 0x0FU]);
      out.push_back(kHexDigits[ch & 0x0FU]);
    }
  }
  return out;
}

std::string BuildRemoteConfigRequestUrl(std::string_view region, std::string_view hmd_device_id,
                                        std::string_view user_id, std::string_view publish_version,
                                        std::string_view pc_device_id, std::string_view platform) {
  std::string url(GetRemoteConfigBaseUrl(region));
  const std::string_view eff_platform = platform.empty() ? kRemoteConfigDefaultPlatform : platform;

  if (IsValidRemoteConfigIdentity(hmd_device_id)) {
    url.append("&device_id=");
    url.append(EncodeQueryValue(hmd_device_id));
  }
  if (IsValidRemoteConfigIdentity(user_id)) {
    url.append("&user_id=");
    url.append(EncodeQueryValue(user_id));
  }

  url.append("&publish_version=");
  url.append(EncodeQueryValue(ValidatePublishVersion(publish_version)));

  url.append("&platform=");
  url.append(EncodeQueryValue(eff_platform));

  if (IsValidRemoteConfigIdentity(pc_device_id)) {
    url.append("&pc_device_id=");
    url.append(EncodeQueryValue(pc_device_id));
  }
  return url;
}

std::filesystem::path DefaultRemoteConfigPath() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
    return std::filesystem::path(xdg) / "openpicoconnect" / "remote_config.json";
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return std::filesystem::path(home) / ".config" / "openpicoconnect" / "remote_config.json";
  }
  return std::filesystem::path(".config") / "openpicoconnect" / "remote_config.json";
}

RemoteConfigManager::RemoteConfigManager(RemoteConfigManagerConfig config,
                                         common::RemoteConfigStore* store)
    : config_(std::move(config)),
      store_(store != nullptr ? store : &common::RemoteConfigStore::GetInstance()) {
  if (config_.cache_file_path.empty()) {
    config_.cache_file_path = DefaultRemoteConfigPath();
  }
  if (config_.platform.empty()) {
    config_.platform = std::string(kRemoteConfigDefaultPlatform);
  }
  if (config_.max_attempts == 0U) {
    config_.max_attempts = 1U;
  }
  publish_version_ = ValidatePublishVersion(config_.publish_version);
}

void RemoteConfigManager::SetUpdatedCallback(UpdatedCallback cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  updated_cb_ = std::move(cb);
}

void RemoteConfigManager::SetHttpFetcher(HttpFetchFn fetcher) {
  std::lock_guard<std::mutex> lock(mutex_);
  http_fetcher_ = std::move(fetcher);
}

common::Result RemoteConfigManager::Initialize() {
  std::error_code ec;
  if (!std::filesystem::exists(config_.cache_file_path, ec) || ec) {
    return common::errors::kOk;
  }

  if (store_ != nullptr && !store_->UpdateFromFile(config_.cache_file_path)) {
    OPENPICO_LOG_WARN("[REMOTE_CONFIG] Cached remote config at {} failed validation",
                      config_.cache_file_path.string());
    return common::Result(common::kDomainService, common::errors::service::kInvalidParam.local_code,
                          "Invalid cached remote config JSON");
  }
  return common::errors::kOk;
}

void RemoteConfigManager::UpdateHmdDeviceId(std::string_view hmd_device_id) {
  if (!IsValidRemoteConfigIdentity(hmd_device_id)) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  hmd_device_id_.assign(hmd_device_id);
}

void RemoteConfigManager::UpdateUserId(std::string_view user_id) {
  if (!IsValidRemoteConfigIdentity(user_id)) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  user_id_.assign(user_id);
}

void RemoteConfigManager::UpdatePublishVersion(std::string_view publish_version) {
  std::lock_guard<std::mutex> lock(mutex_);
  publish_version_ = ValidatePublishVersion(publish_version);
}

common::Result RemoteConfigManager::ApplyAndPersistJson(std::string_view json_text) {
  if (!ValidateSettingsEnvelope(json_text)) {
    return common::Result(common::kDomainService, common::errors::service::kInvalidParam.local_code,
                          "Remote config JSON missing data.settings object");
  }

  const common::Result write_res = WriteFileAtomically(json_text);
  if (!write_res.ok()) {
    return write_res;
  }

  if (store_ != nullptr && !store_->UpdateFromJsonString(json_text)) {
    return common::Result(common::kDomainService, common::errors::service::kInvalidParam.local_code,
                          "RemoteConfigStore rejected payload");
  }

  UpdatedCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cb = updated_cb_;
  }
  if (cb != nullptr) {
    cb(config_.cache_file_path);
  }
  return common::errors::kOk;
}

common::Result RemoteConfigManager::FetchRemoteConfig(bool force_update, int64_t now_ms) {
  HttpFetchFn fetcher;
  std::string url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.opt_in_network_fetch || http_fetcher_ == nullptr) {
      return common::errors::kOk;
    }
    if (!force_update && has_fetched_ && (now_ms - last_fetch_ms_) < config_.cooldown_ms) {
      return common::errors::kOk;
    }
    has_fetched_ = true;
    last_fetch_ms_ = now_ms;
    fetcher = http_fetcher_;
    url = BuildRemoteConfigRequestUrl(config_.region, hmd_device_id_, user_id_, publish_version_,
                                      config_.pc_device_id, config_.platform);
  }

  common::HttpRequest req{};
  req.method = common::HttpMethod::kGet;
  req.url = std::move(url);
  req.timeout_ms = config_.http_timeout_ms;
  req.follow_redirects = true;

  common::Result last_error = common::errors::service::kTransportError;
  for (uint32_t attempt = 0; attempt < config_.max_attempts; ++attempt) {
    const common::HttpResponse resp = fetcher(req);
    if (!resp.error_message.empty()) {
      last_error =
          common::Result(common::kDomainService,
                         common::errors::service::kTransportError.local_code, resp.error_message);
      continue;
    }

    if (resp.status_code < 200 || resp.status_code >= 300) {
      last_error = common::Result(common::kDomainService,
                                  common::errors::service::kTransportError.local_code,
                                  "Remote config HTTP error");
      if (!IsRetryableHttpStatus(resp.status_code)) {
        return last_error;
      }
      continue;
    }

    const std::string_view body_view(reinterpret_cast<const char*>(resp.body.data()),
                                     resp.body.size());
    if (!ValidateSettingsEnvelope(body_view)) {
      last_error = common::Result(common::kDomainService,
                                  common::errors::service::kInvalidParam.local_code,
                                  "Remote config response JSON invalid");
      continue;
    }

    return ApplyAndPersistJson(body_view);
  }

  return last_error;
}

std::string RemoteConfigManager::BuildCurrentRequestUrl() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return BuildRemoteConfigRequestUrl(config_.region, hmd_device_id_, user_id_, publish_version_,
                                     config_.pc_device_id, config_.platform);
}

bool RemoteConfigManager::IsRetryableHttpStatus(int32_t status_code) noexcept {
  return status_code == 0 || status_code == 408 || status_code == 429 || status_code >= 500;
}

bool RemoteConfigManager::ValidateSettingsEnvelope(std::string_view json_text) noexcept {
  if (json_text.empty()) {
    return false;
  }
  const nlohmann::json parsed = nlohmann::json::parse(json_text, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  const auto data_it = parsed.find("data");
  if (data_it == parsed.end() || !data_it->is_object()) {
    return false;
  }
  const auto settings_it = data_it->find("settings");
  return settings_it != data_it->end() && settings_it->is_object();
}

common::Result RemoteConfigManager::WriteFileAtomically(std::string_view contents) const {
  std::error_code ec;
  const std::filesystem::path parent = config_.cache_file_path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return common::Result(common::kDomainService,
                            common::errors::service::kTransportError.local_code,
                            "Failed to create remote config directory");
    }
  }

  std::filesystem::path tmp_path = config_.cache_file_path;
  tmp_path += ".tmp";

  {
    std::ofstream ofs(tmp_path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return common::Result(common::kDomainService,
                            common::errors::service::kTransportError.local_code,
                            "Failed to open temp remote config file");
    }
    ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    ofs.flush();
    if (!ofs.good()) {
      std::filesystem::remove(tmp_path, ec);
      return common::Result(common::kDomainService,
                            common::errors::service::kTransportError.local_code,
                            "Failed to write temp remote config file");
    }
  }

  std::filesystem::rename(tmp_path, config_.cache_file_path, ec);
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    return common::Result(common::kDomainService,
                          common::errors::service::kTransportError.local_code,
                          "Failed to atomically rename remote config file");
  }
  return common::errors::kOk;
}

}  // namespace openpico::protocol
