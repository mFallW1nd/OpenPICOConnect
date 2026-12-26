#include "openpico/client/pico_connect_external.h"

#include <cstring>
#include <unordered_set>
#include <utility>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/util/json_util.h>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/common.pb.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/openxr_runtime/openxr_runtime.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"
#include "ps_rpc/pico_connect/steamvr.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/body_tracking.pb.h"
#include "ps_rpc/streaming/common.pb.h"
#include "ps_rpc/streaming/eye_tracking.pb.h"
#include "ps_rpc/streaming/face_tracking.pb.h"
#include "ps_rpc/streaming/hand_tracking.pb.h"
#include "ps_rpc/streaming/motion_tracking.pb.h"
#include "ps_rpc/streaming/streaming.pb.h"

namespace openpico::client {

namespace {

void CollectFileDescriptorsRecursive(
    const google::protobuf::FileDescriptor* file,
    std::unordered_set<const google::protobuf::FileDescriptor*>& visited,
    std::vector<const google::protobuf::FileDescriptor*>& out) {
  if (file == nullptr || !visited.insert(file).second) {
    return;
  }
  out.push_back(file);
  for (int i = 0; i < file->public_dependency_count(); ++i) {
    CollectFileDescriptorsRecursive(file->public_dependency(i), visited, out);
  }
  for (int i = 0; i < file->dependency_count(); ++i) {
    CollectFileDescriptorsRecursive(file->dependency(i), visited, out);
  }
}

// Mirrors PICOConnectExternal::ConstructFileDescriptorList (WP-4 §3.6, 0x5554).
// Explicitly anchors generated descriptors from openpico_proto so static linking
// never strips message prototypes from DescriptorPool::generated_pool().
// Intentionally omits ps_rpc/pdc/hub_service.proto so ps_rpc.pdc.DynamicCommandEvent
// cannot shadow ps_rpc.pico_connect.DynamicCommandEvent.
const std::vector<const google::protobuf::FileDescriptor*>& RegisteredFileDescriptors() {
  static const std::vector<const google::protobuf::FileDescriptor*> kFiles = []() {
    std::unordered_set<const google::protobuf::FileDescriptor*> visited;
    std::vector<const google::protobuf::FileDescriptor*> list;

    const google::protobuf::Descriptor* anchors[] = {
        ps_rpc::pico_connect::InitializePICOConnectInfoEvent::descriptor(),
        ps_rpc::pico_connect::DisplayInfo::descriptor(),
        ps_rpc::pico_connect::InitializeSteamVRDriverRequest::descriptor(),
        ps_rpc::SubmitVideoFramesEvent::descriptor(),
        ps_rpc::BodyJointLocationsEvent::descriptor(),
        ps_rpc::LocateMotionTrackerData::descriptor(),
        ps_rpc::EyeTrackingDataEvent::descriptor(),
        ps_rpc::FacialSimulationDataEvent::descriptor(),
        ps_rpc::HandJointLocationsEvent::descriptor(),
        ps_rpc::SessionParam::descriptor(),
        ps_rpc::DeviceInfo::descriptor(),
        ps_rpc::EventMessage::descriptor(),
        ps_rpc::ConnectToServiceReq::descriptor(),
        ps_rpc::ConnectPeerServiceReq::descriptor(),
        ps_rpc::openxr_runtime::StartOpenXRStreaming::descriptor(),
    };
    for (const auto* desc : anchors) {
      if (desc != nullptr) {
        CollectFileDescriptorsRecursive(desc->file(), visited, list);
      }
    }
    return list;
  }();
  return kFiles;
}

PeerConnectionState FromProtoState(ps_rpc::pico_connect::PICOConnectStateType st) noexcept {
  switch (st) {
    case ps_rpc::pico_connect::kPICOConnectStateIdle:
      return PeerConnectionState::kIdle;
    case ps_rpc::pico_connect::kPICOConnectStateConnecting:
      return PeerConnectionState::kConnecting;
    case ps_rpc::pico_connect::kPICOConnectStateConnected:
      return PeerConnectionState::kConnected;
    case ps_rpc::pico_connect::kPICOConnectStateUndef:
    default:
      return PeerConnectionState::kUndefined;
  }
}

ps_rpc::pico_connect::MouseCursorStyle ToProtoCursorStyle(MouseCursorStyle style) noexcept {
  switch (style) {
    case MouseCursorStyle::kDefault:
      return ps_rpc::pico_connect::kMouseCursorStyleDefault;
    case MouseCursorStyle::kText:
      return ps_rpc::pico_connect::kMouseCursorStyleText;
    case MouseCursorStyle::kCrosshair:
      return ps_rpc::pico_connect::kMouseCursorStyleCrosshair;
    case MouseCursorStyle::kHand:
      return ps_rpc::pico_connect::kMouseCursorStyleHand;
    case MouseCursorStyle::kResizeHorizontal:
      return ps_rpc::pico_connect::kMouseCursorStyleResizeHorizontal;
    case MouseCursorStyle::kResizeVertical:
      return ps_rpc::pico_connect::kMouseCursorStyleResizeVertical;
    case MouseCursorStyle::kResizeDiagonalNwSe:
      return ps_rpc::pico_connect::kMouseCursorStyleResizeDiagonalNWSE;
    case MouseCursorStyle::kResizeDiagonalNeSw:
      return ps_rpc::pico_connect::kMouseCursorStyleResizeDiagonalNESW;
    case MouseCursorStyle::kGrab:
      return ps_rpc::pico_connect::kMouseCursorStyleGrab;
    case MouseCursorStyle::kGrabbing:
      return ps_rpc::pico_connect::kMouseCursorStyleGrabbing;
    case MouseCursorStyle::kNotAllowed:
      return ps_rpc::pico_connect::kMouseCursorStyleNotAllowed;
    case MouseCursorStyle::kUnknown:
    default:
      return ps_rpc::pico_connect::kMouseCursorStyleUnknown;
  }
}

}  // namespace

StreamingClientConfig PICOConnectExternal::NormalizeConfig(PicoConnectExternalConfig config) {
  config.client_config.client_description =
      std::string(protocol::client_roles::kPicoConnectExternal);
  if (config.client_config.client_version.empty()) {
    config.client_config.client_version = std::string(protocol::ipc_constants::kServiceVersion);
  }
  return std::move(config.client_config);
}

PICOConnectExternal::PICOConnectExternal(PicoConnectExternalConfig config,
                                         PicoConnectExternalCallbacks callbacks,
                                         std::shared_ptr<base::TaskQueue> task_queue)
    : state_(std::make_shared<SharedState>()) {
  state_->use_switch_channel = config.use_switch_channel;
  state_->callbacks = std::move(callbacks);

  // Force descriptor registration eagerly on construction.
  (void)RegisteredFileDescriptors();

  std::weak_ptr<SharedState> weak_state = state_;
  StreamingClientCallbacks client_cbs;
  client_cbs.on_connect_result = [weak_state](const common::Result& result) {
    auto locked = weak_state.lock();
    if (!locked) {
      return;
    }
    std::function<void(StreamingClientState, const common::Result&)> state_cb;
    std::function<void(const common::Result&)> connect_cb;
    std::shared_ptr<StreamingClient> cli_for_switch;
    {
      std::lock_guard<std::mutex> lock(locked->mutex);
      if (locked->destroyed) {
        return;
      }
      state_cb = locked->callbacks.on_service_state_changed;
      connect_cb = locked->callbacks.on_connect_result;
      if (result.ok() && locked->use_switch_channel) {
        cli_for_switch = locked->weak_client.lock();
      }
    }
    if (cli_for_switch) {
      cli_for_switch->RegisterSwitchChannel(protocol::switch_types::kPicoConnect);
    }
    const StreamingClientState st =
        result.ok() ? StreamingClientState::kConnected : StreamingClientState::kIdle;
    if (state_cb) {
      state_cb(st, result);
    }
    if (connect_cb) {
      connect_cb(result);
    }
  };

  client_cbs.on_disconnect = [weak_state](const common::Result& reason) {
    auto locked = weak_state.lock();
    if (!locked) {
      return;
    }
    std::function<void(StreamingClientState, const common::Result&)> state_cb;
    std::function<void(const common::Result&)> disconnect_cb;
    std::function<void(const common::DeviceInfo&, const common::Result&)> peer_disc_cb;
    std::optional<common::DeviceInfo> active_hmd;
    {
      std::lock_guard<std::mutex> lock(locked->mutex);
      if (locked->destroyed) {
        return;
      }
      state_cb = locked->callbacks.on_service_state_changed;
      disconnect_cb = locked->callbacks.on_disconnect;
      peer_disc_cb = locked->callbacks.on_peer_disconnected;
      active_hmd = std::move(locked->active_peer_hmd);
      locked->active_peer_hmd.reset();
    }
    if (active_hmd && peer_disc_cb) {
      peer_disc_cb(*active_hmd, reason);
    }
    if (state_cb) {
      state_cb(StreamingClientState::kIdle, reason);
    }
    if (disconnect_cb) {
      disconnect_cb(reason);
    }
  };

  client_cbs.on_receive_notify_event = [weak_state](const ps_rpc::EventMessage& event) {
    if (auto locked = weak_state.lock()) {
      HandleIncomingEvent(locked, event);
    }
  };

  client_cbs.on_receive_switch_event = [weak_state](std::string_view sw_type,
                                                    const ps_rpc::EventMessage& event) {
    if (sw_type != protocol::switch_types::kPicoConnect) {
      return;
    }
    if (auto locked = weak_state.lock()) {
      HandleIncomingEvent(locked, event);
    }
  };

  client_ = StreamingClient::Create(NormalizeConfig(std::move(config)), std::move(client_cbs),
                                    std::move(task_queue));
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->weak_client = client_;
  }
}

PICOConnectExternal::~PICOConnectExternal() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->destroyed = true;
    state_->callbacks = {};
    state_->active_peer_hmd.reset();
  }
  client_.reset();
}

std::shared_ptr<PICOConnectExternal> PICOConnectExternal::Create(
    PicoConnectExternalConfig config, PicoConnectExternalCallbacks callbacks,
    std::shared_ptr<base::TaskQueue> task_queue) {
  return std::make_shared<PICOConnectExternal>(std::move(config), std::move(callbacks),
                                               std::move(task_queue));
}

common::Result PICOConnectExternal::ConnectToService() {
  return client_->ConnectToService(client_->GetClientId(),
                                   protocol::ClientRole::kPicoConnectExternal);
}

common::Result PICOConnectExternal::ConnectToServiceSync(std::chrono::milliseconds wait_timeout) {
  return client_->ConnectToServiceSync(client_->GetClientId(),
                                       protocol::ClientRole::kPicoConnectExternal, wait_timeout);
}

common::Result PICOConnectExternal::DisconnectFromService(int32_t reason_code) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->active_peer_hmd.reset();
  }
  return client_->DisconnectFromService(reason_code);
}

std::string PICOConnectExternal::GetClientId() const { return client_->GetClientId(); }
std::string PICOConnectExternal::GetServiceId() const { return client_->GetServiceId(); }
std::string PICOConnectExternal::GetServiceVersion() const { return client_->GetServiceVersion(); }
StreamingClientState PICOConnectExternal::ServiceState() const noexcept { return client_->State(); }
bool PICOConnectExternal::IsConnected() const noexcept { return client_->IsConnected(); }

void PICOConnectExternal::SetCallbacks(PicoConnectExternalCallbacks callbacks) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->destroyed) {
    return;
  }
  state_->callbacks = std::move(callbacks);
}

void PICOConnectExternal::EnableSwitchChannel(StreamingClient::SwitchAllocateCallback on_done) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->use_switch_channel = true;
  }
  client_->RegisterSwitchChannel(protocol::switch_types::kPicoConnect, {}, std::move(on_done));
}

bool PICOConnectExternal::IsSwitchChannelPrepared() const {
  auto info = client_->GetSwitchChannelInfo(protocol::switch_types::kPicoConnect);
  return info.has_value() && info->IsPrepared();
}

std::unique_ptr<google::protobuf::Message> PICOConnectExternal::CreateProtobufMessage(
    std::string_view event_type) {
  if (!protocol::IsUnqualifiedEventTypeName(event_type)) {
    return nullptr;
  }
  const std::string name(event_type);
  for (const auto* file : RegisteredFileDescriptors()) {
    const google::protobuf::Descriptor* desc = file->FindMessageTypeByName(name);
    if (desc != nullptr) {
      const google::protobuf::Message* proto =
          google::protobuf::MessageFactory::generated_factory()->GetPrototype(desc);
      if (proto != nullptr) {
        return std::unique_ptr<google::protobuf::Message>(proto->New());
      }
    }
  }
  return nullptr;
}

std::expected<std::string, common::Result> PICOConnectExternal::ProtoToJson(
    const google::protobuf::Message& msg) {
  google::protobuf::util::JsonPrintOptions opts;
  opts.preserve_proto_field_names = true;
#if defined(GOOGLE_PROTOBUF_VERSION) && GOOGLE_PROTOBUF_VERSION >= 5026000
  opts.always_print_fields_with_no_presence = true;
#else
  opts.always_print_primitive_fields = true;
#endif
  opts.always_print_enums_as_ints = false;

  std::string json_out;
  const auto status = google::protobuf::util::MessageToJsonString(msg, &json_out, opts);
  if (!status.ok()) {
    return std::unexpected(common::errors::pico_connect::kProtobufError.ToResult());
  }
  return json_out;
}

std::expected<std::unique_ptr<google::protobuf::Message>, common::Result>
PICOConnectExternal::JsonToProto(std::string_view event_type, std::string_view json) {
  if (!protocol::IsUnqualifiedEventTypeName(event_type)) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }

  // Verified upstream special case (WP-4 §3.6, 0x5898): UnConnectJsonCommandEvent carries
  // raw JSON text inside command_msg without JSON-to-protobuf parsing.
  if (event_type == "UnConnectJsonCommandEvent") {
    auto msg = std::make_unique<ps_rpc::pico_connect::UnConnectJsonCommandEvent>();
    msg->set_command_msg(std::string(json));
    return msg;
  }

  auto msg = CreateProtobufMessage(event_type);
  if (!msg) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }

  google::protobuf::util::JsonParseOptions parse_opts;
  parse_opts.ignore_unknown_fields = true;
#if defined(GOOGLE_PROTOBUF_VERSION) && GOOGLE_PROTOBUF_VERSION >= 4022000
  const auto status =
      google::protobuf::util::JsonStringToMessage(json, msg.get(), parse_opts);
#else
  const std::string json_str(json);
  const auto status =
      google::protobuf::util::JsonStringToMessage(json_str, msg.get(), parse_opts);
#endif
  if (!status.ok()) {
    return std::unexpected(common::errors::pico_connect::kParseJsonToMessageFailed.ToResult());
  }
  return msg;
}

common::Result PICOConnectExternal::SendEventMessage(const ps_rpc::EventMessage& event) {
  bool prefer_switch = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    prefer_switch = state_->use_switch_channel;
  }
  if (prefer_switch) {
    auto sw_info = client_->GetSwitchChannelInfo(protocol::switch_types::kPicoConnect);
    if (sw_info && sw_info->remote_allocated &&
        protocol::IsDynamicChannelId(sw_info->remote_channel_id)) {
      return client_->SendSwitchEvent(protocol::switch_types::kPicoConnect, event);
    }
  }
  return client_->SendNotifyEvent(event);
}

common::Result PICOConnectExternal::SendProtoEvent(const google::protobuf::Message& msg,
                                                   int32_t event_id) {
  auto ev = protocol::MakeEventMessage(msg, event_id);
  if (!ev) {
    return ev.error();
  }
  return SendEventMessage(*ev);
}

common::Result PICOConnectExternal::SendJsonEvent(std::string_view event_type,
                                                  std::string_view json) {
  auto msg = JsonToProto(event_type, json);
  if (!msg) {
    return msg.error();
  }
  return SendProtoEvent(**msg);
}

common::Result PICOConnectExternal::SendInputDeviceEvent(const common::InputDeviceEvent& event) {
  ps_rpc::pico_connect::InputDeviceEvent proto;
  common::cvt::ToProto(event, &proto);
  return SendProtoEvent(proto);
}

common::Result PICOConnectExternal::SubmitDesktopFrame(const common::VideoFrame& frame) {
  ps_rpc::SubmitVideoFramesEvent ev;
  common::cvt::ToProto(frame, ev.add_video_frames());
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SubmitDesktopFrame(
    int64_t timestamp_ms, std::string_view display_id, const common::GraphicsImage& image,
    uint32_t frame_index, const common::VideoFrameExtensionList* extra_extensions) {
  common::VideoFrame frame;
  frame.timestamp_ms = timestamp_ms;
  frame.frame_index = frame_index;
  frame.image = image;
  if (extra_extensions != nullptr) {
    frame.extensions = *extra_extensions;
  }
  if (!display_id.empty()) {
    auto disp_ext = std::make_unique<common::VideoFrameExtensionDisplayInfo>();
    disp_ext->display_id = std::string(display_id);
    frame.extensions.Set(std::move(disp_ext));
  }
  return SubmitDesktopFrame(frame);
}

common::Result PICOConnectExternal::SubmitDesktopFrames(
    std::span<const common::VideoFrame> frames) {
  if (frames.empty()) {
    return common::errors::pico_connect::kInvalidParam.ToResult();
  }
  ps_rpc::SubmitVideoFramesEvent ev;
  for (const auto& frame : frames) {
    common::cvt::ToProto(frame, ev.add_video_frames());
  }
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SendMouseCursorStyle(MouseCursorStyle style) {
  ps_rpc::pico_connect::MouseCursorStyleEvent ev;
  ev.set_style(ToProtoCursorStyle(style));
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SendClipboardUpdate(std::string_view mime_type,
                                                        std::string_view text,
                                                        std::span<const std::byte> data,
                                                        int32_t index) {
  ps_rpc::pico_connect::ClipboardUpdateEvent ev;
  ev.set_index(index);
  ev.set_mime_type(std::string(mime_type));
  ev.set_text(std::string(text));
  if (!data.empty()) {
    ev.set_data(reinterpret_cast<const char*>(data.data()), data.size());
  }
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SendClipboardUpdate(std::string_view mime_type,
                                                        std::string_view text,
                                                        std::span<const uint8_t> data,
                                                        int32_t index) {
  return SendClipboardUpdate(mime_type, text, std::as_bytes(data), index);
}

common::Result PICOConnectExternal::SendPchRequest(uint64_t cursor_screen_object_id, float mouse_x,
                                                   float mouse_y, bool active) {
  ps_rpc::pico_connect::PCHRequestEvent ev;
  ev.set_cursor_screen_object_id(cursor_screen_object_id);
  ev.set_mouse_position_x(mouse_x);
  ev.set_mouse_position_y(mouse_y);
  ev.set_active(active);
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SendPchActive(bool active, bool show_cursor) {
  ps_rpc::pico_connect::PCHActiveEvent ev;
  ev.set_active(active);
  ev.set_show_cursor(show_cursor);
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::InitializeAppInfo(
    const ps_rpc::pico_connect::PICOConnectAppInfo& app_info, std::string_view config_json) {
  ps_rpc::pico_connect::InitializePICOConnectInfoEvent ev;
  *ev.mutable_app_info() = app_info;
  ev.set_config_json_string(std::string(config_json));
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::SetConnectConfig(std::string_view config_json) {
  ps_rpc::pico_connect::ChangeConfigEvent ev;
  ev.set_contents(std::string(config_json));
  return SendProtoEvent(ev);
}

common::Result PICOConnectExternal::RespondWirelessConfirm(
    const common::DeviceInfo& hmd_device_info, const common::DeviceInfo& external_device_info,
    common::ConnectionType connection_type, bool accept, std::string_view config_json,
    const common::Result& reject_reason) {
  ps_rpc::pico_connect::ConnectToExternalDeviceResponse resp;
  common::cvt::ToProto(accept ? common::Result::Ok() : reject_reason, resp.mutable_result());
  common::cvt::ToProto(hmd_device_info, resp.mutable_hmd_device_info());
  common::cvt::ToProto(external_device_info, resp.mutable_external_device_info());
  resp.set_connection_type(common::cvt::ToProto(connection_type));
  resp.set_state_type(accept ? ps_rpc::pico_connect::kPICOConnectStateConnected
                             : ps_rpc::pico_connect::kPICOConnectStateIdle);
  if (!config_json.empty()) {
    resp.set_config_json_str(std::string(config_json));
  }
  return SendProtoEvent(resp);
}

common::Result PICOConnectExternal::DisconnectPeerDevice(
    const common::DeviceInfo& hmd_device_info, const common::DeviceInfo& external_device_info,
    common::ConnectionType connection_type, const common::Result& reason) {
  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest req;
  common::cvt::ToProto(hmd_device_info, req.mutable_hmd_device_info());
  common::cvt::ToProto(external_device_info, req.mutable_external_device_info());
  req.set_connection_type(common::cvt::ToProto(connection_type));
  common::cvt::ToProto(reason, req.mutable_reason());
  return SendProtoEvent(req);
}

common::Result PICOConnectExternal::StartDesktopStreaming(
    std::string_view request_id, std::span<const DesktopDisplayStreamParam> params) {
  if (params.empty()) {
    return common::errors::pico_connect::kInvalidParam.ToResult();
  }
  ps_rpc::pico_connect::StartDisplayStreamingRequest req;
  req.set_request_id(request_id.empty() ? protocol::GenerateRandomId(kClientIdLength)
                                        : std::string(request_id));
  for (const auto& p : params) {
    auto* dst = req.add_streaming_params();
    dst->set_display_id(p.display_id);
    if (p.width > 0.0F || p.height > 0.0F) {
      auto* res = dst->mutable_resolution();
      res->set_width(p.width);
      res->set_height(p.height);
      res->set_scale(p.scale);
    }
    dst->set_frame_rate(p.frame_rate);
    dst->set_bitrate_kbps(p.bitrate_kbps);
    dst->set_rotation_clockwise_degree(p.rotation_clockwise_degree);
  }
  return SendProtoEvent(req);
}

common::Result PICOConnectExternal::StopDesktopStreaming(
    std::string_view request_id, bool stop_all, std::span<const std::string> display_ids) {
  ps_rpc::pico_connect::StopDisplayStreamingRequest req;
  req.set_request_id(request_id.empty() ? protocol::GenerateRandomId(kClientIdLength)
                                        : std::string(request_id));
  req.set_stop_all_flag(stop_all);
  for (const auto& id : display_ids) {
    req.add_display_ids(id);
  }
  return SendProtoEvent(req);
}

common::Result PICOConnectExternal::ApplyRemoteConfig(const RemoteConfigUpdate& update) {
  if (update.user_id.has_value()) {
    ps_rpc::pico_connect::RemoteConfigUserIdUpdateRequest req;
    req.set_user_id(*update.user_id);
    const common::Result res = SendProtoEvent(req);
    if (!res.ok()) {
      return res;
    }
  }
  if (update.device_id.has_value()) {
    ps_rpc::pico_connect::RemoteConfigDeviceIdUpdateRequest req;
    req.set_device_id(*update.device_id);
    const common::Result res = SendProtoEvent(req);
    if (!res.ok()) {
      return res;
    }
  }
  if (update.publish_version.has_value()) {
    ps_rpc::pico_connect::RemoteConfigPublishVersionUpdateRequest req;
    req.set_publish_version(*update.publish_version);
    const common::Result res = SendProtoEvent(req);
    if (!res.ok()) {
      return res;
    }
  }
  if (update.trigger_refresh) {
    ps_rpc::pico_connect::RemoteConfigUpdateRequest req;
    return SendProtoEvent(req);
  }
  return common::Result::Ok();
}

bool PICOConnectExternal::TryDispatchFastPath(const std::shared_ptr<SharedState>& state,
                                              const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  if (type == "MotionEvent") {
    ps_rpc::pico_connect::MotionEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    MotionEventData data{
        .timestamp_ms = proto.timestamp_ms(),
        .display_id = proto.display_id(),
        .device_id = proto.device_id(),
        .action_event = proto.action_event(),
        .normalized_x = proto.normalized_x(),
        .normalized_y = proto.normalized_y(),
        .axis_type = proto.axis_type(),
        .axis_value = proto.axis_value(),
    };
    std::function<void(const MotionEventData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_motion_event;
    }
    if (cb) {
      cb(data);
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  if (type == "MultiMotionEvent") {
    ps_rpc::pico_connect::MultiMotionEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    if (proto.pointers_size() <= 0 ||
        proto.action_masked() == ps_rpc::pico_connect::kMultiMotionActionUndef) {
      return true;
    }
    int idx = proto.action_index();
    if (idx < 0 || idx >= proto.pointers_size()) {
      idx = 0;
    }
    const auto& ptr = proto.pointers(idx);
    MotionEventData data{
        .timestamp_ms = proto.timestamp_ms(),
        .display_id = proto.display_id(),
        .device_id = ptr.pointer_id(),
        .action_event = static_cast<int32_t>(proto.action_masked()),
        .normalized_x = ptr.x_norm(),
        .normalized_y = ptr.y_norm(),
        .axis_type = 0,
        .axis_value = proto.has_buttons() ? proto.buttons() : 0,
    };
    std::function<void(const MotionEventData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_motion_event;
    }
    if (cb) {
      cb(data);
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  if (type == "MultipleTouchEvent") {
    ps_rpc::pico_connect::MultipleTouchEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    if (proto.events_size() <= 0) {
      return true;
    }
    std::function<void(const MotionEventData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_motion_event;
    }
    if (!cb) {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
      return true;
    }
    for (const auto& te : proto.events()) {
      if (te.event_type() == ps_rpc::pico_connect::kTouchEventTypeUndef) {
        continue;
      }
      MotionEventData data{
          .timestamp_ms = static_cast<int64_t>(te.timestamp()),
          .display_id = proto.display_id(),
          .device_id = 0,
          .action_event = static_cast<int32_t>(te.event_type()),
          .normalized_x = te.pos_x(),
          .normalized_y = te.pos_y(),
          .axis_type = 0,
          .axis_value = 0,
      };
      cb(data);
    }
    return true;
  }

  if (type == "XRShellInputButtonEvent") {
    ps_rpc::pico_connect::XRShellInputButtonEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    XrShellInputButtonData data{
        .timestamp_ms = proto.timestamp_ms(),
        .source_type = proto.source_type(),
        .button_id = proto.button_id(),
        .active = proto.active(),
    };
    std::function<void(const XrShellInputButtonData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_xr_shell_input_button;
    }
    if (cb) {
      cb(data);
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  if (type == "InputDeviceEvent") {
    ps_rpc::pico_connect::InputDeviceEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    const common::InputDeviceEvent model = common::cvt::FromProto(proto);
    std::function<void(const common::InputDeviceEvent&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_input_device_event;
    }
    if (cb) {
      cb(model);
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  if (type == "ControllerButtonEvent") {
    ps_rpc::ControllerButtonEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    const common::ControllerButton model = common::cvt::FromProto(proto);
    std::function<void(const common::ControllerButton&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_controller_button_event;
    }
    if (cb) {
      cb(model);
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  if (type == "PCHEnableEvent") {
    ps_rpc::pico_connect::PCHEnableEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    std::function<void(bool)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_pch_enable_event;
    }
    if (cb) cb(proto.enable());
    return true;
  }

  if (type == "PCHActiveEvent") {
    ps_rpc::pico_connect::PCHActiveEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    const PchActiveData data{
        .active = proto.active(),
        .show_cursor = proto.show_cursor(),
    };
    std::function<void(const PchActiveData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_pch_active_event;
    }
    if (cb) cb(data);
    return true;
  }

  if (type == "ClipboardUpdateEvent") {
    ps_rpc::pico_connect::ClipboardUpdateEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    ClipboardData data;
    data.index = proto.index();
    data.mime_type = proto.mime_type();
    data.text = proto.text();
    if (!proto.data().empty()) {
      data.data.resize(proto.data().size());
      std::memcpy(data.data.data(), proto.data().data(), proto.data().size());
    }
    std::function<void(const ClipboardData&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_clipboard_update;
    }
    if (cb) cb(data);
    return true;
  }

  if (type == "UsbFaultEvent") {
    ps_rpc::pico_connect::UsbFaultEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    std::function<void(std::string_view)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_usb_fault_event;
    }
    if (cb) cb(proto.payload());
    return true;
  }

  if (type == "ToggleVirtualKeyboardEvent") {
    ps_rpc::pico_connect::ToggleVirtualKeyboardEvent proto;
    if (!proto.ParseFromString(event.contents())) {
      OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse fast-path event '{}'", type);
      return true;
    }
    std::function<void(int32_t)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return true;
      cb = state->callbacks.on_toggle_virtual_keyboard;
    }
    if (cb) {
      cb(proto.state());
    } else {
      OPENPICO_LOG_WARN("PICOConnectExternal: dropped '{}' (no callback registered)", type);
    }
    return true;
  }

  return false;
}

void PICOConnectExternal::MaybeDispatchPeerLifecycle(const std::shared_ptr<SharedState>& state,
                                                     const ps_rpc::EventMessage& event,
                                                     const google::protobuf::Message& msg) {
  const std::string_view type = event.event_type();

  if (type == "UpdateDeviceStateEvent") {
    const auto* ev = dynamic_cast<const ps_rpc::pico_connect::UpdateDeviceStateEvent*>(&msg);
    if (ev == nullptr) {
      return;
    }
    PeerDeviceState peer;
    peer.hmd_device_info = common::cvt::FromProto(ev->hmd_device_info());
    peer.external_device_info = common::cvt::FromProto(ev->external_device_info());
    peer.connection_type = common::cvt::FromProto(ev->connection_type());
    peer.state = FromProtoState(ev->state_type());
    peer.config_json = ev->config_json_string();

    std::function<void(const PeerDeviceState&)> conn_cb;
    std::function<void(const common::DeviceInfo&, const common::Result&)> disc_cb;
    bool notify_connected = false;
    bool notify_disconnected = false;
    common::DeviceInfo disc_hmd = peer.hmd_device_info;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return;
      if (peer.state == PeerConnectionState::kConnected) {
        state->active_peer_hmd = peer.hmd_device_info;
        conn_cb = state->callbacks.on_peer_connected;
        notify_connected = true;
      } else if (peer.state == PeerConnectionState::kIdle && state->active_peer_hmd.has_value()) {
        if (disc_hmd.device_id.empty()) {
          disc_hmd = *state->active_peer_hmd;
        }
        state->active_peer_hmd.reset();
        disc_cb = state->callbacks.on_peer_disconnected;
        notify_disconnected = true;
      }
    }
    if (notify_connected && conn_cb) {
      conn_cb(peer);
    }
    if (notify_disconnected && disc_cb) {
      disc_cb(disc_hmd, common::Result::Ok());
    }
    return;
  }

  if (type == "DisconnectFromPeerDeviceRequest") {
    const auto* req =
        dynamic_cast<const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest*>(&msg);
    if (req == nullptr) {
      return;
    }
    common::DeviceInfo hmd = common::cvt::FromProto(req->hmd_device_info());
    const common::Result reason =
        req->has_reason() ? common::cvt::FromProto(req->reason()) : common::Result::Ok();
    std::function<void(const common::DeviceInfo&, const common::Result&)> disc_cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return;
      if (hmd.device_id.empty() && state->active_peer_hmd.has_value()) {
        hmd = *state->active_peer_hmd;
      }
      state->active_peer_hmd.reset();
      disc_cb = state->callbacks.on_peer_disconnected;
    }
    if (disc_cb) {
      disc_cb(hmd, reason);
    }
    return;
  }

  if (type == "ConnectToExternalDeviceRequest") {
    const auto* req =
        dynamic_cast<const ps_rpc::pico_connect::ConnectToExternalDeviceRequest*>(&msg);
    if (req == nullptr) {
      return;
    }
    WirelessConfirmRequest confirm;
    confirm.hmd_device_info = common::cvt::FromProto(req->hmd_device_info());
    confirm.external_device_info = common::cvt::FromProto(req->external_device_info());
    confirm.connection_type = common::cvt::FromProto(req->connection_type());
    confirm.local_address = req->local_address();
    confirm.peer_address = req->peer_address();
    confirm.is_only_km_reverse_control = req->is_only_km_reverse_control();
    confirm.app_info = req->app_info();

    std::function<void(const WirelessConfirmRequest&)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return;
      cb = state->callbacks.on_wireless_confirm_request;
    }
    if (cb) {
      cb(confirm);
    }
    return;
  }

  if (type == "RemoteConfigChangedEvent") {
    const auto* ev = dynamic_cast<const ps_rpc::pico_connect::RemoteConfigChangedEvent*>(&msg);
    if (ev == nullptr) {
      return;
    }
    std::function<void(std::string_view)> cb;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->destroyed) return;
      cb = state->callbacks.on_remote_config_changed;
    }
    if (cb) {
      cb(ev->file_path());
    }
  }
}

void PICOConnectExternal::HandleIncomingEvent(const std::shared_ptr<SharedState>& state,
                                              const ps_rpc::EventMessage& event) {
  if (TryDispatchFastPath(state, event)) {
    return;
  }

  auto msg = CreateProtobufMessage(event.event_type());
  if (!msg) {
    OPENPICO_LOG_WARN("PICOConnectExternal: unknown inbound event_type '{}'", event.event_type());
    return;
  }
  if (!msg->ParseFromString(event.contents())) {
    OPENPICO_LOG_WARN("PICOConnectExternal: failed to parse inbound event '{}'",
                      event.event_type());
    return;
  }

  MaybeDispatchPeerLifecycle(state, event, *msg);

  auto json_res = ProtoToJson(*msg);
  if (!json_res) {
    OPENPICO_LOG_WARN("PICOConnectExternal: ProtoToJson failed for inbound event '{}'",
                      event.event_type());
    return;
  }

  std::function<void(std::string_view, std::string_view)> json_cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->destroyed) {
      return;
    }
    json_cb = state->callbacks.on_json_event;
  }
  if (json_cb) {
    json_cb(event.event_type(), *json_res);
  }
}

}  // namespace openpico::client
