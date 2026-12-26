#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/protocol/peer_service_connection.h"
#include "openpico/protocol/remote_config_manager.h"
#include "openpico/protocol/service_detector.h"
#include "openpico/protocol/switch_manager.h"
#include "openpico/protocol/usb_fault_telemetry.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::protocol {

// Exact upstream USB grace recovery constants (WP-3 §3.7, 0x100121ed8..0x1001229bc).
inline constexpr int64_t kUsbGraceCumulativeBudgetMs = 5000;
inline constexpr int64_t kUsbGraceKeepAliveFreshMs = 2000;
inline constexpr int64_t kUsbGraceStabilityResetMs = 5000;

// Switch AllocateLocalChannel RPC timeout and 1-shot retry delay on transient Wi-Fi RTT spikes.
inline constexpr uint32_t kSwitchAllocRpcTimeoutMs = 500U;
inline constexpr uint32_t kSwitchAllocRetryDelayMs = 500U;
inline constexpr uint32_t kSwitchAllocMaxRetries = 1U;
inline constexpr size_t kMaxPendingConnections = 64U;

struct UsbFallbackTelemetryEvent {
  std::string stage;  // "fallback_occur" | "fallback_success" | "fallback_fail"
  std::string device_id;
  std::string connection_id;
  std::string trace_id;
  int64_t remaining_budget_ms = 0;
  int64_t elapsed_ms = 0;
};

struct PeerServiceManagerConfig {
  common::DeviceInfo local_device_info{};
  common::ServiceInfo local_service_info{};
  ServiceDetectorConfig detector_config{};

  // PeerServiceConnection timing defaults (overridable for deterministic unit tests).
  uint32_t keepalive_interval_ms = kKeepAliveIntervalMs;
  uint32_t keepalive_rpc_timeout_ms = kKeepAliveRpcTimeoutMs;
  uint32_t inactivity_watchdog_interval_ms = kInactivityWatchdogIntervalMs;
  int64_t inactivity_timeout_ms = kTransportInactivityTimeoutMs;
  int64_t handshake_timeout_ms = kHandshakeTimeoutMs;
  uint32_t connect_rpc_timeout_ms = kConnectPeerRpcTimeoutMs;
  uint32_t clock_sync_initial_delay_ms = kClockSyncInitialDelayMs;
  uint32_t clock_sync_interval_ms = kClockSyncIntervalMs;
  uint32_t clock_sync_rpc_timeout_ms = kClockSyncRpcTimeoutMs;
  bool auto_start_clock_sync = true;

  // USB grace recovery timings (WP-3 §3.7).
  int64_t usb_grace_budget_ms = kUsbGraceCumulativeBudgetMs;
  int64_t usb_grace_ka_fresh_ms = kUsbGraceKeepAliveFreshMs;
  int64_t usb_grace_stability_reset_ms = kUsbGraceStabilityResetMs;

  // Switch AllocateLocalChannel timeout and 1-shot timeout retry delay.
  uint32_t switch_alloc_rpc_timeout_ms = kSwitchAllocRpcTimeoutMs;
  uint32_t switch_alloc_retry_delay_ms = kSwitchAllocRetryDelayMs;
  size_t max_pending_connections = kMaxPendingConnections;
};

class IPeerServiceManagerObserver {
 public:
  virtual ~IPeerServiceManagerObserver() = default;

  virtual void OnPeerConnected(const std::shared_ptr<PeerServiceConnection>& /*connection*/) {}
  virtual void OnPeerDisconnected(const std::shared_ptr<PeerServiceConnection>& /*connection*/,
                                  const common::Result& /*reason*/) {}
  virtual void OnUsbGraceRecovered(const std::shared_ptr<PeerServiceConnection>& /*connection*/) {}
  virtual void OnUsbFallbackEvent(const UsbFallbackTelemetryEvent& /*event*/) {}
  virtual void OnUsbFaultEventJson(const std::string& /*json_payload*/) {}
  virtual void OnWirelessConnectConfirmRequested(
      const std::string& /*connection_id*/,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& /*request*/) {}
  virtual void OnWirelessConnectConfirmCancelled(
      const std::string& /*connection_id*/,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& /*request*/) {}
  virtual void OnPeerDisconnectRequested(
      const std::string& /*connection_id*/,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& /*request*/) {}
  virtual void OnServiceDiscoveryTrack(const ServiceDiscoveryTrackEvent& /*track*/) {}
};

// Orchestrates ServiceDetector, concurrent TCP+USB PeerServiceConnections, PICOConnect & PDC
// SwitchConnectionManagers, lazy client-driven start/stop, PICO Connect pairing/verification
// (USB verification bypass vs Wi-Fi token enforcement), wireless confirm handshake, asymmetric
// user disconnect (USB kept alive), and 5,000 ms cumulative USB grace recovery channel rebind.
class PeerServiceManager : public std::enable_shared_from_this<PeerServiceManager> {
 public:
  explicit PeerServiceManager(PeerServiceManagerConfig config = {},
                              std::shared_ptr<base::TaskQueue> task_queue = nullptr,
                              RemoteConfigManager* remote_config_manager = nullptr);
  ~PeerServiceManager();

  PeerServiceManager(const PeerServiceManager&) = delete;
  PeerServiceManager& operator=(const PeerServiceManager&) = delete;

  void SetObserver(std::weak_ptr<IPeerServiceManagerObserver> observer);
  void AddDiscoveryBackend(std::shared_ptr<IDiscoveryBackend> backend);

  // Direct start/stop or lazy start/stop driven by first/last local client (WP-3 §5.2).
  bool Start();
  void Stop();
  [[nodiscard]] bool IsRunning() const noexcept;

  bool NotifyLocalClientConnected(std::string_view client_id);
  void NotifyLocalClientDisconnected(std::string_view client_id);
  [[nodiscard]] size_t LocalClientCount() const;

  // Manually attach an inbound/outbound transport session (also called by ServiceDetector).
  std::shared_ptr<PeerServiceConnection> AttachTransportSession(
      std::shared_ptr<base::ITransportSession> session, bool outbound,
      std::string_view remote_service_id = {});

  // Marks whether a connection currently has an active media streaming session (condition #4 of
  // 5000ms USB grace recovery per WP-3 §3.7).
  void SetConnectionStreaming(std::string_view connection_id, bool streaming);

  // Seamless USB reconnect entry point: if a pending USB grace recovery exists for device_id,
  // cancels grace timer and rebinds channels on the preserved PeerServiceConnection via
  // ChannelMultiplexer::RebindSession. Returns the rebound connection or nullptr if none pending.
  std::shared_ptr<PeerServiceConnection> TryRecoverUsbSession(
      std::string_view device_id, std::shared_ptr<base::ITransportSession> new_session);

  // ---------------------------------------------------------------------------
  // PICO Connect Application State, Auth & Pairing (WP-3 §3.6 & §3.7)
  // ---------------------------------------------------------------------------
  common::Result InitializeConnectClient(const ps_rpc::pico_connect::PICOConnectAppInfo& app_info,
                                         std::string_view config_json_string);
  common::Result UpdateConnectConfig(std::string_view config_json_string);
  // Resets PICO Connect client initialization and cached verification/token state when the
  // primary PICOConnectExternal client disconnects (matches ps_server RemoveConnectClient
  // 0x100085810). Broadcasts ResetConnectPermissionEvent(kConnectPermissionReset) to prepared
  // peers if any are connected.
  void ResetConnectClient();

  // Evaluates ApplyConnectPermissionRequest:
  // - kConnectClientNotInited if client not initialized
  // - USB (kConnectionUsb == 3) or verification==false -> kOk (bypass token check!)
  // - Wi-Fi + verification==true -> exact token match or kAccessDenied (0x10000428)
  ps_rpc::pico_connect::ApplyConnectPermissionResponse HandleApplyConnectPermissionRequest(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ApplyConnectPermissionRequest& req);

  // Wireless connect confirmation handshake (HMD -> Server -> UI -> HMD).
  common::Result HandleConnectToExternalDeviceRequest(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req);

  ps_rpc::pico_connect::ConnectToExternalDeviceResponse RespondConnectToExternalDevice(
      const std::string& connection_id, const common::Result& decision,
      ps_rpc::pico_connect::PICOConnectStateType next_state =
          ps_rpc::pico_connect::kPICOConnectStateConnected);

  common::Result HandleCancelWifiConnectConfirmRequest(
      const std::string& connection_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req);

  // Asymmetric user disconnect: keeps USB (type==3) PeerServiceConnection alive; actively calls
  // StopByLocalUser() on Wi-Fi/TCP (WP-3 §3.7).
  common::Result DisconnectActivePeerByLocalUser(
      const common::Result& reason = common::errors::service::kDisconnectByPeer);

  ps_rpc::pico_connect::DisconnectFromPeerDeviceResponse HandlePeerDisconnectRequest(
      const std::string& connection_id,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req);

  // ---------------------------------------------------------------------------
  // Accessors & Switch Managers
  // ---------------------------------------------------------------------------
  [[nodiscard]] ps_rpc::pico_connect::PICOConnectStateType ConnectState() const noexcept;
  [[nodiscard]] bool IsConnectClientInitialized() const noexcept;
  [[nodiscard]] std::string DiscoveryMode() const;
  [[nodiscard]] std::string ActiveTargetConnectionId() const;
  [[nodiscard]] std::string LocalServiceId() const;
  [[nodiscard]] uint16_t GetMajorServicePort() const noexcept;
  [[nodiscard]] uint16_t GetManualDetectPort() const noexcept;

  [[nodiscard]] std::shared_ptr<PeerServiceConnection> FindConnection(
      std::string_view connection_id) const;
  [[nodiscard]] std::vector<std::shared_ptr<PeerServiceConnection>> ConnectedPeers() const;
  [[nodiscard]] std::optional<PeerDeviceInfo> GetPeerDeviceInfo(
      std::string_view connection_id) const;
  [[nodiscard]] HeadsetProtocolGeneration PeerProtocolGeneration(
      std::string_view connection_id) const;
  [[nodiscard]] size_t PendingConnectionCount() const;
  [[nodiscard]] std::shared_ptr<UsbFaultTelemetry> GetUsbFaultTelemetry(
      std::string_view connection_id) const;
  [[nodiscard]] bool HasPendingUsbGraceRecovery(std::string_view device_id) const;

  [[nodiscard]] std::shared_ptr<SwitchConnectionManager> PicoConnectSwitch() const noexcept {
    return pico_connect_switch_;
  }
  [[nodiscard]] std::shared_ptr<SwitchConnectionManager> PdcSwitch() const noexcept {
    return pdc_switch_;
  }

 private:
  class DetectorObserverAdapter;
  class ConnectionObserverAdapter;

  struct ConnectConfigFields {
    bool verification = false;
    std::string token;
    bool auto_connect = false;
    bool confirm_wireless_connect = false;
    bool auto_km_reverse_control = false;
    std::string discovery_mode = "public";
  };

  struct PendingConnectionRecord {
    std::shared_ptr<PeerServiceConnection> connection;
    bool outbound = false;
    std::string remote_service_id;
  };

  struct ActiveConnectionRecord {
    std::shared_ptr<PeerServiceConnection> connection;
    std::shared_ptr<UsbFaultTelemetry> usb_telemetry;
    bool outbound = false;
    std::string remote_service_id;
    bool is_streaming = false;
    base::TaskQueue::TimerHandle pico_switch_alloc_retry_timer{};
    base::TaskQueue::TimerHandle pdc_switch_alloc_retry_timer{};
  };

  struct PendingUsbGrace {
    ActiveConnectionRecord record;
    std::string device_id;
    std::string connection_id;
    std::string trace_id;
    int64_t started_ms = 0;
    int64_t remaining_budget_ms = 0;
    base::TaskQueue::TimerHandle timeout_timer;
  };

  struct UsbBudgetState {
    int64_t spent_ms = 0;
    base::TaskQueue::TimerHandle stability_timer;
  };

  struct UsbRecoveryOutcome {
    std::shared_ptr<PeerServiceConnection> recovered_conn;
    std::shared_ptr<PeerServiceConnection> failed_conn;
    std::shared_ptr<UsbFaultTelemetry> usb_telemetry;
    std::shared_ptr<IPeerServiceManagerObserver> observer;
    UsbFallbackTelemetryEvent fallback_event{};
    std::string stream_outcome;
    std::string stop_origin;
    int64_t now_ms = 0;
    bool emit_success = false;
    bool emit_failure = false;
  };

  static ConnectConfigFields ParseConnectConfigFields(std::string_view json_text) noexcept;
  static std::string BuildConfigJsonWithAudioBypassFalse(std::string_view json_text);

  void HandleDetectorSession(std::shared_ptr<base::ITransportSession> session, bool outbound,
                             std::string_view remote_service_id);
  void HandleDetectorTrack(const ServiceDiscoveryTrackEvent& track);
  void HandlePeerConnectedInternal(const std::shared_ptr<PeerServiceConnection>& conn);
  void HandlePeerDisconnectedInternal(const std::shared_ptr<PeerServiceConnection>& conn,
                                      const common::Result& reason);
  void HandlePeerServiceRequestInternal(const std::shared_ptr<PeerServiceConnection>& conn,
                                        const ps_rpc::EventMessage& req, RpcReplyFn reply);
  void HandlePicoConnectSwitchPeerEvent(const std::string& connection_id,
                                        const ps_rpc::EventMessage& event);
  void HandlePicoConnectPeerPrepared(const SwitchPeerChannelState& state);
  void AllocateSwitchLocalChannelWithRetry(const std::shared_ptr<SwitchConnectionManager>& sw,
                                           const std::string& connection_id,
                                           uint32_t remaining_retries);
  void ScheduleSwitchAllocRetry(const std::shared_ptr<SwitchConnectionManager>& sw,
                                const std::string& connection_id, uint32_t next_retries,
                                const common::Result& last_error);
  UsbRecoveryOutcome CompleteUsbGraceRecoveryLocked(
      const std::string& dev_key, PendingUsbGrace grace,
      std::shared_ptr<base::ITransportSession> new_session);
  UsbRecoveryOutcome AbortExtractedUsbGraceLocked(const std::string& dev_key, PendingUsbGrace grace,
                                                  std::string_view outcome);
  void DispatchUsbRecoveryOutcome(const UsbRecoveryOutcome& result);
  void HandleUsbGraceTimeout(const std::string& device_id, const std::string& connection_id);
  void SendPeerResetConnectPermission(const std::string& connection_id,
                                      const common::Result& reason);
  void BroadcastResetConnectPermission(const common::Result& reason);
  void BroadcastUpdateDeviceState();
  bool StartLocked();
  void StopLocked();

  PeerServiceManagerConfig config_;
  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  RemoteConfigManager* remote_config_manager_ = nullptr;

  std::shared_ptr<SwitchConnectionManager> pico_connect_switch_;
  std::shared_ptr<SwitchConnectionManager> pdc_switch_;
  std::shared_ptr<DetectorObserverAdapter> detector_observer_;
  std::shared_ptr<ConnectionObserverAdapter> connection_observer_;

  std::mutex lifecycle_mutex_;
  std::mutex usb_recovery_mutex_;
  std::mutex switch_reg_mutex_;
  mutable std::mutex mutex_;
  std::weak_ptr<IPeerServiceManagerObserver> observer_;
  std::shared_ptr<ServiceDetector> detector_;
  std::vector<std::shared_ptr<IDiscoveryBackend>> extra_backends_;
  std::set<std::string> local_client_ids_;

  std::vector<PendingConnectionRecord> pending_connections_;
  std::map<std::string, ActiveConnectionRecord> active_connections_;
  std::map<std::string, PendingUsbGrace> pending_usb_grace_;
  std::map<std::string, UsbBudgetState> usb_budgets_;

  bool connect_client_inited_ = false;
  ps_rpc::pico_connect::PICOConnectStateType connect_state_ =
      ps_rpc::pico_connect::kPICOConnectStateUndef;
  ps_rpc::pico_connect::PICOConnectAppInfo local_app_info_{};
  std::string config_json_string_ = "{}";
  ConnectConfigFields connect_config_{};

  std::string target_connection_id_;
  common::ConnectionType target_connection_type_ = common::ConnectionType::kUndefined;
  ps_rpc::DeviceInfo target_hmd_device_info_{};
  ps_rpc::pico_connect::PICOConnectAppInfo target_app_info_{};

  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
