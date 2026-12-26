#include "openpico/shell/cli_args.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace openpico::shell {

namespace {

bool StartsWithAsciiCaseInsensitive(std::string_view text, std::string_view prefix) noexcept {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(text[i]);
    const unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool IsSupportedDeepLinkUri(std::string_view arg) noexcept {
  return StartsWithAsciiCaseInsensitive(arg, "picoconnectpcswan://") ||
         StartsWithAsciiCaseInsensitive(arg, "pico-connect-sw://");
}

bool ParseShellCliArgs(int argc, const char* const* argv, ShellCliParseResult* out) {
  if (out == nullptr) {
    return false;
  }
  *out = ShellCliParseResult{};
  if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
    std::error_code ec;
    out->options.executable_path = std::filesystem::weakly_canonical(argv[0], ec);
    if (ec || out->options.executable_path.empty()) {
      out->options.executable_path = argv[0];
    }
  }

  bool positional_only = false;
  for (int i = 1; i < argc; ++i) {
    if (argv == nullptr || argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg.empty()) {
      // Desktop launchers may pass an empty `%u` expansion; ignore cleanly.
      continue;
    }
    if (!positional_only && arg == "--") {
      positional_only = true;
      continue;
    }
    if (!positional_only) {
      if (arg == "--version" || arg == "-v") {
        out->show_version = true;
        continue;
      }
      if (arg == "--help" || arg == "-h") {
        out->show_help = true;
        continue;
      }
      if (arg == "--smoke-test") {
        out->smoke_test = true;
        continue;
      }
      if (arg == "--offscreen") {
        out->options.offscreen = true;
        continue;
      }
      if (arg == "--open-as-hidden" || arg == "--openAsHidden") {
        out->options.open_as_hidden = true;
        continue;
      }
      if (arg == "--devtools") {
        out->options.enable_devtools = true;
        continue;
      }
      auto consume_value = [&](std::string_view flag, auto assign) -> bool {
        if (i + 1 >= argc || argv[i + 1] == nullptr) {
          out->exit_code = 2;
          out->error_message = "Missing value for option: " + std::string(flag);
          return false;
        }
        assign(argv[++i]);
        return true;
      };
      if (arg == "--ui-dir") {
        if (!consume_value(arg, [&](const char* v) { out->options.ui_dir = v; })) return false;
        continue;
      }
      if (arg == "--config-dir") {
        if (!consume_value(arg, [&](const char* v) { out->options.config_dir = v; })) {
          return false;
        }
        continue;
      }
      if (arg == "--log-dir") {
        if (!consume_value(arg, [&](const char* v) { out->options.log_dir = v; })) return false;
        continue;
      }
      if (arg == "--pipe-path") {
        if (!consume_value(arg, [&](const char* v) { out->options.pipe_path = v; })) {
          return false;
        }
        continue;
      }
      if (arg == "--frame-socket-path") {
        if (!consume_value(arg, [&](const char* v) { out->options.frame_socket_path = v; })) {
          return false;
        }
        continue;
      }
    }

    if (IsSupportedDeepLinkUri(arg)) {
      out->options.launch_uri = std::string(arg);
      continue;
    }

    out->exit_code = 2;
    out->error_message = "Unknown option: " + std::string(arg);
    return false;
  }

  return true;
}

}  // namespace openpico::shell
