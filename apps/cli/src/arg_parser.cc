#include "openpico/cli/arg_parser.h"

#include <arpa/inet.h>

#include <charconv>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace openpico::cli {

namespace {

bool ParseInt32(std::string_view text, int32_t* out) noexcept {
  if (text.empty() || out == nullptr) {
    return false;
  }
  int32_t value = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto res = std::from_chars(begin, end, value);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseUint16(std::string_view text, uint16_t* out) noexcept {
  int32_t v = 0;
  if (!ParseInt32(text, &v) || v < 1 || v > 65535) {
    return false;
  }
  *out = static_cast<uint16_t>(v);
  return true;
}

bool ParseBoolToggle(std::string_view text, bool* out) noexcept {
  if (out == nullptr) {
    return false;
  }
  if (text == "on" || text == "true" || text == "1" || text == "yes") {
    *out = true;
    return true;
  }
  if (text == "off" || text == "false" || text == "0" || text == "no") {
    *out = false;
    return true;
  }
  return false;
}

bool IsValidIpv4(std::string_view ip) noexcept {
  if (ip.empty() || ip.size() > 64U) {
    return false;
  }
  std::string tmp(ip);
  in_addr addr{};
  return ::inet_pton(AF_INET, tmp.c_str(), &addr) == 1;
}

bool ParseVrcftHost(std::string_view raw, std::string* out_host) {
  if (raw.empty() || raw.size() > 64U || out_host == nullptr) {
    return false;
  }
  if (raw == "localhost") {
    *out_host = "127.0.0.1";
    return true;
  }
  std::string tmp(raw);
  in_addr addr4{};
  if (::inet_pton(AF_INET, tmp.c_str(), &addr4) == 1) {
    *out_host = std::move(tmp);
    return true;
  }
  in6_addr addr6{};
  if (::inet_pton(AF_INET6, tmp.c_str(), &addr6) == 1) {
    *out_host = std::move(tmp);
    return true;
  }
  return false;
}

bool HasControlChar(std::string_view sv) noexcept {
  for (const char ch : sv) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc < 0x20U || uc == 0x7FU) {
      return true;
    }
  }
  return false;
}

bool HasWhitespaceOrControl(std::string_view sv) noexcept {
  for (const char ch : sv) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc <= 0x20U || uc == 0x7FU) {
      return true;
    }
  }
  return false;
}

bool ParseTcpEndpoint(std::string_view endpoint, std::string* out_host,
                      uint16_t* out_port) {
  if (endpoint.empty() || out_host == nullptr || out_port == nullptr ||
      HasWhitespaceOrControl(endpoint)) {
    return false;
  }
  if (endpoint.front() == '[') {
    const size_t close = endpoint.find(']');
    if (close == std::string_view::npos || close <= 1U) {
      return false;
    }
    const std::string_view host = endpoint.substr(1U, close - 1U);
    if (host.empty()) {
      return false;
    }
    if (close + 1U == endpoint.size()) {
      *out_host = std::string(host);
      *out_port = 54000U;
      return true;
    }
    if (endpoint[close + 1U] != ':') {
      return false;
    }
    uint16_t port = 0U;
    if (!ParseUint16(endpoint.substr(close + 2U), &port)) {
      return false;
    }
    *out_host = std::string(host);
    *out_port = port;
    return true;
  }
  const size_t first_colon = endpoint.find(':');
  if (first_colon == std::string_view::npos) {
    *out_host = std::string(endpoint);
    *out_port = 54000U;
    return true;
  }
  // Reject ambiguous unbracketed multi-colon endpoints (IPv6 must use [addr]:port).
  if (endpoint.rfind(':') != first_colon) {
    return false;
  }
  const std::string_view host = endpoint.substr(0U, first_colon);
  const std::string_view port_str = endpoint.substr(first_colon + 1U);
  if (host.empty()) {
    return false;
  }
  uint16_t port = 0U;
  if (!ParseUint16(port_str, &port)) {
    return false;
  }
  *out_host = std::string(host);
  *out_port = port;
  return true;
}

bool IsValidCodec(std::string_view codec) noexcept {
  return codec == "avc" || codec == "hevc" || codec == "hevc10" || codec == "av1";
}

bool IsValidAudioOutput(std::string_view output) noexcept {
  return output == "hmd" || output == "pc" || output == "both";
}

std::expected<std::string_view, ParseError> RequireValue(
    std::span<const std::string_view> args, size_t* index, std::string_view flag) {
  if (*index + 1U >= args.size()) {
    return std::unexpected(
        ParseError{"Missing value for option '" + std::string(flag) + "'",
                   "Run 'openpico-cli --help' for usage."});
  }
  *index += 1U;
  return args[*index];
}

// Consumes common flags shared across subcommands. Returns:
//   1 if consumed, 0 if not a common flag, -1 on parse error (populated in err_out).
int TryConsumeCommonFlag(std::span<const std::string_view> args, size_t* index,
                         CliOptions* opts, ParseError* err_out) {
  const std::string_view arg = args[*index];
  if (arg == "--json") {
    opts->json = true;
    return 1;
  }
  if (arg == "--pipe") {
    auto val = RequireValue(args, index, arg);
    if (!val) {
      *err_out = std::move(val.error());
      return -1;
    }
    if (val->empty() || HasControlChar(*val)) {
      *err_out = ParseError{"--pipe path must not be empty or contain control characters", ""};
      return -1;
    }
    opts->pipe_path = std::string(*val);
    return 1;
  }
  if (arg == "--tcp") {
    auto val = RequireValue(args, index, arg);
    if (!val) {
      *err_out = std::move(val.error());
      return -1;
    }
    if (!ParseTcpEndpoint(*val, &opts->tcp_host, &opts->tcp_port)) {
      *err_out = ParseError{"Invalid --tcp endpoint '" + std::string(*val) + "'",
                            "Expected <host:port> with port in 1..65535."};
      return -1;
    }
    opts->tcp_endpoint = std::string(*val);
    return 1;
  }
  if (arg == "--timeout-ms") {
    auto val = RequireValue(args, index, arg);
    if (!val) {
      *err_out = std::move(val.error());
      return -1;
    }
    int32_t ms = 0;
    if (!ParseInt32(*val, &ms) || ms < 50 || ms > 60000) {
      *err_out = ParseError{"Invalid --timeout-ms value '" + std::string(*val) + "'",
                            "Expected integer milliseconds in 50..60000."};
      return -1;
    }
    opts->timeout_ms = static_cast<uint32_t>(ms);
    return 1;
  }
  return 0;
}

}  // namespace

std::string FormatUsage(std::string_view topic) {
  std::ostringstream oss;
  if (topic == "doctor") {
    oss << "Usage: openpico-cli doctor [--json] [--deep] [--pipe <path>] [--tcp <host:port>]\n"
        << "                           [--timeout-ms <ms>] [--skip-hw-probe]\n\n"
        << "Run live Linux environment diagnostics (OS/Wayland, GPUs, NVENC/VA-API HDR10/AV1\n"
        << "encoders, PipeWire, /dev/uinput & /dev/dri ACLs, libusb + udev, LAN/VPN routing,\n"
        << "Wayland Virtual Displays & PCH InputCapture, SteamVR driver, DP-VR Direct Mode,\n"
        << "frames.sock, daemon). Pass --deep for a live hardware encode + ffmpeg decode test.\n";
    return oss.str();
  }
  if (topic == "status") {
    oss << "Usage: openpico-cli status [--pipe <path>] [--tcp <host:port>]\n"
        << "                           [--timeout-ms <ms>] [--require-online] [--json]\n\n"
        << "Probe running openpico-server via PICOConnectExternal ConnectToService (0x3E9).\n";
    return oss.str();
  }
  if (topic == "connect") {
    oss << "Usage: openpico-cli connect --ip <ipv4> [--port <1..65535>] [--token <tok>]\n"
        << "                            [--device-id <id>] [--pipe <path>] [--tcp <host:port>]\n"
        << "                            [--json]\n";
    return oss.str();
  }
  if (topic == "disconnect") {
    oss << "Usage: openpico-cli disconnect [--device-id <id>] [--reason <text>]\n"
        << "                               [--pipe <path>] [--tcp <host:port>] [--json]\n";
    return oss.str();
  }
  if (topic == "pair") {
    oss << "Usage: openpico-cli pair confirm|reject --request-id <id> [--device-id <id>]\n"
        << "                         [--connection tcp|usb] [--pipe <path>] [--json]\n";
    return oss.str();
  }
  if (topic == "stream") {
    oss << "Usage: openpico-cli stream start|stop [--display <id>]\n"
        << "                           [--codec avc|hevc|hevc10|av1] [--bitrate <mbps>]\n"
        << "                           [--fps <hz>] [--width <px>] [--height <px>]\n"
        << "                           [--request-id <id>] [--pipe <path>] [--json]\n";
    return oss.str();
  }
  if (topic == "audio") {
    oss << "Usage: openpico-cli audio [--output hmd|pc|both] [--mic on|off]\n"
        << "                          [--mic-volume <0..100>] [--change-default-mic on|off]\n"
        << "                          [--pipe <path>] [--tcp <host:port>] [--json]\n";
    return oss.str();
  }
  if (topic == "send-event") {
    oss << "Usage: openpico-cli send-event --type <EventType> --payload <json>\n"
        << "                               [--pipe <path>] [--tcp <host:port>] [--json]\n";
    return oss.str();
  }
  if (topic == "logs") {
    oss << "Usage: openpico-cli logs export --out <path> [--source-dir <dir>] [--json]\n";
    return oss.str();
  }
  if (topic == "optimize") {
    oss << "Usage: openpico-cli optimize [--dry-run] [--json] [--usb] [--hmd <model>]\n"
        << "                             [--config <path>] [--timeout-ms <ms>]\n\n"
        << "Probe local Linux GPU/VRAM/CPU/RAM, hardware encoders, and network/USB transport,\n"
        << "compute optimal PICO Connect streaming settings, and atomically update settings.json.\n"
        << "Pass --dry-run to preview recommendations without writing settings.json.\n";
    return oss.str();
  }
  if (topic == "steamvr") {
    oss << "Usage: openpico-cli steamvr install|uninstall|status [--steamvr-dir <path>]\n"
        << "                            [--driver-dir <path>] [--json]\n\n"
        << "Detect Linux SteamVR (native + Flatpak), locate the driver_openpico_linux bundle,\n"
        << "and atomically register/unregister it in openvrpaths.vrpath.\n";
    return oss.str();
  }
  if (topic == "vrcft") {
    oss << "Usage: openpico-cli vrcft status|test [--host <ip>] [--port <1..65535>]\n"
        << "                          [--query-port <1..65535>] [--timeout-ms <ms>] [--json]\n\n"
        << "Inspect built-in VRCFaceTracking OSC/OSCQuery status (defaults: 127.0.0.1:9000,\n"
        << "query port 9001) or transmit a validated OSC 1.0 test packet.\n";
    return oss.str();
  }
  if (topic == "dpvr") {
    oss << "Usage: openpico-cli dpvr probe|status [--timeout-ms <ms>] [--json]\n\n"
        << "Probe PICO Space Pro / VR DisplayPort connectors, EDID/DisplayID timings,\n"
        << "Wayland wp_drm_lease_v1 direct-mode leases, and Vulkan VK_KHR_display support.\n";
    return oss.str();
  }
  if (topic == "pch") {
    oss << "Usage: openpico-cli pch status [--json]\n\n"
        << "Report Wayland PCH (org.freedesktop.portal.InputCapture v1/v2 + libei-1.0)\n"
        << "availability, session type, and Ctrl+Alt+Esc emergency escape key guidance.\n";
    return oss.str();
  }

  oss << "OpenPICOConnect CLI — Linux host control & diagnostics\n"
      << "Protocol target: " << kProtocolTarget << "\n\n"
      << "Usage: openpico-cli <command> [options]\n\n"
      << "Commands:\n"
      << "  version        Show CLI version, build features, and protocol target\n"
      << "  doctor         Run comprehensive live Linux hardware/runtime self-check\n"
      << "  optimize       Auto-tune streaming settings.json for this host's hardware\n"
      << "  status         Query openpico-server status over local IPC\n"
      << "  connect        Initiate peer connection to a PICO headset by IP\n"
      << "  disconnect     Disconnect active peer headset session\n"
      << "  pair           Confirm or reject a wireless pairing request\n"
      << "  stream         Start or stop desktop streaming with codec/bitrate params\n"
      << "  audio          Update audio output route (hmd/pc/both) and microphone config\n"
      << "  steamvr        Install, uninstall, or check Linux SteamVR direct-mode driver\n"
      << "  vrcft          Check VRCFaceTracking OSC/OSCQuery status or send a test packet\n"
      << "  dpvr           Probe or check DP-VR direct-mode displays and DRM leases\n"
      << "  pch            Check Wayland PCH (InputCapture + libei) input capture status\n"
      << "  send-event     Send a raw JSON event through PICOConnectExternal::SendJsonEvent\n"
      << "  logs export    Collect redacted local logs and config into a directory or .tar.gz\n"
      << "  help [cmd]     Show help text for a command\n\n"
      << "Global Options:\n"
      << "  --json               Emit machine-readable JSON on stdout\n"
      << "  --pipe <path>        Unix socket path (default: /tmp/pico_connect_pipe)\n"
      << "  --tcp <host:port>    Use local TCP IPC endpoint (e.g. 127.0.0.1:54000)\n"
      << "  --timeout-ms <ms>    IPC connect timeout in ms (default: 500)\n"
      << "  -v, --version        Alias for 'version'\n"
      << "  -h, --help           Show help\n";
  return oss.str();
}

std::expected<CliOptions, ParseError> ParseCliArgs(
    std::span<const std::string_view> args) {
  CliOptions opts{};
  if (args.empty()) {
    opts.command = CommandKind::kHelp;
    return opts;
  }

  // Allow leading global options before the subcommand (e.g. --json status).
  size_t i = 0U;
  while (i < args.size() && !args[i].empty() && args[i][0] == '-') {
    const std::string_view arg = args[i];
    if (arg == "-h" || arg == "--help") {
      opts.command = CommandKind::kHelp;
      return opts;
    }
    if (arg == "-v" || arg == "--version") {
      opts.command = CommandKind::kVersion;
      ++i;
      // Allow trailing --json after --version.
      while (i < args.size()) {
        if (args[i] == "--json") {
          opts.json = true;
          ++i;
          continue;
        }
        return std::unexpected(ParseError{
            "Unexpected argument '" + std::string(args[i]) + "' after --version",
            "Use 'openpico-cli version [--json]'."});
      }
      return opts;
    }
    ParseError err{};
    const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
    if (common_rc < 0) {
      return std::unexpected(std::move(err));
    }
    if (common_rc == 0) {
      return std::unexpected(ParseError{
          "Unknown global option '" + std::string(arg) + "'",
          "Run 'openpico-cli --help' for supported commands and options."});
    }
    ++i;
  }

  if (i >= args.size()) {
    return std::unexpected(ParseError{
        "Missing subcommand", "Run 'openpico-cli --help' to list commands."});
  }

  const std::string_view cmd = args[i++];
  if (cmd == "help") {
    opts.command = CommandKind::kHelp;
    if (i < args.size()) {
      opts.help_topic = std::string(args[i]);
    }
    return opts;
  }

  // Subcommand --help shortcut.
  for (size_t j = i; j < args.size(); ++j) {
    if (args[j] == "-h" || args[j] == "--help") {
      opts.command = CommandKind::kHelp;
      opts.help_topic = std::string(cmd);
      return opts;
    }
  }

  if (cmd == "version") {
    opts.command = CommandKind::kVersion;
    for (; i < args.size(); ++i) {
      if (args[i] == "--json") {
        opts.json = true;
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(args[i]) + "' for 'version'",
            "Usage: openpico-cli version [--json]"});
      }
    }
    return opts;
  }

  if (cmd == "doctor") {
    opts.command = CommandKind::kDoctor;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;
      if (args[i] == "--skip-hw-probe") {
        opts.skip_hw_probe = true;
      } else if (args[i] == "--deep") {
        opts.deep = true;
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(args[i]) + "' for 'doctor'",
            "Run 'openpico-cli help doctor' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "status") {
    opts.command = CommandKind::kStatus;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;
      if (args[i] == "--require-online") {
        opts.require_online = true;
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(args[i]) + "' for 'status'",
            "Run 'openpico-cli help status' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "connect") {
    opts.command = CommandKind::kConnect;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--ip") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!IsValidIpv4(*val)) {
          return std::unexpected(ParseError{
              "Invalid IPv4 address '" + std::string(*val) + "'",
              "Provide a valid IPv4 address, e.g. --ip 192.168.1.42."});
        }
        opts.ip = std::string(*val);
      } else if (arg == "--port") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!ParseUint16(*val, &opts.port)) {
          return std::unexpected(ParseError{
              "Invalid --port '" + std::string(*val) + "'", "Expected 1..65535."});
        }
      } else if (arg == "--token") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.token = std::string(*val);
      } else if (arg == "--device-id") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.device_id = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'connect'",
            "Run 'openpico-cli help connect' for usage."});
      }
    }
    if (opts.ip.empty()) {
      return std::unexpected(ParseError{
          "Missing required option --ip <ipv4> for 'connect'",
          "Run 'openpico-cli help connect' for usage."});
    }
    return opts;
  }

  if (cmd == "disconnect") {
    opts.command = CommandKind::kDisconnect;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--device-id") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.device_id = std::string(*val);
      } else if (arg == "--reason") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.reason = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'disconnect'",
            "Run 'openpico-cli help disconnect' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "pair") {
    opts.command = CommandKind::kPair;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'pair' (expected 'confirm' or 'reject')",
          "Run 'openpico-cli help pair' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "confirm") {
      opts.pair_action = PairAction::kConfirm;
    } else if (action == "reject") {
      opts.pair_action = PairAction::kReject;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'pair' action '" + std::string(action) + "'",
          "Expected 'confirm' or 'reject'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--request-id") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.request_id = std::string(*val);
      } else if (arg == "--device-id") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.device_id = std::string(*val);
      } else if (arg == "--connection") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (*val != "tcp" && *val != "usb") {
          return std::unexpected(ParseError{
              "Invalid --connection '" + std::string(*val) + "'",
              "Expected 'tcp' or 'usb'."});
        }
        opts.connection_type = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'pair'",
            "Run 'openpico-cli help pair' for usage."});
      }
    }
    if (opts.request_id.empty()) {
      return std::unexpected(ParseError{
          "Missing required option --request-id <id> for 'pair'",
          "Run 'openpico-cli help pair' for usage."});
    }
    return opts;
  }

  if (cmd == "stream") {
    opts.command = CommandKind::kStream;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'stream' (expected 'start' or 'stop')",
          "Run 'openpico-cli help stream' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "start") {
      opts.stream_action = StreamAction::kStart;
    } else if (action == "stop") {
      opts.stream_action = StreamAction::kStop;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'stream' action '" + std::string(action) + "'",
          "Expected 'start' or 'stop'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--display") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.display_id = std::string(*val);
      } else if (arg == "--codec") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!IsValidCodec(*val)) {
          return std::unexpected(ParseError{
              "Invalid --codec '" + std::string(*val) + "'",
              "Supported codecs: avc, hevc, hevc10, av1."});
        }
        opts.codec = std::string(*val);
      } else if (arg == "--bitrate") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        int32_t mbps = 0;
        if (!ParseInt32(*val, &mbps) || mbps < 20 || mbps > 1000) {
          return std::unexpected(ParseError{
              "Invalid --bitrate '" + std::string(*val) + "'",
              "Expected Mbps in 20..1000 (20..600 for hevc/hevc10/av1)."});
        }
        opts.bitrate_mbps = mbps;
      } else if (arg == "--fps") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        int32_t fps = 0;
        if (!ParseInt32(*val, &fps) || fps < 15 || fps > 144) {
          return std::unexpected(ParseError{
              "Invalid --fps '" + std::string(*val) + "'",
              "Expected Hz in 15..144."});
        }
        opts.fps = fps;
      } else if (arg == "--width") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        int32_t w = 0;
        if (!ParseInt32(*val, &w) || w < 64 || w > 7680) {
          return std::unexpected(ParseError{
              "Invalid --width '" + std::string(*val) + "'", "Expected 64..7680."});
        }
        opts.width = w;
      } else if (arg == "--height") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        int32_t h = 0;
        if (!ParseInt32(*val, &h) || h < 64 || h > 4320) {
          return std::unexpected(ParseError{
              "Invalid --height '" + std::string(*val) + "'", "Expected 64..4320."});
        }
        opts.height = h;
      } else if (arg == "--request-id") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.request_id = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'stream'",
            "Run 'openpico-cli help stream' for usage."});
      }
    }
    if (opts.bitrate_mbps.has_value() && !opts.codec.empty() && opts.codec != "avc" &&
        *opts.bitrate_mbps > 600) {
      return std::unexpected(ParseError{
          "Bitrate " + std::to_string(*opts.bitrate_mbps) +
              " Mbps exceeds 600 Mbps ceiling for codec '" + opts.codec + "'",
          "Only 'avc' allows bitrates up to 1000 Mbps (WP-8/WP-9)."});
    }
    return opts;
  }

  if (cmd == "audio") {
    opts.command = CommandKind::kAudio;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--output") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!IsValidAudioOutput(*val)) {
          return std::unexpected(ParseError{
              "Invalid --output '" + std::string(*val) + "'",
              "Expected one of: hmd, pc, both."});
        }
        opts.audio_output = std::string(*val);
      } else if (arg == "--mic") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        bool enabled = false;
        if (!ParseBoolToggle(*val, &enabled)) {
          return std::unexpected(ParseError{
              "Invalid --mic '" + std::string(*val) + "'", "Expected 'on' or 'off'."});
        }
        opts.audio_mic = enabled;
      } else if (arg == "--mic-volume") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        int32_t vol = 0;
        if (!ParseInt32(*val, &vol) || vol < 0 || vol > 100) {
          return std::unexpected(ParseError{
              "Invalid --mic-volume '" + std::string(*val) + "'",
              "Expected integer percentage 0..100."});
        }
        opts.audio_mic_volume = vol;
      } else if (arg == "--change-default-mic") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        bool flag = false;
        if (!ParseBoolToggle(*val, &flag)) {
          return std::unexpected(ParseError{
              "Invalid --change-default-mic '" + std::string(*val) + "'",
              "Expected 'on' or 'off'."});
        }
        opts.audio_change_default_mic = flag;
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'audio'",
            "Run 'openpico-cli help audio' for usage."});
      }
    }
    if (!opts.audio_output.has_value() && !opts.audio_mic.has_value() &&
        !opts.audio_mic_volume.has_value() && !opts.audio_change_default_mic.has_value()) {
      return std::unexpected(ParseError{
          "No audio setting specified",
          "Specify at least one of --output, --mic, --mic-volume, or --change-default-mic."});
    }
    return opts;
  }

  if (cmd == "send-event") {
    opts.command = CommandKind::kSendEvent;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--type") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.event_type = std::string(*val);
      } else if (arg == "--payload") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        opts.event_payload = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'send-event'",
            "Run 'openpico-cli help send-event' for usage."});
      }
    }
    if (opts.event_type.empty()) {
      return std::unexpected(ParseError{
          "Missing required option --type <EventType> for 'send-event'",
          "Run 'openpico-cli help send-event' for usage."});
    }
    if (opts.event_payload.empty()) {
      return std::unexpected(ParseError{
          "Missing required option --payload <json> for 'send-event'",
          "Run 'openpico-cli help send-event' for usage."});
    }
    if (opts.event_type != "UnConnectJsonCommandEvent") {
      const auto parsed = nlohmann::json::parse(
          opts.event_payload.begin(), opts.event_payload.end(), nullptr, false);
      if (parsed.is_discarded()) {
        return std::unexpected(ParseError{
            "Invalid JSON passed to --payload",
            "Pass a valid JSON object string (e.g. '{\"contents\":\"{}\"}')."});
      }
    }
    return opts;
  }

  if (cmd == "logs") {
    opts.command = CommandKind::kLogs;
    if (i >= args.size() || args[i] != "export") {
      return std::unexpected(ParseError{
          "Expected 'logs export --out <path>'",
          "Run 'openpico-cli help logs' for usage."});
    }
    ++i;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--out") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--out path must not be empty or contain control characters",
              "Run 'openpico-cli help logs' for usage."});
        }
        opts.logs_out_path = std::string(*val);
      } else if (arg == "--source-dir") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--source-dir path must not be empty or contain control characters",
              "Run 'openpico-cli help logs' for usage."});
        }
        opts.logs_source_dir = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'logs export'",
            "Run 'openpico-cli help logs' for usage."});
      }
    }
    if (opts.logs_out_path.empty()) {
      return std::unexpected(ParseError{
          "Missing required option --out <path> for 'logs export'",
          "Run 'openpico-cli help logs' for usage."});
    }
    return opts;
  }

  if (cmd == "optimize") {
    opts.command = CommandKind::kOptimize;
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--dry-run") {
        opts.optimize_dry_run = true;
      } else if (arg == "--usb") {
        opts.optimize_usb = true;
      } else if (arg == "--hmd") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--hmd model must not be empty or contain control characters",
              "Run 'openpico-cli help optimize' for usage."});
        }
        opts.optimize_hmd_model = std::string(*val);
      } else if (arg == "--config") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--config path must not be empty or contain control characters",
              "Run 'openpico-cli help optimize' for usage."});
        }
        opts.optimize_config_path = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'optimize'",
            "Run 'openpico-cli help optimize' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "steamvr") {
    opts.command = CommandKind::kSteamVr;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'steamvr' (expected 'install', 'uninstall', or 'status')",
          "Run 'openpico-cli help steamvr' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "install") {
      opts.steamvr_action = SteamVrAction::kInstall;
    } else if (action == "uninstall") {
      opts.steamvr_action = SteamVrAction::kUninstall;
    } else if (action == "status") {
      opts.steamvr_action = SteamVrAction::kStatus;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'steamvr' action '" + std::string(action) + "'",
          "Expected 'install', 'uninstall', or 'status'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--steamvr-dir") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--steamvr-dir path must not be empty or contain control characters",
              "Run 'openpico-cli help steamvr' for usage."});
        }
        opts.steamvr_dir = std::string(*val);
      } else if (arg == "--driver-dir") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (val->empty() || HasControlChar(*val)) {
          return std::unexpected(ParseError{
              "--driver-dir path must not be empty or contain control characters",
              "Run 'openpico-cli help steamvr' for usage."});
        }
        opts.steamvr_driver_dir = std::string(*val);
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'steamvr'",
            "Run 'openpico-cli help steamvr' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "vrcft") {
    opts.command = CommandKind::kVrcft;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'vrcft' (expected 'status' or 'test')",
          "Run 'openpico-cli help vrcft' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "status") {
      opts.vrcft_action = VrcftAction::kStatus;
    } else if (action == "test") {
      opts.vrcft_action = VrcftAction::kTest;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'vrcft' action '" + std::string(action) + "'",
          "Expected 'status' or 'test'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;

      const std::string_view arg = args[i];
      if (arg == "--host") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!ParseVrcftHost(*val, &opts.vrcft_host)) {
          return std::unexpected(ParseError{
              "Invalid --host '" + std::string(*val) + "'",
              "Provide a valid IPv4/IPv6 address or 'localhost'."});
        }
      } else if (arg == "--port") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!ParseUint16(*val, &opts.vrcft_port)) {
          return std::unexpected(ParseError{
              "Invalid --port '" + std::string(*val) + "'", "Expected 1..65535."});
        }
      } else if (arg == "--query-port") {
        auto val = RequireValue(args, &i, arg);
        if (!val) return std::unexpected(std::move(val.error()));
        if (!ParseUint16(*val, &opts.vrcft_query_port)) {
          return std::unexpected(ParseError{
              "Invalid --query-port '" + std::string(*val) + "'", "Expected 1..65535."});
        }
      } else {
        return std::unexpected(ParseError{
            "Unknown option '" + std::string(arg) + "' for 'vrcft'",
            "Run 'openpico-cli help vrcft' for usage."});
      }
    }
    return opts;
  }

  if (cmd == "dpvr") {
    opts.command = CommandKind::kDpVr;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'dpvr' (expected 'probe' or 'status')",
          "Run 'openpico-cli help dpvr' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "probe") {
      opts.dpvr_action = DpVrAction::kProbe;
    } else if (action == "status") {
      opts.dpvr_action = DpVrAction::kStatus;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'dpvr' action '" + std::string(action) + "'",
          "Expected 'probe' or 'status'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;
      return std::unexpected(ParseError{
          "Unknown option '" + std::string(args[i]) + "' for 'dpvr'",
          "Run 'openpico-cli help dpvr' for usage."});
    }
    return opts;
  }

  if (cmd == "pch") {
    opts.command = CommandKind::kPch;
    if (i >= args.size()) {
      return std::unexpected(ParseError{
          "Missing action for 'pch' (expected 'status')",
          "Run 'openpico-cli help pch' for usage."});
    }
    const std::string_view action = args[i++];
    if (action == "status") {
      opts.pch_action = PchAction::kStatus;
    } else {
      return std::unexpected(ParseError{
          "Invalid 'pch' action '" + std::string(action) + "'",
          "Expected 'status'."});
    }
    for (; i < args.size(); ++i) {
      ParseError err{};
      const int common_rc = TryConsumeCommonFlag(args, &i, &opts, &err);
      if (common_rc < 0) return std::unexpected(std::move(err));
      if (common_rc > 0) continue;
      return std::unexpected(ParseError{
          "Unknown option '" + std::string(args[i]) + "' for 'pch'",
          "Run 'openpico-cli help pch' for usage."});
    }
    return opts;
  }

  return std::unexpected(ParseError{
      "Unknown command '" + std::string(cmd) + "'",
      "Run 'openpico-cli --help' for available commands."});
}

}  // namespace openpico::cli
