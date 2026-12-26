#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace openpico::common {

enum class HardwareGpuTier : uint8_t {
  kEntry = 0,     // iGPU / < GTX 1070 / < 6 GiB VRAM -> smooth (1728px, 72Hz)
  kStandard = 1,  // GTX 1070-2060 / RTX 3050 / RX 5600-6600 -> sd (1920px, 72Hz)
  kHigh = 2,      // RTX 2070-3060 Ti / RTX 4060 / RX 6700 XT / Arc A770 -> hd (2208px, 90Hz)
  kUltra = 3,     // RTX 3070 Ti-3080 Ti / RTX 4070-4070 Ti Super / RX 6800 XT-7800 XT -> uhd
  kExtreme = 4,   // RTX 3090-4080 Super / RTX 5070 Ti / RX 7900 XT-XTX -> ultra (3120px, 90Hz)
  kFlagship = 5,  // RTX 4090 / RTX 5080 / RTX 5090 -> ultra_plus (3480px, 90Hz)
};

struct HardwareProfileInput {
  std::string gpu_name;           // e.g. "NVIDIA GeForce RTX 3060"
  uint32_t gpu_vram_mib = 0U;     // 0 = unknown; e.g. 12288
  uint32_t cpu_cores = 0U;        // logical CPU cores
  uint32_t ram_mib = 0U;          // total system RAM in MiB
  bool has_nvenc = false;
  bool has_vaapi = false;
  bool has_hevc_10bit = false;
  bool has_av1 = false;
  bool pc_wired_ethernet = false;  // true if PC LAN is wired Ethernet; false if Wi-Fi
  bool hmd_usb_connected = false;  // true if active HMD connection is USB
  std::string hmd_model;           // e.g. "PICO 4 Ultra", "PICO 4", "" (unknown)
};

struct OptimalStreamingRecommendation {
  HardwareGpuTier gpu_tier = HardwareGpuTier::kStandard;
  std::string tier_id;            // "entry"|"standard"|"high"|"ultra"|"extreme"|"flagship"
  std::string resolution_preset;  // "smooth"|"sd"|"hd"|"uhd"|"ultra"|"ultra_plus"
  uint32_t per_eye_width = 1920U;  // 1728|1920|2208|2592|3120|3480
  std::string codec_id;           // "avc"|"hevc"|"hevc_10bit"|"av1"
  int32_t bitrate_mbps = 80;      // smart target/ceiling Mbps
  bool auto_bitrate = true;
  int32_t refresh_rate_hz = 90;   // 72|90
  bool video_buffer = true;       // false on USB, true on Wi-Fi
  bool super_resolution = false;
  bool asw = false;               // true only on kEntry
  double sharpen = 0.5;           // game image sharpen [0..1]
  double desktop_sharpen = 0.25;  // desktop text sharpen [0..1]
  double anti_flicker = 0.2;      // desktop anti-flicker [0..1]
  int32_t audio_latency_ms = 30;
  bool mic_denoise = true;
  bool desktop_spatial_audio = true;
  std::string transport_profile;  // "usb"|"wifi_wired_pc"|"wifi_wireless_pc"
  std::string hardware_summary;   // e.g. "NVIDIA GeForce RTX 3060 (12 GB) · NVENC"
  std::vector<std::string> reason_codes;
};

[[nodiscard]] HardwareGpuTier ClassifyGpuTier(std::string_view gpu_name, uint32_t gpu_vram_mib,
                                              uint32_t ram_mib = 0U);

[[nodiscard]] OptimalStreamingRecommendation ComputeOptimalStreamingConfig(
    const HardwareProfileInput& profile);

}  // namespace openpico::common
