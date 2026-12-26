#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openpico::shell {

struct ResolvedAsset {
  std::filesystem::path file_path;
  std::string mime_type;
  std::vector<uint8_t> bytes;
};

// Securely resolves openpico://app/... URIs against the static UI dist root.
// Rejects path traversal, backslashes, NUL bytes, non-app hosts, and symlink escapes.
class AssetResolver {
 public:
  static constexpr size_t kMaxCacheEntries = 128U;
  static constexpr size_t kMaxCacheBytes = 16U * 1024U * 1024U;
  static constexpr size_t kMaxSingleAssetBytes = 16U * 1024U * 1024U;

  explicit AssetResolver(std::filesystem::path ui_root);

  // Discovers the first existing UI dist directory containing index.html from:
  //   1) explicit cli_ui_dir (if non-empty)
  //   2) OPENPICO_UI_DIR environment variable
  //   3) build/repo-relative paths derived from executable_path and cwd
  //   4) /usr/share/openpicoconnect/ui
  [[nodiscard]] static std::filesystem::path DiscoverUiDir(
      const std::filesystem::path& cli_ui_dir = {},
      const std::filesystem::path& executable_path = {});

  [[nodiscard]] const std::filesystem::path& UiRoot() const noexcept { return ui_root_; }
  [[nodiscard]] bool HasIndexHtml() const noexcept;

  // Resolves an openpico://app/... URI to a verified canonical file path within UiRoot().
  [[nodiscard]] std::optional<std::filesystem::path> ResolveUriPath(
      std::string_view uri) const;

  // Reads a resolved URI asset with detected MIME type (backed by stat-validated LRU cache).
  [[nodiscard]] std::optional<ResolvedAsset> LoadUri(std::string_view uri) const;

  // Zero-copy shared view of the cached asset for callers such as WebKit URI scheme handlers.
  [[nodiscard]] std::shared_ptr<const ResolvedAsset> LoadUriShared(std::string_view uri) const;

  // Cache inspection helpers for diagnostics and deterministic unit testing.
  [[nodiscard]] size_t CacheEntryCount() const noexcept;
  [[nodiscard]] size_t CacheTotalBytes() const noexcept;
  void ClearCache() const noexcept;

  [[nodiscard]] static std::string MimeTypeForPath(const std::filesystem::path& path);

 private:
  struct CacheState;

  std::filesystem::path ui_root_;
  std::filesystem::path canonical_root_;
  std::shared_ptr<CacheState> cache_;
};

}  // namespace openpico::shell
