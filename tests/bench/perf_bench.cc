#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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
#include "openpico/media/video/hdr_color_convert.h"
#include "openpico/media/video/video_encoder.h"
#include "openpico/media/video/video_packetizer.h"
#include "openpico/shell/asset_resolver.h"
#include "openpico/vr/dp_vr_packing.h"
#include "openpico/vr/eye_tracking_processor.h"
#include "openpico/vr/hand_gesture_engine.h"
#include "openpico/vr/one_euro_filter.h"
#include "openpico/vr/vrcft_osc_server.h"

#include "bitstream_builders.h"

namespace {

using SteadyClock = std::chrono::steady_clock;

template <typename T>
inline void DoNotOptimize(const T& value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  asm volatile("" : : "r,m"(value) : "memory");
#else
  volatile const T* sink = &value;
  (void)sink;
#endif
}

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
                     std::string unit, Fn&& fn, size_t inner_batch = 1U) {
  const size_t batch = std::max<size_t>(1U, inner_batch);
  for (size_t i = 0; i < warmup; ++i) {
    for (size_t b = 0; b < batch; ++b) {
      fn();
    }
  }
  std::vector<double> samples;
  samples.reserve(iters);
  for (size_t i = 0; i < iters; ++i) {
    const auto t0 = SteadyClock::now();
    for (size_t b = 0; b < batch; ++b) {
      fn();
    }
    const auto t1 = SteadyClock::now();
    const double us =
        std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(t1 - t0).count() /
        static_cast<double>(batch);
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
  std::printf("%-42s | mean=%8.2f us | p50=%8.2f us | p95=%8.2f us | %10.1f %s\n",
              r.name.c_str(), r.mean_us, r.p50_us, r.p95_us, r.throughput_val,
              r.throughput_unit.c_str());
}

uint16_t FloatToHalfBits(float value) noexcept {
  const uint32_t bits = std::bit_cast<uint32_t>(value);
  const uint32_t sign = (bits >> 16U) & 0x8000U;
  const int32_t exp = static_cast<int32_t>((bits >> 23U) & 0xFFU) - 127 + 15;
  const uint32_t frac = bits & 0x007FFFFFU;
  if (exp <= 0) {
    return static_cast<uint16_t>(sign);
  }
  if (exp >= 31) {
    return static_cast<uint16_t>(sign | 0x7BFFU);
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10U) | (frac >> 13U));
}

std::vector<uint8_t> MakeAbgr2101010Pattern(uint32_t w, uint32_t h) {
  std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4U);
  auto* pixels = reinterpret_cast<uint32_t*>(buf.data());
  for (uint32_t y = 0U; y < h; ++y) {
    uint32_t* row = pixels + static_cast<size_t>(y) * w;
    for (uint32_t x = 0U; x < w; ++x) {
      const uint32_t r = (x * 5U + y * 3U) & 0x3FFU;
      const uint32_t g = (y * 7U + x * 2U) & 0x3FFU;
      const uint32_t b = ((x ^ y) * 11U) & 0x3FFU;
      row[x] = r | (g << 10U) | (b << 20U) | (3U << 30U);
    }
  }
  return buf;
}

std::vector<uint8_t> MakeRgba16FPattern(uint32_t w, uint32_t h) {
  std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 8U);
  auto* halves = reinterpret_cast<uint16_t*>(buf.data());
  const uint16_t one_half = FloatToHalfBits(1.0F);
  for (uint32_t y = 0U; y < h; ++y) {
    uint16_t* row = halves + static_cast<size_t>(y) * w * 4U;
    for (uint32_t x = 0U; x < w; ++x) {
      const float r = static_cast<float>((x * 7U + y * 3U) % 512U) * (12.0F / 511.0F);
      const float g = static_cast<float>((y * 5U + x * 2U) % 512U) * (8.0F / 511.0F);
      const float b = static_cast<float>(((x ^ y) * 9U) % 512U) * (6.0F / 511.0F);
      row[x * 4U + 0U] = FloatToHalfBits(r);
      row[x * 4U + 1U] = FloatToHalfBits(g);
      row[x * 4U + 2U] = FloatToHalfBits(b);
      row[x * 4U + 3U] = one_half;
    }
  }
  return buf;
}

uint64_t SamplePlaneChecksum(const std::vector<uint8_t>& y_plane,
                             const std::vector<uint8_t>& uv_plane) noexcept {
  uint64_t acc = 0ULL;
  for (size_t i = 0U; i < y_plane.size(); i += 257U) {
    acc = (acc * 1315423911ULL) ^ static_cast<uint64_t>(y_plane[i]);
  }
  for (size_t i = 0U; i < uv_plane.size(); i += 131U) {
    acc = (acc * 2654435761ULL) ^ static_cast<uint64_t>(uv_plane[i]);
  }
  return acc;
}

ps_rpc::HandJointLocations MakeRealistic31BoneHand(int64_t ts_ns, uint32_t frame_idx) {
  ps_rpc::HandJointLocations hand;
  hand.set_side_type(ps_rpc::SideType::kSideRight);
  hand.set_timestamp_ns(ts_ns);
  hand.set_is_active(true);

  const float phase = static_cast<float>(frame_idx) * 0.05F;
  const float s = std::sin(phase);
  const float c = std::cos(phase);
  const float base_x = 0.18F + 0.015F * s;
  const float base_y = 1.22F + 0.010F * c;
  const float base_z = -0.35F + 0.008F * s;
  const float half_yaw = 0.20F * s;
  const float qy = std::sin(half_yaw);
  const float qw = std::cos(half_yaw);

  const size_t joint_count = static_cast<size_t>(openpico::vr::HandJointIndex::kPicoJointCount);
  hand.mutable_joint_locations()->Reserve(static_cast<int>(joint_count));
  for (size_t i = 0U; i < joint_count; ++i) {
    auto* j = hand.add_joint_locations();
    j->set_location_flags(openpico::vr::kJointPoseValidMask);
    const float fi = static_cast<float>(i);
    j->mutable_pose()->mutable_position()->set_x(base_x + fi * 0.004F);
    j->mutable_pose()->mutable_position()->set_y(base_y + (fi * 0.003F) * c);
    j->mutable_pose()->mutable_position()->set_z(base_z - fi * 0.005F);
    j->mutable_pose()->mutable_orientation()->set_x(0.0F);
    j->mutable_pose()->mutable_orientation()->set_y(qy);
    j->mutable_pose()->mutable_orientation()->set_z(0.0F);
    j->mutable_pose()->mutable_orientation()->set_w(qw);
    j->set_radius(0.009F + fi * 0.0002F);
  }

  auto* aim = hand.mutable_aim_state();
  aim->set_status(openpico::vr::kHandAimComputedBit | openpico::vr::kHandAimValidBit);
  aim->mutable_aim_pose()->mutable_position()->set_x(base_x);
  aim->mutable_aim_pose()->mutable_position()->set_y(base_y);
  aim->mutable_aim_pose()->mutable_position()->set_z(base_z);
  aim->mutable_aim_pose()->mutable_orientation()->set_y(qy);
  aim->mutable_aim_pose()->mutable_orientation()->set_w(qw);
  aim->set_pinch_strength_index(0.5F + 0.45F * s);
  aim->set_click_strength(0.5F + 0.45F * s);

  auto* grasp = hand.mutable_interaction_state()->mutable_grasp();
  grasp->set_active(true);
  grasp->set_ready(true);
  grasp->set_value(0.5F + 0.4F * c);
  return hand;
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

  uint64_t vr_hdr_checksum = 0ULL;

  // 10. HDR10 10-bit Packed ABGR2101010 -> P010 (AVX2 vs Scalar at 4K 3840x2160)
  {
    const uint32_t hw = smoke ? 1280U : 3840U;
    const uint32_t hh = smoke ? 720U : 2160U;
    const double h_mpix = static_cast<double>(hw) * static_cast<double>(hh) / 1e6;
    const size_t hdr_iters = smoke ? 2U : 25U;
    const std::vector<uint8_t> src_abgr10 = MakeAbgr2101010Pattern(hw, hh);
    std::vector<uint8_t> y_avx2(static_cast<size_t>(hw) * hh * 2U);
    std::vector<uint8_t> uv_avx2(static_cast<size_t>(hw) * (hh / 2U) * 2U);
    std::vector<uint8_t> y_scalar(y_avx2.size());
    std::vector<uint8_t> uv_scalar(uv_avx2.size());

    const BenchResult r_avx2 = RunTimed(
        "hdr.abgr2101010_to_p010_avx2", 2U, hdr_iters, h_mpix, "MPix/s", [&]() {
          openpico::media::video::ConvertAbgr2101010ToP010(
              src_abgr10.data(), hw, hh, hw * 4U, y_avx2.data(), hw * 2U, uv_avx2.data(), hw * 2U,
              true, true);
          DoNotOptimize(y_avx2.data());
          DoNotOptimize(uv_avx2.data());
        });
    const BenchResult r_scalar = RunTimed(
        "hdr.abgr2101010_to_p010_scalar", 1U, hdr_iters, h_mpix, "MPix/s", [&]() {
          openpico::media::video::ConvertAbgr2101010ToP010Scalar(
              src_abgr10.data(), hw, hh, hw * 4U, y_scalar.data(), hw * 2U, uv_scalar.data(),
              hw * 2U, true, true);
          DoNotOptimize(y_scalar.data());
          DoNotOptimize(uv_scalar.data());
        });
    PrintResult(r_avx2);
    PrintResult(r_scalar);
    const double speedup = (r_avx2.mean_us > 0.0) ? (r_scalar.mean_us / r_avx2.mean_us) : 0.0;
    const uint64_t sum_avx2 = SamplePlaneChecksum(y_avx2, uv_avx2);
    const uint64_t sum_scalar = SamplePlaneChecksum(y_scalar, uv_scalar);
    vr_hdr_checksum ^= sum_avx2 ^ sum_scalar;
    std::printf(
        "  -> ConvertAbgr2101010ToP010 (%ux%u): avx2=%.3f ms/frame (%.1f MPix/s) vs "
        "scalar=%.3f ms/frame (%.1f MPix/s) | speedup=%.2fx | match=%s\n",
        hw, hh, r_avx2.mean_us / 1000.0, r_avx2.throughput_val, r_scalar.mean_us / 1000.0,
        r_scalar.throughput_val, speedup, (sum_avx2 == sum_scalar) ? "exact" : "approx");
  }

  // 11. HDR10 Linear FP16 RGBA16F -> P010 ST.2084 PQ (AVX2+F16C vs Scalar at 1920x1080)
  {
    const uint32_t fw = smoke ? 640U : 1920U;
    const uint32_t fh = smoke ? 360U : 1080U;
    const double f_mpix = static_cast<double>(fw) * static_cast<double>(fh) / 1e6;
    const size_t fp16_iters = smoke ? 2U : 25U;
    const std::vector<uint8_t> src_fp16 = MakeRgba16FPattern(fw, fh);
    std::vector<uint8_t> y_avx2(static_cast<size_t>(fw) * fh * 2U);
    std::vector<uint8_t> uv_avx2(static_cast<size_t>(fw) * (fh / 2U) * 2U);
    std::vector<uint8_t> y_scalar(y_avx2.size());
    std::vector<uint8_t> uv_scalar(uv_avx2.size());

    const BenchResult r_avx2 = RunTimed(
        "hdr.rgba16f_to_p010_pq_avx2", 2U, fp16_iters, f_mpix, "MPix/s", [&]() {
          openpico::media::video::ConvertRgba16FToP010Hdr10Pq(
              src_fp16.data(), fw, fh, fw * 8U, y_avx2.data(), fw * 2U, uv_avx2.data(), fw * 2U,
              true, false, 80.0F);
          DoNotOptimize(y_avx2.data());
          DoNotOptimize(uv_avx2.data());
        });
    const BenchResult r_scalar = RunTimed(
        "hdr.rgba16f_to_p010_pq_scalar", 1U, fp16_iters, f_mpix, "MPix/s", [&]() {
          openpico::media::video::ConvertRgba16FToP010Hdr10PqScalar(
              src_fp16.data(), fw, fh, fw * 8U, y_scalar.data(), fw * 2U, uv_scalar.data(),
              fw * 2U, true, false, 80.0F);
          DoNotOptimize(y_scalar.data());
          DoNotOptimize(uv_scalar.data());
        });
    PrintResult(r_avx2);
    PrintResult(r_scalar);
    const double speedup = (r_avx2.mean_us > 0.0) ? (r_scalar.mean_us / r_avx2.mean_us) : 0.0;
    const uint64_t sum_avx2 = SamplePlaneChecksum(y_avx2, uv_avx2);
    const uint64_t sum_scalar = SamplePlaneChecksum(y_scalar, uv_scalar);
    vr_hdr_checksum ^= sum_avx2 ^ sum_scalar;
    std::printf(
        "  -> ConvertRgba16FToP010Hdr10Pq (%ux%u): avx2=%.3f ms/frame (%.1f MPix/s) vs "
        "scalar=%.3f ms/frame (%.1f MPix/s) | speedup=%.2fx\n",
        fw, fh, r_avx2.mean_us / 1000.0, r_avx2.throughput_val, r_scalar.mean_us / 1000.0,
        r_scalar.throughput_val, speedup);
  }

  // 12. VR OneEuroFilter + 31-bone HandGestureEngine::ProcessHand
  {
    constexpr size_t kPrebuiltFrames = 64U;
    std::array<ps_rpc::HandJointLocations, kPrebuiltFrames> hands{};
    std::array<openpico::vr::Pose, kPrebuiltFrames> raw_poses{};
    for (size_t i = 0U; i < kPrebuiltFrames; ++i) {
      hands[i] = MakeRealistic31BoneHand(static_cast<int64_t>(i + 1U) * 11111111LL,
                                         static_cast<uint32_t>(i));
      const float a = static_cast<float>(i) * 0.06F;
      raw_poses[i].position = {0.12F * std::sin(a), 1.55F + 0.02F * std::cos(a), -0.40F};
      raw_poses[i].orientation = openpico::vr::NormalizeOrIdentity(
          {0.05F * std::sin(a), std::sin(0.15F * a), 0.0F, std::cos(0.15F * a)});
    }

    openpico::vr::OneEuroFilterPose pose_filter;
    openpico::vr::HandGestureEngine gesture_engine;
    uint64_t step = 0ULL;
    const size_t batch = smoke ? 8U : 64U;
    const size_t iters = smoke ? 25U : 1000U;
    const BenchResult r_hand = RunTimed(
        "vr.one_euro_plus_31bone_hand", 5U, iters, 1.0, "frames/s",
        [&]() {
          const size_t idx = static_cast<size_t>(step % kPrebuiltFrames);
          auto& hand = hands[idx];
          hand.set_timestamp_ns(static_cast<int64_t>(step + 1ULL) * 11111111LL);
          const openpico::vr::Pose filtered = pose_filter.Filter(raw_poses[idx], 1.0F / 90.0F);
          const openpico::vr::HandControllerEmulation gs = gesture_engine.ProcessHand(hand);
          vr_hdr_checksum ^=
              static_cast<uint64_t>(std::bit_cast<uint32_t>(filtered.position.x)) ^
              static_cast<uint64_t>(std::bit_cast<uint32_t>(gs.trigger_value)) ^
              static_cast<uint64_t>(gs.valid_joint_count);
          DoNotOptimize(filtered);
          DoNotOptimize(gs);
          ++step;
        },
        batch);
    PrintResult(r_hand);
  }

  // 13. VR EyeTrackingProcessor + VRCFT Parameter Map + OSC #bundle Encode
  {
    constexpr size_t kEyeFrames = 64U;
    std::array<ps_rpc::EyeTrackingDataEvent, kEyeFrames> eye_events{};
    ps_rpc::FacialSimulationDataEvent face_event;
    face_event.set_is_active(true);
    face_event.set_upper_face_data_valid(true);
    face_event.set_lower_face_data_valid(true);
    for (size_t i = 0U; i < static_cast<size_t>(openpico::vr::PicoFaceBlendShape::kCount); ++i) {
      face_event.add_face_expression_weight(0.15F + 0.01F * static_cast<float>(i % 17U));
    }
    for (size_t i = 0U; i < openpico::vr::kPicoVisemeCount; ++i) {
      face_event.add_lip_expression_data(0.05F * static_cast<float>(i % 7U));
    }
    for (size_t i = 0U; i < kEyeFrames; ++i) {
      auto& ev = eye_events[i];
      const float a = static_cast<float>(i) * 0.08F;
      const float gx = 0.28F * std::sin(a);
      const float gy = 0.16F * std::cos(a);
      ev.set_timestamp_ns(static_cast<int64_t>(i + 1U) * 11111111LL);
      ev.set_et_pico_available(true);
      auto* pico = ev.mutable_et_pico();
      pico->set_left_eye_pose_status(3);
      pico->set_right_eye_pose_status(3);
      pico->set_combined_eye_pose_status(3);
      pico->mutable_left_eye_gaze_vector()->set_x(gx);
      pico->mutable_left_eye_gaze_vector()->set_y(gy);
      pico->mutable_left_eye_gaze_vector()->set_z(-1.0F);
      pico->mutable_right_eye_gaze_vector()->set_x(gx);
      pico->mutable_right_eye_gaze_vector()->set_y(gy);
      pico->mutable_right_eye_gaze_vector()->set_z(-1.0F);
      pico->mutable_combined_eye_gaze_vector()->set_x(gx);
      pico->mutable_combined_eye_gaze_vector()->set_y(gy);
      pico->mutable_combined_eye_gaze_vector()->set_z(-1.0F);
      pico->set_left_eye_openness(0.88F);
      pico->set_right_eye_openness(0.86F);
      pico->set_left_eye_pupil_dilation(4.2F);
      pico->set_right_eye_pupil_dilation(4.1F);
    }

    openpico::vr::EyeTrackingProcessor eye_proc;
    const auto catalog = openpico::vr::VrcftParamCatalog();
    openpico::vr::OscBundle bundle;
    bundle.timetag = 1ULL;
    bundle.messages.reserve(catalog.size());
    uint64_t step = 0ULL;
    size_t last_pkt_bytes = 0U;
    const size_t batch = smoke ? 4U : 32U;
    const size_t iters = smoke ? 25U : 500U;
    const BenchResult r_eye = RunTimed(
        "vr.eye_tracking_plus_vrcft_osc", 5U, iters, 1.0, "packets/s",
        [&]() {
          const size_t idx = static_cast<size_t>(step % kEyeFrames);
          auto& ev = eye_events[idx];
          ev.set_timestamp_ns(static_cast<int64_t>(step + 1ULL) * 11111111LL);
          const openpico::vr::EyeTrackingState eye_state = eye_proc.Process(ev);
          const openpico::vr::VrcftParameterFrame frame =
              openpico::vr::MapPicoToVrcftParameters(&face_event, &eye_state);
          bundle.messages.clear();
          for (size_t p = 0U; p < catalog.size(); ++p) {
            if (frame.valid[p]) {
              openpico::vr::OscMessage msg;
              msg.address.assign(catalog[p].address);
              msg.arguments.emplace_back(frame.values[p]);
              bundle.messages.push_back(std::move(msg));
            }
          }
          const auto encoded = openpico::vr::EncodeOscBundle(bundle);
          if (encoded) {
            last_pkt_bytes = encoded->size();
            vr_hdr_checksum ^= static_cast<uint64_t>(encoded->size()) ^
                               static_cast<uint64_t>(encoded->back());
            DoNotOptimize(encoded->data());
          }
          ++step;
        },
        batch);
    PrintResult(r_eye);
    std::printf("  -> VRCFT OSC bundle: %zu params, %zu bytes/packet\n", bundle.messages.size(),
                last_pkt_bytes);
  }

  // 14. VR DpVrPacking 457-bit DSC-Resilient Metadata Encode + Decode
  {
    openpico::vr::DpVrEyeMetadata meta{};
    meta.frame_index = 1U;
    meta.fov = {-1.02F, 0.94F, 0.98F, -0.96F};
    meta.orientation = {0.01F, 0.25F, -0.02F, 0.9679F};
    meta.position = {0.032F, 1.68F, -0.15F};
    meta.gaze = {0.14F, -0.07F};

    const size_t bit_batch = smoke ? 16U : 128U;
    const size_t bit_iters = smoke ? 25U : 500U;
    const BenchResult r_bits = RunTimed(
        "vr.dpvr_457bit_encode_decode", 5U, bit_iters, 1.0, "frames/s",
        [&]() {
          meta.frame_index += 1U;
          const auto bits = openpico::vr::EncodeDpVrMetadataBits(meta);
          const auto decoded = openpico::vr::DecodeDpVrMetadataBits(bits);
          if (decoded) {
            vr_hdr_checksum ^= static_cast<uint64_t>(decoded->frame_index) ^
                               static_cast<uint64_t>(std::bit_cast<uint32_t>(decoded->gaze[0]));
            DoNotOptimize(*decoded);
          }
        },
        bit_batch);
    PrintResult(r_bits);

    // Full sentinel-row BGRA write + read on PICO Space Pro stereo width (5176x2 sentinel slice)
    constexpr uint32_t kStereoW = openpico::vr::kDpVrOutputWidth;
    constexpr uint32_t kSentinelH = 2U;
    constexpr uint32_t kStereoStride = kStereoW * 4U;
    std::vector<uint8_t> sentinel_bgra(static_cast<size_t>(kStereoStride) * kSentinelH, 0U);
    const size_t row_batch = smoke ? 4U : 32U;
    const size_t row_iters = smoke ? 20U : 300U;
    const BenchResult r_rows = RunTimed(
        "vr.dpvr_457bit_sentinel_bgra_rw", 5U, row_iters, 1.0, "frames/s",
        [&]() {
          meta.frame_index += 1U;
          const auto wres = openpico::vr::WriteMetadataToSentinelRowsBgra(
              sentinel_bgra, kStereoW, kSentinelH, kStereoStride, false, meta);
          const auto rres = openpico::vr::ReadMetadataFromSentinelRowsBgra(
              sentinel_bgra, kStereoW, kSentinelH, kStereoStride, false);
          if (wres.ok() && rres) {
            vr_hdr_checksum ^= static_cast<uint64_t>(rres->frame_index);
            DoNotOptimize(*rres);
          }
        },
        row_batch);
    PrintResult(r_rows);
  }

  DoNotOptimize(vr_hdr_checksum);
  (void)sink_size;
  return 0;
}
