#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_ring_buffer.h"
#include "openpico/media/audio/audio_streams.h"
#include "openpico/media/audio/module_info.h"

namespace openpico::media::audio {
namespace {

TEST(AudioRingAndWireTest, ModuleNamePreserved) {
  EXPECT_EQ(ModuleName(), "openpico_media_audio");
}

TEST(AudioRingAndWireTest, FloatS16ConversionsAndEdgeCases) {
  EXPECT_EQ(FloatToS16(0.0F), 0);
  EXPECT_EQ(FloatToS16(1.0F), 32767);
  EXPECT_EQ(FloatToS16(-1.0F), -32767);
  EXPECT_EQ(FloatToS16(2.5F), 32767);
  EXPECT_EQ(FloatToS16(-2.5F), -32767);
  EXPECT_EQ(FloatToS16(std::numeric_limits<float>::quiet_NaN()), 0);
  EXPECT_EQ(FloatToS16(std::numeric_limits<float>::infinity()), 32767);
  EXPECT_EQ(FloatToS16(-std::numeric_limits<float>::infinity()), -32767);

  EXPECT_FLOAT_EQ(S16ToFloat(0), 0.0F);
  EXPECT_FLOAT_EQ(S16ToFloat(std::numeric_limits<int16_t>::min()), -1.0F);
  EXPECT_NEAR(S16ToFloat(16384), 0.5F, 1e-5F);

  std::vector<float> f32 = {-1.0F, -0.5F, 0.0F, 0.5F, 1.0F};
  std::vector<int16_t> s16(f32.size());
  ConvertF32ToS16(f32, s16, 0.5F);
  EXPECT_NEAR(s16[0], -16383, 1);
  EXPECT_EQ(s16[2], 0);
  EXPECT_NEAR(s16[4], 16383, 1);

  std::vector<float> back(f32.size());
  ConvertS16ToF32(s16, back);
  EXPECT_NEAR(back[4], 0.5F, 1e-3F);

  ApplyGainS16(s16, 0.0F);
  for (int16_t v : s16) {
    EXPECT_EQ(v, 0);
  }
}

TEST(AudioRingAndWireTest, SpscRingWraparoundAndDiscard) {
  LockFreeSpscRingBuffer ring(128);
  EXPECT_EQ(ring.Capacity(), 128u);
  EXPECT_TRUE(ring.Empty());
  EXPECT_EQ(ring.WritableBytes(), 128u);

  std::vector<std::byte> in(100);
  for (size_t i = 0; i < in.size(); ++i) {
    in[i] = static_cast<std::byte>(i & 0xFFu);
  }
  EXPECT_EQ(ring.Write(in), 100u);
  EXPECT_EQ(ring.ReadableBytes(), 100u);

  std::vector<std::byte> out(60);
  EXPECT_EQ(ring.Read(out), 60u);
  for (size_t i = 0; i < 60u; ++i) {
    EXPECT_EQ(out[i], static_cast<std::byte>(i));
  }

  // Write across end-of-buffer wraparound boundary.
  std::vector<std::byte> in2(80);
  for (size_t i = 0; i < in2.size(); ++i) {
    in2[i] = static_cast<std::byte>((100u + i) & 0xFFu);
  }
  EXPECT_EQ(ring.Write(in2), 80u);
  EXPECT_EQ(ring.ReadableBytes(), 120u);

  EXPECT_EQ(ring.Discard(40u), 40u);
  EXPECT_EQ(ring.ReadableBytes(), 80u);

  std::vector<std::byte> out2(80);
  EXPECT_EQ(ring.Read(out2), 80u);
  for (size_t i = 0; i < 80u; ++i) {
    EXPECT_EQ(out2[i], static_cast<std::byte>((100u + i) & 0xFFu));
  }
  EXPECT_TRUE(ring.Empty());
}

TEST(AudioRingAndWireTest, SpscRingConcurrentTsanStress) {
  LockFreeSpscRingBuffer ring(4096);
  constexpr uint32_t kTotalSamples = 120000;

  std::atomic<bool> producer_done{false};
  std::vector<int16_t> received;
  received.reserve(kTotalSamples);

  std::jthread producer([&]() {
    std::vector<int16_t> batch(193);  // Prime batch size exercises every wrap alignment.
    uint32_t produced = 0;
    while (produced < kTotalSamples) {
      const size_t n = std::min<size_t>(batch.size(), kTotalSamples - produced);
      for (size_t i = 0; i < n; ++i) {
        batch[i] = static_cast<int16_t>((produced + i) & 0x7FFFu);
      }
      size_t offset = 0;
      while (offset < n) {
        const size_t w = ring.WriteSamples(std::span<const int16_t>(batch.data() + offset,
                                                                    n - offset));
        offset += w;
        if (w == 0) {
          std::this_thread::yield();
        }
      }
      produced += static_cast<uint32_t>(n);
    }
    producer_done.store(true, std::memory_order_release);
  });

  std::jthread consumer([&]() {
    std::vector<int16_t> buf(251);
    while (received.size() < kTotalSamples) {
      const size_t r = ring.ReadSamples(buf);
      if (r > 0) {
        received.insert(received.end(), buf.begin(), buf.begin() + static_cast<ptrdiff_t>(r));
      } else if (!producer_done.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }
  });

  producer.join();
  consumer.join();

  ASSERT_EQ(received.size(), kTotalSamples);
  for (uint32_t i = 0; i < kTotalSamples; ++i) {
    ASSERT_EQ(received[i], static_cast<int16_t>(i & 0x7FFFu)) << "mismatch at sample " << i;
  }
}

TEST(AudioRingAndWireTest, RepacketizerArbitraryQuantaToExact1920Bytes) {
  AudioChunkRepacketizer repacketizer(kChunkBytes10Ms, 32768);
  EXPECT_EQ(repacketizer.ChunkBytes(), 1920u);
  EXPECT_EQ(repacketizer.ChunkSamples(), 960u);

  // Feed PipeWire-like quanta (1024 frames = 2048 samples, 256 frames = 512 samples, etc.).
  const std::vector<size_t> quanta_samples = {2048, 512, 1024, 174, 1042};  // sum = 4800 = 5*960
  std::vector<int16_t> emitted_all;
  size_t emitted_chunks = 0;

  int16_t counter = 0;
  for (size_t q : quanta_samples) {
    std::vector<int16_t> block(q);
    for (size_t i = 0; i < q; ++i) {
      block[i] = counter++;
    }
    EXPECT_EQ(repacketizer.PushS16(block), q);
    emitted_chunks += repacketizer.DrainChunks([&](std::span<const int16_t> chunk) {
      EXPECT_EQ(chunk.size(), kChunkSamples10Ms);
      EXPECT_EQ(chunk.size_bytes(), kChunkBytes10Ms);
      emitted_all.insert(emitted_all.end(), chunk.begin(), chunk.end());
    });
  }

  EXPECT_EQ(emitted_chunks, 5u);
  EXPECT_EQ(repacketizer.QueuedBytes(), 0u);
  ASSERT_EQ(emitted_all.size(), 4800u);
  for (size_t i = 0; i < emitted_all.size(); ++i) {
    EXPECT_EQ(emitted_all[i], static_cast<int16_t>(i));
  }

  // Verify unaligned-offset PushS16Bytes + odd trailing byte truncation (no unaligned UB).
  std::vector<std::byte> raw_buf(kChunkBytes10Ms + 3u, std::byte{0});
  for (size_t i = 0; i < kChunkSamples10Ms; ++i) {
    const auto v = static_cast<int16_t>(i + 10);
    std::memcpy(raw_buf.data() + 1u + i * sizeof(int16_t), &v, sizeof(int16_t));
  }
  const auto unaligned_span = std::span<const std::byte>(raw_buf).subspan(1u, kChunkBytes10Ms + 1u);
  EXPECT_EQ(repacketizer.PushS16Bytes(unaligned_span), kChunkSamples10Ms);
  std::vector<int16_t> out_chunk(kChunkSamples10Ms);
  ASSERT_TRUE(repacketizer.PopChunk(out_chunk));
  EXPECT_EQ(out_chunk[0], 10);
  EXPECT_EQ(out_chunk[kChunkSamples10Ms - 1u], static_cast<int16_t>(kChunkSamples10Ms + 9u));
}

TEST(AudioRingAndWireTest, RenderRepacketizerArbitraryPipeWireQuanta) {
  // Exercises 1024, 512, 256, and 37-frame PipeWire render quanta pulling from a strict
  // 10 ms (480-frame / 960-sample / 1,920 B) AudioSink source with zero false underruns.
  int64_t fake_ms = 1000;
  auto sink = std::make_shared<AudioSink>([&]() { return fake_ms; });
  ASSERT_TRUE(sink->Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink->Start();

  // Unlock 1000 ms startup holdoff and warm up steady state.
  fake_ms = 2000;
  std::vector<std::byte> tmp(kChunkBytes10Ms);
  (void)sink->PullRenderData(tmp);
  ASSERT_TRUE(sink->IsHoldoffComplete());

  // Pre-buffer 3 chunks (30 ms) and continue feeding 1 chunk per 10 ms pull.
  int16_t next_tx_sample = 1;
  auto feed_one_10ms_chunk = [&]() {
    std::vector<int16_t> pkt(kChunkSamples10Ms);
    for (size_t i = 0; i < pkt.size(); ++i) {
      pkt[i] = static_cast<int16_t>(static_cast<uint16_t>(next_tx_sample++) & 0x7FFFu);
    }
    ASSERT_TRUE(sink->OnAudioData(std::as_bytes(std::span<const int16_t>(pkt))));
  };

  // Consume initial fade-in chunk so subsequent pulls are bit-exact steady-state.
  feed_one_10ms_chunk();
  (void)sink->PullRenderData(tmp);
  const int16_t expected_start = next_tx_sample;

  feed_one_10ms_chunk();
  feed_one_10ms_chunk();

  AudioRenderRepacketizer render_repack(kChunkBytes10Ms, 65536);
  const std::vector<size_t> pw_quanta_frames = {1024, 512, 256, 37, 1024, 480, 512};
  std::vector<int16_t> rendered_all;
  size_t source_pull_calls = 0;

  for (size_t frames : pw_quanta_frames) {
    std::vector<int16_t> pw_out(frames * kDefaultChannels, 0);
    (void)render_repack.Pull(pw_out, [&](std::span<int16_t> chunk_10ms) {
      // Every single pull into AudioSink MUST be exact 10 ms (960 samples = 1,920 bytes)!
      EXPECT_EQ(chunk_10ms.size(), kChunkSamples10Ms);
      EXPECT_EQ(chunk_10ms.size_bytes(), kChunkBytes10Ms);
      fake_ms += 10;
      feed_one_10ms_chunk();
      AudioPullResult pull_res{};
      EXPECT_EQ(sink->PullRenderData(std::as_writable_bytes(chunk_10ms), &pull_res),
                kChunkBytes10Ms);
      EXPECT_EQ(pull_res.fade_status, AudioFadeStatus::kNormal);
      EXPECT_EQ(pull_res.drop_count, 0u);
      ++source_pull_calls;
    });
    rendered_all.insert(rendered_all.end(), pw_out.begin(), pw_out.end());
  }

  EXPECT_GT(source_pull_calls, 0u);
  ASSERT_EQ(rendered_all.size(), (1024u + 512u + 256u + 37u + 1024u + 480u + 512u) * 2u);
  for (size_t i = 0; i < rendered_all.size(); ++i) {
    const uint32_t seq = static_cast<uint32_t>(expected_start) + static_cast<uint32_t>(i);
    const auto expected = static_cast<int16_t>(seq & 0x7FFFu);
    ASSERT_EQ(rendered_all[i], expected) << "sample continuity broken at index " << i;
  }
}

TEST(AudioRingAndWireTest, ZeroHeaderWireRoundTripSendAndReceiveStreams) {
  common::AudioStream tx_cfg{};
  ASSERT_TRUE(tx_cfg.SetStreamId("audtx001"));
  tx_cfg.audio_codec_config = DefaultPcmCodecConfig();
  tx_cfg.connection_config.connection_type = common::ConnectionType::kTcp;
  tx_cfg.connection_config.direction = common::Direction::kSend;
  tx_cfg.connection_config.channel = 7;
  tx_cfg.package_config.package_type = common::PackageType::kDynamic;

  // Unsupported package type (RTP) must be rejected (WP-6 §4.2).
  common::AudioStream bad_pkg = tx_cfg;
  bad_pkg.package_config.package_type = common::PackageType::kRtp;
  AudioSendStream send_stream;
  EXPECT_EQ(send_stream.SetLocalParam(bad_pkg), common::errors::engine::kNotSupported);

  ASSERT_TRUE(send_stream.SetLocalParam(tx_cfg).ok());

  // Fake clock starting at t=1000 ms for AudioSink holdoff control.
  int64_t fake_now_ms = 1000;
  auto clock_fn = [&]() { return fake_now_ms; };

  auto sink = std::make_shared<AudioSink>(clock_fn);
  ASSERT_TRUE(sink->Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink->Start();

  AudioReceiveStream recv_stream;
  common::AudioStream rx_cfg = tx_cfg;
  rx_cfg.connection_config.direction = common::Direction::kReceive;
  rx_cfg.package_config.package_type = common::PackageType::kRaw;  // Both kRaw and kDynamic work.
  ASSERT_TRUE(recv_stream.SetLocalParam(rx_cfg).ok());
  recv_stream.AttachSink(sink);

  // Advance past 1000 ms startup holdoff and perform one unlock pull.
  fake_now_ms = 2000;
  std::vector<int16_t> unlock_buf(kChunkSamples10Ms);
  (void)recv_stream.PullRenderedSamples(unlock_buf);
  ASSERT_TRUE(sink->IsHoldoffComplete());

  // Prepare deterministic 10 ms stereo S16LE test chunk (1,920 bytes).
  std::vector<int16_t> tx_pcm(kChunkSamples10Ms);
  for (size_t i = 0; i < tx_pcm.size(); ++i) {
    tx_pcm[i] = static_cast<int16_t>(1000 + static_cast<int32_t>(i % 200) * 10);
  }

  std::vector<std::byte> captured_wire_bytes;
  uint8_t captured_ch = 0;
  send_stream.SetSendCallback([&](uint8_t ch, base::DataBuffer payload) {
    captured_ch = ch;
    captured_wire_bytes = payload.ToVector();
    return recv_stream.OnReceiveMediaData(ch, captured_wire_bytes);
  });

  // Sample-rate mismatch must be rejected.
  EXPECT_FALSE(send_stream.OnCapturedSamples(tx_pcm, 44100));
  EXPECT_EQ(send_stream.SentPacketCount(), 0u);

  // Bypass silently drops without sending.
  send_stream.EnableBypass(true);
  EXPECT_TRUE(send_stream.OnCapturedSamples(tx_pcm, 48000));
  EXPECT_EQ(send_stream.SentPacketCount(), 0u);
  send_stream.EnableBypass(false);

  // Send two chunks so chunk 2 passes through steady-state (after fade-in on chunk 1).
  EXPECT_TRUE(send_stream.OnCapturedSamples(tx_pcm, 48000));
  EXPECT_EQ(captured_ch, 7u);
  // CRITICAL WIRE INVARIANT: 0-byte audio header — exact 1,920 bytes raw PCM!
  ASSERT_EQ(captured_wire_bytes.size(), kChunkBytes10Ms);
  EXPECT_EQ(std::memcmp(captured_wire_bytes.data(), tx_pcm.data(), kChunkBytes10Ms), 0);

  fake_now_ms += 10;
  EXPECT_TRUE(send_stream.OnCapturedSamples(tx_pcm, 48000));

  std::vector<int16_t> rx_chunk1(kChunkSamples10Ms);
  std::vector<int16_t> rx_chunk2(kChunkSamples10Ms);
  AudioPullResult res1{};
  AudioPullResult res2{};
  EXPECT_EQ(recv_stream.PullRenderedSamples(rx_chunk1, &res1), kChunkSamples10Ms);
  EXPECT_EQ(res1.fade_status, AudioFadeStatus::kFadeIn);

  fake_now_ms += 10;
  EXPECT_EQ(recv_stream.PullRenderedSamples(rx_chunk2, &res2), kChunkSamples10Ms);
  EXPECT_EQ(res2.fade_status, AudioFadeStatus::kNormal);
  EXPECT_EQ(rx_chunk2, tx_pcm);

  // Verify micVolume scaling and micMute.
  fake_now_ms += 10;
  EXPECT_TRUE(send_stream.OnCapturedSamples(tx_pcm, 48000));
  recv_stream.SetMicVolume(0.5F);
  std::vector<int16_t> rx_half(kChunkSamples10Ms);
  EXPECT_EQ(recv_stream.PullRenderedSamples(rx_half), kChunkSamples10Ms);
  EXPECT_NEAR(rx_half[0], tx_pcm[0] / 2, 2);

  fake_now_ms += 10;
  EXPECT_TRUE(send_stream.OnCapturedSamples(tx_pcm, 48000));
  recv_stream.SetMicMute(true);
  std::vector<int16_t> rx_muted(kChunkSamples10Ms);
  EXPECT_EQ(recv_stream.PullRenderedSamples(rx_muted), kChunkSamples10Ms);
  for (int16_t s : rx_muted) {
    EXPECT_EQ(s, 0);
  }
}

TEST(AudioRingAndWireTest, LockFreeAudioStreamsConcurrentSendReceiveAndStatsTsan) {
  common::AudioStream tx_cfg{};
  ASSERT_TRUE(tx_cfg.SetStreamId("audtx002"));
  tx_cfg.audio_codec_config = DefaultPcmCodecConfig();
  tx_cfg.connection_config.connection_type = common::ConnectionType::kTcp;
  tx_cfg.connection_config.direction = common::Direction::kSend;
  tx_cfg.connection_config.channel = 9;
  tx_cfg.package_config.package_type = common::PackageType::kDynamic;

  AudioSendStream send_stream;
  ASSERT_TRUE(send_stream.SetLocalParam(tx_cfg).ok());

  std::atomic<int64_t> fake_now_ms{1000};
  auto sink = std::make_shared<AudioSink>(
      [&]() { return fake_now_ms.load(std::memory_order_relaxed); });
  ASSERT_TRUE(sink->Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
  sink->Start();

  AudioReceiveStream recv_stream;
  common::AudioStream rx_cfg = tx_cfg;
  rx_cfg.connection_config.direction = common::Direction::kReceive;
  ASSERT_TRUE(recv_stream.SetLocalParam(rx_cfg).ok());
  recv_stream.AttachSink(sink);

  // Advance past 1000 ms startup holdoff so concurrent RX packets enter the jitter buffer.
  fake_now_ms.store(2000, std::memory_order_relaxed);
  std::vector<int16_t> unlock_buf(kChunkSamples10Ms);
  (void)recv_stream.PullRenderedSamples(unlock_buf);
  ASSERT_TRUE(sink->IsHoldoffComplete());

  // Verify mismatch/failure counters on bad inputs.
  const std::vector<int16_t> pcm(kChunkSamples10Ms, 2000);
  EXPECT_FALSE(send_stream.OnCapturedSamples(pcm, 44100));
  EXPECT_EQ(send_stream.SampleRateMismatchCount(), 1u);
  send_stream.SetSendCallback([](uint8_t, base::DataBuffer) { return false; });
  EXPECT_FALSE(send_stream.OnCapturedSamples(pcm, 48000));
  EXPECT_EQ(send_stream.FailedSendCount(), 1u);
  EXPECT_FALSE(recv_stream.OnReceiveMediaData(42, std::as_bytes(std::span<const int16_t>(pcm))));
  EXPECT_EQ(recv_stream.ChannelMismatchCount(), 1u);

  send_stream.SetSendCallback([&](uint8_t ch, base::DataBuffer payload) {
    (void)recv_stream.OnReceiveMediaData(ch, payload.Span());
    return true;
  });

  std::atomic<bool> done{false};
  std::jthread tx_thread([&]() {
    for (int i = 0; i < 600; ++i) {
      fake_now_ms.fetch_add(10, std::memory_order_relaxed);
      (void)send_stream.OnCapturedSamples(pcm, 48000);
      if ((i % 16) == 0) {
        std::this_thread::yield();
      }
    }
    done.store(true, std::memory_order_release);
  });

  std::jthread rt_pull_thread([&]() {
    std::vector<int16_t> out(kChunkSamples10Ms);
    while (!done.load(std::memory_order_acquire)) {
      (void)recv_stream.PullRenderedSamples(out);
    }
  });

  std::jthread observer_thread([&]() {
    int iter = 0;
    while (!done.load(std::memory_order_acquire)) {
      (void)send_stream.StatsSnapshot().ToString();
      (void)sink->JitterStats();
      (void)sink->InputStats().ToString();
      (void)sink->OutputStats().ToString();
      recv_stream.SetMicVolume((iter++ % 2 == 0) ? 0.5F : 1.0F);
      std::this_thread::yield();
    }
  });

  tx_thread.join();
  rt_pull_thread.join();
  observer_thread.join();
  EXPECT_GT(send_stream.SentPacketCount(), 0u);
  EXPECT_EQ(recv_stream.ReceivedPacketCount(), send_stream.SentPacketCount());
}

TEST(AudioRingAndWireTest, SpscRingObserverReadableBytesNeverUnderflowsTsan) {
  LockFreeSpscRingBuffer ring(1024);
  constexpr uint32_t kTotalSamples = 60000;
  std::atomic<bool> done{false};
  std::atomic<uint64_t> bad_observations{0};

  std::jthread producer([&]() {
    std::vector<int16_t> batch(97, 1234);
    uint32_t sent = 0;
    while (sent < kTotalSamples) {
      const size_t n = std::min<size_t>(batch.size(), kTotalSamples - sent);
      const size_t w = ring.WriteSamples(std::span<const int16_t>(batch.data(), n));
      sent += static_cast<uint32_t>(w);
      if (w == 0) {
        std::this_thread::yield();
      }
    }
    done.store(true, std::memory_order_release);
  });

  std::jthread consumer([&]() {
    std::vector<int16_t> out(113);
    uint32_t got = 0;
    while (got < kTotalSamples) {
      const size_t r = ring.ReadSamples(out);
      got += static_cast<uint32_t>(r);
      if (r == 0) {
        std::this_thread::yield();
      }
    }
  });

  std::jthread observer([&]() {
    while (!done.load(std::memory_order_acquire)) {
      const size_t readable = ring.ReadableBytes();
      const size_t writable = ring.WritableBytes();
      if (readable > ring.Capacity() || writable > ring.Capacity()) {
        bad_observations.fetch_add(1u, std::memory_order_relaxed);
      }
    }
  });

  producer.join();
  consumer.join();
  observer.join();
  EXPECT_EQ(bad_observations.load(std::memory_order_relaxed), 0u);
}

TEST(AudioRingAndWireTest, StreamResetChannelValidationAndNoRtSinkDestructionTsan) {
  // Channel > 255 and invalid PCM params must be rejected consistently across Send & Receive.
  common::AudioStream cfg{};
  ASSERT_TRUE(cfg.SetStreamId("audchk01"));
  cfg.audio_codec_config = DefaultPcmCodecConfig();
  cfg.connection_config.connection_type = common::ConnectionType::kTcp;
  cfg.connection_config.direction = common::Direction::kSend;
  cfg.connection_config.channel = 256;
  cfg.package_config.package_type = common::PackageType::kDynamic;

  AudioSendStream send_stream;
  AudioReceiveStream recv_stream;
  EXPECT_EQ(send_stream.SetLocalParam(cfg), common::errors::engine::kInvalidLocalSessionParam);
  EXPECT_EQ(recv_stream.SetLocalParam(cfg), common::errors::engine::kInvalidLocalSessionParam);

  cfg.connection_config.channel = 9;
  cfg.audio_codec_config.channels = 999999;
  EXPECT_EQ(send_stream.SetLocalParam(cfg), common::errors::engine::kInvalidLocalSessionParam);
  EXPECT_EQ(recv_stream.SetLocalParam(cfg), common::errors::engine::kInvalidLocalSessionParam);

  cfg.audio_codec_config = DefaultPcmCodecConfig();
  ASSERT_TRUE(send_stream.SetLocalParam(cfg).ok());
  cfg.connection_config.direction = common::Direction::kReceive;
  ASSERT_TRUE(recv_stream.SetLocalParam(cfg).ok());

  // Verify AudioSendStream::Reset() racing OnCapturedSamples() NEVER emits on channel 0.
  std::atomic<uint64_t> ch0_leaks{0};
  auto make_cb = [&]() {
    return [&](uint8_t ch, base::DataBuffer) {
      if (ch != 9u) {
        ch0_leaks.fetch_add(1u, std::memory_order_relaxed);
      }
      return true;
    };
  };
  send_stream.SetSendCallback(make_cb());

  std::atomic<bool> stop_send_test{false};
  const std::vector<int16_t> pcm(kChunkSamples10Ms, 1024);
  std::jthread sender_thread([&]() {
    while (!stop_send_test.load(std::memory_order_acquire)) {
      (void)send_stream.OnCapturedSamples(pcm, 48000);
    }
  });
  for (int i = 0; i < 60; ++i) {
    send_stream.Reset();
    ASSERT_TRUE(send_stream.SetLocalParam(cfg).ok());
    send_stream.SetSendCallback(make_cb());
    std::this_thread::yield();
  }
  stop_send_test.store(true, std::memory_order_release);
  sender_thread.join();
  EXPECT_EQ(ch0_leaks.load(std::memory_order_relaxed), 0u);

  // Verify AudioReceiveStream::AttachSink/Reset NEVER executes ~AudioSink() on RT pull thread.
  struct TrackedSinkHolder {
    AudioSink sink;
    std::atomic<std::thread::id>* rt_tid = nullptr;
    std::atomic<uint32_t>* rt_destroy_hits = nullptr;
    TrackedSinkHolder(AudioClockFn clk, std::atomic<std::thread::id>* tid,
                      std::atomic<uint32_t>* hits)
        : sink(std::move(clk)), rt_tid(tid), rt_destroy_hits(hits) {}
    ~TrackedSinkHolder() {
      if (rt_tid != nullptr && std::this_thread::get_id() == rt_tid->load()) {
        rt_destroy_hits->fetch_add(1u, std::memory_order_relaxed);
      }
    }
  };

  std::atomic<std::thread::id> rt_tid{};
  std::atomic<uint32_t> rt_destroy_hits{0};
  std::atomic<bool> stop_rx_test{false};
  std::atomic<int64_t> fake_ms{2000};

  auto make_tracked_sink = [&]() {
    auto holder = std::make_shared<TrackedSinkHolder>(
        [&]() { return fake_ms.load(std::memory_order_relaxed); }, &rt_tid, &rt_destroy_hits);
    std::shared_ptr<AudioSink> sink_ptr(holder, &holder->sink);
    EXPECT_TRUE(sink_ptr->Init(DefaultPcmCodecConfig(), AudioSink::kDefaultMaxDelayMs));
    sink_ptr->Start();
    return sink_ptr;
  };

  recv_stream.AttachSink(make_tracked_sink());

  std::jthread rt_thread([&]() {
    rt_tid.store(std::this_thread::get_id(), std::memory_order_release);
    std::vector<int16_t> out(kChunkSamples10Ms);
    while (!stop_rx_test.load(std::memory_order_acquire)) {
      (void)recv_stream.PullRenderedSamples(out);
    }
  });

  std::jthread net_rx_thread([&]() {
    const auto raw = std::as_bytes(std::span<const int16_t>(pcm));
    while (!stop_rx_test.load(std::memory_order_acquire)) {
      fake_ms.fetch_add(10, std::memory_order_relaxed);
      (void)recv_stream.OnReceiveMediaData(9u, raw);
    }
  });

  for (int i = 0; i < 40; ++i) {
    recv_stream.AttachSink(make_tracked_sink());
    std::this_thread::yield();
    recv_stream.Reset();
    ASSERT_TRUE(recv_stream.SetLocalParam(cfg).ok());
    recv_stream.AttachSink(make_tracked_sink());
  }
  stop_rx_test.store(true, std::memory_order_release);
  rt_thread.join();
  net_rx_thread.join();
  EXPECT_EQ(rt_destroy_hits.load(std::memory_order_relaxed), 0u);
}

TEST(AudioRingAndWireTest, ConvertS16ToF32AndGainNanInfSafety) {
  const std::vector<int16_t> src = {-32768, -1000, 0, 1000, 32767};
  std::vector<float> dst(src.size(), 1.0F);

  for (float bad_gain : {std::numeric_limits<float>::quiet_NaN(),
                         std::numeric_limits<float>::infinity(),
                         -std::numeric_limits<float>::infinity()}) {
    ConvertS16ToF32(src, dst, bad_gain);
    for (float v : dst) {
      EXPECT_TRUE(std::isfinite(v));
      EXPECT_FLOAT_EQ(v, 0.0F);
    }
    std::vector<int16_t> s16_copy = src;
    ApplyGainS16(s16_copy, bad_gain);
    for (int16_t s : s16_copy) {
      EXPECT_EQ(s, 0);
    }
  }
}

TEST(AudioRingAndWireTest, Avx2VsScalarPcmConversionsAndGainBitExactParity) {
  const float qnan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  const float subnorm = std::numeric_limits<float>::denorm_min();
  const std::vector<float> edge_floats = {
      0.0F,     -0.0F,   1.0F,   -1.0F,   0.5F,    -0.5F,   0.99999F, -0.99999F,
      1.5F,     -1.5F,   100.0F, -100.0F, qnan,    -qnan,   inf,      -inf,
      subnorm,  -subnorm, 1e-38F, -1e-38F, 0.1234F, -0.8765F, 0.3333F, -0.6667F,
  };
  const std::vector<size_t> lengths = {0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 960, 963};
  const std::vector<float> f2s_gains = {0.0F, 0.5F, 0.85F, 1.0F, 1.5F, -0.75F, 1e-35F, qnan, inf};
  const std::vector<float> gain_s16_vals = {0.0F, 1e-35F, 0.25F, 0.92F, 1.0F, 1.75F, -0.5F, qnan};

  for (size_t len : lengths) {
    std::vector<float> f_in(len);
    std::vector<int16_t> s_in(len);
    for (size_t i = 0; i < len; ++i) {
      if (i < edge_floats.size()) {
        f_in[i] = edge_floats[i];
      } else {
        f_in[i] = std::sin(static_cast<float>(i) * 0.13F) * 1.35F;
      }
      if (i == 0) {
        s_in[i] = std::numeric_limits<int16_t>::min();
      } else if (i == 1) {
        s_in[i] = std::numeric_limits<int16_t>::max();
      } else {
        const auto v = static_cast<int32_t>(((i * 1973u) % 65535u)) - 32768;
        s_in[i] = static_cast<int16_t>(v);
      }
    }

    for (float g : f2s_gains) {
      std::vector<int16_t> out_simd(len, 111);
      std::vector<int16_t> out_ref(len, 222);
      ConvertF32ToS16(f_in, out_simd, g);
      detail::ConvertF32ToS16Scalar(f_in, out_ref, g);
      ASSERT_EQ(out_simd, out_ref) << "ConvertF32ToS16 mismatch len=" << len << " gain=" << g;

      std::vector<float> f_simd(len, 1.0F);
      std::vector<float> f_ref(len, -1.0F);
      ConvertS16ToF32(s_in, f_simd, g);
      detail::ConvertS16ToF32Scalar(s_in, f_ref, g);
      for (size_t i = 0; i < len; ++i) {
        ASSERT_NEAR(f_simd[i], f_ref[i], 1e-6F)
            << "ConvertS16ToF32 mismatch len=" << len << " gain=" << g << " i=" << i;
      }
    }

    for (float g : gain_s16_vals) {
      std::vector<int16_t> g_simd = s_in;
      std::vector<int16_t> g_ref = s_in;
      ApplyGainS16(g_simd, g);
      detail::ApplyGainS16Scalar(g_ref, g);
      ASSERT_EQ(g_simd, g_ref) << "ApplyGainS16 mismatch len=" << len << " gain=" << g;
    }
  }

  // Exercise misaligned 2-byte/4-byte-offset spans to verify __m256i_u / __m128i_u UBSan safety.
  std::vector<float> f_unaligned(65, 0.25F);
  std::vector<int16_t> s_unaligned(65, 12345);
  std::vector<int16_t> s_ref(64, 0);
  std::vector<float> f_ref(64, 0.0F);
  auto f_sub = std::span<float>(f_unaligned).subspan(1u, 64u);
  auto s_sub = std::span<int16_t>(s_unaligned).subspan(1u, 64u);
  ConvertF32ToS16(f_sub, s_sub, 0.8F);
  detail::ConvertF32ToS16Scalar(f_sub, s_ref, 0.8F);
  EXPECT_TRUE(std::equal(s_sub.begin(), s_sub.end(), s_ref.begin()));
  ConvertS16ToF32(s_sub, f_sub, 0.9F);
  detail::ConvertS16ToF32Scalar(s_sub, f_ref, 0.9F);
  for (size_t i = 0; i < 64u; ++i) {
    EXPECT_NEAR(f_sub[i], f_ref[i], 1e-6F);
  }
  ApplyGainS16(s_sub, 0.5F);
  detail::ApplyGainS16Scalar(s_ref, 0.5F);
  EXPECT_TRUE(std::equal(s_sub.begin(), s_sub.end(), s_ref.begin()));
}

}  // namespace
}  // namespace openpico::media::audio
