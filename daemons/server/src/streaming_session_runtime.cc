#include "openpico/server/streaming_session_runtime.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/data_buffer.h"
#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/pipewire_audio_backend.h"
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

}  // namespace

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
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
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
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      sender = st->audio_sender;
      receiver = st->audio_receiver;
    }
    if (sender) {
      sender->EnableBypass(bypass);
    }
    if (receiver) {
      receiver->EnableBypass(bypass);
    }
  });

  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->initialized = true;
  return common::Result::Ok();
}

void StreamingSessionRuntime::Shutdown() {
  Reset();
  bool was_init = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    was_init = state_->initialized;
    state_->initialized = false;
  }
  if (was_init && audio_device_mgr_) {
    audio_device_mgr_->Reset();
  }
  if (owns_task_queue_ && task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

void StreamingSessionRuntime::SetEventStreamNotifyCallback(EventStreamNotifyCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->event_stream_notify_cb = std::move(cb);
}

std::expected<common::SessionParam, common::Result> StreamingSessionRuntime::StartSession(
    std::shared_ptr<protocol::PeerServiceConnection> conn,
    const SessionStartOptions& options) {
  if (!conn || !conn->Multiplexer()) {
    return std::unexpected(common::errors::service::kStreamingSessionWithNoConnection.ToResult());
  }
  if (!IsInitialized()) {
    if (const auto init_res = Init(); !init_res.ok()) {
      return std::unexpected(init_res);
    }
  }
  Reset();

  auto mux = conn->Multiplexer();
  const common::ConnectionType conn_type = conn->ConnectionType();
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

  std::vector<VideoStreamEntry> created_videos;
  std::vector<uint8_t> allocated_channels;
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

  std::string encoder_name;
  int32_t total_ceiling_kbps = 0;

  for (size_t i = 0; i < displays.size(); ++i) {
    const auto& disp = displays[i];
    auto ch_res = mux->OpenMediaChannel();
    if (!ch_res) {
      rollback_channels();
      return std::unexpected(ch_res.error());
    }
    auto bound_ch = *ch_res;
    allocated_channels.push_back(bound_ch->LocalChannelId());

    media::video::VideoEncoderParams enc_params{};
    enc_params.codec = disp.codec;
    enc_params.bit_depth = disp.bit_depth;
    enc_params.width = disp.width;
    enc_params.height = disp.height;
    enc_params.fps = disp.fps;
    enc_params.target_kbps = disp.bitrate_kbps;
    enc_params.low_latency = true;
    enc_params.allow_software_fallback = true;

    std::unique_ptr<media::video::IVideoEncoder> encoder =
        config_.custom_encoder_factory ? config_.custom_encoder_factory(enc_params)
                                       : media::video::CreateBestEncoder(enc_params);
    if (!encoder) {
      rollback_channels();
      return std::unexpected(common::errors::service::kInitVideoSourceFailed.ToResult());
    }
    if (encoder_name.empty()) {
      encoder_name = encoder->DeviceName();
    }

    const std::string sid = "vid_" + protocol::GenerateRandomId(kDefaultIdLength);
    media::video::VideoSendStreamConfig vs_cfg{};
    vs_cfg.stream_id = sid;
    vs_cfg.description = disp.display_id.empty() ? ("display_" + std::to_string(i))
                                                 : disp.display_id;
    vs_cfg.package_type = disp.package_type;
    vs_cfg.encoder_params = enc_params;

    auto sender = std::make_shared<media::video::VideoSendStream>();
    const auto vs_res = sender->Initialize(
        vs_cfg,
        [bound_ch](std::vector<std::byte> wire_pkt,
                   const base::TransportMediaMetadata& meta) -> bool {
          return bound_ch->SendMedia(std::move(wire_pkt), meta);
        },
        std::move(encoder));
    if (!vs_res.ok()) {
      rollback_channels();
      return std::unexpected(vs_res);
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
    vs_proto.description = vs_cfg.description;
    vs_proto.video_codec_config.codec_type = disp.codec;
    vs_proto.video_codec_config.bit_depth = disp.bit_depth;
    vs_proto.video_codec_config.width = static_cast<int32_t>(disp.width);
    vs_proto.video_codec_config.height = static_cast<int32_t>(disp.height);
    vs_proto.video_codec_config.fps = static_cast<int32_t>(disp.fps);
    vs_proto.video_codec_config.bitrate_kbps = static_cast<int32_t>(disp.bitrate_kbps);
    vs_proto.connection_config.connection_type = conn_type;
    vs_proto.connection_config.direction = common::Direction::kSend;
    vs_proto.connection_config.channel = bound_ch->LocalChannelId();
    vs_proto.package_config.package_type = disp.package_type;
    local_param.video_streams.push_back(std::move(vs_proto));

    total_ceiling_kbps += static_cast<int32_t>(disp.bitrate_kbps);
    created_videos.push_back(VideoStreamEntry{
        .stream_id = sid,
        .display_id = vs_cfg.description,
        .ceiling_kbps = static_cast<int32_t>(disp.bitrate_kbps),
        .channel = std::move(bound_ch),
        .sender = std::move(sender),
    });
  }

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

  // Parse ABR config from optional session config JSON
  media::video::AbrConfig abr_cfg{};
  if (!options.config_json.empty()) {
    const auto parsed = nlohmann::json::parse(options.config_json, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      abr_cfg.MergeFromJson(parsed);
    }
  }

  bool start_abr_timer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->active = true;
    state_->connection = std::move(conn);
    state_->local_param = local_param;
    state_->encoder_device_name = std::move(encoder_name);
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
    state_->latest_qos_rx_kbps = 0;
    state_->latest_qos_ts_ms = -1;
    state_->abr.SetConfig(abr_cfg);
    state_->abr.SetEnabled(abr_cfg.auto_bitrate, total_ceiling_kbps,
                           conn_type == common::ConnectionType::kTcp, base::TimestampMs());
    start_abr_timer = state_->abr.IsEnabled();
  }

  if (!options.config_json.empty()) {
    (void)ApplyAudioConfigJson(options.config_json);
  }
  if (start_abr_timer) {
    ScheduleAbrTick(state_, task_queue_, config_.abr_tick_interval_ms);
  }

  return local_param;
}

common::Result StreamingSessionRuntime::ApplyRemoteSessionParam(
    const common::SessionParam& remote_param) {
  std::shared_ptr<protocol::PeerServiceConnection> conn;
  std::shared_ptr<protocol::UdpProbeSession> udp_probe;
  std::shared_ptr<media::audio::AudioSendStream> audio_sender;
  std::shared_ptr<media::audio::AudioReceiveStream> audio_receiver;
  bool should_start_audio = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active) {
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

    // Bind remote audio channels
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
      if (matches_send && state_->audio_send_channel &&
          !protocol::IsDynamicChannelId(state_->audio_send_channel->RemoteChannelId())) {
        state_->audio_send_channel->SetRemoteChannelId(ch);
        (void)state_->audio_sender->SetRemoteParam(ra);
      }
      const bool matches_recv =
          (state_->audio_receiver != nullptr &&
           (ra.stream_id == state_->audio_receiver->LocalParam().stream_id ||
            ra.connection_config.direction == common::Direction::kSend ||
            ra.connection_config.direction == common::Direction::kSendAndReceive));
      if (matches_recv && state_->audio_recv_channel &&
          !protocol::IsDynamicChannelId(state_->audio_recv_channel->RemoteChannelId())) {
        state_->audio_recv_channel->SetRemoteChannelId(ch);
        (void)state_->audio_receiver->SetRemoteParam(ra);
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
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active) {
      state_->media_ready = true;
    }
  }

  return common::Result::Ok();
}

void StreamingSessionRuntime::Reset() {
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
    state_->abr_timer.Cancel();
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
  }

  if (stop_audio && audio_backend_) {
    audio_backend_->StopSpeakerCapture();
    audio_backend_->StopVirtualMicrophone();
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

common::Result StreamingSessionRuntime::SubmitVideoFrame(
    std::string_view stream_or_display_id, const media::video::RawVideoSurface& surface,
    const common::VideoFrameExtensionList& extensions) {
  std::shared_ptr<media::video::VideoSendStream> sender;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->active || state_->video_streams.empty()) {
      return common::errors::service::kInvalidStreamingSession.ToResult();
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
      if (!sender) {
        sender = state_->video_streams.front().sender;
      }
    }
  }
  if (!sender) {
    return common::errors::service::kInvalidVideoSource.ToResult();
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
      audio_json = it->dump();
    }
  }
  const auto res = audio_device_mgr_->ApplyChangeAudioConfigJson(audio_json);
  const auto cfg = audio_device_mgr_->ConfigState();

  std::shared_ptr<media::audio::AudioSendStream> sender;
  std::shared_ptr<media::audio::AudioReceiveStream> receiver;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    sender = state_->audio_sender;
    receiver = state_->audio_receiver;
  }
  if (sender) {
    sender->EnableBypass(cfg.bypass);
  }
  if (receiver) {
    receiver->EnableBypass(cfg.bypass);
    receiver->SetMicMute(!cfg.mic_enabled);
    receiver->SetMicVolume(cfg.mic_volume);
  }
  return res;
}

void StreamingSessionRuntime::HandleHmdScreenState(bool screen_on) {
  nlohmann::json j = {{"bypass", !screen_on}};
  (void)ApplyAudioConfigJson(j.dump());
}

void StreamingSessionRuntime::ProcessStreamingQosSample(std::string_view raw_json) {
  const auto parsed = nlohmann::json::parse(raw_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }
  int32_t rx_kbps = 0;
  for (const char* key : {"final_rx_kbps", "rx_kbps", "bitrate_kbps"}) {
    if (auto it = parsed.find(key); it != parsed.end() && it->is_number()) {
      rx_kbps = it->get<int32_t>();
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
  std::lock_guard<std::mutex> lock(state_->mutex);
  return (state_->active && state_->connection) ? state_->connection->ConnectionId() : "";
}

common::SessionParam StreamingSessionRuntime::LocalSessionParam() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->local_param;
}

std::string StreamingSessionRuntime::ActiveEncoderDeviceName() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->encoder_device_name;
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
  if (conn) {
    sample.keepalive_rtt_ms = static_cast<int32_t>(conn->LatestKeepAliveRttMs());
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
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->active) {
      return;
    }
    tick_res = state->abr.Tick(sample);
    if (tick_res.bitrate_changed) {
      allocs = state->abr.AllocateStreamBitrates(weights);
    }
  }

  if (tick_res.should_purge_stale_queue && first_video_ch) {
    const size_t dropped = first_video_ch->DropQueuedMedia(/*skip_front=*/true);
    if (dropped > 0U) {
      for (auto& s : senders) {
        if (s) s->RequestKeyframe(/*arm_idr_gate=*/true, now_ms);
      }
    }
  }
  for (auto& s : senders) {
    if (s) s->SetSkipEncode(tick_res.skip_encode, now_ms);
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
