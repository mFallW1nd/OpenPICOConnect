#include "openpico/server/streaming_session_runtime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/data_buffer.h"
#include "openpico/base/log.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/time_util.h"
#include "openpico/common/desktop_stream_params.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/media/audio/pipewire_audio_backend.h"
#include "openpico/media/video/mesh_utils.h"
#include "openpico/protocol/rpc_framing.h"

namespace openpico::server {

namespace {

constexpr size_t kDefaultIdLength = 8U;

std::shared_ptr<media::audio::IAudioBackend> BuildAudioBackend(const SessionRuntimeConfig& cfg) {
  if (cfg.custom_audio_backend) {
    return cfg.custom_audio_backend;
  }
  if (cfg.enable_pipewire && media::audio::PipeWireAudioBackend::IsCompiledWithPipeWire()) {
    media::audio::PipeWireBackendOptions pw_opts{};
    pw_opts.allow_default_switching = cfg.allow_pipewire_default_switch;
    auto pw = std::make_shared<media::audio::PipeWireAudioBackend>(std::move(pw_opts));
    if (pw->Initialize().ok()) {
      return pw;
    }
    OPENPICO_LOG_WARN("PipeWire unavailable at runtime; falling back to NullTestAudioBackend");
  }
  return std::make_shared<media::audio::NullTestAudioBackend>();
}

void DownscaleBgraNearest(const uint8_t* src, uint32_t src_stride, uint32_t src_w, uint32_t src_h,
                          uint8_t* dst, uint32_t dst_w, uint32_t dst_h) noexcept {
  constexpr uint32_t kMaxScaleDim = 16384U;
  if (src == nullptr || dst == nullptr || src_w == 0U || src_h == 0U || dst_w == 0U ||
      dst_h == 0U || src_w > kMaxScaleDim || src_h > kMaxScaleDim || dst_w > kMaxScaleDim ||
      dst_h > kMaxScaleDim) {
    return;
  }
  const uint64_t min_stride = static_cast<uint64_t>(src_w) * 4ULL;
  if (src_stride != 0U && static_cast<uint64_t>(src_stride) < min_stride) {
    return;
  }
  const size_t eff_stride =
      (src_stride != 0U) ? static_cast<size_t>(src_stride) : static_cast<size_t>(min_stride);

  // Precompute horizontal nearest-neighbor LUT once per frame (zero inner-loop 64-bit divisions).
  std::array<uint32_t, 4096> stack_lut{};
  std::vector<uint32_t> heap_lut;
  uint32_t* x_lut = stack_lut.data();
  if (dst_w > stack_lut.size()) {
    heap_lut.resize(dst_w);
    x_lut = heap_lut.data();
  }
  for (uint32_t x = 0U; x < dst_w; ++x) {
    x_lut[x] = static_cast<uint32_t>((static_cast<uint64_t>(x) * src_w) / dst_w);
  }

  const bool aligned_u32 =
      ((reinterpret_cast<uintptr_t>(src) & 3U) == 0U) && ((eff_stride & 3U) == 0U) &&
      ((reinterpret_cast<uintptr_t>(dst) & 3U) == 0U);
  for (uint32_t y = 0U; y < dst_h; ++y) {
    const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(y) * src_h) / dst_h);
    const uint8_t* src_row = src + static_cast<size_t>(sy) * eff_stride;
    uint8_t* dst_row = dst + static_cast<size_t>(y) * dst_w * 4U;
    if (aligned_u32) {
      const auto* src_px = reinterpret_cast<const uint32_t*>(src_row);
      auto* dst_px = reinterpret_cast<uint32_t*>(dst_row);
      for (uint32_t x = 0U; x < dst_w; ++x) {
        dst_px[x] = src_px[x_lut[x]];
      }
    } else {
      for (uint32_t x = 0U; x < dst_w; ++x) {
        std::memcpy(dst_row + static_cast<size_t>(x) * 4U,
                    src_row + static_cast<size_t>(x_lut[x]) * 4U, 4U);
      }
    }
  }
}

void DownscalePacked64Nearest(const uint8_t* src, uint32_t src_stride, uint32_t src_w,
                              uint32_t src_h, uint8_t* dst, uint32_t dst_w,
                              uint32_t dst_h) noexcept {
  constexpr uint32_t kMaxScaleDim = 16384U;
  if (src == nullptr || dst == nullptr || src_w == 0U || src_h == 0U || dst_w == 0U ||
      dst_h == 0U || src_w > kMaxScaleDim || src_h > kMaxScaleDim || dst_w > kMaxScaleDim ||
      dst_h > kMaxScaleDim) {
    return;
  }
  const uint64_t min_stride = static_cast<uint64_t>(src_w) * 8ULL;
  if (src_stride != 0U && static_cast<uint64_t>(src_stride) < min_stride) {
    return;
  }
  const size_t eff_stride =
      (src_stride != 0U) ? static_cast<size_t>(src_stride) : static_cast<size_t>(min_stride);

  std::array<uint32_t, 4096> stack_lut{};
  std::vector<uint32_t> heap_lut;
  uint32_t* x_lut = stack_lut.data();
  if (dst_w > stack_lut.size()) {
    heap_lut.resize(dst_w);
    x_lut = heap_lut.data();
  }
  for (uint32_t x = 0U; x < dst_w; ++x) {
    x_lut[x] = static_cast<uint32_t>((static_cast<uint64_t>(x) * src_w) / dst_w);
  }

  for (uint32_t y = 0U; y < dst_h; ++y) {
    const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(y) * src_h) / dst_h);
    const uint8_t* src_row = src + static_cast<size_t>(sy) * eff_stride;
    uint8_t* dst_row = dst + static_cast<size_t>(y) * dst_w * 8U;
    for (uint32_t x = 0U; x < dst_w; ++x) {
      std::memcpy(dst_row + static_cast<size_t>(x) * 8U,
                  src_row + static_cast<size_t>(x_lut[x]) * 8U, 8U);
    }
  }
}

std::string ToLowerAsciiRuntime(std::string_view raw) {
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool IsVrSessionDescription(std::string_view desc) noexcept {
  return desc == "steamvr" || desc == "vr" || desc == "openxr" ||
         desc.find("eye") != std::string_view::npos;
}

std::pair<uint32_t, uint32_t> NormalizeVrResolution(uint32_t width, uint32_t height) noexcept {
  constexpr uint32_t kMaxVrDim = 8192U;
  uint32_t w = (width == 0U) ? 2800U : std::clamp<uint32_t>(width, 64U, kMaxVrDim);
  uint32_t h = (height == 0U) ? 2588U : std::clamp<uint32_t>(height, 64U, kMaxVrDim);
  w &= ~1U;
  h &= ~1U;
  return {std::max<uint32_t>(64U, w), std::max<uint32_t>(64U, h)};
}

}  // namespace

ParsedVideoColorConfig ParseVideoColorConfigJson(std::string_view config_json) noexcept {
  ParsedVideoColorConfig out{};
  if (config_json.empty()) {
    return out;
  }
  try {
    const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return out;
    }

    auto read_u32_field = [](const nlohmann::json& obj, const char* k1, const char* k2,
                             uint32_t* dst) -> bool {
      for (const char* key : {k1, k2}) {
        if (auto it = obj.find(key); it != obj.end() && it->is_number()) {
          const double v = it->get<double>();
          if (std::isfinite(v) && v >= 0.0) {
            const double clamped =
                std::min(v, static_cast<double>(std::numeric_limits<uint32_t>::max()));
            *dst = static_cast<uint32_t>(std::llround(clamped));
            return true;
          }
        }
      }
      return false;
    };

    auto apply_section = [&](const nlohmann::json& sec) {
      for (const char* key : {"hdr", "hdr10"}) {
        if (auto it = sec.find(key); it != sec.end() && it->is_boolean()) {
          out.color_space = it->get<bool>() ? media::video::VideoColorSpace::kHdr10PqBt2020
                                            : media::video::VideoColorSpace::kSdrBt709;
        }
      }
      for (const char* key : {"colorSpace", "color_space"}) {
        if (auto it = sec.find(key); it != sec.end() && it->is_string()) {
          const std::string cs = ToLowerAsciiRuntime(it->get<std::string>());
          if (cs == "hdr10" || cs == "hdr" || cs == "hdr10_pq_bt2020" ||
              cs == "hdr10pqbt2020" || cs == "pq" || cs == "bt2020_pq" ||
              cs == "rec2020_pq") {
            out.color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
          } else if (cs == "sdr" || cs == "bt709" || cs == "sdr_bt709" || cs == "rec709") {
            out.color_space = media::video::VideoColorSpace::kSdrBt709;
          }
        }
      }
      for (const char* key : {"fullRange", "full_range"}) {
        if (auto it = sec.find(key); it != sec.end() && it->is_boolean()) {
          out.full_range = it->get<bool>();
        }
      }
      for (const char* key : {"hdrMetadata", "hdr_metadata"}) {
        if (auto it = sec.find(key); it != sec.end() && it->is_object()) {
          media::video::HdrMasteringMetadata meta =
              out.hdr_metadata.value_or(media::video::HdrMasteringMetadata{});
          bool any_field = false;
          any_field |= read_u32_field(*it, "maxCllNits", "max_cll_nits", &meta.max_cll_nits);
          any_field |= read_u32_field(*it, "maxFallNits", "max_fall_nits", &meta.max_fall_nits);
          any_field |= read_u32_field(*it, "maxLuminanceNits", "max_luminance_nits",
                                      &meta.max_luminance_nits);
          any_field |= read_u32_field(*it, "minLuminance10000th", "min_luminance_10000th",
                                      &meta.min_luminance_10000th);
          if (any_field) {
            out.hdr_metadata = meta;
          }
        }
      }
    };

    apply_section(parsed);
    for (const char* nested : {"game", "desktop", "vr"}) {
      if (auto it = parsed.find(nested); it != parsed.end() && it->is_object()) {
        apply_section(*it);
      }
    }
  } catch (...) {
    return ParsedVideoColorConfig{};
  }
  return out;
}

bool IsPcWiredLan(std::string_view local_ip) noexcept {
  try {
    const auto phys_ifaces = base::GetLocalInterfaces(/*include_virtual=*/false);
    if (phys_ifaces.empty()) {
      return false;
    }
    if (!local_ip.empty()) {
      for (const auto& iface : phys_ifaces) {
        if (iface.ipv4 == local_ip) {
          return !iface.is_wireless;
        }
      }
    }
    const std::string default_iface = base::GetDefaultRouteInterface();
    for (const auto& iface : phys_ifaces) {
      if ((!default_iface.empty() && iface.name == default_iface) || iface.is_default_route) {
        return !iface.is_wireless;
      }
    }
    // When default route points to a VPN/TUN (e.g. FlClash), inspect active physical NICs.
    for (const auto& iface : phys_ifaces) {
      if (!iface.is_wireless) {
        return true;
      }
    }
    return false;
  } catch (...) {
    return false;
  }
}

uint32_t NormalizeDesktopFps(int32_t raw_fps) noexcept {
  return common::NormalizeDesktopFps(raw_fps);
}

std::pair<uint32_t, uint32_t> ClampDesktopResolution(uint32_t width, uint32_t height) noexcept {
  const auto res = common::ClampDesktopResolution(width, height);
  return {res.width, res.height};
}

uint32_t ClampDesktopBitrateKbps(uint32_t requested_kbps, common::ConnectionType conn_type,
                                 std::string_view config_json, bool pc_is_wired_lan) noexcept {
  const uint32_t base_kbps = (requested_kbps > 0U) ? requested_kbps : kDefaultDesktopBitrateKbps;
  uint32_t cap_kbps = kMaxUsbDesktopBitrateKbps;
  if (conn_type == common::ConnectionType::kTcp) {
    cap_kbps = pc_is_wired_lan ? kMaxWifiDesktopBitrateKbps : kMaxDualWifiDesktopBitrateKbps;
  }

  if (!config_json.empty()) {
    const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      auto clamp_double_u32 = [](double val, double max_val) -> uint32_t {
        if (!std::isfinite(val) || val <= 0.0) {
          return 0U;
        }
        const double clamped = std::clamp(val, 0.0, max_val);
        return static_cast<uint32_t>(std::llround(clamped));
      };
      constexpr double kMaxKbpsD = static_cast<double>(kMaxUsbDesktopBitrateKbps);
      constexpr double kMaxMbpsD = kMaxKbpsD / 1000.0;
      auto read_positive_kbps = [&](const nlohmann::json& obj) -> uint32_t {
        for (const char* key : {"maxBitrateKbps", "bitrateKbps"}) {
          if (auto it = obj.find(key); it != obj.end() && it->is_number()) {
            const uint32_t kbps = clamp_double_u32(it->get<double>(), kMaxKbpsD);
            if (kbps > 0U) {
              return kbps;
            }
          }
        }
        if (auto it = obj.find("bitrateMbps"); it != obj.end() && it->is_number()) {
          const double val = it->get<double>();
          if (std::isfinite(val) && val > 0.0) {
            const double clamped_mbps = std::clamp(val, 0.0, kMaxMbpsD);
            const uint32_t kbps = static_cast<uint32_t>(std::llround(clamped_mbps * 1000.0));
            if (kbps > 0U) {
              return kbps;
            }
          }
        }
        return 0U;
      };

      uint32_t override_kbps = 0U;
      if (auto it = parsed.find("desktop"); it != parsed.end() && it->is_object()) {
        override_kbps = read_positive_kbps(*it);
      }
      if (override_kbps == 0U) {
        if (auto it = parsed.find("desktopMaxBitrateKbps");
            it != parsed.end() && it->is_number()) {
          override_kbps = clamp_double_u32(it->get<double>(), kMaxKbpsD);
        }
      }
      if (override_kbps > 0U) {
        cap_kbps = std::clamp<uint32_t>(override_kbps, kMinDesktopBitrateKbps,
                                        kMaxUsbDesktopBitrateKbps);
      }
    }
  }

  return std::clamp<uint32_t>(base_kbps, kMinDesktopBitrateKbps, cap_kbps);
}

media::video::AbrConfig ParseDesktopAbrConfig(std::string_view config_json,
                                              std::string_view description,
                                              common::ConnectionType conn_type,
                                              uint32_t max_stream_width,
                                              uint32_t max_stream_height,
                                              bool pc_is_wired_lan) noexcept {
  media::video::AbrConfig abr_cfg{};
  const bool is_wifi_desktop =
      (conn_type == common::ConnectionType::kTcp && description == "desktop");
  if (is_wifi_desktop) {
    // Smooth Wi-Fi desktop-text-friendly ABR defaults (applied BEFORE JSON overrides so explicit
    // settings still win, while leaving AbrController's standalone struct defaults untouched).
    // hard_limit_ms=120 pairs with TCP_NOTSENT_LOWAT + TIOCOUTQ kernel backlog reporting for
    // crisp backpressure without multi-second bufferbloat lag.
    abr_cfg.queue_congested_ms = 80;
    abr_cfg.queue_healthy_ms = 20;
    abr_cfg.hard_limit_ms = 120;
    abr_cfg.skip_encode_on_ms = 120;
    abr_cfg.skip_encode_off_ms = 50;
    abr_cfg.hard_backoff_ratio_percent = 70;
    abr_cfg.backoff_ratio_percent = 80;
    abr_cfg.tcp_info_initial_backoff_ratio_percent = 80;
    abr_cfg.rtt_trigger_min_ms = 120;
    abr_cfg.rtt_trigger_delta_ms = 80;
    abr_cfg.hold_ms = 2000;

    // Scale floor sanely for high-res (>= 2560px / QHD / 4K) desktop streams so text stays sharp:
    // wired-PC -> 30 Mbps min (32 Mbps on 80 Mbps cap); dual-Wi-Fi -> 22 Mbps min on 50 Mbps cap.
    const uint32_t long_edge = std::max(max_stream_width, max_stream_height);
    const uint64_t pixel_area =
        static_cast<uint64_t>(max_stream_width) * static_cast<uint64_t>(max_stream_height);
    if (long_edge >= 2560U || pixel_area >= (2560ULL * 1440ULL)) {
      abr_cfg.floor_ratio_percent = 40;
      abr_cfg.floor_min_kbps = pc_is_wired_lan ? 30000 : 22000;
      abr_cfg.floor_max_kbps = pc_is_wired_lan ? 60000 : 40000;
    }
  }

  bool has_explicit_auto_bitrate = false;
  if (!config_json.empty()) {
    const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      auto merge_section = [&](const nlohmann::json& sec) {
        abr_cfg.MergeFromJson(sec);
        if (auto it = sec.find("autoBitrate"); it != sec.end() && it->is_boolean()) {
          has_explicit_auto_bitrate = true;
        }
      };
      merge_section(parsed);
      if (auto it = parsed.find("game"); it != parsed.end() && it->is_object()) {
        merge_section(*it);
      }
      if (auto it = parsed.find("desktop"); it != parsed.end() && it->is_object()) {
        merge_section(*it);
      }
    }
  }

  if (abr_cfg.floor_max_kbps < abr_cfg.floor_min_kbps) {
    abr_cfg.floor_max_kbps = abr_cfg.floor_min_kbps;
  }
  if (!has_explicit_auto_bitrate && is_wifi_desktop) {
    abr_cfg.auto_bitrate = true;
  }
  return abr_cfg;
}

StreamingSessionRuntime::StreamingSessionRuntime(SessionRuntimeConfig config,
                                                 std::shared_ptr<base::TaskQueue> task_queue)
    : config_(std::move(config)),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("session-rt-io")),
      state_(std::make_shared<SharedState>()) {
  audio_backend_ = BuildAudioBackend(config_);
  audio_device_mgr_ =
      std::make_shared<media::audio::AudioDeviceManager>(audio_backend_,
                                                         config_.audio_device_options);
}

StreamingSessionRuntime::~StreamingSessionRuntime() {
  Shutdown();
}

common::Result StreamingSessionRuntime::Init() {
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->shutting_down = false;
    if (state_->initialized) {
      return common::Result::Ok();
    }
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }
  const auto res = audio_device_mgr_->Init();
  if (!res.ok()) {
    return res;
  }

  std::weak_ptr<SharedState> weak_state = state_;
  audio_device_mgr_->SetBypassChangedCallback([weak_state](bool bypass) {
    auto st = weak_state.lock();
    if (!st) {
      return;
    }
    std::shared_ptr<media::audio::AudioSendStream> sender;
    std::shared_ptr<media::audio::AudioReceiveStream> receiver;
    bool effective_bypass = bypass;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      st->user_audio_bypass = bypass;
      effective_bypass = st->user_audio_bypass || st->screen_off_audio_paused;
      sender = st->audio_sender;
      receiver = st->audio_receiver;
    }
    if (sender) {
      sender->EnableBypass(effective_bypass);
    }
    if (receiver) {
      receiver->EnableBypass(effective_bypass);
    }
  });

  std::weak_ptr<media::audio::IAudioBackend> weak_backend = audio_backend_;
  audio_device_mgr_->SetOutputRouteChangedCallback(
      [weak_state, weak_backend](media::audio::AudioOutputRoute route) {
        auto st = weak_state.lock();
        auto backend = weak_backend.lock();
        if (!st || !backend) {
          return;
        }
        std::lock_guard<std::recursive_mutex> cb_life_lock(st->lifecycle_mutex);
        std::shared_ptr<media::audio::AudioSendStream> sender;
        bool active_and_started = false;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          active_and_started = !st->shutting_down && st->active && st->audio_started &&
                               (st->audio_sender != nullptr);
          sender = st->audio_sender;
        }
        if (!active_and_started || !sender) {
          return;
        }
        OPENPICO_LOG_INFO("Re-targeting live speaker capture route -> {}",
                          static_cast<int>(route));
        std::weak_ptr<media::audio::AudioSendStream> weak_tx = sender;
        (void)backend->StartSpeakerCapture(
            route, [weak_tx](std::span<const int16_t> samples) {
              if (auto locked = weak_tx.lock()) {
                (void)locked->OnCapturedSamples(samples, media::audio::kDefaultSampleRateHz);
              }
            });
      });

  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->user_audio_bypass = audio_device_mgr_->ConfigState().bypass;
  state_->initialized = true;
  return common::Result::Ok();
}

void StreamingSessionRuntime::Shutdown() {
  {
    std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->shutting_down = true;
    }
    ResetLocked();
    bool was_init = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      was_init = state_->initialized;
      state_->initialized = false;
    }
    if (audio_device_mgr_) {
      audio_device_mgr_->SetBypassChangedCallback(nullptr);
      audio_device_mgr_->SetOutputRouteChangedCallback(nullptr);
    }
    if (was_init && audio_device_mgr_) {
      audio_device_mgr_->Reset();
    }
  }
  if (owns_task_queue_ && task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

void StreamingSessionRuntime::SetEventStreamNotifyCallback(EventStreamNotifyCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->event_stream_notify_cb = std::move(cb);
}

std::expected<StreamingSessionRuntime::BuiltVideoStreams, common::Result>
StreamingSessionRuntime::BuildVideoStreams(
    const std::shared_ptr<protocol::ChannelMultiplexer>& mux, common::ConnectionType conn_type,
    const std::vector<VideoDisplayRequest>& displays, std::string_view config_json,
    bool pc_is_wired_lan, bool is_vr_session) {
  BuiltVideoStreams built{};
  const ParsedVideoColorConfig json_color = ParseVideoColorConfigJson(config_json);
  auto rollback_videos = [&]() {
    for (auto& ve : built.entries) {
      if (ve.channel) {
        ve.channel->SetReceiveCallback(nullptr);
      }
      if (ve.sender) {
        ve.sender->Shutdown();
      }
    }
    for (uint8_t ch : built.allocated_channels) {
      (void)mux->ReleaseChannel(ch);
    }
  };

  std::weak_ptr<SharedState> weak_state = state_;

  auto try_create_video_stream = [&](const media::video::VideoEncoderParams& try_params,
                                     const std::string& sid, const std::string& desc,
                                     common::PackageType pkg_type,
                                     const std::shared_ptr<protocol::BoundMediaChannel>& bound_ch,
                                     std::shared_ptr<media::video::VideoSendStream>* out_sender,
                                     std::string* out_dev_name) -> common::Result {
    std::unique_ptr<media::video::IVideoEncoder> encoder;
    if (config_.custom_encoder_factory) {
      encoder = config_.custom_encoder_factory(try_params);
    } else {
      // Probe hardware encoder first so unsupported HW codecs trigger upstream H.264 fallback
      // (StartDisplayStreaming 0x100139474) rather than dropping to the software stub encoder.
      media::video::VideoEncoderParams hw_params = try_params;
      hw_params.allow_software_fallback = false;
      encoder = media::video::CreateBestEncoder(hw_params);
      if (!encoder && try_params.codec == common::VideoCodecType::kH264) {
        if (try_params.allow_software_fallback) {
          encoder = media::video::CreateBestEncoder(try_params);
        } else {
          OPENPICO_LOG_ERROR(
              "Hardware video encoder unavailable for display '{}' (codec={}, {}x{}@{}fps) and "
              "software fallback is disabled (pass --allow-software-fallback to allow synthetic "
              "fallback)",
              desc, static_cast<int>(try_params.codec), try_params.width, try_params.height,
              try_params.fps);
        }
      }
    }
    if (!encoder) {
      return common::errors::service::kInitVideoSourceFailed.ToResult();
    }
    std::string dev_name = encoder->DeviceName();

    media::video::VideoSendStreamConfig vs_cfg{};
    vs_cfg.stream_id = sid;
    vs_cfg.description = desc;
    vs_cfg.package_type = pkg_type;
    vs_cfg.encoder_params = try_params;

    auto sender = std::make_shared<media::video::VideoSendStream>();
    auto tx_count = std::make_shared<std::atomic<uint64_t>>(0U);
    auto tx_err_count = std::make_shared<std::atomic<uint64_t>>(0U);
    auto abr_drop_count = std::make_shared<std::atomic<uint64_t>>(0U);
    const auto init_res = sender->Initialize(
        vs_cfg,
        [weak_state, bound_ch, desc, tx_count, tx_err_count, abr_drop_count](
            std::vector<std::byte> wire_pkt,
            const base::TransportMediaMetadata& meta) -> bool {
          // Upstream AbrSessionRuntime::TryEnqueueMedia (0x100167e64): enforce hard 50 ms
          // send-queue cap on droppable P-frames while always passing closed-RAP IDRs.
          // Returning false automatically arms VideoSendStream's 3-state ABR IDR gate!
          bool drop_for_abr = false;
          size_t queued_bytes = 0U;
          if (auto st = weak_state.lock()) {
            queued_bytes = bound_ch->QueuedBytes();
            const int64_t now_ms = base::TimestampMs();
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->abr.IsEnabled() && now_ms >= st->abr_grace_until_ms &&
                st->abr.ShouldDropAtEnqueue(static_cast<int64_t>(queued_bytes), meta)) {
              drop_for_abr = true;
            }
          }
          if (drop_for_abr) {
            const uint64_t d = abr_drop_count->fetch_add(1U, std::memory_order_relaxed);
            if (d < 5U || (d % 60U) == 0U) {
              OPENPICO_LOG_WARN(
                  "ABR TryEnqueueMedia dropped non-RAP frame #{}: display='{}' frame={} "
                  "queued_bytes={} ch={}->{}",
                  d + 1U, desc, meta.frame_index, queued_bytes,
                  static_cast<unsigned>(bound_ch->LocalChannelId()),
                  static_cast<unsigned>(bound_ch->RemoteChannelId()));
            }
            return false;
          }

          const size_t pkt_bytes = wire_pkt.size();
          const bool ok = bound_ch->SendMedia(std::move(wire_pkt), meta);
          if (ok) {
            const uint64_t n = tx_count->fetch_add(1U, std::memory_order_relaxed);
            if (n < 3U) {
              OPENPICO_LOG_INFO(
                  "Video TX #{}: display='{}' frame={} bytes={} closed_rap={} ch={}->{}",
                  n + 1U, desc, meta.frame_index, pkt_bytes, meta.is_closed_rap,
                  static_cast<unsigned>(bound_ch->LocalChannelId()),
                  static_cast<unsigned>(bound_ch->RemoteChannelId()));
            }
          } else {
            const uint64_t e = tx_err_count->fetch_add(1U, std::memory_order_relaxed);
            if (e < 3U || (e % 60U) == 0U) {
              OPENPICO_LOG_WARN(
                  "Video TX failed #{}: display='{}' frame={} bytes={} ch={}->{}", e + 1U, desc,
                  meta.frame_index, pkt_bytes, static_cast<unsigned>(bound_ch->LocalChannelId()),
                  static_cast<unsigned>(bound_ch->RemoteChannelId()));
            }
          }
          return ok;
        },
        std::move(encoder));
    if (!init_res.ok()) {
      return init_res;
    }
    *out_sender = std::move(sender);
    if (out_dev_name != nullptr) {
      *out_dev_name = std::move(dev_name);
    }
    return common::Result::Ok();
  };

  for (size_t i = 0; i < displays.size(); ++i) {
    const auto& disp = displays[i];
    auto ch_res = mux->OpenMediaChannel();
    if (!ch_res) {
      rollback_videos();
      return std::unexpected(ch_res.error());
    }
    auto bound_ch = *ch_res;
    built.allocated_channels.push_back(bound_ch->LocalChannelId());

    const auto [raw_w, raw_h] = is_vr_session
                                    ? NormalizeVrResolution(disp.width, disp.height)
                                    : ClampDesktopResolution(disp.width, disp.height);
    const uint32_t aligned_w = static_cast<uint32_t>(
        media::video::AADTProcessorHelper::AlignValue(
            static_cast<int32_t>(raw_w),
            media::video::AADTProcessorHelper::kDesktopCodecAlignment));
    const uint32_t aligned_h = static_cast<uint32_t>(
        media::video::AADTProcessorHelper::AlignValue(
            static_cast<int32_t>(raw_h),
            media::video::AADTProcessorHelper::kDesktopCodecAlignment));
    const uint32_t effective_fps = NormalizeDesktopFps(static_cast<int32_t>(disp.fps));
    const uint32_t effective_kbps =
        ClampDesktopBitrateKbps(disp.bitrate_kbps, conn_type, config_json, pc_is_wired_lan);

    const std::string sid = "vid_" + protocol::GenerateRandomId(kDefaultIdLength);
    const std::string desc =
        disp.display_id.empty() ? ("display_" + std::to_string(i)) : disp.display_id;
    if (raw_w != disp.width || raw_h != disp.height || effective_fps != disp.fps) {
      OPENPICO_LOG_WARN(
          "Normalized display '{}' video params from {}x{}@{}fps to {}x{}@{}fps (aligned {}x{})",
          desc, disp.width, disp.height, disp.fps, raw_w, raw_h, effective_fps, aligned_w,
          aligned_h);
    }
    if (disp.bitrate_kbps > 0U && effective_kbps != disp.bitrate_kbps) {
      if (conn_type == common::ConnectionType::kTcp && !pc_is_wired_lan) {
        OPENPICO_LOG_INFO(
            "Capped display '{}' bitrate from {} kbps to {} kbps (conn_type={}, "
            "pc_wired=false -> dual-Wi-Fi cap {} kbps)",
            desc, disp.bitrate_kbps, effective_kbps, static_cast<int>(conn_type),
            kMaxDualWifiDesktopBitrateKbps);
      } else {
        OPENPICO_LOG_INFO(
            "Capped display '{}' bitrate from {} kbps to {} kbps (conn_type={}, pc_wired={})",
            desc, disp.bitrate_kbps, effective_kbps, static_cast<int>(conn_type),
            pc_is_wired_lan);
      }
    }

    media::video::VideoEncoderParams effective_params{};
    effective_params.codec = disp.codec;
    effective_params.bit_depth = disp.bit_depth;
    effective_params.width = aligned_w;
    effective_params.height = aligned_h;
    effective_params.fps = effective_fps;
    effective_params.target_kbps = effective_kbps;
    effective_params.low_latency = true;
    effective_params.full_range = disp.full_range.value_or(json_color.full_range.value_or(true));
    effective_params.allow_software_fallback = config_.allow_software_fallback;

    // Resolve HDR10 PQ BT.2020 colorimetry (strictly preserving SDR BT.709 Full-Range default).
    if (disp.color_space == media::video::VideoColorSpace::kHdr10PqBt2020) {
      if (effective_params.bit_depth == common::VideoBitDepth::k10Bit) {
        effective_params.color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
      } else if (effective_params.codec == common::VideoCodecType::kH265 ||
                 effective_params.codec == common::VideoCodecType::kAv1) {
        effective_params.bit_depth = common::VideoBitDepth::k10Bit;
        effective_params.color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
      } else {
        effective_params.color_space = media::video::VideoColorSpace::kSdrBt709;
      }
    } else if (json_color.color_space == media::video::VideoColorSpace::kHdr10PqBt2020 &&
               effective_params.bit_depth == common::VideoBitDepth::k10Bit &&
               effective_params.codec != common::VideoCodecType::kH264) {
      effective_params.color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
    } else {
      effective_params.color_space = media::video::VideoColorSpace::kSdrBt709;
    }

    if (disp.hdr_metadata.has_value()) {
      effective_params.hdr_metadata = *disp.hdr_metadata;
    } else if (json_color.hdr_metadata.has_value()) {
      effective_params.hdr_metadata = *json_color.hdr_metadata;
    }

    std::shared_ptr<media::video::VideoSendStream> sender;
    std::string dev_name;
    common::Result vs_res = try_create_video_stream(
        effective_params, sid, desc, disp.package_type, bound_ch, &sender, &dev_name);
    if (!vs_res.ok() && effective_params.codec != common::VideoCodecType::kH264) {
      OPENPICO_LOG_WARN(
          "Display '{}' encoder init failed for codec={} ({}x{}@{}fps, err={}); "
          "falling back to H264",
          desc, static_cast<int>(effective_params.codec), aligned_w, aligned_h, effective_fps,
          vs_res.ToString());
      effective_params.codec = common::VideoCodecType::kH264;
      effective_params.bit_depth = common::VideoBitDepth::k8Bit;
      effective_params.color_space = media::video::VideoColorSpace::kSdrBt709;
      effective_params.full_range = disp.full_range.value_or(json_color.full_range.value_or(true));
      effective_params.hdr_metadata = {};
      vs_res = try_create_video_stream(effective_params, sid, desc, disp.package_type, bound_ch,
                                       &sender, &dev_name);
      if (vs_res.ok()) {
        OPENPICO_LOG_INFO("display streaming fallback to H264 succeeded for '{}'", desc);
      }
    }
    if (!vs_res.ok()) {
      rollback_videos();
      return std::unexpected(vs_res);
    }

    const auto backend = sender->ActiveBackend();
    if (backend == media::video::EncoderBackendType::kSoftware) {
      OPENPICO_LOG_WARN(
          "Video stream '{}' (display='{}') initialized with SOFTWARE fallback '{}' "
          "(codec={}, render={}x{}, aligned={}x{}, fps={}, kbps={}, ch={}) — "
          "hardware GPU encode unavailable or rejected params!",
          sid, desc, dev_name, static_cast<int>(effective_params.codec), raw_w, raw_h, aligned_w,
          aligned_h, effective_fps, effective_kbps,
          static_cast<unsigned>(bound_ch->LocalChannelId()));
    } else {
      OPENPICO_LOG_INFO(
          "Video stream '{}' initialized (display='{}', backend={}, device='{}', codec={}, "
          "bit_depth={}, render={}x{}, aligned={}x{}, fps={}, kbps={}, ch={})",
          sid, desc, media::video::ToString(backend), dev_name,
          static_cast<int>(effective_params.codec), static_cast<int>(effective_params.bit_depth),
          raw_w, raw_h, aligned_w, aligned_h, effective_fps, effective_kbps,
          static_cast<unsigned>(bound_ch->LocalChannelId()));
    }
    if (built.encoder_device_name.empty()) {
      built.encoder_device_name = std::move(dev_name);
      built.encoder_backend_name = std::string(media::video::ToString(backend));
    }

    // Wire reverse 0xBD 0x01 IDR keyframe control packets directly into VideoSendStream.
    std::weak_ptr<media::video::VideoSendStream> weak_sender = sender;
    bound_ch->SetReceiveCallback([weak_sender](std::vector<std::byte> ctrl_pkt) {
      if (auto locked = weak_sender.lock()) {
        (void)locked->OnControlPacket(ctrl_pkt, base::TimestampMs());
      }
    });

    common::VideoStream vs_proto{};
    vs_proto.stream_id = sid;
    vs_proto.description = desc;
    vs_proto.video_codec_config.codec_type = effective_params.codec;
    vs_proto.video_codec_config.bit_depth = effective_params.bit_depth;
    vs_proto.video_codec_config.width = static_cast<int32_t>(aligned_w);
    vs_proto.video_codec_config.height = static_cast<int32_t>(aligned_h);
    vs_proto.video_codec_config.fps = static_cast<int32_t>(effective_fps);
    vs_proto.video_codec_config.bitrate_kbps = static_cast<int32_t>(effective_kbps);
    vs_proto.video_codec_config.slice_enabled = false;
    vs_proto.connection_config.connection_type = conn_type;
    vs_proto.connection_config.direction = common::Direction::kSend;
    vs_proto.connection_config.channel = bound_ch->LocalChannelId();
    vs_proto.package_config.package_type = disp.package_type;
    vs_proto.render_width = static_cast<int32_t>(raw_w);
    vs_proto.render_height = static_cast<int32_t>(raw_h);
    vs_proto.effective_width = static_cast<int32_t>(raw_w);
    vs_proto.effective_height = static_cast<int32_t>(raw_h);
    built.protos.push_back(std::move(vs_proto));

    built.total_ceiling_kbps += static_cast<int32_t>(effective_kbps);
    built.entries.push_back(VideoStreamEntry{
        .stream_id = sid,
        .display_id = desc,
        .codec = effective_params.codec,
        .bit_depth = effective_params.bit_depth,
        .color_space = effective_params.color_space,
        .backend = backend,
        .requested_kbps = disp.bitrate_kbps,
        .ceiling_kbps = static_cast<int32_t>(effective_kbps),
        .render_width = raw_w,
        .render_height = raw_h,
        .aligned_width = aligned_w,
        .aligned_height = aligned_h,
        .channel = std::move(bound_ch),
        .sender = std::move(sender),
        .scale_mutex = std::make_shared<std::mutex>(),
        .scale_scratch = std::make_shared<std::vector<uint8_t>>(),
        .mismatch_warn_count = std::make_shared<std::atomic<uint64_t>>(0U),
    });
  }

  return built;
}

std::expected<common::SessionParam, common::Result> StreamingSessionRuntime::StartSession(
    std::shared_ptr<protocol::PeerServiceConnection> conn,
    const SessionStartOptions& options) {
  if (!conn || !conn->Multiplexer()) {
    return std::unexpected(common::errors::service::kStreamingSessionWithNoConnection.ToResult());
  }
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->shutting_down) {
      return std::unexpected(common::errors::service::kInvalidStreamingSession.ToResult());
    }
  }
  if (!IsInitialized()) {
    if (const auto init_res = Init(); !init_res.ok()) {
      return std::unexpected(init_res);
    }
  }
  ResetLocked();

  auto mux = conn->Multiplexer();
  const common::ConnectionType conn_type = conn->ConnectionType();
  const bool pc_is_wired_lan = config_.pc_is_wired_lan_override.value_or(
      IsPcWiredLan(conn->LocalEndpoint().host));
  common::SessionParam local_param{};
  local_param.session_id =
      options.session_id.empty() ? protocol::GenerateRandomId(kDefaultIdLength)
                                 : options.session_id;
  local_param.description = options.description;
  local_param.connection_type = conn_type;

  std::vector<VideoDisplayRequest> displays = options.displays;
  if (displays.empty()) {
    displays.push_back(VideoDisplayRequest{.display_id = "display_0"});
  }

  const bool is_vr_session = IsVrSessionDescription(options.description);
  auto built_videos = BuildVideoStreams(mux, conn_type, displays, options.config_json,
                                        pc_is_wired_lan, is_vr_session);
  if (!built_videos.has_value()) {
    return std::unexpected(built_videos.error());
  }

  std::vector<VideoStreamEntry> created_videos = std::move(built_videos->entries);
  std::vector<uint8_t> allocated_channels = std::move(built_videos->allocated_channels);
  local_param.video_streams = std::move(built_videos->protos);
  std::string encoder_name = std::move(built_videos->encoder_device_name);
  std::string encoder_backend_name = std::move(built_videos->encoder_backend_name);
  const int32_t total_ceiling_kbps = built_videos->total_ceiling_kbps;

  std::shared_ptr<protocol::BoundMediaChannel> audio_send_ch;
  std::shared_ptr<media::audio::AudioSendStream> audio_sender;
  std::shared_ptr<protocol::BoundMediaChannel> audio_recv_ch;
  std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
  std::shared_ptr<media::audio::AudioSink> audio_sink;
  std::shared_ptr<protocol::BoundMediaChannel> event_ch;
  std::shared_ptr<protocol::EventStream> event_stream;
  std::shared_ptr<protocol::UdpProbeSession> udp_probe;

  auto rollback_channels = [&]() {
    if (udp_probe) {
      udp_probe->Stop();
    }
    if (event_stream) {
      event_stream->SetNotifyEventCallback(nullptr);
      event_stream->Stop();
    }
    if (audio_recv_ch) {
      audio_recv_ch->SetReceiveCallback(nullptr);
    }
    if (audio_sender) {
      audio_sender->SetSendCallback(nullptr);
      audio_sender->Reset();
    }
    if (audio_receiver) {
      audio_receiver->Reset();
    }
    if (audio_sink) {
      audio_sink->Stop();
      audio_sink->Reset();
    }
    for (auto& ve : created_videos) {
      if (ve.channel) ve.channel->SetReceiveCallback(nullptr);
      if (ve.sender) ve.sender->Shutdown();
    }
    for (uint8_t ch : allocated_channels) {
      (void)mux->ReleaseChannel(ch);
    }
  };

  // Audio Send Stream (Host speaker -> HMD, 0-byte header 48kHz/2ch/S16LE PCM)
  const common::AudioCodecConfig pcm_fmt = media::audio::DefaultPcmCodecConfig();
  if (options.enable_audio_send) {
    auto ch_res = mux->OpenMediaChannel();
    if (!ch_res) {
      rollback_channels();
      return std::unexpected(ch_res.error());
    }
    audio_send_ch = *ch_res;
    allocated_channels.push_back(audio_send_ch->LocalChannelId());

    common::AudioStream as_param{};
    as_param.stream_id = "aud_tx_" + protocol::GenerateRandomId(kDefaultIdLength);
    as_param.audio_codec_config = pcm_fmt;
    as_param.connection_config.connection_type = conn_type;
    as_param.connection_config.direction = common::Direction::kSend;
    as_param.connection_config.channel = audio_send_ch->LocalChannelId();
    as_param.package_config.package_type = common::PackageType::kDynamic;

    audio_sender = std::make_shared<media::audio::AudioSendStream>();
    if (const auto res = audio_sender->SetLocalParam(as_param); !res.ok()) {
      rollback_channels();
      return std::unexpected(res);
    }
    audio_sender->SetSendCallback(
        [audio_send_ch](uint8_t /*ch*/, base::DataBuffer payload) -> bool {
          return audio_send_ch->SendMedia(payload.ToVector());
        });
    local_param.audio_streams.push_back(std::move(as_param));
  }

  // Audio Receive Stream (HMD mic -> Host virtual mic, 0-byte header 48kHz/2ch/S16LE PCM)
  if (options.enable_audio_recv) {
    auto ch_res = mux->OpenMediaChannel();
    if (!ch_res) {
      rollback_channels();
      return std::unexpected(ch_res.error());
    }
    audio_recv_ch = *ch_res;
    allocated_channels.push_back(audio_recv_ch->LocalChannelId());

    common::AudioStream ar_param{};
    ar_param.stream_id = "aud_rx_" + protocol::GenerateRandomId(kDefaultIdLength);
    ar_param.audio_codec_config = pcm_fmt;
    ar_param.connection_config.connection_type = conn_type;
    ar_param.connection_config.direction = common::Direction::kReceive;
    ar_param.connection_config.channel = audio_recv_ch->LocalChannelId();
    ar_param.package_config.package_type = common::PackageType::kDynamic;

    audio_sink = std::make_shared<media::audio::AudioSink>(config_.custom_audio_clock);
    if (!audio_sink->Init(pcm_fmt)) {
      rollback_channels();
      return std::unexpected(common::errors::service::kInitAudioSinkFailed.ToResult());
    }
    audio_sink->Start();

    audio_receiver = std::make_shared<media::audio::AudioReceiveStream>();
    if (const auto res = audio_receiver->SetLocalParam(ar_param); !res.ok()) {
      rollback_channels();
      return std::unexpected(res);
    }
    audio_receiver->AttachSink(audio_sink);

    std::weak_ptr<media::audio::AudioReceiveStream> weak_rx = audio_receiver;
    const uint8_t local_rx_ch = audio_recv_ch->LocalChannelId();
    audio_recv_ch->SetReceiveCallback([weak_rx, local_rx_ch](std::vector<std::byte> raw_pcm) {
      if (auto locked = weak_rx.lock()) {
        (void)locked->OnReceiveMediaData(local_rx_ch, raw_pcm);
      }
    });
    local_param.audio_streams.push_back(std::move(ar_param));
  }

  // Session EventStream (ch=E over reliable TCP3/USB2 using EventServer 0x20C9)
  if (options.enable_event_stream) {
    auto ch_res = mux->OpenMediaChannel();
    if (!ch_res) {
      rollback_channels();
      return std::unexpected(ch_res.error());
    }
    event_ch = *ch_res;
    allocated_channels.push_back(event_ch->LocalChannelId());

    event_stream = std::make_shared<protocol::EventStream>(task_queue_, event_ch);
    std::weak_ptr<SharedState> weak_state = state_;
    event_stream->SetNotifyEventCallback([weak_state](const ps_rpc::EventMessage& ev) {
      auto st = weak_state.lock();
      if (!st) {
        return;
      }
      EventStreamNotifyCallback cb;
      {
        std::lock_guard<std::mutex> lock(st->mutex);
        cb = st->event_stream_notify_cb;
      }
      if (cb) {
        cb(ev);
      }
    });
    if (const auto es_res = event_stream->Start(); !es_res.ok()) {
      rollback_channels();
      return std::unexpected(es_res);
    }
    local_param.event_streams.push_back(event_stream->LocalConfig());
  }

  // Optional out-of-band UDP probe ("PUPB") for TCP3 ABR sessions
  if (options.enable_udp_probe && config_.enable_udp_probe &&
      conn_type == common::ConnectionType::kTcp) {
    udp_probe = std::make_shared<protocol::UdpProbeSession>(task_queue_);
    const uint64_t nonce = protocol::GenerateUdpProbeNonce();
    if (udp_probe->Start(nonce, /*is_initiator=*/true, config_.udp_probe_bind_host, 0U)) {
      local_param.udp_probe.port = udp_probe->LocalPort();
      local_param.udp_probe.nonce = udp_probe->Nonce();
      local_param.udp_probe.version = protocol::kUdpProbeVersion;
      local_param.has_udp_probe = true;
    } else {
      udp_probe.reset();
    }
  }

  // Flush any stale pre-session queued media packets before arming ABR.
  if (!created_videos.empty() && created_videos.front().channel) {
    const size_t flushed = created_videos.front().channel->DropQueuedMedia(/*skip_front=*/true);
    if (flushed > 0U) {
      OPENPICO_LOG_INFO("Flushed {} stale queued media packet(s) before starting session ABR",
                        flushed);
    }
  }

  uint32_t max_render_w = 0U;
  uint32_t max_render_h = 0U;
  uint64_t max_render_area = 0U;
  for (const auto& ve : created_videos) {
    const uint64_t area =
        static_cast<uint64_t>(ve.render_width) * static_cast<uint64_t>(ve.render_height);
    if (area > max_render_area ||
        (area == max_render_area &&
         std::max(ve.render_width, ve.render_height) > std::max(max_render_w, max_render_h))) {
      max_render_w = ve.render_width;
      max_render_h = ve.render_height;
      max_render_area = area;
    }
  }

  // Parse ABR config from top-level, nested "game", and nested "desktop" JSON sections.
  const media::video::AbrConfig abr_cfg = ParseDesktopAbrConfig(
      options.config_json, options.description, conn_type, max_render_w, max_render_h,
      pc_is_wired_lan);

  const bool user_bypass =
      audio_device_mgr_ ? audio_device_mgr_->ConfigState().bypass : false;
  if (audio_sender) {
    audio_sender->EnableBypass(user_bypass);
  }
  if (audio_receiver) {
    audio_receiver->EnableBypass(user_bypass);
  }

  const int64_t pre_session_ka_ts = conn ? conn->LastKeepAliveMs() : -1;
  bool start_abr_timer = false;
  int32_t abr_target_kbps = 0;
  int32_t abr_floor_kbps = 0;
  {
    const int64_t now_ms = base::TimestampMs();
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->session_epoch;
    state_->active = true;
    state_->connection = std::move(conn);
    state_->local_param = local_param;
    state_->encoder_device_name = std::move(encoder_name);
    state_->encoder_backend_name = std::move(encoder_backend_name);
    state_->video_streams = std::move(created_videos);
    state_->audio_send_channel = std::move(audio_send_ch);
    state_->audio_recv_channel = std::move(audio_recv_ch);
    state_->audio_sender = std::move(audio_sender);
    state_->audio_receiver = std::move(audio_receiver);
    state_->audio_sink = std::move(audio_sink);
    state_->event_channel = std::move(event_ch);
    state_->event_stream = std::move(event_stream);
    state_->udp_probe = std::move(udp_probe);
    state_->tcp_info_tracker.Reset();
    state_->last_logged_abr_state = media::video::AbrState::kNormal;
    state_->last_logged_skip_encode = false;
    state_->abr_timer_running = false;
    state_->hmd_screen_on = true;
    state_->user_audio_bypass = user_bypass;
    state_->screen_off_audio_paused = false;
    state_->pc_is_wired_lan = pc_is_wired_lan;
    state_->abr_grace_until_ms = now_ms + std::max<int64_t>(0, config_.abr_startup_grace_ms);
    state_->last_consumed_ka_ts_ms = (pre_session_ka_ts > 0) ? pre_session_ka_ts : -1;
    state_->latest_qos_rx_kbps = 0;
    state_->latest_qos_ts_ms = -1;
    state_->latest_hmd_decode_ms = 0;
    state_->latest_hmd_decode_ts_ms = -1;
    state_->latest_hmd_stream_decode_ms.clear();
    state_->abr.SetConfig(abr_cfg);
    state_->abr.SetEnabled(abr_cfg.auto_bitrate, total_ceiling_kbps,
                           conn_type == common::ConnectionType::kTcp, now_ms);
    start_abr_timer = state_->abr.IsEnabled();
    state_->abr_timer_running = start_abr_timer;
    abr_target_kbps = state_->abr.TargetKbps();
    abr_floor_kbps = state_->abr.FloorKbps();
  }

  OPENPICO_LOG_INFO(
      "ABR {} for '{}' session (conn_type={}, pc_wired={}, ceiling={} kbps, target={} kbps, "
      "floor={} kbps)",
      start_abr_timer ? "enabled" : "disabled", options.description, static_cast<int>(conn_type),
      pc_is_wired_lan, total_ceiling_kbps, abr_target_kbps, abr_floor_kbps);

  if (!options.config_json.empty()) {
    (void)ApplyAudioConfigJson(options.config_json);
  }
  if (start_abr_timer) {
    ScheduleAbrTick(state_, task_queue_, config_.abr_tick_interval_ms);
  }

  return local_param;
}

std::expected<common::SessionParam, common::Result>
StreamingSessionRuntime::ReconfigureVideoStreams(
    const std::vector<VideoDisplayRequest>& displays, std::string_view config_json) {
  if (displays.empty()) {
    return std::unexpected(common::errors::service::kInvalidStreamingContentParam.ToResult());
  }
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);

  std::shared_ptr<protocol::PeerServiceConnection> conn;
  common::ConnectionType conn_type = common::ConnectionType::kUndefined;
  std::string session_desc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->shutting_down || !state_->active || !state_->connection ||
        !state_->connection->Multiplexer()) {
      return std::unexpected(common::errors::service::kInvalidStreamingSession.ToResult());
    }
    conn = state_->connection;
    conn_type = conn->ConnectionType();
    session_desc = state_->local_param.description;
  }

  auto mux = conn->Multiplexer();
  const bool pc_is_wired_lan = config_.pc_is_wired_lan_override.value_or(
      IsPcWiredLan(conn->LocalEndpoint().host));
  const bool is_vr_session = IsVrSessionDescription(session_desc);
  auto built = BuildVideoStreams(mux, conn_type, displays, config_json, pc_is_wired_lan,
                                 is_vr_session);
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }

  // Flush stale pre-reconfigure queued media BEFORE arming ABR so millisecond-1 ticks cannot
  // cliff-dive on packets left over from the previous video stream.
  std::shared_ptr<protocol::BoundMediaChannel> first_new_ch =
      built->entries.empty() ? nullptr : built->entries.front().channel;
  if (first_new_ch) {
    const size_t flushed = first_new_ch->DropQueuedMedia(/*skip_front=*/true);
    if (flushed > 0U) {
      OPENPICO_LOG_INFO("Flushed {} stale queued media packet(s) before reconfiguring ABR",
                        flushed);
    }
  }

  uint32_t max_render_w = 0U;
  uint32_t max_render_h = 0U;
  uint64_t max_render_area = 0U;
  for (const auto& ve : built->entries) {
    const uint64_t area =
        static_cast<uint64_t>(ve.render_width) * static_cast<uint64_t>(ve.render_height);
    if (area > max_render_area ||
        (area == max_render_area &&
         std::max(ve.render_width, ve.render_height) > std::max(max_render_w, max_render_h))) {
      max_render_w = ve.render_width;
      max_render_h = ve.render_height;
      max_render_area = area;
    }
  }

  const media::video::AbrConfig abr_cfg = ParseDesktopAbrConfig(
      config_json, session_desc, conn_type, max_render_w, max_render_h, pc_is_wired_lan);

  const int64_t pre_reconfig_ka_ts = conn ? conn->LastKeepAliveMs() : -1;
  std::vector<VideoStreamEntry> old_videos;
  common::SessionParam updated_param{};
  bool should_start_abr_timer = false;
  int32_t abr_target_kbps = 0;
  int32_t abr_floor_kbps = 0;
  bool abr_enabled = false;
  {
    const int64_t now_ms = base::TimestampMs();
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active || state_->connection != conn) {
      for (auto& ve : built->entries) {
        if (ve.channel) ve.channel->SetReceiveCallback(nullptr);
        if (ve.sender) ve.sender->Shutdown();
      }
      for (uint8_t ch : built->allocated_channels) {
        (void)mux->ReleaseChannel(ch);
      }
      return std::unexpected(common::errors::service::kInvalidStreamingSession.ToResult());
    }

    old_videos = std::move(state_->video_streams);
    state_->video_streams = std::move(built->entries);
    state_->local_param.video_streams = std::move(built->protos);
    if (!built->encoder_device_name.empty()) {
      state_->encoder_device_name = std::move(built->encoder_device_name);
      state_->encoder_backend_name = std::move(built->encoder_backend_name);
    }
    // New video channels await remote channel ID binding from SetStreamingSessionParamResponse.
    state_->media_ready = false;
    state_->pc_is_wired_lan = pc_is_wired_lan;
    state_->tcp_info_tracker.Reset();
    state_->last_logged_abr_state = media::video::AbrState::kNormal;
    state_->last_logged_skip_encode = false;
    state_->abr_grace_until_ms = now_ms + std::max<int64_t>(0, config_.abr_startup_grace_ms);
    state_->last_consumed_ka_ts_ms = (pre_reconfig_ka_ts > 0) ? pre_reconfig_ka_ts : -1;

    state_->abr.SetConfig(abr_cfg);
    state_->abr.SetEnabled(abr_cfg.auto_bitrate, built->total_ceiling_kbps,
                           conn_type == common::ConnectionType::kTcp, now_ms);
    abr_enabled = state_->abr.IsEnabled();
    abr_target_kbps = state_->abr.TargetKbps();
    abr_floor_kbps = state_->abr.FloorKbps();
    if (abr_enabled && !state_->abr_timer_running) {
      state_->abr_timer_running = true;
      should_start_abr_timer = true;
    } else if (!abr_enabled) {
      state_->abr_timer.Cancel();
      state_->abr_timer_running = false;
    }
    updated_param = state_->local_param;
  }

  for (auto& ve : old_videos) {
    if (ve.channel) {
      ve.channel->SetReceiveCallback(nullptr);
      (void)mux->ReleaseChannel(ve.channel->LocalChannelId());
    }
    if (ve.sender) {
      ve.sender->Shutdown();
    }
  }
  if (first_new_ch) {
    const size_t post_flushed = first_new_ch->DropQueuedMedia(/*skip_front=*/true);
    if (post_flushed > 0U) {
      OPENPICO_LOG_INFO("Flushed {} trailing old-stream packet(s) after video reconfigure",
                        post_flushed);
    }
  }

  OPENPICO_LOG_INFO(
      "Reconfigured {} video stream(s) in-place (preserving audio/EventStream/UDP probe; "
      "ABR={}, pc_wired={}, ceiling={} kbps, target={} kbps, floor={} kbps)",
      updated_param.video_streams.size(), abr_enabled ? "enabled" : "disabled", pc_is_wired_lan,
      built->total_ceiling_kbps, abr_target_kbps, abr_floor_kbps);

  if (should_start_abr_timer) {
    ScheduleAbrTick(state_, task_queue_, config_.abr_tick_interval_ms);
  }
  return updated_param;
}

common::Result StreamingSessionRuntime::ApplyRemoteSessionParam(
    const common::SessionParam& remote_param) {
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::shared_ptr<protocol::UdpProbeSession> udp_probe;
  std::shared_ptr<media::audio::AudioSendStream> audio_sender;
  std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
  bool should_start_audio = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->shutting_down || !state_->active) {
      return common::errors::service::kInvalidStreamingSession.ToResult();
    }
    state_->remote_param = remote_param;
    conn = state_->connection;
    udp_probe = state_->udp_probe;
    audio_sender = state_->audio_sender;
    audio_receiver = state_->audio_receiver;

    // Bind remote video channels (by stream_id, else positional)
    for (size_t i = 0; i < state_->video_streams.size(); ++i) {
      auto& ve = state_->video_streams[i];
      uint8_t remote_ch = protocol::kInvalidChannelId;
      for (const auto& rv : remote_param.video_streams) {
        if (!rv.stream_id.empty() && rv.stream_id == ve.stream_id) {
          remote_ch = static_cast<uint8_t>(rv.connection_config.channel);
          break;
        }
      }
      if (!protocol::IsDynamicChannelId(remote_ch) && i < remote_param.video_streams.size()) {
        remote_ch = static_cast<uint8_t>(remote_param.video_streams[i].connection_config.channel);
      }
      if (protocol::IsDynamicChannelId(remote_ch) && ve.channel) {
        ve.channel->SetRemoteChannelId(remote_ch);
      }
    }

    // Bind remote audio channels (allow rebinding on in-place video reconfigure without
    // restarting live audio capture/render).
    bool bound_audio_send = false;
    bool bound_audio_recv = false;
    for (const auto& ra : remote_param.audio_streams) {
      const auto ch = static_cast<uint8_t>(ra.connection_config.channel);
      if (!protocol::IsDynamicChannelId(ch)) {
        continue;
      }
      const bool matches_send =
          (state_->audio_sender != nullptr &&
           (ra.stream_id == state_->audio_sender->LocalParam().stream_id ||
            ra.connection_config.direction == common::Direction::kReceive ||
            ra.connection_config.direction == common::Direction::kSendAndReceive));
      if (matches_send && state_->audio_send_channel && !bound_audio_send) {
        state_->audio_send_channel->SetRemoteChannelId(ch);
        (void)state_->audio_sender->SetRemoteParam(ra);
        bound_audio_send = true;
      }
      const bool matches_recv =
          (state_->audio_receiver != nullptr &&
           (ra.stream_id == state_->audio_receiver->LocalParam().stream_id ||
            ra.connection_config.direction == common::Direction::kSend ||
            ra.connection_config.direction == common::Direction::kSendAndReceive));
      if (matches_recv && state_->audio_recv_channel && !bound_audio_recv) {
        state_->audio_recv_channel->SetRemoteChannelId(ch);
        (void)state_->audio_receiver->SetRemoteParam(ra);
        bound_audio_recv = true;
      }
    }

    // Bind remote EventStream channel
    if (state_->event_channel && !remote_param.event_streams.empty()) {
      const auto remote_es_ch =
          static_cast<uint8_t>(remote_param.event_streams[0].connection_config.channel);
      if (protocol::IsDynamicChannelId(remote_es_ch)) {
        state_->event_channel->SetRemoteChannelId(remote_es_ch);
      }
    }

    if (!state_->audio_started) {
      state_->audio_started = true;
      should_start_audio = true;
    }
  }

  if (udp_probe && remote_param.has_udp_probe && remote_param.udp_probe.port > 0U && conn) {
    const std::string peer_host = conn->RemoteEndpoint().host;
    if (!peer_host.empty()) {
      udp_probe->ConfigureRemote(peer_host,
                                 static_cast<uint16_t>(remote_param.udp_probe.port));
    }
  }

  if (should_start_audio && audio_backend_) {
    const auto audio_cfg = audio_device_mgr_->ConfigState();
    if (audio_sender) {
      std::weak_ptr<media::audio::AudioSendStream> weak_tx = audio_sender;
      (void)audio_backend_->StartSpeakerCapture(
          audio_cfg.output, [weak_tx](std::span<const int16_t> samples) {
            if (auto locked = weak_tx.lock()) {
              (void)locked->OnCapturedSamples(samples, media::audio::kDefaultSampleRateHz);
            }
          });
    }
    if (audio_receiver) {
      std::weak_ptr<media::audio::AudioReceiveStream> weak_rx = audio_receiver;
      (void)audio_backend_->StartVirtualMicrophone(
          audio_cfg.change_default_mic, [weak_rx](std::span<int16_t> out_samples) {
            if (auto locked = weak_rx.lock()) {
              (void)locked->PullRenderedSamples(out_samples);
            } else {
              std::fill(out_samples.begin(), out_samples.end(), static_cast<int16_t>(0));
            }
          });
      audio_device_mgr_->ApplyCachedMicrophoneVolumeAndMute();
    }
  }

  {
    const int64_t now_ms = base::TimestampMs();
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active) {
      state_->media_ready = true;
      state_->abr_grace_until_ms =
          std::max(state_->abr_grace_until_ms,
                   now_ms + std::max<int64_t>(0, config_.abr_startup_grace_ms));
    }
  }

  return common::Result::Ok();
}

void StreamingSessionRuntime::Reset() {
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
  ResetLocked();
}

void StreamingSessionRuntime::ResetLocked() {
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::vector<VideoStreamEntry> videos;
  std::shared_ptr<protocol::BoundMediaChannel> audio_send_ch;
  std::shared_ptr<protocol::BoundMediaChannel> audio_recv_ch;
  std::shared_ptr<media::audio::AudioSendStream> audio_sender;
  std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
  std::shared_ptr<media::audio::AudioSink> audio_sink;
  std::shared_ptr<protocol::BoundMediaChannel> event_ch;
  std::shared_ptr<protocol::EventStream> event_stream;
  std::shared_ptr<protocol::UdpProbeSession> udp_probe;
  bool stop_audio = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->session_epoch;
    state_->abr_timer.Cancel();
    state_->abr_timer_running = false;
    state_->active = false;
    stop_audio = state_->audio_started;
    state_->audio_started = false;
    state_->media_ready = false;
    conn = std::move(state_->connection);
    videos = std::move(state_->video_streams);
    audio_send_ch = std::move(state_->audio_send_channel);
    audio_recv_ch = std::move(state_->audio_recv_channel);
    audio_sender = std::move(state_->audio_sender);
    audio_receiver = std::move(state_->audio_receiver);
    audio_sink = std::move(state_->audio_sink);
    event_ch = std::move(state_->event_channel);
    event_stream = std::move(state_->event_stream);
    udp_probe = std::move(state_->udp_probe);
    state_->local_param = {};
    state_->remote_param = {};
    state_->encoder_device_name.clear();
    state_->encoder_backend_name.clear();
    state_->hmd_screen_on = true;
    state_->screen_off_audio_paused = false;
    state_->abr_grace_until_ms = 0;
    state_->last_consumed_ka_ts_ms = -1;
    state_->latest_hmd_decode_ms = 0;
    state_->latest_hmd_decode_ts_ms = -1;
    state_->latest_hmd_stream_decode_ms.clear();
    state_->abr.SetEnabled(false, 0, false, base::TimestampMs());
  }

  if (stop_audio) {
    if (audio_device_mgr_) {
      (void)audio_device_mgr_->ResetSpeakerDeviceSelect();
      (void)audio_device_mgr_->ResetMicrophoneDeviceSelect();
    }
    if (audio_backend_) {
      audio_backend_->StopSpeakerCapture();
      audio_backend_->StopVirtualMicrophone();
    }
  }
  if (udp_probe) {
    udp_probe->Stop();
  }
  if (event_stream) {
    event_stream->Stop();
  }
  if (audio_recv_ch) {
    audio_recv_ch->SetReceiveCallback(nullptr);
  }
  if (audio_sender) {
    audio_sender->SetSendCallback(nullptr);
    audio_sender->Reset();
  }
  if (audio_receiver) {
    audio_receiver->Reset();
  }
  if (audio_sink) {
    audio_sink->Stop();
    audio_sink->Reset();
  }

  auto mux = conn ? conn->Multiplexer() : nullptr;
  for (auto& ve : videos) {
    if (ve.channel) {
      ve.channel->SetReceiveCallback(nullptr);
      if (mux) (void)mux->ReleaseChannel(ve.channel->LocalChannelId());
    }
    if (ve.sender) {
      ve.sender->Shutdown();
    }
  }
  if (mux) {
    if (audio_send_ch) (void)mux->ReleaseChannel(audio_send_ch->LocalChannelId());
    if (audio_recv_ch) (void)mux->ReleaseChannel(audio_recv_ch->LocalChannelId());
    if (event_ch) (void)mux->ReleaseChannel(event_ch->LocalChannelId());
  }
}

std::optional<common::SessionParam> StreamingSessionRuntime::StopDisplayStreams(
    bool stop_all, const std::vector<std::string>& display_ids) {
  std::lock_guard<std::recursive_mutex> life_lock(state_->lifecycle_mutex);
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::vector<VideoStreamEntry> removed_videos;
  common::SessionParam result_param{};
  bool should_full_reset = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active) {
      return std::nullopt;
    }

    if (stop_all || display_ids.empty()) {
      result_param.session_id = state_->local_param.session_id;
      result_param.description = state_->local_param.description;
      result_param.connection_type = state_->local_param.connection_type;
      should_full_reset = true;
    } else {
      auto matches = [&](const std::string& display_id, const std::string& stream_id) {
        return std::find(display_ids.begin(), display_ids.end(), display_id) != display_ids.end() ||
               std::find(display_ids.begin(), display_ids.end(), stream_id) != display_ids.end();
      };

      std::vector<VideoStreamEntry> kept_videos;
      kept_videos.reserve(state_->video_streams.size());
      for (auto& ve : state_->video_streams) {
        if (matches(ve.display_id, ve.stream_id)) {
          removed_videos.push_back(std::move(ve));
        } else {
          kept_videos.push_back(std::move(ve));
        }
      }

      if (kept_videos.empty()) {
        state_->video_streams = std::move(removed_videos);
        removed_videos.clear();
        result_param.session_id = state_->local_param.session_id;
        result_param.description = state_->local_param.description;
        result_param.connection_type = state_->local_param.connection_type;
        should_full_reset = true;
      } else {
        state_->video_streams = std::move(kept_videos);
        auto& lp_vids = state_->local_param.video_streams;
        lp_vids.erase(std::remove_if(lp_vids.begin(), lp_vids.end(),
                                     [&](const common::VideoStream& vs) {
                                       return matches(vs.description, vs.stream_id);
                                     }),
                      lp_vids.end());
        conn = state_->connection;
        result_param = state_->local_param;
      }
    }
  }

  if (should_full_reset) {
    ResetLocked();
    return result_param;
  }

  auto mux = conn ? conn->Multiplexer() : nullptr;
  for (auto& ve : removed_videos) {
    if (ve.channel) {
      ve.channel->SetReceiveCallback(nullptr);
      if (mux) (void)mux->ReleaseChannel(ve.channel->LocalChannelId());
    }
    if (ve.sender) {
      ve.sender->Shutdown();
    }
  }
  return result_param;
}

common::Result StreamingSessionRuntime::SubmitVideoFrame(
    std::string_view stream_or_display_id, const media::video::RawVideoSurface& surface,
    const common::VideoFrameExtensionList& extensions) {
  std::shared_ptr<media::video::VideoSendStream> sender;
  std::string matched_display;
  uint32_t render_w = 0U;
  uint32_t render_h = 0U;
  uint32_t aligned_w = 0U;
  uint32_t aligned_h = 0U;
  std::shared_ptr<std::mutex> scale_mutex;
  std::shared_ptr<std::vector<uint8_t>> scale_scratch;
  std::shared_ptr<std::atomic<uint64_t>> mismatch_warn_count;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active || state_->video_streams.empty()) {
      return common::errors::service::kInvalidStreamingSession.ToResult();
    }
    const VideoStreamEntry* matched = nullptr;
    if (stream_or_display_id.empty()) {
      matched = &state_->video_streams.front();
    } else {
      for (const auto& ve : state_->video_streams) {
        if (ve.stream_id == stream_or_display_id || ve.display_id == stream_or_display_id) {
          matched = &ve;
          break;
        }
      }
      if (matched == nullptr && state_->video_streams.size() == 1U) {
        matched = &state_->video_streams.front();
      }
    }
    if (matched != nullptr) {
      sender = matched->sender;
      matched_display = matched->display_id;
      render_w = matched->render_width;
      render_h = matched->render_height;
      aligned_w = matched->aligned_width;
      aligned_h = matched->aligned_height;
      scale_mutex = matched->scale_mutex;
      scale_scratch = matched->scale_scratch;
      mismatch_warn_count = matched->mismatch_warn_count;
    }
  }
  if (!sender) {
    return common::errors::service::kInvalidVideoSource.ToResult();
  }

  // Safety net: if an incoming packed CPU surface exceeds the hardware encoder's aligned surface
  // dimensions, downscale cleanly to (render_w, render_h) preserving exact pixel format (never
  // downconverting 10-bit ABGR2101010 or FP16 RGBA16F surfaces into 8-bit BGRA!).
  const bool is_packed_32 =
      (surface.storage == media::video::RawVideoSurface::Storage::kCpuBgra ||
       surface.storage == media::video::RawVideoSurface::Storage::kCpuAbgr2101010);
  const bool is_packed_64 =
      (surface.storage == media::video::RawVideoSurface::Storage::kCpuRgba16F);
  if ((is_packed_32 || is_packed_64) && surface.plane_data[0] != nullptr && aligned_w > 0U &&
      aligned_h > 0U && render_w > 0U && render_h > 0U &&
      (surface.width > aligned_w || surface.height > aligned_h) && scale_mutex && scale_scratch) {
    if (mismatch_warn_count) {
      const uint64_t wcount = mismatch_warn_count->fetch_add(1U, std::memory_order_relaxed);
      if (wcount < 3U || (wcount % 120U) == 0U) {
        OPENPICO_LOG_WARN(
            "Video frame {}x{} for display='{}' exceeds encoder surface {}x{}; "
            "downscaling to {}x{}",
            surface.width, surface.height, matched_display, aligned_w, aligned_h, render_w,
            render_h);
      }
    }
    const uint64_t bpp = is_packed_64 ? 8ULL : 4ULL;
    const uint64_t min_src_stride = static_cast<uint64_t>(surface.width) * bpp;
    const uint64_t dst_stride_u64 = static_cast<uint64_t>(render_w) * bpp;
    const uint64_t dst_bytes_u64 = dst_stride_u64 * static_cast<uint64_t>(render_h);
    if (surface.width > 16384U || surface.height > 16384U || render_w > 16384U ||
        render_h > 16384U || dst_stride_u64 > std::numeric_limits<uint32_t>::max() ||
        dst_bytes_u64 == 0U || dst_bytes_u64 > (256ULL * 1024ULL * 1024ULL) ||
        (surface.stride[0] != 0U && static_cast<uint64_t>(surface.stride[0]) < min_src_stride)) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    std::lock_guard<std::mutex> slock(*scale_mutex);
    const size_t dst_bytes = static_cast<size_t>(dst_bytes_u64);
    scale_scratch->resize(dst_bytes);
    if (is_packed_64) {
      DownscalePacked64Nearest(surface.plane_data[0], surface.stride[0], surface.width,
                               surface.height, scale_scratch->data(), render_w, render_h);
    } else {
      DownscaleBgraNearest(surface.plane_data[0], surface.stride[0], surface.width,
                           surface.height, scale_scratch->data(), render_w, render_h);
    }
    media::video::RawVideoSurface scaled = surface;
    scaled.plane_data[0] = scale_scratch->data();
    scaled.stride[0] = static_cast<uint32_t>(dst_stride_u64);
    scaled.width = render_w;
    scaled.height = render_h;
    return sender->SubmitFrame(scaled, extensions, base::TimestampMs());
  }

  return sender->SubmitFrame(surface, extensions, base::TimestampMs());
}

void StreamingSessionRuntime::RequestAllKeyframes(bool arm_idr_gate) {
  std::vector<std::shared_ptr<media::video::VideoSendStream>> senders;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    senders.reserve(state_->video_streams.size());
    for (const auto& ve : state_->video_streams) {
      if (ve.sender) {
        senders.push_back(ve.sender);
      }
    }
  }
  const int64_t now_ms = base::TimestampMs();
  for (auto& sender : senders) {
    sender->RequestKeyframe(arm_idr_gate, now_ms);
  }
}

common::Result StreamingSessionRuntime::ApplyAudioConfigJson(std::string_view json_text) {
  if (!audio_device_mgr_) {
    return common::errors::service::kAudioDeviceModuleNotInited.ToResult();
  }
  // Extract optional nested "audio" object if full Connect config JSON was passed.
  std::string audio_json(json_text);
  const auto parsed = nlohmann::json::parse(json_text, nullptr, false);
  if (!parsed.is_discarded() && parsed.is_object()) {
    if (auto it = parsed.find("audio"); it != parsed.end() && it->is_object()) {
      audio_json = it->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
  }
  const auto res = audio_device_mgr_->ApplyChangeAudioConfigJson(audio_json);
  const auto cfg = audio_device_mgr_->ConfigState();

  std::shared_ptr<media::audio::AudioSendStream> sender;
  std::shared_ptr<media::audio::AudioReceiveStream> receiver;
  bool effective_bypass = cfg.bypass;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->user_audio_bypass = cfg.bypass;
    effective_bypass = state_->user_audio_bypass || state_->screen_off_audio_paused;
    sender = state_->audio_sender;
    receiver = state_->audio_receiver;
  }
  if (sender) {
    sender->EnableBypass(effective_bypass);
  }
  if (receiver) {
    receiver->EnableBypass(effective_bypass);
    receiver->SetMicMute(!cfg.mic_enabled);
    // Keep AudioReceiveStream at unity gain; mic_volume is applied in a single stage via
    // AudioDeviceManager -> IAudioBackend::SetMicVolume (avoiding vol^2 double-attenuation).
    receiver->SetMicVolume(1.0F);
  }
  return res;
}

void StreamingSessionRuntime::UpdateLiveVideoConfig(std::string_view merged_config_json) {
  struct BitrateUpdate {
    std::shared_ptr<media::video::VideoSendStream> sender;
    uint32_t target_kbps = 0U;
    uint32_t max_kbps = 0U;
  };

  std::vector<BitrateUpdate> updates;
  bool should_start_abr_timer = false;
  bool abr_enabled = false;
  int32_t total_ceiling_kbps = 0;
  int32_t abr_target_kbps = 0;
  bool any_changed = false;
  const int64_t now_ms = base::TimestampMs();

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active || state_->video_streams.empty() || !state_->connection) {
      return;
    }
    const common::ConnectionType conn_type = state_->connection->ConnectionType();
    const bool is_tcp = (conn_type == common::ConnectionType::kTcp);
    const bool pc_is_wired_lan = state_->pc_is_wired_lan;
    uint32_t max_render_w = 0U;
    uint32_t max_render_h = 0U;
    uint64_t max_render_area = 0U;
    for (const auto& ve : state_->video_streams) {
      const uint64_t area =
          static_cast<uint64_t>(ve.render_width) * static_cast<uint64_t>(ve.render_height);
      if (area > max_render_area ||
          (area == max_render_area &&
           std::max(ve.render_width, ve.render_height) > std::max(max_render_w, max_render_h))) {
        max_render_w = ve.render_width;
        max_render_h = ve.render_height;
        max_render_area = area;
      }
    }
    const media::video::AbrConfig new_abr_cfg = ParseDesktopAbrConfig(
        merged_config_json, state_->local_param.description, conn_type, max_render_w, max_render_h,
        pc_is_wired_lan);

    std::vector<std::pair<std::string, int32_t>> weights;
    weights.reserve(state_->video_streams.size());
    for (size_t i = 0; i < state_->video_streams.size(); ++i) {
      auto& ve = state_->video_streams[i];
      const int32_t new_ceiling = static_cast<int32_t>(ClampDesktopBitrateKbps(
          ve.requested_kbps, conn_type, merged_config_json, pc_is_wired_lan));
      if (new_ceiling != ve.ceiling_kbps) {
        ve.ceiling_kbps = new_ceiling;
        any_changed = true;
      }
      if (i < state_->local_param.video_streams.size()) {
        state_->local_param.video_streams[i].video_codec_config.bitrate_kbps = ve.ceiling_kbps;
      }
      total_ceiling_kbps += ve.ceiling_kbps;
      weights.emplace_back(ve.stream_id, ve.ceiling_kbps);
    }

    const bool was_abr_enabled = state_->abr.IsEnabled();
    const bool want_abr = new_abr_cfg.auto_bitrate && is_tcp && total_ceiling_kbps > 0;
    state_->abr.SetConfig(new_abr_cfg);
    if (was_abr_enabled && want_abr) {
      if (state_->abr.CeilingKbps() != total_ceiling_kbps) {
        state_->abr.SetCeilingKbps(total_ceiling_kbps, now_ms);
        any_changed = true;
      }
    } else {
      if (was_abr_enabled != want_abr || state_->abr.CeilingKbps() != total_ceiling_kbps) {
        any_changed = true;
      }
      if (!was_abr_enabled && want_abr) {
        state_->abr_grace_until_ms = now_ms + std::max<int64_t>(0, config_.abr_startup_grace_ms);
      }
      state_->abr.SetEnabled(new_abr_cfg.auto_bitrate, total_ceiling_kbps, is_tcp, now_ms);
    }

    abr_enabled = state_->abr.IsEnabled();
    abr_target_kbps = state_->abr.TargetKbps();
    if (abr_enabled && !state_->abr_timer_running) {
      state_->abr_timer_running = true;
      should_start_abr_timer = true;
    } else if (!abr_enabled && state_->abr_timer_running) {
      state_->abr_timer.Cancel();
      state_->abr_timer_running = false;
    }

    if (any_changed) {
      if (abr_enabled) {
        const auto allocs = state_->abr.AllocateStreamBitrates(weights);
        if (allocs.size() == state_->video_streams.size()) {
          updates.reserve(allocs.size());
          for (size_t i = 0; i < allocs.size(); ++i) {
            if (state_->video_streams[i].sender) {
              const uint32_t tk = std::max<uint32_t>(1000U, allocs[i].target_bps / 1000U);
              const uint32_t mk = std::max<uint32_t>(tk, allocs[i].max_bps / 1000U);
              updates.push_back(BitrateUpdate{state_->video_streams[i].sender, tk, mk});
            }
          }
        }
      } else {
        updates.reserve(state_->video_streams.size());
        for (const auto& ve : state_->video_streams) {
          if (ve.sender && ve.ceiling_kbps > 0) {
            const uint32_t tk = static_cast<uint32_t>(ve.ceiling_kbps);
            updates.push_back(BitrateUpdate{ve.sender, tk, 0U});
          }
        }
      }
    }
  }

  for (const auto& upd : updates) {
    (void)upd.sender->UpdateBitrate(upd.target_kbps, upd.max_kbps);
  }
  if (any_changed) {
    OPENPICO_LOG_INFO("Updated live video config (ABR={}, ceiling={} kbps, target={} kbps)",
                      abr_enabled ? "enabled" : "disabled", total_ceiling_kbps, abr_target_kbps);
  }
  if (should_start_abr_timer) {
    ScheduleAbrTick(state_, task_queue_, config_.abr_tick_interval_ms);
  }
}

void StreamingSessionRuntime::HandleHmdScreenState(bool screen_on) {
  std::shared_ptr<media::audio::AudioSendStream> audio_sender;
  std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
  std::vector<std::shared_ptr<media::video::VideoSendStream>> senders;
  bool effective_bypass = !screen_on;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->hmd_screen_on = screen_on;
    state_->screen_off_audio_paused = !screen_on;
    effective_bypass = state_->user_audio_bypass || state_->screen_off_audio_paused;
    audio_sender = state_->audio_sender;
    audio_receiver = state_->audio_receiver;
    if (state_->active) {
      senders.reserve(state_->video_streams.size());
      for (const auto& ve : state_->video_streams) {
        if (ve.sender) {
          senders.push_back(ve.sender);
        }
      }
    }
  }
  if (audio_sender) {
    audio_sender->EnableBypass(effective_bypass);
  }
  if (audio_receiver) {
    audio_receiver->EnableBypass(effective_bypass);
  }
  if (senders.empty()) {
    return;
  }

  const int64_t now_ms = base::TimestampMs();
  if (!screen_on) {
    OPENPICO_LOG_INFO("HMD screen OFF: pausing video encode on {} stream(s)", senders.size());
    for (auto& sender : senders) {
      sender->SetSkipEncode(true, now_ms);
    }
  } else {
    OPENPICO_LOG_INFO("HMD screen ON: resuming video encode + arming IDR gate on {} stream(s)",
                      senders.size());
    for (auto& sender : senders) {
      sender->SetSkipEncode(false, now_ms);
      sender->RequestKeyframe(/*arm_idr_gate=*/true, now_ms);
    }
  }
}

void StreamingSessionRuntime::RecordHmdDesktopStreamingStats(
    const ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent& hmd_stats,
    int64_t now_ms) {
  const int64_t ts_ms = (now_ms > 0) ? now_ms : base::TimestampMs();
  int64_t top_decode = hmd_stats.decode_time_cost();
  std::unordered_map<std::string, int64_t> per_stream;
  for (const auto& vs : hmd_stats.video_stream_stats()) {
    if (vs.decode_time_cost() > 0) {
      if (!vs.description().empty()) {
        per_stream[vs.description()] = vs.decode_time_cost();
      }
      top_decode = std::max(top_decode, vs.decode_time_cost());
    }
  }
  if (top_decode <= 0 && per_stream.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->latest_hmd_decode_ms = top_decode;
  state_->latest_hmd_decode_ts_ms = ts_ms;
  if (!per_stream.empty()) {
    state_->latest_hmd_stream_decode_ms = std::move(per_stream);
  }
}

void StreamingSessionRuntime::EnrichHmdDesktopStreamingStats(
    ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent* hmd_stats,
    int64_t now_ms) const {
  if (hmd_stats == nullptr) {
    return;
  }
  const auto pc_opt = BuildDesktopStreamingStatsProto(now_ms);
  if (!pc_opt.has_value()) {
    if (hmd_stats->gpu_device_type().empty()) {
      const std::string gpu = ActiveEncoderDeviceName();
      if (!gpu.empty()) {
        hmd_stats->set_gpu_device_type(gpu);
      }
    }
    return;
  }
  const auto& pc = *pc_opt;
  if (hmd_stats->gpu_device_type().empty() && !pc.gpu_device_type().empty()) {
    hmd_stats->set_gpu_device_type(pc.gpu_device_type());
  }
  if (hmd_stats->content_type() == ps_rpc::pico_connect::kStreamingContentUndef) {
    hmd_stats->set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
  }
  bool filled_delay_component = false;
  if (hmd_stats->encode_time_cost() <= 0 && pc.encode_time_cost() > 0) {
    hmd_stats->set_encode_time_cost(pc.encode_time_cost());
    filled_delay_component = true;
  }
  if (hmd_stats->transport_delay() <= 0 && pc.transport_delay() > 0) {
    hmd_stats->set_transport_delay(pc.transport_delay());
    filled_delay_component = true;
  }
  if (hmd_stats->frame_rate() <= 0 && pc.frame_rate() > 0) {
    hmd_stats->set_frame_rate(pc.frame_rate());
  }
  if (hmd_stats->bitrate_kbps() <= 0 && pc.bitrate_kbps() > 0) {
    hmd_stats->set_bitrate_kbps(pc.bitrate_kbps());
  }
  if (hmd_stats->video_stream_stats_size() == 0 && pc.video_stream_stats_size() > 0) {
    for (const auto& pvs : pc.video_stream_stats()) {
      *hmd_stats->add_video_stream_stats() = pvs;
    }
  }
  if (hmd_stats->total_delay() <= 0 || filled_delay_component) {
    const int64_t sum = hmd_stats->encode_time_cost() + hmd_stats->transport_delay() +
                        hmd_stats->decode_time_cost();
    if (sum > 0) {
      hmd_stats->set_total_delay(sum);
    }
  }
}

void StreamingSessionRuntime::ProcessStreamingQosSample(std::string_view raw_json) {
  const auto parsed = nlohmann::json::parse(raw_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }
  constexpr double kMaxQosKbps = 1000000.0;
  int32_t rx_kbps = 0;
  for (const char* key : {"final_rx_kbps", "rx_kbps", "bitrate_kbps"}) {
    if (auto it = parsed.find(key); it != parsed.end() && it->is_number()) {
      const double val = it->get<double>();
      if (std::isfinite(val) && val > 0.0) {
        rx_kbps = static_cast<int32_t>(std::llround(std::clamp(val, 0.0, kMaxQosKbps)));
      }
      break;
    }
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->latest_qos_rx_kbps = rx_kbps;
  state_->latest_qos_ts_ms = base::TimestampMs();
}

common::Result StreamingSessionRuntime::SendEventStreamNotify(const ps_rpc::EventMessage& event) {
  std::shared_ptr<protocol::EventStream> es;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    es = state_->event_stream;
  }
  if (!es) {
    return common::errors::service::kInvalidStreamingSession.ToResult();
  }
  return es->SendNotifyEvent(event);
}

common::Result StreamingSessionRuntime::SendEventStreamProto(const google::protobuf::Message& msg,
                                                             int32_t event_id) {
  std::shared_ptr<protocol::EventStream> es;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    es = state_->event_stream;
  }
  if (!es) {
    return common::errors::service::kInvalidStreamingSession.ToResult();
  }
  return es->SendNotifyProto(msg, event_id);
}

bool StreamingSessionRuntime::IsInitialized() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->initialized;
}

bool StreamingSessionRuntime::IsActive() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active;
}

bool StreamingSessionRuntime::IsMediaReady() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active && state_->media_ready;
}

std::string StreamingSessionRuntime::ActiveConnectionId() const {
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active) {
      return "";
    }
    conn = state_->connection;
  }
  return conn ? conn->ConnectionId() : "";
}

common::SessionParam StreamingSessionRuntime::LocalSessionParam() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->local_param;
}

std::string StreamingSessionRuntime::ActiveEncoderDeviceName() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->encoder_device_name;
}

std::string StreamingSessionRuntime::ActiveEncoderBackendName() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->encoder_backend_name;
}

bool StreamingSessionRuntime::IsHdr10Active() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->active) {
    return false;
  }
  for (const auto& ve : state_->video_streams) {
    if (ve.color_space == media::video::VideoColorSpace::kHdr10PqBt2020 &&
        ve.bit_depth == common::VideoBitDepth::k10Bit) {
      return true;
    }
  }
  return false;
}

bool StreamingSessionRuntime::IsAbrEnabled() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active && state_->abr.IsEnabled();
}

int32_t StreamingSessionRuntime::AbrTargetKbps() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active ? state_->abr.TargetKbps() : 0;
}

int32_t StreamingSessionRuntime::AbrCeilingKbps() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active ? state_->abr.CeilingKbps() : 0;
}

int32_t StreamingSessionRuntime::AbrFloorKbps() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active ? state_->abr.FloorKbps() : 0;
}

std::optional<ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent>
StreamingSessionRuntime::BuildDesktopStreamingStatsProto(int64_t now_ms) const {
  struct StreamSnapshot {
    std::string display_id;
    uint32_t render_width = 0U;
    uint32_t render_height = 0U;
    int32_t ceiling_kbps = 0;
    common::VideoCodecType codec = common::VideoCodecType::kH264;
    std::shared_ptr<media::video::VideoSendStream> sender;
  };

  const int64_t ts_ms = (now_ms > 0) ? now_ms : base::TimestampMs();
  std::vector<StreamSnapshot> streams;
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::string gpu_device;
  int64_t cached_decode_ms = 0;
  std::unordered_map<std::string, int64_t> cached_stream_decode_ms;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active || state_->video_streams.empty()) {
      return std::nullopt;
    }
    conn = state_->connection;
    gpu_device = state_->encoder_device_name;
    if (state_->latest_hmd_decode_ts_ms >= 0 &&
        (ts_ms - state_->latest_hmd_decode_ts_ms) <= kHmdDecodeStatsStaleMs) {
      cached_decode_ms = state_->latest_hmd_decode_ms;
      cached_stream_decode_ms = state_->latest_hmd_stream_decode_ms;
    }
    streams.reserve(state_->video_streams.size());
    for (const auto& ve : state_->video_streams) {
      if (ve.sender) {
        streams.push_back(StreamSnapshot{
            .display_id = ve.display_id,
            .render_width = ve.render_width,
            .render_height = ve.render_height,
            .ceiling_kbps = ve.ceiling_kbps,
            .codec = ve.codec,
            .sender = ve.sender,
        });
      }
    }
  }
  if (streams.empty()) {
    return std::nullopt;
  }

  const int64_t transport_delay_ms = conn ? static_cast<int64_t>(conn->LatestKeepAliveRttMs()) : 0;

  ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent ev;
  ev.set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
  ev.set_gpu_device_type(gpu_device);

  int64_t total_measured_bitrate_kbps = 0;
  int64_t max_fps = 0;
  int64_t max_encode_ms = 0;
  int64_t max_decode_ms = cached_decode_ms;

  for (const auto& s : streams) {
    const auto snap = s.sender->Stats(ts_ms);
    const auto ctrs = s.sender->Counters();
    const int64_t enc_ms = (snap.avg_encode_ms > 0)
                               ? snap.avg_encode_ms
                               : static_cast<int64_t>(std::llround(ctrs.ema_encode_ms));
    const int64_t measured_kbps = static_cast<int64_t>(snap.bitrate_kibps);
    const int64_t stream_fps = static_cast<int64_t>(snap.fps);
    int64_t stream_decode_ms = cached_decode_ms;
    if (auto it = cached_stream_decode_ms.find(s.display_id);
        it != cached_stream_decode_ms.end() && it->second > 0) {
      stream_decode_ms = it->second;
    }
    const int64_t stream_total_ms = enc_ms + transport_delay_ms + stream_decode_ms;

    // Report per-stream configured/ABR ceiling in video_stream_stats[].bitrate_kbps while
    // keeping top-level ev.bitrate_kbps as real measured throughput so UI shows distinct
    // current bitrate vs bitrate limit.
    auto* vs = ev.add_video_stream_stats();
    vs->set_description(s.display_id);
    vs->set_bitrate_kbps(static_cast<int64_t>(s.ceiling_kbps));
    vs->set_frame_rate(stream_fps);
    vs->set_encode_time_cost(enc_ms);
    vs->set_decode_time_cost(stream_decode_ms);
    vs->set_transport_delay(transport_delay_ms);
    vs->set_total_delay(stream_total_ms);
    vs->set_width(static_cast<int64_t>(s.render_width));
    vs->set_height(static_cast<int64_t>(s.render_height));
    vs->set_video_codec_type(common::cvt::ToProto(s.codec));

    total_measured_bitrate_kbps += measured_kbps;
    max_fps = std::max(max_fps, stream_fps);
    max_encode_ms = std::max(max_encode_ms, enc_ms);
    max_decode_ms = std::max(max_decode_ms, stream_decode_ms);
  }

  ev.set_bitrate_kbps(total_measured_bitrate_kbps);
  ev.set_frame_rate(max_fps);
  ev.set_encode_time_cost(max_encode_ms);
  ev.set_decode_time_cost(max_decode_ms);
  ev.set_transport_delay(transport_delay_ms);
  ev.set_total_delay(max_encode_ms + transport_delay_ms + max_decode_ms);
  return ev;
}

std::optional<media::video::VideoSendStreamCounters> StreamingSessionRuntime::VideoCounters(
    std::string_view stream_or_display_id) const {
  std::shared_ptr<media::video::VideoSendStream> sender;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->video_streams.empty()) {
      return std::nullopt;
    }
    if (stream_or_display_id.empty()) {
      sender = state_->video_streams.front().sender;
    } else {
      for (const auto& ve : state_->video_streams) {
        if (ve.stream_id == stream_or_display_id || ve.display_id == stream_or_display_id) {
          sender = ve.sender;
          break;
        }
      }
    }
  }
  if (!sender) {
    return std::nullopt;
  }
  return sender->Counters();
}

std::shared_ptr<media::audio::AudioSendStream> StreamingSessionRuntime::AudioSender() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->audio_sender;
}

std::shared_ptr<media::audio::AudioReceiveStream> StreamingSessionRuntime::AudioReceiver() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->audio_receiver;
}

std::shared_ptr<protocol::EventStream> StreamingSessionRuntime::ActiveEventStream() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->event_stream;
}

std::shared_ptr<protocol::UdpProbeSession> StreamingSessionRuntime::ActiveUdpProbe() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->udp_probe;
}

void StreamingSessionRuntime::ScheduleAbrTick(
    const std::weak_ptr<SharedState>& weak_state,
    const std::shared_ptr<base::TaskQueue>& task_queue, uint32_t interval_ms) {
  if (!task_queue || !task_queue->IsRunning()) {
    return;
  }
  auto st = weak_state.lock();
  if (!st) {
    return;
  }
  std::lock_guard<std::mutex> lock(st->mutex);
  if (!st->active || !st->abr.IsEnabled()) {
    return;
  }
  st->abr_timer = task_queue->PostDelayed(
      std::chrono::milliseconds(interval_ms), [weak_state, task_queue, interval_ms]() {
        if (auto locked = weak_state.lock()) {
          RunAbrTick(locked);
          ScheduleAbrTick(weak_state, task_queue, interval_ms);
        }
      });
}

void StreamingSessionRuntime::RunAbrTick(const std::shared_ptr<SharedState>& state) {
  const int64_t now_ms = base::TimestampMs();
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::shared_ptr<protocol::BoundMediaChannel> first_video_ch;
  std::shared_ptr<protocol::UdpProbeSession> udp_probe;
  std::vector<std::pair<std::string, int32_t>> weights;
  std::vector<std::shared_ptr<media::video::VideoSendStream>> senders;
  int32_t qos_rx_kbps = 0;
  int64_t qos_ts_ms = -1;

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->active || !state->abr.IsEnabled() || state->video_streams.empty()) {
      return;
    }
    conn = state->connection;
    first_video_ch = state->video_streams.front().channel;
    udp_probe = state->udp_probe;
    qos_rx_kbps = state->latest_qos_rx_kbps;
    qos_ts_ms = state->latest_qos_ts_ms;
    for (const auto& ve : state->video_streams) {
      weights.emplace_back(ve.stream_id, ve.ceiling_kbps);
      senders.push_back(ve.sender);
    }
  }

  media::video::AbrSampleInput sample{};
  sample.now_ms = now_ms;
  if (first_video_ch) {
    sample.queued_send_bytes = static_cast<int64_t>(first_video_ch->QueuedBytes());
    sample.queue_sojourn_ms = static_cast<int64_t>(first_video_ch->OldestQueuedAgeMs());
    base::TcpInfoSnapshot snap{};
    if (first_video_ch->PollTcpInfo(&snap) && snap.valid != 0U) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->tcp_info_tracker.Update(snap, now_ms);
      state->tcp_info_tracker.FillSample(now_ms, &sample);
      state->tcp_info_tracker.ConsumeDeltas();
    }
  }
  uint16_t raw_ka_rtt_ms = 0U;
  int64_t ka_ts_ms = -1;
  if (conn) {
    raw_ka_rtt_ms = conn->LatestKeepAliveRttMs();
    ka_ts_ms = conn->LastKeepAliveMs();
  }
  if (qos_ts_ms >= 0) {
    sample.final_rx_kbps = qos_rx_kbps;
    sample.final_rx_age_ms = std::max<int64_t>(0, now_ms - qos_ts_ms);
  }
  if (udp_probe && udp_probe->IsRunning()) {
    const auto ustats = udp_probe->GetStats();
    if (ustats.valid) {
      sample.udp_rtt_ms = static_cast<int32_t>(ustats.latest_rtt_ms);
      sample.udp_jitter_ms = static_cast<int32_t>(ustats.jitter_ms);
      sample.udp_loss_percent = static_cast<int32_t>(ustats.loss_percent);
      sample.udp_delivery_kbps = static_cast<int32_t>(ustats.rx_kbps);
      sample.udp_age_ms = 0;
    }
  }

  media::video::AbrTickResult tick_res{};
  std::vector<media::video::StreamBitrateAllocation> allocs;
  media::video::AbrState prev_abr_state = media::video::AbrState::kNormal;
  bool prev_skip_encode = false;
  bool hmd_screen_on = true;
  bool in_grace_window = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->active) {
      return;
    }
    hmd_screen_on = state->hmd_screen_on;
    in_grace_window = (now_ms < state->abr_grace_until_ms);
    if (in_grace_window) {
      // Absorb any pre-settle KeepAlive timestamp so stale RTT spikes cannot fire post-grace.
      if (ka_ts_ms > 0) {
        state->last_consumed_ka_ts_ms = ka_ts_ms;
      }
    } else {
      if (raw_ka_rtt_ms > 0U) {
        const bool is_new_ka = (ka_ts_ms <= 0) || (ka_ts_ms != state->last_consumed_ka_ts_ms);
        if (is_new_ka) {
          sample.keepalive_rtt_ms = static_cast<int32_t>(raw_ka_rtt_ms);
          if (ka_ts_ms > 0) {
            state->last_consumed_ka_ts_ms = ka_ts_ms;
          }
        }
      }
      prev_abr_state = state->last_logged_abr_state;
      prev_skip_encode = state->last_logged_skip_encode;
      tick_res = state->abr.Tick(sample);
      state->last_logged_abr_state = tick_res.state;
      state->last_logged_skip_encode = tick_res.skip_encode;
      if (tick_res.bitrate_changed) {
        allocs = state->abr.AllocateStreamBitrates(weights);
      }
    }
  }

  if (in_grace_window) {
    const bool effective_skip = !hmd_screen_on;
    for (auto& s : senders) {
      if (s) s->SetSkipEncode(effective_skip, now_ms);
    }
    return;
  }

  if (tick_res.bitrate_changed || tick_res.state != prev_abr_state ||
      tick_res.skip_encode != prev_skip_encode || tick_res.should_purge_stale_queue) {
    OPENPICO_LOG_INFO(
        "ABR update: state={}->{} decision={} target={}kbps floor={}kbps skip_encode={} "
        "purge={} queue={}B/{}ms ka_rtt={}ms reason='{}'",
        media::video::ToString(prev_abr_state), media::video::ToString(tick_res.state),
        media::video::ToString(tick_res.decision), tick_res.target_kbps, tick_res.floor_kbps,
        tick_res.skip_encode, tick_res.should_purge_stale_queue, sample.queued_send_bytes,
        sample.queue_sojourn_ms, sample.keepalive_rtt_ms, tick_res.reason);
  }

  if (tick_res.should_purge_stale_queue && first_video_ch) {
    const size_t dropped = first_video_ch->DropQueuedMedia(/*skip_front=*/true);
    if (dropped > 0U) {
      OPENPICO_LOG_WARN("ABR purged {} stale queued video packet(s); arming IDR gate", dropped);
      for (auto& s : senders) {
        if (s) s->RequestKeyframe(/*arm_idr_gate=*/true, now_ms);
      }
    }
  }
  const bool effective_skip = !hmd_screen_on || tick_res.skip_encode;
  for (auto& s : senders) {
    if (s) s->SetSkipEncode(effective_skip, now_ms);
  }
  if (tick_res.bitrate_changed && allocs.size() == senders.size()) {
    for (size_t i = 0; i < senders.size(); ++i) {
      if (senders[i]) {
        const uint32_t target_kbps = std::max<uint32_t>(1000U, allocs[i].target_bps / 1000U);
        const uint32_t max_kbps = std::max<uint32_t>(target_kbps, allocs[i].max_bps / 1000U);
        const auto upd = senders[i]->UpdateBitrate(target_kbps, max_kbps);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->abr.NotifyHotUpdateResult(upd.ok());
      }
    }
  }
  if (udp_probe && udp_probe->IsRunning()) {
    udp_probe->SetProbeMode(/*enable_small=*/true, tick_res.enable_udp_burst_probe,
                            tick_res.target_kbps);
  }
}

}  // namespace openpico::server
