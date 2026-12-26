#include "openpico/media/audio/pipewire_audio_backend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_ring_buffer.h"

#if defined(OPENPICO_HAS_PIPEWIRE)
#if defined(__clang__)
#define OPENPICO_PW_DIAG_PUSH                                          \
  _Pragma("clang diagnostic push")                                     \
  _Pragma("clang diagnostic ignored \"-Wpedantic\"")                   \
  _Pragma("clang diagnostic ignored \"-Wconversion\"")                 \
  _Pragma("clang diagnostic ignored \"-Wsign-conversion\"")            \
  _Pragma("clang diagnostic ignored \"-Wmissing-field-initializers\"") \
  _Pragma("clang diagnostic ignored \"-Wshadow\"")                     \
  _Pragma("clang diagnostic ignored \"-Wgnu-statement-expression\"")   \
  _Pragma("clang diagnostic ignored \"-Wc99-extensions\"")             \
  _Pragma("clang diagnostic ignored \"-Wzero-length-array\"")          \
  _Pragma("clang diagnostic ignored \"-Wnested-anon-types\"")
#define OPENPICO_PW_DIAG_POP _Pragma("clang diagnostic pop")
#else
#define OPENPICO_PW_DIAG_PUSH                                        \
  _Pragma("GCC diagnostic push")                                     \
  _Pragma("GCC diagnostic ignored \"-Wpedantic\"")                   \
  _Pragma("GCC diagnostic ignored \"-Wconversion\"")                 \
  _Pragma("GCC diagnostic ignored \"-Wsign-conversion\"")            \
  _Pragma("GCC diagnostic ignored \"-Wmissing-field-initializers\"") \
  _Pragma("GCC diagnostic ignored \"-Wshadow\"")
#define OPENPICO_PW_DIAG_POP _Pragma("GCC diagnostic pop")
#endif

OPENPICO_PW_DIAG_PUSH
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
OPENPICO_PW_DIAG_POP

// Compatibility key fallbacks for older LTS PipeWire (e.g. Ubuntu 22.04 PipeWire 0.3.48).
#ifndef PW_KEY_NODE_VIRTUAL
#define PW_KEY_NODE_VIRTUAL "node.virtual"
#endif
#ifndef PW_KEY_NODE_ALWAYS_PROCESS
#define PW_KEY_NODE_ALWAYS_PROCESS "node.always-process"
#endif
#ifndef PW_KEY_NODE_FORCE_QUANTUM
#define PW_KEY_NODE_FORCE_QUANTUM "node.force-quantum"
#endif
#ifndef PW_KEY_NODE_FORCE_RATE
#define PW_KEY_NODE_FORCE_RATE "node.force-rate"
#endif
#ifndef PW_KEY_STREAM_CAPTURE_SINK
#define PW_KEY_STREAM_CAPTURE_SINK "stream.capture.sink"
#endif
#ifndef PW_KEY_TARGET_OBJECT
#define PW_KEY_TARGET_OBJECT "target.object"
#endif
#ifndef SPA_KEY_AUDIO_POSITION
#define SPA_KEY_AUDIO_POSITION "audio.position"
#endif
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

std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1u);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1u);
  }
  return sv;
}

bool HasNodeWithRole(const std::vector<AudioDeviceInfo>& nodes, std::string_view name,
                     AudioDeviceRole role) noexcept {
  if (name.empty()) {
    return false;
  }
  return std::any_of(nodes.begin(), nodes.end(), [&](const AudioDeviceInfo& dev) {
    return dev.role == role && dev.id == name;
  });
}

}  // namespace

std::string PipeWireAudioBackend::ExtractNameFromMetadataValue(std::string_view value) {
  const std::string_view trimmed = TrimAsciiWhitespace(value);
  if (trimmed.empty()) {
    return {};
  }
  const auto parsed = nlohmann::json::parse(trimmed.begin(), trimmed.end(), nullptr, false);
  if (!parsed.is_discarded()) {
    if (parsed.is_object()) {
      if (const auto it = parsed.find("name"); it != parsed.end() && it->is_string()) {
        return std::string(TrimAsciiWhitespace(it->get_ref<const std::string&>()));
      }
      return {};
    }
    if (parsed.is_string()) {
      return std::string(TrimAsciiWhitespace(parsed.get_ref<const std::string&>()));
    }
    return {};
  }
  if (trimmed.front() == '{' || trimmed.front() == '[' || trimmed.front() == '"') {
    return {};
  }
  return std::string(trimmed);
}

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

std::string PipeWireAudioBackend::ResolveEffectiveDefaultDevice(
    std::string_view default_name, std::string_view configured_name,
    std::string_view pico_virtual_name, AudioDeviceRole role,
    const std::vector<AudioDeviceInfo>& known_nodes) {
  // Always surface a configured PICO virtual device so crash/teardown recovery detects it even
  // if the virtual node is no longer present in the PipeWire registry.
  if (!pico_virtual_name.empty() && configured_name == pico_virtual_name) {
    return std::string(configured_name);
  }
  // Prefer WirePlumber's actual active default.audio.{sink,source} when it exists with matching
  // role (avoids both stale unplugged configured sinks and sink-monitor fallback sources).
  if (HasNodeWithRole(known_nodes, default_name, role)) {
    return std::string(default_name);
  }
  if (HasNodeWithRole(known_nodes, configured_name, role)) {
    return std::string(configured_name);
  }
  if (!default_name.empty()) {
    return std::string(default_name);
  }
  return std::string(configured_name);
}

std::string PipeWireAudioBackend::ResolveMonitorTargetSink(
    std::string_view default_sink_name, std::string_view configured_sink_name,
    std::string_view pico_speaker_name, const std::vector<AudioDeviceInfo>& known_nodes) {
  if (!default_sink_name.empty() && default_sink_name != pico_speaker_name &&
      HasNodeWithRole(known_nodes, default_sink_name, AudioDeviceRole::kSpeaker)) {
    return std::string(default_sink_name);
  }
  if (!configured_sink_name.empty() && configured_sink_name != pico_speaker_name &&
      HasNodeWithRole(known_nodes, configured_sink_name, AudioDeviceRole::kSpeaker)) {
    return std::string(configured_sink_name);
  }
  for (const auto& dev : known_nodes) {
    if (dev.role == AudioDeviceRole::kSpeaker && !dev.is_virtual &&
        dev.id != pico_speaker_name) {
      return dev.id;
    }
  }
  if (!default_sink_name.empty() && default_sink_name != pico_speaker_name) {
    return std::string(default_sink_name);
  }
  if (!configured_sink_name.empty() && configured_sink_name != pico_speaker_name) {
    return std::string(configured_sink_name);
  }
  return {};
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
  std::atomic<bool> core_error{false};

  std::atomic<bool> initialized{false};
  std::atomic<bool> core_disconnected{false};
  std::atomic<bool> reconnect_pending{false};
  std::atomic<bool> capturing{false};
  std::atomic<bool> rendering{false};
  std::atomic<bool> mic_muted{false};
  std::atomic<float> mic_volume{1.0F};

  std::atomic<AudioOutputRoute> active_route{AudioOutputRoute::kHmd};
  AudioCaptureCallback capture_cb;
  AudioRenderCallback render_cb;
  AudioChunkRepacketizer capture_repacketizer{kChunkBytes10Ms, 65536};
  AudioRenderRepacketizer mic_repacketizer{kChunkBytes10Ms, 65536};

  // Dedicated non-RT dispatch thread isolating PipeWire RT capture callbacks from network I/O.
  std::thread capture_dispatch_thread;
  std::atomic<bool> capture_dispatch_stop{false};
  std::atomic<bool> capture_waiter_sleeping{false};
  // 32-bit atomic uses direct Linux FUTEX_WAIT/WAKE without libstdc++ shared waiter proxy.
  std::atomic<uint32_t> capture_wake_seq{0};

  // Lock-free atomic health telemetry counters.
  std::atomic<uint64_t> capture_rt_callbacks{0};
  std::atomic<uint64_t> capture_dispatched_chunks{0};
  std::atomic<uint64_t> capture_corrupted_chunks{0};
  std::atomic<uint64_t> capture_stream_errors{0};
  std::atomic<uint64_t> mic_rt_callbacks{0};
  std::atomic<uint64_t> mic_pulled_chunks{0};
  std::atomic<uint64_t> mic_stream_errors{0};
  std::atomic<uint32_t> negotiated_capture_rate{0};
  std::atomic<uint32_t> negotiated_capture_channels{0};
  std::atomic<uint32_t> negotiated_mic_rate{0};
  std::atomic<uint32_t> negotiated_mic_channels{0};

  // Strict lock hierarchy: lifecycle_mutex -> pw_thread_loop_lock(loop) -> state_mutex.
  // RT audio callbacks (OnCaptureProcess / OnMicProcess) NEVER acquire any mutex.
  // capture_dispatch_thread NEVER acquires lifecycle_mutex, pw_thread_loop_lock, or state_mutex.
  mutable std::mutex lifecycle_mutex;
  mutable std::mutex state_mutex;
  std::map<uint32_t, AudioDeviceInfo> nodes;
  std::string default_sink_name;
  std::string configured_sink_name;
  std::string default_source_name;
  std::string configured_source_name;
  std::string active_monitor_target;
  std::string saved_prev_sink_before_pico;
  std::string saved_prev_source_before_pico;

  std::vector<AudioDeviceInfo> SnapshotNodesLocked() const {
    std::vector<AudioDeviceInfo> out;
    out.reserve(nodes.size());
    for (const auto& [id, dev] : nodes) {
      (void)id;
      out.push_back(dev);
    }
    return out;
  }

  std::string EffectiveDefaultSpeakerLocked() const {
    return ResolveEffectiveDefaultDevice(default_sink_name, configured_sink_name,
                                         options.speaker_node_name, AudioDeviceRole::kSpeaker,
                                         SnapshotNodesLocked());
  }

  std::string EffectiveDefaultMicrophoneLocked() const {
    return ResolveEffectiveDefaultDevice(default_source_name, configured_source_name,
                                         options.mic_node_name, AudioDeviceRole::kMicrophone,
                                         SnapshotNodesLocked());
  }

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
    if (id == PW_ID_CORE || res == -EPIPE) {
      self->core_error.store(true, std::memory_order_release);
      self->core_disconnected.store(true, std::memory_order_release);
      self->reconnect_pending.store(true, std::memory_order_release);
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
        (value != nullptr) ? ExtractNameFromMetadataValue(value) : std::string{};

    std::string retarget_sink;
    {
      std::lock_guard<std::mutex> lock(self->state_mutex);
      if (k == "default.audio.sink") {
        self->default_sink_name = parsed_name;
        if (self->capturing.load(std::memory_order_acquire) &&
            self->active_route.load(std::memory_order_acquire) == AudioOutputRoute::kBoth &&
            !parsed_name.empty() && parsed_name != self->options.speaker_node_name &&
            parsed_name != self->active_monitor_target) {
          const auto snap = self->SnapshotNodesLocked();
          if (HasNodeWithRole(snap, parsed_name, AudioDeviceRole::kSpeaker)) {
            retarget_sink = parsed_name;
            self->active_monitor_target = parsed_name;
          }
        }
      } else if (k == "default.configured.audio.sink") {
        self->configured_sink_name = parsed_name;
      } else if (k == "default.audio.source") {
        self->default_source_name = parsed_name;
      } else if (k == "default.configured.audio.source") {
        self->configured_source_name = parsed_name;
      }
    }

    // Dynamically retarget active "both"-mode monitor capture when the user switches speakers.
    if (!retarget_sink.empty() && self->capture_stream != nullptr &&
        self->default_metadata != nullptr) {
      const uint32_t node_id = pw_stream_get_node_id(self->capture_stream);
      if (node_id != PW_ID_ANY) {
        OPENPICO_PW_DIAG_PUSH
        pw_metadata_set_property(self->default_metadata, node_id, PW_KEY_TARGET_OBJECT,
                                 "Spa:String", retarget_sink.c_str());
#if !(defined(PW_CHECK_VERSION) && PW_CHECK_VERSION(0, 3, 64))
        pw_metadata_set_property(self->default_metadata, node_id, "node.target", "Spa:String",
                                 retarget_sink.c_str());
#endif
        OPENPICO_PW_DIAG_POP
        OPENPICO_LOG_INFO("PipeWireAudioBackend: retargeted both-mode monitor capture -> '{}'",
                          retarget_sink);
      }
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
    OPENPICO_PW_DIAG_PUSH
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
    OPENPICO_PW_DIAG_POP
  }

  static void OnCaptureStateChanged(void* data, enum pw_stream_state old_state,
                                    enum pw_stream_state state, const char* error) {
    (void)old_state;
    auto* self = static_cast<Impl*>(data);
    if (state == PW_STREAM_STATE_ERROR) {
      self->capture_stream_errors.fetch_add(1, std::memory_order_relaxed);
      OPENPICO_LOG_WARN("PipeWire capture stream error: {}", error != nullptr ? error : "unknown");
    } else if (state == PW_STREAM_STATE_STREAMING) {
      OPENPICO_LOG_INFO("PipeWire capture stream streaming (route={}, rate={}Hz, ch={})",
                        static_cast<uint32_t>(self->active_route.load(std::memory_order_acquire)),
                        self->negotiated_capture_rate.load(std::memory_order_relaxed),
                        self->negotiated_capture_channels.load(std::memory_order_relaxed));
    }
  }

  static void OnCaptureParamChanged(void* data, uint32_t id, const spa_pod* param) {
    if (param == nullptr || id != SPA_PARAM_Format) {
      return;
    }
    auto* self = static_cast<Impl*>(data);
    spa_audio_info_raw info{};
    if (spa_format_audio_raw_parse(param, &info) >= 0) {
      self->negotiated_capture_rate.store(info.rate, std::memory_order_release);
      self->negotiated_capture_channels.store(info.channels, std::memory_order_release);
      if (info.format != SPA_AUDIO_FORMAT_S16_LE || info.rate != kDefaultSampleRateHz ||
          info.channels != kDefaultChannels) {
        OPENPICO_LOG_WARN(
            "PipeWire capture negotiated unexpected format: fmt={} rate={} ch={} "
            "(expected S16_LE 48000Hz 2ch)",
            static_cast<uint32_t>(info.format), info.rate, info.channels);
      }
    }
  }

  static void OnMicStateChanged(void* data, enum pw_stream_state old_state,
                                enum pw_stream_state state, const char* error) {
    (void)old_state;
    auto* self = static_cast<Impl*>(data);
    if (state == PW_STREAM_STATE_ERROR) {
      self->mic_stream_errors.fetch_add(1, std::memory_order_relaxed);
      OPENPICO_LOG_WARN("PipeWire virtual mic stream error: {}",
                        error != nullptr ? error : "unknown");
    } else if (state == PW_STREAM_STATE_STREAMING) {
      OPENPICO_LOG_INFO("PipeWire virtual mic stream streaming (rate={}Hz, ch={})",
                        self->negotiated_mic_rate.load(std::memory_order_relaxed),
                        self->negotiated_mic_channels.load(std::memory_order_relaxed));
    }
  }

  static void OnMicParamChanged(void* data, uint32_t id, const spa_pod* param) {
    if (param == nullptr || id != SPA_PARAM_Format) {
      return;
    }
    auto* self = static_cast<Impl*>(data);
    spa_audio_info_raw info{};
    if (spa_format_audio_raw_parse(param, &info) >= 0) {
      self->negotiated_mic_rate.store(info.rate, std::memory_order_release);
      self->negotiated_mic_channels.store(info.channels, std::memory_order_release);
      if (info.format != SPA_AUDIO_FORMAT_S16_LE || info.rate != kDefaultSampleRateHz ||
          info.channels != kDefaultChannels) {
        OPENPICO_LOG_WARN(
            "PipeWire virtual mic negotiated unexpected format: fmt={} rate={} ch={} "
            "(expected S16_LE 48000Hz 2ch)",
            static_cast<uint32_t>(info.format), info.rate, info.channels);
      }
    }
  }

  // Strictly lock-free, wait-free PipeWire RT capture callback.
  // Never invokes capture_cb or locks any mutex on the RT thread; pushes into SPSC ring and
  // wakes the dedicated non-RT capture_dispatch_thread when a full 10 ms chunk is ready.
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
      self->capture_rt_callbacks.fetch_add(1, std::memory_order_relaxed);
      const spa_chunk* chunk = spa_buf->datas[0].chunk;
      const uint32_t maxsize = spa_buf->datas[0].maxsize;
      const bool corrupted =
          (static_cast<uint32_t>(chunk->flags) & static_cast<uint32_t>(SPA_CHUNK_FLAG_CORRUPTED)) !=
          0u;
      if (corrupted) {
        self->capture_corrupted_chunks.fetch_add(1, std::memory_order_relaxed);
      } else if (chunk->size > 0 && chunk->offset < maxsize) {
        const size_t clamped_size =
            std::min<size_t>(chunk->size, static_cast<size_t>(maxsize - chunk->offset));
        // Align down to whole 4-byte stereo S16LE frames and copy via byte span (alignment safe).
        const size_t frame_aligned = clamped_size & ~size_t{3};
        if (frame_aligned > 0) {
          const auto* base_ptr =
              static_cast<const std::byte*>(spa_buf->datas[0].data) + chunk->offset;
          const size_t pushed = self->capture_repacketizer.PushS16Bytes(
              std::span<const std::byte>(base_ptr, frame_aligned));
          if (pushed > 0 && self->capture_repacketizer.QueuedBytes() >= kChunkBytes10Ms) {
            self->capture_wake_seq.fetch_add(1, std::memory_order_seq_cst);
            if (self->capture_waiter_sleeping.load(std::memory_order_seq_cst)) {
              self->capture_wake_seq.notify_one();
            }
          }
        }
      }
    }
    pw_stream_queue_buffer(self->capture_stream, pw_buf);
  }

  void RunCaptureDispatchLoop() {
    size_t last_overflow_warned = 0;
    while (true) {
      const size_t drained = capture_repacketizer.DrainChunks(capture_cb);
      if (drained > 0) {
        capture_dispatched_chunks.fetch_add(drained, std::memory_order_relaxed);
        const size_t overflow = capture_repacketizer.OverflowSampleCount();
        if (overflow > last_overflow_warned &&
            (last_overflow_warned == 0 || (overflow - last_overflow_warned) >= 48000u)) {
          OPENPICO_LOG_WARN("PipeWire capture SPSC ring overflowed (dropped_samples={})", overflow);
          last_overflow_warned = overflow;
        }
      }
      if (capture_dispatch_stop.load(std::memory_order_acquire)) {
        break;
      }
      const uint32_t seq = capture_wake_seq.load(std::memory_order_acquire);
      if (capture_repacketizer.QueuedBytes() >= kChunkBytes10Ms ||
          capture_dispatch_stop.load(std::memory_order_acquire)) {
        continue;
      }
      capture_waiter_sleeping.store(true, std::memory_order_seq_cst);
      if (capture_wake_seq.load(std::memory_order_seq_cst) == seq &&
          !capture_dispatch_stop.load(std::memory_order_seq_cst)) {
        capture_wake_seq.wait(seq, std::memory_order_acquire);
      }
      capture_waiter_sleeping.store(false, std::memory_order_relaxed);
    }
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
      self->mic_rt_callbacks.fetch_add(1, std::memory_order_relaxed);
      const uint32_t stride = static_cast<uint32_t>(kBytesPerFrameStereoS16);
      const uint32_t max_frames = spa_buf->datas[0].maxsize / stride;
      uint32_t n_frames = kChunkFrames10Ms;
#if defined(PW_CHECK_VERSION) && PW_CHECK_VERSION(0, 3, 50)
      if (pw_buf->requested > 0) {
        n_frames = static_cast<uint32_t>(
            std::min<uint64_t>(pw_buf->requested, static_cast<uint64_t>(max_frames)));
      } else {
        n_frames = std::min(n_frames, max_frames);
      }
#else
      n_frames = std::min(n_frames, max_frames);
#endif

      auto* out_samples = static_cast<int16_t*>(spa_buf->datas[0].data);
      const size_t n_samples = static_cast<size_t>(n_frames) * kDefaultChannels;
      if (n_samples > 0) {
        std::span<int16_t> out_span(out_samples, n_samples);
        if (self->rendering.load(std::memory_order_acquire) && self->render_cb) {
          const size_t pulled = self->mic_repacketizer.Pull(out_span, self->render_cb);
          if (pulled > 0) {
            self->mic_pulled_chunks.fetch_add(pulled, std::memory_order_relaxed);
          }
          if (self->mic_muted.load(std::memory_order_acquire)) {
            std::memset(out_span.data(), 0, out_span.size_bytes());
          } else {
            ApplyGainS16(out_span, self->mic_volume.load(std::memory_order_acquire));
          }
        } else {
          std::memset(out_span.data(), 0, out_span.size_bytes());
        }
      }

      pw_buf->size = n_frames;
      spa_buf->datas[0].chunk->offset = 0;
      spa_buf->datas[0].chunk->stride = static_cast<int32_t>(stride);
      spa_buf->datas[0].chunk->size = n_frames * stride;
    }
    pw_stream_queue_buffer(self->mic_stream, pw_buf);
  }

  void SyncRoundTripLocked() {
    if (core == nullptr || loop == nullptr || core_error.load(std::memory_order_acquire)) {
      return;
    }
    sync_done = false;
    OPENPICO_PW_DIAG_PUSH
    sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
    OPENPICO_PW_DIAG_POP
    if (sync_seq < 0) {
      core_error.store(true, std::memory_order_release);
      core_disconnected.store(true, std::memory_order_release);
      reconnect_pending.store(true, std::memory_order_release);
      return;
    }
    const int64_t timeout_ns =
        static_cast<int64_t>(std::max<uint32_t>(options.connect_timeout_ms, 100u)) *
        int64_t{1000000};
    struct timespec abstime{};
    if (pw_thread_loop_get_time(loop, &abstime, timeout_ns) != 0) {
      return;
    }
    while (!sync_done && !core_error.load(std::memory_order_acquire)) {
      if (pw_thread_loop_timed_wait_full(loop, &abstime) != 0) {
        break;
      }
    }
  }

  common::Result Initialize() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    return InitializeLocked();
  }

  common::Result InitializeLocked() {
    if (initialized.load(std::memory_order_acquire)) {
      return common::Result::Ok();
    }
    EnsurePipeWireInit();
    core_error.store(false, std::memory_order_release);
    core_disconnected.store(false, std::memory_order_release);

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
        OPENPICO_LOG_WARN(
            "PipeWireAudioBackend: unable to connect to PipeWire daemon; verify "
            "'systemctl --user status pipewire wireplumber' is active (PulseAudio-only "
            "systems without pipewire/pipewire-pulse are unsupported for virtual audio)");
      } else {
        OPENPICO_PW_DIAG_PUSH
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
        OPENPICO_PW_DIAG_POP
        SyncRoundTripLocked();
        // Second round-trip captures metadata property events bound during first sync.
        if (default_metadata != nullptr && !core_error.load(std::memory_order_acquire)) {
          SyncRoundTripLocked();
        }
      }
    }

    if (core == nullptr || registry == nullptr || core_error.load(std::memory_order_acquire)) {
      // Preserve reconnect_pending so transient daemon restarts are retried on subsequent calls.
      ShutdownLocked(/*clear_reconnect_pending=*/false);
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }

    initialized.store(true, std::memory_order_release);
    core_disconnected.store(false, std::memory_order_release);
    reconnect_pending.store(false, std::memory_order_release);
    return common::Result::Ok();
  }

  common::Result EnsureConnectedLocked() {
    const bool is_init = initialized.load(std::memory_order_acquire);
    const bool needs_reconnect =
        (is_init && core_disconnected.load(std::memory_order_acquire)) ||
        reconnect_pending.load(std::memory_order_acquire);
    if (needs_reconnect) {
      OPENPICO_LOG_WARN("PipeWireAudioBackend: daemon disconnected; attempting clean reconnect");
      reconnect_pending.store(true, std::memory_order_release);
      ShutdownLocked(/*clear_reconnect_pending=*/false);
      return InitializeLocked();
    }
    if (!is_init || loop == nullptr || core == nullptr) {
      return common::errors::engine::kAudioDeviceNotInited;
    }
    return common::Result::Ok();
  }

  // Must be called with lifecycle_mutex held and pw_thread_loop_lock NOT held.
  void TeardownCaptureStreamOutsideLoopLock() {
    if (loop != nullptr) {
      ThreadLoopLock guard(loop);
      capturing.store(false, std::memory_order_release);
      if (capture_stream != nullptr) {
        // Disconnect first so RT callbacks stop completely before joining dispatch thread.
        pw_stream_disconnect(capture_stream);
        pw_stream_destroy(capture_stream);
        capture_stream = nullptr;
        capture_listener = {};
      }
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        active_monitor_target.clear();
      }
    } else {
      capturing.store(false, std::memory_order_release);
    }

    capture_dispatch_stop.store(true, std::memory_order_seq_cst);
    capture_wake_seq.fetch_add(1, std::memory_order_seq_cst);
    capture_wake_seq.notify_one();
    if (capture_dispatch_thread.joinable()) {
      capture_dispatch_thread.join();
    }
    capture_dispatch_stop.store(false, std::memory_order_relaxed);
    capture_waiter_sleeping.store(false, std::memory_order_relaxed);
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

  // Must be called with lifecycle_mutex held and pw_thread_loop_lock NOT held.
  void RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole role) {
    if (!options.allow_default_switching || !initialized.load(std::memory_order_acquire) ||
        loop == nullptr || core_disconnected.load(std::memory_order_acquire)) {
      return;
    }
    const char* key = (role == AudioDeviceRole::kSpeaker) ? "default.configured.audio.sink"
                                                          : "default.configured.audio.source";
    const std::string& pico_name =
        (role == AudioDeviceRole::kSpeaker) ? options.speaker_node_name : options.mic_node_name;
    std::string restore_target;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      const std::string& cur_cfg =
          (role == AudioDeviceRole::kSpeaker) ? configured_sink_name : configured_source_name;
      if (cur_cfg != pico_name) {
        return;
      }
      const auto snap = SnapshotNodesLocked();
      const std::string& saved_prev = (role == AudioDeviceRole::kSpeaker)
                                          ? saved_prev_sink_before_pico
                                          : saved_prev_source_before_pico;
      if (!saved_prev.empty() && saved_prev != pico_name &&
          HasNodeWithRole(snap, saved_prev, role)) {
        restore_target = saved_prev;
      } else {
        for (const auto& dev : snap) {
          if (dev.role == role && !dev.is_virtual && dev.id != pico_name) {
            restore_target = dev.id;
            break;
          }
        }
      }
    }

    OPENPICO_LOG_INFO(
        "PipeWireAudioBackend: clearing dangling {}='{}' -> '{}'", key, pico_name,
        restore_target.empty() ? "<wireplumber-auto>" : restore_target);
    (void)SetDefaultMetadataLocked(key, restore_target);
  }

  void Shutdown() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    ShutdownLocked(/*clear_reconnect_pending=*/true);
  }

  void ShutdownLocked(bool clear_reconnect_pending = true) {
    RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kMicrophone);
    RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kSpeaker);
    TeardownCaptureStreamOutsideLoopLock();
    initialized.store(false, std::memory_order_release);
    if (clear_reconnect_pending) {
      core_disconnected.store(false, std::memory_order_release);
      reconnect_pending.store(false, std::memory_order_release);
    }
    if (loop != nullptr) {
      {
        ThreadLoopLock guard(loop);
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
    default_sink_name.clear();
    configured_sink_name.clear();
    default_source_name.clear();
    configured_source_name.clear();
    active_monitor_target.clear();
    saved_prev_sink_before_pico.clear();
    saved_prev_source_before_pico.clear();
  }

  void StopSpeakerCapture() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kSpeaker);
    TeardownCaptureStreamOutsideLoopLock();
  }

  void StopVirtualMicrophone() {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kMicrophone);
    if (loop != nullptr) {
      ThreadLoopLock guard(loop);
      DestroyMicStreamLocked();
    }
  }

  common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (const common::Result conn_res = EnsureConnectedLocked(); !conn_res) {
      return conn_res;
    }
    if (route == AudioOutputRoute::kPc) {
      RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kSpeaker);
      TeardownCaptureStreamOutsideLoopLock();
      active_route.store(route, std::memory_order_release);
      return common::Result::Ok();
    }
    if (!cb) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }

    if (route == AudioOutputRoute::kBoth) {
      RestoreDefaultIfPointingToPicoLocked(AudioDeviceRole::kSpeaker);
    }

    std::string target_physical_sink;
    if (route == AudioOutputRoute::kBoth) {
      std::lock_guard<std::mutex> lock(state_mutex);
      target_physical_sink = ResolveMonitorTargetSink(
          default_sink_name, configured_sink_name, options.speaker_node_name,
          SnapshotNodesLocked());
    }

    TeardownCaptureStreamOutsideLoopLock();
    active_route.store(route, std::memory_order_release);
    capture_cb = std::move(cb);
    capture_repacketizer.Reset();
    capture_dispatch_stop.store(false, std::memory_order_release);
    capture_waiter_sleeping.store(false, std::memory_order_release);
    capture_dispatch_thread = std::thread([this]() { RunCaptureDispatchLoop(); });

    int connect_rc = 0;
    {
      ThreadLoopLock guard(loop);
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
        // "both" mode: tap active physical sink .monitor ports while host speakers keep playing!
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
#if !(defined(PW_CHECK_VERSION) && PW_CHECK_VERSION(0, 3, 64))
          pw_properties_set(props, "node.target", target_physical_sink.c_str());
#endif
        }
        stream_flags |= PW_STREAM_FLAG_AUTOCONNECT;
      }

      if (props == nullptr) {
        connect_rc = -ENOMEM;
      } else {
        capture_stream = pw_stream_new(core, options.speaker_description.c_str(), props);
        if (capture_stream == nullptr) {
          connect_rc = -EIO;
        } else {
          OPENPICO_PW_DIAG_PUSH
          static const pw_stream_events kCaptureEvents = {
              PW_VERSION_STREAM_EVENTS,
              nullptr,
              &Impl::OnCaptureStateChanged,
              nullptr,
              nullptr,
              &Impl::OnCaptureParamChanged,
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
          {
            std::lock_guard<std::mutex> lock(state_mutex);
            active_monitor_target = target_physical_sink;
          }
          capturing.store(true, std::memory_order_release);
          connect_rc = pw_stream_connect(capture_stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                                         static_cast<pw_stream_flags>(stream_flags), params, 1);
          OPENPICO_PW_DIAG_POP
          if (connect_rc >= 0) {
            SyncRoundTripLocked();
          }
        }
      }
    }

    if (connect_rc < 0) {
      TeardownCaptureStreamOutsideLoopLock();
      return (connect_rc == -ENOMEM) ? common::errors::engine::kMemoryError
                                     : common::errors::engine::kAudioDeviceInternalError;
    }

    if (route == AudioOutputRoute::kBoth) {
      OPENPICO_LOG_INFO("PipeWireAudioBackend: started both-mode monitor capture (target='{}')",
                        target_physical_sink.empty() ? "<default>" : target_physical_sink);
    } else if (options.allow_default_switching) {
      // If AudioDeviceManager requested PICO Virtual Speaker default before the node existed,
      // re-assert metadata now that the node is live so WirePlumber activates it immediately.
      bool reassert_default = false;
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        reassert_default = (configured_sink_name == options.speaker_node_name &&
                            default_sink_name != options.speaker_node_name);
      }
      if (reassert_default) {
        (void)SetDefaultMetadataLocked("default.configured.audio.sink", options.speaker_node_name);
      }
    }
    return common::Result::Ok();
  }

  common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (const common::Result conn_res = EnsureConnectedLocked(); !conn_res) {
      return conn_res;
    }
    if (!cb) {
      return common::errors::engine::kAudioDeviceInvalidParam;
    }

    {
      ThreadLoopLock guard(loop);
      DestroyMicStreamLocked();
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
        render_cb = nullptr;
        return common::errors::engine::kMemoryError;
      }

      mic_stream = pw_stream_new(core, options.mic_description.c_str(), props);
      if (mic_stream == nullptr) {
        render_cb = nullptr;
        return common::errors::engine::kAudioDeviceInternalError;
      }
      render_cb = std::move(cb);

      OPENPICO_PW_DIAG_PUSH
      static const pw_stream_events kMicEvents = {
          PW_VERSION_STREAM_EVENTS,
          nullptr,
          &Impl::OnMicStateChanged,
          nullptr,
          nullptr,
          &Impl::OnMicParamChanged,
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
      OPENPICO_PW_DIAG_POP

      if (rc < 0) {
        DestroyMicStreamLocked();
        return common::errors::engine::kAudioDeviceInternalError;
      }
      SyncRoundTripLocked();
    }

    if (set_as_default) {
      return SetDefaultMetadataLocked("default.configured.audio.source", options.mic_node_name);
    }
    if (options.allow_default_switching) {
      bool reassert_default = false;
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        reassert_default = (configured_source_name == options.mic_node_name &&
                            default_source_name != options.mic_node_name);
      }
      if (reassert_default) {
        (void)SetDefaultMetadataLocked("default.configured.audio.source", options.mic_node_name);
      }
    }
    return common::Result::Ok();
  }

  common::Result SetDefaultMetadata(const char* key, std::string_view node_name) {
    std::lock_guard<std::mutex> lifecycle_guard(lifecycle_mutex);
    if (const common::Result conn_res = EnsureConnectedLocked(); !conn_res) {
      return conn_res;
    }
    return SetDefaultMetadataLocked(key, node_name);
  }

  common::Result SetDefaultMetadataLocked(const char* key, std::string_view node_name) {
    if (!options.allow_default_switching) {
      return common::Result::Ok();
    }
    if (!initialized.load(std::memory_order_acquire) || loop == nullptr) {
      return common::errors::engine::kAudioDeviceNotInited;
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      const std::string_view key_sv(key);
      if (key_sv == "default.configured.audio.sink") {
        if (node_name == options.speaker_node_name) {
          if (saved_prev_sink_before_pico.empty()) {
            const std::string cur = EffectiveDefaultSpeakerLocked();
            if (!cur.empty() && cur != options.speaker_node_name) {
              saved_prev_sink_before_pico = cur;
            }
          }
        } else {
          saved_prev_sink_before_pico.clear();
        }
      } else if (key_sv == "default.configured.audio.source") {
        if (node_name == options.mic_node_name) {
          if (saved_prev_source_before_pico.empty()) {
            const std::string cur = EffectiveDefaultMicrophoneLocked();
            if (!cur.empty() && cur != options.mic_node_name) {
              saved_prev_source_before_pico = cur;
            }
          }
        } else {
          saved_prev_source_before_pico.clear();
        }
      }
    }

    ThreadLoopLock guard(loop);
    if (default_metadata == nullptr) {
      return common::errors::engine::kPlatformAudioDeviceNotExisted;
    }
    OPENPICO_PW_DIAG_PUSH
    if (node_name.empty()) {
      pw_metadata_set_property(default_metadata, PW_ID_CORE, key, nullptr, nullptr);
    } else {
      const nlohmann::json payload = {{"name", std::string(node_name)}};
      const std::string json_str =
          payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      pw_metadata_set_property(default_metadata, PW_ID_CORE, key, "Spa:String:JSON",
                               json_str.c_str());
    }
    OPENPICO_PW_DIAG_POP
    SyncRoundTripLocked();
    return common::Result::Ok();
  }

  PipeWireAudioStats StatsSnapshot() const noexcept {
    PipeWireAudioStats st{};
    st.capture_rt_callbacks = capture_rt_callbacks.load(std::memory_order_relaxed);
    st.capture_dispatched_chunks = capture_dispatched_chunks.load(std::memory_order_relaxed);
    st.capture_overflow_samples = capture_repacketizer.OverflowSampleCount();
    st.capture_corrupted_chunks = capture_corrupted_chunks.load(std::memory_order_relaxed);
    st.capture_stream_errors = capture_stream_errors.load(std::memory_order_relaxed);
    st.mic_rt_callbacks = mic_rt_callbacks.load(std::memory_order_relaxed);
    st.mic_pulled_chunks = mic_pulled_chunks.load(std::memory_order_relaxed);
    st.mic_stream_errors = mic_stream_errors.load(std::memory_order_relaxed);
    st.negotiated_capture_rate = negotiated_capture_rate.load(std::memory_order_relaxed);
    st.negotiated_capture_channels = negotiated_capture_channels.load(std::memory_order_relaxed);
    st.negotiated_mic_rate = negotiated_mic_rate.load(std::memory_order_relaxed);
    st.negotiated_mic_channels = negotiated_mic_channels.load(std::memory_order_relaxed);
    return st;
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

  std::vector<AudioDeviceInfo> SnapshotNodesLocked() const { return {}; }
  std::string EffectiveDefaultSpeakerLocked() const { return {}; }
  std::string EffectiveDefaultMicrophoneLocked() const { return {}; }
  PipeWireAudioStats StatsSnapshot() const noexcept { return {}; }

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
  if (!std::isfinite(volume_0_to_1)) {
    return;
  }
  impl_->mic_volume.store(std::clamp(volume_0_to_1, 0.0F, 1.0F), std::memory_order_release);
}

std::vector<AudioDeviceInfo> PipeWireAudioBackend::GetSpeakers() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  const std::string def_id = impl_->EffectiveDefaultSpeakerLocked();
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
  const std::string def_id = impl_->EffectiveDefaultMicrophoneLocked();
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
  return impl_->EffectiveDefaultSpeakerLocked();
}

std::string PipeWireAudioBackend::GetDefaultMicrophoneId() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  return impl_->EffectiveDefaultMicrophoneLocked();
}

common::Result PipeWireAudioBackend::SetDefaultSpeaker(std::string_view device_id) {
  return impl_->SetDefaultMetadata("default.configured.audio.sink", device_id);
}

common::Result PipeWireAudioBackend::SetDefaultMicrophone(std::string_view device_id) {
  return impl_->SetDefaultMetadata("default.configured.audio.source", device_id);
}

PipeWireAudioStats PipeWireAudioBackend::StatsSnapshot() const noexcept {
  return impl_ ? impl_->StatsSnapshot() : PipeWireAudioStats{};
}

}  // namespace openpico::media::audio
