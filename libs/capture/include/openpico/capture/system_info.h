#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/capture/capture_types.h"

namespace openpico::capture {

// Power source classification matching WP-7/WP-8 SystemInfo::GetSystemPowerType.
enum class SystemPowerType : int32_t {
  kError = -1,
  kBattery = 0,
  kAc = 1,
};

// Network interface classification matching WP-7 §8.1 row 36 & WP-8 jc(local_addr) === 6:
//   Ethernet = 6, wireless / other / IP not found = 1, getifaddrs error = -1.
inline constexpr int32_t kNetTypeError = -1;
inline constexpr int32_t kNetTypeOtherOrWifi = 1;
inline constexpr int32_t kNetTypeEthernet = 6;

struct CodecSupportReport {
  bool avc = false;
  bool hevc = false;
  bool av1 = false;
  std::string summary;
};

class SystemInfo {
 public:
  [[nodiscard]] static std::string GetOsName();
  [[nodiscard]] static std::string GetOsVersion();
  [[nodiscard]] static std::vector<std::string> GetGpus();
  [[nodiscard]] static std::string GetGpuDriverVersion();
  [[nodiscard]] static int32_t GetSystemPowerType();
  [[nodiscard]] static int32_t GetSystemNetType(std::string_view ip);

  // Live Linux GPU hardware encoder probe (NVENC/NVML + VA-API across /dev/dri/renderD*).
  [[nodiscard]] static CodecSupportReport ProbeHardwareCodecs();
  [[nodiscard]] static bool CheckCodecSupport(CodecType codec);
};

}  // namespace openpico::capture
