#include "openpico/common/models.h"

#include <fmt/format.h>

namespace openpico::common {
namespace {

// Masks middle characters of Android device IDs for privacy (matching libps_common 0x12200).
std::string DesensitizeDeviceId(std::string_view id) {
  if (id.size() <= 4u) {
    return std::string(id.size(), '*');
  }
  return fmt::format("{}****{}", id.substr(0, 2), id.substr(id.size() - 2));
}

}  // namespace

std::string DeviceInfo::ToString() const {
  const std::string display_id =
      (device_os_type == "Android") ? DesensitizeDeviceId(device_id) : device_id;
  return fmt::format("DeviceInfo{{id={}, name={}, os={}, version={}}}", display_id, device_name,
                     device_os_type, device_version);
}

}  // namespace openpico::common
