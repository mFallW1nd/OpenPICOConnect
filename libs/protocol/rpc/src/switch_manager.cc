#include "openpico/protocol/switch_manager.h"

#include <cstring>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "ps_rpc/common.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::protocol {

namespace {

std::vector<std::byte> StringToBytes(const std::string& text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

bool ParseDynamicCommandName(std::string_view raw_json, std::string* out_command,
                             nlohmann::json* out_json = nullptr) {
  auto parsed = nlohmann::json::parse(raw_json.begin(), raw_json.end(), nullptr,
                                      /*allow_exceptions=*/false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  auto it = parsed.find("command");
  if (it == parsed.end() || !it->is_string()) {
    return false;
  }
  if (out_command != nullptr) {
    *out_command = it->get<std::string>();
  }
  if (out_json != nullptr) {
    *out_json = std::move(parsed);
  }
  return true;
}

std::string MakeUnsupportedPlatformReply(std::string_view command_name) {
  nlohmann::json reply = {
      {"command", std::string(command_name)},
      {"result", "unsupported platform"},
  };
  return reply.dump();
}

}  // namespace

SwitchConnectionManager::SwitchConnectionManager(std::string switch_type)
    : switch_type_(switch_type),
      state_(std::make_shared<SharedState>(std::move(switch_type))) {}

SwitchConnectionManager::~SwitchConnectionManager() {
  ClearLocalChannels();
  std::vector<std::shared_ptr<RpcEndpoint>> client_rpcs;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->primary_client && state_->primary_client->rpc) {
      client_rpcs.push_back(state_->primary_client->rpc);
    }
    if (state_->driver_client && state_->driver_client->rpc) {
      client_rpcs.push_back(state_->driver_client->rpc);
    }
    state_->primary_client.reset();
    state_->driver_client.reset();
    state_->peers.clear();
  }
  for (auto& rpc : client_rpcs) {
    rpc->UnregisterNotifyHandler(streaming_client_cmd::kProcessNotifyEvent);
    rpc->UnregisterRequestHandler(streaming_client_cmd::kProcessClientRequestToServer);
  }
}

bool SwitchConnectionManager::IsPrimaryRole(ClientRole role) noexcept {
  return role == ClientRole::kPicoConnectExternal || role == ClientRole::kStreamingControl;
}

std::string_view SwitchConnectionManager::OpenXrWrapperNameForSwitch(
    std::string_view switch_type) noexcept {
  if (switch_type == switch_types::kPicoConnect) {
    return switch_types::kOpenXrPicoConnectRequest;
  }
  if (switch_type == switch_types::kPdc) {
    return switch_types::kOpenXrPdcRequest;
  }
  return {};
}

common::Result SwitchConnectionManager::AddPeerConnection(
    const std::string& peer_id, std::shared_ptr<RpcEndpoint> control_rpc,
    std::shared_ptr<ChannelMultiplexer> mux) {
  if (peer_id.empty() || !control_rpc || !mux) {
    return common::errors::service::kInvalidParam.ToResult();
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->peers.contains(peer_id)) {
    return common::errors::service::kConnectionExisted.ToResult();
  }
  PeerEntry entry;
  entry.peer_id = peer_id;
  entry.control_rpc = std::move(control_rpc);
  entry.mux = std::move(mux);
  state_->peers.emplace(peer_id, std::move(entry));
  if (state_->active_peer_id.empty()) {
    state_->active_peer_id = peer_id;
  }
  return common::Result::Ok();
}

void SwitchConnectionManager::RemovePeerConnection(const std::string& peer_id) {
  std::shared_ptr<ChannelMultiplexer> mux;
  uint8_t local_ch = kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->peers.find(peer_id);
    if (it == state_->peers.end()) {
      return;
    }
    mux = it->second.mux;
    local_ch = it->second.local_channel_id;
    state_->peers.erase(it);
    if (state_->active_peer_id == peer_id) {
      state_->active_peer_id = state_->peers.empty() ? std::string{} : state_->peers.begin()->first;
    }
  }
  if (mux && IsDynamicChannelId(local_ch)) {
    (void)mux->ReleaseChannel(local_ch);
  }
}

common::Result SwitchConnectionManager::SetActivePeer(const std::string& peer_id) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (!state_->peers.contains(peer_id)) {
    return common::errors::service::kConnectionNotExisted.ToResult();
  }
  state_->active_peer_id = peer_id;
  return common::Result::Ok();
}

std::string SwitchConnectionManager::ActivePeerId() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->active_peer_id;
}

void SwitchConnectionManager::AllocateLocalChannel(const std::string& peer_id,
                                                   AllocateResultCallback cb,
                                                   std::chrono::milliseconds timeout) {
  std::shared_ptr<RpcEndpoint> control_rpc;
  std::shared_ptr<ChannelMultiplexer> mux;
  common::Result early_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->peers.find(peer_id);
    if (it == state_->peers.end()) {
      early_err = common::errors::service::kConnectionNotExisted.ToResult();
    } else if (IsDynamicChannelId(it->second.local_channel_id)) {
      early_err = common::errors::service::kLocalChannelExisted.ToResult();
    } else {
      control_rpc = it->second.control_rpc;
      mux = it->second.mux;
    }
  }
  if (!early_err.ok()) {
    if (cb) {
      cb(peer_id, early_err);
    }
    return;
  }

  std::weak_ptr<SharedState> weak_state = state_;
  auto alloc = mux->AllocateChannel(
      [weak_state, peer_id](uint8_t channel_id, std::vector<std::byte> payload) {
        SwitchConnectionManager::HandleIncomingSwitchPayload(
            weak_state, peer_id, channel_id, std::move(payload));
      });
  if (!alloc) {
    if (cb) {
      cb(peer_id, alloc.error());
    }
    return;
  }
  const uint8_t local_ch = *alloc;

  common::Result commit_err = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->peers.find(peer_id);
    if (it == state_->peers.end()) {
      commit_err = common::errors::service::kConnectionNotExisted.ToResult();
    } else if (IsDynamicChannelId(it->second.local_channel_id)) {
      // Another concurrent AllocateLocalChannel won the race; release duplicate outside lock.
      commit_err = common::errors::service::kLocalChannelExisted.ToResult();
    } else {
      it->second.local_channel_id = local_ch;
      it->second.local_allocated = false;
    }
  }
  if (!commit_err.ok()) {
    (void)mux->ReleaseChannel(local_ch);
    if (cb) {
      cb(peer_id, commit_err);
    }
    return;
  }

  ps_rpc::AllocateSwitchChannelEvent alloc_proto;
  alloc_proto.set_switch_type(state_->switch_type);
  alloc_proto.set_channel_id(static_cast<int32_t>(local_ch));
  auto req_event = MakeEventMessage(alloc_proto);
  if (!req_event) {
    bool should_release = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      auto it = state_->peers.find(peer_id);
      if (it != state_->peers.end() && it->second.local_channel_id == local_ch &&
          !it->second.local_allocated) {
        it->second.local_channel_id = kInvalidChannelId;
        should_release = true;
      }
    }
    if (should_release) {
      (void)mux->ReleaseChannel(local_ch);
    }
    if (cb) {
      cb(peer_id, req_event.error());
    }
    return;
  }

  control_rpc->SendRequest(
      streaming_server_cmd::kProcessServiceRequest, *req_event, timeout,
      [weak_state, peer_id, local_ch, mux, cb = std::move(cb)](
          RpcError err, std::span<const std::byte> resp_body) {
        common::Result final_result = common::Result::Ok();
        if (err != RpcError::kOk) {
          final_result = common::errors::service::kRpcError.ToResult();
        } else {
          ps_rpc::EventMessage resp_event;
          if (resp_body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
              !resp_event.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
            final_result = common::errors::service::kInvalidRpcMsg.ToResult();
          } else {
            ps_rpc::Result proto_res;
            if (!proto_res.ParseFromString(resp_event.contents())) {
              final_result = common::errors::service::kInvalidRpcMsg.ToResult();
            } else {
              final_result = common::cvt::FromProto(proto_res);
            }
          }
        }

        auto state = weak_state.lock();
        if (!state) {
          // SwitchConnectionManager was destroyed; ClearLocalChannels already released local_ch.
          if (cb) {
            cb(peer_id, final_result);
          }
          return;
        }

        PeerPreparedCallback prepared_cb;
        std::optional<SwitchPeerChannelState> prepared_snapshot;

        if (final_result.ok()) {
          std::lock_guard<std::mutex> lock(state->mutex);
          auto it = state->peers.find(peer_id);
          if (it != state->peers.end() && it->second.local_channel_id == local_ch &&
              !it->second.local_allocated) {
            it->second.local_allocated = true;
            if (it->second.remote_allocated && !it->second.prepared_notified) {
              it->second.prepared_notified = true;
              prepared_cb = state->peer_prepared_callback;
              prepared_snapshot = SwitchPeerChannelState{
                  .peer_id = it->second.peer_id,
                  .local_channel_id = it->second.local_channel_id,
                  .remote_channel_id = it->second.remote_channel_id,
                  .local_allocated = it->second.local_allocated,
                  .remote_allocated = it->second.remote_allocated,
              };
            }
          }
        } else {
          bool should_release = false;
          {
            std::lock_guard<std::mutex> lock(state->mutex);
            auto it = state->peers.find(peer_id);
            if (it != state->peers.end() && it->second.local_channel_id == local_ch &&
                !it->second.local_allocated) {
              it->second.local_channel_id = kInvalidChannelId;
              it->second.local_allocated = false;
              it->second.prepared_notified = false;
              should_release = true;
            }
          }
          if (should_release) {
            (void)mux->ReleaseChannel(local_ch);
          }
        }

        if (cb) {
          cb(peer_id, final_result);
        }
        if (prepared_cb && prepared_snapshot) {
          prepared_cb(*prepared_snapshot);
        }
      });
}

void SwitchConnectionManager::ReleaseLocalChannel(const std::string& peer_id) {
  std::shared_ptr<RpcEndpoint> control_rpc;
  std::shared_ptr<ChannelMultiplexer> mux;
  uint8_t local_ch = kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->peers.find(peer_id);
    if (it == state_->peers.end() || !IsDynamicChannelId(it->second.local_channel_id)) {
      return;
    }
    control_rpc = it->second.control_rpc;
    mux = it->second.mux;
    local_ch = it->second.local_channel_id;
    it->second.local_channel_id = kInvalidChannelId;
    it->second.local_allocated = false;
    it->second.prepared_notified = false;
  }

  if (control_rpc && control_rpc->IsRunning()) {
    ps_rpc::ReleaseSwitchChannelEvent rel_proto;
    rel_proto.set_switch_type(state_->switch_type);
    rel_proto.set_channel_id(static_cast<int32_t>(local_ch));
    if (auto req_event = MakeEventMessage(rel_proto)) {
      control_rpc->SendRequest(streaming_server_cmd::kProcessServiceRequest, *req_event,
                               rpc_timeouts::kProcessServiceRequest, nullptr);
    }
  }
  if (mux) {
    (void)mux->ReleaseChannel(local_ch);
  }
}

void SwitchConnectionManager::ClearLocalChannels() {
  std::vector<std::string> peer_ids;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    peer_ids.reserve(state_->peers.size());
    for (const auto& [peer_id, entry] : state_->peers) {
      if (IsDynamicChannelId(entry.local_channel_id)) {
        peer_ids.push_back(peer_id);
      }
    }
  }
  for (const auto& peer_id : peer_ids) {
    ReleaseLocalChannel(peer_id);
  }
}

void SwitchConnectionManager::ReplyWithResultEvent(const RpcReplyFn& reply,
                                                   const common::Result& res) {
  if (!reply) {
    return;
  }
  ps_rpc::Result proto_res;
  common::cvt::ToProto(res, &proto_res);
  // Upstream ProcessAllocateSwitchChannelReq (0x1000723fc) & ProcessReleaseSwitchChannelReq
  // (0x100073130) reply with EventMessage { event_type: "", contents: Result.SerializeAsString() }.
  std::string res_wire;
  if (!proto_res.SerializeToString(&res_wire)) {
    reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    return;
  }
  ps_rpc::EventMessage ev;
  ev.set_contents(std::move(res_wire));
  std::string wire;
  if (!ev.SerializeToString(&wire)) {
    reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    return;
  }
  reply(0, StringToBytes(wire));
}

bool SwitchConnectionManager::HandleChannel0ServiceRequest(const std::string& peer_id,
                                                           const ps_rpc::EventMessage& req_event,
                                                           RpcReplyFn reply) {
  const std::string_view ev_type = req_event.event_type();

  if (ev_type == switch_types::kEventAllocateSwitchChannel) {
    ps_rpc::AllocateSwitchChannelEvent req;
    if (!req.ParseFromString(req_event.contents())) {
      ReplyWithResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
      return true;
    }
    if (req.switch_type() != state_->switch_type) {
      return false;
    }
    PeerPreparedCallback prepared_cb;
    std::optional<SwitchPeerChannelState> prepared_snapshot;
    const auto res = HandleRemoteAllocateSwitchChannelInternal(peer_id, req, &prepared_cb,
                                                               &prepared_snapshot);
    // Reply on ch=0 BEFORE firing peer_prepared_callback so the peer finishes
    // HandleResponseAllocateChannel prior to receiving ResetConnectPermissionEvent on ch=S.
    ReplyWithResultEvent(reply, res);
    if (prepared_cb && prepared_snapshot) {
      prepared_cb(*prepared_snapshot);
    }
    return true;
  }

  if (ev_type == switch_types::kEventReleaseSwitchChannel) {
    ps_rpc::ReleaseSwitchChannelEvent req;
    if (!req.ParseFromString(req_event.contents())) {
      ReplyWithResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
      return true;
    }
    if (req.switch_type() != state_->switch_type) {
      return false;
    }
    const auto res = HandleRemoteReleaseSwitchChannel(peer_id, req);
    ReplyWithResultEvent(reply, res);
    return true;
  }

  const std::string_view wrapper_name = OpenXrWrapperNameForSwitch(state_->switch_type);
  if (!wrapper_name.empty() && ev_type == wrapper_name) {
    auto inner = UnwrapOpenXrSyncRequest(req_event, wrapper_name);
    if (!inner) {
      if (reply) {
        reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
      }
      return true;
    }
    OpenXrPeerRequestHandler handler;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      handler = state_->openxr_peer_request_handler;
    }
    if (!handler) {
      ReplyWithResultEvent(reply, common::errors::service::kNotSupported.ToResult());
      return true;
    }
    handler(peer_id, *inner,
            [reply = std::move(reply), wrapper_name = std::string(wrapper_name)](
                int32_t err, ps_rpc::EventMessage inner_resp) {
              if (!reply) {
                return;
              }
              if (err != 0) {
                reply(err, {});
                return;
              }
              auto wrapped = WrapOpenXrSyncRequest(wrapper_name, inner_resp);
              if (!wrapped) {
                reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
                return;
              }
              std::string wire;
              if (!wrapped->SerializeToString(&wire)) {
                reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
                return;
              }
              reply(0, StringToBytes(wire));
            });
    return true;
  }

  return false;
}

common::Result SwitchConnectionManager::HandleRemoteAllocateSwitchChannelInternal(
    const std::string& peer_id, const ps_rpc::AllocateSwitchChannelEvent& req,
    PeerPreparedCallback* out_prepared_cb,
    std::optional<SwitchPeerChannelState>* out_prepared_snapshot) {
  if (req.switch_type() != state_->switch_type) {
    return common::errors::service::kInvalidSwitchType.ToResult();
  }
  if (req.channel_id() < static_cast<int32_t>(kMinDynamicChannel) ||
      req.channel_id() > static_cast<int32_t>(kMaxDynamicChannel)) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }

  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->peers.find(peer_id);
  if (it == state_->peers.end()) {
    return common::errors::service::kConnectionNotExisted.ToResult();
  }
  it->second.remote_channel_id = static_cast<uint8_t>(req.channel_id());
  it->second.remote_allocated = true;
  if (it->second.local_allocated && !it->second.prepared_notified) {
    it->second.prepared_notified = true;
    if (out_prepared_cb != nullptr) {
      *out_prepared_cb = state_->peer_prepared_callback;
    }
    if (out_prepared_snapshot != nullptr) {
      *out_prepared_snapshot = SwitchPeerChannelState{
          .peer_id = it->second.peer_id,
          .local_channel_id = it->second.local_channel_id,
          .remote_channel_id = it->second.remote_channel_id,
          .local_allocated = it->second.local_allocated,
          .remote_allocated = it->second.remote_allocated,
      };
    }
  }
  return common::Result::Ok();
}

common::Result SwitchConnectionManager::HandleRemoteAllocateSwitchChannel(
    const std::string& peer_id, const ps_rpc::AllocateSwitchChannelEvent& req) {
  PeerPreparedCallback prepared_cb;
  std::optional<SwitchPeerChannelState> prepared_snapshot;
  const auto res = HandleRemoteAllocateSwitchChannelInternal(peer_id, req, &prepared_cb,
                                                             &prepared_snapshot);
  if (prepared_cb && prepared_snapshot) {
    prepared_cb(*prepared_snapshot);
  }
  return res;
}

common::Result SwitchConnectionManager::HandleRemoteReleaseSwitchChannel(
    const std::string& peer_id, const ps_rpc::ReleaseSwitchChannelEvent& req) {
  if (req.switch_type() != state_->switch_type) {
    return common::errors::service::kInvalidSwitchType.ToResult();
  }
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->peers.find(peer_id);
  if (it == state_->peers.end()) {
    return common::errors::service::kConnectionNotExisted.ToResult();
  }
  if (!it->second.remote_allocated ||
      static_cast<int32_t>(it->second.remote_channel_id) != req.channel_id()) {
    return common::errors::service::kInvalidChannelId.ToResult();
  }
  it->second.remote_channel_id = kInvalidChannelId;
  it->second.remote_allocated = false;
  it->second.prepared_notified = false;
  return common::Result::Ok();
}

std::optional<SwitchPeerChannelState> SwitchConnectionManager::GetPeerState(
    const std::string& peer_id) const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->peers.find(peer_id);
  if (it == state_->peers.end()) {
    return std::nullopt;
  }
  return SwitchPeerChannelState{
      .peer_id = it->second.peer_id,
      .local_channel_id = it->second.local_channel_id,
      .remote_channel_id = it->second.remote_channel_id,
      .local_allocated = it->second.local_allocated,
      .remote_allocated = it->second.remote_allocated,
  };
}

std::vector<SwitchPeerChannelState> SwitchConnectionManager::PreparedPeers() const {
  std::vector<SwitchPeerChannelState> out;
  std::lock_guard<std::mutex> lock(state_->mutex);
  for (const auto& [peer_id, entry] : state_->peers) {
    SwitchPeerChannelState snap{
        .peer_id = peer_id,
        .local_channel_id = entry.local_channel_id,
        .remote_channel_id = entry.remote_channel_id,
        .local_allocated = entry.local_allocated,
        .remote_allocated = entry.remote_allocated,
    };
    if (snap.IsPrepared()) {
      out.push_back(std::move(snap));
    }
  }
  return out;
}

common::Result SwitchConnectionManager::SendEventToPeerInternal(
    const std::shared_ptr<SharedState>& state, const std::string& peer_id,
    const ps_rpc::EventMessage& event) {
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    return common::errors::pico_connect::kInvalidEventType.ToResult();
  }
  std::shared_ptr<ChannelMultiplexer> mux;
  uint8_t remote_ch = kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->peers.find(peer_id);
    if (it == state->peers.end()) {
      return common::errors::service::kConnectionNotExisted.ToResult();
    }
    if (!it->second.remote_allocated || !IsDynamicChannelId(it->second.remote_channel_id)) {
      return common::errors::service::kInvalidChannelId.ToResult();
    }
    mux = it->second.mux;
    remote_ch = it->second.remote_channel_id;
  }

  // WP-4 §4.1: Switch channel carries BARE serialized ps_rpc::EventMessage
  // (ZERO ps_rpc::Rpc header bytes!).
  std::string bare_wire;
  if (!event.SerializeToString(&bare_wire)) {
    return common::errors::pico_connect::kProtobufError.ToResult();
  }
  if (!mux->SendOnChannel(remote_ch, StringToBytes(bare_wire))) {
    return common::errors::service::kTransportError.ToResult();
  }
  return common::Result::Ok();
}

common::Result SwitchConnectionManager::SendEventToPeer(const std::string& peer_id,
                                                        const ps_rpc::EventMessage& event) {
  return SendEventToPeerInternal(state_, peer_id, event);
}

common::Result SwitchConnectionManager::SendProtoToPeer(const std::string& peer_id,
                                                        const google::protobuf::Message& msg) {
  auto event = MakeEventMessage(msg);
  if (!event) {
    return event.error();
  }
  return SendEventToPeer(peer_id, *event);
}

void SwitchConnectionManager::SendOpenXrSyncRequestToPeer(
    const std::string& peer_id, const ps_rpc::EventMessage& inner_event,
    std::chrono::milliseconds timeout,
    std::function<void(RpcError err, ps_rpc::EventMessage inner_resp)> cb) {
  const std::string_view wrapper_name = OpenXrWrapperNameForSwitch(state_->switch_type);
  if (wrapper_name.empty()) {
    if (cb) {
      cb(RpcError::kParseRequestFailed, {});
    }
    return;
  }
  auto outer = WrapOpenXrSyncRequest(wrapper_name, inner_event);
  if (!outer) {
    if (cb) {
      cb(RpcError::kParseRequestFailed, {});
    }
    return;
  }

  std::shared_ptr<RpcEndpoint> control_rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->peers.find(peer_id);
    if (it != state_->peers.end()) {
      control_rpc = it->second.control_rpc;
    }
  }
  if (!control_rpc) {
    if (cb) {
      cb(RpcError::kNotRunning, {});
    }
    return;
  }

  control_rpc->SendRequest(
      streaming_server_cmd::kProcessServiceRequest, *outer, timeout,
      [cb = std::move(cb), wrapper_name = std::string(wrapper_name)](
          RpcError err, std::span<const std::byte> resp_body) {
        if (!cb) {
          return;
        }
        if (err != RpcError::kOk) {
          cb(err, {});
          return;
        }
        ps_rpc::EventMessage resp_outer;
        if (resp_body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
            !resp_outer.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
          cb(RpcError::kParseResponseFailed, {});
          return;
        }
        // Unwrap if peer echoed OpenXR wrapper; otherwise accept direct EventMessage response.
        if (resp_outer.event_type() == wrapper_name) {
          auto unwrapped = UnwrapOpenXrSyncRequest(resp_outer, wrapper_name);
          if (!unwrapped) {
            cb(RpcError::kParseResponseFailed, {});
            return;
          }
          cb(RpcError::kOk, std::move(*unwrapped));
          return;
        }
        cb(RpcError::kOk, std::move(resp_outer));
      });
}

common::Result SwitchConnectionManager::RegisterLocalClient(SwitchLocalClient client) {
  if (client.client_id.empty() || !client.rpc) {
    return common::errors::service::kInvalidParam.ToResult();
  }
  if (SwitchTypeForRole(client.role) != state_->switch_type) {
    return common::errors::service::kInvalidClientType.ToResult();
  }

  std::shared_ptr<RpcEndpoint> replaced_rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const bool is_primary = IsPrimaryRole(client.role);
    auto& slot = is_primary ? state_->primary_client : state_->driver_client;
    if (slot.has_value() && slot->client_id != client.client_id) {
      if (is_primary) {
        // Upstream SwitchPicoConnectExternal::AddConnectClient (0x10007ed18):
        // refuse a second live primary client without evicting or deafening the active one.
        return common::errors::service::kClientExisted.ToResult();
      }
      replaced_rpc = slot->rpc;
    }
    slot = client;
  }

  if (replaced_rpc) {
    replaced_rpc->UnregisterNotifyHandler(streaming_client_cmd::kProcessNotifyEvent);
    replaced_rpc->UnregisterRequestHandler(streaming_client_cmd::kProcessClientRequestToServer);
  }

  std::weak_ptr<SharedState> weak_state = state_;
  const std::string cid = client.client_id;
  const ClientRole role = client.role;

  client.rpc->RegisterNotifyHandler(
      streaming_client_cmd::kProcessNotifyEvent,
      [weak_state, cid, role](uint16_t /*cmd_id*/, std::span<const std::byte> body) {
        SwitchConnectionManager::HandleIncomingLocalNotify(weak_state, cid, role, body);
      });

  if (IsOpenXrRole(role)) {
    client.rpc->RegisterRequestHandler(
        streaming_client_cmd::kProcessClientRequestToServer,
        [weak_state, cid, role](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                RpcReplyFn reply) {
          SwitchConnectionManager::HandleIncomingLocalSyncRequest(
              weak_state, cid, role, body, std::move(reply));
        });
  }

  return common::Result::Ok();
}

void SwitchConnectionManager::UnregisterLocalClient(const std::string& client_id) {
  std::shared_ptr<RpcEndpoint> removed_rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->primary_client && state_->primary_client->client_id == client_id) {
      removed_rpc = state_->primary_client->rpc;
      state_->primary_client.reset();
    } else if (state_->driver_client && state_->driver_client->client_id == client_id) {
      removed_rpc = state_->driver_client->rpc;
      state_->driver_client.reset();
    }
  }
  if (removed_rpc) {
    removed_rpc->UnregisterNotifyHandler(streaming_client_cmd::kProcessNotifyEvent);
    removed_rpc->UnregisterRequestHandler(streaming_client_cmd::kProcessClientRequestToServer);
  }
}

std::optional<ClientRole> SwitchConnectionManager::GetLocalClientRole(
    const std::string& client_id) const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->primary_client && state_->primary_client->client_id == client_id) {
    return state_->primary_client->role;
  }
  if (state_->driver_client && state_->driver_client->client_id == client_id) {
    return state_->driver_client->role;
  }
  return std::nullopt;
}

common::Result SwitchConnectionManager::SendEventToClientRpc(
    const std::shared_ptr<RpcEndpoint>& rpc, const ps_rpc::EventMessage& event) {
  if (!rpc) {
    return common::errors::service::kConnectClientNotExisted.ToResult();
  }
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    return common::errors::pico_connect::kInvalidEventType.ToResult();
  }
  const auto err = rpc->SendNotify(streaming_client_cmd::kProcessNotifyEvent, event);
  return err == RpcError::kOk ? common::Result::Ok()
                              : common::errors::service::kRpcError.ToResult();
}

common::Result SwitchConnectionManager::SendEventToLocalRole(ClientRole role,
                                                             const ps_rpc::EventMessage& event) {
  if (SwitchTypeForRole(role) != state_->switch_type) {
    return common::errors::service::kInvalidClientType.ToResult();
  }
  std::shared_ptr<RpcEndpoint> rpc;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto& slot = IsPrimaryRole(role) ? state_->primary_client : state_->driver_client;
    if (slot && slot->role == role) {
      rpc = slot->rpc;
    }
  }
  if (!rpc) {
    return IsPrimaryRole(role) ? common::errors::service::kConnectClientNotExisted.ToResult()
                               : common::errors::service::kDriverClientNotConnected.ToResult();
  }
  return SendEventToClientRpc(rpc, event);
}

common::Result SwitchConnectionManager::SendProtoToLocalRole(
    ClientRole role, const google::protobuf::Message& msg) {
  auto event = MakeEventMessage(msg);
  if (!event) {
    return event.error();
  }
  return SendEventToLocalRole(role, *event);
}

common::Result SwitchConnectionManager::SendPeerDisconnectingCommand() {
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  nlohmann::json payload = {{"command", std::string(dynamic_commands::kPcPeerDisconnecting)}};
  dyn.set_command(payload.dump());
  const ClientRole primary_role =
      (state_->switch_type == switch_types::kPdc) ? ClientRole::kStreamingControl
                                                  : ClientRole::kPicoConnectExternal;
  return SendProtoToLocalRole(primary_role, dyn);
}

void SwitchConnectionManager::SetPeerEventCallback(PeerEventCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->peer_event_callback = std::move(cb);
}

void SwitchConnectionManager::SetPeerPreparedCallback(PeerPreparedCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->peer_prepared_callback = std::move(cb);
}

void SwitchConnectionManager::SetLocalClientEventCallback(LocalClientEventCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->local_client_event_callback = std::move(cb);
}

void SwitchConnectionManager::SetOpenXrPeerRequestHandler(OpenXrPeerRequestHandler handler) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->openxr_peer_request_handler = std::move(handler);
}

void SwitchConnectionManager::SetDynamicCommandHandlers(DynamicCommandHandlers handlers) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->dynamic_command_handlers = std::move(handlers);
}

void SwitchConnectionManager::SetAutoRoutingEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->auto_routing_enabled = enabled;
}

bool SwitchConnectionManager::TryHandleClientDynamicCommand(
    const std::shared_ptr<SharedState>& state, ClientRole source_role,
    const ps_rpc::EventMessage& event) {
  if (event.event_type() != switch_types::kEventDynamicCommand) {
    return false;
  }
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  if (!dyn.ParseFromString(event.contents())) {
    return false;
  }
  std::string cmd_name;
  if (!ParseDynamicCommandName(dyn.command(), &cmd_name)) {
    return false;
  }

  DynamicCommandHandlers handlers;
  std::shared_ptr<RpcEndpoint> source_rpc;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    handlers = state->dynamic_command_handlers;
    const auto& slot = IsPrimaryRole(source_role) ? state->primary_client : state->driver_client;
    if (slot && slot->role == source_role) {
      source_rpc = slot->rpc;
    }
  }

  std::optional<std::string> reply_json;
  bool intercepted = false;

  if (cmd_name == dynamic_commands::kPcAdminRegistry) {
    intercepted = true;
    reply_json = handlers.on_admin_registry ? handlers.on_admin_registry(dyn.command())
                                            : MakeUnsupportedPlatformReply(cmd_name);
  } else if (cmd_name == dynamic_commands::kPcCaptureServer) {
    intercepted = true;
    reply_json = handlers.on_capture_server ? handlers.on_capture_server(dyn.command())
                                            : MakeUnsupportedPlatformReply(cmd_name);
  } else if (cmd_name == dynamic_commands::kPcSteamVr) {
    intercepted = true;
    if (handlers.on_steamvr_command) {
      reply_json = handlers.on_steamvr_command(dyn.command());
    }
  }

  if (intercepted && reply_json.has_value() && source_rpc) {
    ps_rpc::pico_connect::DynamicCommandEvent resp_dyn;
    resp_dyn.set_command(*reply_json);
    if (auto resp_event = MakeEventMessage(resp_dyn)) {
      (void)SendEventToClientRpc(source_rpc, *resp_event);
    }
  }
  return intercepted;
}

bool SwitchConnectionManager::TryHandlePeerDynamicCommand(
    const std::shared_ptr<SharedState>& state, const ps_rpc::EventMessage& event) {
  if (event.event_type() != switch_types::kEventDynamicCommand) {
    return false;
  }
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  if (!dyn.ParseFromString(event.contents())) {
    return false;
  }
  std::string cmd_name;
  nlohmann::json parsed;
  if (!ParseDynamicCommandName(dyn.command(), &cmd_name, &parsed)) {
    return false;
  }

  DynamicCommandHandlers handlers;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    handlers = state->dynamic_command_handlers;
  }

  if (cmd_name == dynamic_commands::kStreamingQosSample) {
    if (handlers.on_qos_sample) {
      handlers.on_qos_sample(dyn.command());
    }
    return true;
  }
  if (cmd_name == dynamic_commands::kHmdScreenState) {
    bool screen_on = false;
    if (auto it = parsed.find("screen_on"); it != parsed.end() && it->is_boolean()) {
      screen_on = it->get<bool>();
    }
    if (handlers.on_hmd_screen_state) {
      handlers.on_hmd_screen_state(screen_on, dyn.command());
    }
    return true;
  }
  return false;
}

void SwitchConnectionManager::HandleIncomingSwitchPayload(
    const std::weak_ptr<SharedState>& weak_state, const std::string& peer_id,
    uint8_t channel_id, std::vector<std::byte> payload) {
  auto state = weak_state.lock();
  if (!state) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->peers.find(peer_id);
    if (it == state->peers.end() || it->second.local_channel_id != channel_id) {
      return;
    }
  }

  if (payload.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return;
  }
  // WP-4 §4.1: Switch channel carries BARE ps_rpc::EventMessage (NO ps_rpc::Rpc header).
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(payload.data(), static_cast<int>(payload.size()))) {
    OPENPICO_LOG_WARN("Switch '{}' failed to parse bare EventMessage on ch={}",
                      state->switch_type, channel_id);
    return;
  }
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    OPENPICO_LOG_WARN("Switch '{}' rejected qualified/invalid event_type='{}'",
                      state->switch_type, event.event_type());
    return;
  }

  if (TryHandlePeerDynamicCommand(state, event)) {
    return;
  }

  PeerEventCallback peer_cb;
  std::shared_ptr<RpcEndpoint> route_rpc;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    peer_cb = state->peer_event_callback;
    if (state->auto_routing_enabled) {
      if (state->primary_client && state->primary_client->rpc) {
        route_rpc = state->primary_client->rpc;
      } else if (state->driver_client && state->driver_client->rpc) {
        route_rpc = state->driver_client->rpc;
      }
    }
  }

  if (peer_cb) {
    peer_cb(peer_id, event);
  }
  if (route_rpc) {
    (void)SendEventToClientRpc(route_rpc, event);
  }
}

void SwitchConnectionManager::HandleIncomingLocalNotify(
    const std::weak_ptr<SharedState>& weak_state, const std::string& client_id,
    ClientRole role, std::span<const std::byte> body) {
  auto state = weak_state.lock();
  if (!state) {
    return;
  }
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return;
  }
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    OPENPICO_LOG_WARN("Switch '{}' failed to parse local IPC EventMessage from '{}'",
                      state->switch_type, client_id);
    return;
  }
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    OPENPICO_LOG_WARN("Switch '{}' rejected qualified local event_type='{}'",
                      state->switch_type, event.event_type());
    return;
  }

  if (TryHandleClientDynamicCommand(state, role, event)) {
    return;
  }

  LocalClientEventCallback client_cb;
  std::string target_peer;
  bool should_route = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    client_cb = state->local_client_event_callback;
    if (state->auto_routing_enabled && !state->active_peer_id.empty()) {
      target_peer = state->active_peer_id;
      should_route = true;
    }
  }

  if (client_cb) {
    client_cb(client_id, role, event);
  }
  if (should_route) {
    (void)SendEventToPeerInternal(state, target_peer, event);
  }
}

void SwitchConnectionManager::HandleIncomingLocalSyncRequest(
    const std::weak_ptr<SharedState>& weak_state, const std::string& /*client_id*/,
    ClientRole /*role*/, std::span<const std::byte> body, RpcReplyFn reply) {
  auto state = weak_state.lock();
  if (!state) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kNotRunning), {});
    }
    return;
  }
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }
  ps_rpc::EventMessage inner_req;
  if (!inner_req.ParseFromArray(body.data(), static_cast<int>(body.size())) ||
      !IsUnqualifiedEventTypeName(inner_req.event_type())) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  const std::string_view wrapper_name = OpenXrWrapperNameForSwitch(state->switch_type);
  auto wrapped = WrapOpenXrSyncRequest(wrapper_name, inner_req);
  if (!wrapped) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    }
    return;
  }

  std::shared_ptr<RpcEndpoint> peer_rpc;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->peers.find(state->active_peer_id);
    if (it != state->peers.end()) {
      peer_rpc = it->second.control_rpc;
    }
  }
  if (!peer_rpc) {
    if (reply) {
      reply(static_cast<int32_t>(RpcError::kNotRunning), {});
    }
    return;
  }

  peer_rpc->SendRequest(
      streaming_server_cmd::kProcessServiceRequest, *wrapped,
      rpc_timeouts::kProcessServiceRequest,
      [reply = std::move(reply), wrapper_name = std::string(wrapper_name)](
          RpcError err, std::span<const std::byte> resp_body) {
        if (!reply) {
          return;
        }
        if (err != RpcError::kOk) {
          reply(static_cast<int32_t>(err), {});
          return;
        }
        ps_rpc::EventMessage resp_outer;
        if (resp_body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
            !resp_outer.ParseFromArray(resp_body.data(), static_cast<int>(resp_body.size()))) {
          reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
          return;
        }
        ps_rpc::EventMessage inner_resp = std::move(resp_outer);
        if (inner_resp.event_type() == wrapper_name) {
          auto unwrapped = UnwrapOpenXrSyncRequest(inner_resp, wrapper_name);
          if (!unwrapped) {
            reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
            return;
          }
          inner_resp = std::move(*unwrapped);
        }
        std::string wire;
        if (!inner_resp.SerializeToString(&wire)) {
          reply(static_cast<int32_t>(RpcError::kParseResponseFailed), {});
          return;
        }
        reply(0, StringToBytes(wire));
      });
}

}  // namespace openpico::protocol
