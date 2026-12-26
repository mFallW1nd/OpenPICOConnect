#include "openpico/cli/logs_export.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/unique_handle.h"
#include "openpico/capture/system_info.h"
#include "subprocess_utils.h"

namespace openpico::cli {

namespace {

std::string ReadEnv(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
}

std::string LowerAscii(std::string_view raw) {
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string IsoTimestampUtc() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utc_tm{};
  ::gmtime_r(&tt, &utc_tm);
  std::ostringstream oss;
  oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

bool IsSensitiveKeyName(std::string_view key) {
  const std::string lower = LowerAscii(key);
  static constexpr std::array<std::string_view, 15> kSensitiveNeedles = {
      "token",        "secret",       "password",      "passwd",     "session_key",
      "verify_code",  "verifycode",   "authorization", "cookie",     "access_token",
      "refresh_token", "api_key",     "apikey",        "private_key", "credential",
  };
  for (std::string_view needle : kSensitiveNeedles) {
    if (lower.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

void RedactJsonSecrets(nlohmann::json* node) {
  if (node == nullptr) {
    return;
  }
  if (node->is_object()) {
    for (auto it = node->begin(); it != node->end(); ++it) {
      if (IsSensitiveKeyName(it.key())) {
        if (it->is_string()) {
          if (!it->get_ref<const std::string&>().empty()) {
            *it = "<REDACTED>";
          }
        } else if (it->is_number()) {
          *it = "<REDACTED>";
        } else {
          RedactJsonSecrets(&(*it));
        }
      } else {
        RedactJsonSecrets(&(*it));
      }
    }
  } else if (node->is_array()) {
    for (auto& item : *node) {
      RedactJsonSecrets(&item);
    }
  }
}

bool IsIdentChar(char c) noexcept {
  const unsigned char uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '-' || c == '.';
}

bool IsValueStopChar(char c) noexcept {
  return c == ' ' || c == '\t' || c == ',' || c == ';' || c == ')' || c == '}' || c == ']' ||
         c == '"' || c == '\'';
}

std::string RedactInlineLogLine(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  size_t i = 0U;
  while (i < line.size()) {
    // 1. Embedded JSON-like "key": "value"
    if (line[i] == '"') {
      const size_t close_q = line.find('"', i + 1U);
      if (close_q != std::string_view::npos) {
        const std::string_view key = line.substr(i + 1U, close_q - i - 1U);
        size_t j = close_q + 1U;
        while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) {
          ++j;
        }
        if (j < line.size() && line[j] == ':' && IsSensitiveKeyName(key)) {
          ++j;
          while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) {
            ++j;
          }
          out.append(line.substr(i, j - i));
          if (j < line.size() && line[j] == '"') {
            size_t val_end = j + 1U;
            while (val_end < line.size() && line[val_end] != '"') {
              if (line[val_end] == '\\' && val_end + 1U < line.size()) {
                val_end += 2U;
              } else {
                ++val_end;
              }
            }
            out.append("\"<REDACTED>\"");
            i = (val_end < line.size()) ? (val_end + 1U) : val_end;
            continue;
          }
          size_t val_end = j;
          while (val_end < line.size() && !IsValueStopChar(line[val_end])) {
            ++val_end;
          }
          out.append("<REDACTED>");
          i = val_end;
          continue;
        }
      }
    }

    // 2. Inline key=value or Authorization: Bearer <tok> tokens
    if (IsIdentChar(line[i]) && (i == 0U || !IsIdentChar(line[i - 1U]))) {
      size_t key_end = i;
      while (key_end < line.size() && IsIdentChar(line[key_end])) {
        ++key_end;
      }
      const std::string_view key = line.substr(i, key_end - i);
      if (key_end < line.size() && (line[key_end] == '=' || line[key_end] == ':') &&
          IsSensitiveKeyName(key)) {
        const char sep = line[key_end];
        size_t val_start = key_end + 1U;
        if (sep == ':') {
          while (val_start < line.size() && (line[val_start] == ' ' || line[val_start] == '\t')) {
            ++val_start;
          }
        }
        out.append(line.substr(i, val_start - i));
        if (val_start < line.size() && (line[val_start] == '"' || line[val_start] == '\'')) {
          const char quote = line[val_start];
          size_t val_end = val_start + 1U;
          while (val_end < line.size() && line[val_end] != quote) {
            ++val_end;
          }
          out.push_back(quote);
          out.append("<REDACTED>");
          out.push_back(quote);
          i = (val_end < line.size()) ? (val_end + 1U) : val_end;
          continue;
        }
        if (sep == ':' && LowerAscii(key) == "authorization") {
          // Consume optional "Bearer <tok>" or "Basic <tok>"
          size_t val_end = val_start;
          while (val_end < line.size() && !IsValueStopChar(line[val_end])) {
            ++val_end;
          }
          const std::string scheme = LowerAscii(line.substr(val_start, val_end - val_start));
          if ((scheme == "bearer" || scheme == "basic") && val_end < line.size() &&
              line[val_end] == ' ') {
            ++val_end;
            while (val_end < line.size() && !IsValueStopChar(line[val_end])) {
              ++val_end;
            }
          }
          out.append("<REDACTED>");
          i = val_end;
          continue;
        }
        size_t val_end = val_start;
        while (val_end < line.size() && !IsValueStopChar(line[val_end])) {
          ++val_end;
        }
        out.append("<REDACTED>");
        i = val_end;
        continue;
      }
    }

    out.push_back(line[i]);
    ++i;
  }
  return out;
}

std::string RedactTextSecrets(std::string_view content) {
  std::string out;
  out.reserve(content.size());
  size_t pos = 0U;
  while (pos < content.size()) {
    const size_t nl = content.find('\n', pos);
    const size_t line_end = (nl == std::string_view::npos) ? content.size() : nl;
    std::string_view line = content.substr(pos, line_end - pos);
    const bool has_cr = !line.empty() && line.back() == '\r';
    if (has_cr) {
      line.remove_suffix(1U);
    }

    size_t lead = 0U;
    while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) {
      ++lead;
    }

    bool redacted_kv = false;
    if (lead < line.size() && line[lead] != '#' && line[lead] != ';' && line[lead] != '[') {
      const size_t eq = line.find('=', lead);
      const size_t colon = line.find(':', lead);
      const size_t sep = std::min(eq, colon);
      if (sep != std::string_view::npos && sep > lead) {
        size_t key_end = sep;
        while (key_end > lead && (line[key_end - 1U] == ' ' || line[key_end - 1U] == '\t')) {
          --key_end;
        }
        const std::string_view key = line.substr(lead, key_end - lead);
        bool simple_key = !key.empty();
        for (char c : key) {
          if (!IsIdentChar(c)) {
            simple_key = false;
            break;
          }
        }
        if (simple_key && IsSensitiveKeyName(key)) {
          out.append(line.substr(0U, sep + 1U));
          if (line[sep] == ':' || (sep + 1U < line.size() && line[sep + 1U] == ' ')) {
            out.push_back(' ');
          }
          out.append("<REDACTED>");
          redacted_kv = true;
        }
      }
    }

    if (!redacted_kv) {
      out.append(RedactInlineLogLine(line));
    }
    if (has_cr) {
      out.push_back('\r');
    }
    if (nl != std::string_view::npos) {
      out.push_back('\n');
      pos = nl + 1U;
    } else {
      break;
    }
  }
  return out;
}

bool IsTextRedactionExtension(const std::filesystem::path& path) {
  const std::string ext = LowerAscii(path.extension().string());
  return ext == ".ini" || ext == ".conf" || ext == ".cfg" || ext == ".log" || ext == ".txt" ||
         ext == ".env" || ext == ".yaml" || ext == ".yml" || ext == ".toml" ||
         ext == ".properties";
}

bool ReadRegularFileNoFollowBounded(const std::filesystem::path& path, uint64_t max_bytes,
                                    std::string* out_data, bool* out_oversized) {
  if (out_oversized != nullptr) {
    *out_oversized = false;
  }
  base::UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd.Valid()) {
    return false;
  }
  struct stat st {};
  if (::fstat(fd.Get(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
    if (out_oversized != nullptr) {
      *out_oversized = true;
    }
    return false;
  }

  out_data->clear();
  out_data->reserve(static_cast<size_t>(st.st_size));
  std::array<char, 16384> buf{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      if (out_data->size() + static_cast<size_t>(n) > max_bytes) {
        if (out_oversized != nullptr) {
          *out_oversized = true;
        }
        return false;
      }
      out_data->append(buf.data(), static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      return false;
    }
  }
  return true;
}

bool CopyOrRedactFile(const std::filesystem::path& src, const std::filesystem::path& dst,
                      uint64_t remaining_budget, uint64_t* out_bytes, bool* out_oversized) {
  if (out_oversized != nullptr) {
    *out_oversized = false;
  }
  const uint64_t read_limit = std::min<uint64_t>(remaining_budget, kMaxSingleLogFileBytes);
  std::string raw;
  if (!ReadRegularFileNoFollowBounded(src, read_limit, &raw, out_oversized)) {
    return false;
  }

  std::string payload;
  if (LowerAscii(src.extension().string()) == ".json") {
    auto parsed = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (!parsed.is_discarded()) {
      RedactJsonSecrets(&parsed);
      payload = parsed.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    } else {
      payload = RedactTextSecrets(raw);
    }
  } else if (IsTextRedactionExtension(src) || raw.find('\0') == std::string::npos) {
    payload = RedactTextSecrets(raw);
  } else {
    payload = std::move(raw);
  }

  if (payload.size() > remaining_budget) {
    if (out_oversized != nullptr) {
      *out_oversized = true;
    }
    return false;
  }

  std::error_code ec;
  std::filesystem::create_directories(dst.parent_path(), ec);
  if (ec) {
    return false;
  }

  std::ofstream out(dst, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  if (!out.good()) {
    return false;
  }
  if (out_bytes != nullptr) {
    *out_bytes = payload.size();
  }
  return true;
}

bool EndsWith(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<std::filesystem::path> SplitNormalizedComponents(const std::filesystem::path& path) {
  std::vector<std::filesystem::path> parts;
  for (const auto& part : path.lexically_normal()) {
    if (part.empty() || part == ".") {
      continue;
    }
    parts.push_back(part);
  }
  return parts;
}

std::filesystem::path CanonicalizeForPrefixCheck(const std::filesystem::path& p) {
  std::error_code ec;
  const auto weak = std::filesystem::weakly_canonical(p, ec);
  if (!ec && !weak.empty()) {
    return weak;
  }
  ec.clear();
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p.lexically_normal() : abs.lexically_normal();
}

bool IsSameOrDescendantPath(const std::filesystem::path& candidate,
                            const std::filesystem::path& ancestor) {
  const auto cand_parts = SplitNormalizedComponents(CanonicalizeForPrefixCheck(candidate));
  const auto anc_parts = SplitNormalizedComponents(CanonicalizeForPrefixCheck(ancestor));
  if (anc_parts.empty() || cand_parts.size() < anc_parts.size()) {
    return false;
  }
  for (size_t i = 0U; i < anc_parts.size(); ++i) {
    if (cand_parts[i] != anc_parts[i]) {
      return false;
    }
  }
  return true;
}

bool CreateTarGz(const std::filesystem::path& staging_dir,
                 const std::filesystem::path& archive_path) {
  std::error_code ec;
  if (archive_path.has_parent_path()) {
    std::filesystem::create_directories(archive_path.parent_path(), ec);
    if (ec) {
      return false;
    }
  }

  std::string out_arg = std::filesystem::absolute(archive_path, ec).string();
  std::string dir_arg = staging_dir.string();
  if (ec) {
    return false;
  }

  // Construct argv entirely BEFORE fork() so the child calls only async-signal-safe APIs.
  std::string cmd = "tar";
  std::string flag_force_local = "--force-local";
  std::string flag_czf = "-czf";
  std::string flag_c = "-C";
  std::string dot = ".";
  std::array<char*, 8> exec_argv = {
      cmd.data(),
      flag_force_local.data(),
      flag_czf.data(),
      out_arg.data(),
      flag_c.data(),
      dir_arg.data(),
      dot.data(),
      nullptr,
  };

  const pid_t pid = ::fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    const int dev_null = ::open("/dev/null", O_WRONLY);
    if (dev_null >= 0) {
      (void)::dup2(dev_null, STDOUT_FILENO);
      (void)::dup2(dev_null, STDERR_FILENO);
      if (dev_null > STDERR_FILENO) {
        (void)::close(dev_null);
      }
    }
    ::execvp(exec_argv[0], exec_argv.data());
    ::_exit(127);
  }

  int status = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  if (!detail::WaitChildBounded(pid, deadline, /*already_timed_out=*/false, &status)) {
    return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool CaptureSystemdUserJournal(std::string_view journalctl_cmd, std::string_view unit_name,
                               const std::filesystem::path& dst_file, uint32_t timeout_ms,
                               uint64_t remaining_budget, uint64_t* out_bytes) {
  const size_t max_journal_bytes =
      static_cast<size_t>(std::min<uint64_t>(2ULL * 1024ULL * 1024ULL, remaining_budget));
  if (max_journal_bytes == 0U) {
    return false;
  }

  int out_pipe[2] = {-1, -1};
  if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
    return false;
  }

  // Construct argv strings strictly BEFORE fork() (async-signal safety, PIT-IMPL-11).
  std::string cmd(journalctl_cmd.empty() ? "journalctl" : journalctl_cmd);
  std::string arg_user = "--user";
  std::string arg_unit_flag = "-u";
  std::string arg_unit(unit_name);
  std::string arg_lines_flag = "-n";
  std::string arg_lines = "2000";
  std::string arg_no_pager = "--no-pager";
  std::array<char*, 8> exec_argv = {
      cmd.data(),
      arg_user.data(),
      arg_unit_flag.data(),
      arg_unit.data(),
      arg_lines_flag.data(),
      arg_lines.data(),
      arg_no_pager.data(),
      nullptr,
  };

  const pid_t pid = ::fork();
  if (pid < 0) {
    (void)::close(out_pipe[0]);
    (void)::close(out_pipe[1]);
    return false;
  }
  if (pid == 0) {
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    const int dev_null = ::open("/dev/null", O_WRONLY);
    if (dev_null >= 0) {
      (void)::dup2(dev_null, STDERR_FILENO);
      if (dev_null > STDERR_FILENO) {
        (void)::close(dev_null);
      }
    }
    (void)::close(out_pipe[0]);
    (void)::close(out_pipe[1]);
    ::execvp(exec_argv[0], exec_argv.data());
    ::_exit(127);
  }

  (void)::close(out_pipe[1]);
  base::UniqueFd read_fd(out_pipe[0]);
  const int fl = ::fcntl(read_fd.Get(), F_GETFL, 0);
  if (fl >= 0) {
    (void)::fcntl(read_fd.Get(), F_SETFL, fl | O_NONBLOCK);
  }

  std::string captured;
  std::array<char, 8192> buf{};
  const uint32_t effective_timeout_ms = timeout_ms > 0U ? timeout_ms : 3000U;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout_ms);
  bool timed_out = false;

  while (read_fd.Valid()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const int rem_ms = static_cast<int>(std::clamp<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count(), 1, 3000));
    pollfd pfd{};
    pfd.fd = read_fd.Get();
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, rem_ms);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      timed_out = true;
      break;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      const ssize_t n = ::read(read_fd.Get(), buf.data(), buf.size());
      if (n > 0) {
        if (captured.size() < max_journal_bytes) {
          const size_t take =
              std::min(static_cast<size_t>(n), max_journal_bytes - captured.size());
          captured.append(buf.data(), take);
        }
      } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        read_fd.Reset();
      }
    }
  }
  read_fd.Reset();

  int status = 0;
  if (!detail::WaitChildBounded(pid, deadline, timed_out, &status)) {
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || captured.empty()) {
    return false;
  }

  std::string redacted = RedactTextSecrets(captured);
  if (redacted.size() > remaining_budget) {
    redacted.resize(static_cast<size_t>(remaining_budget));
  }

  std::error_code ec;
  std::filesystem::create_directories(dst_file.parent_path(), ec);
  if (ec) {
    return false;
  }
  std::ofstream out(dst_file, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  out.write(redacted.data(), static_cast<std::streamsize>(redacted.size()));
  if (!out.good()) {
    return false;
  }
  if (out_bytes != nullptr) {
    *out_bytes = redacted.size();
  }
  return true;
}

}  // namespace

CommandResult RunLogsExportCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const std::filesystem::path out_path(opts.logs_out_path);
  const bool want_archive =
      EndsWith(opts.logs_out_path, ".tar.gz") || EndsWith(opts.logs_out_path, ".tgz");

  std::vector<std::pair<std::string, std::filesystem::path>> source_roots;
  if (!opts.logs_source_dir.empty()) {
    source_roots.emplace_back("logs", std::filesystem::path(opts.logs_source_dir));
  } else {
    const std::string home = ReadEnv("HOME");
    std::string state_home = ReadEnv("XDG_STATE_HOME");
    if (state_home.empty() && !home.empty()) {
      state_home = home + "/.local/state";
    }
    std::string config_home = ReadEnv("XDG_CONFIG_HOME");
    if (config_home.empty() && !home.empty()) {
      config_home = home + "/.config";
    }
    if (!state_home.empty()) {
      source_roots.emplace_back("logs",
                                std::filesystem::path(state_home) / "openpicoconnect" / "logs");
    }
    if (!config_home.empty()) {
      source_roots.emplace_back("config",
                                std::filesystem::path(config_home) / "openpicoconnect");
    }
  }

  // Reject --out nested inside (or equal to) any source directory to prevent infinite recursion.
  for (const auto& [label, root] : source_roots) {
    (void)label;
    if (IsSameOrDescendantPath(out_path, root)) {
      CommandResult err{};
      err.exit_code = kExitError;
      const std::string msg = "Output path '" + out_path.string() +
                              "' must not be inside source directory '" + root.string() + "'";
      err.json_output = {{"ok", false}, {"command", "logs export"}, {"error", msg}};
      err.human_output = "Error: " + msg + "\n";
      return err;
    }
  }

  // Refuse writing directly into a symlink output path.
  struct stat out_st {};
  if (::lstat(out_path.c_str(), &out_st) == 0 && S_ISLNK(out_st.st_mode)) {
    CommandResult err{};
    err.exit_code = kExitError;
    const std::string msg = "Refusing to export to symlink path: " + out_path.string();
    err.json_output = {{"ok", false}, {"command", "logs export"}, {"error", msg}};
    err.human_output = "Error: " + msg + "\n";
    return err;
  }

  std::filesystem::path staging_dir = out_path;
  std::filesystem::path temp_dir;
  std::error_code ec;

  if (want_archive) {
    // Use mkdtemp() for an atomic 0700 staging directory (zero CWE-377 / symlink race).
    std::filesystem::path tmp_root = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_root.empty()) {
      tmp_root = "/tmp";
      ec.clear();
    }
    std::string tmpl = (tmp_root / "openpico-logs-XXXXXX").string();
    char* created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      CommandResult err{};
      err.exit_code = kExitError;
      err.json_output = {{"ok", false},
                         {"command", "logs export"},
                         {"error", "Failed to create secure temporary staging directory"}};
      err.human_output = "Error: failed to create secure temporary staging directory\n";
      return err;
    }
    temp_dir = created;
    staging_dir = temp_dir;
  } else {
    std::filesystem::create_directories(staging_dir, ec);
    if (ec) {
      CommandResult err{};
      err.exit_code = kExitError;
      err.json_output = {{"ok", false}, {"command", "logs export"}, {"error", ec.message()}};
      err.human_output = "Error: failed to create output directory '" + staging_dir.string() +
                         "': " + ec.message() + "\n";
      return err;
    }
  }

  const uint32_t max_files =
      runtime.logs_max_files_override > 0U ? runtime.logs_max_files_override
                                           : kDefaultMaxLogExportFiles;
  const uint64_t max_bytes =
      runtime.logs_max_bytes_override > 0U ? runtime.logs_max_bytes_override
                                           : kDefaultMaxLogExportBytes;

  LogsExportSummary summary{};
  summary.output_path = out_path.string();
  summary.archive = want_archive;

  for (const auto& [label, root] : source_roots) {
    if (summary.exported_files >= max_files || summary.total_bytes >= max_bytes) {
      summary.truncated = true;
      break;
    }
    if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
      summary.notes.push_back("Source directory not present: " + root.string());
      continue;
    }
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
      if (summary.exported_files >= max_files) {
        summary.truncated = true;
        summary.notes.push_back("Reached export file limit (" + std::to_string(max_files) +
                                "); remaining files skipped");
        break;
      }
      if (summary.total_bytes >= max_bytes) {
        summary.truncated = true;
        summary.notes.push_back("Reached export byte limit (" + std::to_string(max_bytes) +
                                " bytes); remaining files skipped");
        break;
      }
      const auto& entry = *it;
      std::error_code entry_ec;
      const bool is_sym = entry.is_symlink(entry_ec);
      if (entry_ec || is_sym) {
        if (is_sym) {
          summary.notes.push_back("Skipped symlink: " + entry.path().string());
        }
        it.increment(ec);
        continue;
      }
      if (!entry.is_regular_file(entry_ec) || entry_ec) {
        it.increment(ec);
        continue;
      }
      const auto rel = std::filesystem::relative(entry.path(), root, entry_ec);
      if (entry_ec || rel.empty()) {
        it.increment(ec);
        continue;
      }
      bool has_parent_traversal = false;
      for (const auto& part : rel) {
        if (part == "..") {
          has_parent_traversal = true;
          break;
        }
      }
      if (has_parent_traversal || rel.is_absolute()) {
        summary.notes.push_back("Skipped unsafe relative path: " + entry.path().string());
        it.increment(ec);
        continue;
      }
      const std::filesystem::path dst = staging_dir / label / rel;
      uint64_t copied = 0U;
      bool oversized = false;
      const uint64_t remaining = max_bytes - summary.total_bytes;
      if (CopyOrRedactFile(entry.path(), dst, remaining, &copied, &oversized)) {
        summary.exported_files += 1U;
        summary.total_bytes += copied;
        summary.files.push_back((std::filesystem::path(label) / rel).string());
      } else if (oversized) {
        summary.truncated = true;
        summary.notes.push_back("Skipped file exceeding archive/file size cap: " +
                                entry.path().string());
      } else {
        summary.notes.push_back("Failed to export: " + entry.path().string());
      }
      it.increment(ec);
    }
    ec.clear();
  }

  // Capture bounded systemd user-unit journals (redacted, subject to archive caps).
  struct JournalUnitTarget {
    std::string_view unit;
    std::string_view rel_path;
  };
  constexpr std::array<JournalUnitTarget, 2> kJournalUnits = {{
      {"openpico-server.service", "logs/openpico-server.journal.log"},
      {"openpico-connect-gui.service", "logs/openpico-connect-gui.journal.log"},
  }};
  for (const auto& target : kJournalUnits) {
    if (summary.exported_files >= max_files || summary.total_bytes >= max_bytes) {
      summary.truncated = true;
      summary.notes.push_back("Skipped journal for " + std::string(target.unit) +
                              ": archive cap reached");
      continue;
    }
    const std::filesystem::path dst = staging_dir / target.rel_path;
    uint64_t captured_bytes = 0U;
    const uint64_t remaining = max_bytes - summary.total_bytes;
    if (CaptureSystemdUserJournal(runtime.journalctl_override, target.unit, dst,
                                  runtime.subprocess_timeout_ms_override, remaining,
                                  &captured_bytes)) {
      summary.exported_files += 1U;
      summary.total_bytes += captured_bytes;
      summary.files.emplace_back(target.rel_path);
    } else {
      summary.notes.push_back("No systemd journal entries captured for " +
                              std::string(target.unit));
    }
  }

  // Always emit manifest.json describing the diagnostic bundle.
  const BuildFeatures features = GetCompiledBuildFeatures();
  const nlohmann::json manifest = {
      {"created_at", IsoTimestampUtc()},
      {"cli_version", features.version},
      {"protocol_target", std::string(kProtocolTarget)},
      {"os_name", capture::SystemInfo::GetOsName()},
      {"os_version", capture::SystemInfo::GetOsVersion()},
      {"truncated", summary.truncated},
      {"files", summary.files},
      {"notes", summary.notes},
  };
  {
    const std::string dumped =
        manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    std::ofstream mf(staging_dir / "manifest.json", std::ios::binary | std::ios::trunc);
    if (mf.is_open()) {
      mf.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
      mf.flush();
      if (mf.good()) {
        summary.exported_files += 1U;
        summary.total_bytes += dumped.size();
        summary.files.push_back("manifest.json");
      } else {
        summary.notes.push_back("Failed to write manifest.json");
      }
    } else {
      summary.notes.push_back("Failed to open manifest.json for writing");
    }
  }

  if (want_archive) {
    const bool ok = CreateTarGz(staging_dir, out_path);
    std::filesystem::remove_all(temp_dir, ec);
    if (!ok) {
      CommandResult err{};
      err.exit_code = kExitError;
      err.json_output = {{"ok", false},
                         {"command", "logs export"},
                         {"error", "Failed to create tar.gz archive"}};
      err.human_output = "Error: failed to create archive '" + out_path.string() + "'\n";
      return err;
    }
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "logs export"},
      {"output_path", summary.output_path},
      {"archive", summary.archive},
      {"truncated", summary.truncated},
      {"exported_files", summary.exported_files},
      {"total_bytes", summary.total_bytes},
      {"files", summary.files},
      {"notes", summary.notes},
  };
  out.human_output = "Exported " + std::to_string(summary.exported_files) + " file(s) (" +
                     std::to_string(summary.total_bytes) + " bytes) to " + summary.output_path +
                     "\n";
  return out;
}

}  // namespace openpico::cli
