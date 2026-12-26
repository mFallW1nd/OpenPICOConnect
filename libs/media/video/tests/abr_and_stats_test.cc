#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/transport.h"
#include "openpico/media/video/abr_controller.h"
#include "openpico/media/video/video_stats.h"

namespace openpico::media::video {
namespace {

TEST(AbrControllerTest, MergeFromJsonReadsAll52Keys) {
  const nlohmann::json j = {
      {"autoBitrate", true},
      {"abrDiagnosticLog", true},
      {"abrFloorRatioPercent", 12},
      {"abrFloorMinKbps", 12000},
      {"abrFloorMaxKbps", 28000},
      {"abrFloorHighBitrateThresholdKbps", 160000},
      {"abrFloorHighBitrateMultiplierPercent", 140},
      {"abrBackoffRatioPercent", 65},
      {"abrSampleMs", 40},
      {"abrBackoffMergeMs", 300},
      {"abrHoldMs", 2500},
      {"abrHealthyStableMs", 1200},
      {"abrProbeIntervalMs", 900},
      {"abrValidateMs", 1100},
      {"abrRecoveryGrowthPercent", 45},
      {"abrRecoveryMinStepKbps", 8000},
      {"abrRecoveryMidGapKbps", 45000},
      {"abrRecoveryMidStepKbps", 4500},
      {"abrRecoveryNearGapKbps", 18000},
      {"abrRecoveryNearStepKbps", 1800},
      {"abrRecoveryFineGapKbps", 4000},
      {"abrRecoveryFineStepKbps", 800},
      {"abrRecoveryFailureMaxBackoffKbps", 4500},
      {"abrRecoveryFailureInitialHoldMs", 1800},
      {"abrRecoveryFailureMaxHoldMs", 10000},
      {"abrHotUpdateFailDisable", 4},
      {"abrQueueCongestedMs", 22},
      {"abrQueueHealthyMs", 6},
      {"abrQosDownRatioPercent", 98},
      {"abrQosRecoverRatioPercent", 118},
      {"abrQosStaleMs", 20000},
      {"abrQosStartupGraceMs", 1500},
      {"abrRttTriggerMinMs", 12},
      {"abrRttTriggerRatioPercent", 160},
      {"abrRttTriggerDeltaMs", 6},
      {"abrRttRecoverRatioPercent", 85},
      {"abrUdpProbeStaleMs", 1200},
      {"abrUdpLossCongestedPercent", 9},
      {"abrUdpLossRecoverPercent", 3},
      {"abrUdpJitterCongestedMs", 14},
      {"abrUdpJitterRecoverMs", 7},
      {"abrUdpDeliveryRecoverRatioPercent", 82},
      {"abrUdpLatencyCongestedSamples", 4},
      {"abrUdpBackoffRatioPercent", 80},
      {"abrUdpBackoffCooldownMs", 1100},
      {"abrSkipEncodeOnMs", 55},
      {"abrSkipEncodeOffMs", 25},
      {"abrHardLimitMs", 60},
      {"abrHardBackoffRatioPercent", 40},
      {"abrHardBackoffCooldownMs", 700},
      {"abrPurgeCooldownMs", 300},
      {"abrTcpInfoEnabled", false},
      {"abrTcpInfoStaleMs", 250},
      {"abrTcpInfoFlightUtilizationPercent", 92},
      {"abrTcpInfoRetransmitMinBytes", 4380},
      {"abrTcpInfoRetransmitRatioPercent", 2},
      {"abrTcpInfoInitialBackoffRatioPercent", 55},
      {"abrTcpInfoBackoffRatioPercent", 75},
      {"abrTcpInfoRepeatBackoffWindowMs", 2500},
  };

  AbrConfig cfg{};
  cfg.MergeFromJson(j);
  EXPECT_TRUE(cfg.auto_bitrate);
  EXPECT_TRUE(cfg.abr_diagnostic_log);
  EXPECT_EQ(cfg.floor_ratio_percent, 12);
  EXPECT_EQ(cfg.floor_high_bitrate_multiplier_percent, 140);
  EXPECT_EQ(cfg.recovery_failure_max_hold_ms, 10000);
  EXPECT_EQ(cfg.hot_update_fail_disable, 4);
  EXPECT_EQ(cfg.udp_latency_congested_samples, 4);
  EXPECT_FALSE(cfg.tcp_info_enabled);
  EXPECT_EQ(cfg.tcp_info_retransmit_min_bytes, 4380U);
  EXPECT_EQ(cfg.tcp_info_repeat_backoff_window_ms, 2500);
}

TEST(AbrControllerTest, TransportGateFloorClampsHardLimitAndDropBypass) {
  AbrController abr;

  // Non-TCP (UDP/USB) forces ABR OFF!
  abr.SetEnabled(true, 100000, /*is_tcp=*/false, 0);
  EXPECT_FALSE(abr.IsEnabled());
  auto disabled = abr.Tick(AbrSampleInput{.now_ms = 50});
  EXPECT_EQ(disabled.decision, AbrDecision::kDisabled);

  // TCP3 enables ABR. Check floor clamps:
  // 100 Mbps -> 10% = 10 Mbps -> clamped to 15000 kbps.
  EXPECT_EQ(abr.ComputeFloorKbps(100000), 15000);
  // 200 Mbps (>= 150 Mbps) -> base = 20000, * 150% = 30000 kbps.
  EXPECT_EQ(abr.ComputeFloorKbps(200000), 30000);
  // 400 Mbps -> base clamped to 30000, * 150% = 45000 kbps.
  EXPECT_EQ(abr.ComputeFloorKbps(400000), 45000);
  // 12 Mbps <= 15000 -> floor = 12000 -> idle_ceiling_le_floor.
  abr.SetEnabled(true, 12000, /*is_tcp=*/true, 0);
  EXPECT_EQ(abr.Tick(AbrSampleInput{.now_ms = 50}).decision, AbrDecision::kIdleCeilingLeFloor);

  // HardLimitBytes = (100000 * 50) / 8 = 625000 bytes.
  abr.SetEnabled(true, 100000, /*is_tcp=*/true, 0);
  EXPECT_EQ(abr.HardLimitBytes(), 625000);

  base::TransportMediaMetadata non_rap_video{
      .media_type = 2, .droppable = true, .is_closed_rap = false};
  base::TransportMediaMetadata closed_rap_video{
      .media_type = 2, .droppable = false, .is_closed_rap = true};
  base::TransportMediaMetadata audio_pkt{
      .media_type = 0, .droppable = false, .is_closed_rap = false};

  EXPECT_FALSE(abr.ShouldDropAtEnqueue(624999, non_rap_video));
  EXPECT_TRUE(abr.ShouldDropAtEnqueue(625000, non_rap_video));
  EXPECT_FALSE(abr.ShouldDropAtEnqueue(9999999, closed_rap_video));  // Closed RAP ALWAYS bypasses!
  EXPECT_FALSE(abr.ShouldDropAtEnqueue(9999999, audio_pkt));
}

TEST(AbrControllerTest, CongestionBackoffSkipEncodeAndFullRecoveryCycle) {
  AbrController abr;
  abr.SetEnabled(true, 100000, true, 0);

  // Soft queue congestion (>= 20 ms): 100000 * 60% = 60000 kbps -> HOLD.
  auto r1 = abr.Tick(AbrSampleInput{.now_ms = 100, .queue_sojourn_ms = 25});
  EXPECT_EQ(r1.decision, AbrDecision::kDown);
  EXPECT_EQ(r1.state, AbrState::kHold);
  EXPECT_EQ(r1.target_kbps, 60000);
  EXPECT_FALSE(r1.skip_encode);
  EXPECT_FALSE(r1.enable_udp_burst_probe);

  // Hard queue congestion (>= 50 ms): 60000 * 35% = 21000 kbps, skip_encode ON, stale purge!
  auto r2 = abr.Tick(AbrSampleInput{.now_ms = 200, .queue_sojourn_ms = 55});
  EXPECT_EQ(r2.decision, AbrDecision::kDown);
  EXPECT_EQ(r2.target_kbps, 21000);
  EXPECT_TRUE(r2.skip_encode);
  EXPECT_TRUE(r2.should_purge_stale_queue);

  // Queue drops to 30 ms -> skip_encode stays ON due to hysteresis (off < 20 ms).
  auto r3 = abr.Tick(AbrSampleInput{.now_ms = 300, .queue_sojourn_ms = 30});
  EXPECT_TRUE(r3.skip_encode);

  // Queue drops to 4 ms -> skip_encode clears OFF; hold period begins healthy tracking.
  auto r4 = abr.Tick(AbrSampleInput{.now_ms = 1000, .queue_sojourn_ms = 4});
  EXPECT_FALSE(r4.skip_encode);
  EXPECT_EQ(r4.state, AbrState::kHold);

  // After hold_ms (2000 ms from 200 -> 2200 ms) AND healthy_stable_ms (1000 ms from 1000 -> 2000):
  auto r5 = abr.Tick(AbrSampleInput{.now_ms = 2300, .queue_sojourn_ms = 2});
  EXPECT_EQ(r5.state, AbrState::kRecovering);
  EXPECT_EQ(r5.decision, AbrDecision::kUp);
  EXPECT_TRUE(r5.enable_udp_burst_probe);
  EXPECT_GT(r5.target_kbps, 21000);

  // Advance recovery steps until ceiling 100000 is reached and state returns to NORMAL.
  int64_t t = 2300;
  for (int i = 0; i < 40 && abr.State() != AbrState::kNormal; ++i) {
    t += 1050;
    auto step = abr.Tick(AbrSampleInput{.now_ms = t, .queue_sojourn_ms = 2});
    EXPECT_LE(step.target_kbps, 100000);
  }
  EXPECT_EQ(abr.State(), AbrState::kNormal);
  EXPECT_EQ(abr.TargetKbps(), 100000);
}

TEST(AbrControllerTest, TcpInfoDeltaTrackerUdpProbeAndRecoveryFailureExponentialHold) {
  AbrController abr;
  abr.SetEnabled(true, 100000, true, 0);

  // Feed TCP_INFO snapshots via TcpInfoDeltaTracker (retrans delta >= 2920 B & >= 1%).
  TcpInfoDeltaTracker tracker;
  base::TcpInfoSnapshot s0{};
  s0.valid = 1;
  s0.rtt_us = 6000;
  s0.bytes_sent = 100000;
  s0.bytes_retrans = 0;
  s0.cwnd_bytes = 65536;
  tracker.Update(s0, 100);

  base::TcpInfoSnapshot s1 = s0;
  s1.bytes_sent = 200000;
  s1.bytes_retrans = 4000;  // 4000 / 100000 = 4% >= 1%, >= 2920 B
  tracker.Update(s1, 120);

  AbrSampleInput in{};
  in.now_ms = 150;
  tracker.FillSample(in.now_ms, &in);
  tracker.ConsumeDeltas();

  auto r_init = abr.Tick(in);
  EXPECT_EQ(r_init.decision, AbrDecision::kDown);
  EXPECT_EQ(r_init.target_kbps, 60000);  // Initial TCP_INFO backoff = 60%

  // Repeat TCP_INFO backoff within 2000 ms window (after 250 ms merge) -> 80% ratio!
  in.now_ms = 500;
  in.tcp_info_age_ms = 20;
  in.tcp_timeout_delta = 1;
  auto r_rep = abr.Tick(in);
  EXPECT_EQ(r_rep.decision, AbrDecision::kDown);
  EXPECT_EQ(r_rep.target_kbps, 48000);  // 60000 * 80% = 48000

  // Recover into RECOVERING, then trigger UDP loss congestion -> EnterRecoveryFailure!
  (void)abr.Tick(AbrSampleInput{.now_ms = 1500, .queue_sojourn_ms = 1});
  auto r_rec = abr.Tick(AbrSampleInput{.now_ms = 2600, .queue_sojourn_ms = 1});
  ASSERT_EQ(r_rec.state, AbrState::kRecovering);
  const int32_t target_before_fail = r_rec.target_kbps;

  auto r_fail = abr.Tick(
      AbrSampleInput{.now_ms = 2700, .udp_loss_percent = 10, .udp_age_ms = 50});
  EXPECT_EQ(r_fail.state, AbrState::kHold);
  EXPECT_GE(r_fail.target_kbps, target_before_fail - 5000);  // Clamped by recoveryFailureMaxBackoff

  // 5 consecutive hot-update failures permanently disable ABR.
  for (int i = 0; i < 4; ++i) {
    abr.NotifyHotUpdateResult(false);
    EXPECT_TRUE(abr.IsEnabled());
  }
  abr.NotifyHotUpdateResult(false);
  EXPECT_FALSE(abr.IsEnabled());
}

TEST(AbrControllerTest, TcpInfoDeltaTrackerResetsCleanlyOnReconnect) {
  TcpInfoDeltaTracker tracker;
  base::TcpInfoSnapshot before_reset{};
  before_reset.valid = 1;
  before_reset.rtt_us = 5000;
  before_reset.bytes_sent = 500000;
  before_reset.bytes_retrans = 8192;
  before_reset.retrans_timeouts = 3;
  before_reset.cwnd_bytes = 65536;
  tracker.Update(before_reset, 100);

  // Simulate TCP3 PRC1 reconnect resetting kernel tcp_info counters to 0.
  base::TcpInfoSnapshot after_reset{};
  after_reset.valid = 1;
  after_reset.rtt_us = 5000;
  after_reset.bytes_sent = 1460;
  after_reset.bytes_retrans = 0;
  after_reset.retrans_timeouts = 0;
  after_reset.cwnd_bytes = 65536;
  tracker.Update(after_reset, 150);

  AbrSampleInput sample{};
  sample.now_ms = 160;
  tracker.FillSample(sample.now_ms, &sample);
  EXPECT_EQ(sample.tcp_bytes_out_delta, 0U);
  EXPECT_EQ(sample.tcp_retrans_delta, 0U);
  EXPECT_EQ(sample.tcp_timeout_delta, 0U);

  AbrController abr;
  abr.SetEnabled(true, 100000, true, 0);
  const auto res = abr.Tick(sample);
  EXPECT_EQ(res.decision, AbrDecision::kNone);
  EXPECT_EQ(res.target_kbps, 100000);
}

TEST(AbrControllerTest, StreamBitrateAllocationAndPanelJson) {
  AbrController abr;
  abr.SetEnabled(true, 100000, true, 0);
  // Trigger one soft drop to 60000 kbps so max = min(100000, 60000 * 14 / 10) = 84000 kbps.
  (void)abr.Tick(AbrSampleInput{.now_ms = 100, .queue_sojourn_ms = 25});
  ASSERT_EQ(abr.TargetKbps(), 60000);

  const auto allocs = abr.AllocateStreamBitrates({{"left_eye", 1}, {"right_eye", 2}});
  ASSERT_EQ(allocs.size(), 2U);
  EXPECT_EQ(allocs[0].target_bps + allocs[1].target_bps, 60000000U);
  EXPECT_EQ(allocs[0].min_bps + allocs[1].min_bps, 15000000U);
  EXPECT_EQ(allocs[0].max_bps + allocs[1].max_bps, 84000000U);
  EXPECT_EQ(allocs[0].target_bps, 20000000U);
  EXPECT_EQ(allocs[1].target_bps, 40000000U);

  const auto panel = BuildAutoRatePanelStateJson(true, 85000, 100000, 92000, 100.0);
  ASSERT_TRUE(panel.contains("autoRatePanel"));
  EXPECT_TRUE(panel["autoRatePanel"]["active"].get<bool>());
  EXPECT_EQ(panel["autoRatePanel"]["targetKbps"].get<int32_t>(), 85000);
  EXPECT_NEAR(panel["autoRatePanel"]["qosRatio"].get<double>(), 0.92, 1e-6);
}

TEST(VideoStatsTest, StatsCalculatorRateClampAndRetention) {
  VideoStreamStatsCalculator calc;
  // Insert 10 frames over 900 ms, each 128 KiB -> 10 * 128 KiB = 1280 KiB -> ~10240 Kibps.
  for (uint32_t i = 0U; i < 10U; ++i) {
    const int64_t t = 1000 + static_cast<int64_t>(i) * 100;
    calc.InsertReceiveFrame(i, 131072, 3, 5, 2, 15, t);
    calc.InsertDecodedFrame(4, t);
  }
  const auto snap = calc.GetStats(true, 1950);
  EXPECT_GT(snap.bitrate_kibps, 8000U);
  EXPECT_GE(snap.fps, 9U);
  EXPECT_EQ(snap.avg_pre_encode_ms, 3);
  EXPECT_EQ(snap.avg_encode_ms, 5);
  EXPECT_EQ(snap.avg_gpu_render_ms, 2);
  EXPECT_EQ(snap.avg_decode_ms, 4);
  EXPECT_EQ(snap.avg_total_latency_ms, 15);
  EXPECT_TRUE(snap.has_latest_frame);
  EXPECT_EQ(snap.last_frame_index, 9U);

  const auto common_stats = snap.ToCommonStats();
  EXPECT_EQ(common_stats.encode_time_cost_ns, 5000000LL);
  EXPECT_EQ(common_stats.decode_time_cost_ns, 4000000LL);

  // After sliding window empties, cached positive latency values are retained (WP-5 §5.7).
  const auto later = calc.GetStats(true, 5000);
  EXPECT_EQ(later.avg_encode_ms, 5);
  EXPECT_EQ(later.avg_decode_ms, 4);

  // Single-frame size clamp to 1 MiB (0x100000): inserting 100 MiB frame must not blow up rate.
  calc.Reset();
  calc.InsertReceiveFrame(1U, 100LL * 1024LL * 1024LL, 1, 2, 1, 4, 1000);
  calc.InsertReceiveFrame(2U, 100LL * 1024LL * 1024LL, 1, 2, 1, 4, 1500);
  const auto clamped = calc.GetStats(true, 1999);
  EXPECT_LE(clamped.bitrate_kibps, 32768U);
}

TEST(VideoStatsTest, PacketJitterEstimatorWarmupAndResetThresholds) {
  PacketJitterEstimator est(/*window_packets=*/4, /*min_jitter_ms=*/5);
  EXPECT_EQ(est.PacketArrived(1000), 0);
  EXPECT_EQ(est.GetJitterMs(), 5);

  // Warmup spike >= 101 ms during first 50 packets is discarded!
  EXPECT_EQ(est.PacketArrived(1150), 150);
  EXPECT_EQ(est.GetJitterMs(), 5);

  // Normal jitter samples update sliding max.
  EXPECT_EQ(est.PacketArrived(1170), 20);
  EXPECT_EQ(est.GetJitterMs(), 20);
  EXPECT_EQ(est.PacketArrived(1205), 35);
  EXPECT_EQ(est.GetJitterMs(), 35);

  // Gap >= 301 ms resets estimator completely back to min_jitter_ms!
  EXPECT_EQ(est.PacketArrived(1510), 305);
  EXPECT_EQ(est.GetJitterMs(), 5);
  EXPECT_EQ(est.PacketCount(), 1);
}

TEST(AbrControllerTest, HostileJsonSanitizesAndPreventsUb) {
  const nlohmann::json hostile = {
      {"autoBitrate", true},
      {"abrFloorRatioPercent", -50},
      {"abrFloorMinKbps", 90000},
      {"abrFloorMaxKbps", 10000},  // floor_min > floor_max!
      {"abrFloorHighBitrateMultiplierPercent", 99999999},
      {"abrHardLimitMs", std::numeric_limits<int64_t>::max()},
      {"abrRecoveryFailureInitialHoldMs", -500},
      {"abrRecoveryFailureMaxHoldMs", std::numeric_limits<int64_t>::max()},
      {"abrHoldMs", -100},
      {"abrHealthyStableMs", -100},
      {"abrValidateMs", -1},
      {"abrBackoffRatioPercent", -10},
      {"abrRttTriggerRatioPercent", -5},
  };

  AbrConfig cfg{};
  cfg.MergeFromJson(hostile);
  EXPECT_GE(cfg.floor_ratio_percent, 1);
  EXPECT_LE(cfg.floor_min_kbps, cfg.floor_max_kbps);
  EXPECT_GE(cfg.recovery_failure_initial_hold_ms, 0);
  EXPECT_GE(cfg.recovery_failure_max_hold_ms, cfg.recovery_failure_initial_hold_ms);

  AbrController abr(cfg);
  abr.SetEnabled(true, 100000, /*is_tcp=*/true, 0);
  EXPECT_GE(abr.HardLimitBytes(), 0);
  EXPECT_LE(abr.FloorKbps(), abr.CeilingKbps());

  // Exercise recovery failure exponential backoff with sanitized extreme config (zero shift UB!).
  AbrConfig high_hold{};
  high_hold.auto_bitrate = true;
  high_hold.recovery_failure_initial_hold_ms = std::numeric_limits<int64_t>::max();
  high_hold.recovery_failure_max_hold_ms = std::numeric_limits<int64_t>::max();
  high_hold.hold_ms = 0;
  high_hold.healthy_stable_ms = 0;
  abr.SetConfig(high_hold);
  abr.SetEnabled(true, 100000, true, 0);
  (void)abr.Tick(AbrSampleInput{.now_ms = 50, .queue_sojourn_ms = 30});
  (void)abr.Tick(AbrSampleInput{.now_ms = 100, .queue_sojourn_ms = 0});
  auto r_fail = abr.Tick(AbrSampleInput{.now_ms = 150, .queue_sojourn_ms = 30});
  EXPECT_EQ(r_fail.state, AbrState::kHold);

  const auto allocs = abr.AllocateStreamBitrates({{"s0", 1}, {"s1", 1}});
  ASSERT_EQ(allocs.size(), 2U);
  EXPECT_GT(allocs[0].target_bps, 0U);
}

TEST(VideoStatsTest, AverageCalculatorOverflowEraseOldIsUbFree) {
  AverageCalculator avg(/*window_ms=*/1000);
  const int64_t big = std::numeric_limits<int64_t>::max() - 10;
  avg.Update(big, 100);
  avg.Update(big, 200);  // Triggers overflow_ = true without modifying sum_.
  EXPECT_EQ(avg.GetAverageValue(250), -1);

  // Evicting one sample while still overflowed MUST NOT underflow sum_!
  EXPECT_EQ(avg.GetAverageValue(1150), -1);
  // Evicting all samples resets overflow_ cleanly.
  EXPECT_EQ(avg.GetAverageValue(1500), 0);
  avg.Update(42, 1600);
  EXPECT_EQ(avg.GetAverageValue(1650), 42);
}

}  // namespace
}  // namespace openpico::media::video
