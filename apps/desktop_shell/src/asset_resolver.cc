#include "openpico/shell/asset_resolver.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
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

}  // namespace

AssetResolver::AssetResolver(std::filesystem::path ui_root) : ui_root_(std::move(ui_root)) {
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

  constexpr std::string_view kPrefix = "openpico://app";
  if (!uri.starts_with(kPrefix)) {
    return std::nullopt;
  }

  std::string_view rest = uri.substr(kPrefix.size());
  // Strip query string and fragment before decoding path.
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
  std::string decoded = std::move(*decoded_opt);

  // Reject backslashes and NULs outright.
  if (decoded.find('\\') != std::string::npos || decoded.find('\0') != std::string::npos) {
    return std::nullopt;
  }

  while (!decoded.empty() && decoded.front() == '/') {
    decoded.erase(decoded.begin());
  }
  if (decoded.empty()) {
    decoded = "index.html";
  }

  // Reject any "." or ".." path segment explicitly before touching the filesystem.
  std::filesystem::path rel_path;
  size_t pos = 0;
  while (pos <= decoded.size()) {
    size_t slash = decoded.find('/', pos);
    std::string_view seg = (slash == std::string::npos)
                               ? std::string_view(decoded).substr(pos)
                               : std::string_view(decoded).substr(pos, slash - pos);
    if (seg == ".." || seg == ".") {
      return std::nullopt;
    }
    if (!seg.empty()) {
      rel_path /= seg;
    }
    if (slash == std::string::npos) {
      break;
    }
    pos = slash + 1;
  }

  if (rel_path.empty()) {
    rel_path = "index.html";
  }

  std::error_code ec;
  const auto joined = canonical_root_ / rel_path;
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

std::optional<ResolvedAsset> AssetResolver::LoadUri(std::string_view uri) const {
  auto resolved = ResolveUriPath(uri);
  if (!resolved.has_value()) {
    return std::nullopt;
  }

  std::ifstream ifs(*resolved, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }

  ResolvedAsset asset;
  asset.file_path = *resolved;
  asset.mime_type = MimeTypeForPath(*resolved);
  asset.bytes.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
  if (ifs.bad()) {
    return std::nullopt;
  }
  return asset;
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
