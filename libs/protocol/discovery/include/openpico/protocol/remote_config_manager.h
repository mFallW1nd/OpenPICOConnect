#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

#include "openpico/common/models.h"
#include "openpico/common/remote_config_store.h"
#include "openpico/common/result.h"

namespace openpico::protocol {

// Exact upstream regional RemoteConfig endpoints (WP-3 §5.3, GetRequestBaseUrl 0x10005cfd4).
// Clean-room Linux policy: opt-in only; ZERO unsolicited cloud HTTP traffic by default.
inline constexpr std::string_view kRemoteConfigBaseUrlCn =
    "https://pico-setting-cn.picovr.com/service/settings/v3/?aid=329406";
inline constexpr std::string_view kRemoteConfigBaseUrlGlobal =
    "https://setting-global-api.picovr.com/service/settings/v3/?aid=935152";
inline constexpr std::string_view kRemoteConfigBaseUrlTtp =
    "https://setting-api-us.picoxr.us/service/settings/v3/?aid=935152";
inline constexpr std::string_view kRemoteConfigDefaultPlatform = "linux";
inline constexpr std::string_view kRemoteConfigMacPlatform = "mac";
inline constexpr std::string_view kRemoteConfigDefaultPublishVersion = "0.0.0.0";

inline constexpr int64_t kRemoteConfigCooldownMs = 5000;
inline constexpr uint32_t kRemoteConfigHttpTimeoutMs = 10000U;
inline constexpr uint32_t kRemoteConfigMaxAttempts = 3U;
inline constexpr uint32_t kRemoteConfigRetryDelayMs = 2000U;

// Selects regional base URL ("CN"/"cn" -> CN, "TTP"/"ttp" -> TTP, else Global).
[[nodiscard]] std::string_view GetRemoteConfigBaseUrl(std::string_view region) noexcept;

// Rejects empty, "0", and "invalid" (matching RemoteConfigManager::IsValidIdentity).
[[nodiscard]] bool IsValidRemoteConfigIdentity(std::string_view value) noexcept;

// Validates strict 4-part dotted digits (^\d+\.\d+\.\d+\.\d+$); falls back to "0.0.0.0".
[[nodiscard]] std::string ValidatePublishVersion(std::string_view publish_version);

// RFC 3986 query value percent-encoder (matching ps_common::remote_config::EncodeQueryValue).
[[nodiscard]] std::string EncodeQueryValue(std::string_view value);

// Builds exact settings v3 request URL (matching BuildRequestUrl @ 0x10005fe44).
[[nodiscard]] std::string BuildRemoteConfigRequestUrl(
    std::string_view region, std::string_view hmd_device_id, std::string_view user_id,
    std::string_view publish_version, std::string_view pc_device_id,
    std::string_view platform = kRemoteConfigDefaultPlatform);

// Resolves XDG path: $XDG_CONFIG_HOME/openpicoconnect/remote_config.json or
// $HOME/.config/openpicoconnect/remote_config.json.
[[nodiscard]] std::filesystem::path DefaultRemoteConfigPath();

struct RemoteConfigManagerConfig {
  std::filesystem::path cache_file_path;  // Defaults to DefaultRemoteConfigPath() if empty
  std::string region = "OVERSEA";
  std::string platform = std::string(kRemoteConfigDefaultPlatform);
  std::string pc_device_id;
  std::string publish_version = std::string(kRemoteConfigDefaultPublishVersion);
  bool opt_in_network_fetch = false;  // Strictly OFF by default (zero unsolicited network calls)
  int64_t cooldown_ms = kRemoteConfigCooldownMs;
  uint32_t http_timeout_ms = kRemoteConfigHttpTimeoutMs;
  uint32_t max_attempts = kRemoteConfigMaxAttempts;
};

// Offline-first XDG remote config cache manager hydrating common::RemoteConfigStore.
class RemoteConfigManager {
 public:
  using UpdatedCallback = std::function<void(const std::filesystem::path& file_path)>;
  using HttpFetchFn = std::function<common::HttpResponse(const common::HttpRequest&)>;

  explicit RemoteConfigManager(
      RemoteConfigManagerConfig config = {},
      common::RemoteConfigStore* store = &common::RemoteConfigStore::GetInstance());

  void SetUpdatedCallback(UpdatedCallback cb);
  void SetHttpFetcher(HttpFetchFn fetcher);

  // Hydrates RemoteConfigStore from cache_file_path if present. Succeeds offline if missing.
  common::Result Initialize();

  void UpdateHmdDeviceId(std::string_view hmd_device_id);
  void UpdateUserId(std::string_view user_id);
  void UpdatePublishVersion(std::string_view publish_version);

  // Validates { "data": { "settings": { ... } } }, writes atomically via .tmp + rename(),
  // updates RemoteConfigStore, and fires UpdatedCallback.
  common::Result ApplyAndPersistJson(std::string_view json_text);

  // Opt-in remote refresh using injected HttpFetchFn. When opt_in_network_fetch is false or no
  // fetcher is set, returns kOk without making any network requests.
  common::Result FetchRemoteConfig(bool force_update, int64_t now_ms);

  [[nodiscard]] const std::filesystem::path& CacheFilePath() const noexcept {
    return config_.cache_file_path;
  }
  [[nodiscard]] std::string BuildCurrentRequestUrl() const;
  [[nodiscard]] common::RemoteConfigStore* Store() const noexcept { return store_; }

 private:
  [[nodiscard]] static bool IsRetryableHttpStatus(int32_t status_code) noexcept;
  [[nodiscard]] static bool ValidateSettingsEnvelope(std::string_view json_text) noexcept;
  common::Result WriteFileAtomically(std::string_view contents) const;

  RemoteConfigManagerConfig config_;
  common::RemoteConfigStore* store_ = nullptr;

  mutable std::mutex mutex_;
  std::string hmd_device_id_;
  std::string user_id_;
  std::string publish_version_;
  int64_t last_fetch_ms_ = 0;
  bool has_fetched_ = false;
  UpdatedCallback updated_cb_;
  HttpFetchFn http_fetcher_;
};

}  // namespace openpico::protocol
