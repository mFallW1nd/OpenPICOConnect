#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/protocol/clock_sync_session.h"
#include "openpico/protocol/discovery.h"
#include "openpico/protocol/media_channel.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_endpoint.h"
#include "ps_rpc/event/event.pb.h"

namespace openpico::protocol {

// Exact upstream PeerServiceConnection states (WP-3 §3.4, this+0x160).
enum class PeerConnectionState : uint32_t {
  kIdle = 0,
  kStarted = 1,
  kConnecting = 2,
  kConnected = 3,
  kStopped = 4,
};

[[nodiscard]] std::string_view ToString(PeerConnectionState state) noexcept;

inline constexpr uint32_t kKeepAliveIntervalMs = 1000U;
inline constexpr uint32_t kKeepAliveRpcTimeoutMs = 5000U;
inline constexpr uint32_t kInactivityWatchdogIntervalMs = 1000U;
inline constexpr int64_t kTransportInactivityTimeoutMs = 5000;
inline constexpr int64_t kHandshakeTimeoutMs = 10000;
inline constexpr uint32_t kConnectPeerRpcTimeoutMs = 100U;
inline constexpr uint16_t kKeepAliveRttWarnThresholdMs = 150U;
inline constexpr size_t kKeepAliveRttRingSize = 16U;
inline constexpr size_t kPeerConnectionIdLength = 6U;
inline constexpr size_t kPeerTelemetryTraceIdLength = 24U;

struct PeerServiceConnectionConfig {
  common::DeviceInfo local_device_info{};
  common::ServiceInfo local_service_info{};
  common::ConnectionType connection_type = common::ConnectionType::kUndefined;
  bool enable_first_packet_guard = true;  // Applied automatically on TCP only (WP-3 §3.4)
  bool auto_start_clock_sync = true;

  // Timing parameters (exact upstream defaults; overridable for fast deterministic tests).
  uint32_t keepalive_interval_ms = kKeepAliveIntervalMs;
  uint32_t keepalive_rpc_timeout_ms = kKeepAliveRpcTimeoutMs;
  uint32_t inactivity_watchdog_interval_ms = kInactivityWatchdogIntervalMs;
  int64_t inactivity_timeout_ms = kTransportInactivityTimeoutMs;
  int64_t handshake_timeout_ms = kHandshakeTimeoutMs;
  uint32_t connect_rpc_timeout_ms = kConnectPeerRpcTimeoutMs;
  uint32_t clock_sync_initial_delay_ms = kClockSyncInitialDelayMs;
  uint32_t clock_sync_interval_ms = kClockSyncIntervalMs;
  uint32_t clock_sync_rpc_timeout_ms = kClockSyncRpcTimeoutMs;

  std::string initial_connection_id;
  std::string initial_telemetry_trace_id;

  // Optional hook allowing PeerServiceManager to resolve preserved (connection_id, trace_id)
  // when a USB peer reconnects during the 5,000 ms USB grace recovery window.
  std::function<std::optional<std::pair<std::string, std::string>>(std::string_view device_id)>
      resolve_usb_grace_identity;
};

class PeerServiceConnection;

class IPeerServiceConnectionObserver {
 public:
  virtual ~IPeerServiceConnectionObserver() = default;

  virtual void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& connection) = 0;
  virtual void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& connection,
                                  const common::Result& reason) = 0;
  virtual void OnServiceRequest(const std::shared_ptr<PeerServiceConnection>& /*connection*/,
                                const ps_rpc::EventMessage& /*request*/,
                                RpcReplyFn reply) {
    if (reply) {
      reply(0, {});
    }
  }
  virtual void OnServiceNotify(const std::shared_ptr<PeerServiceConnection>& /*connection*/,
                               const ps_rpc::EventMessage& /*notify*/) {}
};

// Peer-to-peer control & media connection (WP-3 §3.4):
// - Wraps ITransportSession + ChannelMultiplexer + RpcEndpoint (ch=0) + ClockSyncSession (3002).
// - Enforces CheckFirstReceiveData on TCP (ch=0, Request, cmd_id in {101, 1001, 3001, 3002}).
// - KeepAlive (cmd_id=0xBB9, 1000ms period, 5000ms timeout) + 5000ms inactivity watchdog.
// - Asymmetric handshake: HMD (service_type==0) initiates ConnectToPeerService (0x65 / 0x3E9);
//   PC (service_type==1) responds passively with ConnectPeerServiceResp.
// - Supports seamless transport rebind for 5000ms USB grace recovery.
class PeerServiceConnection : public std::enable_shared_from_this<PeerServiceConnection> {
 public:
  PeerServiceConnection(std::shared_ptr<base::ITransportSession> session,
                        PeerServiceConnectionConfig config,
                        std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~PeerServiceConnection();

  PeerServiceConnection(const PeerServiceConnection&) = delete;
  PeerServiceConnection& operator=(const PeerServiceConnection&) = delete;

  bool Start(std::weak_ptr<IPeerServiceConnectionObserver> observer);
  void Stop(const common::Result& reason = common::errors::service::kDisconnectByPeer);

  // Explicit local-user disconnect (called for Wi-Fi/TCP; skipped on USB type==3).
  void StopByLocalUser();

  // Stops this temporary handshake connection WITHOUT closing or notifying disconnect on its
  // underlying transport session, returning the live session for USB grace recovery rebind.
  std::shared_ptr<base::ITransportSession> DetachTransportSession();

  // Rebinds the underlying transport session without tearing down ChannelMultiplexer slots or
  // BoundMediaChannels (used during 5000ms USB grace recovery).
  bool RebindTransportSession(std::shared_ptr<base::ITransportSession> new_session,
                              std::string_view restored_connection_id = {},
                              std::string_view restored_trace_id = {});

  // Sends an EventMessage via ch=0 cmd_id=0xC9 (ProcessServiceRequest) or 0xCA (Notify).
  uint32_t SendServiceRequest(const ps_rpc::EventMessage& req_event,
                              std::chrono::milliseconds timeout,
                              RpcResponseCallback cb);
  [[nodiscard]] RpcError SendServiceNotify(const ps_rpc::EventMessage& notify_event);

  [[nodiscard]] PeerConnectionState State() const noexcept;
  [[nodiscard]] bool IsConnected() const noexcept {
    return State() == PeerConnectionState::kConnected;
  }
  [[nodiscard]] bool WasConnectedBeforeStop() const noexcept;
  [[nodiscard]] bool IsCompatibleMode() const noexcept;
  [[nodiscard]] bool IsStoppedByLocalUser() const noexcept;
  [[nodiscard]] bool IsFirstPacketVerified() const noexcept;

  [[nodiscard]] common::ConnectionType ConnectionType() const noexcept;
  [[nodiscard]] common::ConnectionInfo GetConnectionInfo() const;
  [[nodiscard]] std::string ConnectionId() const;
  [[nodiscard]] std::string TelemetryTraceId() const;
  [[nodiscard]] common::DeviceInfo RemoteDeviceInfo() const;
  [[nodiscard]] common::ServiceInfo RemoteServiceInfo() const;
  [[nodiscard]] HeadsetProtocolGeneration ProtocolGeneration() const noexcept;
  [[nodiscard]] PeerDeviceInfo GetPeerDeviceInfo() const;
  [[nodiscard]] base::NetworkEndpoint LocalEndpoint() const;
  [[nodiscard]] base::NetworkEndpoint RemoteEndpoint() const;
  [[nodiscard]] int64_t LastKeepAliveMs() const noexcept;
  [[nodiscard]] int64_t LastRxMs() const noexcept;
  [[nodiscard]] uint16_t LatestKeepAliveRttMs() const noexcept;
  [[nodiscard]] std::array<uint16_t, kKeepAliveRttRingSize> KeepAliveRttHistory() const noexcept;

  [[nodiscard]] std::shared_ptr<ChannelMultiplexer> Multiplexer() const noexcept {
    return mux_;
  }
  [[nodiscard]] std::shared_ptr<RpcEndpoint> ControlRpc() const noexcept { return rpc_; }
  [[nodiscard]] std::shared_ptr<ClockSyncSession> ClockSync() const noexcept {
    return clock_sync_;
  }

  // Deterministic helper for unit tests to simulate KeepAlive/RX timestamps if needed.
  void SetLastKeepAliveMsForTest(int64_t ts_ms) noexcept;

 private:
  class TransportObserverBridge;

  void RegisterRpcHandlers();
  void UnregisterRpcHandlers();

  void OnTransportReceiveData(uint8_t channel_id, std::vector<std::byte> payload);
  void OnTransportClosedInternal(int32_t transport_error_code, std::string_view reason);
  void OnTransportRecoveringInternal(uint32_t remaining_budget_ms);
  void OnTransportRecoveredInternal();

  void ScheduleKeepAlive(uint32_t delay_ms);
  void RunKeepAliveTick();
  void HandleKeepAliveReq(uint32_t cmd_id, std::span<const std::byte> body, RpcReplyFn reply);
  void HandleKeepAliveResp(RpcError err, std::span<const std::byte> body, int64_t sent_ms);

  void MaybeInitiateConnectRequest(bool compatible_mode);
  void HandleConnectPeerServiceReq(uint32_t cmd_id, std::span<const std::byte> body,
                                   RpcReplyFn reply);
  void HandleCompatibleConnectPeerServiceReq(uint32_t cmd_id, std::span<const std::byte> body,
                                             RpcReplyFn reply);
  void HandleDisconnectPeerServiceReq(uint32_t cmd_id, std::span<const std::byte> body,
                                      RpcReplyFn reply);
  void HandleProcessServiceRequest(uint32_t cmd_id, std::span<const std::byte> body,
                                   RpcReplyFn reply);
  void HandleProcessServiceNotify(uint16_t cmd_id, std::span<const std::byte> body);

  void ScheduleWatchdog();
  void RunWatchdogTick();

  void TransitionToConnectedLocked(bool notify_clock_sync);
  void UpdateProtocolGenerationLocked() noexcept;
  void StartClockSyncAfterConnected();
  void DisconnectWithReason(const common::Result& reason, bool send_disconnect_rpc);

  PeerServiceConnectionConfig config_;
  common::ConnectionType conn_type_ = common::ConnectionType::kUndefined;
  bool first_packet_guard_active_ = false;

  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<ChannelMultiplexer> mux_;
  std::shared_ptr<RpcEndpoint> rpc_;
  std::shared_ptr<ClockSyncSession> clock_sync_;

  mutable std::mutex mutex_;
  std::shared_ptr<base::ITransportSession> session_;
  std::shared_ptr<TransportObserverBridge> observer_bridge_;
  std::weak_ptr<IPeerServiceConnectionObserver> observer_;

  PeerConnectionState state_ = PeerConnectionState::kIdle;
  bool was_connected_ = false;
  bool is_compatible_mode_ = false;
  bool stopped_by_local_user_ = false;
  bool first_packet_verified_ = false;
  bool recovering_ = false;
  bool disconnect_notified_ = false;

  std::string connection_id_;
  std::string telemetry_trace_id_;
  common::DeviceInfo remote_device_info_{};
  common::ServiceInfo remote_service_info_{};
  HeadsetProtocolGeneration protocol_generation_ = HeadsetProtocolGeneration::kAuto;

  int64_t started_ts_ms_ = 0;
  int64_t connected_ts_ms_ = 0;
  int64_t last_rx_ts_ms_ = 0;
  int64_t last_keepalive_ts_ms_ = 0;
  int64_t recovery_grace_until_ms_ = 0;

  std::array<uint16_t, kKeepAliveRttRingSize> keepalive_rtt_ring_{};
  size_t keepalive_rtt_index_ = 0;
  uint16_t latest_keepalive_rtt_ms_ = 0;

  base::TaskQueue::TimerHandle keepalive_timer_;
  base::TaskQueue::TimerHandle watchdog_timer_;
};

}  // namespace openpico::protocol
