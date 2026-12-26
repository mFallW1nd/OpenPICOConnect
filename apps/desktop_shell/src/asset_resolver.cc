#include "openpico/shell/asset_resolver.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace openpico::shell {

namespace {

int HexDigitValue(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::optional<std::string> PercentDecodeStrict(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    char c = input[i];
    if (c == '\0') {
      return std::nullopt;
    }
    if (c == '%') {
      if (i + 2 >= input.size()) {
        return std::nullopt;
      }
      int hi = HexDigitValue(input[i + 1]);
      int lo = HexDigitValue(input[i + 2]);
      if (hi < 0 || lo < 0) {
        return std::nullopt;
      }
      char decoded = static_cast<char>((hi << 4) | lo);
      if (decoded == '\0') {
        return std::nullopt;
      }
      out.push_back(decoded);
      i += 2;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool IsPathWithinRoot(const std::filesystem::path& candidate,
                      const std::filesystem::path& canonical_root) {
  auto root_it = canonical_root.begin();
  auto cand_it = candidate.begin();
  for (; root_it != canonical_root.end(); ++root_it, ++cand_it) {
    if (cand_it == candidate.end() || *cand_it != *root_it) {
      return false;
    }
  }
  return true;
}

bool HasIndexFile(const std::filesystem::path& dir) {
  std::error_code ec;
  return !dir.empty() && std::filesystem::is_regular_file(dir / "index.html", ec);
}

struct StatFingerprint {
  dev_t dev = 0;
  ino_t ino = 0;
  off_t file_size = 0;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t ctime_sec = 0;
  int64_t ctime_nsec = 0;

  [[nodiscard]] bool operator==(const StatFingerprint& other) const noexcept = default;
};

StatFingerprint MakeFingerprint(const struct stat& st) noexcept {
  return StatFingerprint{
      .dev = st.st_dev,
      .ino = st.st_ino,
      .file_size = st.st_size,
      .mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec),
      .mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec),
      .ctime_sec = static_cast<int64_t>(st.st_ctim.tv_sec),
      .ctime_nsec = static_cast<int64_t>(st.st_ctim.tv_nsec),
  };
}

// Validates scheme/host/percent-encoding/traversal and returns a normalized relative path key.
std::optional<std::string> NormalizeRelativeAssetKey(std::string_view uri) {
  constexpr std::string_view kPrefix = "openpico://app";
  if (!uri.starts_with(kPrefix)) {
    return std::nullopt;
  }

  std::string_view rest = uri.substr(kPrefix.size());
  const size_t cut = rest.find_first_of("?#");
  if (cut != std::string_view::npos) {
    rest = rest.substr(0, cut);
  }

  if (!rest.empty() && rest.front() != '/') {
    // Reject host confusion such as openpico://app.evil.com/...
    return std::nullopt;
  }

  auto decoded_opt = PercentDecodeStrict(rest);
  if (!decoded_opt.has_value()) {
    return std::nullopt;
  }
  const std::string& decoded = *decoded_opt;

  // Reject backslashes and NULs outright.
  if (decoded.find('\\') != std::string::npos || decoded.find('\0') != std::string::npos) {
    return std::nullopt;
  }

  std::string normalized;
  normalized.reserve(decoded.size() + 10U);
  size_t pos = 0;
  while (pos <= decoded.size()) {
    const size_t slash = decoded.find('/', pos);
    const std::string_view seg = (slash == std::string::npos)
                                     ? std::string_view(decoded).substr(pos)
                                     : std::string_view(decoded).substr(pos, slash - pos);
    if (seg == ".." || seg == ".") {
      return std::nullopt;
    }
    if (!seg.empty()) {
      if (!normalized.empty()) {
        normalized.push_back('/');
      }
      normalized.append(seg);
    }
    if (slash == std::string::npos) {
      break;
    }
    pos = slash + 1U;
  }

  if (normalized.empty()) {
    normalized = "index.html";
  }
  return normalized;
}

bool ReadRegularFileBulk(const std::filesystem::path& path,
                         size_t max_bytes,
                         std::vector<uint8_t>* out_bytes,
                         StatFingerprint* out_fp,
                         bool* out_complete) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    ::close(fd);
    return false;
  }
  const size_t file_size = static_cast<size_t>(st.st_size);
  if (file_size > max_bytes) {
    ::close(fd);
    return false;
  }

  std::vector<uint8_t> bytes(file_size);
  size_t total_read = 0;
  while (total_read < file_size) {
    const ssize_t n = ::read(fd, bytes.data() + total_read, file_size - total_read);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    total_read += static_cast<size_t>(n);
  }
  ::close(fd);
  bytes.resize(total_read);

  *out_bytes = std::move(bytes);
  *out_fp = MakeFingerprint(st);
  *out_complete = (total_read == file_size);
  return true;
}

}  // namespace

struct AssetResolver::CacheState {
  struct Entry {
    std::string key;
    std::string direct_path;
    std::shared_ptr<const ResolvedAsset> asset;
    StatFingerprint fp{};
    std::list<std::string>::iterator lru_it;
  };

  std::mutex mutex;
  std::list<std::string> lru_order;
  std::unordered_map<std::string, Entry> entries;
  size_t total_bytes = 0;

  void EraseLocked(std::unordered_map<std::string, Entry>::iterator it) noexcept {
    total_bytes -= it->second.asset->bytes.size();
    lru_order.erase(it->second.lru_it);
    entries.erase(it);
  }
};

AssetResolver::AssetResolver(std::filesystem::path ui_root)
    : ui_root_(std::move(ui_root)), cache_(std::make_shared<CacheState>()) {
  std::error_code ec;
  if (!ui_root_.empty()) {
    auto canonical = std::filesystem::weakly_canonical(ui_root_, ec);
    if (!ec) {
      canonical_root_ = std::move(canonical);
    }
  }
}

std::filesystem::path AssetResolver::DiscoverUiDir(
    const std::filesystem::path& cli_ui_dir,
    const std::filesystem::path& executable_path) {
  std::vector<std::filesystem::path> candidates;
  if (!cli_ui_dir.empty()) {
    candidates.push_back(cli_ui_dir);
  }
  if (const char* env_dir = std::getenv("OPENPICO_UI_DIR"); env_dir != nullptr && *env_dir) {
    candidates.emplace_back(env_dir);
  }

  std::error_code ec;
  if (!executable_path.empty()) {
    auto exe_dir = std::filesystem::weakly_canonical(executable_path, ec).parent_path();
    if (!ec && !exe_dir.empty()) {
      // Installed layout: <prefix>/bin/openpico-connect -> <prefix>/share/openpicoconnect/ui
      candidates.push_back(exe_dir.parent_path() / "share" / "openpicoconnect" / "ui");
      // Build tree layout: build/<preset>/apps/desktop_shell/openpico-connect -> ui/dist
      candidates.push_back(exe_dir / "ui" / "dist");
      auto probe = exe_dir;
      for (int depth = 0; depth < 6 && !probe.empty(); ++depth) {
        candidates.push_back(probe / "ui" / "dist");
        auto parent = probe.parent_path();
        if (parent == probe) break;
        probe = parent;
      }
    }
  }

  auto cwd = std::filesystem::current_path(ec);
  if (!ec && !cwd.empty()) {
    candidates.push_back(cwd / "ui" / "dist");
    candidates.push_back(cwd / "dist");
  }
  candidates.emplace_back("/usr/share/openpicoconnect/ui");
  candidates.emplace_back("/usr/local/share/openpicoconnect/ui");

  for (const auto& dir : candidates) {
    if (HasIndexFile(dir)) {
      return std::filesystem::weakly_canonical(dir, ec);
    }
  }
  if (!cli_ui_dir.empty()) {
    return cli_ui_dir;
  }
  return cwd / "ui" / "dist";
}

bool AssetResolver::HasIndexHtml() const noexcept {
  return HasIndexFile(ui_root_);
}

std::optional<std::filesystem::path> AssetResolver::ResolveUriPath(std::string_view uri) const {
  if (canonical_root_.empty()) {
    return std::nullopt;
  }

  const auto rel_key = NormalizeRelativeAssetKey(uri);
  if (!rel_key.has_value()) {
    return std::nullopt;
  }

  std::error_code ec;
  const auto joined = canonical_root_ / std::filesystem::path(*rel_key);
  const auto canonical_target = std::filesystem::canonical(joined, ec);
  if (ec) {
    return std::nullopt;
  }

  if (!IsPathWithinRoot(canonical_target, canonical_root_)) {
    return std::nullopt;
  }

  if (!std::filesystem::is_regular_file(canonical_target, ec) || ec) {
    return std::nullopt;
  }

  return canonical_target;
}

std::shared_ptr<const ResolvedAsset> AssetResolver::LoadUriShared(std::string_view uri) const {
  if (canonical_root_.empty()) {
    return nullptr;
  }

  const auto rel_key_opt = NormalizeRelativeAssetKey(uri);
  if (!rel_key_opt.has_value()) {
    return nullptr;
  }
  const std::string& rel_key = *rel_key_opt;

  // Fast path: check stat-validated LRU cache without holding mutex during syscalls.
  if (cache_) {
    std::string cached_path;
    std::shared_ptr<const ResolvedAsset> cached_asset;
    StatFingerprint cached_fp{};
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(cache_->mutex);
      const auto it = cache_->entries.find(rel_key);
      if (it != cache_->entries.end()) {
        cache_->lru_order.splice(cache_->lru_order.begin(), cache_->lru_order, it->second.lru_it);
        cached_path = it->second.direct_path;
        cached_asset = it->second.asset;
        cached_fp = it->second.fp;
        found = true;
      }
    }
    if (found) {
      struct stat st {};
      if (::lstat(cached_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          MakeFingerprint(st) == cached_fp) {
        return cached_asset;
      }
      // File changed, deleted, or replaced with a symlink: evict stale entry and re-resolve.
      std::lock_guard<std::mutex> lock(cache_->mutex);
      const auto it = cache_->entries.find(rel_key);
      if (it != cache_->entries.end() && it->second.fp == cached_fp) {
        cache_->EraseLocked(it);
      }
    }
  }

  // Cold path: full canonicalization + containment check + single-pass bulk read.
  std::error_code ec;
  const std::filesystem::path joined = canonical_root_ / std::filesystem::path(rel_key);
  const std::filesystem::path canonical_target = std::filesystem::canonical(joined, ec);
  if (ec || !IsPathWithinRoot(canonical_target, canonical_root_)) {
    return nullptr;
  }

  std::vector<uint8_t> bytes;
  StatFingerprint fp{};
  bool read_complete = false;
  if (!ReadRegularFileBulk(canonical_target, kMaxSingleAssetBytes, &bytes, &fp, &read_complete)) {
    return nullptr;
  }

  auto asset = std::make_shared<ResolvedAsset>();
  asset->file_path = canonical_target;
  asset->mime_type = MimeTypeForPath(canonical_target);
  asset->bytes = std::move(bytes);

  // Cache only direct regular files (never intermediate/final symlinks) within cache byte limit.
  const bool is_direct_path = (joined == canonical_target);
  if (cache_ && is_direct_path && read_complete && asset->bytes.size() <= kMaxCacheBytes) {
    const size_t entry_bytes = asset->bytes.size();
    std::lock_guard<std::mutex> lock(cache_->mutex);
    if (const auto existing = cache_->entries.find(rel_key); existing != cache_->entries.end()) {
      cache_->EraseLocked(existing);
    }
    while (!cache_->lru_order.empty() &&
           (cache_->entries.size() >= kMaxCacheEntries ||
            cache_->total_bytes + entry_bytes > kMaxCacheBytes)) {
      const auto victim_it = cache_->entries.find(cache_->lru_order.back());
      if (victim_it == cache_->entries.end()) {
        cache_->lru_order.pop_back();
        continue;
      }
      cache_->EraseLocked(victim_it);
    }
    cache_->lru_order.push_front(rel_key);
    CacheState::Entry entry{
        .key = rel_key,
        .direct_path = canonical_target.string(),
        .asset = asset,
        .fp = fp,
        .lru_it = cache_->lru_order.begin(),
    };
    cache_->total_bytes += entry_bytes;
    cache_->entries.emplace(rel_key, std::move(entry));
  }

  return asset;
}

std::optional<ResolvedAsset> AssetResolver::LoadUri(std::string_view uri) const {
  const auto shared = LoadUriShared(uri);
  if (!shared) {
    return std::nullopt;
  }
  return *shared;
}

size_t AssetResolver::CacheEntryCount() const noexcept {
  if (!cache_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(cache_->mutex);
  return cache_->entries.size();
}

size_t AssetResolver::CacheTotalBytes() const noexcept {
  if (!cache_) {
    return 0U;
  }
  std::lock_guard<std::mutex> lock(cache_->mutex);
  return cache_->total_bytes;
}

void AssetResolver::ClearCache() const noexcept {
  if (!cache_) {
    return;
  }
  std::lock_guard<std::mutex> lock(cache_->mutex);
  cache_->entries.clear();
  cache_->lru_order.clear();
  cache_->total_bytes = 0U;
}

std::string AssetResolver::MimeTypeForPath(const std::filesystem::path& path) {
  std::string ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".json") return "application/json; charset=utf-8";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".webp") return "image/webp";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".woff") return "font/woff";
  if (ext == ".ttf") return "font/ttf";
  if (ext == ".wasm") return "application/wasm";
  return "application/octet-stream";
}

}  // namespace openpico::shell
