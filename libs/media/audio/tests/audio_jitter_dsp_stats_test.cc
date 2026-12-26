#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/media/audio/audio_dsp.h"
#include "openpico/media/audio/audio_jitter_buffer.h"
#include "openpico/media/audio/audio_ring_buffer.h"
#include "openpico/media/audio/audio_statistic.h"

namespace openpico::media::audio {
namespace {

std::vector<std::byte> MakeConstantS16Chunk(int16_t value, size_t samples = kChunkSamples10Ms) {
  std::vector<std::byte> buf(samples * sizeof(int16_t));
  for (size_t i = 0; i < samples; ++i) {
    std::memcpy(buf.data() + i * sizeof(int16_t), &value, sizeof(int16_t));
  }
  return buf;
}

TEST(AudioJitterDspStatsTest, PacketJitterEstimatorWarmupStallAndSlidingWindow) {
  PacketJitterEstimator est(/*window_size=*/100, /*min_jitter_ms=*/20, /*expected=*/10);
  EXPECT_EQ(est.GetJitterMs(), 20);

  // First arrival initializes timestamp only.
  est.PacketArrivedAt(1000);
  EXPECT_EQ(est.GetJitterMs(), 20);

  // Warmup spike (>= 101 ms while packet_count <= 50) must be discarded.
  est.PacketArrivedAt(1150);  // delta = 150 ms, packet_count = 2
  EXPECT_EQ(est.GetJitterMs(), 20);

  // Advance past warmup (> 50 packets) at normal 10 ms cadence.
  int64_t ts = 1150;
  for (int i = 0; i < 55; ++i) {
    ts += 10;
    est.PacketArrivedAt(ts);
  }
  EXPECT_EQ(est.GetJitterMs(), 20);  // Floor is min_jitter_ms=20.

  // Post-warmup spike (delta = 120 ms) must be recorded.
  ts += 120;
  est.PacketArrivedAt(ts);
  EXPECT_EQ(est.GetJitterMs(), 120);

  // Evict spike after 101 normal packets (window_size + 1 ring slots).
  for (int i = 0; i < 101; ++i) {
    ts += 10;
    est.PacketArrivedAt(ts);
  }
  EXPECT_EQ(est.GetJitterMs(), 20);

  // Record 80 ms jitter, then verify stall >= 301 ms resets estimator to min_jitter_ms.
  ts += 80;
  est.PacketArrivedAt(ts);
  EXPECT_EQ(est.GetJitterMs(), 80);

  ts += 301;
  est.PacketArrivedAt(ts);
  EXPECT_EQ(est.GetJitterMs(), 20);
  EXPECT_EQ(est.PacketCount(), 1u);
}

TEST(AudioJitterDspStatsTest, JitterBufferAdaptiveTargetAndFiveStatePlc) {
  int64_t now_ms = 1000;
  AudioJitterBufferSimple jb([&]() { return now_ms; });
  AudioJitterBufferConfig cfg{};
  cfg.max_buffer_size_ms = 100;
  cfg.codec = DefaultPcmCodecConfig();
  ASSERT_TRUE(jb.Init(cfg));

  EXPECT_EQ(jb.MsToBufferSize(10), 1920u);
  EXPECT_EQ(jb.MsToBufferSize(100), 19200u);
  EXPECT_TRUE(jb.CanApplyFade(kChunkBytes10Ms));
  EXPECT_FALSE(jb.CanApplyFade(kChunkBytes10Ms + 1u));

  // Baseline: net_min=20, dev_min=10 -> sum=30 -> clamp(30,30,140)+10 = 40 ms (7680 B).
  auto loud_chunk = MakeConstantS16Chunk(12000);
  ASSERT_TRUE(jb.InsertPacketAt(loud_chunk, now_ms));

  std::vector<std::byte> out(kChunkBytes10Ms);
  // First pull transitions from ContinuousUnderrun(3) -> Normal(1) => FadeIn(1).
  AudioPullResult r1 = jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(r1.drop_count, 0u);
  EXPECT_EQ(r1.fade_status, AudioFadeStatus::kFadeIn);
  EXPECT_EQ(jb.LastTargetMs(), 40);
  EXPECT_EQ(r1.Pack(), (uint64_t{1} << 32u));

  // Verify fade-in starts near 0 and reaches full amplitude in second half.
  int16_t first_s = 0;
  int16_t last_s = 0;
  std::memcpy(&first_s, out.data(), sizeof(int16_t));
  std::memcpy(&last_s, out.data() + out.size() - sizeof(int16_t), sizeof(int16_t));
  EXPECT_EQ(first_s, 0);
  EXPECT_EQ(last_s, 12000);

  // Steady normal pull => kNormal (0).
  now_ms += 10;
  ASSERT_TRUE(jb.InsertPacketAt(loud_chunk, now_ms));
  AudioPullResult r2 = jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(r2.drop_count, 0u);
  EXPECT_EQ(r2.fade_status, AudioFadeStatus::kNormal);

  // Overrun: 7 packets arrive in a network burst during one 10 ms pull interval (70 ms > 40 ms)
  // => drops 3 excess chunks (down to 40 ms target) and applies Crossfade (3).
  auto alt_chunk = MakeConstantS16Chunk(-12000);
  for (int i = 0; i < 7; ++i) {
    ASSERT_TRUE(jb.InsertPacketAt(alt_chunk, now_ms + i + 1));
  }
  now_ms += 10;
  AudioPullResult r_over = jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(jb.LastTargetMs(), 40);
  EXPECT_EQ(r_over.drop_count, 3u);
  EXPECT_EQ(r_over.fade_status, AudioFadeStatus::kCrossfade);
  EXPECT_EQ(r_over.Pack(),
            static_cast<uint64_t>(r_over.drop_count) | (uint64_t{3} << 32u));

  // Drain remaining buffered chunks so next pull triggers FirstUnderrun => FadeOut (2).
  while (jb.ReadableBytes() >= kChunkBytes10Ms) {
    now_ms += 10;
    (void)jb.PullAudioDataAt(out, now_ms);
  }
  now_ms += 10;
  AudioPullResult r_under1 = jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(r_under1.fade_status, AudioFadeStatus::kFadeOut);
  // Smooth mute + 50 Hz HPF decays far below initial 12000 amplitude (> 30 dB attenuation).
  int16_t tail_s = 0;
  std::memcpy(&tail_s, out.data() + out.size() - sizeof(int16_t), sizeof(int16_t));
  EXPECT_LT(std::abs(static_cast<int32_t>(tail_s)), 600);

  // Second consecutive underrun => ContinuousUnderrun => Mute (4) all zeroes.
  now_ms += 10;
  AudioPullResult r_under2 = jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(r_under2.fade_status, AudioFadeStatus::kMute);
  for (std::byte b : out) {
    EXPECT_EQ(b, std::byte{0});
  }

  // Test upper adaptive clamp (150 ms): push past warmup (>50 pkts) then inject 200 ms jitter.
  for (int i = 0; i < 55; ++i) {
    now_ms += 10;
    (void)jb.InsertPacketAt(loud_chunk, now_ms);
    (void)jb.PullAudioDataAt(out, now_ms);
  }
  now_ms += 200;  // net jitter = 200 ms -> clamp(ceil10(200+10), 30, 140) + 10 = 150 ms!
  (void)jb.InsertPacketAt(loud_chunk, now_ms);
  (void)jb.PullAudioDataAt(out, now_ms);
  EXPECT_EQ(jb.LastTargetMs(), 150);
}

TEST(AudioJitterDspStatsTest, JitterBufferRejectsWholePacketOnOverflow) {
  int64_t now_ms = 1000;
  AudioJitterBufferSimple jb([&]() { return now_ms; });
  ASSERT_TRUE(jb.Init({100, DefaultPcmCodecConfig()}));

  auto chunk = MakeConstantS16Chunk(5555);
  // 1 MiB / 1920 B = 546 full packets (1,048,320 B), leaving 256 B free (< 1,920 B).
  for (size_t i = 0; i < 546u; ++i) {
    now_ms += 10;
    ASSERT_TRUE(jb.InsertPacketAt(chunk, now_ms));
  }
  const size_t before_bytes = jb.ReadableBytes();
  EXPECT_EQ(before_bytes, 546u * kChunkBytes10Ms);
  EXPECT_EQ(before_bytes % kBytesPerFrameStereoS16, 0u);

  // Next 1920 B packet exceeds remaining 256 B -> MUST reject whole packet (no partial write!).
  now_ms += 10;
  EXPECT_FALSE(jb.InsertPacketAt(chunk, now_ms));
  EXPECT_EQ(jb.ReadableBytes(), before_bytes);
}

TEST(AudioJitterDspStatsTest, JitterBufferConcurrentSpscTsan) {
  AudioJitterBufferSimple jb;
  ASSERT_TRUE(jb.Init({100, DefaultPcmCodecConfig()}));

  std::atomic<bool> done{false};
  auto chunk = MakeConstantS16Chunk(4000);

  std::jthread producer([&]() {
    for (int i = 0; i < 400; ++i) {
      (void)jb.InsertPacket(chunk);
      if ((i % 8) == 0) {
        std::this_thread::yield();
      }
    }
    done.store(true, std::memory_order_release);
  });

  std::jthread consumer([&]() {
    std::vector<std::byte> out(kChunkBytes10Ms);
    int pulls = 0;
    while (!done.load(std::memory_order_acquire) || pulls < 200) {
      (void)jb.PullAudioData(out);
      ++pulls;
      if ((pulls % 8) == 0) {
        std::this_thread::yield();
      }
    }
  });

  producer.join();
  consumer.join();
  EXPECT_TRUE(jb.Initialized());
}

TEST(AudioJitterDspStatsTest, AudioSink1000MsStartupHoldoff) {
  int64_t fake_ms = 5000;
  AudioSink sink([&]() { return fake_ms; });
  ASSERT_TRUE(sink.Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink.Start();

  auto chunk = MakeConstantS16Chunk(8000);
  std::vector<std::byte> out(kChunkBytes10Ms, std::byte{0x7F});

  // During [0, 1000) ms: OnAudioData discards, PullRenderData zeroes buffer and returns 0.
  EXPECT_FALSE(sink.OnAudioData(chunk));
  EXPECT_EQ(sink.PullRenderData(out), 0u);
  EXPECT_FALSE(sink.IsHoldoffComplete());
  EXPECT_EQ(out[0], std::byte{0});

  fake_ms = 5999;  // 999 ms elapsed: still held off!
  EXPECT_FALSE(sink.OnAudioData(chunk));
  EXPECT_EQ(sink.PullRenderData(out), 0u);
  EXPECT_FALSE(sink.IsHoldoffComplete());

  // At >= 1000 ms elapsed: PullRenderData unlocks holdoff!
  fake_ms = 6000;
  EXPECT_EQ(sink.PullRenderData(out), kChunkBytes10Ms);
  EXPECT_TRUE(sink.IsHoldoffComplete());

  // Now incoming packets are accepted and pulled cleanly.
  EXPECT_TRUE(sink.OnAudioData(chunk));
  AudioPullResult pull{};
  EXPECT_EQ(sink.PullRenderData(out, &pull), kChunkBytes10Ms);
  EXPECT_EQ(pull.fade_status, AudioFadeStatus::kFadeIn);
}

TEST(AudioJitterDspStatsTest, AudioDspHannFadeCrossfadeSmoothMuteAnd50HzHpf) {
  // 1. Hann half-window fade-in: starts at 0, midpoint at ~0.5, tail preserved.
  // Note: 20000 * (1/32768) * 32767 = 19999.389 -> 19999 (exact audio_process scaling).
  std::vector<int16_t> dc_s16(200, 20000);
  std::vector<int16_t> faded(200);
  ASSERT_TRUE(AudioDsp::ApplyTrigWindowFadeIn(dc_s16, 100, faded));
  EXPECT_EQ(faded[0], 0);
  EXPECT_NEAR(faded[50], 10000, 400);
  EXPECT_NEAR(faded[99], 20000, 1);
  EXPECT_EQ(faded[150], 20000);

  // 2. Linear & Hann crossfade between -16000 and +16000 stereo.
  std::vector<int16_t> prev_st(200, -16000);
  std::vector<int16_t> curr_st(200, 16000);
  std::vector<int16_t> xfade(200);
  ASSERT_TRUE(AudioDsp::CrossfadePrefixTrigWindowForLossPacket(prev_st, curr_st, 100, 2, xfade));
  EXPECT_NEAR(xfade[0], -16000, 2);
  EXPECT_NEAR(xfade[100], 0, 600);
  EXPECT_NEAR(xfade[198], 16000, 2);

  // 3. Progressive-slope smooth mute segment decays smoothly from loud sine wave to 0.
  std::vector<int16_t> sine_prev(kChunkSamples10Ms);
  for (size_t f = 0; f < kChunkFrames10Ms; ++f) {
    const double t = static_cast<double>(f) / 48000.0;
    const auto s = static_cast<int16_t>(20000.0 * std::sin(2.0 * std::numbers::pi * 440.0 * t));
    sine_prev[f * 2u] = s;
    sine_prev[f * 2u + 1u] = s;
  }
  // 3a. Progressive-slope smooth mute without HPF reaches exact 0 tail.
  std::vector<int16_t> mute_raw(kChunkSamples10Ms);
  AudioFrameFormat fmt{48000, 2};
  SmoothMuteConfig sm_no_hp{false, false, 50.0, 8000.0};
  int32_t out_frames = 0;
  ASSERT_TRUE(AudioDsp::BuildProgressiveSlopeSmoothMuteSegment(
      sine_prev, static_cast<int32_t>(kChunkFrames10Ms), fmt, sm_no_hp, mute_raw, &out_frames));
  EXPECT_EQ(out_frames, static_cast<int32_t>(kChunkFrames10Ms));
  EXPECT_EQ(mute_raw.back(), 0);

  // 3b. With 50 Hz HPF (exact g_10040d290 config), tail decays > 34 dB below initial 20000 peak.
  // Also verify pre-allocated SmoothMuteWorkspace produces bit-exact output vs default path.
  std::vector<int16_t> mute_seg(kChunkSamples10Ms);
  SmoothMuteConfig sm_cfg{true, false, 50.0, 8000.0};
  ASSERT_TRUE(AudioDsp::BuildProgressiveSlopeSmoothMuteSegment(
      sine_prev, static_cast<int32_t>(kChunkFrames10Ms), fmt, sm_cfg, mute_seg, &out_frames));
  EXPECT_EQ(out_frames, static_cast<int32_t>(kChunkFrames10Ms));
  EXPECT_LT(std::abs(static_cast<int32_t>(mute_seg.back())), 500);

  SmoothMuteWorkspace ws;
  ws.Reserve(kChunkFrames10Ms, kDefaultChannels);
  std::vector<int16_t> mute_seg_ws(kChunkSamples10Ms);
  ASSERT_TRUE(AudioDsp::BuildProgressiveSlopeSmoothMuteSegment(
      sine_prev, static_cast<int32_t>(kChunkFrames10Ms), fmt, sm_cfg, mute_seg_ws, &out_frames,
      &ws));
  EXPECT_EQ(mute_seg_ws, mute_seg);

  // 4. Exact 50 Hz 1-pole HPF DC rejection test (g_10040d290 cutoff = 50.0 Hz @ 48 kHz).
  // Time constant tau = 1/(2*pi*50) = 3.183 ms (~153 samples); after 2400 samples (50 ms) DC <1e-6.
  std::vector<float> dc_in(2400, 0.8F);
  std::vector<float> hp_out(2400, 0.0F);
  ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(dc_in, 48000, 50.0, hp_out));
  EXPECT_FLOAT_EQ(hp_out[0], 0.8F);
  EXPECT_LT(std::abs(hp_out.back()), 1e-4F);

  // High-frequency 2 kHz tone must pass 50 Hz HPF with > 0.95 amplitude.
  std::vector<float> hf_in(2400);
  for (size_t i = 0; i < hf_in.size(); ++i) {
    const double phase = 2.0 * std::numbers::pi * 2000.0 * static_cast<double>(i) / 48000.0;
    hf_in[i] = 0.5F * std::sin(static_cast<float>(phase));
  }
  ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(hf_in, 48000, 50.0, hp_out));
  float hf_peak = 0.0F;
  for (size_t i = 1200; i < hp_out.size(); ++i) {
    hf_peak = std::max(hf_peak, std::abs(hp_out[i]));
  }
  EXPECT_GT(hf_peak, 0.48F);

  // 5. 8000 Hz 1-pole LPF preserves DC and attenuates Nyquist alternating signal.
  std::vector<float> nyq_in(400);
  for (size_t i = 0; i < nyq_in.size(); ++i) {
    nyq_in[i] = (i % 2u == 0u) ? 0.8F : -0.8F;
  }
  std::vector<float> lp_out(400);
  ASSERT_TRUE(AudioDsp::ApplyOnePoleLowpass(nyq_in, 48000, 8000.0, lp_out));
  EXPECT_LT(std::abs(lp_out.back()), 0.5F);
}

TEST(AudioJitterDspStatsTest, AudioStatisticExactEnergyBucketsAndClipping) {
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0), AudioEnergyLevel::kSilent);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(1), AudioEnergyLevel::kLevel0To60dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0x21), AudioEnergyLevel::kLevel0To60dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0x22), AudioEnergyLevel::kLevel60To40dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0x148), AudioEnergyLevel::kLevel60To40dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0x149), AudioEnergyLevel::kLevel40To20dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0xccd), AudioEnergyLevel::kLevel40To20dB);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(0xcce), AudioEnergyLevel::kLevel20dBPlus);
  EXPECT_EQ(AudioStatistic::GetEnergyLevel(32767), AudioEnergyLevel::kLevel20dBPlus);

  AudioStatistic stats;
  EXPECT_EQ(stats.ToString(), "No frames");

  const std::vector<int16_t> b0 = {0, 0};
  const std::vector<int16_t> b1 = {0, -33};
  const std::vector<int16_t> b2 = {34, 0};
  const std::vector<int16_t> b3 = {0, -329};
  const std::vector<int16_t> b4 = {3278, 0};
  const std::vector<int16_t> clip_pos = {32767, 0};
  const std::vector<int16_t> clip_min = {std::numeric_limits<int16_t>::min(), 0};

  stats.InputAudio(b0, 100);
  stats.InputAudio(b1, 110);
  stats.InputAudio(b2, 120);
  stats.InputAudio(b3, 130);
  stats.InputAudio(b4, 140);
  stats.InputAudio(clip_pos, 150);
  stats.InputAudio(clip_min, 160);

  EXPECT_EQ(stats.FrameCount(), 7u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kSilent), 1u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kLevel0To60dB), 1u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kLevel60To40dB), 1u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kLevel40To20dB), 1u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kLevel20dBPlus), 3u);
  EXPECT_EQ(stats.FullEnergyCount(), 2u);

  const std::string s = stats.ToString();
  EXPECT_NE(s.find("Frames: 7, Time: 60ms"), std::string::npos);
  EXPECT_NE(s.find("Silent:"), std::string::npos);
  EXPECT_NE(s.find("0-60dB:"), std::string::npos);
  EXPECT_NE(s.find("60-40dB:"), std::string::npos);
  EXPECT_NE(s.find("40-20dB:"), std::string::npos);
  EXPECT_NE(s.find("20dB+:"), std::string::npos);
  EXPECT_NE(s.find("FullEnerge:"), std::string::npos);
}

TEST(AudioJitterDspStatsTest, JitterBufferMalformedPacketAlignmentAndClockSkewStats) {
  int64_t now_ms = 1000;
  AudioJitterBufferSimple jb([&]() { return now_ms; });
  ASSERT_TRUE(jb.Init({100, DefaultPcmCodecConfig()}));

  // Sub-frame (< 4 byte) malformed packet rejected cleanly without advancing write pointer.
  const std::vector<std::byte> tiny_pkt(3, std::byte{0xAA});
  EXPECT_FALSE(jb.InsertPacketAt(tiny_pkt, now_ms));
  EXPECT_EQ(jb.ReadableBytes(), 0u);
  EXPECT_EQ(jb.StatsSnapshot().malformed_packets, 1u);

  // Packet with trailing unaligned byte (1921 B) is trimmed to 1920 B (whole stereo S16 frames)
  // so subsequent stereo frames are NEVER byte-shifted or L/R swapped.
  std::vector<std::byte> misaligned_pkt(kChunkBytes10Ms + 1u, std::byte{0x7F});
  const int16_t kLeftVal = 1234;
  const int16_t kRightVal = -5678;
  for (size_t f = 0; f < kChunkFrames10Ms; ++f) {
    std::memcpy(misaligned_pkt.data() + f * 4u, &kLeftVal, sizeof(int16_t));
    std::memcpy(misaligned_pkt.data() + f * 4u + 2u, &kRightVal, sizeof(int16_t));
  }
  now_ms += 10;
  ASSERT_TRUE(jb.InsertPacketAt(misaligned_pkt, now_ms));
  EXPECT_EQ(jb.ReadableBytes(), kChunkBytes10Ms);
  EXPECT_EQ(jb.StatsSnapshot().malformed_packets, 2u);

  // Next clean chunk must preserve exact L/R alignment on pull (after fade-in chunk 1).
  auto clean_pkt = MakeConstantS16Chunk(9000);
  now_ms += 10;
  ASSERT_TRUE(jb.InsertPacketAt(clean_pkt, now_ms));

  std::vector<std::byte> out(kChunkBytes10Ms);
  (void)jb.PullAudioDataAt(out, now_ms);  // FadeIn chunk 1
  now_ms += 10;
  (void)jb.PullAudioDataAt(out, now_ms);  // Normal chunk 2
  int16_t s0 = 0;
  int16_t s1 = 0;
  std::memcpy(&s0, out.data(), sizeof(int16_t));
  std::memcpy(&s1, out.data() + sizeof(int16_t), sizeof(int16_t));
  EXPECT_EQ(s0, 9000);
  EXPECT_EQ(s1, 9000);

  // Simulate positive clock skew (producer slightly faster than consumer): triggers bounded
  // overrun drops + crossfades with exact atomic telemetry counters.
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(jb.InsertPacketAt(clean_pkt, now_ms + i));
  }
  now_ms += 10;
  (void)jb.PullAudioDataAt(out, now_ms);

  // Drain and trigger 1 underrun + 1 continuous mute.
  while (jb.ReadableBytes() >= kChunkBytes10Ms) {
    now_ms += 10;
    (void)jb.PullAudioDataAt(out, now_ms);
  }
  now_ms += 10;
  (void)jb.PullAudioDataAt(out, now_ms);  // FirstUnderrun
  now_ms += 10;
  (void)jb.PullAudioDataAt(out, now_ms);  // ContinuousUnderrun

  const AudioJitterBufferStats st = jb.StatsSnapshot();
  EXPECT_GE(st.overrun_drop_chunks, 2u);
  EXPECT_GE(st.crossfade_events, 1u);
  EXPECT_GE(st.underrun_events, 1u);
  EXPECT_GE(st.mute_pulls, 1u);
  EXPECT_GE(st.fade_in_events, 1u);
  EXPECT_EQ(st.ring_overflow_packets, 0u);
}

TEST(AudioJitterDspStatsTest, AudioStatisticConcurrentAtomicTsanStress) {
  AudioStatistic stats;
  std::atomic<bool> done{false};
  const std::vector<int16_t> chunk(kChunkSamples10Ms, 4096);

  std::jthread writer([&]() {
    for (int i = 0; i < 2000; ++i) {
      stats.InputAudio(chunk, 1000 + i * 10);
    }
    done.store(true, std::memory_order_release);
  });

  std::jthread reader([&]() {
    while (!done.load(std::memory_order_acquire)) {
      AudioStatistic snap = stats;
      (void)snap.ToString();
      (void)stats.FrameCount();
      (void)stats.BucketCount(AudioEnergyLevel::kLevel20dBPlus);
    }
  });

  writer.join();
  reader.join();
  EXPECT_EQ(stats.FrameCount(), 2000u);
  EXPECT_EQ(stats.BucketCount(AudioEnergyLevel::kLevel20dBPlus), 2000u);
}

TEST(AudioJitterDspStatsTest, ConfiguredTargetLatencyAdjustsOverrunCeilingSafely) {
  int64_t now_ms = 1000;
  AudioSink sink([&]() { return now_ms; });
  ASSERT_TRUE(sink.Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink.Start();

  // Verify clamping to [0, 200] ms.
  sink.SetTargetLatencyMs(-50);
  EXPECT_EQ(sink.TargetLatencyMs(), 0);
  sink.SetTargetLatencyMs(999);
  EXPECT_EQ(sink.TargetLatencyMs(), 200);
  sink.SetTargetLatencyMs(120);
  EXPECT_EQ(sink.TargetLatencyMs(), 120);

  // Unlock 1000 ms holdoff.
  now_ms = 2000;
  std::vector<std::byte> out(kChunkBytes10Ms);
  (void)sink.PullRenderData(out);
  ASSERT_TRUE(sink.IsHoldoffComplete());

  // With configured 120 ms target latency, a 90 ms burst (9 chunks) must NOT be dropped!
  auto chunk = MakeConstantS16Chunk(6000);
  for (int i = 0; i < 9; ++i) {
    ASSERT_TRUE(sink.OnAudioData(chunk));
  }
  now_ms += 10;
  AudioPullResult pull_120{};
  EXPECT_EQ(sink.PullRenderData(out, &pull_120), kChunkBytes10Ms);
  EXPECT_EQ(pull_120.drop_count, 0u);
  EXPECT_EQ(sink.JitterBuffer().LastTargetMs(), 120);

  // Lowering configured latency back to default 30 ms restores default 40 ms adaptive ceiling.
  sink.SetTargetLatencyMs(30);
  EXPECT_EQ(sink.TargetLatencyMs(), 30);
  now_ms += 10;
  AudioPullResult pull_30{};
  EXPECT_EQ(sink.PullRenderData(out, &pull_30), kChunkBytes10Ms);
  EXPECT_EQ(sink.JitterBuffer().LastTargetMs(), 40);
  EXPECT_GT(pull_30.drop_count, 0u);
}

TEST(AudioJitterDspStatsTest, AudioSinkConcurrentResetVsRtPullAndRxTsan) {
  std::atomic<int64_t> fake_ms{1000};
  AudioSink sink([&]() { return fake_ms.load(std::memory_order_relaxed); });
  ASSERT_TRUE(sink.Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink.Start();

  const auto chunk = MakeConstantS16Chunk(5000);
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> bad_obs{0};

  std::jthread rx_thread([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      fake_ms.fetch_add(10, std::memory_order_relaxed);
      // Push burst chunks to actively exercise the overrun drop loop during concurrent Reset().
      for (int i = 0; i < 6; ++i) {
        (void)sink.OnAudioData(chunk);
      }
      std::this_thread::yield();
    }
  });

  std::jthread rt_thread([&]() {
    std::vector<std::byte> out(kChunkBytes10Ms);
    while (!stop.load(std::memory_order_acquire)) {
      (void)sink.PullRenderData(out);
    }
  });

  std::jthread observer_thread([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      const size_t readable = sink.JitterBuffer().ReadableBytes();
      const AudioJitterBufferStats st = sink.JitterStats();
      if (readable > AudioJitterBufferSimple::kRingCapacityBytes || st.buffered_ms > 6000u) {
        bad_obs.fetch_add(1u, std::memory_order_relaxed);
      }
    }
  });

  for (int i = 0; i < 60; ++i) {
    fake_ms.fetch_add(1100, std::memory_order_relaxed);
    std::this_thread::yield();
    sink.Reset();
    sink.Start();
  }

  stop.store(true, std::memory_order_release);
  rx_thread.join();
  rt_thread.join();
  observer_thread.join();
  EXPECT_EQ(bad_obs.load(std::memory_order_relaxed), 0u);
}

TEST(AudioJitterDspStatsTest, JitterBufferBoundsFadeAlignmentAndLargePullFloor) {
  AudioJitterBufferSimple jb;
  const auto valid_codec = DefaultPcmCodecConfig();

  // Reject unbounded channels (OOM DoS), invalid rates, depths, and int32-truncating ms values.
  AudioJitterBufferConfig bad = {100, valid_codec};
  bad.codec.channels = 0;
  EXPECT_FALSE(jb.Init(bad));
  bad.codec.channels = 9;
  EXPECT_FALSE(jb.Init(bad));
  bad.codec.channels = 1000000;
  EXPECT_FALSE(jb.Init(bad));

  bad = {100, valid_codec};
  bad.codec.sample_rate = 7999;
  EXPECT_FALSE(jb.Init(bad));
  bad.codec.sample_rate = 384001;
  EXPECT_FALSE(jb.Init(bad));
  bad.codec.sample_rate = 0xFFFFFFFFu;
  EXPECT_FALSE(jb.Init(bad));

  bad = {100, valid_codec};
  bad.codec.sample_depth = 12;
  EXPECT_FALSE(jb.Init(bad));

  bad = {0, valid_codec};
  EXPECT_FALSE(jb.Init(bad));
  bad = {10001, valid_codec};
  EXPECT_FALSE(jb.Init(bad));
  bad = {0xFFFFFFFFu, valid_codec};
  EXPECT_FALSE(jb.Init(bad));

  // Valid init: verify CanApplyFade requires whole stereo frame alignment (4 B, not 2 B).
  int64_t now_ms = 1000;
  AudioJitterBufferSimple jb_ok([&]() { return now_ms; });
  ASSERT_TRUE(jb_ok.Init({100, valid_codec}));
  EXPECT_FALSE(jb_ok.CanApplyFade(6u));  // 3 samples = 1.5 stereo frames!
  EXPECT_TRUE(jb_ok.CanApplyFade(8u));   // 4 samples = 2 stereo frames.

  // Verify direct caller pulling out.size() > MsToBufferSize(40ms) does not drop into underrun.
  auto chunk = MakeConstantS16Chunk(7000);
  for (int i = 0; i < 6; ++i) {  // 60 ms buffered > 40 ms adaptive target.
    ASSERT_TRUE(jb_ok.InsertPacketAt(chunk, now_ms + i * 10));
  }
  std::vector<std::byte> large_pull(kChunkBytes10Ms * 6u);  // 60 ms pull.
  const AudioPullResult res = jb_ok.PullAudioDataAt(large_pull, now_ms + 60);
  EXPECT_EQ(res.drop_count, 0u);
  EXPECT_NE(res.fade_status, AudioFadeStatus::kMute);
}

TEST(AudioJitterDspStatsTest, AudioDspNanInfSanitization) {
  const float nan_f = std::numeric_limits<float>::quiet_NaN();
  const float inf_f = std::numeric_limits<float>::infinity();
  const double nan_d = std::numeric_limits<double>::quiet_NaN();
  const double inf_d = std::numeric_limits<double>::infinity();

  std::vector<float> takeover(32, 1.0F);
  EXPECT_TRUE(AudioDsp::BuildProgressiveSlopeMuteTakeover(nan_f, 0.1F, takeover));
  for (float v : takeover) {
    EXPECT_TRUE(std::isfinite(v));
  }
  EXPECT_TRUE(AudioDsp::BuildProgressiveSlopeMuteTakeover(0.5F, inf_f, takeover));
  for (float v : takeover) {
    EXPECT_TRUE(std::isfinite(v));
  }

  const std::vector<float> dirty_in = {nan_f, 0.5F, inf_f, -inf_f, -0.5F, 0.25F};
  std::vector<float> out(dirty_in.size(), 1.0F);
  for (double cutoff : {nan_d, inf_d, -10.0, 50.0, 8000.0}) {
    EXPECT_TRUE(AudioDsp::ApplyOnePoleLowpass(dirty_in, 48000, cutoff, out));
    for (float v : out) {
      EXPECT_TRUE(std::isfinite(v));
      EXPECT_GE(v, -1.0F);
      EXPECT_LE(v, 1.0F);
    }
    EXPECT_TRUE(AudioDsp::ApplyOnePoleHighpass(dirty_in, 48000, cutoff, out));
    for (float v : out) {
      EXPECT_TRUE(std::isfinite(v));
      EXPECT_GE(v, -1.0F);
      EXPECT_LE(v, 1.0F);
    }
  }
}

TEST(AudioJitterDspStatsTest, AudioDspTrigRecurrenceAndOnePoleAvx2PrecisionVsReference) {
  // 1. Verify Chebyshev trig fade-in & crossfade match exact std::cos reference within <= 1 LSB.
  const std::vector<int32_t> frame_counts = {1, 2, 3, 4, 5, 17, 480, 960, 2048};
  for (int32_t frames : frame_counts) {
    for (int32_t ch : {1, 2, 4}) {
      const size_t total = static_cast<size_t>(frames) * static_cast<size_t>(ch);
      std::vector<int16_t> prev(total);
      std::vector<int16_t> curr(total);
      for (size_t i = 0; i < total; ++i) {
        prev[i] = static_cast<int16_t>(26000.0 * std::sin(static_cast<double>(i) * 0.09));
        curr[i] = static_cast<int16_t>(24000.0 * std::cos(static_cast<double>(i) * 0.07));
      }

      std::vector<int16_t> fade_out(total);
      ASSERT_TRUE(AudioDsp::ApplyTrigWindowFadeIn(curr, static_cast<int32_t>(total), fade_out));
      for (size_t i = 0; i < total; ++i) {
        const double w =
            (total == 1u)
                ? 1.0
                : 0.5 - 0.5 * std::cos(std::numbers::pi * static_cast<double>(i) /
                                       static_cast<double>(total - 1u));
        const int16_t ref = FloatToS16(S16ToFloat(curr[i]) * static_cast<float>(w));
        ASSERT_NEAR(fade_out[i], ref, 1) << "fade-in frames=" << frames << " ch=" << ch;
      }

      std::vector<int16_t> xf_out(total);
      ASSERT_TRUE(
          AudioDsp::CrossfadePrefixTrigWindowForLossPacket(prev, curr, frames, ch, xf_out));
      for (int32_t f = 0; f < frames; ++f) {
        const double w =
            (frames == 1)
                ? 1.0
                : 0.5 - 0.5 * std::cos(std::numbers::pi * static_cast<double>(f) /
                                       static_cast<double>(frames - 1));
        for (int32_t c = 0; c < ch; ++c) {
          const size_t idx = static_cast<size_t>(f) * static_cast<size_t>(ch) +
                             static_cast<size_t>(c);
          const float mixed = S16ToFloat(prev[idx]) * static_cast<float>(1.0 - w) +
                              S16ToFloat(curr[idx]) * static_cast<float>(w);
          const int16_t ref = FloatToS16(mixed);
          ASSERT_NEAR(xf_out[idx], ref, 1) << "crossfade frames=" << frames << " ch=" << ch;
        }
      }
    }
  }

  // 2. Verify AVX2 1-pole LPF/HPF (both out-of-place and in-place) match double scalar <= 1e-5.
  for (size_t n : {size_t{2}, size_t{15}, size_t{16}, size_t{17}, size_t{960}, size_t{2400}}) {
    std::vector<float> sig(n);
    for (size_t i = 0; i < n; ++i) {
      sig[i] = 0.65F * std::sin(static_cast<float>(i) * 0.11F) +
               0.25F * std::cos(static_cast<float>(i) * 0.43F);
    }

    for (double fc : {50.0, 120.0, 8000.0}) {
      const double dt = 1.0 / 48000.0;
      const double rc = 1.0 / (2.0 * std::numbers::pi * fc);
      const double lp_a = dt / (dt + rc);
      const double hp_a = rc / (dt + rc);

      std::vector<float> lp_ref(n);
      std::vector<float> hp_ref(n);
      double lp_y = static_cast<double>(sig[0]);
      lp_ref[0] = sig[0];
      double hp_y = static_cast<double>(sig[0]);
      double hp_x = static_cast<double>(sig[0]);
      hp_ref[0] = sig[0];
      for (size_t i = 1; i < n; ++i) {
        const double x = static_cast<double>(sig[i]);
        lp_y = lp_y + lp_a * (x - lp_y);
        lp_ref[i] = std::clamp(static_cast<float>(lp_y), -1.0F, 1.0F);
        hp_y = hp_a * (hp_y + x - hp_x);
        hp_x = x;
        hp_ref[i] = std::clamp(static_cast<float>(hp_y), -1.0F, 1.0F);
      }

      std::vector<float> lp_out(n);
      std::vector<float> lp_inplace = sig;
      ASSERT_TRUE(AudioDsp::ApplyOnePoleLowpass(sig, 48000, fc, lp_out));
      ASSERT_TRUE(AudioDsp::ApplyOnePoleLowpass(lp_inplace, 48000, fc, lp_inplace));

      std::vector<float> hp_out(n);
      std::vector<float> hp_inplace = sig;
      ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(sig, 48000, fc, hp_out));
      ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(hp_inplace, 48000, fc, hp_inplace));

      for (size_t i = 0; i < n; ++i) {
        ASSERT_NEAR(lp_out[i], lp_ref[i], 1e-5F) << "LPF oop n=" << n << " fc=" << fc;
        ASSERT_NEAR(lp_inplace[i], lp_ref[i], 1e-5F) << "LPF ip n=" << n << " fc=" << fc;
        ASSERT_NEAR(hp_out[i], hp_ref[i], 1e-5F) << "HPF oop n=" << n << " fc=" << fc;
        ASSERT_NEAR(hp_inplace[i], hp_ref[i], 1e-5F) << "HPF ip n=" << n << " fc=" << fc;
      }
    }
  }
}

TEST(AudioJitterDspStatsTest, PacketJitterEstimatorMonotonicDequeMatchesBruteForce10kRandom) {
  for (int32_t win : {1, 2, 15, 100, 128}) {
    constexpr int32_t kMinJitter = 20;
    PacketJitterEstimator est(win, kMinJitter, 10);

    // Independent brute-force reference oracle implementing exact sliding-window max.
    const size_t cap = static_cast<size_t>(win) + 1u;
    std::vector<int32_t> oracle_ring(cap, kMinJitter);
    size_t oracle_idx = 0;
    size_t oracle_filled = 0;
    int64_t oracle_last_ms = 0;
    bool oracle_has_last = false;
    uint64_t oracle_pkts = 0;
    int32_t oracle_max = kMinJitter;

    uint64_t rng = uint64_t{0x9E3779B97F4A7C15} ^ static_cast<uint64_t>(win);
    auto next_u32 = [&]() -> uint32_t {
      rng ^= rng >> 12u;
      rng ^= rng << 25u;
      rng ^= rng >> 27u;
      return static_cast<uint32_t>((rng * uint64_t{0x2545F4914F6CDD1D}) >> 32u);
    };

    int64_t ts = 10000;
    for (int step = 0; step < 10000; ++step) {
      int64_t delta = 0;
      const uint32_t r = next_u32() % 1000u;
      if (r < 5u) {
        delta = 301 + static_cast<int64_t>(next_u32() % 200u);  // Stall reset.
      } else if (r < 15u) {
        delta = -static_cast<int64_t>(1u + (next_u32() % 10u));  // Backward clock jump.
      } else if (step >= 2000 && step < 2500) {
        delta = 280 - ((step - 2000) % 250);  // Worst-case strictly descending run.
      } else {
        delta = static_cast<int64_t>(next_u32() % 180u);
      }
      ts += delta;

      est.PacketArrivedAt(ts);

      // Advance brute-force oracle identically.
      if (!oracle_has_last) {
        oracle_last_ms = ts;
        oracle_has_last = true;
        ++oracle_pkts;
      } else {
        const int64_t d = ts - oracle_last_ms;
        oracle_last_ms = ts;
        if (d >= 0) {
          if (d >= PacketJitterEstimator::kStallResetThresholdMs) {
            std::fill(oracle_ring.begin(), oracle_ring.end(), kMinJitter);
            oracle_idx = 0;
            oracle_filled = 0;
            oracle_max = kMinJitter;
            oracle_last_ms = ts;
            oracle_has_last = true;
            oracle_pkts = 1;
          } else {
            ++oracle_pkts;
            if (!(d >= PacketJitterEstimator::kWarmupSpikeThresholdMs &&
                  oracle_pkts <= PacketJitterEstimator::kWarmupMaxPacketCount)) {
              const int32_t sample = std::max<int32_t>(static_cast<int32_t>(d), kMinJitter);
              oracle_ring[oracle_idx] = sample;
              oracle_idx = (oracle_idx + 1u) % cap;
              if (oracle_filled < cap) {
                ++oracle_filled;
              }
              int32_t best = kMinJitter;
              for (size_t i = 0; i < oracle_filled; ++i) {
                best = std::max(best, oracle_ring[i]);
              }
              oracle_max = best;
            }
          }
        }
      }

      ASSERT_EQ(est.GetJitterMs(), oracle_max) << "win=" << win << " step=" << step;
      ASSERT_EQ(est.PacketCount(), oracle_pkts) << "win=" << win << " step=" << step;
    }
  }
}

TEST(AudioJitterDspStatsTest, AudioDspAvx2MatchesScalarFallbackParity) {
  // 1. Trig Hann crossfade: dispatch path vs exact ARM64/non-x86_64 scalar fallback (<= 1 LSB).
  for (int32_t frames : {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 127, 480}) {
    for (int32_t ch : {1, 2, 4}) {
      const size_t total = static_cast<size_t>(frames) * static_cast<size_t>(ch);
      std::vector<int16_t> prev(total);
      std::vector<int16_t> curr(total);
      for (size_t i = 0; i < total; ++i) {
        prev[i] = static_cast<int16_t>(28000.0 * std::sin(static_cast<double>(i) * 0.13));
        curr[i] = static_cast<int16_t>(25000.0 * std::cos(static_cast<double>(i) * 0.05));
      }
      std::vector<int16_t> dispatched(total);
      std::vector<int16_t> scalar(total);
      ASSERT_TRUE(
          AudioDsp::CrossfadePrefixTrigWindowForLossPacket(prev, curr, frames, ch, dispatched));
      ASSERT_TRUE(detail::CrossfadePrefixTrigScalar(prev, curr, frames, ch, scalar));
      for (size_t i = 0; i < total; ++i) {
        ASSERT_NEAR(dispatched[i], scalar[i], 1)
            << "trig crossfade parity frames=" << frames << " ch=" << ch << " idx=" << i;
      }
    }
  }

  // 2. 1-pole LPF & HPF (OOP + in-place): dispatch path vs scalar fallback (<= 1e-5F).
  for (size_t n : {size_t{1}, size_t{2}, size_t{7}, size_t{8}, size_t{15}, size_t{16}, size_t{17},
                   size_t{31}, size_t{480}, size_t{1025}}) {
    std::vector<float> sig(n);
    for (size_t i = 0; i < n; ++i) {
      sig[i] = 0.7F * std::sin(static_cast<float>(i) * 0.17F) -
               0.2F * std::cos(static_cast<float>(i) * 0.37F);
    }
    if (n >= 4u) {
      sig[2] = std::numeric_limits<float>::quiet_NaN();
      sig[3] = std::numeric_limits<float>::infinity();
    }

    for (double fc : {50.0, 200.0, 8000.0}) {
      std::vector<float> lp_disp(n);
      std::vector<float> lp_disp_ip = sig;
      std::vector<float> lp_scalar(n);
      std::vector<float> lp_scalar_ip = sig;
      ASSERT_TRUE(AudioDsp::ApplyOnePoleLowpass(sig, 48000, fc, lp_disp));
      ASSERT_TRUE(AudioDsp::ApplyOnePoleLowpass(lp_disp_ip, 48000, fc, lp_disp_ip));
      ASSERT_TRUE(detail::ApplyOnePoleLowpassScalar(sig, 48000, fc, lp_scalar));
      ASSERT_TRUE(detail::ApplyOnePoleLowpassScalar(lp_scalar_ip, 48000, fc, lp_scalar_ip));

      std::vector<float> hp_disp(n);
      std::vector<float> hp_disp_ip = sig;
      std::vector<float> hp_scalar(n);
      std::vector<float> hp_scalar_ip = sig;
      ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(sig, 48000, fc, hp_disp));
      ASSERT_TRUE(AudioDsp::ApplyOnePoleHighpass(hp_disp_ip, 48000, fc, hp_disp_ip));
      ASSERT_TRUE(detail::ApplyOnePoleHighpassScalar(sig, 48000, fc, hp_scalar));
      ASSERT_TRUE(detail::ApplyOnePoleHighpassScalar(hp_scalar_ip, 48000, fc, hp_scalar_ip));

      for (size_t i = 0; i < n; ++i) {
        ASSERT_NEAR(lp_disp[i], lp_scalar[i], 1e-5F) << "LPF oop n=" << n << " fc=" << fc;
        ASSERT_NEAR(lp_disp_ip[i], lp_scalar_ip[i], 1e-5F) << "LPF ip n=" << n << " fc=" << fc;
        ASSERT_NEAR(hp_disp[i], hp_scalar[i], 1e-5F) << "HPF oop n=" << n << " fc=" << fc;
        ASSERT_NEAR(hp_disp_ip[i], hp_scalar_ip[i], 1e-5F) << "HPF ip n=" << n << " fc=" << fc;
      }
    }
  }

  // Exercise misaligned 2-byte-offset stereo spans in trig crossfade (__m128i_u UBSan safety).
  std::vector<int16_t> prev_u(65, 10000);
  std::vector<int16_t> curr_u(65, -10000);
  std::vector<int16_t> out_disp_u(65, 0);
  std::vector<int16_t> out_scal_u(64, 0);
  auto prev_sub = std::span<const int16_t>(prev_u).subspan(1u, 64u);
  auto curr_sub = std::span<const int16_t>(curr_u).subspan(1u, 64u);
  auto out_sub = std::span<int16_t>(out_disp_u).subspan(1u, 64u);
  ASSERT_TRUE(
      AudioDsp::CrossfadePrefixTrigWindowForLossPacket(prev_sub, curr_sub, 32, 2, out_sub));
  ASSERT_TRUE(detail::CrossfadePrefixTrigScalar(prev_sub, curr_sub, 32, 2, out_scal_u));
  for (size_t i = 0; i < 64u; ++i) {
    ASSERT_NEAR(out_sub[i], out_scal_u[i], 1);
  }
}

}  // namespace
}  // namespace openpico::media::audio
