#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "openpico/base/framing.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/capture/capture_backend.h"
#include "openpico/common/desktop_frame_ipc.h"
#include "openpico/common/enums.h"
#include "openpico/common/video_frame_extensions.h"
#include "openpico/media/audio/audio_dsp.h"
#include "openpico/media/audio/audio_jitter_buffer.h"
#include "openpico/media/audio/audio_ring_buffer.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_packetizer.h"
#include "openpico/shell/asset_resolver.h"

#include "bitstream_builders.h"

namespace {

using SteadyClock = std::chrono::steady_clock;

struct BenchResult {
  std::string name;
  double mean_us = 0.0;
  double p50_us = 0.0;
  double p95_us = 0.0;
  double throughput_val = 0.0;
  std::string throughput_unit;
};

template <typename Fn>
BenchResult RunTimed(std::string name, size_t warmup, size_t iters, double work_units_per_iter,
                     std::string unit, Fn&& fn) {
  for (size_t i = 0; i < warmup; ++i) {
    fn();
  }
  std::vector<double> samples;
  samples.reserve(iters);
  for (size_t i = 0; i < iters; ++i) {
    const auto t0 = SteadyClock::now();
    fn();
    const auto t1 = SteadyClock::now();
    const double us =
        std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(t1 - t0).count();
    samples.push_back(us);
  }
  std::sort(samples.begin(), samples.end());
  const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
  const double mean = samples.empty() ? 0.0 : (sum / static_cast<double>(samples.size()));
  const double p50 = samples.empty() ? 0.0 : samples[samples.size() / 2U];
  const double p95 = samples.empty() ? 0.0 : samples[(samples.size() * 95U) / 100U];
  const double tp = (mean > 0.0) ? (work_units_per_iter / (mean * 1e-6)) : 0.0;
  return BenchResult{
      .name = std::move(name),
      .mean_us = mean,
      .p50_us = p50,
      .p95_us = p95,
      .throughput_val = tp,
      .throughput_unit = std::move(unit),
  };
}

void PrintResult(const BenchResult& r) {
  std::printf("%-42s | mean=%8.1f us | p50=%8.1f us | p95=%8.1f us | %9.1f %s\n",
              r.name.c_str(), r.mean_us, r.p50_us, r.p95_us, r.throughput_val,
              r.throughput_unit.c_str());
}

std::vector<uint8_t> Make4kTestPattern(uint32_t w, uint32_t h) {
  std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4U);
  for (uint32_t y = 0; y < h; ++y) {
    uint8_t* row = buf.data() + static_cast<size_t>(y) * w * 4U;
    for (uint32_t x = 0; x < w; ++x) {
      row[x * 4U + 0U] = static_cast<uint8_t>((x * 3U + y) & 0xFFU);
      row[x * 4U + 1U] = static_cast<uint8_t>((y * 5U + x) & 0xFFU);
      row[x * 4U + 2U] = static_cast<uint8_t>(((x ^ y) * 7U) & 0xFFU);
      row[x * 4U + 3U] = 0x80U;
    }
  }
  return buf;
}

class BenchTcpObserver final : public openpico::base::ITransportSessionObserver {
 public:
  void OnReceiveData(uint8_t /*channel_id*/, std::vector<std::byte> payload,
                     const openpico::base::NetworkEndpoint& /*remote*/) override {
    recv_bytes.fetch_add(payload.size(), std::memory_order_relaxed);
    recv_frames.fetch_add(1U, std::memory_order_release);
  }
  void OnRecovering(uint32_t /*timeout_ms*/) override {}
  void OnRecovered() override {}
  void OnClosed(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  std::atomic<uint64_t> recv_frames{0};
  std::atomic<uint64_t> recv_bytes{0};
};

class BenchTcpServerObserver final : public openpico::base::ITransportServerObserver {
 public:
  explicit BenchTcpServerObserver(std::shared_ptr<BenchTcpObserver> sess_obs)
      : sess_obs_(std::move(sess_obs)) {}

  void OnSessionAccepted(std::shared_ptr<openpico::base::ITransportSession> session) override {
    session->SetObserver(sess_obs_);
    (void)session->Start();
    std::lock_guard<std::mutex> lock(mu_);
    accepted_ = std::move(session);
  }
  void OnServerError(int32_t /*error_code*/, std::string_view /*reason*/) override {}

  std::shared_ptr<openpico::base::ITransportSession> Accepted() const {
    std::lock_guard<std::mutex> lock(mu_);
    return accepted_;
  }

 private:
  std::shared_ptr<BenchTcpObserver> sess_obs_;
  mutable std::mutex mu_;
  std::shared_ptr<openpico::base::ITransportSession> accepted_;
};

}  // namespace

int main(int argc, char** argv) {
  bool smoke = false;
  bool skip_gpu = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--smoke") smoke = true;
    if (arg == "--no-gpu") skip_gpu = true;
  }

  const uint32_t w = smoke ? 1280U : 3840U;
  const uint32_t h = smoke ? 720U : 2160U;
  const double mpix = static_cast<double>(w) * static_cast<double>(h) / 1e6;
  const double frame_mb = static_cast<double>(w) * static_cast<double>(h) * 4.0 / (1024.0 * 1024.0);
  const size_t img_iters = smoke ? 3U : 25U;

  std::printf("=== OpenPICOConnect Performance Benchmark (%ux%u, mode=%s) ===\n", w, h,
              smoke ? "smoke" : "full");

  const std::vector<uint8_t> src_4k = Make4kTestPattern(w, h);
  std::vector<uint8_t> dst_bgra;

  // 1. Capture Pixel Conversion & Resize
  PrintResult(RunTimed(
      "capture.normalize_bgrx_to_bgra", 2U, img_iters, mpix, "Mpix/s", [&]() {
        (void)openpico::capture::NormalizeRowMajorToBgra(
            src_4k.data(), w, h, w * 4U, openpico::capture::PixelFormat32::kBgrx, &dst_bgra);
      }));

  PrintResult(RunTimed(
      "capture.normalize_rgba_to_bgra", 2U, img_iters, mpix, "Mpix/s", [&]() {
        (void)openpico::capture::NormalizeRowMajorToBgra(
            src_4k.data(), w, h, w * 4U, openpico::capture::PixelFormat32::kRgba, &dst_bgra);
      }));

  const uint32_t rw = smoke ? 960U : 2560U;
  const uint32_t rh = smoke ? 540U : 1440U;
  openpico::capture::BgraResizeScratch resize_scratch{};
  PrintResult(RunTimed(
      "capture.bilinear_resize_bgrx", 2U, img_iters,
      static_cast<double>(rw) * static_cast<double>(rh) / 1e6, "Mpix/s", [&]() {
        (void)openpico::capture::ConvertAndResizeToBgra(
            src_4k.data(), w, h, w * 4U, openpico::capture::PixelFormat32::kBgrx, rw, rh,
            &dst_bgra, &resize_scratch);
      }));

  // 2. Video Color Space Conversion (BGRA -> NV12 & P010)
  std::vector<uint8_t> nv12_y(static_cast<size_t>(w) * h);
  std::vector<uint8_t> nv12_uv(static_cast<size_t>(w) * (h / 2U));
  PrintResult(RunTimed("video.csc_bgra_to_nv12", 2U, img_iters, mpix, "Mpix/s", [&]() {
    openpico::media::video::detail::ConvertBgraToNv12(
        src_4k.data(), w * 4U, w, h, nv12_y.data(), w, nv12_uv.data(), w, true);
  }));

  std::vector<uint8_t> p010_y(static_cast<size_t>(w) * h * 2U);
  std::vector<uint8_t> p010_uv(static_cast<size_t>(w) * (h / 2U) * 2U);
  PrintResult(RunTimed("video.csc_bgra_to_p010", 2U, img_iters, mpix, "Mpix/s", [&]() {
    openpico::media::video::detail::ConvertBgraToP010(
        src_4k.data(), w * 4U, w, h, p010_y.data(), w * 2U, p010_uv.data(), w * 2U, true);
  }));

  // 3. Video Packetizer + Bitstream Parser (100 KB Annex-B IDR frame)
  std::vector<std::byte> synth_bitstream =
      openpico::media::video::detail::BuildHevcVpsSpsPps(w, h, false, true);
  const std::array<std::byte, 6> idr_hdr{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                         std::byte{0x01}, std::byte{0x26}, std::byte{0x01}};
  synth_bitstream.insert(synth_bitstream.end(), idr_hdr.begin(), idr_hdr.end());
  const size_t target_bs = 100U * 1024U;
  while (synth_bitstream.size() < target_bs) {
    synth_bitstream.push_back(static_cast<std::byte>((synth_bitstream.size() * 17U) | 1U));
  }

  openpico::common::VideoFrameExtensionList ext_list;
  auto ts_ext = std::make_unique<openpico::common::VideoFrameExtensionTimeStatics>();
  ts_ext->pose_generated_timestamp_ns = 123456789000LL;
  ts_ext->capture_start_timestamp_ns = 123456000000LL;
  ts_ext->gpu_render_time_ns = 2000000LL;
  ext_list.Set(std::move(ts_ext));
  openpico::common::VideoFrameExtensionCodecInfo ci{};
  ci.start_timestamp_ms = 123457;
  ci.finish_timestamp_ms = 123462;

  const size_t pkt_iters = smoke ? 100U : 2000U;
  volatile size_t sink_size = 0;
  PrintResult(RunTimed(
      "video.packetize_dynamic_ext_100kb", 20U, pkt_iters,
      static_cast<double>(synth_bitstream.size()) / (1024.0 * 1024.0), "MB/s", [&]() {
        auto pkt = openpico::media::video::SerializeVideoPacket(
            openpico::common::PackageType::kDynamicExtension, 42U, synth_bitstream, ext_list, &ci);
        sink_size = pkt.size();
      }));

  PrintResult(RunTimed(
      "video.bitstream_rap_key_vui_100kb", 20U, pkt_iters,
      static_cast<double>(synth_bitstream.size()) / (1024.0 * 1024.0), "MB/s", [&]() {
        const bool rap = openpico::media::video::IsClosedRandomAccessPoint(
            openpico::common::VideoCodecType::kH265, synth_bitstream);
        const bool kf = openpico::media::video::IsKeyFrame(
            openpico::common::VideoCodecType::kH265, synth_bitstream);
        const int32_t fr = openpico::media::video::ParseVideoFullRange(
            openpico::common::VideoCodecType::kH265, synth_bitstream);
        sink_size = static_cast<size_t>(rap) + static_cast<size_t>(kf) + static_cast<size_t>(fr);
      }));

  // 4. TCP3 Framing Parser (64 KB packets, 100 packets per batch)
  {
    std::vector<std::byte> payload(1400U, std::byte{0x5A});
    std::vector<std::byte> single_frame;
    openpico::base::FramingMode mode{.enable_packet = true, .enable_channel = true};
    (void)openpico::base::EncodeFrame(mode, 7U, payload, single_frame);
    std::vector<std::byte> batch;
    const size_t frames_in_batch = 64U;
    batch.reserve(single_frame.size() * frames_in_batch);
    for (size_t i = 0; i < frames_in_batch; ++i) {
      batch.insert(batch.end(), single_frame.begin(), single_frame.end());
    }
    openpico::base::PacketParser parser(mode, 128U * 1024U);
    const size_t feed_iters = smoke ? 100U : 2000U;
    PrintResult(RunTimed(
        "base.packet_parser_feed_64x1400b", 20U, feed_iters,
        static_cast<double>(batch.size()) / (1024.0 * 1024.0), "MB/s", [&]() {
          size_t count = 0;
          (void)parser.Feed(batch, [&](uint8_t, std::span<const std::byte> sp) {
            count += sp.size();
          });
          sink_size = count;
        }));
  }

  // 5. TCP3 Loopback Burst Throughput (500 x 16 KB frames per iter)
  {
    auto tq = std::make_shared<openpico::base::TaskQueue>("bench-tcp3", 2U);
    tq->Start();
    openpico::base::TransportServerConfig scfg{};
    scfg.local_addr = {.host = "127.0.0.1", .port = 0U};
    scfg.session_framing = {.enable_packet = true, .enable_channel = true};
    auto recv_obs = std::make_shared<BenchTcpObserver>();
    auto srv_obs = std::make_shared<BenchTcpServerObserver>(recv_obs);
    auto server = std::make_shared<openpico::base::TransportServerTcp3>(scfg, tq);
    (void)server->Start(srv_obs);
    const auto bound = server->BoundEndpoint();

    openpico::base::TransportClientConfig ccfg{};
    ccfg.remote_addr = bound;
    ccfg.framing = scfg.session_framing;
    auto client = std::make_shared<openpico::base::TransportClientTcp3>(ccfg, tq);
    auto cli_obs = std::make_shared<BenchTcpObserver>();
    client->SetObserver(cli_obs);
    (void)client->Start();

    for (int wait = 0; wait < 200 && !srv_obs->Accepted(); ++wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const size_t burst_frames = smoke ? 50U : 400U;
    const size_t frame_bytes = 16U * 1024U;
    const std::vector<std::byte> payload(frame_bytes, std::byte{0x3C});
    const double burst_mb =
        static_cast<double>(burst_frames * frame_bytes) / (1024.0 * 1024.0);
    openpico::base::TransportMediaMetadata meta{};
    meta.media_type = 2U;

    PrintResult(RunTimed(
        "base.tcp3_loopback_burst_16kb", 1U, smoke ? 2U : 10U, burst_mb, "MB/s", [&]() {
          const uint64_t target = recv_obs->recv_frames.load(std::memory_order_acquire) +
                                  burst_frames;
          for (size_t i = 0; i < burst_frames; ++i) {
            std::vector<std::byte> copy = payload;
            while (!client->SendData(3U, std::move(copy), meta)) {
              copy = payload;
              std::this_thread::yield();
            }
          }
          while (recv_obs->recv_frames.load(std::memory_order_acquire) < target) {
            std::this_thread::yield();
          }
        }));

    client->Close();
    if (auto acc = srv_obs->Accepted()) acc->Close();
    server->Stop();
    tq->Stop();
  }

  // 6. Audio DSP & Format Conversion (48 kHz stereo 10 ms = 960 samples)
  {
    constexpr size_t kSamples = 960U;
    std::vector<float> f32_in(kSamples);
    std::vector<int16_t> s16_buf(kSamples);
    std::vector<int16_t> s16_prev(kSamples);
    std::vector<int16_t> s16_out(kSamples);
    std::vector<float> f32_out(kSamples);
    for (size_t i = 0; i < kSamples; ++i) {
      f32_in[i] = std::sin(static_cast<float>(i) * 0.07F) * 0.8F;
      s16_prev[i] = static_cast<int16_t>(f32_in[i] * 28000.0F);
      s16_buf[i] = static_cast<int16_t>(std::cos(static_cast<float>(i) * 0.05F) * 26000.0F);
    }

    const size_t aud_iters = smoke ? 200U : 10000U;
    PrintResult(RunTimed("audio.convert_f32_to_s16_10ms", 100U, aud_iters,
                         static_cast<double>(kSamples) / 1e6, "Msamp/s", [&]() {
                           openpico::media::audio::ConvertF32ToS16(f32_in, s16_out, 0.85F);
                         }));

    PrintResult(RunTimed("audio.apply_gain_s16_10ms", 100U, aud_iters,
                         static_cast<double>(kSamples) / 1e6, "Msamp/s", [&]() {
                           openpico::media::audio::ApplyGainS16(s16_out, 0.92F);
                         }));

    PrintResult(RunTimed("audio.trig_crossfade_480f_stereo", 100U, aud_iters,
                         static_cast<double>(kSamples) / 1e6, "Msamp/s", [&]() {
                           (void)openpico::media::audio::AudioDsp::
                               CrossfadePrefixTrigWindowForLossPacket(
                                   s16_prev, s16_buf, 480, 2, s16_out);
                         }));

    PrintResult(RunTimed("audio.one_pole_lp_hp_960s", 100U, aud_iters,
                         static_cast<double>(kSamples) / 1e6, "Msamp/s", [&]() {
                           (void)openpico::media::audio::AudioDsp::ApplyOnePoleHighpass(
                               f32_in, 48000, 120.0, f32_out);
                           (void)openpico::media::audio::AudioDsp::ApplyOnePoleLowpass(
                               f32_out, 48000, 8000.0, f32_out);
                         }));

    openpico::media::audio::PacketJitterEstimator est(100, 20, 10);
    const size_t jit_iters = smoke ? 100U : 2000U;
    int64_t ts_acc = 0;
    PrintResult(RunTimed("audio.jitter_est_200pkts", 20U, jit_iters, 200.0 / 1e3, "Kpkt/s", [&]() {
      for (int k = 0; k < 200; ++k) {
        ts_acc += 10 + ((k * 37) % 19);
        est.PacketArrivedAt(ts_acc);
      }
      sink_size = static_cast<size_t>(est.GetJitterMs());
    }));
  }

  // 7. DesktopFrameIpc 4K Shm Round-Trip
  {
    const std::string sock = "/tmp/openpico_bench_frames_" + std::to_string(::getpid()) + ".sock";
    openpico::common::DesktopFrameIpcServer srv(sock);
    std::atomic<uint64_t> rx_cnt{0};
    (void)srv.Start([&](const openpico::common::ReceivedDesktopFrame& f) {
      sink_size = f.bgra_view.size();
      rx_cnt.fetch_add(1U, std::memory_order_release);
    });
    openpico::common::DesktopFrameIpcClientConfig cfg{};
    cfg.socket_path = sock;
    openpico::common::DesktopFrameIpcClient cli(cfg);
    (void)cli.Connect();

    uint64_t fidx = 1U;
    PrintResult(RunTimed("common.frame_ipc_shm_4k_roundtrip", 2U, img_iters, frame_mb, "MB/s",
                         [&]() {
                           const uint64_t target = rx_cnt.load(std::memory_order_acquire) + 1U;
                           (void)cli.SubmitBgraFrame(1U, fidx * 11U, fidx, w, h, w * 4U, src_4k);
                           ++fidx;
                           while (rx_cnt.load(std::memory_order_acquire) < target) {
                             std::this_thread::yield();
                           }
                         }));
    cli.Disconnect();
    srv.Stop();
  }

  // 8. Desktop Shell AssetResolver LoadUri
  {
    const auto tmp_dir =
        std::filesystem::temp_directory_path() /
        ("openpico_bench_assets_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    const std::string html(32U * 1024U, 'A');
    {
      std::ofstream ofs(tmp_dir / "index.html", std::ios::binary);
      ofs.write(html.data(), static_cast<std::streamsize>(html.size()));
    }
    openpico::shell::AssetResolver resolver(tmp_dir);
    const size_t asset_iters = smoke ? 50U : 1000U;
    PrintResult(RunTimed(
        "shell.asset_resolver_load_32kb", 10U, asset_iters,
        static_cast<double>(html.size()) / (1024.0 * 1024.0), "MB/s", [&]() {
          auto res = resolver.LoadUri("openpico://app/index.html");
          if (res) sink_size = res->bytes.size();
        }));
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
  }

  // 9. Live GPU NVENC 4K HEVC Encode (auto-skipped if no NVIDIA GPU)
  if (!skip_gpu) {
    auto enc = openpico::media::video::CreateNvencEncoder();
    openpico::media::video::VideoEncoderParams params{};
    params.codec = openpico::common::VideoCodecType::kH265;
    params.width = w;
    params.height = h;
    params.fps = 90U;
    params.target_kbps = 50000U;
    params.max_kbps = 60000U;
    params.gop_frames = 300U;
    params.full_range = true;
    params.allow_software_fallback = false;
    if (enc && enc->Initialize(params).ok()) {
      openpico::media::video::RawVideoSurface surf{};
      surf.storage = openpico::media::video::RawVideoSurface::Storage::kCpuBgra;
      surf.width = w;
      surf.height = h;
      surf.plane_data[0] = src_4k.data();
      surf.stride[0] = w * 4U;
      uint32_t fi = 0U;
      const size_t gpu_iters = smoke ? 5U : 40U;
      PrintResult(RunTimed("gpu.nvenc_hevc_bgra_encode", 5U, gpu_iters, 1.0, "fps", [&]() {
        surf.frame_index = fi++;
        surf.timestamp_ns = static_cast<int64_t>(fi) * 11111111LL;
        auto out = enc->Encode(surf, false);
        if (out) sink_size = out->bitstream.size();
      }));
      enc->Shutdown();
    } else {
      std::printf("%-42s | SKIPPED (no live NVENC GPU available)\n", "gpu.nvenc_hevc_bgra_encode");
    }
  }

  (void)sink_size;
  return 0;
}
