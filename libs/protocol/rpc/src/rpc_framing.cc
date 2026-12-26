#include "openpico/protocol/rpc_framing.h"

#include <sys/random.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <mutex>
#include <random>

#include "openpico/base/framing.h"
#include "openpico/protocol/rpc_cmd_ids.h"

namespace openpico::protocol {

namespace {

// Serializes lazy protobuf DescriptorPool initialization across threads so TSan sees
// an explicit happens-before edge around prebuilt non-TSan libprotobuf.a call_once.
std::mutex& DescriptorLookupMutex() {
  static std::mutex mutex;
  return mutex;
}

bool FillRandomBytes(std::span<uint8_t> out) {
  size_t filled = 0U;
  while (filled < out.size()) {
    const ssize_t n = ::getrandom(out.data() + filled, out.size() - filled, 0);
    if (n > 0) {
      filled += static_cast<size_t>(n);
      continue;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool SerializeMessageToVector(const google::protobuf::MessageLite& msg,
                              std::vector<std::byte>& out, size_t prefix_bytes) {
  const size_t body_size = msg.ByteSizeLong();
  if (body_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return false;
  }
  out.resize(prefix_bytes + body_size);
  if (body_size == 0U) {
    return true;
  }
  return msg.SerializeToArray(out.data() + prefix_bytes, static_cast<int>(body_size));
}

}  // namespace

std::string_view ToString(RpcError err) noexcept {
  switch (err) {
    case RpcError::kOk:
      return "kOk";
    case RpcError::kNotRunning:
      return "kNotRunning";
    case RpcError::kStoppedInFlight:
      return "kStoppedInFlight";
    case RpcError::kSendFailed:
      return "kSendFailed";
    case RpcError::kTimeout:
      return "kTimeout";
    case RpcError::kDuplicateRequestId:
      return "kDuplicateRequestId";
    case RpcError::kParseRequestFailed:
      return "kParseRequestFailed";
    case RpcError::kParseResponseFailed:
      return "kParseResponseFailed";
  }
  return "kUnknownRpcError";
}

RpcError RpcErrorFromInt(int32_t code) noexcept {
  switch (code) {
    case 0:
      return RpcError::kOk;
    case -1:
      return RpcError::kNotRunning;
    case -2:
      return RpcError::kStoppedInFlight;
    case -3:
      return RpcError::kSendFailed;
    case -5:
      return RpcError::kTimeout;
    case -6:
      return RpcError::kDuplicateRequestId;
    case -7:
      return RpcError::kParseRequestFailed;
    case -8:
      return RpcError::kParseResponseFailed;
    default:
      return static_cast<RpcError>(code);
  }
}

std::vector<std::byte> EncodeRpcRawFrame(std::span<const std::byte> body) {
  std::vector<std::byte> out(1U + body.size());
  out[0] = static_cast<std::byte>(kRpcRawHeaderByte);
  if (!body.empty()) {
    std::memcpy(out.data() + 1U, body.data(), body.size());
  }
  return out;
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcNotifyFrame(
    uint16_t cmd_id, std::span<const std::byte> body) {
  if (!IsValidNotifyCmdId(cmd_id)) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  const uint16_t header =
      static_cast<uint16_t>(kRpcNotifyHeaderPrefix | (cmd_id & kRpcNotifyCmdMask));
  std::vector<std::byte> out(kRpcNotifyHeaderSize + body.size());
  out[0] = static_cast<std::byte>((header >> 8U) & 0xFFU);
  out[1] = static_cast<std::byte>(header & 0xFFU);
  if (!body.empty()) {
    std::memcpy(out.data() + kRpcNotifyHeaderSize, body.data(), body.size());
  }
  return out;
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcNotifyFrame(
    uint16_t cmd_id, const google::protobuf::MessageLite& msg) {
  if (!IsValidNotifyCmdId(cmd_id)) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  std::vector<std::byte> out;
  if (!SerializeMessageToVector(msg, out, kRpcNotifyHeaderSize)) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  const uint16_t header =
      static_cast<uint16_t>(kRpcNotifyHeaderPrefix | (cmd_id & kRpcNotifyCmdMask));
  out[0] = static_cast<std::byte>((header >> 8U) & 0xFFU);
  out[1] = static_cast<std::byte>(header & 0xFFU);
  return out;
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcRequestFrame(
    uint32_t cmd_id, uint32_t request_id, std::span<const std::byte> body) {
  ps_rpc::Request req;
  req.set_cmd_id(cmd_id);
  req.set_request_id(request_id);
  if (!body.empty()) {
    req.set_body(body.data(), body.size());
  }
  std::vector<std::byte> out;
  if (!SerializeMessageToVector(req, out, 1U)) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  out[0] = static_cast<std::byte>(kRpcRequestHeaderByte);
  return out;
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcRequestFrame(
    uint32_t cmd_id, uint32_t request_id, const google::protobuf::MessageLite& req_msg) {
  std::string body_bytes;
  if (!req_msg.SerializeToString(&body_bytes)) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  const auto span = std::as_bytes(std::span<const char>(body_bytes.data(), body_bytes.size()));
  return EncodeRpcRequestFrame(cmd_id, request_id, span);
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcResponseFrame(
    uint32_t request_id, int32_t error_code, std::span<const std::byte> body) {
  ps_rpc::Response resp;
  resp.set_request_id(request_id);
  resp.set_error_code(error_code);
  if (!body.empty()) {
    resp.set_body(body.data(), body.size());
  }
  std::vector<std::byte> out;
  if (!SerializeMessageToVector(resp, out, 1U)) {
    return std::unexpected(RpcError::kParseResponseFailed);
  }
  out[0] = static_cast<std::byte>(kRpcResponseHeaderByte);
  return out;
}

std::expected<std::vector<std::byte>, RpcError> EncodeRpcResponseFrame(
    uint32_t request_id, int32_t error_code, const google::protobuf::MessageLite& resp_msg) {
  std::string body_bytes;
  if (!resp_msg.SerializeToString(&body_bytes)) {
    return std::unexpected(RpcError::kParseResponseFailed);
  }
  const auto span = std::as_bytes(std::span<const char>(body_bytes.data(), body_bytes.size()));
  return EncodeRpcResponseFrame(request_id, error_code, span);
}

std::expected<DecodedRpcFrame, RpcError> DecodeRpcFrame(std::span<const std::byte> payload) {
  if (payload.empty()) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  const uint8_t b0 = static_cast<uint8_t>(payload[0]);
  if (b0 > kRpcMaxHeaderByte) {
    return std::unexpected(RpcError::kParseRequestFailed);
  }
  const uint8_t msg_type = static_cast<uint8_t>(b0 >> 4U);
  DecodedRpcFrame frame{};

  switch (msg_type) {
    case 1U: {
      frame.type = RpcFrameType::kRaw;
      const auto rest = payload.subspan(1U);
      frame.body.assign(rest.begin(), rest.end());
      return frame;
    }
    case 2U: {
      if (payload.size() < kRpcNotifyHeaderSize) {
        return std::unexpected(RpcError::kParseRequestFailed);
      }
      const uint8_t b1 = static_cast<uint8_t>(payload[1]);
      frame.type = RpcFrameType::kNotify;
      frame.notify_cmd_id =
          static_cast<uint16_t>((static_cast<uint16_t>(b0 & 0x0FU) << 8U) | b1);
      const auto rest = payload.subspan(kRpcNotifyHeaderSize);
      frame.body.assign(rest.begin(), rest.end());
      return frame;
    }
    case 3U: {
      const auto rest = payload.subspan(1U);
      if (rest.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(RpcError::kParseRequestFailed);
      }
      ps_rpc::Request req;
      if (!req.ParseFromArray(rest.data(), static_cast<int>(rest.size()))) {
        return std::unexpected(RpcError::kParseRequestFailed);
      }
      frame.type = RpcFrameType::kRequest;
      frame.cmd_id = req.cmd_id();
      frame.request_id = req.request_id();
      const auto& body = req.body();
      frame.body.resize(body.size());
      if (!body.empty()) {
        std::memcpy(frame.body.data(), body.data(), body.size());
      }
      return frame;
    }
    case 4U: {
      const auto rest = payload.subspan(1U);
      if (rest.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(RpcError::kParseResponseFailed);
      }
      ps_rpc::Response resp;
      if (!resp.ParseFromArray(rest.data(), static_cast<int>(rest.size()))) {
        return std::unexpected(RpcError::kParseResponseFailed);
      }
      frame.type = RpcFrameType::kResponse;
      frame.request_id = resp.request_id();
      frame.error_code = resp.error_code();
      const auto& body = resp.body();
      frame.body.resize(body.size());
      if (!body.empty()) {
        std::memcpy(frame.body.data(), body.data(), body.size());
      }
      return frame;
    }
    default:
      return std::unexpected(RpcError::kParseRequestFailed);
  }
}

FirstPacketVerdict CheckFirstReceiveData(uint8_t channel_id,
                                         std::span<const std::byte> payload,
                                         uint32_t* out_cmd_id) {
  if (channel_id != base::kChannelControlRpc || payload.empty()) {
    return FirstPacketVerdict::kReject;
  }
  const uint8_t b0 = static_cast<uint8_t>(payload[0]);
  if (b0 > kRpcMaxHeaderByte) {
    return FirstPacketVerdict::kReject;
  }
  const uint8_t msg_type = static_cast<uint8_t>(b0 >> 4U);
  if (msg_type == 4U) {
    return FirstPacketVerdict::kIgnoreStaleResponse;
  }
  if (msg_type != 3U) {
    return FirstPacketVerdict::kReject;
  }
  const auto rest = payload.subspan(1U);
  if (rest.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return FirstPacketVerdict::kReject;
  }
  ps_rpc::Request req;
  if (!req.ParseFromArray(rest.data(), static_cast<int>(rest.size()))) {
    return FirstPacketVerdict::kReject;
  }
  const uint32_t cmd_id = req.cmd_id();
  switch (cmd_id) {
    case streaming_server_cmd::kConnectToPeerService:            // 101
    case streaming_server_cmd::kCompatibleConnectToPeerService:  // 1001
    case streaming_server_cmd::kKeepAlive:                       // 3001
    case streaming_server_cmd::kClockSync:                       // 3002
      if (out_cmd_id != nullptr) {
        *out_cmd_id = cmd_id;
      }
      return FirstPacketVerdict::kAccept;
    default:
      return FirstPacketVerdict::kReject;
  }
}

std::string_view UnqualifiedTypeName(const google::protobuf::Descriptor* desc) {
  if (desc == nullptr) {
    return {};
  }
  std::lock_guard<std::mutex> lock(DescriptorLookupMutex());
  // Strictly Descriptor::name() (NOT full_name()) per WP-4 §2.5 / PIT-WIRE-02.
  // Protobuf <= 29 returns const std::string&; Protobuf 30+ returns absl::string_view.
  const std::string_view name = desc->name();
  return name;
}

std::string_view UnqualifiedTypeName(const google::protobuf::Message& msg) {
  std::lock_guard<std::mutex> lock(DescriptorLookupMutex());
  const auto* desc = msg.GetDescriptor();
  if (desc == nullptr) {
    return {};
  }
  const std::string_view name = desc->name();
  return name;
}

bool IsUnqualifiedEventTypeName(std::string_view event_type) noexcept {
  if (event_type.empty()) {
    return false;
  }
  for (const char ch : event_type) {
    const auto uch = static_cast<unsigned char>(ch);
    if (ch == '.' || ch == '\0' || std::isspace(uch) != 0) {
      return false;
    }
  }
  return true;
}

std::expected<ps_rpc::EventMessage, common::Result> MakeEventMessage(
    const google::protobuf::Message& msg, int32_t event_id) {
  const std::string_view short_name = UnqualifiedTypeName(msg);
  if (!IsUnqualifiedEventTypeName(short_name)) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  std::string serialized;
  if (!msg.SerializeToString(&serialized)) {
    return std::unexpected(common::errors::pico_connect::kProtobufError.ToResult());
  }
  ps_rpc::EventMessage event;
  event.set_event_id(event_id);
  event.set_event_type(short_name.data(), short_name.size());
  event.set_contents(std::move(serialized));
  return event;
}

std::expected<ps_rpc::EventMessage, common::Result> MakeRawEventMessage(
    std::string_view event_type, std::span<const std::byte> contents, int32_t event_id) {
  if (!IsUnqualifiedEventTypeName(event_type)) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  ps_rpc::EventMessage event;
  event.set_event_id(event_id);
  event.set_event_type(event_type.data(), event_type.size());
  if (!contents.empty()) {
    event.set_contents(contents.data(), contents.size());
  }
  return event;
}

std::expected<ps_rpc::EventMessage, common::Result> WrapOpenXrSyncRequest(
    std::string_view wrapper_type, const ps_rpc::EventMessage& inner_event) {
  if (wrapper_type != switch_types::kOpenXrPicoConnectRequest &&
      wrapper_type != switch_types::kOpenXrPdcRequest) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  if (!IsUnqualifiedEventTypeName(inner_event.event_type())) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  std::string inner_bytes;
  if (!inner_event.SerializeToString(&inner_bytes)) {
    return std::unexpected(common::errors::pico_connect::kProtobufError.ToResult());
  }
  ps_rpc::EventMessage outer;
  outer.set_event_id(0);
  outer.set_event_type(wrapper_type.data(), wrapper_type.size());
  outer.set_contents(std::move(inner_bytes));
  return outer;
}

std::expected<ps_rpc::EventMessage, common::Result> UnwrapOpenXrSyncRequest(
    const ps_rpc::EventMessage& outer_event, std::string_view expected_wrapper_type) {
  const std::string_view actual = outer_event.event_type();
  if (actual != switch_types::kOpenXrPicoConnectRequest &&
      actual != switch_types::kOpenXrPdcRequest) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  if (!expected_wrapper_type.empty() && actual != expected_wrapper_type) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  ps_rpc::EventMessage inner;
  if (!inner.ParseFromString(outer_event.contents())) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventContents.ToResult());
  }
  if (!IsUnqualifiedEventTypeName(inner.event_type())) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  return inner;
}

std::string GenerateRandomId(size_t length) {
  static constexpr std::string_view kAlphabet =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  std::string out(length, '0');
  if (length == 0U) {
    return out;
  }
  std::vector<uint8_t> raw(length);
  if (!FillRandomBytes(raw)) {
    std::random_device rd;
    for (auto& byte : raw) {
      byte = static_cast<uint8_t>(rd() & 0xFFU);
    }
  }
  for (size_t i = 0; i < length; ++i) {
    out[i] = kAlphabet[static_cast<size_t>(raw[i]) % kAlphabet.size()];
  }
  return out;
}

}  // namespace openpico::protocol
