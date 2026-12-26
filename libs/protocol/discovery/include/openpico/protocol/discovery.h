#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/common/enums.h"
#include "openpico/common/models.h"

namespace openpico::protocol {

// Upstream service_id prefixes (WP-3 §1.2 & §3.5, StreamingService::GenerateServiceId 0x10005ac88).
inline constexpr std::string_view kHmdServiceIdPrefix = "hmd_";
inline constexpr std::string_view kExternalServiceIdPrefix = "xre_";
inline constexpr size_t kServiceIdRandomSuffixLength = 8U;

// PICO Connect headset protocol generation for v20.6.7 vs legacy v10.6 wire adaptation.
enum class HeadsetProtocolGeneration : uint8_t {
  kAuto = 0,
  kV20_6 = 1,
  kV10_6 = 2,
};

[[nodiscard]] std::string_view ToString(HeadsetProtocolGeneration generation) noexcept;

// Classifies headset protocol generation from peer service_version and device_model/device_name:
//   - service_version 2.5.x+ or >= 20.x -> kV20_6
//   - service_version 1.x or 10.x -> kV10_6
//   - Otherwise falls back to device_model ("swan"/"PICO Space Pro" -> kV20_6;
//     "PICO 4"/"PICO 4 Ultra"/"PICO Neo3" -> kV10_6; unrecognized -> kAuto).
[[nodiscard]] HeadsetProtocolGeneration DetectHeadsetProtocolGeneration(
    std::string_view service_version, std::string_view device_model) noexcept;

struct PeerDeviceInfo {
  common::DeviceInfo device_info{};
  common::ServiceInfo service_info{};
  HeadsetProtocolGeneration protocol_generation = HeadsetProtocolGeneration::kAuto;

  friend bool operator==(const PeerDeviceInfo&, const PeerDeviceInfo&) noexcept = default;
};

struct DiscoveredPeer {
  std::string method;       // "mdns" | "broadcast" | "manual"
  std::string remote_id;    // e.g. "hmd_XXXXXXXX"
  std::string ipv4;         // IPv4 dotted quad
  uint16_t tcp_port = 0;    // Peer TCP3 listen port
  int64_t last_seen_ms = 0;

  friend bool operator==(const DiscoveredPeer&, const DiscoveredPeer&) noexcept = default;
};

struct ServiceDiscoveryTrackEvent {
  std::string method;
  std::string local_service_id;
  std::string remote_service_id;
  std::string remote_ip;

  friend bool operator==(const ServiceDiscoveryTrackEvent&,
                         const ServiceDiscoveryTrackEvent&) noexcept = default;
};

class IDiscoveryBackend {
 public:
  using PeerCallback = std::function<void(const DiscoveredPeer& peer, bool added)>;

  virtual ~IDiscoveryBackend() = default;
  [[nodiscard]] virtual std::string_view MethodName() const = 0;
  virtual bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) = 0;
  virtual void Stop() = 0;
  [[nodiscard]] virtual std::vector<DiscoveredPeer> SnapshotPeers() const = 0;
};

// Generates a random ASCII alphanumeric string [0-9A-Za-z] of exact length.
[[nodiscard]] std::string GenerateRandomAlnum(size_t length);

// Generates upstream-compatible service IDs:
//   kMr         -> "hmd_" + 8 random alnum
//   kMrExternal -> "xre_" + 8 random alnum
[[nodiscard]] std::string GenerateServiceId(common::StreamingServiceType service_type);

// Validates a dotted-quad IPv4 literal (strictly IPv4, rejecting IPv6/hostnames).
[[nodiscard]] bool IsValidIpv4Address(std::string_view text) noexcept;

}  // namespace openpico::protocol
