#include "openpico/server/server_cli.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <sstream>

namespace openpico::server {

namespace {

bool ParseLogLevel(std::string_view raw, spdlog::level::level_enum* out) {
  std::string lower(raw);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower == "trace") {
    *out = spdlog::level::trace;
    return true;
  }
  if (lower == "debug") {
    *out = spdlog::level::debug;
    return true;
  }
  if (lower == "info") {
    *out = spdlog::level::info;
    return true;
  }
  if (lower == "warn" || lower == "warning") {
    *out = spdlog::level::warn;
    return true;
  }
  if (lower == "error" || lower == "err") {
    *out = spdlog::level::err;
    return true;
  }
  return false;
}

bool ParsePort(std::string_view raw, uint16_t* out) {
  if (raw.empty()) {
    return false;
  }
  uint32_t value = 0U;
  const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), value);
  if (res.ec != std::errc{} || res.ptr != raw.data() + raw.size() || value > 65535U) {
    return false;
  }
  *out = static_cast<uint16_t>(value);
  return true;
}

}  // namespace

std::string NormalizeRegion(std::string_view raw) {
  std::string upper(raw);
  std::transform(upper.begin(), upper.end(), upper.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  if (upper == "CN" || upper == "OVERSEA" || upper == "TTP") {
    return upper;
  }
  return {};
}

std::expected<ServerCliOptions, std::string> ParseServerCliArgs(
    int argc, const char* const* argv, std::string_view env_pico_region) {
  ServerCliOptions opts{};

  if (!env_pico_region.empty()) {
    const std::string normalized = NormalizeRegion(env_pico_region);
    opts.region = normalized.empty() ? "CN" : normalized;
  } else {
    opts.region = "CN";
  }

  auto require_value = [&](int& idx, std::string_view flag)
      -> std::expected<std::string_view, std::string> {
    if (idx + 1 >= argc || argv[idx + 1] == nullptr) {
      return std::unexpected("Missing value for " + std::string(flag));
    }
    ++idx;
    return std::string_view(argv[idx]);
  };

  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      opts.show_help = true;
      return opts;
    }
    if (arg == "--version" || arg == "-V") {
      opts.show_version = true;
      return opts;
    }
    if (arg == "--pipe-path") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      if (val->empty()) return std::unexpected("--pipe-path cannot be empty");
      opts.pipe_path = std::string(*val);
    } else if (arg == "--tcp-ipc-port") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      if (!ParsePort(*val, &opts.tcp_ipc_port)) {
        return std::unexpected("Invalid port for --tcp-ipc-port: " + std::string(*val));
      }
    } else if (arg == "--control-shim-path") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      opts.control_shim_path = std::string(*val);
    } else if (arg == "--frame-socket-path") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      opts.frame_socket_path = std::string(*val);
    } else if (arg == "--region") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      const std::string norm = NormalizeRegion(*val);
      if (norm.empty()) {
        return std::unexpected("Invalid --region (expected CN, OVERSEA, or TTP): " +
                               std::string(*val));
      }
      opts.region = norm;
    } else if (arg == "--no-usb") {
      opts.enable_usb = false;
    } else if (arg == "--no-mdns") {
      opts.enable_mdns = false;
    } else if (arg == "--no-broadcast") {
      opts.enable_broadcast = false;
    } else if (arg == "--no-manual") {
      opts.enable_manual = false;
    } else if (arg == "--no-pipewire") {
      opts.enable_pipewire = false;
    } else if (arg == "--allow-software-fallback") {
      opts.allow_software_fallback = true;
    } else if (arg == "--steamvr-socket-path") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      opts.steamvr_socket_path = std::string(*val);
    } else if (arg == "--no-steamvr-ipc") {
      opts.enable_steamvr_ipc = false;
    } else if (arg == "--enable-vrcft-osc") {
      opts.enable_vrcft_osc = true;
    } else if (arg == "--vrcft-osc-port") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      if (!ParsePort(*val, &opts.vrcft_osc_port) || opts.vrcft_osc_port == 0U) {
        return std::unexpected("Invalid port for --vrcft-osc-port: " + std::string(*val));
      }
    } else if (arg == "--dpvr-direct-mode") {
      opts.dpvr_direct_mode = true;
    } else if (arg == "--log-level") {
      auto val = require_value(i, arg);
      if (!val) return std::unexpected(val.error());
      if (!ParseLogLevel(*val, &opts.log_level)) {
        return std::unexpected("Invalid --log-level (trace|debug|info|warn|error): " +
                               std::string(*val));
      }
    } else {
      return std::unexpected("Unknown option: " + std::string(arg));
    }
  }

  return opts;
}

std::string FormatServerHelpText() {
  std::ostringstream oss;
  oss << "Usage: openpico-server [OPTIONS]\n"
      << "\n"
      << "Wire-compatible Linux streaming daemon for OpenPICOConnect "
      << "(PICO Connect v" << kProtocolTargetVersion
      << " / service v" << protocol::ipc_constants::kServiceVersion << ").\n"
      << "\n"
      << "Options:\n"
      << "  --pipe-path <path>          Local IPC Unix stream socket path "
      << "(default: " << protocol::ipc_constants::kLocalStreamPath << ")\n"
      << "  --tcp-ipc-port <port>       Opt-in 127.0.0.1 TCP IPC port "
      << "(default: 0 / disabled; upstream compat: 54000)\n"
      << "  --control-shim-path <path>  Control shim Unix socket path "
      << "(default: " << kDefaultControlShimPath << ", empty disables)\n"
      << "  --frame-socket-path <path>  Desktop frame IPC seqpacket socket path "
      << "(default: " << common::DefaultFrameSocketPath() << ", empty disables)\n"
      << "  --region <CN|OVERSEA|TTP>   Region profile (default: $PICO_REGION or CN)\n"
      << "  --no-usb                    Disable USB2 direct bulk transport\n"
      << "  --no-mdns                   Disable Avahi/mDNS _picoxrss2._tcp discovery\n"
      << "  --no-broadcast              Disable UDP 61537 broadcast discovery\n"
      << "  --no-manual                 Disable Manual TCP IP discovery server\n"
      << "  --no-pipewire               Disable PipeWire audio (headless/null backend)\n"
      << "  --allow-software-fallback   Opt-in stub SW encoder for headless CI tests only\n"
      << "  --steamvr-socket-path <p>   SteamVR driver IPC seqpacket socket path "
      << "(default: " << vr::DefaultSteamVrSocketPath() << ", empty disables)\n"
      << "  --no-steamvr-ipc            Disable SteamVR driver IPC server\n"
      << "  --enable-vrcft-osc          Enable built-in VRCFaceTracking OSC/OSCQuery server\n"
      << "  --vrcft-osc-port <port>     VRCFT OSC loopback UDP port (default: 9000)\n"
      << "  --dpvr-direct-mode          Skip video encode when running in DP-VR direct mode\n"
      << "  --log-level <level>         Log verbosity: trace|debug|info|warn|error\n"
      << "  --version, -V               Print version and protocol target\n"
      << "  --help, -h                  Print this help message\n";
  return oss.str();
}

std::string FormatServerVersionText() {
  std::ostringstream oss;
  oss << "openpico-server " << kServerVersion << " (PICO Connect wire v"
      << kProtocolTargetVersion << ", streaming_service v"
      << protocol::ipc_constants::kServiceVersion << ")\n";
  return oss.str();
}

}  // namespace openpico::server
