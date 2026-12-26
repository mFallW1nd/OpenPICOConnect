#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/transport.h"

namespace openpico::media::video {

// Upstream AbrState enum (ps_server 0x10044c1f8, WP-5 §5.1).
enum class AbrState : uint32_t {
  kNormal = 0,
  kCongested = 1,
  kHold = 2,
  kRecovering = 3,
};

// Upstream AbrDecision enum (ps_server 0x10044c218, WP-5 §5.1).
enum class AbrDecision : uint32_t {
  kNone = 0,
  kHold = 1,
  kDown = 2,
  kUp = 3,
  kIdleCeilingLeFloor = 4,
  kDisabled = 5,
};

[[nodiscard]] std::string_view ToString(AbrState state) noexcept;
[[nodiscard]] std::string_view ToString(AbrDecision decision) noexcept;

// Complete 52-key ABR configuration matching ps_server rodata 0x1003ef950..0x1003efa20 (WP-5 §5.2).
struct AbrConfig {
  bool auto_bitrate = false;
  bool abr_diagnostic_log = false;

  int32_t floor_ratio_percent = 10;
  int32_t floor_min_kbps = 15000;
  int32_t floor_max_kbps = 30000;
  int32_t floor_high_bitrate_threshold_kbps = 150000;
  int32_t floor_high_bitrate_multiplier_percent = 150;
  int32_t backoff_ratio_percent = 60;

  int64_t sample_ms = 50;
  int64_t backoff_merge_ms = 250;
  int64_t hold_ms = 2000;
  int64_t healthy_stable_ms = 1000;
  int64_t probe_interval_ms = 1000;
  int64_t validate_ms = 1000;

  int32_t recovery_growth_percent = 50;
  int32_t recovery_min_step_kbps = 10000;
  int32_t recovery_mid_gap_kbps = 50000;
  int32_t recovery_mid_step_kbps = 5000;
  int32_t recovery_near_gap_kbps = 20000;
  int32_t recovery_near_step_kbps = 2000;
  int32_t recovery_fine_gap_kbps = 5000;
  int32_t recovery_fine_step_kbps = 1000;
  int32_t recovery_failure_max_backoff_kbps = 5000;
  int64_t recovery_failure_initial_hold_ms = 2000;
  int64_t recovery_failure_max_hold_ms = 12000;

  int32_t hot_update_fail_disable = 5;

  int64_t queue_congested_ms = 20;
  int64_t queue_healthy_ms = 5;

  int32_t qos_down_ratio_percent = 100;
  int32_t qos_recover_ratio_percent = 115;
  int64_t qos_stale_ms = 25000;
  int64_t qos_startup_grace_ms = 1000;

  int32_t rtt_trigger_min_ms = 10;
  int32_t rtt_trigger_ratio_percent = 150;
  int32_t rtt_trigger_delta_ms = 5;
  int32_t rtt_recover_ratio_percent = 80;

  int64_t udp_probe_stale_ms = 1000;
  int32_t udp_loss_congested_percent = 8;
  int32_t udp_loss_recover_percent = 2;
  int32_t udp_jitter_congested_ms = 12;
  int32_t udp_jitter_recover_ms = 8;
  int32_t udp_delivery_recover_ratio_percent = 80;
  int32_t udp_latency_congested_samples = 3;
  int32_t udp_backoff_ratio_percent = 85;
  int64_t udp_backoff_cooldown_ms = 1000;

  int64_t skip_encode_on_ms = 50;
  int64_t skip_encode_off_ms = 20;
  int64_t hard_limit_ms = 50;
  int32_t hard_backoff_ratio_percent = 35;
  int64_t hard_backoff_cooldown_ms = 600;
  int64_t purge_cooldown_ms = 250;

  bool tcp_info_enabled = true;
  int64_t tcp_info_stale_ms = 200;
  int32_t tcp_info_flight_utilization_percent = 90;
  uint64_t tcp_info_retransmit_min_bytes = 2920;  // 2 * 1460 MSS
  int32_t tcp_info_retransmit_ratio_percent = 1;
  int32_t tcp_info_initial_backoff_ratio_percent = 60;
  int32_t tcp_info_backoff_ratio_percent = 80;
  int64_t tcp_info_repeat_backoff_window_ms = 2000;

  // Merges any present JSON keys (exact upstream camelCase names) into *this and sanitizes bounds.
  void MergeFromJson(const nlohmann::json& j);
  // Clamps all fields to safe non-negative / non-overflowing ranges (floor_min <= floor_max).
  void Sanitize() noexcept;
};

// Per-tick network telemetry fed into AbrController::Tick (50 ms cadence).
struct AbrSampleInput {
  int64_t now_ms = 0;

  // TCP3 send queue pressure
  int64_t queue_sojourn_ms = 0;
  int64_t queued_send_bytes = 0;

  // Client RPC QoS feedback ("streaming_qos_sample")
  int32_t final_rx_kbps = 0;
  int64_t final_rx_age_ms = -1;

  // KeepAlive RPC RTT
  int32_t keepalive_rtt_ms = 0;

  // Out-of-band UDP probe ("PUPB") stats
  int32_t udp_rtt_ms = 0;
  int32_t udp_jitter_ms = 0;
  int32_t udp_loss_percent = 0;
  int32_t udp_delivery_kbps = 0;
  int32_t udp_offered_kbps = 0;
  int64_t udp_age_ms = -1;

  // Linux TCP_INFO snapshot & deltas (polled every 20 ms)
  int64_t tcp_info_age_ms = -1;
  int32_t tcp_rtt_ms = 0;
  uint32_t tcp_bytes_in_flight = 0;
  uint32_t tcp_cwnd_bytes = 0;
  uint32_t tcp_send_window_bytes = 0;
  uint64_t tcp_bytes_out_delta = 0;
  uint64_t tcp_retrans_delta = 0;
  uint64_t tcp_timeout_delta = 0;
};

struct AbrTickResult {
  AbrDecision decision = AbrDecision::kNone;
  AbrState state = AbrState::kNormal;
  int32_t target_kbps = 0;
  int32_t floor_kbps = 0;
  bool bitrate_changed = false;
  bool skip_encode = false;
  bool should_purge_stale_queue = false;
  bool enable_udp_burst_probe = false;
  std::string reason;
};

struct StreamBitrateAllocation {
  std::string stream_id;
  uint32_t target_bps = 0;
  uint32_t min_bps = 0;
  uint32_t max_bps = 0;
};

// Helper tracking cumulative deltas from successive 40-byte base::TcpInfoSnapshot polls.
class TcpInfoDeltaTracker {
 public:
  void Reset() noexcept;
  void Update(const base::TcpInfoSnapshot& snap, int64_t now_ms) noexcept;
  void FillSample(int64_t now_ms, AbrSampleInput* out_sample) const noexcept;
  void ConsumeDeltas() noexcept;

 private:
  bool has_prev_ = false;
  int64_t last_valid_ms_ = -1;
  int32_t last_rtt_ms_ = 0;
  uint32_t last_flight_ = 0;
  uint32_t last_cwnd_ = 0;
  uint32_t last_snd_wnd_ = 0;
  uint64_t prev_bytes_sent_ = 0;
  uint32_t prev_retrans_bytes_ = 0;
  uint32_t prev_timeouts_ = 0;
  uint64_t acc_bytes_out_delta_ = 0;
  uint64_t acc_retrans_delta_ = 0;
  uint64_t acc_timeout_delta_ = 0;
};

// Adaptive Bitrate state machine matching ps_engine::AbrController (0x1001a8bf4) and
// ps_service::AbrSessionRuntime (0x1001624c0..0x100165800).
class AbrController {
 public:
  AbrController() = default;
  explicit AbrController(const AbrConfig& config) : config_(config) { config_.Sanitize(); }

  void SetConfig(const AbrConfig& config) noexcept;
  [[nodiscard]] const AbrConfig& Config() const noexcept { return config_; }

  // Activates or deactivates ABR for a session with ceiling_kbps.
  // Per WP-5 §5.1, ABR only activates on TCP3 connections (is_tcp == true) with ceiling > 0.
  void SetEnabled(bool enabled, int32_t ceiling_kbps, bool is_tcp = true, int64_t now_ms = 0);
  void SetCeilingKbps(int32_t ceiling_kbps, int64_t now_ms = 0);

  [[nodiscard]] bool IsEnabled() const noexcept { return enabled_; }
  [[nodiscard]] AbrState State() const noexcept { return state_; }
  [[nodiscard]] int32_t CeilingKbps() const noexcept { return ceiling_kbps_; }
  [[nodiscard]] int32_t ReferenceKbps() const noexcept { return ceiling_kbps_; }
  [[nodiscard]] int32_t TargetKbps() const noexcept { return target_kbps_; }
  [[nodiscard]] int32_t FloorKbps() const noexcept { return floor_kbps_; }
  [[nodiscard]] bool SkipEncode() const noexcept { return skip_encode_; }

  // Exact upstream floor calculation (WP-5 §5.3).
  [[nodiscard]] int32_t ComputeFloorKbps(int32_t ceiling_kbps) const noexcept;

  // Exact upstream HardLimitBytes (0x1001aa0d4): (target_kbps * hard_limit_ms) / 8.
  [[nodiscard]] int64_t HardLimitBytes() const noexcept;

  // Returns true if a non-RAP video frame should be dropped in TryEnqueueMedia.
  // Closed RAP (IDR) frames ALWAYS bypass this drop!
  [[nodiscard]] bool ShouldDropAtEnqueue(int64_t queued_send_bytes,
                                         const base::TransportMediaMetadata& meta) const noexcept;

  // Advances ABR state machine for one sample tick.
  [[nodiscard]] AbrTickResult Tick(const AbrSampleInput& input);

  // Records encoder hot-update result; permanently disables ABR after hot_update_fail_disable
  // consecutive failures (default 5).
  void NotifyHotUpdateResult(bool succeeded);

  // Computes proportional per-stream bitrate allocations matching
  // AbrSessionRuntime::ApplySkipAndBitrate (0x100163844):
  //   max_total_kbps = min(reference_kbps, target_kbps * 14 / 10)
  //   last stream receives exact integer remainder so sum == total.
  [[nodiscard]] std::vector<StreamBitrateAllocation> AllocateStreamBitrates(
      const std::vector<std::pair<std::string, int32_t>>& stream_weights) const;

  // Exact RTT trigger formula shared across KeepAlive, UDP probe, and TCP_INFO.
  [[nodiscard]] int32_t ComputeRttTriggerMs(int32_t baseline_ms) const noexcept;

 private:
  void ResetCycleLocked(int64_t now_ms) noexcept;
  int32_t ApplyBackoff(int32_t ratio_percent) noexcept;
  int32_t ComputeNextRecoveryTarget() const noexcept;

  AbrConfig config_{};
  bool enabled_ = false;
  AbrState state_ = AbrState::kNormal;
  int32_t ceiling_kbps_ = 0;
  int32_t target_kbps_ = 0;
  int32_t floor_kbps_ = 0;
  int32_t last_validated_kbps_ = 0;
  bool skip_encode_ = false;
  bool post_probe_active_ = false;

  int64_t enabled_at_ms_ = 0;
  int64_t hold_enter_ms_ = 0;
  int64_t current_hold_ms_ = 2000;
  int64_t healthy_since_ms_ = -1;
  int64_t last_probe_step_ms_ = 0;
  int64_t last_soft_backoff_ms_ = -1;
  int64_t last_hard_backoff_ms_ = -1;
  int64_t last_udp_backoff_ms_ = -1;
  int64_t last_tcp_backoff_ms_ = -1;
  int64_t last_purge_ms_ = -1;

  int32_t keepalive_rtt_baseline_ms_ = 0;
  int32_t udp_rtt_baseline_ms_ = 0;
  int32_t tcp_rtt_baseline_ms_ = 0;
  int32_t udp_latency_congested_streak_ = 0;
  int32_t recovery_failure_count_ = 0;
  int32_t consecutive_hot_update_failures_ = 0;
};

// Serializes the exact ChangeConfigEvent JSON payload emitted by
// StreamingSessionExternal::SendAutoRatePanelState (0x100159428, WP-5 §5.7):
//   {"autoRatePanel":{"active":bool,"targetKbps":int,"qosRatio":double}}
[[nodiscard]] nlohmann::json BuildAutoRatePanelStateJson(bool abr_enabled, int32_t target_kbps,
                                                         int32_t ceiling_kbps,
                                                         int32_t final_rx_kbps,
                                                         double user_bitrate_mbps);

}  // namespace openpico::media::video
