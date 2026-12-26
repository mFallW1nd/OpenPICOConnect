#include "openpico/cli/doctor.h"

#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/usb2_transport.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/system_info.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/media/audio/pipewire_audio_backend.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/protocol/rpc_cmd_ids.h"

namespace openpico::cli {

namespace {

std::string ReadEnvOrEmpty(const char* name) {
  const char* val = std::getenv(name);
  return val != nullptr ? std::string(val) : std::string{};
}

void RecordCheck(DoctorReport* report, DoctorCheck check) {
  if (check.status == "ok") {
    report->ok_count += 1U;
  } else if (check.status == "warn") {
    report->warn_count += 1U;
  } else {
    report->error_count += 1U;
  }
  report->checks.push_back(std::move(check));
}

bool LineMatchesUdevAttr(std::string_view line, std::string_view key,
                         std::string_view hex_val) {
  const std::string attr_pat =
      "ATTR{" + std::string(key) + "}==\"" + std::string(hex_val) + "\"";
  const std::string attrs_pat =
      "ATTRS{" + std::string(key) + "}==\"" + std::string(hex_val) + "\"";
  return line.find(attr_pat) != std::string_view::npos ||
         line.find(attrs_pat) != std::string_view::npos;
}

uint32_t CountMatchedUdevRules(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return 0U;
  }

  std::vector<std::string> rule_lines;
  std::string line;
  while (std::getline(in, line)) {
    const size_t first = line.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || line[first] == '#') {
      continue;
    }
    rule_lines.push_back(line.substr(first));
  }

  uint32_t matched = 0U;
  char vid_hex[8] = {};
  char pid_hex[8] = {};
  for (const auto& entry : base::kDefaultUsbDeviceDescriptorInfoList) {
    std::snprintf(vid_hex, sizeof(vid_hex), "%04x", static_cast<unsigned>(entry.vendor_id));
    std::snprintf(pid_hex, sizeof(pid_hex), "%04x", static_cast<unsigned>(entry.product_id));
    for (const auto& rline : rule_lines) {
      if (LineMatchesUdevAttr(rline, "idVendor", vid_hex) &&
          LineMatchesUdevAttr(rline, "idProduct", pid_hex)) {
        matched += 1U;
        break;
      }
    }
  }
  return matched;
}

std::string ResolveEndpointDisplay(const CliOptions& opts) {
  if (!opts.tcp_endpoint.empty()) {
    return "tcp://" + opts.tcp_host + ":" + std::to_string(opts.tcp_port);
  }
  if (!opts.pipe_path.empty()) {
    return base::ResolveLocalStreamPath(opts.pipe_path);
  }
  return std::string(protocol::ipc_constants::kLocalStreamPath);
}

}  // namespace

DoctorReport RunDoctor(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  DoctorReport report{};
  const BuildFeatures features = GetCompiledBuildFeatures();
  report.cli_version = features.version;
  report.protocol_target = std::string(kProtocolTarget);

  // 1. OS, Kernel, and Desktop Session
  report.os_name = capture::SystemInfo::GetOsName();
  report.os_version = capture::SystemInfo::GetOsVersion();
  utsname uts{};
  if (::uname(&uts) == 0) {
    report.kernel_release = uts.release;
    report.architecture = uts.machine;
  }
  report.session_type = ReadEnvOrEmpty("XDG_SESSION_TYPE");
  if (report.session_type.empty()) {
    if (!ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
      report.session_type = "wayland";
    } else if (!ReadEnvOrEmpty("DISPLAY").empty()) {
      report.session_type = "x11";
    } else {
      report.session_type = "headless";
    }
  }
  report.desktop_env = ReadEnvOrEmpty("XDG_CURRENT_DESKTOP");

  RecordCheck(
      &report,
      DoctorCheck{
          .id = "os_session",
          .category = "system",
          .status = "ok",
          .summary = report.os_name + " (" + report.kernel_release + ", " + report.session_type +
                     ")",
          .detail = "arch=" + report.architecture +
                    (report.desktop_env.empty() ? "" : ", desktop=" + report.desktop_env),
          .remediation = "",
      });

  // 2. GPUs & Live GPU Monitor
  report.gpus = capture::SystemInfo::GetGpus();
  report.gpu_driver_version = capture::SystemInfo::GetGpuDriverVersion();
  if (!opts.skip_hw_probe) {
    auto monitor = capture::CreateBestGpuMonitorBackend();
    if (monitor != nullptr) {
      report.gpu_monitor_backend = std::string(monitor->Name());
      if (monitor->Initialize()) {
        const auto sample = monitor->QueryMetrics();
        report.gpu_metrics_valid = sample.valid;
        report.gpu_percent_3d = sample.percent_3d;
        report.gpu_percent_encode = sample.percent_encode;
        report.gpu_percent_memory = sample.percent_memory;
        if (report.gpu_driver_version.empty() && !sample.driver_version.empty()) {
          report.gpu_driver_version = sample.driver_version;
        }
        monitor->Shutdown();
      }
    }
  }

  if (!report.gpus.empty()) {
    std::ostringstream detail;
    detail << "driver=" << (report.gpu_driver_version.empty() ? "unknown"
                                                              : report.gpu_driver_version);
    if (report.gpu_metrics_valid) {
      detail << ", monitor=" << report.gpu_monitor_backend
             << " (3d=" << static_cast<int>(report.gpu_percent_3d)
             << "%, enc=" << static_cast<int>(report.gpu_percent_encode)
             << "%, mem=" << static_cast<int>(report.gpu_percent_memory) << "%)";
    }
    RecordCheck(&report, DoctorCheck{
                             .id = "gpu",
                             .category = "gpu",
                             .status = "ok",
                             .summary = std::to_string(report.gpus.size()) + " GPU(s): " +
                                        report.gpus.front(),
                             .detail = detail.str(),
                             .remediation = "",
                         });
  } else {
    RecordCheck(&report,
                DoctorCheck{
                    .id = "gpu",
                    .category = "gpu",
                    .status = "warn",
                    .summary = "No GPU detected via DRM/NVML",
                    .detail = "Hardware encoding may fall back to software",
                    .remediation = "Verify GPU kernel drivers and /dev/dri permissions.",
                });
  }

  // 3. Hardware Video Encoders
  bool any_hw_h264 = false;
  bool any_hw_hevc = false;
  bool any_hw_hevc10 = false;
  bool any_hw_av1 = false;
  if (!opts.skip_hw_probe) {
    const auto probed = media::video::ProbeSystemEncoders();
    for (const auto& cap : probed) {
      DoctorEncoderEntry entry{};
      entry.render_node = cap.render_node;
      entry.gpu_name = cap.gpu_name;
      entry.driver_name = cap.driver_name;
      entry.backend = std::string(media::video::ToString(cap.backend));
      entry.h264 = cap.supports_h264;
      entry.hevc_8bit = cap.supports_hevc_8bit;
      entry.hevc_10bit = cap.supports_hevc_10bit;
      entry.av1 = cap.supports_av1;
      if (cap.backend != media::video::EncoderBackendType::kSoftware &&
          cap.backend != media::video::EncoderBackendType::kMock) {
        any_hw_h264 = any_hw_h264 || cap.supports_h264;
        any_hw_hevc = any_hw_hevc || cap.supports_hevc_8bit;
        any_hw_hevc10 = any_hw_hevc10 || cap.supports_hevc_10bit;
        any_hw_av1 = any_hw_av1 || cap.supports_av1;
      }
      report.encoders.push_back(std::move(entry));
    }
  }
  {
    std::ostringstream summary;
    summary << "HW codecs: H.264=" << (any_hw_h264 ? "yes" : "no")
            << ", HEVC=" << (any_hw_hevc ? "yes" : "no")
            << ", HEVC-10=" << (any_hw_hevc10 ? "yes" : "no")
            << ", AV1=" << (any_hw_av1 ? "yes" : "no");
    RecordCheck(
        &report,
        DoctorCheck{
            .id = "video_encoders",
            .category = "video",
            .status = (any_hw_h264 || any_hw_hevc || opts.skip_hw_probe) ? "ok" : "warn",
            .summary = opts.skip_hw_probe ? "Hardware encoder probe skipped" : summary.str(),
            .detail = std::to_string(report.encoders.size()) + " encoder backend entry(ies) probed",
            .remediation = (any_hw_h264 || any_hw_hevc || opts.skip_hw_probe)
                               ? ""
                               : "Install NVIDIA driver (libnvidia-encode.so.1) or Mesa VA-API / "
                                 "Vulkan Video drivers for zero-copy hardware encoding.",
        });
  }

  // 4. PipeWire Audio Daemon
  report.pipewire_compiled = media::audio::PipeWireAudioBackend::IsCompiledWithPipeWire();
  if (report.pipewire_compiled && !opts.skip_hw_probe) {
    media::audio::PipeWireBackendOptions pw_opts{};
    pw_opts.allow_default_switching = false;
    pw_opts.connect_timeout_ms = 500U;
    media::audio::PipeWireAudioBackend pw(pw_opts);
    const common::Result init_res = pw.Initialize();
    if (init_res.ok()) {
      report.pipewire_available = true;
      const auto speakers = pw.GetSpeakers();
      const auto mics = pw.GetMicrophones();
      report.pipewire_speakers = static_cast<uint32_t>(speakers.size());
      report.pipewire_microphones = static_cast<uint32_t>(mics.size());
      report.default_speaker_id = pw.GetDefaultSpeakerId();
      report.default_mic_id = pw.GetDefaultMicrophoneId();
      pw.Shutdown();
    }
  }
  RecordCheck(
      &report,
      DoctorCheck{
          .id = "pipewire",
          .category = "audio",
          .status = report.pipewire_available ? "ok" : "warn",
          .summary = report.pipewire_available
                         ? ("PipeWire online (" + std::to_string(report.pipewire_speakers) +
                            " sink(s), " + std::to_string(report.pipewire_microphones) +
                            " source(s))")
                         : (report.pipewire_compiled ? "PipeWire daemon unreachable"
                                                     : "Built without libpipewire-0.3"),
          .detail = report.default_speaker_id.empty()
                        ? ""
                        : ("default_sink=" + report.default_speaker_id),
          .remediation = report.pipewire_available
                             ? ""
                             : "Ensure PipeWire is running: systemctl --user start pipewire "
                               "wireplumber",
      });

  // 5. Device ACLs (/dev/uinput and /dev/dri/*)
  report.uinput_rw = (::access("/dev/uinput", R_OK | W_OK) == 0);
  {
    std::error_code ec;
    const std::filesystem::path dri_dir("/dev/dri");
    if (std::filesystem::exists(dri_dir, ec)) {
      for (const auto& entry : std::filesystem::directory_iterator(dri_dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("renderD", 0U) != 0U && name.rfind("card", 0U) != 0U) {
          continue;
        }
        const std::string dev = entry.path().string();
        if (::access(dev.c_str(), R_OK | W_OK) == 0) {
          report.dri_nodes_rw.push_back(dev);
        } else {
          report.dri_nodes_denied.push_back(dev);
        }
      }
      std::sort(report.dri_nodes_rw.begin(), report.dri_nodes_rw.end());
      std::sort(report.dri_nodes_denied.begin(), report.dri_nodes_denied.end());
    }
  }
  RecordCheck(&report,
              DoctorCheck{
                  .id = "uinput_acl",
                  .category = "input",
                  .status = report.uinput_rw ? "ok" : "warn",
                  .summary = report.uinput_rw ? "/dev/uinput readable & writable"
                                              : "/dev/uinput not writable by current user",
                  .detail = "Required for uinput fallback input injection",
                  .remediation =
                      report.uinput_rw
                          ? ""
                          : "Add user to 'input' group or configure udev uaccess for /dev/uinput.",
              });
  RecordCheck(&report,
              DoctorCheck{
                  .id = "dri_acl",
                  .category = "gpu",
                  .status = !report.dri_nodes_rw.empty() ? "ok" : "warn",
                  .summary = std::to_string(report.dri_nodes_rw.size()) +
                             " /dev/dri node(s) rw-accessible",
                  .detail = report.dri_nodes_denied.empty()
                                ? ""
                                : (std::to_string(report.dri_nodes_denied.size()) +
                                   " node(s) denied"),
                  .remediation = !report.dri_nodes_rw.empty()
                                     ? ""
                                     : "Add user to 'render' and 'video' groups.",
              });

  // 6. USB Transport (libusb-1.0.so.0 runtime dlopen + 99-pico-vr.rules)
  base::LibusbDynamicLoader usb_loader;
  report.libusb_loaded = usb_loader.Load("libusb-1.0.so.0");
  {
    std::vector<std::filesystem::path> rule_candidates;
    if (!runtime.udev_rules_override.empty()) {
      rule_candidates.emplace_back(runtime.udev_rules_override);
    } else {
      rule_candidates.emplace_back("/etc/udev/rules.d/99-pico-vr.rules");
      rule_candidates.emplace_back("/usr/lib/udev/rules.d/99-pico-vr.rules");
      rule_candidates.emplace_back("/lib/udev/rules.d/99-pico-vr.rules");
    }
    std::error_code ec;
    for (const auto& cand : rule_candidates) {
      if (std::filesystem::is_regular_file(cand, ec)) {
        report.udev_rules_installed = true;
        report.udev_rules_path = cand.string();
        report.udev_rules_matched_count = CountMatchedUdevRules(cand);
        break;
      }
    }
  }
  RecordCheck(
      &report,
      DoctorCheck{
          .id = "usb_transport",
          .category = "usb",
          .status = (report.libusb_loaded && report.udev_rules_installed &&
                     report.udev_rules_matched_count ==
                         base::kDefaultUsbDeviceDescriptorInfoList.size())
                        ? "ok"
                        : "warn",
          .summary = std::string("libusb-1.0=") + (report.libusb_loaded ? "loaded" : "missing") +
                     ", udev_rules=" +
                     (report.udev_rules_installed
                          ? (std::to_string(report.udev_rules_matched_count) + "/30 VID:PIDs")
                          : "not installed"),
          .detail = report.udev_rules_path,
          .remediation =
              (report.libusb_loaded && report.udev_rules_installed &&
               report.udev_rules_matched_count == base::kDefaultUsbDeviceDescriptorInfoList.size())
                  ? ""
                  : "Install libusb-1.0-0 and run packaging/scripts/install-system-integration.sh "
                    "to install /etc/udev/rules.d/99-pico-vr.rules.",
      });

  // 7. Network Interfaces (non-loopback, non-TUN, non-container bridges)
  const auto ifaces = base::GetLocalInterfaces(/*include_virtual=*/false);
  for (const auto& iface : ifaces) {
    report.network_interfaces.push_back(DoctorNetworkInterface{
        .name = iface.name,
        .ipv4 = iface.ipv4,
        .wireless = iface.is_wireless,
        .default_route = iface.is_default_route,
    });
  }
  RecordCheck(&report,
              DoctorCheck{
                  .id = "network",
                  .category = "network",
                  .status = !report.network_interfaces.empty() ? "ok" : "warn",
                  .summary = !report.network_interfaces.empty()
                                 ? (std::to_string(report.network_interfaces.size()) +
                                    " active LAN IPv4 interface(s): " +
                                    report.network_interfaces.front().name + " (" +
                                    report.network_interfaces.front().ipv4 + ")")
                                 : "No active physical IPv4 interface detected",
                  .detail = "Excludes loopback, TUN VPNs, and Docker/LXC bridges",
                  .remediation = !report.network_interfaces.empty()
                                     ? ""
                                     : "Connect to Wi-Fi/Ethernet for wireless HMD discovery.",
              });

  // 8. Wayland XDG Desktop Portal hint
  if (report.session_type == "wayland") {
    const bool has_dbus = !ReadEnvOrEmpty("DBUS_SESSION_BUS_ADDRESS").empty();
    RecordCheck(&report,
                DoctorCheck{
                    .id = "xdg_portal",
                    .category = "capture",
                    .status = has_dbus ? "ok" : "warn",
                    .summary = has_dbus ? "Wayland D-Bus session active for XDG Desktop Portals"
                                        : "DBUS_SESSION_BUS_ADDRESS unset in Wayland session",
                    .detail = "ScreenCast + RemoteDesktop portals handle Wayland capture & input",
                    .remediation = has_dbus
                                       ? ""
                                       : "Run inside a standard graphical user session with "
                                         "xdg-desktop-portal running.",
                });
  }

  // 9. Daemon Reachability (/tmp/pico_connect_pipe or --pipe / --tcp)
  report.daemon_endpoint = ResolveEndpointDisplay(opts);
  {
    client::PicoConnectExternalConfig cfg{};
    if (!opts.tcp_endpoint.empty()) {
      cfg.client_config.mode = client::StreamingClientMode::kTcp;
      cfg.client_config.endpoint_host = opts.tcp_host;
      cfg.client_config.endpoint_port = opts.tcp_port;
    } else {
      cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
      if (!opts.pipe_path.empty()) {
        cfg.client_config.endpoint_host = opts.pipe_path;
      }
    }
    cfg.client_config.connect_timeout = std::chrono::milliseconds{opts.timeout_ms};
    client::PICOConnectExternal ext(std::move(cfg));
    const common::Result conn_res =
        ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
    if (conn_res.ok()) {
      report.daemon_online = true;
      report.daemon_service_id = ext.GetServiceId();
      report.daemon_service_version = ext.GetServiceVersion();
      (void)ext.DisconnectFromService();
    }
  }
  RecordCheck(&report,
              DoctorCheck{
                  .id = "daemon",
                  .category = "daemon",
                  .status = report.daemon_online ? "ok" : "warn",
                  .summary = report.daemon_online
                                 ? ("openpico-server online at " + report.daemon_endpoint)
                                 : ("openpico-server not reachable at " + report.daemon_endpoint),
                  .detail = report.daemon_online
                                ? ("service_id=" + report.daemon_service_id +
                                   ", version=" + report.daemon_service_version)
                                : "",
                  .remediation = report.daemon_online
                                     ? ""
                                     : "Start daemon via 'systemctl --user start "
                                       "openpico-server.service' or run 'openpico-server'.",
              });

  return report;
}

nlohmann::json DoctorReportToJson(const DoctorReport& report) {
  nlohmann::json encoders = nlohmann::json::array();
  for (const auto& enc : report.encoders) {
    encoders.push_back({
        {"render_node", enc.render_node},
        {"gpu_name", enc.gpu_name},
        {"driver_name", enc.driver_name},
        {"backend", enc.backend},
        {"h264", enc.h264},
        {"hevc_8bit", enc.hevc_8bit},
        {"hevc_10bit", enc.hevc_10bit},
        {"av1", enc.av1},
    });
  }

  nlohmann::json net = nlohmann::json::array();
  for (const auto& iface : report.network_interfaces) {
    net.push_back({
        {"name", iface.name},
        {"ipv4", iface.ipv4},
        {"wireless", iface.wireless},
        {"default_route", iface.default_route},
    });
  }

  nlohmann::json checks = nlohmann::json::array();
  for (const auto& chk : report.checks) {
    checks.push_back({
        {"id", chk.id},
        {"category", chk.category},
        {"status", chk.status},
        {"summary", chk.summary},
        {"detail", chk.detail},
        {"remediation", chk.remediation},
    });
  }

  return nlohmann::json{
      {"cli_version", report.cli_version},
      {"protocol_target", report.protocol_target},
      {"system",
       {
           {"os_name", report.os_name},
           {"os_version", report.os_version},
           {"kernel_release", report.kernel_release},
           {"architecture", report.architecture},
           {"session_type", report.session_type},
           {"desktop_env", report.desktop_env},
       }},
      {"gpu",
       {
           {"devices", report.gpus},
           {"driver_version", report.gpu_driver_version},
           {"monitor_backend", report.gpu_monitor_backend},
           {"metrics_valid", report.gpu_metrics_valid},
           {"percent_3d", report.gpu_percent_3d},
           {"percent_encode", report.gpu_percent_encode},
           {"percent_memory", report.gpu_percent_memory},
       }},
      {"encoders", encoders},
      {"audio",
       {
           {"pipewire_compiled", report.pipewire_compiled},
           {"pipewire_available", report.pipewire_available},
           {"speakers", report.pipewire_speakers},
           {"microphones", report.pipewire_microphones},
           {"default_speaker_id", report.default_speaker_id},
           {"default_mic_id", report.default_mic_id},
       }},
      {"devices",
       {
           {"uinput_rw", report.uinput_rw},
           {"dri_nodes_rw", report.dri_nodes_rw},
           {"dri_nodes_denied", report.dri_nodes_denied},
       }},
      {"usb",
       {
           {"libusb_loaded", report.libusb_loaded},
           {"udev_rules_installed", report.udev_rules_installed},
           {"udev_rules_path", report.udev_rules_path},
           {"udev_rules_matched", report.udev_rules_matched_count},
           {"udev_rules_expected", base::kDefaultUsbDeviceDescriptorInfoList.size()},
       }},
      {"network_interfaces", net},
      {"daemon",
       {
           {"endpoint", report.daemon_endpoint},
           {"online", report.daemon_online},
           {"service_id", report.daemon_service_id},
           {"service_version", report.daemon_service_version},
       }},
      {"summary",
       {
           {"ok", report.ok_count},
           {"warn", report.warn_count},
           {"error", report.error_count},
       }},
      {"checks", checks},
  };
}

std::string FormatDoctorReportHuman(const DoctorReport& report) {
  std::ostringstream oss;
  oss << "OpenPICOConnect Environment Doctor (v" << report.cli_version << ")\n";
  oss << "Protocol Target : " << report.protocol_target << "\n\n";

  for (const auto& chk : report.checks) {
    const std::string tag =
        chk.status == "ok" ? "[ OK ]" : (chk.status == "warn" ? "[WARN]" : "[FAIL]");
    oss << tag << " " << std::left << std::setw(15) << chk.id << " " << chk.summary << "\n";
    if (!chk.detail.empty()) {
      oss << "                       " << chk.detail << "\n";
    }
    if (!chk.remediation.empty()) {
      oss << "                       -> Fix: " << chk.remediation << "\n";
    }
  }

  if (!report.encoders.empty()) {
    oss << "\nProbed Video Encoders:\n";
    for (const auto& enc : report.encoders) {
      oss << "  - " << enc.render_node << " [" << enc.backend << "] " << enc.gpu_name
          << " (driver=" << enc.driver_name << "):"
          << " H.264=" << (enc.h264 ? "Y" : "N")
          << " HEVC=" << (enc.hevc_8bit ? "Y" : "N")
          << " HEVC10=" << (enc.hevc_10bit ? "Y" : "N")
          << " AV1=" << (enc.av1 ? "Y" : "N") << "\n";
    }
  }

  oss << "\nSummary: " << report.ok_count << " ok, " << report.warn_count << " warn, "
      << report.error_count << " error\n";
  return oss.str();
}

}  // namespace openpico::cli
