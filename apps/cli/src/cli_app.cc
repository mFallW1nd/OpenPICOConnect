#include "openpico/cli/cli_app.h"

#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/cli/arg_parser.h"
#include "openpico/cli/doctor.h"
#include "openpico/cli/ipc_commands.h"
#include "openpico/cli/logs_export.h"
#include "openpico/cli/optimize.h"
#include "openpico/cli/vr_commands.h"
#include "openpico/vr/dp_vr_display.h"

namespace openpico::cli {

namespace {

std::string BoolTag(bool v) { return v ? "enabled" : "disabled"; }

CommandResult RunVersionCommand() {
  const BuildFeatures f = GetCompiledBuildFeatures();
  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"name", "openpico-cli"},
      {"version", f.version},
      {"protocol_target", std::string(kProtocolTarget)},
      {"features",
       {
           {"nvenc_runtime", f.has_nvenc_runtime},
           {"vaapi", f.has_vaapi},
           {"vulkan", f.has_vulkan},
           {"drm", f.has_drm},
           {"pipewire", f.has_pipewire},
           {"wayland", f.has_wayland},
           {"wayland_drm_lease", f.has_wayland_drm_lease},
           {"portal_gio", f.has_portal_gio},
           {"libei", f.has_libei},
           {"uinput", f.has_uinput},
           {"x11", f.has_x11},
           {"desktop_shell", f.has_desktop_shell},
           {"libusb_runtime", f.has_libusb_runtime},
       }},
  };

  std::ostringstream oss;
  oss << "openpico-cli " << f.version << "\n"
      << "Protocol target : " << kProtocolTarget << "\n"
      << "Video backends  : NVENC(dlopen)=" << BoolTag(f.has_nvenc_runtime)
      << ", VA-API=" << BoolTag(f.has_vaapi) << ", Vulkan=" << BoolTag(f.has_vulkan)
      << ", DRM=" << BoolTag(f.has_drm) << "\n"
      << "Audio / Capture : PipeWire=" << BoolTag(f.has_pipewire)
      << ", Wayland=" << BoolTag(f.has_wayland) << ", Portal/GIO=" << BoolTag(f.has_portal_gio)
      << ", X11=" << BoolTag(f.has_x11) << "\n"
      << "Input / USB / UI: libei=" << BoolTag(f.has_libei)
      << ", uinput=" << BoolTag(f.has_uinput)
      << ", libusb(dlopen)=" << BoolTag(f.has_libusb_runtime)
      << ", GTK3/WebKitGTK=" << BoolTag(f.has_desktop_shell) << "\n";
  out.human_output = oss.str();
  return out;
}

void EmitResult(const CommandResult& res, bool as_json, CliIo io) {
  std::ostream& out = io.out != nullptr ? *io.out : std::cout;
  std::ostream& err = io.err != nullptr ? *io.err : std::cerr;
  if (as_json) {
    out << res.json_output.dump(2) << "\n";
    return;
  }
  if (res.exit_code == kExitOk) {
    out << res.human_output;
  } else {
    err << res.human_output;
  }
}

}  // namespace

BuildFeatures GetCompiledBuildFeatures() {
  BuildFeatures f{};
#if defined(OPENPICO_PROJECT_VERSION)
  f.version = OPENPICO_PROJECT_VERSION;
#endif
#if defined(OPENPICO_CLI_HAS_VAAPI)
  f.has_vaapi = true;
#endif
#if defined(OPENPICO_CLI_HAS_VULKAN)
  f.has_vulkan = true;
#endif
#if defined(OPENPICO_CLI_HAS_DRM)
  f.has_drm = true;
#endif
#if defined(OPENPICO_CLI_HAS_PIPEWIRE)
  f.has_pipewire = true;
#endif
#if defined(OPENPICO_CLI_HAS_WAYLAND)
  f.has_wayland = true;
#endif
  f.has_wayland_drm_lease = vr::WaylandDrmLeaseManager::IsCompiledWithWaylandDrmLease();
#if defined(OPENPICO_CLI_HAS_GIO)
  f.has_portal_gio = true;
#endif
#if defined(OPENPICO_CLI_HAS_LIBEI)
  f.has_libei = true;
#endif
#if defined(OPENPICO_CLI_HAS_X11)
  f.has_x11 = true;
#endif
#if defined(OPENPICO_CLI_HAS_DESKTOP_SHELL)
  f.has_desktop_shell = true;
#endif
  return f;
}

int RunCli(std::span<const std::string_view> args, CliIo io, const CliRuntimeConfig& runtime) {
  std::ostream& out = io.out != nullptr ? *io.out : std::cout;
  std::ostream& err = io.err != nullptr ? *io.err : std::cerr;

  const auto parsed = ParseCliArgs(args);
  if (!parsed) {
    err << "Error: " << parsed.error().message << "\n";
    if (!parsed.error().hint.empty()) {
      err << parsed.error().hint << "\n";
    }
    return kExitUsage;
  }

  const CliOptions& opts = *parsed;
  if (opts.json) {
    openpico::base::SetLogLevel(spdlog::level::err);
  }
  switch (opts.command) {
    case CommandKind::kHelp:
      out << FormatUsage(opts.help_topic);
      return kExitOk;

    case CommandKind::kVersion: {
      const CommandResult res = RunVersionCommand();
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kDoctor: {
      const DoctorReport report = RunDoctor(opts, runtime);
      if (opts.json) {
        out << DoctorReportToJson(report).dump(2) << "\n";
      } else {
        out << FormatDoctorReportHuman(report);
      }
      return report.error_count > 0U ? kExitError : kExitOk;
    }

    case CommandKind::kStatus: {
      const CommandResult res = RunStatusCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kConnect: {
      const CommandResult res = RunConnectCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kDisconnect: {
      const CommandResult res = RunDisconnectCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kPair: {
      const CommandResult res = RunPairCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kStream: {
      const CommandResult res = RunStreamCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kAudio: {
      const CommandResult res = RunAudioCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kSendEvent: {
      const CommandResult res = RunSendEventCommand(opts);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kLogs: {
      const CommandResult res = RunLogsExportCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kOptimize: {
      const CommandResult res = RunOptimizeCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kSteamVr: {
      const CommandResult res = RunSteamVrCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kVrcft: {
      const CommandResult res = RunVrcftCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kDpVr: {
      const CommandResult res = RunDpVrCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }

    case CommandKind::kPch: {
      const CommandResult res = RunPchCommand(opts, runtime);
      EmitResult(res, opts.json, io);
      return res.exit_code;
    }
  }
  return kExitUsage;
}

}  // namespace openpico::cli
