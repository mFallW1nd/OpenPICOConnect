#pragma once

#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/net_utils.h"
#include "openpico/capture/system_info.h"
#include "openpico/common/hardware_auto_tune.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/vr/dp_vr_display.h"

namespace openpico::shell {

struct ServiceStatusSnapshot {
  // Exact WP-8/WP-9 enum:
  //   0 = healthy/running
  //   1 = not installed
  //   2 = update required
  //   3 = installed, not running
  int32_t service_status = 3;
  bool service_update_required = false;
  bool pipe_reachable = false;
  bool systemd_unit_active = false;
  std::string daemon_unit = "openpico-server.service";
  std::string pipe_path = "/tmp/pico_connect_pipe";
};

struct LocalNetworkSnapshot {
  std::string interface_or_ssid;
  std::vector<std::string> ipv4_addresses;
  bool wired = false;
};

struct EncoderCapabilityFlags {
  bool nvenc = false;
  bool vaapi = false;
  bool vulkan_video = false;
  bool software = true;
  bool av1 = false;
  bool hevc10 = false;
};

struct LogExportResult {
  std::string status;  // "success" | "cancelled" | "error"
  std::string path;
  std::string message;
  size_t copied_files = 0;
  size_t failed_files = 0;
};

// Abstract supervisor for openpico-server lifecycle, host diagnostics, and log export.
class IServiceSupervisor {
 public:
  virtual ~IServiceSupervisor() = default;

  [[nodiscard]] virtual ServiceStatusSnapshot ProbeServiceStatus() = 0;
  [[nodiscard]] virtual ServiceStatusSnapshot RestartOrStartDaemon() = 0;

  [[nodiscard]] virtual nlohmann::json ProbeHardwareDetect() = 0;
  [[nodiscard]] virtual nlohmann::json ProbeSteamVrDetect() = 0;
  [[nodiscard]] virtual nlohmann::json ProbeLinuxPermissions() = 0;
  [[nodiscard]] virtual nlohmann::json ProbeLinuxDiagnostics() = 0;
  [[nodiscard]] virtual LocalNetworkSnapshot ProbeLocalNetwork() = 0;
  [[nodiscard]] virtual bool CheckSteamVrRunning() = 0;
  [[nodiscard]] virtual std::string GetCpuModel() = 0;
  [[nodiscard]] virtual int32_t GetTotalMemoryGb() = 0;
  [[nodiscard]] virtual std::string GetHostname() = 0;
  [[nodiscard]] virtual bool HasDrmRenderNode() const { return false; }
  [[nodiscard]] virtual common::HardwareProfileInput ProbeHardwareProfile() = 0;
  [[nodiscard]] virtual std::vector<media::video::GpuEncoderCapability> ProbeSystemEncoders() {
    return {};
  }
  [[nodiscard]] virtual std::vector<vr::DpVrConnectorInfo> ProbeDpVrDisplays() { return {}; }
  [[nodiscard]] virtual bool ProbeWaylandVirtualDisplaySupported() const { return false; }
  [[nodiscard]] virtual bool ProbeWaylandPchSupported() const { return false; }

  [[nodiscard]] virtual LogExportResult ExportLogsArchive(
      const std::filesystem::path& destination_path,
      const std::filesystem::path& config_dir,
      const std::filesystem::path& log_dir) = 0;
};

// Real Linux implementation probing /tmp/pico_connect_pipe, systemd --user,
// /dev/dri/renderD*, PipeWire, XDG portals, /dev/uinput, udev rules, /proc, and getifaddrs.
class LinuxServiceSupervisor final : public IServiceSupervisor {
 public:
  LinuxServiceSupervisor(
      std::string pipe_path = "/tmp/pico_connect_pipe",
      std::string daemon_unit = "openpico-server.service");

  [[nodiscard]] ServiceStatusSnapshot ProbeServiceStatus() override;
  [[nodiscard]] ServiceStatusSnapshot RestartOrStartDaemon() override;

  [[nodiscard]] nlohmann::json ProbeHardwareDetect() override;
  [[nodiscard]] nlohmann::json ProbeSteamVrDetect() override;
  [[nodiscard]] nlohmann::json ProbeLinuxPermissions() override;
  [[nodiscard]] nlohmann::json ProbeLinuxDiagnostics() override;
  [[nodiscard]] LocalNetworkSnapshot ProbeLocalNetwork() override;
  [[nodiscard]] bool CheckSteamVrRunning() override;
  [[nodiscard]] std::string GetCpuModel() override;
  [[nodiscard]] int32_t GetTotalMemoryGb() override;
  [[nodiscard]] std::string GetHostname() override;
  [[nodiscard]] bool HasDrmRenderNode() const override;
  [[nodiscard]] common::HardwareProfileInput ProbeHardwareProfile() override;
  [[nodiscard]] std::vector<media::video::GpuEncoderCapability> ProbeSystemEncoders() override;
  [[nodiscard]] std::vector<vr::DpVrConnectorInfo> ProbeDpVrDisplays() override;
  [[nodiscard]] bool ProbeWaylandVirtualDisplaySupported() const override;
  [[nodiscard]] bool ProbeWaylandPchSupported() const override;

  [[nodiscard]] LogExportResult ExportLogsArchive(
      const std::filesystem::path& destination_path,
      const std::filesystem::path& config_dir,
      const std::filesystem::path& log_dir) override;

  [[nodiscard]] LogExportResult ExportLogsArchiveWithDiagnostics(
      const std::filesystem::path& destination_path,
      const std::filesystem::path& config_dir,
      const std::filesystem::path& log_dir,
      const nlohmann::json& diagnostics) const;

  // Exposed pure helpers for deterministic unit-testing of archive, redaction,
  // DRM render-node probing, network filtering, and encoder capability classification.
  static constexpr size_t kMaxArchiveTotalBytes = 32U * 1024U * 1024U;
  static constexpr size_t kMaxArchiveTotalFiles = 500U;

  [[nodiscard]] static int RunExternalCommand(const std::vector<std::string>& argv,
                                              int timeout_ms = 2000);

  [[nodiscard]] static std::string SanitizeTarEntryPath(std::string_view raw_name);

  [[nodiscard]] static bool HasAnyDrmRenderNode();

  [[nodiscard]] static std::string RedactSensitiveConfigContent(
      std::string_view filename, std::string_view content);

  [[nodiscard]] static bool WriteTarGzArchive(
      const std::filesystem::path& destination_path,
      const std::vector<std::pair<std::string, std::string>>& entries);

  [[nodiscard]] static LocalNetworkSnapshot SelectBestLocalNetwork(
      const std::vector<base::LocalInterfaceInfo>& interfaces);

  [[nodiscard]] static EncoderCapabilityFlags EvaluateEncoderCapabilities(
      const capture::CodecSupportReport& codecs, std::string_view gpu_name,
      bool render_node_exists);

  [[nodiscard]] static std::pair<std::string, uint32_t> ParseNvidiaSmiNameAndVram(
      std::string_view output);

  [[nodiscard]] static std::string SelectPreferredGpuName(const std::vector<std::string>& gpus,
                                                          bool prefer_nvidia);

 private:
  [[nodiscard]] bool IsPipeConnectable() const;
  [[nodiscard]] bool IsSystemdUnitActive() const;
  [[nodiscard]] std::filesystem::path FindDaemonBinary() const;

  std::string pipe_path_;
  std::string daemon_unit_;
};

}  // namespace openpico::shell
