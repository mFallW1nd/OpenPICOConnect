#include "openpico/media/video/abr_controller.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace openpico::media::video {

namespace {

constexpr int32_t kMaxAbrBitrateKbps = 2000000;   // 2 Gbps hard upper bound
constexpr int64_t kMaxAbrWindowMs = 600000;       // 10 min hard upper bound
constexpr int32_t kMaxAbrLatencyMs = 60000;       // 60 s RTT/jitter ceiling

template <typename T>
void ReadJsonField(const nlohmann::json& j, const char* key, T* out) {
  const auto it = j.find(key);
  if (it == j.end() || it->is_null()) return;
  if constexpr (std::is_same_v<T, bool>) {
    if (it->is_boolean()) *out = it->get<bool>();
  } else if constexpr (std::is_unsigned_v<T>) {
    if (it->is_number_unsigned()) {
      *out = static_cast<T>(std::min<uint64_t>(
          it->get<uint64_t>(), static_cast<uint64_t>(std::numeric_limits<T>::max())));
    } else if (it->is_number_integer()) {
      const int64_t v = it->get<int64_t>();
      *out = (v <= 0) ? T{0}
                      : static_cast<T>(std::min<uint64_t>(
                            static_cast<uint64_t>(v),
                            static_cast<uint64_t>(std::numeric_limits<T>::max())));
    }
  } else if constexpr (std::is_signed_v<T>) {
    if (it->is_number_integer()) {
      const int64_t v = it->get<int64_t>();
      *out = static_cast<T>(std::clamp<int64_t>(
          v, static_cast<int64_t>(std::numeric_limits<T>::min()),
          static_cast<int64_t>(std::numeric_limits<T>::max())));
    } else if (it->is_number_unsigned()) {
      const uint64_t v = it->get<uint64_t>();
      *out = static_cast<T>(std::min<uint64_t>(
          v, static_cast<uint64_t>(std::numeric_limits<T>::max())));
    }
  }
}

int32_t RoundScaledInt(int32_t value, int32_t pct) noexcept {
  const double scaled = static_cast<double>(value) * static_cast<double>(pct) / 100.0;
  if (!std::isfinite(scaled)) {
    return (value >= 0 && pct >= 0) ? std::numeric_limits<int32_t>::max() : 0;
  }
  const double clamped = std::clamp(
      scaled, static_cast<double>(std::numeric_limits<int32_t>::min()),
      static_cast<double>(std::numeric_limits<int32_t>::max()));
  return static_cast<int32_t>(std::llround(clamped));
}

uint32_t MinNonZeroU32(uint32_t a, uint32_t b) noexcept {
  if (a == 0U) return b;
  if (b == 0U) return a;
  return std::min(a, b);
}

void UpdateMinBaseline(int32_t sample_ms, int32_t* baseline_ms) noexcept {
  if (sample_ms <= 0) return;
  if (*baseline_ms <= 0 || sample_ms < *baseline_ms) {
    *baseline_ms = sample_ms;
  }
}

}  // namespace

std::string_view ToString(AbrState state) noexcept {
  switch (state) {
    case AbrState::kNormal:
      return "NORMAL";
    case AbrState::kCongested:
      return "CONGESTED";
    case AbrState::kHold:
      return "HOLD";
    case AbrState::kRecovering:
      return "RECOVERING";
  }
  return "UNKNOWN";
}

std::string_view ToString(AbrDecision decision) noexcept {
  switch (decision) {
    case AbrDecision::kNone:
      return "none";
    case AbrDecision::kHold:
      return "hold";
    case AbrDecision::kDown:
      return "down";
    case AbrDecision::kUp:
      return "up";
    case AbrDecision::kIdleCeilingLeFloor:
      return "idle_ceiling_le_floor";
    case AbrDecision::kDisabled:
      return "disabled";
  }
  return "unknown";
}

void AbrConfig::MergeFromJson(const nlohmann::json& j) {
  if (!j.is_object()) return;

  ReadJsonField(j, "autoBitrate", &auto_bitrate);
  ReadJsonField(j, "abrDiagnosticLog", &abr_diagnostic_log);
  ReadJsonField(j, "abrFloorRatioPercent", &floor_ratio_percent);
  ReadJsonField(j, "abrFloorMinKbps", &floor_min_kbps);
  ReadJsonField(j, "abrFloorMaxKbps", &floor_max_kbps);
  ReadJsonField(j, "abrFloorHighBitrateThresholdKbps", &floor_high_bitrate_threshold_kbps);
  ReadJsonField(j, "abrFloorHighBitrateMultiplierPercent", &floor_high_bitrate_multiplier_percent);
  ReadJsonField(j, "abrBackoffRatioPercent", &backoff_ratio_percent);

  ReadJsonField(j, "abrSampleMs", &sample_ms);
  ReadJsonField(j, "abrBackoffMergeMs", &backoff_merge_ms);
  ReadJsonField(j, "abrHoldMs", &hold_ms);
  ReadJsonField(j, "abrHealthyStableMs", &healthy_stable_ms);
  ReadJsonField(j, "abrProbeIntervalMs", &probe_interval_ms);
  ReadJsonField(j, "abrValidateMs", &validate_ms);

  ReadJsonField(j, "abrRecoveryGrowthPercent", &recovery_growth_percent);
  ReadJsonField(j, "abrRecoveryMinStepKbps", &recovery_min_step_kbps);
  ReadJsonField(j, "abrRecoveryMidGapKbps", &recovery_mid_gap_kbps);
  ReadJsonField(j, "abrRecoveryMidStepKbps", &recovery_mid_step_kbps);
  ReadJsonField(j, "abrRecoveryNearGapKbps", &recovery_near_gap_kbps);
  ReadJsonField(j, "abrRecoveryNearStepKbps", &recovery_near_step_kbps);
  ReadJsonField(j, "abrRecoveryFineGapKbps", &recovery_fine_gap_kbps);
  ReadJsonField(j, "abrRecoveryFineStepKbps", &recovery_fine_step_kbps);
  ReadJsonField(j, "abrRecoveryFailureMaxBackoffKbps", &recovery_failure_max_backoff_kbps);
  ReadJsonField(j, "abrRecoveryFailureInitialHoldMs", &recovery_failure_initial_hold_ms);
  ReadJsonField(j, "abrRecoveryFailureMaxHoldMs", &recovery_failure_max_hold_ms);

  ReadJsonField(j, "abrHotUpdateFailDisable", &hot_update_fail_disable);

  ReadJsonField(j, "abrQueueCongestedMs", &queue_congested_ms);
  ReadJsonField(j, "abrQueueHealthyMs", &queue_healthy_ms);

  ReadJsonField(j, "abrQosDownRatioPercent", &qos_down_ratio_percent);
  ReadJsonField(j, "abrQosRecoverRatioPercent", &qos_recover_ratio_percent);
  ReadJsonField(j, "abrQosStaleMs", &qos_stale_ms);
  ReadJsonField(j, "abrQosStartupGraceMs", &qos_startup_grace_ms);

  ReadJsonField(j, "abrRttTriggerMinMs", &rtt_trigger_min_ms);
  ReadJsonField(j, "abrRttTriggerRatioPercent", &rtt_trigger_ratio_percent);
  ReadJsonField(j, "abrRttTriggerDeltaMs", &rtt_trigger_delta_ms);
  ReadJsonField(j, "abrRttRecoverRatioPercent", &rtt_recover_ratio_percent);

  ReadJsonField(j, "abrUdpProbeStaleMs", &udp_probe_stale_ms);
  ReadJsonField(j, "abrUdpLossCongestedPercent", &udp_loss_congested_percent);
  ReadJsonField(j, "abrUdpLossRecoverPercent", &udp_loss_recover_percent);
  ReadJsonField(j, "abrUdpJitterCongestedMs", &udp_jitter_congested_ms);
  ReadJsonField(j, "abrUdpJitterRecoverMs", &udp_jitter_recover_ms);
  ReadJsonField(j, "abrUdpDeliveryRecoverRatioPercent", &udp_delivery_recover_ratio_percent);
  ReadJsonField(j, "abrUdpLatencyCongestedSamples", &udp_latency_congested_samples);
  ReadJsonField(j, "abrUdpBackoffRatioPercent", &udp_backoff_ratio_percent);
  ReadJsonField(j, "abrUdpBackoffCooldownMs", &udp_backoff_cooldown_ms);

  ReadJsonField(j, "abrSkipEncodeOnMs", &skip_encode_on_ms);
  ReadJsonField(j, "abrSkipEncodeOffMs", &skip_encode_off_ms);
  ReadJsonField(j, "abrHardLimitMs", &hard_limit_ms);
  ReadJsonField(j, "abrHardBackoffRatioPercent", &hard_backoff_ratio_percent);
  ReadJsonField(j, "abrHardBackoffCooldownMs", &hard_backoff_cooldown_ms);
  ReadJsonField(j, "abrPurgeCooldownMs", &purge_cooldown_ms);

  ReadJsonField(j, "abrTcpInfoEnabled", &tcp_info_enabled);
  ReadJsonField(j, "abrTcpInfoStaleMs", &tcp_info_stale_ms);
  ReadJsonField(j, "abrTcpInfoFlightUtilizationPercent", &tcp_info_flight_utilization_percent);
  ReadJsonField(j, "abrTcpInfoRetransmitMinBytes", &tcp_info_retransmit_min_bytes);
  ReadJsonField(j, "abrTcpInfoRetransmitRatioPercent", &tcp_info_retransmit_ratio_percent);
  ReadJsonField(j, "abrTcpInfoInitialBackoffRatioPercent",
                &tcp_info_initial_backoff_ratio_percent);
  ReadJsonField(j, "abrTcpInfoBackoffRatioPercent", &tcp_info_backoff_ratio_percent);
  ReadJsonField(j, "abrTcpInfoRepeatBackoffWindowMs", &tcp_info_repeat_backoff_window_ms);
  Sanitize();
}

void AbrConfig::Sanitize() noexcept {
  floor_ratio_percent = std::clamp(floor_ratio_percent, 1, 100);
  floor_min_kbps = std::clamp(floor_min_kbps, 0, kMaxAbrBitrateKbps);
  floor_max_kbps = std::clamp(floor_max_kbps, floor_min_kbps, kMaxAbrBitrateKbps);
  floor_high_bitrate_threshold_kbps =
      std::clamp(floor_high_bitrate_threshold_kbps, 0, kMaxAbrBitrateKbps);
  floor_high_bitrate_multiplier_percent =
      std::clamp(floor_high_bitrate_multiplier_percent, 100, 500);
  backoff_ratio_percent = std::clamp(backoff_ratio_percent, 1, 100);

  sample_ms = std::clamp<int64_t>(sample_ms, 1, kMaxAbrWindowMs);
  backoff_merge_ms = std::clamp<int64_t>(backoff_merge_ms, 0, kMaxAbrWindowMs);
  hold_ms = std::clamp<int64_t>(hold_ms, 0, kMaxAbrWindowMs);
  healthy_stable_ms = std::clamp<int64_t>(healthy_stable_ms, 0, kMaxAbrWindowMs);
  probe_interval_ms = std::clamp<int64_t>(probe_interval_ms, 0, kMaxAbrWindowMs);
  validate_ms = std::clamp<int64_t>(validate_ms, 0, kMaxAbrWindowMs);

  recovery_growth_percent = std::clamp(recovery_growth_percent, 1, 500);
  recovery_min_step_kbps = std::clamp(recovery_min_step_kbps, 1, kMaxAbrBitrateKbps);
  recovery_mid_gap_kbps = std::clamp(recovery_mid_gap_kbps, 0, kMaxAbrBitrateKbps);
  recovery_mid_step_kbps = std::clamp(recovery_mid_step_kbps, 1, kMaxAbrBitrateKbps);
  recovery_near_gap_kbps = std::clamp(recovery_near_gap_kbps, 0, kMaxAbrBitrateKbps);
  recovery_near_step_kbps = std::clamp(recovery_near_step_kbps, 1, kMaxAbrBitrateKbps);
  recovery_fine_gap_kbps = std::clamp(recovery_fine_gap_kbps, 0, kMaxAbrBitrateKbps);
  recovery_fine_step_kbps = std::clamp(recovery_fine_step_kbps, 1, kMaxAbrBitrateKbps);
  recovery_failure_max_backoff_kbps =
      std::clamp(recovery_failure_max_backoff_kbps, 0, kMaxAbrBitrateKbps);
  recovery_failure_initial_hold_ms =
      std::clamp<int64_t>(recovery_failure_initial_hold_ms, 0, kMaxAbrWindowMs);
  recovery_failure_max_hold_ms = std::clamp<int64_t>(
      recovery_failure_max_hold_ms, recovery_failure_initial_hold_ms, kMaxAbrWindowMs);

  hot_update_fail_disable = std::clamp(hot_update_fail_disable, 0, 1000);

  queue_congested_ms = std::clamp<int64_t>(queue_congested_ms, 0, kMaxAbrWindowMs);
  queue_healthy_ms = std::clamp<int64_t>(queue_healthy_ms, 0, kMaxAbrWindowMs);

  qos_down_ratio_percent = std::clamp(qos_down_ratio_percent, 1, 200);
  qos_recover_ratio_percent = std::clamp(qos_recover_ratio_percent, 1, 500);
  qos_stale_ms = std::clamp<int64_t>(qos_stale_ms, 0, kMaxAbrWindowMs);
  qos_startup_grace_ms = std::clamp<int64_t>(qos_startup_grace_ms, 0, kMaxAbrWindowMs);

  rtt_trigger_min_ms = std::clamp(rtt_trigger_min_ms, 0, kMaxAbrLatencyMs);
  rtt_trigger_ratio_percent = std::clamp(rtt_trigger_ratio_percent, 100, 1000);
  rtt_trigger_delta_ms = std::clamp(rtt_trigger_delta_ms, 0, kMaxAbrLatencyMs);
  rtt_recover_ratio_percent = std::clamp(rtt_recover_ratio_percent, 1, 200);

  udp_probe_stale_ms = std::clamp<int64_t>(udp_probe_stale_ms, 0, kMaxAbrWindowMs);
  udp_loss_congested_percent = std::clamp(udp_loss_congested_percent, 0, 100);
  udp_loss_recover_percent = std::clamp(udp_loss_recover_percent, 0, 100);
  udp_jitter_congested_ms = std::clamp(udp_jitter_congested_ms, 0, kMaxAbrLatencyMs);
  udp_jitter_recover_ms = std::clamp(udp_jitter_recover_ms, 0, kMaxAbrLatencyMs);
  udp_delivery_recover_ratio_percent = std::clamp(udp_delivery_recover_ratio_percent, 0, 200);
  udp_latency_congested_samples = std::clamp(udp_latency_congested_samples, 1, 1000);
  udp_backoff_ratio_percent = std::clamp(udp_backoff_ratio_percent, 1, 100);
  udp_backoff_cooldown_ms = std::clamp<int64_t>(udp_backoff_cooldown_ms, 0, kMaxAbrWindowMs);

  skip_encode_on_ms = std::clamp<int64_t>(skip_encode_on_ms, 0, kMaxAbrWindowMs);
  skip_encode_off_ms = std::clamp<int64_t>(skip_encode_off_ms, 0, kMaxAbrWindowMs);
  hard_limit_ms = std::clamp<int64_t>(hard_limit_ms, 0, kMaxAbrWindowMs);
  hard_backoff_ratio_percent = std::clamp(hard_backoff_ratio_percent, 1, 100);
  hard_backoff_cooldown_ms = std::clamp<int64_t>(hard_backoff_cooldown_ms, 0, kMaxAbrWindowMs);
  purge_cooldown_ms = std::clamp<int64_t>(purge_cooldown_ms, 0, kMaxAbrWindowMs);

  tcp_info_stale_ms = std::clamp<int64_t>(tcp_info_stale_ms, 0, kMaxAbrWindowMs);
  tcp_info_flight_utilization_percent = std::clamp(tcp_info_flight_utilization_percent, 1, 200);
  tcp_info_retransmit_min_bytes =
      std::min<uint64_t>(tcp_info_retransmit_min_bytes, 1ULL << 30U);
  tcp_info_retransmit_ratio_percent = std::clamp(tcp_info_retransmit_ratio_percent, 1, 100);
  tcp_info_initial_backoff_ratio_percent =
      std::clamp(tcp_info_initial_backoff_ratio_percent, 1, 100);
  tcp_info_backoff_ratio_percent = std::clamp(tcp_info_backoff_ratio_percent, 1, 100);
  tcp_info_repeat_backoff_window_ms =
      std::clamp<int64_t>(tcp_info_repeat_backoff_window_ms, 0, kMaxAbrWindowMs);
}

void TcpInfoDeltaTracker::Reset() noexcept {
  has_prev_ = false;
  last_valid_ms_ = -1;
  last_rtt_ms_ = 0;
  last_flight_ = 0U;
  last_cwnd_ = 0U;
  last_snd_wnd_ = 0U;
  prev_bytes_sent_ = 0U;
  prev_retrans_bytes_ = 0U;
  prev_timeouts_ = 0U;
  acc_bytes_out_delta_ = 0U;
  acc_retrans_delta_ = 0U;
  acc_timeout_delta_ = 0U;
}

void TcpInfoDeltaTracker::Update(const base::TcpInfoSnapshot& snap, int64_t now_ms) noexcept {
  if (snap.valid == 0U) return;
  last_valid_ms_ = now_ms;
  last_rtt_ms_ = static_cast<int32_t>(snap.rtt_us / 1000U);
  last_flight_ = snap.bytes_in_flight;
  last_cwnd_ = snap.cwnd_bytes;
  last_snd_wnd_ = snap.snd_wnd_bytes;

  if (has_prev_) {
    const bool socket_reset = (snap.bytes_sent < prev_bytes_sent_) ||
                              (snap.bytes_retrans < prev_retrans_bytes_) ||
                              (snap.retrans_timeouts < prev_timeouts_);
    if (!socket_reset) {
      acc_bytes_out_delta_ += (snap.bytes_sent - prev_bytes_sent_);
      acc_retrans_delta_ += (snap.bytes_retrans - prev_retrans_bytes_);
      acc_timeout_delta_ += (snap.retrans_timeouts - prev_timeouts_);
    }
  } else {
    has_prev_ = true;
  }
  prev_bytes_sent_ = snap.bytes_sent;
  prev_retrans_bytes_ = snap.bytes_retrans;
  prev_timeouts_ = snap.retrans_timeouts;
}

void TcpInfoDeltaTracker::FillSample(int64_t now_ms, AbrSampleInput* out_sample) const noexcept {
  if (out_sample == nullptr) return;
  if (last_valid_ms_ < 0) {
    out_sample->tcp_info_age_ms = -1;
    return;
  }
  out_sample->tcp_info_age_ms = std::max<int64_t>(0, now_ms - last_valid_ms_);
  out_sample->tcp_rtt_ms = last_rtt_ms_;
  out_sample->tcp_bytes_in_flight = last_flight_;
  out_sample->tcp_cwnd_bytes = last_cwnd_;
  out_sample->tcp_send_window_bytes = last_snd_wnd_;
  out_sample->tcp_bytes_out_delta = acc_bytes_out_delta_;
  out_sample->tcp_retrans_delta = acc_retrans_delta_;
  out_sample->tcp_timeout_delta = acc_timeout_delta_;
}

void TcpInfoDeltaTracker::ConsumeDeltas() noexcept {
  acc_bytes_out_delta_ = 0U;
  acc_retrans_delta_ = 0U;
  acc_timeout_delta_ = 0U;
}

void AbrController::SetConfig(const AbrConfig& config) noexcept {
  config_ = config;
  config_.Sanitize();
  if (ceiling_kbps_ > 0) {
    floor_kbps_ = ComputeFloorKbps(ceiling_kbps_);
    target_kbps_ = std::clamp(target_kbps_, floor_kbps_, ceiling_kbps_);
  }
}

void AbrController::SetEnabled(bool enabled, int32_t ceiling_kbps, bool is_tcp, int64_t now_ms) {
  ceiling_kbps_ = std::clamp(ceiling_kbps, 0, kMaxAbrBitrateKbps);
  floor_kbps_ = ComputeFloorKbps(ceiling_kbps_);
  // Upstream gate: ABR activates ONLY on TCP3 connections with ceiling > 0.
  enabled_ = enabled && is_tcp && (ceiling_kbps_ > 0);
  target_kbps_ = ceiling_kbps_;
  last_validated_kbps_ = ceiling_kbps_;
  consecutive_hot_update_failures_ = 0;
  ResetCycleLocked(now_ms);
}

void AbrController::SetCeilingKbps(int32_t ceiling_kbps, int64_t now_ms) {
  ceiling_kbps_ = std::clamp(ceiling_kbps, 0, kMaxAbrBitrateKbps);
  floor_kbps_ = ComputeFloorKbps(ceiling_kbps_);
  if (ceiling_kbps_ == 0) {
    enabled_ = false;
    target_kbps_ = 0;
    ResetCycleLocked(now_ms);
    return;
  }
  if (!enabled_) {
    target_kbps_ = ceiling_kbps_;
    last_validated_kbps_ = ceiling_kbps_;
    return;
  }
  target_kbps_ = std::clamp(target_kbps_, floor_kbps_, ceiling_kbps_);
  last_validated_kbps_ = std::clamp(last_validated_kbps_, floor_kbps_, ceiling_kbps_);
  if (target_kbps_ >= ceiling_kbps_) {
    state_ = AbrState::kNormal;
    post_probe_active_ = false;
  }
}

int32_t AbrController::ComputeFloorKbps(int32_t ceiling_kbps) const noexcept {
  if (ceiling_kbps <= 0) return 0;
  const int32_t ratio_base = RoundScaledInt(ceiling_kbps, config_.floor_ratio_percent);
  const int32_t lo = std::max(0, config_.floor_min_kbps);
  const int32_t hi = std::max(lo, config_.floor_max_kbps);
  const int32_t clamped_base = std::clamp(ratio_base, lo, hi);
  const int32_t mult = (ceiling_kbps >= config_.floor_high_bitrate_threshold_kbps)
                           ? config_.floor_high_bitrate_multiplier_percent
                           : 100;
  const int32_t scaled = RoundScaledInt(clamped_base, mult);
  return std::clamp(scaled, 0, ceiling_kbps);
}

int64_t AbrController::HardLimitBytes() const noexcept {
  if (target_kbps_ <= 0 || config_.hard_limit_ms <= 0) return 0;
  const uint64_t kbps_u = static_cast<uint64_t>(target_kbps_);
  const uint64_t ms_u =
      static_cast<uint64_t>(std::min<int64_t>(config_.hard_limit_ms, kMaxAbrWindowMs));
  const uint64_t limit_u = (kbps_u * ms_u) / 8ULL;
  return static_cast<int64_t>(
      std::min<uint64_t>(limit_u, static_cast<uint64_t>(std::numeric_limits<int64_t>::max())));
}

bool AbrController::ShouldDropAtEnqueue(int64_t queued_send_bytes,
                                        const base::TransportMediaMetadata& meta) const noexcept {
  if (!enabled_) return false;
  if (meta.media_type != 2U) return false;
  if (meta.is_closed_rap) return false;  // Closed RAP / IDR ALWAYS bypasses hard-limit drop!
  const int64_t limit = HardLimitBytes();
  return limit > 0 && queued_send_bytes >= limit;
}

int32_t AbrController::ComputeRttTriggerMs(int32_t baseline_ms) const noexcept {
  if (baseline_ms <= 0) return config_.rtt_trigger_min_ms;
  const int32_t rel = RoundScaledInt(baseline_ms, config_.rtt_trigger_ratio_percent);
  const int32_t add = baseline_ms + config_.rtt_trigger_delta_ms;
  return std::max({config_.rtt_trigger_min_ms, rel, add});
}

void AbrController::ResetCycleLocked(int64_t now_ms) noexcept {
  state_ = AbrState::kNormal;
  skip_encode_ = false;
  post_probe_active_ = false;
  enabled_at_ms_ = now_ms;
  hold_enter_ms_ = now_ms;
  current_hold_ms_ = config_.hold_ms;
  healthy_since_ms_ = -1;
  last_probe_step_ms_ = now_ms;
  last_soft_backoff_ms_ = -1;
  last_hard_backoff_ms_ = -1;
  last_udp_backoff_ms_ = -1;
  last_tcp_backoff_ms_ = -1;
  last_purge_ms_ = -1;
  keepalive_rtt_baseline_ms_ = 0;
  udp_rtt_baseline_ms_ = 0;
  tcp_rtt_baseline_ms_ = 0;
  udp_latency_congested_streak_ = 0;
  recovery_failure_count_ = 0;
}

int32_t AbrController::ApplyBackoff(int32_t ratio_percent) noexcept {
  const int32_t proposed = RoundScaledInt(target_kbps_, ratio_percent);
  return std::clamp(proposed, floor_kbps_, ceiling_kbps_);
}

int32_t AbrController::ComputeNextRecoveryTarget() const noexcept {
  const int32_t gap = ceiling_kbps_ - target_kbps_;
  if (gap <= 0) return ceiling_kbps_;

  const int32_t growth = RoundScaledInt(target_kbps_, config_.recovery_growth_percent);
  int32_t step = std::max(config_.recovery_min_step_kbps, growth);

  if (gap <= config_.recovery_fine_gap_kbps) {
    step = std::min(step, config_.recovery_fine_step_kbps);
  } else if (gap <= config_.recovery_near_gap_kbps) {
    step = std::min(step, config_.recovery_near_step_kbps);
  } else if (gap <= config_.recovery_mid_gap_kbps) {
    step = std::min(step, config_.recovery_mid_step_kbps);
  }
  step = std::max(1, step);
  return std::min(ceiling_kbps_, target_kbps_ + step);
}

AbrTickResult AbrController::Tick(const AbrSampleInput& input) {
  AbrTickResult res{};
  res.state = state_;
  res.target_kbps = target_kbps_;
  res.floor_kbps = floor_kbps_;

  if (!enabled_) {
    res.decision = AbrDecision::kDisabled;
    res.reason = "disabled";
    return res;
  }

  if (ceiling_kbps_ <= floor_kbps_) {
    state_ = AbrState::kNormal;
    target_kbps_ = ceiling_kbps_;
    skip_encode_ = false;
    res.decision = AbrDecision::kIdleCeilingLeFloor;
    res.state = state_;
    res.target_kbps = target_kbps_;
    res.skip_encode = false;
    res.reason = "idle_ceiling_le_floor";
    return res;
  }

  const int64_t now_ms = input.now_ms;

  // 1. Skip-encode hysteresis (WP-5 §5.3 #4)
  if (!skip_encode_ && input.queue_sojourn_ms >= config_.skip_encode_on_ms) {
    skip_encode_ = true;
  } else if (skip_encode_ && input.queue_sojourn_ms < config_.skip_encode_off_ms) {
    skip_encode_ = false;
  }
  res.skip_encode = skip_encode_;

  // 2. Stale queue purge trigger (WP-5 §5.3 #3)
  if (input.queue_sojourn_ms >= config_.hard_limit_ms &&
      (last_purge_ms_ < 0 || (now_ms - last_purge_ms_) >= config_.purge_cooldown_ms)) {
    res.should_purge_stale_queue = true;
    last_purge_ms_ = now_ms;
  }

  // 3. RTT baseline tracking (WP-5 §5.3 #5)
  UpdateMinBaseline(input.keepalive_rtt_ms, &keepalive_rtt_baseline_ms_);
  const bool udp_fresh = input.udp_age_ms >= 0 && input.udp_age_ms <= config_.udp_probe_stale_ms;
  if (udp_fresh) {
    UpdateMinBaseline(input.udp_rtt_ms, &udp_rtt_baseline_ms_);
  }
  const bool tcp_fresh = config_.tcp_info_enabled && input.tcp_info_age_ms >= 0 &&
                         input.tcp_info_age_ms <= config_.tcp_info_stale_ms;
  if (tcp_fresh) {
    UpdateMinBaseline(input.tcp_rtt_ms, &tcp_rtt_baseline_ms_);
  }

  const int32_t ka_rtt_trigger = ComputeRttTriggerMs(keepalive_rtt_baseline_ms_);
  const int32_t udp_rtt_trigger = ComputeRttTriggerMs(udp_rtt_baseline_ms_);
  const int32_t tcp_rtt_trigger = ComputeRttTriggerMs(tcp_rtt_baseline_ms_);

  // 4. Evaluate congestion signals (WP-5 §5.3 #6)
  const bool hard_queue_congested = input.queue_sojourn_ms >= config_.hard_limit_ms;
  const bool soft_queue_congested = input.queue_sojourn_ms >= config_.queue_congested_ms;
  const bool ka_rtt_congested =
      input.keepalive_rtt_ms > 0 && input.keepalive_rtt_ms >= ka_rtt_trigger;

  const bool qos_fresh = input.final_rx_age_ms >= 0 &&
                         input.final_rx_age_ms <= config_.qos_stale_ms &&
                         input.final_rx_kbps > 0;
  const bool qos_grace_elapsed = (now_ms - enabled_at_ms_) >= config_.qos_startup_grace_ms;
  const bool qos_congested =
      qos_fresh && qos_grace_elapsed && post_probe_active_ &&
      (static_cast<int64_t>(input.final_rx_kbps) * 100LL <
       static_cast<int64_t>(target_kbps_) * static_cast<int64_t>(config_.qos_down_ratio_percent));

  bool udp_congested = false;
  if (udp_fresh) {
    const bool udp_lat_bad = input.udp_rtt_ms >= udp_rtt_trigger &&
                             input.udp_jitter_ms >= config_.udp_jitter_congested_ms;
    if (udp_lat_bad) {
      ++udp_latency_congested_streak_;
    } else {
      udp_latency_congested_streak_ = 0;
    }
    udp_congested = (input.udp_loss_percent >= config_.udp_loss_congested_percent) ||
                    (udp_latency_congested_streak_ >= config_.udp_latency_congested_samples);
  } else {
    udp_latency_congested_streak_ = 0;
  }

  bool tcp_congested = false;
  if (tcp_fresh) {
    const bool timeout_hit = input.tcp_timeout_delta > 0U;
    bool retrans_hit = false;
    if (input.tcp_retrans_delta >= config_.tcp_info_retransmit_min_bytes) {
      if (input.tcp_bytes_out_delta == 0U) {
        retrans_hit = true;
      } else {
        const uint64_t min_ratio_bytes =
            (input.tcp_bytes_out_delta *
                 static_cast<uint64_t>(std::max(1, config_.tcp_info_retransmit_ratio_percent)) +
             99ULL) /
            100ULL;
        retrans_hit = input.tcp_retrans_delta >= min_ratio_bytes;
      }
    }
    const uint32_t eff_wnd = MinNonZeroU32(input.tcp_cwnd_bytes, input.tcp_send_window_bytes);
    const bool flight_hit =
        input.tcp_rtt_ms >= tcp_rtt_trigger && eff_wnd > 0U &&
        (static_cast<uint64_t>(input.tcp_bytes_in_flight) * 100ULL >=
         static_cast<uint64_t>(config_.tcp_info_flight_utilization_percent) *
             static_cast<uint64_t>(eff_wnd));
    tcp_congested = timeout_hit || retrans_hit || flight_hit;
  }

  const bool any_soft_congested = soft_queue_congested || ka_rtt_congested || qos_congested;
  const bool any_congested =
      hard_queue_congested || any_soft_congested || udp_congested || tcp_congested;

  // 5. Evaluate healthy conditions for HOLD -> RECOVERING & validation
  const bool queue_healthy = input.queue_sojourn_ms <= config_.queue_healthy_ms;
  const int32_t ka_rtt_healthy_lim =
      RoundScaledInt(ka_rtt_trigger, config_.rtt_recover_ratio_percent);
  const bool ka_rtt_healthy =
      (input.keepalive_rtt_ms <= 0) || (input.keepalive_rtt_ms <= ka_rtt_healthy_lim);

  bool qos_healthy = true;
  if (qos_fresh && qos_grace_elapsed && post_probe_active_) {
    qos_healthy =
        static_cast<int64_t>(input.final_rx_kbps) * 100LL >
        static_cast<int64_t>(target_kbps_) *
            static_cast<int64_t>(config_.qos_recover_ratio_percent);
  }

  bool udp_healthy = true;
  if (udp_fresh) {
    const int32_t udp_rtt_lim = RoundScaledInt(udp_rtt_trigger, config_.rtt_recover_ratio_percent);
    const bool delivery_ok =
        (input.udp_offered_kbps <= 0) ||
        (static_cast<int64_t>(input.udp_delivery_kbps) * 100LL >=
         static_cast<int64_t>(input.udp_offered_kbps) *
             static_cast<int64_t>(config_.udp_delivery_recover_ratio_percent));
    udp_healthy = (input.udp_loss_percent <= config_.udp_loss_recover_percent) &&
                  (input.udp_jitter_ms <= config_.udp_jitter_recover_ms) &&
                  (input.udp_rtt_ms <= udp_rtt_lim) && delivery_ok;
  }

  const bool healthy = !any_congested && queue_healthy && ka_rtt_healthy && qos_healthy &&
                       udp_healthy;

  const int32_t old_target = target_kbps_;

  // 6. State transitions
  if (any_congested) {
    healthy_since_ms_ = -1;

    // Special recovery failure transition (WP-5 §5.3 #7 EnterRecoveryFailure)
    if (state_ == AbrState::kRecovering && !hard_queue_congested) {
      const int32_t drop_limit =
          std::max(floor_kbps_, target_kbps_ - config_.recovery_failure_max_backoff_kbps);
      target_kbps_ =
          std::clamp(std::max(last_validated_kbps_, drop_limit), floor_kbps_, ceiling_kbps_);
      const uint32_t shift = static_cast<uint32_t>(std::min(recovery_failure_count_, 10));
      ++recovery_failure_count_;
      const uint64_t base_hold =
          static_cast<uint64_t>(std::max<int64_t>(0, config_.recovery_failure_initial_hold_ms));
      const uint64_t max_hold =
          static_cast<uint64_t>(std::max<int64_t>(0, config_.recovery_failure_max_hold_ms));
      const uint64_t shifted_hold =
          (base_hold > (max_hold >> shift)) ? max_hold : (base_hold << shift);
      current_hold_ms_ = static_cast<int64_t>(std::min(max_hold, shifted_hold));
      hold_enter_ms_ = now_ms;
      state_ = AbrState::kHold;
      res.decision = (target_kbps_ < old_target) ? AbrDecision::kDown : AbrDecision::kHold;
      res.reason = "recovery_failure";
    } else {
      bool applied_backoff = false;
      std::string reason;

      if (hard_queue_congested) {
        if (last_hard_backoff_ms_ < 0 ||
            (now_ms - last_hard_backoff_ms_) >= config_.hard_backoff_cooldown_ms) {
          target_kbps_ = ApplyBackoff(config_.hard_backoff_ratio_percent);
          last_hard_backoff_ms_ = now_ms;
          applied_backoff = true;
          reason = "hard_queue";
        } else {
          reason = "hard_queue_cooldown";
        }
      } else if (tcp_congested) {
        const bool is_repeat =
            last_tcp_backoff_ms_ >= 0 &&
            (now_ms - last_tcp_backoff_ms_) <= config_.tcp_info_repeat_backoff_window_ms;
        const bool merged =
            state_ == AbrState::kHold && last_tcp_backoff_ms_ >= 0 &&
            (now_ms - last_tcp_backoff_ms_) < config_.backoff_merge_ms;
        if (!merged) {
          const int32_t ratio = is_repeat ? config_.tcp_info_backoff_ratio_percent
                                          : config_.tcp_info_initial_backoff_ratio_percent;
          target_kbps_ = ApplyBackoff(ratio);
          last_tcp_backoff_ms_ = now_ms;
          applied_backoff = true;
          reason = is_repeat ? "tcp_info_repeat" : "tcp_info_initial";
        } else {
          reason = "tcp_info_merged";
        }
      } else if (any_soft_congested) {
        const bool merged =
            state_ == AbrState::kHold && last_soft_backoff_ms_ >= 0 &&
            (now_ms - last_soft_backoff_ms_) < config_.backoff_merge_ms;
        if (!merged) {
          target_kbps_ = ApplyBackoff(config_.backoff_ratio_percent);
          last_soft_backoff_ms_ = now_ms;
          applied_backoff = true;
          reason = soft_queue_congested ? "soft_queue"
                                        : (ka_rtt_congested ? "keepalive_rtt" : "qos");
        } else {
          reason = "soft_merged";
        }
      } else if (udp_congested) {
        if (last_udp_backoff_ms_ < 0 ||
            (now_ms - last_udp_backoff_ms_) >= config_.udp_backoff_cooldown_ms) {
          target_kbps_ = ApplyBackoff(config_.udp_backoff_ratio_percent);
          last_udp_backoff_ms_ = now_ms;
          applied_backoff = true;
          reason = "udp_probe";
        } else {
          reason = "udp_cooldown";
        }
      }

      if (state_ == AbrState::kNormal || applied_backoff) {
        state_ = AbrState::kHold;
        hold_enter_ms_ = now_ms;
        current_hold_ms_ = config_.hold_ms;
        last_validated_kbps_ = target_kbps_;
        recovery_failure_count_ = 0;
      }
      res.decision = (target_kbps_ < old_target) ? AbrDecision::kDown : AbrDecision::kHold;
      res.reason = std::move(reason);
    }
  } else if (state_ == AbrState::kHold) {
    if (healthy) {
      if (healthy_since_ms_ < 0) healthy_since_ms_ = now_ms;
      const bool hold_elapsed = (now_ms - hold_enter_ms_) >= current_hold_ms_;
      const bool stable_elapsed = (now_ms - healthy_since_ms_) >= config_.healthy_stable_ms;
      if (hold_elapsed && stable_elapsed) {
        state_ = AbrState::kRecovering;
        post_probe_active_ = true;
        last_validated_kbps_ = target_kbps_;
        target_kbps_ = ComputeNextRecoveryTarget();
        last_probe_step_ms_ = now_ms;
        res.decision = (target_kbps_ > old_target) ? AbrDecision::kUp : AbrDecision::kHold;
        res.reason = "enter_recovering";
      } else {
        res.decision = AbrDecision::kHold;
        res.reason = "hold_wait";
      }
    } else {
      healthy_since_ms_ = -1;
      res.decision = AbrDecision::kHold;
      res.reason = "hold_unhealthy";
    }
  } else if (state_ == AbrState::kRecovering) {
    const int64_t step_elapsed = now_ms - last_probe_step_ms_;
    if (step_elapsed >= config_.validate_ms && healthy) {
      last_validated_kbps_ = target_kbps_;
      recovery_failure_count_ = 0;
      if (target_kbps_ >= ceiling_kbps_) {
        state_ = AbrState::kNormal;
        post_probe_active_ = false;
        res.decision = AbrDecision::kNone;
        res.reason = "recovered_to_ceiling";
      } else if (step_elapsed >= config_.probe_interval_ms) {
        target_kbps_ = ComputeNextRecoveryTarget();
        last_probe_step_ms_ = now_ms;
        res.decision = (target_kbps_ > old_target) ? AbrDecision::kUp : AbrDecision::kHold;
        res.reason = "recovery_step";
      } else {
        res.decision = AbrDecision::kHold;
        res.reason = "recovery_validate";
      }
    } else {
      res.decision = AbrDecision::kHold;
      res.reason = "recovery_validate";
    }
  } else {
    res.decision = AbrDecision::kNone;
    res.reason = "normal";
  }

  res.state = state_;
  res.target_kbps = target_kbps_;
  res.floor_kbps = floor_kbps_;
  res.bitrate_changed = (target_kbps_ != old_target);
  res.enable_udp_burst_probe = (state_ == AbrState::kRecovering);
  return res;
}

void AbrController::NotifyHotUpdateResult(bool succeeded) {
  if (succeeded) {
    consecutive_hot_update_failures_ = 0;
    return;
  }
  ++consecutive_hot_update_failures_;
  if (config_.hot_update_fail_disable > 0 &&
      consecutive_hot_update_failures_ >= config_.hot_update_fail_disable) {
    enabled_ = false;
    state_ = AbrState::kNormal;
    skip_encode_ = false;
    target_kbps_ = ceiling_kbps_;
  }
}

std::vector<StreamBitrateAllocation> AbrController::AllocateStreamBitrates(
    const std::vector<std::pair<std::string, int32_t>>& stream_weights) const {
  std::vector<StreamBitrateAllocation> out;
  if (stream_weights.empty()) return out;

  int64_t total_weight = 0;
  for (const auto& entry : stream_weights) {
    total_weight += std::max<int32_t>(1, entry.second);
  }
  if (total_weight <= 0) total_weight = static_cast<int64_t>(stream_weights.size());

  const int64_t total_target = std::max<int32_t>(0, target_kbps_);
  const int64_t total_min = std::max<int32_t>(0, floor_kbps_);
  const int64_t burst_max = (static_cast<int64_t>(target_kbps_) * 14LL) / 10LL;
  const int64_t total_max =
      std::max<int64_t>(0, std::min<int64_t>(ceiling_kbps_, burst_max));

  out.reserve(stream_weights.size());
  int64_t cum_weight = 0;
  int64_t prev_target = 0;
  int64_t prev_min = 0;
  int64_t prev_max = 0;

  for (size_t i = 0U; i < stream_weights.size(); ++i) {
    const int64_t w = std::max<int32_t>(1, stream_weights[i].second);
    cum_weight += w;
    const bool is_last = (i + 1U == stream_weights.size());

    const int64_t cur_target = is_last ? total_target : (total_target * cum_weight) / total_weight;
    const int64_t cur_min = is_last ? total_min : (total_min * cum_weight) / total_weight;
    const int64_t cur_max = is_last ? total_max : (total_max * cum_weight) / total_weight;

    const int64_t share_target = std::max<int64_t>(0, cur_target - prev_target);
    const int64_t share_min = std::max<int64_t>(0, cur_min - prev_min);
    const int64_t share_max = std::max<int64_t>(0, cur_max - prev_max);

    prev_target = cur_target;
    prev_min = cur_min;
    prev_max = cur_max;

    auto clamp_kbps_to_bps = [](int64_t kbps) noexcept -> uint32_t {
      if (kbps <= 0) return 0U;
      const uint64_t bps = static_cast<uint64_t>(kbps) * 1000ULL;
      return static_cast<uint32_t>(std::min<uint64_t>(bps, UINT32_MAX));
    };

    StreamBitrateAllocation alloc{};
    alloc.stream_id = stream_weights[i].first;
    alloc.target_bps = clamp_kbps_to_bps(share_target);
    alloc.min_bps = clamp_kbps_to_bps(share_min);
    alloc.max_bps = clamp_kbps_to_bps(share_max);
    out.push_back(std::move(alloc));
  }
  return out;
}

nlohmann::json BuildAutoRatePanelStateJson(bool abr_enabled, int32_t target_kbps,
                                           int32_t ceiling_kbps, int32_t final_rx_kbps,
                                           double user_bitrate_mbps) {
  const bool active = abr_enabled && (target_kbps < ceiling_kbps);
  const double qos_ratio =
      (user_bitrate_mbps > 0.0)
          ? ((static_cast<double>(final_rx_kbps) / 1000.0) / user_bitrate_mbps)
          : 0.0;
  return nlohmann::json{
      {"autoRatePanel",
       {{"active", active}, {"targetKbps", target_kbps}, {"qosRatio", qos_ratio}}},
  };
}

}  // namespace openpico::media::video
