#include "openpico/cli/logs_export.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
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

namespace openpico::cli {

namespace {

std::string ReadEnv(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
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

void RedactJsonSecrets(nlohmann::json* node) {
  if (node == nullptr) {
    return;
  }
  if (node->is_object()) {
    for (auto it = node->begin(); it != node->end(); ++it) {
      const std::string& key = it.key();
      if (key == "token" || key == "password" || key == "session_key" ||
          key == "encryptedUserToken" || key == "secret" || key == "verify_code" ||
          key == "authorization" || key == "cookie" || key == "access_token") {
        if (it->is_string() && !it->get_ref<const std::string&>().empty()) {
          *it = "<REDACTED>";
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

bool CopyOrRedactFile(const std::filesystem::path& src, const std::filesystem::path& dst,
                      uint64_t* out_bytes) {
  std::error_code ec;
  std::filesystem::create_directories(dst.parent_path(), ec);
  if (ec) {
    return false;
  }

  if (src.extension() == ".json") {
    std::ifstream in(src);
    if (in.is_open()) {
      auto parsed = nlohmann::json::parse(in, nullptr, false);
      if (!parsed.is_discarded()) {
        RedactJsonSecrets(&parsed);
        const std::string dumped = parsed.dump(2) + "\n";
        std::ofstream out(dst, std::ios::binary);
        if (!out.is_open()) {
          return false;
        }
        out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        if (!out.good()) {
          return false;
        }
        if (out_bytes != nullptr) {
          *out_bytes = dumped.size();
        }
        return true;
      }
    }
  }

  std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    return false;
  }
  const uint64_t sz = std::filesystem::file_size(dst, ec);
  if (!ec && out_bytes != nullptr) {
    *out_bytes = sz;
  }
  return true;
}

bool EndsWith(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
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
  std::array<char*, 7> argv = {
      cmd.data(),
      flag_force_local.data(),
      flag_czf.data(),
      out_arg.data(),
      flag_c.data(),
      dir_arg.data(),
      dot.data(),
  };
  char* exec_argv[8] = {
      argv[0], argv[1], argv[2], argv[3], argv[4], argv[5], argv[6], nullptr,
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
    ::execvp(exec_argv[0], exec_argv);
    ::_exit(127);
  }

  int status = 0;
  pid_t waited = -1;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0) {
    return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool CaptureSystemdUserJournal(std::string_view journalctl_cmd, std::string_view unit_name,
                               const std::filesystem::path& dst_file, uint64_t* out_bytes) {
  constexpr size_t kMaxJournalBytes = 2U * 1024U * 1024U;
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
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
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
        if (captured.size() < kMaxJournalBytes) {
          const size_t take =
              std::min(static_cast<size_t>(n), kMaxJournalBytes - captured.size());
          captured.append(buf.data(), take);
        }
      } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        read_fd.Reset();
      }
    }
  }
  read_fd.Reset();

  if (timed_out) {
    (void)::kill(pid, SIGKILL);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  if (timed_out || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || captured.empty()) {
    return false;
  }

  std::error_code ec;
  std::filesystem::create_directories(dst_file.parent_path(), ec);
  if (ec) {
    return false;
  }
  std::ofstream out(dst_file, std::ios::binary);
  if (!out.is_open()) {
    return false;
  }
  out.write(captured.data(), static_cast<std::streamsize>(captured.size()));
  if (!out.good()) {
    return false;
  }
  if (out_bytes != nullptr) {
    *out_bytes = captured.size();
  }
  return true;
}

}  // namespace

CommandResult RunLogsExportCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const std::filesystem::path out_path(opts.logs_out_path);
  const bool want_archive =
      EndsWith(opts.logs_out_path, ".tar.gz") || EndsWith(opts.logs_out_path, ".tgz");

  std::filesystem::path staging_dir = out_path;
  std::filesystem::path temp_dir;
  std::error_code ec;

  if (want_archive) {
    const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
    temp_dir = std::filesystem::temp_directory_path(ec) /
               ("openpico-logs-" + std::to_string(::getpid()) + "-" + std::to_string(now_ns));
    staging_dir = temp_dir;
  }

  std::filesystem::create_directories(staging_dir, ec);
  if (ec) {
    CommandResult err{};
    err.exit_code = kExitError;
    err.json_output = {{"ok", false}, {"command", "logs export"}, {"error", ec.message()}};
    err.human_output = "Error: failed to create output directory '" + staging_dir.string() +
                       "': " + ec.message() + "\n";
    return err;
  }
  if (want_archive) {
    std::filesystem::permissions(staging_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    ec.clear();
  }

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

  LogsExportSummary summary{};
  summary.output_path = out_path.string();
  summary.archive = want_archive;

  for (const auto& [label, root] : source_roots) {
    if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
      summary.notes.push_back("Source directory not present: " + root.string());
      continue;
    }
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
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
      if (entry_ec) {
        it.increment(ec);
        continue;
      }
      const std::filesystem::path dst = staging_dir / label / rel;
      uint64_t copied = 0U;
      if (CopyOrRedactFile(entry.path(), dst, &copied)) {
        summary.exported_files += 1U;
        summary.total_bytes += copied;
        summary.files.push_back((std::filesystem::path(label) / rel).string());
      } else {
        summary.notes.push_back("Failed to export: " + entry.path().string());
      }
      it.increment(ec);
    }
    ec.clear();
  }

  // Capture bounded systemd user-unit journals (where openpico-server & openpico-connect-gui log).
  struct JournalUnitTarget {
    std::string_view unit;
    std::string_view rel_path;
  };
  constexpr std::array<JournalUnitTarget, 2> kJournalUnits = {{
      {"openpico-server.service", "logs/openpico-server.journal.log"},
      {"openpico-connect-gui.service", "logs/openpico-connect-gui.journal.log"},
  }};
  for (const auto& target : kJournalUnits) {
    const std::filesystem::path dst = staging_dir / target.rel_path;
    uint64_t captured_bytes = 0U;
    if (CaptureSystemdUserJournal(runtime.journalctl_override, target.unit, dst,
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
      {"files", summary.files},
      {"notes", summary.notes},
  };
  {
    const std::string dumped = manifest.dump(2) + "\n";
    std::ofstream mf(staging_dir / "manifest.json", std::ios::binary);
    if (mf.is_open()) {
      mf.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
      summary.exported_files += 1U;
      summary.total_bytes += dumped.size();
      summary.files.push_back("manifest.json");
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
