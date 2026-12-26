#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace openpico::shell {

struct ShellAppOptions {
  std::filesystem::path ui_dir;
  std::filesystem::path config_dir;
  std::filesystem::path log_dir;
  std::filesystem::path executable_path;
  std::string pipe_path;
  std::string frame_socket_path;
  std::string launch_uri;
  bool offscreen = false;
  bool open_as_hidden = false;
  bool enable_devtools = false;
};

struct ShellCliParseResult {
  ShellAppOptions options;
  bool show_version = false;
  bool show_help = false;
  bool smoke_test = false;
  int exit_code = 0;
  std::string error_message;
};

// Returns true if `arg` is a supported PICO Connect deep-link URI scheme
// (`picoconnectpcswan://...` or `pico-connect-sw://...`, case-insensitive).
[[nodiscard]] bool IsSupportedDeepLinkUri(std::string_view arg) noexcept;

// Parses openpico-connect CLI arguments cleanly, accepting optional desktop `%u`
// deep-link URIs (and empty `%u` expansions) while rejecting unknown flags with exit_code=2.
[[nodiscard]] bool ParseShellCliArgs(int argc, const char* const* argv,
                                     ShellCliParseResult* out);

}  // namespace openpico::shell
