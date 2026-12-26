#include "openpico/media/audio/pipewire_audio_backend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_ring_buffer.h"

#if defined(OPENPICO_HAS_PIPEWIRE)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wshadow"
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#pragma GCC diagnostic pop
#endif

namespace openpico::media::audio {

namespace {

std::string ToLowerAscii(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string ExtractNameFromMetadataJson(std::string_view value) {
  if (value.empty()) {
    return {};
  }
  const auto parsed = nlohmann::json::parse(value.begin(), value.end(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::string(value);
  }
  if (const auto it = parsed.find("name"); it != parsed.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return {};
}

}  // namespace

AudioDeviceTransportType PipeWireAudioBackend::ClassifyPipeWireTransport(
    std::string_view bus, std::string_view api_name, std::string_view node_name,
    bool is_virtual) noexcept {
  if (is_virtual) {
    return AudioDeviceTransportType::kVirtual;
  }
  const std::string bus_l = ToLowerAscii(bus);
  const std::string api_l = ToLowerAscii(api_name);
  const std::string node_l = ToLowerAscii(node_name);

  if (bus_l == "bluetooth" || api_l.find("bluez") != std::string::npos ||
      node_l.find("bluez") != std::string::npos) {
    return AudioDeviceTransportType::kBluetooth;
  }
  if (bus_l == "usb" || node_l.find("usb") != std::string::npos) {
    return AudioDeviceTransportType::kUsb;
  }
  if (node_l.find("hdmi") != std::string::npos) {
    return AudioDeviceTransportType::kHdmi;
  }
  if (node_l.find("displayport") != std::string::npos ||
      node_l.find(".dp-") != std::string::npos) {
    return AudioDeviceTransportType::kDisplayPort;
  }
  if (bus_l == "thunderbolt" || node_l.find("thunderbolt") != std::string::npos) {
    return AudioDeviceTransportType::kThunderbolt;
  }
  if (api_l.find("raop") != std::string::npos || node_l.find("airplay") != std::string::npos) {
    return AudioDeviceTransportType::kAirPlay;
  }
  if (bus_l == "pci" || bus_l == "isa" || bus_l == "platform" ||
      node_l.find("pci-") != std::string::npos) {
    return AudioDeviceTransportType::kBuiltIn;
  }
  return AudioDeviceTransportType::kUnknown;
}

bool PipeWireAudioBackend::IsCompiledWithPipeWire() noexcept {
#if defined(OPENPICO_HAS_PIPEWIRE)
  return true;
#else
  return false;
#endif
}

#if defined(OPENPICO_HAS_PIPEWIRE)

namespace {

std::once_flag g_pw_init_once;

void EnsurePipeWireInit() {
  std::call_once(g_pw_init_once, []() { pw_init(nullptr, nullptr); });
}

struct ThreadLoopLock {
  explicit ThreadLoopLock(pw_thread_loop* loop) : loop_(loop) {
    if (loop_ != nullptr) {
      pw_thread_loop_lock(loop_);
    }
  }
  ~ThreadLoopLock() {
    if (loop_ != nullptr) {
      pw_thread_loop_unlock(loop_);
    }
  }
  ThreadLoopLock(const ThreadLoopLock&) = delete;
  ThreadLoopLock& operator=(const ThreadLoopLock&) = delete;

 private:
  pw_thread_loop* loop_ = nullptr;
};

}  // namespace

struct PipeWireAudioBackend::Impl {
  explicit Impl(PipeWireBackendOptions opts) : options(std::move(opts)) {}
  ~Impl() { Shutdown(); }

  PipeWireBackendOptions options;

  pw_thread_loop* loop = nullptr;
  pw_context* context = nullptr;
  pw_core* core = nullptr;
  spa_hook core_listener{};
  pw_registry* registry = nullptr;
  spa_hook registry_listener{};

  pw_metadata* default_metadata = nullptr;
  uint32_t default_metadata_id = SPA_ID_INVALID;
  spa_hook metadata_listener{};

  pw_stream* capture_stream = nullptr;
  spa_hook capture_listener{};
  pw_stream* mic_stream = nullptr;
  spa_hook mic_listener{};

  int sync_seq = 0;
  bool sync_done = false;
  bool core_error = false;

  std::atomic<bool> initialized{false};
  std::atomic<bool> capturing{false};
  std::atomic<bool> rendering{false};
  std::atomic<bool> mic_muted{false};
  std::atomic<float> mic_volume{1.0F};

  AudioOutputRoute active_route = AudioOutputRoute::kHmd;
  AudioCaptureCallback capture_cb;
  AudioRenderCallback render_cb;
  AudioChunkRepacketizer capture_repacketizer{kChunkBytes10Ms, 65536};
  AudioRenderRepacketizer mic_repacketizer{kChunkBytes10Ms, 65536};

  // Strict lock hierarchy: lifecycle_mutex -> pw_thread_loop_lock(loop) -> state_mutex.
  // RT audio callbacks (OnCaptureProcess / OnMicProcess) NEVER acquire any mutex.
  mutable std::mutex lifecycle_mutex;
  mutable std::mutex state_mutex;
  std::map<uint32_t, AudioDeviceInfo> nodes;
  std::string default_sink_name;
  std::string configured_sink_name;
  std::string default_source_name;
  std::string configured_source_name;

  static void OnCoreDone(void* data, uint32_t id, int seq) {
    auto* self = static_cast<Impl*>(data);
    if (id == PW_ID_CORE && seq == self->sync_seq) {
      self->sync_done = true;
      pw_thread_loop_signal(self->loop, false);
    }
  }

  static void OnCoreError(void* data, uint32_t id, int seq, int res, const char* message) {
    auto* self = static_cast<Impl*>(data);
    OPENPICO_LOG_WARN("PipeWire core error id={} seq={} res={} msg={}", id, seq, res,
                      message != nullptr ? message : "");
    if (id == PW_ID_CORE) {
      self->core_error = true;
      pw_thread_loop_signal(self->loop, false);
    }
  }

  static int OnMetadataProperty(void* data, uint32_t subject, const char* key, const char* type,
                                const char* value) {
    (void)type;
    auto* self = static_cast<Impl*>(data);
    if (subject != PW_ID_CORE || key == nullptr) {
      return 0;
    }
    const std::string_view k(key);
    const std::string parsed_name =
        (value != nullptr) ? ExtractNameFromMetadataJson(value) : std::string{};

    std::lock_guard<std::mutex> lock(self->state_mutex);
    if (k == "default.audio.sink") {
      self->default_sink_name = parsed_name;
    } else if (k == "default.configured.audio.sink") {
      self->configured_sink_name = parsed_name;
    } else if (k == "default.audio.source") {
      self->default_source_name = parsed_name;
    } else if (k == "default.configured.audio.source") {
      self->configured_source_name = parsed_name;
    }
    return 0;
  }

  static void OnRegistryGlobal(void* data, uint32_t id, uint32_t permissions, const char* type,
                               uint32_t version, const spa_dict* props) {
    (void)permissions;
    (void)version;
    auto* self = static_cast<Impl*>(data);
    if (type == nullptr || props == nullptr) {
      return;
    }

    if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
      const char* meta_name = spa_dict_lookup(props, "metadata.name");
      if (meta_name != nullptr && std::strcmp(meta_name, "default") == 0 &&
          self->default_metadata == nullptr) {
        BindDefaultMetadata(self, id);
      }
      return;
    }

    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
      return;
    }

    const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (media_class == nullptr) {
      return;
    }
    const std::string_view mc(media_class);
    AudioDeviceRole role = AudioDeviceRole::kSpeaker;
    if (mc == "Audio/Sink") {
      role = AudioDeviceRole::kSpeaker;
    } else if (mc == "Audio/Source" || mc == "Audio/Source/Virtual") {
      role = AudioDeviceRole::kMicrophone;
    } else {
      return;
    }

    const char* node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    if (node_name == nullptr || node_name[0] == '\0') {
      return;
    }
    const char* desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
    const char* bus = spa_dict_lookup(props, "device.bus");
    const char* api = spa_dict_lookup(props, "device.api");
    const char* form_factor = spa_dict_lookup(props, "device.form-factor");
    const char* virt_str = spa_dict_lookup(props, PW_KEY_NODE_VIRTUAL);

    const bool is_virtual =
        (virt_str != nullptr && std::strcmp(virt_str, "true") == 0) ||
        std::string_view(node_name) == self->options.speaker_node_name ||
        std::string_view(node_name) == self->options.mic_node_name;

    AudioDeviceInfo info{};
    info.id = node_name;
    info.name = (desc != nullptr && desc[0] != '\0') ? desc : node_name;
    info.role = role;
    info.is_virtual = is_virtual;
    info.transport_type = ClassifyPipeWireTransport(
        bus != nullptr ? bus : "", api != nullptr ? api : "", node_name, is_virtual);

    const std::string ff_l = ToLowerAscii(form_factor != nullptr ? form_factor : "");
    const std::string name_l = ToLowerAscii(info.name);
    info.is_headphone =
        ff_l == "headphone" || ff_l == "headset" ||
        name_l.find("headphone") != std::string::npos ||
        name_l.find("headset") != std::string::npos;

    std::lock_guard<std::mutex> lock(self->state_mutex);
    self->nodes[id] = std::move(info);
  }

  static void OnRegistryGlobalRemove(void* data, uint32_t id) {
    auto* self = static_cast<Impl*>(data);
    if (id == self->default_metadata_id && self->default_metadata != nullptr) {
      spa_hook_remove(&self->metadata_listener);
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(self->default_metadata));
      self->default_metadata = nullptr;
      self->default_metadata_id = SPA_ID_INVALID;
    }
    std::lock_guard<std::mutex> lock(self->state_mutex);
    self->nodes.erase(id);
  }

  static void BindDefaultMetadata(Impl* self, uint32_t id) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    static const pw_metadata_events kMetaEvents = {
        PW_VERSION_METADATA_EVENTS,
        &Impl::OnMetadataProperty,
    };
    void* bound =
        pw_registry_bind(self->registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0);
    if (bound == nullptr) {
      return;
    }
    self->default_metadata = static_cast<pw_metadata*>(bound);
    self->default_metadata_id = id;
    pw_metadata_add_listener(self->default_metadata, &self->metadata_listener, &kMetaEvents, self);
#pragma GCC diagnostic pop
  }

  // Strictly lock-free PipeWire RT capture callback (zero mutexes, zero unaligned casts).
  static void OnCaptureProcess(void* data) {
    auto* self = static_cast<Impl*>(data);
    if (self->capture_stream == nullptr) {
      return;
    }
    pw_buffer* pw_buf = pw_stream_dequeue_buffer(self->capture_stream);
    if (pw_buf == nullptr) {
      return;
    }
    spa_buffer* spa_buf = pw_buf->buffer;
    if (spa_buf != nullptr && spa_buf->n_datas > 0 && spa_buf->datas[0].data != nullptr &&
        spa_buf->datas[0].chunk != nullptr && self->capturing.load(std::memory_order_acquire)) {
      const spa_chunk* chunk = spa_buf->datas[0].chunk;
      const uint32_t maxsize = spa_buf->datas[0].maxsize;
      const bool corrupted =
          (static_cast<uint32_t>(chunk->flags) & static_cast<uint32_t>(SPA_CHUNK_FLAG_CORRUPTED)) !=
          0u;
      if (!corrupted && chunk->size > 0 && chunk->offset < maxsize) {
        const size_t clamped_size =
            std::min<size_t>(chunk->size, static_cast<size_t>(maxsize - chunk->offset));
        // Align down to whole 4-byte stereo S16LE frames and copy via byte span (alignment safe).
        const size_t frame_aligned = clamped_size & ~size_t{3};
        if (frame_aligned > 0) {
          const auto* base_ptr =
              static_cast<const std::byte*>(spa_buf->datas[0].data) + chunk->offset;
          (void)self->capture_repacketizer.PushS16Bytes(
              std::span<const std::byte>(base_ptr, frame_aligned));
          (void)self->capture_repacketizer.DrainChunks(self->capture_cb);
        }
      }
    }
    pw_stream_queue_buffer(self->capture_stream, pw_buf);
  }

  // Strictly lock-free PipeWire RT virtual microphone render callback.
  // Always pulls exact 10 ms (480-frame / 960-sample / 1,920 B) chunks from render_cb via
  // mic_repacketizer so arbitrary PipeWire quanta (256/512/1024/2048 frames) never cause
  // false jitter-buffer underruns or RT buffer resizing.
  static void OnMicProcess(void* data) {
    auto* self = static_cast<Impl*>(data);
    if (self->mic_stream == nullptr) {
      return;
    }
    pw_buffer* pw_buf = pw_stream_dequeue_buffer(self->mic_stream);
    if (pw_buf == nullptr) {
      return;
    }
    spa_buffer* spa_buf = pw_buf->buffer;
    if (spa_buf != nullptr && spa_buf->n_datas > 0 && spa_buf->datas[0].data != nullptr &&
        spa_buf->datas[0].chunk != nullptr) {
      const uint32_t stride = static_cast<uint32_t>(kBytesPerFrameStereoS16);
      const uint32_t max_frames = spa_buf->datas[0].maxsize / stride;
      uint32_t n_frames = kChunkFrames10Ms;
      if (pw_buf->requested > 0) {
        n_frames = static_cast<uint32_t>(
            std::min<uint64_t>(pw_buf->requested, static_cast<uint64_t>(max_frames)));
      } else {
        n_frames = std::min(n_frames, max_frames);
      }

      auto* out_samples = static_cast<int16_t*>(spa_buf->datas[0].data);
      const size_t n_samples = static_cast<size_t>(n_frames) * kDefaultChannels;
      if (n_samples > 0) {
        std::span<int16_t> out_span(out_samples, n_samples);
        if (self->rendering.load(std::memory_order_acquire) && self->render_cb) {
          (void)self->mic_repacketizer.Pull(out_span, self->render_cb);
          if (self->mic_muted.load(std::memory_order_acquire)) {
            std::memset(out_span.data(), 0, out_span.size_bytes());
          } else {
            ApplyGainS16(out_span, self->mic_volume.load(std::memory_order_acquire));
          }
        } else {
          std::memset(out_span.data(), 0, out_span.size_bytes());
        }
      }

      spa_buf->datas[0].chunk->offset = 0;
      spa_buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
      spa_buf->datas[0].chunk->size = n_frames * stride;
    }
    pw_stream_queue_buffer(self->mic_stream, pw_buf);
  }

  void SyncRoundTripLocked() {
    if (core == nullptr || loop == nullptr) {
      return;
    }
    sync_done = false;
    sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
    const uint32_t timeout_u = std::max<uint32_t>(options.connect_timeout_ms / 1000u, 1u);
    const int timeout_sec = static_cast<int>(timeout_u);
    while (!sync_done && !core_error) {
      if (pw_thread_loop_timed_wait(loop, timeout_sec) != 0) {
        break;
      }
    }
  }

  common::Result Initialize() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (initialized.load(std::memory_order_acquire)) {
      return common::Result::Ok();
    }
    EnsurePipeWireInit();

    loop = pw_thread_loop_new("openpico-pw-audio", nullptr);
    if (loop == nullptr) {
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }
    context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
    if (context == nullptr) {
      pw_thread_loop_destroy(loop);
      loop = nullptr;
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }

    if (pw_thread_loop_start(loop) != 0) {
      pw_context_destroy(context);
      context = nullptr;
      pw_thread_loop_destroy(loop);
      loop = nullptr;
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }

    {
      ThreadLoopLock guard(loop);
      core = pw_context_connect(context, nullptr, 0);
      if (core == nullptr) {
        OPENPICO_LOG_WARN("PipeWireAudioBackend: unable to connect to PipeWire daemon");
      } else {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
        static const pw_core_events kCoreEvents = {
            PW_VERSION_CORE_EVENTS,
            nullptr,
            &Impl::OnCoreDone,
            nullptr,
            &Impl::OnCoreError,
        };
        static const pw_registry_events kRegistryEvents = {
            PW_VERSION_REGISTRY_EVENTS,
            &Impl::OnRegistryGlobal,
            &Impl::OnRegistryGlobalRemove,
        };
        pw_core_add_listener(core, &core_listener, &kCoreEvents, this);
        registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        if (registry != nullptr) {
          pw_registry_add_listener(registry, &registry_listener, &kRegistryEvents, this);
        }
#pragma GCC diagnostic pop
        SyncRoundTripLocked();
        // Second round-trip captures metadata property events bound during first sync.
        if (default_metadata != nullptr) {
          SyncRoundTripLocked();
        }
      }
    }

    if (core == nullptr || registry == nullptr || core_error) {
      ShutdownLocked();
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }

    initialized.store(true, std::memory_order_release);
    return common::Result::Ok();
  }

  void DestroyCaptureStreamLocked() {
    capturing.store(false, std::memory_order_release);
    if (capture_stream != nullptr) {
      // Disconnect first so RT processing stops before stream/listener teardown (no hook race).
      pw_stream_disconnect(capture_stream);
      pw_stream_destroy(capture_stream);
      capture_stream = nullptr;
      capture_listener = {};
    }
    capture_cb = nullptr;
    capture_repacketizer.Reset();
  }

  void DestroyMicStreamLocked() {
    rendering.store(false, std::memory_order_release);
    if (mic_stream != nullptr) {
      // Disconnect first so RT processing stops before stream/listener teardown (no hook race).
      pw_stream_disconnect(mic_stream);
      pw_stream_destroy(mic_stream);
      mic_stream = nullptr;
      mic_listener = {};
    }
    render_cb = nullptr;
    mic_repacketizer.Reset();
  }

  void Shutdown() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    ShutdownLocked();
  }

  void ShutdownLocked() {
    initialized.store(false, std::memory_order_release);
    if (loop != nullptr) {
      {
        ThreadLoopLock guard(loop);
        DestroyCaptureStreamLocked();
        DestroyMicStreamLocked();
        if (default_metadata != nullptr) {
          spa_hook_remove(&metadata_listener);
          pw_proxy_destroy(reinterpret_cast<pw_proxy*>(default_metadata));
          default_metadata = nullptr;
          default_metadata_id = SPA_ID_INVALID;
        }
        if (registry != nullptr) {
          spa_hook_remove(&registry_listener);
          pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
          registry = nullptr;
        }
        if (core != nullptr) {
          spa_hook_remove(&core_listener);
          pw_core_disconnect(core);
          core = nullptr;
        }
      }
      pw_thread_loop_stop(loop);
      if (context != nullptr) {
        pw_context_destroy(context);
        context = nullptr;
      }
      pw_thread_loop_destroy(loop);
      loop = nullptr;
    } else if (context != nullptr) {
      pw_context_destroy(context);
      context = nullptr;
    }

    std::lock_guard<std::mutex> lock(state_mutex);
    nodes.clear();
  }

  void StopSpeakerCapture() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (loop != nullptr) {
      ThreadLoopLock guard(loop);
      DestroyCaptureStreamLocked();
    }
  }

  void StopVirtualMicrophone() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (loop != nullptr) {
      ThreadLoopLock guard(loop);
      DestroyMicStreamLocked();
    }
  }

  common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (!initialized.load(std::memory_order_acquire) || loop == nullptr || core == nullptr) {
      return common::errors::engine::kAudioDeviceNotInited;
    }
    if (route == AudioOutputRoute::kPc) {
      ThreadLoopLock guard(loop);
      active_route = route;
      DestroyCaptureStreamLocked();
      return common::Result::Ok();
    }
    if (!cb) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }

    std::string target_physical_sink;
    if (route == AudioOutputRoute::kBoth) {
      std::lock_guard<std::mutex> lock(state_mutex);
      const std::string candidate =
          !configured_sink_name.empty() ? configured_sink_name : default_sink_name;
      // Guard against feedback loops: never tap our own virtual speaker sink.
      if (!candidate.empty() && candidate != options.speaker_node_name) {
        target_physical_sink = candidate;
      }
    }

    ThreadLoopLock guard(loop);
    DestroyCaptureStreamLocked();
    active_route = route;
    capture_cb = std::move(cb);
    capture_repacketizer.Reset();

    pw_properties* props = nullptr;
    uint32_t stream_flags = PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
    if (route == AudioOutputRoute::kHmd) {
      // Virtual Audio/Sink node ("PICO Virtual Speaker") at 48 kHz stereo, 480/48000 (10 ms).
      props = pw_properties_new(
          PW_KEY_MEDIA_TYPE, "Audio",
          PW_KEY_MEDIA_CATEGORY, "Playback",
          PW_KEY_MEDIA_CLASS, "Audio/Sink",
          PW_KEY_NODE_NAME, options.speaker_node_name.c_str(),
          PW_KEY_NODE_DESCRIPTION, options.speaker_description.c_str(),
          PW_KEY_NODE_NICK, options.speaker_description.c_str(),
          PW_KEY_AUDIO_RATE, "48000",
          PW_KEY_AUDIO_CHANNELS, "2",
          SPA_KEY_AUDIO_POSITION, "[ FL FR ]",
          PW_KEY_NODE_LATENCY, "480/48000",
          PW_KEY_NODE_FORCE_QUANTUM, "480",
          PW_KEY_NODE_FORCE_RATE, "48000",
          PW_KEY_NODE_VIRTUAL, "true",
          PW_KEY_NODE_ALWAYS_PROCESS, "true",
          PW_KEY_PRIORITY_SESSION, "100",
          nullptr);
    } else {
      // "both" mode: tap physical sink .monitor ports while host speakers keep playing!
      props = pw_properties_new(
          PW_KEY_MEDIA_TYPE, "Audio",
          PW_KEY_MEDIA_CATEGORY, "Capture",
          PW_KEY_MEDIA_ROLE, "Music",
          PW_KEY_NODE_NAME, "pico_speaker_monitor_capture",
          PW_KEY_NODE_DESCRIPTION, "PICO Speaker Monitor Capture",
          PW_KEY_STREAM_CAPTURE_SINK, "true",
          PW_KEY_AUDIO_RATE, "48000",
          PW_KEY_AUDIO_CHANNELS, "2",
          PW_KEY_NODE_LATENCY, "480/48000",
          nullptr);
      if (props != nullptr && !target_physical_sink.empty()) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target_physical_sink.c_str());
      }
      stream_flags |= PW_STREAM_FLAG_AUTOCONNECT;
    }

    if (props == nullptr) {
      return common::errors::engine::kMemoryError;
    }

    capture_stream = pw_stream_new(core, options.speaker_description.c_str(), props);
    if (capture_stream == nullptr) {
      return common::errors::engine::kAudioDeviceInternalError;
    }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    static const pw_stream_events kCaptureEvents = {
        PW_VERSION_STREAM_EVENTS,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        &Impl::OnCaptureProcess,
    };
    pw_stream_add_listener(capture_stream, &capture_listener, &kCaptureEvents, this);

    uint8_t pod_buf[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_S16_LE;
    info.rate = kDefaultSampleRateHz;
    info.channels = kDefaultChannels;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[1] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
    };
    capturing.store(true, std::memory_order_release);
    const int rc = pw_stream_connect(capture_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                                     static_cast<pw_stream_flags>(stream_flags), params, 1);
#pragma GCC diagnostic pop

    if (rc < 0) {
      DestroyCaptureStreamLocked();
      return common::errors::engine::kAudioDeviceInternalError;
    }
    return common::Result::Ok();
  }

  common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (!initialized.load(std::memory_order_acquire) || loop == nullptr || core == nullptr) {
      return common::errors::engine::kAudioDeviceNotInited;
    }
    if (!cb) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }

    {
      ThreadLoopLock guard(loop);
      DestroyMicStreamLocked();
      render_cb = std::move(cb);
      mic_repacketizer.Reset();

      pw_properties* props = pw_properties_new(
          PW_KEY_MEDIA_TYPE, "Audio",
          PW_KEY_MEDIA_CATEGORY, "Capture",
          PW_KEY_MEDIA_CLASS, "Audio/Source",
          PW_KEY_NODE_NAME, options.mic_node_name.c_str(),
          PW_KEY_NODE_DESCRIPTION, options.mic_description.c_str(),
          PW_KEY_NODE_NICK, options.mic_description.c_str(),
          PW_KEY_AUDIO_RATE, "48000",
          PW_KEY_AUDIO_CHANNELS, "2",
          SPA_KEY_AUDIO_POSITION, "[ FL FR ]",
          PW_KEY_NODE_LATENCY, "480/48000",
          PW_KEY_NODE_VIRTUAL, "true",
          PW_KEY_NODE_ALWAYS_PROCESS, "true",
          PW_KEY_PRIORITY_SESSION, "100",
          nullptr);
      if (props == nullptr) {
        return common::errors::engine::kMemoryError;
      }

      mic_stream = pw_stream_new(core, options.mic_description.c_str(), props);
      if (mic_stream == nullptr) {
        return common::errors::engine::kAudioDeviceInternalError;
      }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
      static const pw_stream_events kMicEvents = {
          PW_VERSION_STREAM_EVENTS,
          nullptr,
          nullptr,
          nullptr,
          nullptr,
          nullptr,
          nullptr,
          nullptr,
          &Impl::OnMicProcess,
      };
      pw_stream_add_listener(mic_stream, &mic_listener, &kMicEvents, this);

      uint8_t pod_buf[1024];
      spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
      spa_audio_info_raw info{};
      info.format = SPA_AUDIO_FORMAT_S16_LE;
      info.rate = kDefaultSampleRateHz;
      info.channels = kDefaultChannels;
      info.position[0] = SPA_AUDIO_CHANNEL_FL;
      info.position[1] = SPA_AUDIO_CHANNEL_FR;
      const spa_pod* params[1] = {
          spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
      };
      rendering.store(true, std::memory_order_release);
      const int rc = pw_stream_connect(
          mic_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
          static_cast<pw_stream_flags>(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
          params, 1);
#pragma GCC diagnostic pop

      if (rc < 0) {
        DestroyMicStreamLocked();
        return common::errors::engine::kAudioDeviceInternalError;
      }
    }

    if (set_as_default) {
      return SetDefaultMetadataLocked("default.configured.audio.source", options.mic_node_name);
    }
    return common::Result::Ok();
  }

  common::Result SetDefaultMetadata(const char* key, std::string_view node_name) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    return SetDefaultMetadataLocked(key, node_name);
  }

  common::Result SetDefaultMetadataLocked(const char* key, std::string_view node_name) {
    if (!options.allow_default_switching) {
      return common::Result::Ok();
    }
    if (!initialized.load(std::memory_order_acquire) || loop == nullptr) {
      return common::errors::engine::kAudioDeviceNotInited;
    }
    ThreadLoopLock guard(loop);
    if (default_metadata == nullptr) {
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }
    if (node_name.empty()) {
      pw_metadata_set_property(default_metadata, PW_ID_CORE, key, nullptr, nullptr);
    } else {
      const nlohmann::json payload = {{"name", std::string(node_name)}};
      const std::string json_str = payload.dump();
      pw_metadata_set_property(default_metadata, PW_ID_CORE, key, "Spa:String:JSON",
                               json_str.c_str());
    }
    SyncRoundTripLocked();
    return common::Result::Ok();
  }
};

#else  // !OPENPICO_HAS_PIPEWIRE

struct PipeWireAudioBackend::Impl {
  explicit Impl(PipeWireBackendOptions opts) : options(std::move(opts)) {}
  PipeWireBackendOptions options;
  std::atomic<bool> initialized{false};
  std::atomic<bool> capturing{false};
  std::atomic<bool> rendering{false};
  std::atomic<bool> mic_muted{false};
  std::atomic<float> mic_volume{1.0F};
  mutable std::mutex state_mutex;
  std::map<uint32_t, AudioDeviceInfo> nodes;
  std::string default_sink_name;
  std::string configured_sink_name;
  std::string default_source_name;
  std::string configured_source_name;

  common::Result Initialize() { return common::errors::engine::kNotSupported; }
  void Shutdown() {}
  common::Result StartSpeakerCapture(AudioOutputRoute, AudioCaptureCallback) {
    return common::errors::engine::kNotSupported;
  }
  void StopSpeakerCapture() {}
  common::Result StartVirtualMicrophone(bool, AudioRenderCallback) {
    return common::errors::engine::kNotSupported;
  }
  void StopVirtualMicrophone() {}
  common::Result SetDefaultMetadata(const char*, std::string_view) {
    return common::errors::engine::kNotSupported;
  }
};

#endif  // OPENPICO_HAS_PIPEWIRE

PipeWireAudioBackend::PipeWireAudioBackend(PipeWireBackendOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

PipeWireAudioBackend::~PipeWireAudioBackend() {
  Shutdown();
}

common::Result PipeWireAudioBackend::Initialize() {
  return impl_->Initialize();
}

void PipeWireAudioBackend::Shutdown() {
  if (impl_) {
    impl_->Shutdown();
  }
}

bool PipeWireAudioBackend::IsInitialized() const noexcept {
  return impl_ && impl_->initialized.load(std::memory_order_acquire);
}

common::Result PipeWireAudioBackend::StartSpeakerCapture(AudioOutputRoute route,
                                                         AudioCaptureCallback cb) {
  return impl_->StartSpeakerCapture(route, std::move(cb));
}

void PipeWireAudioBackend::StopSpeakerCapture() {
  if (impl_) {
    impl_->StopSpeakerCapture();
  }
}

bool PipeWireAudioBackend::IsCapturing() const noexcept {
  return impl_ && impl_->capturing.load(std::memory_order_acquire);
}

common::Result PipeWireAudioBackend::StartVirtualMicrophone(bool set_as_default,
                                                            AudioRenderCallback cb) {
  return impl_->StartVirtualMicrophone(set_as_default, std::move(cb));
}

void PipeWireAudioBackend::StopVirtualMicrophone() {
  if (impl_) {
    impl_->StopVirtualMicrophone();
  }
}

bool PipeWireAudioBackend::IsRendering() const noexcept {
  return impl_ && impl_->rendering.load(std::memory_order_acquire);
}

void PipeWireAudioBackend::SetMicMute(bool muted) {
  impl_->mic_muted.store(muted, std::memory_order_release);
}

void PipeWireAudioBackend::SetMicVolume(float volume_0_to_1) {
  if (std::isnan(volume_0_to_1)) {
    return;
  }
  impl_->mic_volume.store(std::clamp(volume_0_to_1, 0.0F, 1.0F), std::memory_order_release);
}

std::vector<AudioDeviceInfo> PipeWireAudioBackend::GetSpeakers() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  const std::string def_id = !impl_->configured_sink_name.empty() ? impl_->configured_sink_name
                                                                  : impl_->default_sink_name;
  std::vector<AudioDeviceInfo> out;
  for (const auto& [id, dev] : impl_->nodes) {
    (void)id;
    if (dev.role == AudioDeviceRole::kSpeaker) {
      AudioDeviceInfo copy = dev;
      copy.is_default = (copy.id == def_id);
      out.push_back(std::move(copy));
    }
  }
  return out;
}

std::vector<AudioDeviceInfo> PipeWireAudioBackend::GetMicrophones() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  const std::string def_id = !impl_->configured_source_name.empty() ? impl_->configured_source_name
                                                                    : impl_->default_source_name;
  std::vector<AudioDeviceInfo> out;
  for (const auto& [id, dev] : impl_->nodes) {
    (void)id;
    if (dev.role == AudioDeviceRole::kMicrophone) {
      AudioDeviceInfo copy = dev;
      copy.is_default = (copy.id == def_id);
      out.push_back(std::move(copy));
    }
  }
  return out;
}

std::string PipeWireAudioBackend::GetDefaultSpeakerId() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return !impl_->configured_sink_name.empty() ? impl_->configured_sink_name
                                              : impl_->default_sink_name;
}

std::string PipeWireAudioBackend::GetDefaultMicrophoneId() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return !impl_->configured_source_name.empty() ? impl_->configured_source_name
                                                : impl_->default_source_name;
}

common::Result PipeWireAudioBackend::SetDefaultSpeaker(std::string_view device_id) {
  return impl_->SetDefaultMetadata("default.configured.audio.sink", device_id);
}

common::Result PipeWireAudioBackend::SetDefaultMicrophone(std::string_view device_id) {
  return impl_->SetDefaultMetadata("default.configured.audio.source", device_id);
}

}  // namespace openpico::media::audio
