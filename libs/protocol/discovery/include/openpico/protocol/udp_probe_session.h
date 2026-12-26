#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/task_queue.h"
#include "openpico/base/transport.h"
#include "openpico/base/udp2_transport.h"

namespace openpico::protocol {

// Exact upstream UdpProbeSession wire constants (WP-3 §2.3, udp_probe_session.cpp).
inline constexpr std::array<uint8_t, 4> kUdpProbeMagic = {'P', 'U', 'P', 'B'};  // 0x50555042
inline constexpr uint8_t kUdpProbeVersion = 1U;
inline constexpr uint8_t kUdpProbeTypeProbe = 1U;
inline constexpr uint8_t kUdpProbeTypeAck = 2U;
inline constexpr uint8_t kUdpProbeFlagSmall = 0U;
inline constexpr uint8_t kUdpProbeFlagBurst = 1U;

inline constexpr size_t kUdpProbeHeaderBytes = 40U;
inline constexpr size_t kUdpProbeSmallBytes = 64U;
inline constexpr size_t kUdpProbeBurstBytes = 1200U;
inline constexpr size_t kUdpProbeAckBytes = 40U;

inline constexpr uint32_t kUdpProbeSmallIntervalMs = 100U;
inline constexpr uint32_t kUdpProbeBurstWindowMs = 200U;
inline constexpr uint32_t kUdpProbeBurstPeriodMs = 1000U;
inline constexpr int64_t kUdpProbeAckTimeoutMs = 500;
inline constexpr size_t kUdpProbeLossWindowSize = 64U;
inline constexpr int32_t kUdpProbeMinBurstKbps = 250;
inline constexpr int32_t kUdpProbeMaxBurstKbps = 5000;
inline constexpr int64_t kUdpProbeRxRateMinDtMs = 100;
inline constexpr uint32_t kUdpProbeTickIntervalMs = 10U;
inline constexpr uint32_t kUdpProbeInitialSeq = 1U;  // Starts at 1 (g_1003eb150)

// Decoded 40-byte big-endian "PUPB" header fields.
struct UdpProbePacket {
  uint8_t version = kUdpProbeVersion;
  uint8_t msg_type = 0;  // 1 = PROBE, 2 = ACK
  uint8_t flags = 0;     // 0 = small/ACK, 1 = burst
  uint8_t reserved = 0;
  uint64_t nonce = 0;
  uint32_t seq = 0;
  uint64_t send_ts_ms = 0;
  uint64_t peer_rx_bytes = 0;
  uint32_t peer_rx_pkts = 0;

  friend bool operator==(const UdpProbePacket&, const UdpProbePacket&) noexcept = default;
};

struct UdpProbeStats {
  bool valid = false;
  uint64_t sent_probes = 0;
  uint64_t acked_probes = 0;
  uint64_t lost_probes = 0;
  uint64_t rx_probes = 0;
  uint64_t rx_bytes = 0;
  int64_t latest_rtt_ms = 0;
  int64_t min_rtt_ms = 0;
  double jitter_ms = 0.0;
  uint32_t loss_percent = 0;  // Integer-rounded over last 64 outcomes
  uint32_t rx_kbps = 0;       // (delta_peer_rx_bytes * 8) / dt_ms when dt_ms >= 100
};

// Pure big-endian wire codec for 40-byte "PUPB" header + optional zero padding.
[[nodiscard]] std::vector<std::byte> EncodeUdpProbePacket(
    const UdpProbePacket& pkt, size_t total_bytes = kUdpProbeHeaderBytes);
[[nodiscard]] std::optional<UdpProbePacket> DecodeUdpProbePacket(std::span<const std::byte> data);

// Exact upstream burst rate & spacing formulas (WP-3 §2.3):
//   probe_kbps = clamp(bitrate_kbps / 20, 250, 5000)
//   spacing_ms = max(1, ceil(9600 / probe_kbps))
[[nodiscard]] int32_t ComputeBurstProbeKbps(int32_t target_bitrate_kbps) noexcept;
[[nodiscard]] uint32_t ComputeBurstSpacingMs(int32_t probe_kbps) noexcept;

// Generates a random non-zero 64-bit session nonce from /dev/urandom (clamped >= 1).
[[nodiscard]] uint64_t GenerateUdpProbeNonce();

// Bidirectional "PUPB" UDP probe session runnable over real UDP2 or deterministic unit tests.
class UdpProbeSession : public base::ITransportSessionObserver,
                        public std::enable_shared_from_this<UdpProbeSession> {
 public:
  explicit UdpProbeSession(std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~UdpProbeSession() override;

  UdpProbeSession(const UdpProbeSession&) = delete;
  UdpProbeSession& operator=(const UdpProbeSession&) = delete;

  // Starts UDP2 socket (retries ephemeral bind up to 3 attempts when bind_port == 0).
  // If nonce == 0, generates a random non-zero 64-bit nonce.
  bool Start(uint64_t nonce, bool is_initiator, std::string bind_host = "0.0.0.0",
             uint16_t bind_port = 0);
  void Stop();

  void ConfigureRemote(std::string remote_host, uint16_t remote_port);
  void SetProbeMode(bool enable_small, bool enable_burst, int32_t target_bitrate_kbps);

  [[nodiscard]] uint16_t LocalPort() const noexcept {
    return local_port_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t Nonce() const noexcept {
    return nonce_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] UdpProbeStats GetStats() const;

  // Sends one probe immediately (exposed for deterministic loopback testing).
  bool SendProbeNow(bool burst);

  // Pure deterministic helpers for unit testing jitter/loss/rate math without waiting on timers.
  void ProcessAckForTest(const UdpProbePacket& ack, int64_t now_ms);
  void RecordPendingProbeForTest(uint32_t seq, int64_t sent_ms);
  void ExpirePendingProbesAtForTest(int64_t now_ms);

 private:
  struct PendingProbe {
    int64_t sent_ms = 0;
    bool is_burst = false;
  };

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& peer) override;
  void OnClosed(int32_t transport_error_code, std::string_view reason) override;

  [[nodiscard]] bool IsExpectedPeerLocked(const base::NetworkEndpoint& peer) const noexcept;
  void SendAck(uint32_t seq, uint64_t echo_send_ts_ms, uint64_t rx_bytes, uint32_t rx_pkts,
               const base::NetworkEndpoint& dest);
  void HandleAckLocked(const UdpProbePacket& ack, int64_t now_ms);
  void ExpirePendingLocked(int64_t now_ms);
  void RecordDeliveryLocked(bool delivered);
  void ScheduleTick();
  void Tick();

  bool owns_task_queue_ = false;
  std::shared_ptr<base::TaskQueue> task_queue_;
  std::shared_ptr<base::TaskQueue> udp_io_queue_;
  std::shared_ptr<base::TransportSessionUdp2> udp_session_;

  mutable std::mutex mutex_;
  base::NetworkEndpoint remote_endpoint_;
  bool remote_configured_ = false;
  bool is_initiator_ = false;
  bool small_enabled_ = true;
  bool burst_enabled_ = false;
  int32_t target_bitrate_kbps_ = 50000;
  uint32_t next_seq_ = kUdpProbeInitialSeq;

  int64_t last_small_send_ms_ = 0;
  int64_t burst_cycle_start_ms_ = 0;
  int64_t last_burst_send_ms_ = 0;

  std::map<uint32_t, PendingProbe> pending_probes_;
  std::deque<bool> delivery_window_;
  size_t delivery_lost_count_ = 0;

  bool has_prev_rtt_ = false;
  int64_t prev_rtt_ms_ = 0;
  bool has_prev_peer_rx_ = false;
  uint64_t prev_peer_rx_bytes_ = 0;
  int64_t prev_peer_rx_ts_ms_ = 0;

  UdpProbeStats stats_{};
  base::TaskQueue::TimerHandle tick_timer_;

  std::atomic<uint64_t> nonce_{0};
  std::atomic<uint16_t> local_port_{0};
  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
