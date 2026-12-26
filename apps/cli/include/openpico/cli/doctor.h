#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/cli/cli_types.h"

namespace openpico::cli {

struct DoctorCheck {
  std::string id;
  std::string category;
  std::string status;  // "ok" | "warn" | "error"
  std::string summary;
  std::string detail;
  std::string remediation;
};

struct DoctorEncoderEntry {
  std::string render_node;
  std::string gpu_name;
  std::string driver_name;
  std::string backend;
  bool h264 = false;
  bool hevc_8bit = false;
  bool hevc_10bit = false;
  bool av1 = false;
};

struct DoctorNetworkInterface {
  std::string name;
  std::string ipv4;
  bool wireless = false;
  bool default_route = false;
};

struct DoctorReport {
  std::string cli_version;
  std::string protocol_target;
  std::string os_name;
  std::string os_version;
  std::string kernel_release;
  std::string architecture;
  std::string session_type;
  std::string desktop_env;

  std::vector<std::string> gpus;
  std::string gpu_driver_version;
  std::string gpu_monitor_backend;
  bool gpu_metrics_valid = false;
  double gpu_percent_3d = 0.0;
  double gpu_percent_encode = 0.0;
  double gpu_percent_memory = 0.0;

  std::vector<DoctorEncoderEntry> encoders;

  bool pipewire_compiled = false;
  bool pipewire_available = false;
  uint32_t pipewire_speakers = 0U;
  uint32_t pipewire_microphones = 0U;
  std::string default_speaker_id;
  std::string default_mic_id;

  bool uinput_rw = false;
  std::vector<std::string> dri_nodes_rw;
  std::vector<std::string> dri_nodes_denied;

  bool libusb_loaded = false;
  bool udev_rules_installed = false;
  std::string udev_rules_path;
  uint32_t udev_rules_matched_count = 0U;

  std::vector<DoctorNetworkInterface> network_interfaces;

  std::string daemon_endpoint;
  bool daemon_online = false;
  std::string daemon_service_id;
  std::string daemon_service_version;

  std::vector<DoctorCheck> checks;
  uint32_t ok_count = 0U;
  uint32_t warn_count = 0U;
  uint32_t error_count = 0U;
};

[[nodiscard]] DoctorReport RunDoctor(const CliOptions& opts,
                                     const CliRuntimeConfig& runtime = {});

[[nodiscard]] nlohmann::json DoctorReportToJson(const DoctorReport& report);
[[nodiscard]] std::string FormatDoctorReportHuman(const DoctorReport& report);

}  // namespace openpico::cli
