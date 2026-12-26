#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/transport.h"
#include "openpico/base/usb2_transport.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/discovery.h"
#include "openpico/protocol/manual_server.h"

namespace openpico::protocol {

// Exact upstream outbound TCP reconnect backoff (ServiceDetectorImpl::TcpClientLeave 0x100178edc).
inline constexpr uint32_t kDefaultTcpReconnectDelayMs = 500U;

// Exact upstream lexicographical tie-breaker (ServiceDetectorImpl::CheckInTcpClient 0x10017bd18):
// Returns true iff remote_id < local_id (e.g. "hmd_..." < "xre_..." -> PC dials HMD).
[[nodiscard]] inline bool ShouldInitiateOutboundTcp(std::string_view local_id,
                                                    std::string_view remote_id) noexcept {
  return !local_id.empty() && !remote_id.empty() && remote_id < local_id;
}

struct ServiceDetectorConfig {
  std::string local_service_id;  // Auto-generated "xre_<8>" if empty
  std::string tcp_bind_host = "0.0.0.0";
  uint16_t tcp_bind_port = 0;  // Ephemeral port by default
  bool enable_tcp_server = true;
  bool enable_usb_server = true;
  bool enable_mdns = true;
  bool enable_broadcast = true;
  bool enable_manual = true;
  BroadcastServerConfig broadcast_config{};
  ManualServerConfig manual_config{};
  uint32_t tcp_reconnect_delay_ms = kDefaultTcpReconnectDelayMs;
  std::vector<base::UsbDeviceDescriptorInfo> usb_allowlist{
      base::kDefaultUsbDeviceDescriptorInfoList.begin(),
      base::kDefaultUsbDeviceDescriptorInfoList.end()};
  base::Tcp3TimingConfig tcp3_timing{};
};

class IServiceDetectorObserver {
 public:
  virtual ~IServiceDetectorObserver() = default;
  virtual void OnTransportSessionEstablished(std::shared_ptr<base::ITransportSession> session,
                                             bool outbound,
                                             std::string_view remote_service_id) = 0;
  virtual void OnServiceDiscoveryTrack(const ServiceDiscoveryTrackEvent& /*track*/) {}
};

// Orchestrates TCP3 server, USB2 server (30 VID/PIDs), discovery backends (Manual, Avahi mDNS,
// UDP 61537 Broadcast, or injected mocks), lexicographical outbound TCP3 dialing, and 500ms retry.
class ServiceDetector : public std::enable_shared_from_this<ServiceDetector> {
 public:
  explicit ServiceDetector(ServiceDetectorConfig config = {},
                           std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~ServiceDetector();

  ServiceDetector(const ServiceDetector&) = delete;
  ServiceDetector& operator=(const ServiceDetector&) = delete;

  // Registers an additional discovery backend (e.g., MockDiscoveryBackend) prior to Start().
  void AddBackend(std::shared_ptr<IDiscoveryBackend> backend);

  bool Start(std::weak_ptr<IServiceDetectorObserver> observer);
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] const std::string& LocalServiceId() const noexcept { return local_service_id_; }
  [[nodiscard]] uint16_t GetMajorServicePort() const noexcept {
    return major_service_port_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint16_t GetManualDetectPort() const noexcept;
  [[nodiscard]] std::vector<DiscoveredPeer> SnapshotDiscoveredPeers() const;

  // Notify ServiceDetector that an outbound TCP3 client disconnected so it schedules a 500ms retry
  // if the peer is still present in the discovered peers map.
  void NotifyOutboundClientDisconnected(std::string_view remote_service_id,
                                        uint64_t attempt_id = 0);

 private:
  class ServerObserverAdapter;
  struct OutboundEntry {
    uint64_t attempt_id = 0;
    std::shared_ptr<base::TaskQueue> io_queue;
    std::shared_ptr<base::TransportClientTcp3> client;
    base::TaskQueue::TimerHandle retry_timer;
  };

  void HandlePeerDiscovered(const DiscoveredPeer& peer, bool added);
  void CheckInTcpClientLocked(const DiscoveredPeer& peer);
  void HandleAcceptedSession(std::shared_ptr<base::ITransportSession> session);

  ServiceDetectorConfig config_;
  std::string local_service_id_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;

  std::shared_ptr<base::TaskQueue> tcp_server_io_queue_;
  std::shared_ptr<base::TransportServerTcp3> tcp_server_;
  std::shared_ptr<base::TransportServerUsb2> usb_server_;
  std::shared_ptr<ServerObserverAdapter> server_observer_adapter_;
  std::shared_ptr<ManualServer> manual_server_;
  std::vector<std::shared_ptr<IDiscoveryBackend>> backends_;

  mutable std::mutex mutex_;
  std::weak_ptr<IServiceDetectorObserver> observer_;
  std::map<std::string, DiscoveredPeer> discovered_peers_;
  std::map<std::string, OutboundEntry> outbound_clients_;
  uint64_t next_attempt_id_ = 1;

  std::atomic<uint16_t> major_service_port_{0};
  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
