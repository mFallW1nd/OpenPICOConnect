#include "openpico/server/streaming_service_daemon.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>
#include <google/protobuf/unknown_field_set.h>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"

namespace openpico::server {

namespace {

constexpr size_t kDefaultServiceSuffixLen = 8U;
constexpr size_t kDefaultSessionIdLen = 8U;
constexpr uint32_t kLocalIpcBufBytes = 1U * 1024U * 1024U;
constexpr auto kDisconnectClientTimeout = std::chrono::milliseconds{120};
constexpr auto kDisconnectClientWaitLimit = std::chrono::milliseconds{200};

std::string DetectHostname() {
  char buf[256]{};
  if (::gethostname(buf, sizeof(buf) - 1U) == 0 && buf[0] != '\0') {
    buf[sizeof(buf) - 1U] = '\0';
    return std::string(buf);
  }
  return "openpico-linux";
}

// Mirrors upstream ps_server _main (0x100022564) deriving a stable machine UUID
// via gethostuuid() + uuid_unparse(), using Linux machine-id / DMI / kernel boot_id
// with a deterministic hostname-derived UUID fallback for minimal containers.
std::string DetectMachineDeviceId() {
  static constexpr const char* kMachineIdPaths[] = {
      "/etc/machine-id",
      "/var/lib/dbus/machine-id",
      "/sys/class/dmi/id/product_uuid",
      "/proc/sys/kernel/random/boot_id",
  };
  for (const char* path : kMachineIdPaths) {
    std::ifstream in(path);
    if (!in.is_open()) {
      continue;
    }
    std::string raw;
    if (!std::getline(in, raw)) {
      continue;
    }
    std::string hex;
    hex.reserve(32U);
    for (char ch : raw) {
      const auto uch = static_cast<unsigned char>(ch);
      if (std::isxdigit(uch) != 0) {
        hex.push_back(static_cast<char>(std::tolower(uch)));
      }
    }
    if (hex.size() == 32U) {
      return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
             hex.substr(16, 4) + "-" + hex.substr(20, 12);
    }
  }
  const std::string host = DetectHostname();
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
  for (char ch : host) {
    const uint64_t b = static_cast<unsigned char>(ch);
    h1 = (h1 ^ b) * 1099511628211ULL;
    h2 = (h2 ^ (b + 0x5AU)) * 1099511628211ULL;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(32U);
  for (int i = 15; i >= 0; --i) {
    hex.push_back(kHex[(h1 >> static_cast<unsigned>(i * 4)) & 0x0FULL]);
  }
  for (int i = 15; i >= 0; --i) {
    hex.push_back(kHex[(h2 >> static_cast<unsigned>(i * 4)) & 0x0FULL]);
  }
  return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
         hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

std::vector<std::byte> StringToBytes(const std::string& str) {
  std::vector<std::byte> out(str.size());
  if (!str.empty()) {
    std::memcpy(out.data(), str.data(), str.size());
  }
  return out;
}

void ReplyProto(const protocol::RpcReplyFn& reply, const google::protobuf::MessageLite& msg) {
  if (!reply) {
    return;
  }
  std::string wire;
  if (!msg.SerializeToString(&wire)) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  reply(0, StringToBytes(wire));
}

void ReplyResultEvent(const protocol::RpcReplyFn& reply, const common::Result& res) {
  if (!reply) {
    return;
  }
  ps_rpc::Result proto_res;
  common::cvt::ToProto(res, &proto_res);
  // Upstream ProcessAllocateSwitchChannelReq (0x1000723fc) & ProcessReleaseSwitchChannelReq
  // (0x100073130) reply with EventMessage { event_type: "", contents: Result.SerializeAsString() }.
  std::string res_wire;
  if (!proto_res.SerializeToString(&res_wire)) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  ps_rpc::EventMessage ev;
  ev.set_contents(std::move(res_wire));
  ReplyProto(reply, ev);
}

std::filesystem::path ResolveLockFilePath() {
  const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR");
  if (xdg_runtime != nullptr && xdg_runtime[0] != '\0') {
    std::filesystem::path dir = std::filesystem::path(xdg_runtime) / "openpicoconnect";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!ec) {
      return dir / "server.lock";
    }
  }
  return std::filesystem::path("/tmp") /
         ("openpico-server-" + std::to_string(::getuid()) + ".lock");
}

std::string ExtractSubObjectJson(std::string_view full_json, std::string_view key,
                                 std::string_view fallback) {
  if (full_json.empty()) {
    return std::string(fallback);
  }
  const auto parsed = nlohmann::json::parse(full_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::string(fallback);
  }
  const auto it = parsed.find(std::string(key));
  if (it != parsed.end() && it->is_object()) {
    return it->dump();
  }
  return std::string(fallback);
}

std::string ToLowerAscii(std::string_view raw) {
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string_view ConnectStateToString(ps_rpc::pico_connect::PICOConnectStateType st) noexcept {
  switch (st) {
    case ps_rpc::pico_connect::kPICOConnectStateIdle:
      return "idle";
    case ps_rpc::pico_connect::kPICOConnectStateConnecting:
      return "connecting";
    case ps_rpc::pico_connect::kPICOConnectStateConnected:
      return "connected";
    default:
      return "undef";
  }
}

bool IsHmdInputEventType(std::string_view type) noexcept {
  return type == "MotionEvent" || type == "MultiMotionEvent" || type == "MultipleTouchEvent" ||
         type == "InputDeviceEvent" || type == "XRShellInputButtonEvent" ||
         type == "ControllerButtonEvent" || type == "ToggleVirtualKeyboardEvent" ||
         type == "PCHEnableEvent" || type == "PCHActiveEvent";
}

void PopulateExternalDeviceListItem(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn,
    ps_rpc::pico_connect::ListOperationType op,
    ps_rpc::pico_connect::PICOConnectStateType state_type,
    ps_rpc::pico_connect::ExternalDeviceInfoListItem* out) {
  out->set_operation_type(op);
  common::cvt::ToProto(conn->RemoteDeviceInfo(), out->mutable_device_info());
  out->set_connection_type(common::cvt::ToProto(conn->ConnectionType()));
  out->set_state_type(state_type);
  out->set_access_permission(true);
  if (conn->ConnectionType() == common::ConnectionType::kUsb) {
    out->set_connection_detail("USB");
  } else {
    out->set_connection_detail(conn->RemoteEndpoint().host);
  }
}

std::pair<std::string, uint16_t> SplitHostAndOptionalPort(std::string_view raw,
                                                          uint16_t fallback_port) {
  std::string host(raw);
  uint16_t port = fallback_port;
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos && host.find(':') == colon) {
    const std::string port_str = host.substr(colon + 1U);
    if (!port_str.empty()) {
      char* end = nullptr;
      const long parsed = std::strtol(port_str.c_str(), &end, 10);
      if (end != nullptr && *end == '\0' && parsed > 0 && parsed <= 65535) {
        port = static_cast<uint16_t>(parsed);
        host.resize(colon);
      }
    }
  }
  return {host, port};
}

void ResolveCodecFromConfigJson(std::string_view config_json, common::VideoCodecType* out_codec,
                                common::VideoBitDepth* out_bit_depth) {
  *out_codec = common::VideoCodecType::kH264;
  *out_bit_depth = common::VideoBitDepth::k8Bit;
  if (config_json.empty()) {
    return;
  }
  const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }

  const nlohmann::json* codec_section = nullptr;
  if (auto it = parsed.find("desktop");
      it != parsed.end() && it->is_object() && it->contains("codec")) {
    codec_section = &(*it);
  } else if (auto it_g = parsed.find("game");
             it_g != parsed.end() && it_g->is_object() && it_g->contains("codec")) {
    codec_section = &(*it_g);
  } else if (parsed.contains("codec")) {
    codec_section = &parsed;
  }
  if (codec_section == nullptr) {
    return;
  }

  auto codec_it = codec_section->find("codec");
  if (codec_it == codec_section->end() || !codec_it->is_string()) {
    return;
  }
  const std::string codec_str = ToLowerAscii(codec_it->get<std::string>());
  int32_t bit_depth_num = 8;
  if (auto bd_it = codec_section->find("bitDepth");
      bd_it != codec_section->end() && bd_it->is_number_integer()) {
    bit_depth_num = bd_it->get<int32_t>();
  }

  if (codec_str == "hevc10" || codec_str == "h265_10bit") {
    *out_codec = common::VideoCodecType::kH265;
    *out_bit_depth = common::VideoBitDepth::k10Bit;
  } else if (codec_str == "hevc" || codec_str == "h265" || codec_str == "h.265") {
    *out_codec = common::VideoCodecType::kH265;
    *out_bit_depth =
        (bit_depth_num == 10) ? common::VideoBitDepth::k10Bit : common::VideoBitDepth::k8Bit;
  } else if (codec_str == "av1") {
    *out_codec = common::VideoCodecType::kAv1;
    *out_bit_depth =
        (bit_depth_num == 10) ? common::VideoBitDepth::k10Bit : common::VideoBitDepth::k8Bit;
  } else if (codec_str == "avc" || codec_str == "h264" || codec_str == "h.264") {
    *out_codec = common::VideoCodecType::kH264;
    *out_bit_depth = common::VideoBitDepth::k8Bit;
  }
}

std::string FormatDisplayParamsForLog(
    const google::protobuf::RepeatedPtrField<ps_rpc::pico_connect::DisplayStreamingParam>& params) {
  std::ostringstream oss;
  oss << "[";
  for (int i = 0; i < params.size(); ++i) {
    if (i > 0) oss << ", ";
    const auto& p = params.Get(i);
    oss << "{id=" << p.display_id();
    if (p.has_resolution()) {
      oss << " res=" << static_cast<int>(p.resolution().width()) << "x"
          << static_cast<int>(p.resolution().height());
    }
    if (p.has_capture_resolution()) {
      oss << " cap=" << static_cast<int>(p.capture_resolution().width()) << "x"
          << static_cast<int>(p.capture_resolution().height());
    }
    oss << " fps=" << p.frame_rate() << " kbps=" << p.bitrate_kbps();
    if (p.has_reason()) {
      oss << " reason=" << p.reason().result_code();
    }
    oss << "}";
  }
  oss << "]";
  return oss.str();
}

uint32_t SafeFloatDimensionToU32(float v) noexcept {
  if (!std::isfinite(v) || v < 64.0F) {
    return 0U;
  }
  const float clamped = std::min(v, 65536.0F);
  return static_cast<uint32_t>(std::lround(clamped));
}

std::vector<VideoDisplayRequest> BuildDisplayRequests(
    const google::protobuf::RepeatedPtrField<ps_rpc::pico_connect::DisplayStreamingParam>& params,
    std::string_view config_json, bool allow_default_if_empty) {
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit;
  ResolveCodecFromConfigJson(config_json, &codec, &bit_depth);

  std::vector<VideoDisplayRequest> displays;
  displays.reserve(static_cast<size_t>(params.size()));
  for (const auto& p : params) {
    // Upstream AddDisplayVideoStream (0x10013c2a8): only add displays with OK reason.
    if (p.has_reason() && p.reason().result_code() != 0) {
      continue;
    }
    VideoDisplayRequest req{};
    req.display_id = p.display_id().empty() ? "display_0" : p.display_id();
    req.codec = codec;
    req.bit_depth = bit_depth;
    req.package_type = common::PackageType::kDynamic;

    uint32_t res_w = 0U;
    uint32_t res_h = 0U;
    if (p.has_resolution()) {
      const uint32_t w = SafeFloatDimensionToU32(p.resolution().width());
      const uint32_t h = SafeFloatDimensionToU32(p.resolution().height());
      if (w >= 64U && h >= 64U) {
        res_w = w;
        res_h = h;
      }
    }
    uint32_t cap_w = 0U;
    uint32_t cap_h = 0U;
    if (p.has_capture_resolution()) {
      const uint32_t w = SafeFloatDimensionToU32(p.capture_resolution().width());
      const uint32_t h = SafeFloatDimensionToU32(p.capture_resolution().height());
      if (w >= 64U && h >= 64U) {
        cap_w = w;
        cap_h = h;
      }
    }

    // Prefer capture_resolution when resolution is absent or larger than capture_resolution
    // so the encoder matches the real captured frame size and never upscales past physical dims.
    uint32_t raw_w = res_w;
    uint32_t raw_h = res_h;
    if (cap_w > 0U && cap_h > 0U &&
        (raw_w == 0U || raw_h == 0U || cap_w < raw_w || cap_h < raw_h)) {
      raw_w = cap_w;
      raw_h = cap_h;
    }
    if (raw_w == 0U || raw_h == 0U) {
      raw_w = 1280U;
      raw_h = 720U;
    }
    const auto [clamped_w, clamped_h] = ClampDesktopResolution(raw_w, raw_h);
    req.width = clamped_w;
    req.height = clamped_h;
    req.fps = NormalizeDesktopFps(p.frame_rate());
    if (clamped_w != raw_w || clamped_h != raw_h ||
        (p.frame_rate() > 0 && static_cast<int32_t>(req.fps) != p.frame_rate())) {
      OPENPICO_LOG_WARN(
          "BuildDisplayRequests normalized display='{}' from {}x{}@{}fps to {}x{}@{}fps",
          req.display_id, raw_w, raw_h, p.frame_rate(), clamped_w, clamped_h, req.fps);
    }
    if (p.bitrate_kbps() > 0) {
      req.bitrate_kbps = static_cast<uint32_t>(p.bitrate_kbps());
    }
    displays.push_back(std::move(req));
  }
  if (displays.empty() && params.empty() && allow_default_if_empty) {
    VideoDisplayRequest def{};
    def.display_id = "display_0";
    def.codec = codec;
    def.bit_depth = bit_depth;
    def.package_type = common::PackageType::kDynamic;
    displays.push_back(std::move(def));
  }
  return displays;
}

bool TryExtractDynamicCommand(const ps_rpc::EventMessage& event, std::string* out_cmd_name,
                              nlohmann::json* out_json) {
  if (event.event_type() != protocol::switch_types::kEventDynamicCommand) {
    return false;
  }
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  if (!dyn.ParseFromString(event.contents())) {
    return false;
  }
  nlohmann::json parsed = nlohmann::json::parse(dyn.command(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  auto it = parsed.find("command");
  if (it == parsed.end() || !it->is_string()) {
    return false;
  }
  if (out_cmd_name != nullptr) {
    *out_cmd_name = it->get<std::string>();
  }
  if (out_json != nullptr) {
    *out_json = std::move(parsed);
  }
  return true;
}

constexpr int kMaxJsonMergeDepth = 32;

void MergeJsonObjects(nlohmann::json& dst, const nlohmann::json& patch, int depth = 0) {
  if (!patch.is_object() || depth >= kMaxJsonMergeDepth) {
    return;
  }
  if (!dst.is_object()) {
    dst = nlohmann::json::object();
  }
  for (auto it = patch.begin(); it != patch.end(); ++it) {
    if (it.value().is_object()) {
      if (depth + 1 < kMaxJsonMergeDepth) {
        MergeJsonObjects(dst[it.key()], it.value(), depth + 1);
      }
    } else {
      dst[it.key()] = it.value();
    }
  }
}

std::string MergeConfigJsonString(std::string_view base_json, std::string_view patch_json) {
  nlohmann::json base = nlohmann::json::parse(base_json, nullptr, false);
  if (base.is_discarded() || !base.is_object()) {
    base = nlohmann::json::object();
  }
  const nlohmann::json patch = nlohmann::json::parse(patch_json, nullptr, false);
  if (patch.is_discarded() || !patch.is_object()) {
    return base.empty()
               ? std::string(patch_json)
               : base.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }
  // When a desktop patch updates bitrate via one unit key, clear stale alias keys so the
  // newly patched unit takes effect immediately (e.g. bitrateMbps overrides prior bitrateKbps).
  if (auto p_it = patch.find("desktop"); p_it != patch.end() && p_it->is_object()) {
    if (auto b_it = base.find("desktop"); b_it != base.end() && b_it->is_object()) {
      const bool has_alias = p_it->contains("maxBitrateKbps") || p_it->contains("bitrateKbps") ||
                             p_it->contains("bitrateMbps");
      if (has_alias) {
        b_it->erase("maxBitrateKbps");
        b_it->erase("bitrateKbps");
        b_it->erase("bitrateMbps");
      }
    }
  }
  MergeJsonObjects(base, patch);
  return base.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

class LocalSessionObserverBridge final : public base::ITransportSessionObserver {
 public:
  LocalSessionObserverBridge(std::shared_ptr<base::TaskQueue> queue,
                             std::shared_ptr<protocol::ChannelMultiplexer> mux)
      : queue_(std::move(queue)), mux_(std::move(mux)) {}

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    auto mux = mux_;
    queue_->Post([mux = std::move(mux), channel_id, payload = std::move(payload)]() mutable {
      mux->DispatchIncomingFrame(channel_id, std::move(payload));
    });
  }

  void OnClosed(int32_t error_code, std::string_view reason) override {
    auto mux = mux_;
    std::string reason_copy(reason);
    queue_->Post([mux = std::move(mux), error_code, reason = std::move(reason_copy)]() {
      mux->NotifyTransportClosed(error_code, reason);
    });
  }

 private:
  std::shared_ptr<base::TaskQueue> queue_;
  std::shared_ptr<protocol::ChannelMultiplexer> mux_;
};

}  // namespace

// -----------------------------------------------------------------------------
// Observer Adapters
// -----------------------------------------------------------------------------

class StreamingServiceDaemon::LocalAcceptObserver final : public base::ITransportServerObserver {
 public:
  explicit LocalAcceptObserver(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto st = weak_state_.lock();
    bool should_close = !st;
    if (st) {
      std::lock_guard<std::mutex> lock(st->mutex);
      should_close = st->stopping;
    }
    if (should_close) {
      if (session) {
        session->Close();
      }
      return;
    }
    owner_->HandleAcceptedLocalTransport(std::move(session));
  }

  void OnServerError(int32_t error_code, std::string_view reason) override {
    OPENPICO_LOG_WARN("Local IPC server error {}: {}", error_code, reason);
  }

 private:
  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

class StreamingServiceDaemon::PeerObserverAdapter final
    : public protocol::IPeerServiceManagerObserver {
 public:
  explicit PeerObserverAdapter(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnPeerConnected(
      const std::shared_ptr<protocol::PeerServiceConnection>& connection) override {
    if (!IsAlive()) return;
    owner_->HandlePeerConnected(connection);
  }

  void OnPeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& connection,
                          const common::Result& reason) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnected(connection, reason);
  }

  void OnUsbFaultEventJson(const std::string& json_payload) override {
    if (!IsAlive()) return;
    owner_->HandleUsbFaultJson(json_payload);
  }

  void OnWirelessConnectConfirmRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmRequested(connection_id, request);
  }

  void OnWirelessConnectConfirmCancelled(
      const std::string& connection_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmCancelled(connection_id, request);
  }

  void OnPeerDisconnectRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnectRequested(connection_id, request);
  }

  void OnServiceDiscoveryTrack(const protocol::ServiceDiscoveryTrackEvent& track) override {
    if (!IsAlive()) return;
    owner_->HandleServiceDiscoveryTrack(track);
  }

 private:
  bool IsAlive() const {
    auto st = weak_state_.lock();
    if (!st) {
      return false;
    }
    std::lock_guard<std::mutex> lock(st->mutex);
    return !st->stopping;
  }

  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

// -----------------------------------------------------------------------------
// Config & Lifecycle
// -----------------------------------------------------------------------------

StreamingServiceDaemonConfig StreamingServiceDaemonConfig::FromCliOptions(
    const ServerCliOptions& opts) {
  StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = opts.pipe_path;
  cfg.tcp_ipc_port = opts.tcp_ipc_port;
  cfg.enable_tcp_ipc = (opts.tcp_ipc_port != 0U);
  cfg.tcp_ipc_host = std::string(protocol::ipc_constants::kLocalTcpHost);
  cfg.control_shim_path = opts.control_shim_path;
  cfg.frame_socket_path = opts.frame_socket_path;
  const std::string norm_region = NormalizeRegion(opts.region);
  cfg.region = norm_region.empty() ? "CN" : norm_region;

  cfg.peer_config.detector_config.enable_usb_server = opts.enable_usb;
  cfg.peer_config.detector_config.enable_mdns = opts.enable_mdns;
  cfg.peer_config.detector_config.enable_broadcast = opts.enable_broadcast;
  cfg.peer_config.detector_config.enable_manual = opts.enable_manual;

  cfg.remote_config.region = cfg.region;
  cfg.remote_config.opt_in_network_fetch = false;

  cfg.session_config.enable_pipewire = opts.enable_pipewire;
  cfg.session_config.allow_software_fallback = opts.allow_software_fallback;
  return cfg;
}

StreamingServiceDaemon::StreamingServiceDaemon(StreamingServiceDaemonConfig config)
    : config_(std::move(config)), state_(std::make_shared<SharedState>()) {
  if (config_.peer_config.local_service_info.service_id.empty()) {
    config_.peer_config.local_service_info.service_id =
        "xre_" + protocol::GenerateRandomId(kDefaultServiceSuffixLen);
  }
  config_.peer_config.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  const std::string hostname = DetectHostname();
  if (config_.peer_config.local_service_info.service_name.empty()) {
    // Upstream ps_server _main (0x100022564) sets both service_name and device_name to hostname.
    config_.peer_config.local_service_info.service_name = hostname;
  }
  if (config_.peer_config.local_service_info.service_version.empty()) {
    config_.peer_config.local_service_info.service_version =
        std::string(protocol::ipc_constants::kServiceVersion);
  }
  config_.peer_config.detector_config.local_service_id =
      config_.peer_config.local_service_info.service_id;

  if (config_.peer_config.local_device_info.device_id.empty()) {
    config_.peer_config.local_device_info.device_id = DetectMachineDeviceId();
  }
  if (config_.peer_config.local_device_info.device_name.empty()) {
    config_.peer_config.local_device_info.device_name = hostname;
  }
  if (config_.peer_config.local_device_info.device_os_type.empty()) {
    config_.peer_config.local_device_info.device_os_type = "Linux";
  }
  if (config_.peer_config.local_device_info.device_version.empty()) {
    // Upstream ps_server _main (0x100022564) populates DeviceInfo.device_version = "n/a".
    config_.peer_config.local_device_info.device_version = "n/a";
  }
  if (config_.remote_config.pc_device_id.empty()) {
    config_.remote_config.pc_device_id = config_.peer_config.local_device_info.device_id;
  }

  task_queue_ = std::make_shared<base::TaskQueue>("server-main");
  remote_config_manager_ =
      std::make_shared<protocol::RemoteConfigManager>(config_.remote_config);
  peer_manager_ = std::make_shared<protocol::PeerServiceManager>(
      config_.peer_config, task_queue_, remote_config_manager_.get());
  session_runtime_ =
      std::make_shared<StreamingSessionRuntime>(config_.session_config, task_queue_);
}

StreamingServiceDaemon::~StreamingServiceDaemon() {
  Stop();
}

void StreamingServiceDaemon::AddDiscoveryBackend(
    std::shared_ptr<protocol::IDiscoveryBackend> backend) {
  if (peer_manager_) {
    peer_manager_->AddDiscoveryBackend(std::move(backend));
  }
}

common::Result StreamingServiceDaemon::AcquireInstanceLock() {
  if (!config_.acquire_instance_lock) {
    return common::Result::Ok();
  }
  const std::filesystem::path lock_path = ResolveLockFilePath();
  const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) {
    OPENPICO_LOG_ERROR("Failed to open instance lock '{}': errno={}", lock_path.string(), errno);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    ::close(fd);
    OPENPICO_LOG_ERROR("Another openpico-server instance holds lock '{}' (errno={})",
                       lock_path.string(), err);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  lock_fd_.Reset(fd);
  return common::Result::Ok();
}

void StreamingServiceDaemon::ReleaseInstanceLock() {
  if (lock_fd_.Valid()) {
    (void)::flock(lock_fd_.Get(), LOCK_UN);
    lock_fd_.Reset();
  }
}

common::Result StreamingServiceDaemon::Start() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return common::Result::Ok();
  }

  if (const auto lock_res = AcquireInstanceLock(); !lock_res.ok()) {
    return lock_res;
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = false;
    state_->active_target_conn_id.clear();
  }

  if (!task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  if (const auto rc_res = remote_config_manager_->Initialize(); !rc_res.ok()) {
    OPENPICO_LOG_WARN("RemoteConfigManager init returned {}; continuing offline",
                      rc_res.ToString());
  }
  std::weak_ptr<SharedState> weak_state = state_;
  remote_config_manager_->SetUpdatedCallback([this, weak_state](const std::filesystem::path& path) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    ps_rpc::pico_connect::RemoteConfigChangedEvent ev;
    ev.set_file_path(path.string());
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
  });

  if (const auto rt_res = session_runtime_->Init(); !rt_res.ok()) {
    OPENPICO_LOG_ERROR("StreamingSessionRuntime Init failed: {}", rt_res.ToString());
    StopLocked();
    return rt_res;
  }
  session_runtime_->SetEventStreamNotifyCallback(
      [this, weak_state](const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleEventStreamNotifyFromHmd(event);
      });

  if (!config_.frame_socket_path.empty()) {
    frame_ipc_server_ =
        std::make_unique<common::DesktopFrameIpcServer>(config_.frame_socket_path);
    const bool frame_started =
        frame_ipc_server_->Start([this, weak_state](const common::ReceivedDesktopFrame& frame) {
          auto st = weak_state.lock();
          if (!st) return;
          {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stopping) return;
          }
          HandleIncomingDesktopFrame(frame);
        });
    if (!frame_started) {
      OPENPICO_LOG_ERROR("Failed to start DesktopFrameIpcServer on '{}'",
                         config_.frame_socket_path);
      frame_ipc_server_.reset();
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->resolved_frame_socket_path = frame_ipc_server_->SocketPath();
  }

  peer_observer_adapter_ = std::make_shared<PeerObserverAdapter>(this, state_);
  peer_manager_->SetObserver(peer_observer_adapter_);
  WireSwitchHandlers();

  local_accept_observer_ = std::make_shared<LocalAcceptObserver>(this, state_);

  if (!config_.pipe_path.empty()) {
    base::TransportServerConfig srv_cfg{};
    srv_cfg.type = base::TransportType::kLocalStream;
    srv_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    srv_cfg.local_addr = base::NetworkEndpoint{.host = config_.pipe_path, .port = 0U};
    srv_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    srv_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    local_stream_server_ = std::make_shared<base::TransportServerLocalStream>(srv_cfg, task_queue_);
    if (!local_stream_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start LocalStream IPC server on '{}'", config_.pipe_path);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->resolved_pipe_path = local_stream_server_->BoundEndpoint().host;
  }

  if (config_.enable_tcp_ipc || config_.tcp_ipc_port != 0U) {
    base::TransportServerConfig tcp_cfg{};
    tcp_cfg.type = base::TransportType::kTcp;
    tcp_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    tcp_cfg.local_addr = base::NetworkEndpoint{
        .host = config_.tcp_ipc_host.empty() ? std::string(protocol::ipc_constants::kLocalTcpHost)
                                             : config_.tcp_ipc_host,
        .port = config_.tcp_ipc_port,
    };
    tcp_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    tcp_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    base::Tcp3TimingConfig timing{};
    timing.recovery_window_ms = 0U;
    tcp_ipc_server_ = std::make_shared<base::TransportServerTcp3>(tcp_cfg, task_queue_, timing);
    if (!tcp_ipc_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start TCP IPC server on {}:{}", tcp_cfg.local_addr.host,
                         tcp_cfg.local_addr.port);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    bound_tcp_ipc_port_.store(tcp_ipc_server_->BoundEndpoint().port, std::memory_order_release);
  }

  if (!config_.control_shim_path.empty()) {
    control_shim_ = std::make_shared<ControlShimServer>(
        config_.control_shim_path, task_queue_, [this, weak_state]() -> std::string {
          auto st = weak_state.lock();
          if (!st) return "{}";
          {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stopping) return "{}";
          }
          return StatusJson();
        });
    if (!control_shim_->Start()) {
      OPENPICO_LOG_WARN("ControlShimServer failed on '{}'; continuing without shim",
                        config_.control_shim_path);
      control_shim_.reset();
    }
  }

  running_.store(true, std::memory_order_release);
  return common::Result::Ok();
}

void StreamingServiceDaemon::Stop() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  StopLocked();
}

void StreamingServiceDaemon::StopLocked() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  bound_tcp_ipc_port_.store(0U, std::memory_order_release);

  struct ClientStopSnapshot {
    std::shared_ptr<LocalClientSession> client;
    bool registered = false;
    std::string client_id;
  };
  std::vector<ClientStopSnapshot> active_clients;
  std::string pipe_to_unlink;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping && !was_running && state_->clients.empty() && !local_stream_server_ &&
        !tcp_ipc_server_ && !control_shim_ && !frame_ipc_server_) {
      ReleaseInstanceLock();
      return;
    }
    state_->stopping = true;
    state_->desktop_stats_timer.Cancel();
    state_->desktop_stats_running = false;
    state_->active_target_conn_id.clear();
    pipe_to_unlink = std::move(state_->resolved_pipe_path);
    state_->resolved_pipe_path.clear();
    state_->resolved_frame_socket_path.clear();
    active_clients.reserve(state_->clients.size());
    for (auto& [id, cli] : state_->clients) {
      (void)id;
      if (cli) {
        active_clients.push_back(ClientStopSnapshot{
            .client = cli,
            .registered = cli->registered,
            .client_id = cli->client_id,
        });
        cli->registered = false;
      }
    }
    state_->clients.clear();
  }

  // Send graceful DisconnectClient (cmd_id = 0xBB9) to every registered local IPC client.
  std::vector<ClientStopSnapshot> to_notify;
  for (const auto& snap : active_clients) {
    if (snap.client && snap.registered && snap.client->rpc && snap.client->rpc->IsRunning()) {
      to_notify.push_back(snap);
    }
  }
  if (!to_notify.empty() && task_queue_ && !task_queue_->IsCurrentThread()) {
    auto remaining = std::make_shared<std::atomic<size_t>>(to_notify.size());
    auto prom = std::make_shared<std::promise<void>>();
    auto fut = prom->get_future();
    const std::string svc_id = LocalServiceId();
    for (const auto& snap : to_notify) {
      ps_rpc::DisconnectClientReq req;
      req.set_reason("service_shutdown");
      req.set_service_id(svc_id);
      req.set_client_id(snap.client_id);
      snap.client->rpc->SendRequest(
          protocol::streaming_client_cmd::kDisconnectClient, req, kDisconnectClientTimeout,
          [remaining, prom](protocol::RpcError /*err*/, std::span<const std::byte> /*body*/) {
            if (remaining->fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
              prom->set_value();
            }
          });
    }
    (void)fut.wait_for(kDisconnectClientWaitLimit);
  }

  if (frame_ipc_server_) {
    frame_ipc_server_->Stop();
    frame_ipc_server_.reset();
  }
  if (control_shim_) {
    control_shim_->Stop();
    control_shim_.reset();
  }
  if (local_stream_server_) {
    local_stream_server_->Stop();
    local_stream_server_.reset();
  }
  if (tcp_ipc_server_) {
    tcp_ipc_server_->Stop();
    tcp_ipc_server_.reset();
  }
  local_accept_observer_.reset();

  for (auto& snap : active_clients) {
    auto& cli = snap.client;
    if (!cli) continue;
    if (snap.registered && !snap.client_id.empty()) {
      if (peer_manager_) {
        peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->PdcSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->NotifyLocalClientDisconnected(snap.client_id);
      }
    }
    if (cli->rpc) {
      cli->rpc->Stop();
    }
    if (cli->mux) {
      cli->mux->SetControlReceiveCallback(nullptr);
      cli->mux->SetClosedCallback(nullptr);
      cli->mux->DetachSession();
    }
    if (cli->transport) {
      cli->transport->SetObserver({});
      cli->transport->Close();
    }
    cli->transport_observer.reset();
  }
  active_clients.clear();

  if (remote_config_manager_) {
    remote_config_manager_->SetUpdatedCallback(nullptr);
  }

  // Stop peer_manager_ (USB2/TCP3 threads) and task_queue_ BEFORE session_runtime_->Shutdown()
  // so no in-flight HMD or local IPC callbacks can resurrect a session after Shutdown().
  if (peer_manager_) {
    peer_manager_->SetObserver({});
    peer_manager_->PicoConnectSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetDynamicCommandHandlers({});
    peer_manager_->PdcSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PdcSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->Stop();
  }
  peer_observer_adapter_.reset();

  if (task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }

  if (session_runtime_) {
    session_runtime_->SetEventStreamNotifyCallback(nullptr);
    session_runtime_->Shutdown();
  }

  if (!pipe_to_unlink.empty()) {
    (void)::unlink(pipe_to_unlink.c_str());
  }
  ReleaseInstanceLock();
}

// -----------------------------------------------------------------------------
// Diagnostics & Accessors
// -----------------------------------------------------------------------------

std::string StreamingServiceDaemon::ResolvedPipePath() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->resolved_pipe_path;
}

std::string StreamingServiceDaemon::ResolvedFrameSocketPath() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->resolved_frame_socket_path;
}

uint16_t StreamingServiceDaemon::BoundTcpIpcPort() const noexcept {
  return bound_tcp_ipc_port_.load(std::memory_order_acquire);
}

uint16_t StreamingServiceDaemon::MajorServicePort() const noexcept {
  return peer_manager_ ? peer_manager_->GetMajorServicePort() : 0U;
}

uint16_t StreamingServiceDaemon::ManualDetectPort() const noexcept {
  return peer_manager_ ? peer_manager_->GetManualDetectPort() : 0U;
}

std::string StreamingServiceDaemon::LocalServiceId() const {
  return peer_manager_ ? peer_manager_->LocalServiceId() : "";
}

size_t StreamingServiceDaemon::ConnectedLocalClientCount() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  size_t count = 0U;
  for (const auto& [id, cli] : state_->clients) {
    (void)id;
    if (cli && cli->registered) {
      ++count;
    }
  }
  return count;
}

std::string StreamingServiceDaemon::StatusJson() const {
  nlohmann::json j;
  j["service_version"] = std::string(protocol::ipc_constants::kServiceVersion);
  j["server_version"] = std::string(kServerVersion);
  j["region"] = config_.region;
  j["service_id"] = LocalServiceId();
  j["pipe_path"] = ResolvedPipePath();
  j["frame_socket_path"] = ResolvedFrameSocketPath();
  j["tcp_ipc_port"] = BoundTcpIpcPort();
  j["major_service_port"] = MajorServicePort();
  j["manual_detect_port"] = ManualDetectPort();
  j["running"] = IsRunning();
  j["local_clients"] = ConnectedLocalClientCount();
  j["primary_client_attached"] = HasPrimaryLocalClient();
  j["connect_state"] =
      peer_manager_ ? std::string(ConnectStateToString(peer_manager_->ConnectState())) : "undef";
  j["session_active"] = session_runtime_ && session_runtime_->IsActive();
  j["encoder_device"] = session_runtime_ ? session_runtime_->ActiveEncoderDeviceName() : "";
  j["encoder_backend"] = session_runtime_ ? session_runtime_->ActiveEncoderBackendName() : "";
  j["abr_enabled"] = session_runtime_ && session_runtime_->IsAbrEnabled();
  j["abr_target_kbps"] = session_runtime_ ? session_runtime_->AbrTargetKbps() : 0;
  j["frame_ipc_rx_frames"] = frame_ipc_rx_count_.load(std::memory_order_relaxed);

  nlohmann::json peers_arr = nlohmann::json::array();
  if (peer_manager_) {
    const auto peers = peer_manager_->ConnectedPeers();
    for (const auto& conn : peers) {
      if (!conn) {
        continue;
      }
      const auto dev = conn->RemoteDeviceInfo();
      const auto svc = conn->RemoteServiceInfo();
      const auto ep = conn->RemoteEndpoint();
      peers_arr.push_back({
          {"connection_id", conn->ConnectionId()},
          {"service_id", svc.service_id},
          {"device_id", dev.device_id},
          {"device_name", dev.device_name},
          {"device_os_type", dev.device_os_type},
          {"connection_type", static_cast<int>(conn->ConnectionType())},
          {"remote_ip", ep.host},
          {"keepalive_rtt_ms", conn->LatestKeepAliveRttMs()},
      });
    }
  }
  j["connected_peers"] = peers_arr.size();
  j["peers"] = std::move(peers_arr);
  return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool StreamingServiceDaemon::HasPrimaryLocalClient() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  for (const auto& [id, cli] : state_->clients) {
    (void)id;
    if (cli && cli->registered && cli->role == protocol::ClientRole::kPicoConnectExternal) {
      return true;
    }
  }
  return false;
}

void StreamingServiceDaemon::StartDesktopStatsTimer() {
  if (!task_queue_ || !task_queue_->IsRunning() || config_.desktop_stats_interval_ms == 0U) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping || state_->desktop_stats_running) {
      return;
    }
    state_->desktop_stats_running = true;
  }
  ScheduleDesktopStatsTick();
}

void StreamingServiceDaemon::StopDesktopStatsTimer() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->desktop_stats_timer.Cancel();
  state_->desktop_stats_running = false;
}

void StreamingServiceDaemon::ScheduleDesktopStatsTick() {
  if (!task_queue_ || !task_queue_->IsRunning() || config_.desktop_stats_interval_ms == 0U) {
    return;
  }
  std::weak_ptr<SharedState> weak_state = state_;
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->stopping || !state_->desktop_stats_running) {
    return;
  }
  state_->desktop_stats_timer = task_queue_->PostDelayed(
      std::chrono::milliseconds(config_.desktop_stats_interval_ms), [this, weak_state]() {
        auto st = weak_state.lock();
        if (!st) {
          return;
        }
        {
          std::lock_guard<std::mutex> inner_lock(st->mutex);
          if (st->stopping || !st->desktop_stats_running) {
            return;
          }
        }
        if (!session_runtime_ || !session_runtime_->IsActive()) {
          StopDesktopStatsTimer();
          return;
        }
        if (session_runtime_->IsMediaReady()) {
          if (auto stats = session_runtime_->BuildDesktopStreamingStatsProto();
              stats.has_value()) {
            SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *stats);
          }
        }
        ScheduleDesktopStatsTick();
      });
}

void StreamingServiceDaemon::SendStopAllToPrimaryLocalClient() {
  ps_rpc::pico_connect::StopDisplayStreamingRequest stop_req;
  stop_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
  stop_req.set_stop_all_flag(true);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, stop_req);
}

void StreamingServiceDaemon::EmitExternalDeviceListItem(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn,
    ps_rpc::pico_connect::ListOperationType op) {
  if (!conn) {
    return;
  }
  std::string active_id;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    active_id = state_->active_target_conn_id;
  }
  const auto st =
      (op != ps_rpc::pico_connect::kListOperationRemove && conn->ConnectionId() == active_id)
          ? ps_rpc::pico_connect::kPICOConnectStateConnected
          : ps_rpc::pico_connect::kPICOConnectStateIdle;
  ps_rpc::pico_connect::UpdateExternalDeviceListEvent ev;
  PopulateExternalDeviceListItem(conn, op, st, ev.add_device_list());
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
}

void StreamingServiceDaemon::SendConnectedPeersSnapshot(
    const std::shared_ptr<LocalClientSession>& client) {
  if (!client || !peer_manager_) {
    return;
  }
  const auto peers = peer_manager_->ConnectedPeers();
  if (peers.empty()) {
    return;
  }
  std::string active_id;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    active_id = state_->active_target_conn_id;
  }
  ps_rpc::pico_connect::UpdateExternalDeviceListEvent ev;
  for (const auto& conn : peers) {
    if (!conn) {
      continue;
    }
    const auto st = (conn->ConnectionId() == active_id)
                        ? ps_rpc::pico_connect::kPICOConnectStateConnected
                        : ps_rpc::pico_connect::kPICOConnectStateIdle;
    PopulateExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationAdd, st,
                                   ev.add_device_list());
  }
  if (ev.device_list_size() > 0) {
    if (auto msg = protocol::MakeEventMessage(ev)) {
      SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *msg);
    }
  }
}

void StreamingServiceDaemon::SendUnicastDiscoveryProbe(std::string_view target_ip) const {
  const uint16_t major_port = MajorServicePort();
  const std::string sid = LocalServiceId();
  if (major_port == 0U || sid.empty() || target_ip.empty()) {
    return;
  }
  const auto payload = protocol::EncodeBroadcastMessage(sid, major_port);
  if (payload.empty()) {
    return;
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(protocol::kDefaultBroadcastPort);
  if (::inet_pton(AF_INET, std::string(target_ip).c_str(), &dst.sin_addr) != 1) {
    return;
  }
  base::UniqueFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  if (!fd.Valid()) {
    return;
  }
  const ssize_t sent = ::sendto(fd.Get(), payload.data(), payload.size(), MSG_NOSIGNAL,
                                reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
  if (sent == static_cast<ssize_t>(payload.size())) {
    OPENPICO_LOG_INFO("Sent unicast discovery probe to {}:{} (service_id={}, tcp_port={})",
                      target_ip, protocol::kDefaultBroadcastPort, sid, major_port);
  }
}

bool StreamingServiceDaemon::HandleLocalDynamicCommandAction(const ps_rpc::EventMessage& event) {
  if (event.event_type() != protocol::switch_types::kEventDynamicCommand) {
    return false;
  }
  auto parsed_ev = protocol::ParseEventMessage<ps_rpc::pico_connect::DynamicCommandEvent>(event);
  if (!parsed_ev.has_value()) {
    return false;
  }
  const auto j = nlohmann::json::parse(parsed_ev->command(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return false;
  }
  const auto action_it = j.find("action");
  if (action_it == j.end() || !action_it->is_string()) {
    return false;
  }
  const std::string action = action_it->get<std::string>();

  if (action == "connect_device") {
    std::string device_id;
    if (auto it = j.find("device_id"); it != j.end() && it->is_string()) {
      device_id = it->get<std::string>();
    }
    if (device_id.empty() || !peer_manager_) {
      return true;
    }
    std::shared_ptr<protocol::PeerServiceConnection> match;
    for (const auto& conn : peer_manager_->ConnectedPeers()) {
      if (!conn) {
        continue;
      }
      if (conn->RemoteDeviceInfo().device_id == device_id || conn->ConnectionId() == device_id ||
          conn->RemoteServiceInfo().service_id == device_id) {
        match = conn;
        break;
      }
    }
    if (!match) {
      OPENPICO_LOG_WARN("DynamicCommand connect_device: peer '{}' not currently connected",
                        device_id);
      return true;
    }
    const std::string conn_id = match->ConnectionId();
    (void)peer_manager_->PicoConnectSwitch()->SetActivePeer(conn_id);
    OPENPICO_LOG_INFO("DynamicCommand connect_device: selected peer conn_id={} device_id={}",
                      conn_id, match->RemoteDeviceInfo().device_id);

    if (peer_manager_->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateConnected &&
        peer_manager_->ActiveTargetConnectionId() == conn_id) {
      ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
      common::cvt::ToProto(match->RemoteDeviceInfo(), state_ev.mutable_hmd_device_info());
      common::cvt::ToProto(config_.peer_config.local_device_info,
                           state_ev.mutable_external_device_info());
      state_ev.set_connection_type(common::cvt::ToProto(match->ConnectionType()));
      state_ev.set_state_type(ps_rpc::pico_connect::kPICOConnectStateConnected);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
    } else {
      EmitExternalDeviceListItem(match, ps_rpc::pico_connect::kListOperationUpdate);
    }
    return true;
  }

  if (action == "connect_manual_ip") {
    std::string raw_ip;
    if (auto it = j.find("ip"); it != j.end() && it->is_string()) {
      raw_ip = it->get<std::string>();
    }
    int64_t raw_port = 0;
    if (auto it = j.find("port"); it != j.end() && it->is_number_integer()) {
      raw_port = it->get<int64_t>();
    }
    const uint16_t json_port = static_cast<uint16_t>(std::clamp<int64_t>(raw_port, 0, 65535));
    if (raw_ip.empty() || !peer_manager_) {
      return true;
    }
    const auto [host, port] = SplitHostAndOptionalPort(raw_ip, json_port);
    if (host.empty()) {
      return true;
    }

    for (const auto& conn : peer_manager_->ConnectedPeers()) {
      if (conn && conn->RemoteEndpoint().host == host) {
        OPENPICO_LOG_INFO("DynamicCommand connect_manual_ip: reusing existing peer {} ({})",
                          conn->ConnectionId(), host);
        (void)peer_manager_->PicoConnectSwitch()->SetActivePeer(conn->ConnectionId());
        EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationUpdate);
        return true;
      }
    }

    const uint16_t local_manual_port = ManualDetectPort();
    if (port != 0U && port != local_manual_port) {
      base::TransportClientConfig tcfg{};
      tcfg.type = base::TransportType::kTcp;
      tcfg.framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
      tcfg.remote_addr = base::NetworkEndpoint{.host = host, .port = port};
      auto cli = std::make_shared<base::TransportClientTcp3>(
          tcfg, task_queue_, config_.peer_config.detector_config.tcp3_timing);
      auto attached = peer_manager_->AttachTransportSession(cli, /*outbound=*/true,
                                                            "manual_" + host);
      if (attached) {
        OPENPICO_LOG_INFO("DynamicCommand connect_manual_ip: initiated outbound TCP3 to {}:{}",
                          host, port);
      } else {
        cli->Close();
        OPENPICO_LOG_WARN("DynamicCommand connect_manual_ip: failed to attach TCP3 to {}:{}",
                          host, port);
      }
    } else {
      SendUnicastDiscoveryProbe(host);
    }
    return true;
  }

  return false;
}

// -----------------------------------------------------------------------------
// Switch Wiring & Local Client Routing Helpers
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::WireSwitchHandlers() {
  if (!peer_manager_) {
    return;
  }
  auto pico_sw = peer_manager_->PicoConnectSwitch();
  auto pdc_sw = peer_manager_->PdcSwitch();
  std::weak_ptr<SharedState> weak_state = state_;

  pico_sw->SetAutoRoutingEnabled(false);
  pico_sw->SetPeerEventCallback(
      [this, weak_state](const std::string& conn_id, const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleHmdPicoConnectEvent(conn_id, event);
      });
  pico_sw->SetLocalClientEventCallback([this, weak_state](const std::string& client_id,
                                                          protocol::ClientRole role,
                                                          const ps_rpc::EventMessage& event) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleLocalPicoConnectEvent(client_id, role, event);
  });

  protocol::DynamicCommandHandlers dyn_handlers{};
  dyn_handlers.on_qos_sample = [this, weak_state](std::string_view raw_json) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(raw_json);
    }
  };
  dyn_handlers.on_hmd_screen_state = [this, weak_state](bool screen_on,
                                                        std::string_view /*raw_json*/) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->HandleHmdScreenState(screen_on);
    }
  };
  pico_sw->SetDynamicCommandHandlers(std::move(dyn_handlers));

  pdc_sw->SetAutoRoutingEnabled(true);
}

void StreamingServiceDaemon::SendEventToLocalSession(
    const std::shared_ptr<LocalClientSession>& client, std::string_view switch_type,
    const ps_rpc::EventMessage& event) {
  if (!client) {
    return;
  }
  uint8_t remote_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping || !client->registered) {
      return;
    }
    auto it = client->remote_switch_channels.find(std::string(switch_type));
    if (it != client->remote_switch_channels.end()) {
      remote_ch = it->second;
    }
  }
  if (protocol::IsDynamicChannelId(remote_ch) && client->mux) {
    std::string wire;
    if (event.SerializeToString(&wire)) {
      (void)client->mux->SendOnChannel(remote_ch, StringToBytes(wire));
      return;
    }
  }
  if (client->rpc) {
    (void)client->rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, event);
  }
}

void StreamingServiceDaemon::SendEventToPrimaryLocalClient(std::string_view switch_type,
                                                           const ps_rpc::EventMessage& event) {
  const protocol::ClientRole primary_role =
      (switch_type == protocol::switch_types::kPdc) ? protocol::ClientRole::kStreamingControl
                                                    : protocol::ClientRole::kPicoConnectExternal;
  std::shared_ptr<LocalClientSession> target;
  uint64_t best_id = 0U;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& [id, cli] : state_->clients) {
      if (cli && cli->registered && cli->role == primary_role && id >= best_id) {
        best_id = id;
        target = cli;
      }
    }
  }
  if (target) {
    SendEventToLocalSession(target, switch_type, event);
  }
}

void StreamingServiceDaemon::SendProtoToPrimaryLocalClient(std::string_view switch_type,
                                                           const google::protobuf::Message& msg) {
  auto ev = protocol::MakeEventMessage(msg);
  if (!ev) {
    return;
  }
  SendEventToPrimaryLocalClient(switch_type, *ev);
}

// -----------------------------------------------------------------------------
// Local IPC Client Handling
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleAcceptedLocalTransport(
    std::shared_ptr<base::ITransportSession> session) {
  if (!session) {
    return;
  }

  uint64_t internal_id = 0U;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    stopping = state_->stopping;
    if (!stopping) {
      internal_id = state_->next_internal_id++;
    }
  }
  if (stopping) {
    session->Close();
    return;
  }

  // Fully initialize LocalClientSession BEFORE publishing into state_->clients.
  auto client = std::make_shared<LocalClientSession>();
  client->internal_id = internal_id;
  client->transport = session;
  client->mux = std::make_shared<protocol::ChannelMultiplexer>();

  std::weak_ptr<protocol::ChannelMultiplexer> weak_mux = client->mux;
  client->rpc = std::make_shared<protocol::RpcEndpoint>(
      task_queue_->Executor(), [weak_mux](std::vector<std::byte> bytes) {
        auto mux = weak_mux.lock();
        return mux && mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
      });

  std::weak_ptr<protocol::RpcEndpoint> weak_rpc = client->rpc;
  client->mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceiveChannelPayload(ch, payload);
    }
  });

  std::weak_ptr<SharedState> weak_state = state_;
  client->mux->SetClosedCallback(
      [this, weak_state, internal_id](int32_t error_code, std::string_view reason) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientClosed(internal_id, error_code, reason);
      });

  SetupLocalClientRpcHandlers(client);

  const common::ConnectionType conn_type =
      (session->Type() == base::TransportType::kTcp) ? common::ConnectionType::kTcp
                                                     : common::ConnectionType::kUndefined;
  client->mux->AttachSession(session, conn_type);
  client->transport_observer =
      std::make_shared<LocalSessionObserverBridge>(task_queue_, client->mux);
  session->SetObserver(client->transport_observer);
  client->rpc->Start();

  bool published = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->stopping) {
      state_->clients[internal_id] = client;
      published = true;
    }
  }
  if (!published) {
    client->rpc->Stop();
    client->mux->SetControlReceiveCallback(nullptr);
    client->mux->SetClosedCallback(nullptr);
    client->mux->DetachSession();
    session->SetObserver({});
    session->Close();
    client->transport_observer.reset();
    return;
  }

  if (!session->Start()) {
    OPENPICO_LOG_WARN("Failed to start accepted local client session {}", internal_id);
    HandleLocalClientClosed(internal_id, -1, "start_failed");
    return;
  }
}

void StreamingServiceDaemon::SetupLocalClientRpcHandlers(
    const std::shared_ptr<LocalClientSession>& client) {
  std::weak_ptr<SharedState> weak_state = state_;
  std::weak_ptr<LocalClientSession> weak_client = client;

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kConnectToService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientConnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kDisconnectFromService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientDisconnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kProcessServiceRequest,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientServiceRequest(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleCreateSession,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalCreateSession(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalUpdateSessionState(cli, body, std::move(reply));
      });
}

void StreamingServiceDaemon::HandleLocalClientConnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::ConnectToServiceReq req;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ps_rpc::ConnectToServiceResp resp;
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const auto role = protocol::ParseClientRole(req.client_description());
  ps_rpc::ConnectToServiceResp resp;
  resp.set_service_id(LocalServiceId());
  resp.set_service_version(std::string(protocol::ipc_constants::kServiceVersion));

  if (!role.has_value()) {
    OPENPICO_LOG_WARN("Rejected local IPC client with unknown role '{}'", req.client_description());
    common::cvt::ToProto(common::errors::service::kInvalidClientType.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  std::string cid = req.client_id().empty() ? protocol::GenerateRandomId(8U) : req.client_id();
  bool duplicate_client = false;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      stopping = true;
    } else {
      for (const auto& [id, existing] : state_->clients) {
        if (id != client->internal_id && existing && existing->registered &&
            existing->client_id == cid) {
          duplicate_client = true;
          break;
        }
      }
      if (!duplicate_client) {
        client->client_id = cid;
        client->client_name = req.client_name().empty() ? cid : req.client_name();
        client->client_version = req.client_version();
        client->role = *role;
        client->registered = true;
      }
    }
  }
  if (stopping) {
    common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }
  if (duplicate_client) {
    common::cvt::ToProto(common::errors::service::kClientExisted.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  if (peer_manager_) {
    const bool was_running = peer_manager_->IsRunning();
    const bool started_ok = peer_manager_->NotifyLocalClientConnected(cid);
    if (!started_ok || !peer_manager_->IsRunning()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      OPENPICO_LOG_ERROR("PeerServiceManager failed to start for client {}", cid);
      common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                           resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
    if (!was_running) {
      WireSwitchHandlers();
    }

    const std::string_view sw_type = protocol::SwitchTypeForRole(*role);
    auto sw = (sw_type == protocol::switch_types::kPdc) ? peer_manager_->PdcSwitch()
                                                        : peer_manager_->PicoConnectSwitch();
    const auto reg_res = sw->RegisterLocalClient(protocol::SwitchLocalClient{
        .client_id = cid,
        .role = *role,
        .rpc = client->rpc,
    });
    if (!reg_res.ok()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      common::cvt::ToProto(reg_res, resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
  }

  resp.set_client_id(cid);
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  ReplyProto(reply, resp);

  OPENPICO_LOG_INFO("Local IPC client connected: id={} role={}", cid, protocol::ToString(*role));

  if (*role == protocol::ClientRole::kPicoConnectExternal) {
    const uint16_t manual_port = ManualDetectPort();
    if (manual_port != 0U) {
      ps_rpc::pico_connect::ManualDetectInfoEvent info;
      info.set_host(std::string(protocol::ipc_constants::kLocalTcpHost));
      info.set_port(manual_port);
      if (auto ev = protocol::MakeEventMessage(info)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
    std::error_code fs_ec;
    if (remote_config_manager_ && !remote_config_manager_->CacheFilePath().empty() &&
        std::filesystem::exists(remote_config_manager_->CacheFilePath(), fs_ec) && !fs_ec) {
      ps_rpc::pico_connect::RemoteConfigChangedEvent rc_ev;
      rc_ev.set_file_path(remote_config_manager_->CacheFilePath().string());
      if (auto ev = protocol::MakeEventMessage(rc_ev)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
    SendConnectedPeersSnapshot(client);
  }
}

void StreamingServiceDaemon::HandleLocalClientDisconnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::DisconnectFromServiceReq req;
  if (body.size() <= static_cast<size_t>(std::numeric_limits<int>::max())) {
    (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));
  }

  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool another_primary_exists = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    cid = client->client_id;
    role = client->role;
    client->registered = false;
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
      state_->cached_connect_config_json.clear();
    }
  }

  ps_rpc::DisconnectFromServiceResp resp;
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_client_id(cid.empty() ? req.client_id() : cid);
  ReplyProto(reply, resp);

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    StopDesktopStatsTimer();
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
      peer_manager_->ResetConnectClient();
    }
  }
  if (peer_manager_ && !cid.empty()) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

void StreamingServiceDaemon::HandleLocalClientSwitchPayload(uint64_t internal_id,
                                                            std::string_view switch_type,
                                                            uint8_t channel_id,
                                                            std::vector<std::byte> payload) {
  std::string client_id;
  std::optional<protocol::ClientRole> role;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) return;
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end() || !it->second || !it->second->registered) {
      return;
    }
    auto ch_it = it->second->local_switch_channels.find(std::string(switch_type));
    if (ch_it == it->second->local_switch_channels.end() || ch_it->second != channel_id) {
      return;
    }
    client_id = it->second->client_id;
    role = it->second->role;
  }

  if (payload.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return;
  }
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(payload.data(), static_cast<int>(payload.size())) ||
      !protocol::IsUnqualifiedEventTypeName(event.event_type())) {
    return;
  }

  if (switch_type == protocol::switch_types::kPicoConnect && role.has_value()) {
    HandleLocalPicoConnectEvent(client_id, *role, event);
  } else if (switch_type == protocol::switch_types::kPdc && peer_manager_) {
    const std::string active_peer = peer_manager_->PdcSwitch()->ActivePeerId();
    if (!active_peer.empty()) {
      (void)peer_manager_->PdcSwitch()->SendEventToPeer(active_peer, event);
    }
  }
}

void StreamingServiceDaemon::HandleLocalClientServiceRequest(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::EventMessage req_event;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req_event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ReplyResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventAllocateSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    const std::string sw_type = parsed->switch_type();
    if (sw_type != protocol::switch_types::kPicoConnect &&
        sw_type != protocol::switch_types::kPdc) {
      ReplyResultEvent(reply, common::errors::service::kInvalidSwitchType.ToResult());
      return;
    }
    const int32_t remote_ch = parsed->channel_id();
    if (remote_ch < static_cast<int32_t>(protocol::kMinDynamicChannel) ||
        remote_ch > static_cast<int32_t>(protocol::kMaxDynamicChannel)) {
      ReplyResultEvent(reply, common::errors::service::kInvalidChannelId.ToResult());
      return;
    }

    uint8_t local_ch = protocol::kInvalidChannelId;
    bool need_send_alloc = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels[sw_type] = static_cast<uint8_t>(remote_ch);
      auto it = client->local_switch_channels.find(sw_type);
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
      }
    }

    if (!protocol::IsDynamicChannelId(local_ch) && client->mux) {
      std::weak_ptr<SharedState> weak_state = state_;
      const uint64_t internal_id = client->internal_id;
      auto alloc = client->mux->AllocateChannel(
          [this, weak_state, internal_id, sw_type](uint8_t ch, std::vector<std::byte> payload) {
            auto st = weak_state.lock();
            if (!st) return;
            HandleLocalClientSwitchPayload(internal_id, sw_type, ch, std::move(payload));
          });
      if (!alloc) {
        ReplyResultEvent(reply, alloc.error());
        return;
      }
      const uint8_t allocated_ch = *alloc;
      bool release_allocated = false;
      bool aborted_stopping = false;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stopping || !client->registered) {
          release_allocated = true;
          aborted_stopping = true;
        } else if (auto it = client->local_switch_channels.find(sw_type);
                   it != client->local_switch_channels.end()) {
          local_ch = it->second;
          release_allocated = true;
        } else {
          client->local_switch_channels[sw_type] = allocated_ch;
          local_ch = allocated_ch;
          need_send_alloc = true;
        }
      }
      if (release_allocated) {
        (void)client->mux->ReleaseChannel(allocated_ch);
      }
      if (aborted_stopping) {
        ReplyResultEvent(reply, common::errors::service::kServiceManagerError.ToResult());
        return;
      }
    }

    ReplyResultEvent(reply, common::Result::Ok());

    if (need_send_alloc && client->rpc) {
      ps_rpc::AllocateSwitchChannelEvent back_alloc;
      back_alloc.set_switch_type(sw_type);
      back_alloc.set_channel_id(static_cast<int32_t>(local_ch));
      if (auto ev = protocol::MakeEventMessage(back_alloc)) {
        client->rpc->SendRequest(
            protocol::streaming_server_cmd::kProcessServiceRequest, *ev,
            protocol::rpc_timeouts::kProcessServiceRequest,
            [](protocol::RpcError /*err*/, std::span<const std::byte> /*resp*/) {});
      }
    }
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventReleaseSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::ReleaseSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    uint8_t local_ch = protocol::kInvalidChannelId;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels.erase(parsed->switch_type());
      auto it = client->local_switch_channels.find(parsed->switch_type());
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
        client->local_switch_channels.erase(it);
      }
    }
    if (protocol::IsDynamicChannelId(local_ch) && client->mux) {
      (void)client->mux->ReleaseChannel(local_ch);
    }
    ReplyResultEvent(reply, common::Result::Ok());
    return;
  }

  ReplyResultEvent(reply, common::errors::service::kNotSupported.ToResult());
}

void StreamingServiceDaemon::HandleLocalCreateSession(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::CreateSessionReq req;
  ps_rpc::CreateSessionResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size())) ||
      (!body.empty() && (!req.has_session_param() ||
                         !req.GetReflection()->GetUnknownFields(req).empty()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  common::SessionParam param = common::cvt::FromProto(req.session_param());
  if (param.session_id.empty()) {
    param.session_id = protocol::GenerateRandomId(kDefaultSessionIdLen);
  }
  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      client->managed_sessions[param.session_id] = param;
    }
  }
  if (status.ok()) {
    resp.set_session_id(param.session_id);
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalUpdateSessionState(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::UpdateSessionStateReq req;
  ps_rpc::UpdateSessionStateResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const common::SessionStateType st = common::cvt::FromProto(req.session_state());
  common::SessionParam param = common::cvt::FromProto(req.session_param());
  resp.set_session_id(param.session_id);

  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      auto it = client->managed_sessions.find(param.session_id);
      if (it == client->managed_sessions.end()) {
        status = common::errors::service::kInvalidStreamingSession.ToResult();
      } else if (st == common::SessionStateType::kFinished ||
                 st == common::SessionStateType::kError) {
        client->managed_sessions.erase(it);
      } else {
        it->second = std::move(param);
      }
    }
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalClientClosed(uint64_t internal_id, int32_t error_code,
                                                     std::string_view reason) {
  std::shared_ptr<LocalClientSession> removed;
  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool was_registered = false;
  bool another_primary_exists = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end()) {
      return;
    }
    removed = std::move(it->second);
    state_->clients.erase(it);
    if (removed) {
      cid = removed->client_id;
      role = removed->role;
      was_registered = removed->registered;
      removed->registered = false;
    }
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
      state_->cached_connect_config_json.clear();
    }
  }

  OPENPICO_LOG_INFO("Local IPC client {} closed (err={}, reason='{}')",
                    cid.empty() ? std::to_string(internal_id) : cid, error_code, reason);

  if (removed) {
    if (removed->rpc) {
      removed->rpc->Stop();
    }
    if (removed->mux) {
      removed->mux->SetControlReceiveCallback(nullptr);
      removed->mux->SetClosedCallback(nullptr);
      removed->mux->DetachSession();
    }
    if (removed->transport) {
      removed->transport->SetObserver({});
      removed->transport->Close();
    }
    removed->transport_observer.reset();
  }

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    StopDesktopStatsTimer();
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
      peer_manager_->ResetConnectClient();
    }
  }
  if (was_registered && !cid.empty() && peer_manager_) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

// -----------------------------------------------------------------------------
// HMD <-> Daemon <-> Local App PICOConnect Event Dispatch
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleHmdPicoConnectEvent(const std::string& connection_id,
                                                       const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  // 1. Pairing & lifecycle events delegated to PeerServiceManager.
  if (type == "ApplyConnectPermissionRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionRequest>(event);
    if (parsed.has_value()) {
      const auto resp = peer_manager_->HandleApplyConnectPermissionRequest(connection_id, *parsed);
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    }
    return;
  }
  if (type == "ConnectToExternalDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceRequest>(event);
    if (parsed.has_value()) {
      const common::Result res =
          peer_manager_->HandleConnectToExternalDeviceRequest(connection_id, *parsed);
      if (!res.ok()) {
        ps_rpc::pico_connect::ConnectToExternalDeviceResponse err_resp;
        common::cvt::ToProto(res, err_resp.mutable_result());
        err_resp.set_state_type(peer_manager_->ConnectState());
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, err_resp);
      }
    }
    return;
  }
  if (type == "CancelWifiConnectConfirmRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::CancelWifiConnectConfirmRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandleCancelWifiConnectConfirmRequest(connection_id, *parsed);
    }
    return;
  }
  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandlePeerDisconnectRequest(connection_id, *parsed);
    }
    return;
  }

  // 2. Streaming session parameter response from HMD.
  if (type == "SetStreamingSessionParamResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::SetStreamingSessionParamResponse>(event);
    if (parsed.has_value()) {
      const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                      : common::Result::Ok();
      if (res.ok() && parsed->has_session_param() && session_runtime_ &&
          session_runtime_->IsActive()) {
        const common::SessionParam remote_param = common::cvt::FromProto(parsed->session_param());
        const auto apply_res = session_runtime_->ApplyRemoteSessionParam(remote_param);
        if (apply_res.ok()) {
          peer_manager_->SetConnectionStreaming(connection_id, true);
          StartDesktopStatsTimer();
          OPENPICO_LOG_INFO(
              "HMD SetStreamingSessionParamResponse applied (conn_id={}, video_streams={}, "
              "audio_streams={}, media_ready=true)",
              connection_id, remote_param.video_streams.size(), remote_param.audio_streams.size());
        } else {
          OPENPICO_LOG_WARN("ApplyRemoteSessionParam failed: {}", apply_res.ToString());
        }
      }
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  // 3. HMD requests stopping desktop streaming (upstream ProcessPeerStopDisplayStreamingRequest
  //    0x1000c35dc: stop stream(s) -> send updated/empty SetStreamingSessionParamRequest to HMD
  //    -> forward StopDisplayStreamingRequest to desktop app -> reply StopDisplayStreamingResponse).
  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    if (parsed.has_value()) {
      std::vector<std::string> display_ids(parsed->display_ids().begin(),
                                           parsed->display_ids().end());
      if (session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id) {
        auto updated_param =
            session_runtime_->StopDisplayStreams(parsed->stop_all_flag(), display_ids);
        if (!session_runtime_->IsActive()) {
          StopDesktopStatsTimer();
          peer_manager_->SetConnectionStreaming(connection_id, false);
        }
        if (updated_param.has_value()) {
          std::string cached_cfg;
          {
            std::lock_guard<std::mutex> lock(state_->mutex);
            cached_cfg = state_->cached_connect_config_json;
          }
          const auto set_req = BuildDesktopSessionParamRequest(*updated_param, cached_cfg);
          (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, set_req);
        }
      } else {
        peer_manager_->SetConnectionStreaming(connection_id, false);
      }

      SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);

      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    } else {
      SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    }
    return;
  }

  if (type == "ChangeAudioPauseStateEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeAudioPauseStateEvent>(event);
    if (parsed.has_value() && session_runtime_) {
      session_runtime_->HandleHmdScreenState(!parsed->pause_flag());
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "StartDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(event);
    if (parsed.has_value()) {
      OPENPICO_LOG_INFO("HMD StartDisplayStreamingRequest (conn_id={}, req_id={}, params={})",
                        connection_id, parsed->request_id(),
                        FormatDisplayParamsForLog(parsed->streaming_params()));
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "UpdateDesktopStreamingStatisticsEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent>(
            event);
    if (parsed.has_value() && session_runtime_) {
      session_runtime_->RecordHmdDesktopStreamingStats(*parsed);
      if (session_runtime_->IsActive() && config_.desktop_stats_interval_ms > 0U) {
        // Active desktop session: let the single steady 1 Hz BuildDesktopStreamingStatsProto()
        // timer emit ONE authoritative, merged, flicker-free UpdateDesktopStreamingStatisticsEvent
        // instead of racing competing raw HMD and PC snapshots.
        return;
      }
      session_runtime_->EnrichHmdDesktopStreamingStats(&(*parsed));
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *parsed);
      return;
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "UpdateStreamingStatisticsEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::UpdateStreamingStatisticsEvent>(event);
    if (parsed.has_value() && parsed->gpu_device_type().empty() && session_runtime_) {
      const std::string gpu = session_runtime_->ActiveEncoderDeviceName();
      if (!gpu.empty()) {
        parsed->set_gpu_device_type(gpu);
        SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *parsed);
        return;
      }
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (IsHmdInputEventType(type)) {
    const bool has_primary = HasPrimaryLocalClient();
    const uint64_t n = input_switch_rx_count_.fetch_add(1U, std::memory_order_relaxed);
    if (n < 5U) {
      OPENPICO_LOG_INFO(
          "HMD input RX #{} (Switch): type={} bytes={} conn_id={} primary_attached={}", n + 1U,
          type, event.contents().size(), connection_id, has_primary);
    }
    if (!has_primary) {
      const uint64_t w = input_no_client_warn_count_.fetch_add(1U, std::memory_order_relaxed);
      if (w < 3U || (w % 100U) == 0U) {
        OPENPICO_LOG_WARN("Dropped HMD Switch input '{}' (count={}): no primary client attached",
                          type, w + 1U);
      }
    }
  }

  // 4. Forward all other HMD events (InputDeviceEvent, ClipboardUpdateEvent, MotionEvent,
  //    XRShellInputButtonEvent, etc.) to local app.
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

void StreamingServiceDaemon::HandleLocalPicoConnectEvent(const std::string& /*client_id*/,
                                                         protocol::ClientRole /*role*/,
                                                         const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  if (type == "InitializePICOConnectInfoEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::InitializePICOConnectInfoEvent>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->InitializeConnectClient(parsed->app_info(),
                                                   parsed->config_json_string());
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json = parsed->config_json_string();
      }
      if (session_runtime_ && !parsed->config_json_string().empty()) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->config_json_string());
      }
    }
    return;
  }

  if (type == "ChangeConfigEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeConfigEvent>(event);
    if (parsed.has_value()) {
      std::string merged_json;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json =
            MergeConfigJsonString(state_->cached_connect_config_json, parsed->contents());
        merged_json = state_->cached_connect_config_json;
      }
      (void)peer_manager_->UpdateConnectConfig(merged_json);
      if (session_runtime_) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->contents());
        session_runtime_->UpdateLiveVideoConfig(merged_json);
      }
      const std::string active_peer = peer_manager_->ActiveTargetConnectionId();
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
    }
    return;
  }

  if (type == "ConnectToExternalDeviceResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>(event);
    if (parsed.has_value()) {
      const std::string target_id = peer_manager_->ActiveTargetConnectionId();
      if (!target_id.empty()) {
        const common::Result decision = parsed->has_result()
                                            ? common::cvt::FromProto(parsed->result())
                                            : common::Result::Ok();
        const auto resp = peer_manager_->RespondConnectToExternalDevice(target_id, decision,
                                                                        parsed->state_type());
        {
          std::lock_guard<std::mutex> lock(state_->mutex);
          if (resp.state_type() == ps_rpc::pico_connect::kPICOConnectStateConnected) {
            state_->active_target_conn_id = target_id;
          } else if (state_->active_target_conn_id == target_id) {
            state_->active_target_conn_id.clear();
          }
        }
        // Mirror updated device state to local PICOConnectExternal so on_peer_connected fires.
        ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
        *state_ev.mutable_hmd_device_info() = resp.hmd_device_info();
        *state_ev.mutable_external_device_info() = resp.external_device_info();
        state_ev.set_connection_type(resp.connection_type());
        state_ev.set_state_type(resp.state_type());
        state_ev.set_config_json_string(resp.config_json_str());
        SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
      }
    }
    return;
  }

  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->active_target_conn_id.clear();
      }
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      const common::Result reason =
          parsed->has_reason() ? common::cvt::FromProto(parsed->reason())
                               : common::errors::service::kDisconnectByPeer.ToResult();
      (void)peer_manager_->DisconnectActivePeerByLocalUser(reason);

      ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
      *state_ev.mutable_hmd_device_info() = parsed->hmd_device_info();
      *state_ev.mutable_external_device_info() = parsed->external_device_info();
      state_ev.set_connection_type(parsed->connection_type());
      state_ev.set_state_type(ps_rpc::pico_connect::kPICOConnectStateIdle);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
    }
    return;
  }

  // Upstream ProcessClientStartDisplayStreamingResponse (0x1000943c4):
  // Start session FIRST, send SetStreamingSessionParamRequest FIRST, then send
  // StartDisplayStreamingResponse SECOND; on failure reset session, return
  // kInvalidStreamingContentParam to HMD, and send StopDisplayStreamingRequest(stop_all=true)
  // back to the desktop app so capture stops cleanly.
  if (type == "StartDisplayStreamingResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingResponse>(event);
    if (!parsed.has_value()) {
      return;
    }

    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                    : common::Result::Ok();
    OPENPICO_LOG_INFO("App StartDisplayStreamingResponse (req_id={}, result={}, params={})",
                      parsed->request_id(), res.ToString(),
                      FormatDisplayParamsForLog(parsed->streaming_params()));
    if (!res.ok()) {
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
      return;
    }

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
      state_->pending_start_request_id = parsed->request_id();
    }
    if (session_runtime_ && !cached_cfg.empty()) {
      (void)session_runtime_->ApplyAudioConfigJson(cached_cfg);
    }

    auto displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                         /*allow_default_if_empty=*/false);
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::expected<common::SessionParam, common::Result> local_param =
        std::unexpected(common::errors::service::kInvalidStreamingContentParam.ToResult());
    if (!displays.empty() && conn && session_runtime_) {
      SessionStartOptions start_opts{};
      start_opts.description = "desktop";
      start_opts.displays = std::move(displays);
      start_opts.config_json = cached_cfg;
      frame_ipc_rx_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_not_ready_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_err_count_.store(0U, std::memory_order_relaxed);
      local_param = session_runtime_->StartSession(conn, start_opts);
    }

    if (!local_param.has_value()) {
      OPENPICO_LOG_ERROR("StartSession for StartDisplayStreamingResponse failed: {}",
                         local_param.error().ToString());
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      ps_rpc::pico_connect::StartDisplayStreamingResponse err_resp = *parsed;
      common::cvt::ToProto(common::errors::service::kInvalidStreamingContentParam.ToResult(),
                           err_resp.mutable_result());
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, err_resp);
      }
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
    const auto set_send_res =
        peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
    if (!set_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send SetStreamingSessionParamRequest to HMD: {}",
                         set_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto resp_send_res =
        peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    if (!resp_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send StartDisplayStreamingResponse to HMD: {}",
                         resp_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
    }
    return;
  }

  // App/CLI-initiated StartDisplayStreamingRequest: start session & send
  // SetStreamingSessionParamRequest before forwarding the request to HMD.
  if (type == "StartDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(event);
    if (!parsed.has_value()) {
      return;
    }
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
      state_->pending_start_request_id = parsed->request_id();
    }
    if (conn && session_runtime_) {
      if (!cached_cfg.empty()) {
        (void)session_runtime_->ApplyAudioConfigJson(cached_cfg);
      }
      SessionStartOptions start_opts{};
      start_opts.description = "desktop";
      start_opts.displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                                 /*allow_default_if_empty=*/true);
      start_opts.config_json = cached_cfg;
      auto local_param = session_runtime_->StartSession(conn, start_opts);
      if (local_param.has_value()) {
        const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
      } else {
        OPENPICO_LOG_ERROR("StartSession failed: {}", local_param.error().ToString());
      }
    }
    if (!active_peer.empty()) {
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }
    return;
  }

  // Upstream ProcessClientChangeDisplayStreamingParamResponse (0x100096e38):
  // Reconfigure active desktop streams, send updated SetStreamingSessionParamRequest FIRST,
  // then forward ChangeDisplayStreamingParamResponse SECOND; on failure reset & stop both ends.
  if (type == "ChangeDisplayStreamingParamResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse>(
            event);
    if (!parsed.has_value()) {
      return;
    }
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                    : common::Result::Ok();
    OPENPICO_LOG_INFO("App ChangeDisplayStreamingParamResponse (req_id={}, result={}, params={})",
                      parsed->request_id(), res.ToString(),
                      FormatDisplayParamsForLog(parsed->streaming_params()));
    if (!res.ok()) {
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
      return;
    }

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
    }
    auto displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                         /*allow_default_if_empty=*/false);
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::expected<common::SessionParam, common::Result> local_param =
        std::unexpected(common::errors::service::kInvalidStreamingContentParam.ToResult());
    if (!displays.empty() && conn && session_runtime_) {
      frame_ipc_rx_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_not_ready_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_err_count_.store(0U, std::memory_order_relaxed);
      if (session_runtime_->IsActive() && session_runtime_->ActiveConnectionId() == active_peer) {
        local_param = session_runtime_->ReconfigureVideoStreams(displays, cached_cfg);
      } else {
        SessionStartOptions start_opts{};
        start_opts.description = "desktop";
        start_opts.displays = std::move(displays);
        start_opts.config_json = cached_cfg;
        local_param = session_runtime_->StartSession(conn, start_opts);
      }
    }

    if (!local_param.has_value()) {
      OPENPICO_LOG_ERROR("Reconfigure session for ChangeDisplayStreamingParamResponse failed: {}",
                         local_param.error().ToString());
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse err_resp = *parsed;
      common::cvt::ToProto(common::errors::service::kInvalidStreamingContentParam.ToResult(),
                           err_resp.mutable_result());
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, err_resp);
      }
      ps_rpc::pico_connect::StopDisplayStreamingRequest stop_req;
      stop_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
      stop_req.set_stop_all_flag(true);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, stop_req);
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, stop_req);
      }
      return;
    }

    const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
    const auto set_send_res =
        peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
    if (!set_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send reconfigured SetStreamingSessionParamRequest: {}",
                         set_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto resp_send_res =
        peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    if (!resp_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send ChangeDisplayStreamingParamResponse to HMD: {}",
                         resp_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
    }
    return;
  }

  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const bool stop_all = parsed.has_value() ? parsed->stop_all_flag() : true;
    std::vector<std::string> display_ids;
    if (parsed.has_value()) {
      display_ids.assign(parsed->display_ids().begin(), parsed->display_ids().end());
    }

    std::optional<common::SessionParam> updated_param;
    if (session_runtime_) {
      updated_param = session_runtime_->StopDisplayStreams(stop_all, display_ids);
    }
    if (!active_peer.empty()) {
      if (!session_runtime_ || !session_runtime_->IsActive()) {
        StopDesktopStatsTimer();
        peer_manager_->SetConnectionStreaming(active_peer, false);
      }
      if (updated_param.has_value()) {
        std::string cached_cfg;
        {
          std::lock_guard<std::mutex> lock(state_->mutex);
          cached_cfg = state_->cached_connect_config_json;
        }
        const auto set_req = BuildDesktopSessionParamRequest(*updated_param, cached_cfg);
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
      }
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }
    if (parsed.has_value()) {
      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, resp);
    }
    return;
  }

  if (type == "RemoteConfigUserIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigUserIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateUserId(parsed->user_id());
    }
    return;
  }
  if (type == "RemoteConfigDeviceIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigDeviceIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateHmdDeviceId(parsed->device_id());
    }
    return;
  }
  if (type == "RemoteConfigPublishVersionUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigPublishVersionUpdateRequest>(
            event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdatePublishVersion(parsed->publish_version());
    }
    return;
  }
  if (type == "RemoteConfigUpdateRequest") {
    if (remote_config_manager_) {
      (void)remote_config_manager_->FetchRemoteConfig(false, base::TimestampMs());
    }
    return;
  }

  if (type == "SubmitVideoFramesEvent") {
    // Local-only video frame ingress (never forwarded verbatim over the HMD Switch channel).
    return;
  }

  if (type == "ControllerVibrationEvent" && session_runtime_ && session_runtime_->IsActive()) {
    (void)session_runtime_->SendEventStreamNotify(event);
    return;
  }

  if (type == protocol::switch_types::kEventDynamicCommand &&
      HandleLocalDynamicCommandAction(event)) {
    return;
  }

  // Upstream SendUnConnectJsonCommandEvent broadcasts to ALL prepared peers, even while idle.
  if (type == "UnConnectJsonCommandEvent" && peer_manager_) {
    const auto prepared = peer_manager_->PicoConnectSwitch()->PreparedPeers();
    for (const auto& peer : prepared) {
      if (!peer.peer_id.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(peer.peer_id, event);
      }
    }
    return;
  }

  // Forward all other events (InputDeviceEvent, ClipboardUpdateEvent, MouseCursorStyleEvent,
  // PCHRequestEvent, PCHActiveEvent, etc.) to active HMD peer.
  std::string target_peer = peer_manager_->ActiveTargetConnectionId();
  if (target_peer.empty()) {
    target_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
  }
  if (!target_peer.empty()) {
    (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(target_peer, event);
  }
}

void StreamingServiceDaemon::HandleEventStreamNotifyFromHmd(const ps_rpc::EventMessage& event) {
  std::string cmd_name;
  nlohmann::json dyn_json;
  if (TryExtractDynamicCommand(event, &cmd_name, &dyn_json)) {
    if (cmd_name == protocol::dynamic_commands::kStreamingQosSample && session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(
          dyn_json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
      return;
    }
    if (cmd_name == protocol::dynamic_commands::kHmdScreenState && session_runtime_) {
      bool screen_on = false;
      if (auto it = dyn_json.find("screen_on"); it != dyn_json.end() && it->is_boolean()) {
        screen_on = it->get<bool>();
      }
      session_runtime_->HandleHmdScreenState(screen_on);
      return;
    }
  }
  const std::string_view type = event.event_type();
  if (IsHmdInputEventType(type)) {
    const bool has_primary = HasPrimaryLocalClient();
    const uint64_t n = input_eventstream_rx_count_.fetch_add(1U, std::memory_order_relaxed);
    if (n < 5U) {
      OPENPICO_LOG_INFO(
          "HMD input RX #{} (EventStream): type={} bytes={} primary_attached={}", n + 1U, type,
          event.contents().size(), has_primary);
    }
    if (!has_primary) {
      const uint64_t w = input_no_client_warn_count_.fetch_add(1U, std::memory_order_relaxed);
      if (w < 3U || (w % 100U) == 0U) {
        OPENPICO_LOG_WARN(
            "Dropped HMD EventStream input '{}' (count={}): no primary client attached", type,
            w + 1U);
      }
    }
  }
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

ps_rpc::pico_connect::SetStreamingSessionParamRequest
StreamingServiceDaemon::BuildDesktopSessionParamRequest(
    const common::SessionParam& local_param, std::string_view cached_config_json) const {
  ps_rpc::pico_connect::SetStreamingSessionParamRequest set_req;
  set_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
  set_req.set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
  common::cvt::ToProto(local_param, set_req.mutable_session_param());
  set_req.set_config_json(ExtractSubObjectJson(cached_config_json, "desktop", "{}"));
  const std::string audio_cfg = ExtractSubObjectJson(cached_config_json, "audio", "");
  if (!audio_cfg.empty()) {
    set_req.set_audio_config(audio_cfg);
  }
  return set_req;
}

void StreamingServiceDaemon::HandleIncomingDesktopFrame(
    const common::ReceivedDesktopFrame& frame) {
  if (!session_runtime_ || !session_runtime_->IsMediaReady()) {
    const uint64_t nr = frame_ipc_not_ready_count_.fetch_add(1U, std::memory_order_relaxed);
    if (nr == 0U || (nr % 120U) == 0U) {
      OPENPICO_LOG_INFO(
          "DesktopFrameIpc RX ignored before media_ready (count={}, display={}, {}x{}, frame={})",
          nr + 1U, frame.display_id, frame.width, frame.height, frame.frame_index);
    }
    return;
  }
  if (frame.width == 0U || frame.height == 0U) {
    return;
  }

  media::video::RawVideoSurface surface{};
  const char* storage_name = "BGRA";
  if (!frame.bgra_view.empty()) {
    surface.storage = media::video::RawVideoSurface::Storage::kCpuBgra;
    surface.plane_data[0] = frame.bgra_view.data();
    surface.stride[0] = (frame.stride > 0U) ? frame.stride : (frame.width * 4U);
  } else if (frame.IsDmaBuf()) {
    storage_name = "DMABUF";
    surface.storage = media::video::RawVideoSurface::Storage::kDmaBufFd;
    surface.dma_buf_fd = frame.dmabuf_fd;  // Borrowed FD valid during SubmitVideoFrame
    surface.stride[0] = frame.stride;
  } else {
    return;
  }

  const uint64_t rx_n = frame_ipc_rx_count_.fetch_add(1U, std::memory_order_relaxed);
  if (rx_n < 3U) {
    OPENPICO_LOG_INFO(
        "DesktopFrameIpc RX #{}: display={} {}x{} stride={} frame={} storage={} bytes={}",
        rx_n + 1U, frame.display_id, frame.width, frame.height, surface.stride[0],
        frame.frame_index, storage_name,
        !frame.bgra_view.empty() ? frame.bgra_view.size() : frame.size_bytes);
  }

  surface.drm_fourcc = frame.fourcc;
  surface.drm_modifier = frame.drm_modifier;
  surface.width = frame.width;
  surface.height = frame.height;

  constexpr uint64_t kMaxSafeTimestampMs =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max() / 1'000'000LL);
  const int64_t ts_ms = (frame.timestamp_ms > 0U && frame.timestamp_ms <= kMaxSafeTimestampMs)
                            ? static_cast<int64_t>(frame.timestamp_ms)
                            : base::TimestampMs();
  const int64_t ts_ns = ts_ms * 1'000'000LL;
  surface.timestamp_ns = ts_ns;
  surface.frame_index = static_cast<uint32_t>(frame.frame_index);

  const std::string display_id_str = std::to_string(frame.display_id);

  common::VideoFrameExtensionList extensions;
  auto disp_ext = std::make_unique<common::VideoFrameExtensionDisplayInfo>();
  disp_ext->display_id = display_id_str;
  extensions.Set(std::move(disp_ext));

  auto time_ext = std::make_unique<common::VideoFrameExtensionTimeStatics>();
  time_ext->capture_start_timestamp_ns = ts_ns;
  time_ext->pose_generated_timestamp_ns = ts_ns;
  extensions.Set(std::move(time_ext));

  const auto res = session_runtime_->SubmitVideoFrame(display_id_str, surface, extensions);
  if (!res.ok()) {
    const uint64_t err_n = frame_ipc_err_count_.fetch_add(1U, std::memory_order_relaxed);
    if (err_n < 3U || (err_n % 60U) == 0U) {
      OPENPICO_LOG_WARN(
          "DesktopFrameIpc SubmitVideoFrame error #{}: display={} {}x{} frame={} err={}",
          err_n + 1U, display_id_str, frame.width, frame.height, frame.frame_index,
          res.ToString());
    }
  }
}

// -----------------------------------------------------------------------------
// PeerServiceManager Observer Callbacks
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandlePeerConnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn) {
  if (!conn) {
    return;
  }
  OPENPICO_LOG_INFO("Peer connected: conn_id={} service_id={} type={}", conn->ConnectionId(),
                    conn->RemoteServiceInfo().service_id,
                    static_cast<int>(conn->ConnectionType()));
  EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationAdd);
}

void StreamingServiceDaemon::HandlePeerDisconnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn, const common::Result& reason) {
  if (!conn) {
    return;
  }
  const std::string conn_id = conn->ConnectionId();
  OPENPICO_LOG_INFO("Peer disconnected: conn_id={} reason={}", conn_id, reason.ToString());
  EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationRemove);

  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == conn_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == conn_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    StopDesktopStatsTimer();
    session_runtime_->Reset();
  }
  if (!was_target_peer && !was_streaming_peer) {
    return;
  }

  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest notify;
  common::cvt::ToProto(conn->RemoteDeviceInfo(), notify.mutable_hmd_device_info());
  common::cvt::ToProto(config_.peer_config.local_device_info,
                       notify.mutable_external_device_info());
  notify.set_connection_type(common::cvt::ToProto(conn->ConnectionType()));
  common::cvt::ToProto(reason, notify.mutable_reason());
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, notify);
}

void StreamingServiceDaemon::HandleWirelessConfirmRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->active_target_conn_id = connection_id;
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandleWirelessConfirmCancelled(
    const std::string& connection_id,
    const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      state_->active_target_conn_id.clear();
    }
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandlePeerDisconnectRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req) {
  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    StopDesktopStatsTimer();
    session_runtime_->Reset();
  }
  if (was_target_peer || was_streaming_peer) {
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
  }
}

void StreamingServiceDaemon::HandleServiceDiscoveryTrack(
    const protocol::ServiceDiscoveryTrackEvent& track) {
  ps_rpc::pico_connect::ServiceDiscoveryTrack proto;
  proto.set_method(track.method);
  proto.set_local_service_id(track.local_service_id);
  proto.set_remote_service_id(track.remote_service_id);
  proto.set_remote_ip(track.remote_ip);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, proto);
}

void StreamingServiceDaemon::HandleUsbFaultJson(const std::string& json_payload) {
  ps_rpc::pico_connect::UsbFaultEvent ev;
  ev.set_payload(json_payload);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
}

}  // namespace openpico::server
