#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <google/protobuf/message_lite.h>

#include "openpico/common/error_codes.h"
#include "openpico/common/result.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/request_base.pb.h"

namespace openpico::protocol {

// Exact ps_rpc::Rpc wire/local error codes (WP-4 §2.3).
enum class RpcError : int32_t {
  kOk = 0,
  kNotRunning = -1,
  kStoppedInFlight = -2,
  kSendFailed = -3,
  kTimeout = -5,
  kDuplicateRequestId = -6,
  kParseRequestFailed = -7,
  kParseResponseFailed = -8,
};

[[nodiscard]] std::string_view ToString(RpcError err) noexcept;
[[nodiscard]] RpcError RpcErrorFromInt(int32_t code) noexcept;

// High-nibble (byte[0] >> 4) message type discriminator in ps_rpc::Rpc (WP-4 §2.2).
enum class RpcFrameType : uint8_t {
  kRaw = 1U,       // 0x10 + raw payload (1-byte header)
  kNotify = 2U,    // BE16(0x2000 | (cmd_id & 0x0FFF)) + body (2-byte header)
  kRequest = 3U,   // 0x30 + serialized ps_rpc::Request (1-byte header)
  kResponse = 4U,  // 0x40 + serialized ps_rpc::Response (1-byte header)
};

inline constexpr uint8_t kRpcRawHeaderByte = 0x10U;
inline constexpr uint16_t kRpcNotifyHeaderPrefix = 0x2000U;
inline constexpr uint16_t kRpcNotifyCmdMask = 0x0FFFU;
inline constexpr size_t kRpcNotifyHeaderSize = 2U;
inline constexpr uint8_t kRpcRequestHeaderByte = 0x30U;
inline constexpr uint8_t kRpcResponseHeaderByte = 0x40U;
inline constexpr uint8_t kRpcMaxHeaderByte = 0x4FU;

inline constexpr uint32_t kRequestIdSeedMin = 1U;
inline constexpr uint32_t kRequestIdSeedMax = 10000U;

[[nodiscard]] constexpr bool IsValidNotifyCmdId(uint16_t cmd_id) noexcept {
  return cmd_id <= kRpcNotifyCmdMask;
}

struct DecodedRpcFrame {
  RpcFrameType type = RpcFrameType::kRaw;
  uint16_t notify_cmd_id = 0U;  // Valid when type == kNotify
  uint32_t cmd_id = 0U;         // Valid when type == kRequest
  uint32_t request_id = 0U;     // Valid when type == kRequest || type == kResponse
  int32_t error_code = 0;       // Valid when type == kResponse
  std::vector<std::byte> body;
};

// Encodes inner ps_rpc::Rpc wire envelopes (payload inside outer 5-byte transport frame).
[[nodiscard]] std::vector<std::byte> EncodeRpcRawFrame(std::span<const std::byte> body);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcNotifyFrame(
    uint16_t cmd_id, std::span<const std::byte> body);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcNotifyFrame(
    uint16_t cmd_id, const google::protobuf::MessageLite& msg);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcRequestFrame(
    uint32_t cmd_id, uint32_t request_id, std::span<const std::byte> body);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcRequestFrame(
    uint32_t cmd_id, uint32_t request_id, const google::protobuf::MessageLite& req);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcResponseFrame(
    uint32_t request_id, int32_t error_code, std::span<const std::byte> body);

[[nodiscard]] std::expected<std::vector<std::byte>, RpcError> EncodeRpcResponseFrame(
    uint32_t request_id, int32_t error_code, const google::protobuf::MessageLite& resp);

// Decodes one inner ps_rpc::Rpc payload (matching Rpc::HandleReceiveData 0x1fbcc / 0x1001f9988).
// Rejects empty payloads, byte[0] > 0x4F, msg_type not in {1..4}, Notify < 2B, or corrupt proto.
[[nodiscard]] std::expected<DecodedRpcFrame, RpcError> DecodeRpcFrame(
    std::span<const std::byte> payload);

// -----------------------------------------------------------------------------
// First-Packet TCP Guard (PeerServiceConnection::CheckFirstReceiveData 0x1000372a8)
// -----------------------------------------------------------------------------
enum class FirstPacketVerdict : uint8_t {
  kAccept = 0U,
  kIgnoreStaleResponse = 1U,
  kReject = 2U,
};

// Validates the very first received frame on a peer TCP connection:
// - channel_id must be 0
// - Response (byte0 >> 4 == 4) is ignored as stale
// - Must be a valid Request (byte0 >> 4 == 3) with cmd_id in {101, 1001, 3001, 3002}
[[nodiscard]] FirstPacketVerdict CheckFirstReceiveData(uint8_t channel_id,
                                                       std::span<const std::byte> payload,
                                                       uint32_t* out_cmd_id = nullptr);

// -----------------------------------------------------------------------------
// EventMessage Wire Helpers — Strictly Enforcing Unqualified Descriptor::name()
// (PIT-WIRE-02 & WP-4 §2.5)
// -----------------------------------------------------------------------------
[[nodiscard]] std::string_view UnqualifiedTypeName(const google::protobuf::Descriptor* desc);
[[nodiscard]] std::string_view UnqualifiedTypeName(const google::protobuf::Message& msg);

// Returns true iff event_type is non-empty and contains no package qualifier '.' or whitespace.
[[nodiscard]] bool IsUnqualifiedEventTypeName(std::string_view event_type) noexcept;

// Builds ps_rpc::EventMessage using msg.GetDescriptor()->name() (NEVER full_name()).
[[nodiscard]] std::expected<ps_rpc::EventMessage, common::Result> MakeEventMessage(
    const google::protobuf::Message& msg, int32_t event_id = 0);

// Builds ps_rpc::EventMessage from an explicit unqualified event_type and serialized bytes.
// Rejects any event_type containing '.' (package-qualified names) or empty strings.
[[nodiscard]] std::expected<ps_rpc::EventMessage, common::Result> MakeRawEventMessage(
    std::string_view event_type, std::span<const std::byte> contents, int32_t event_id = 0);

// Deserializes inner protobuf from EventMessage, optionally verifying unqualified Descriptor::name().
template <typename ProtoT>
[[nodiscard]] std::expected<ProtoT, common::Result> ParseEventMessage(
    const ps_rpc::EventMessage& event, bool verify_type_name = true) {
  if (!IsUnqualifiedEventTypeName(event.event_type())) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
  }
  if (verify_type_name) {
    const std::string_view expected_name = UnqualifiedTypeName(ProtoT::default_instance());
    if (event.event_type() != expected_name) {
      return std::unexpected(common::errors::pico_connect::kInvalidEventType.ToResult());
    }
  }
  ProtoT out;
  if (!out.ParseFromString(event.contents())) {
    return std::unexpected(common::errors::pico_connect::kInvalidEventContents.ToResult());
  }
  return out;
}

// Wraps an inner EventMessage inside OpenXR sync RPC envelope:
// wrapper_type MUST be "PICOConnectRequest" or "PDCRequest" (WP-4 §2.5).
[[nodiscard]] std::expected<ps_rpc::EventMessage, common::Result> WrapOpenXrSyncRequest(
    std::string_view wrapper_type, const ps_rpc::EventMessage& inner_event);

// Unwraps an OpenXR sync RPC EventMessage envelope ("PICOConnectRequest" or "PDCRequest").
[[nodiscard]] std::expected<ps_rpc::EventMessage, common::Result> UnwrapOpenXrSyncRequest(
    const ps_rpc::EventMessage& outer_event, std::string_view expected_wrapper_type = {});

// Generates a CSPRNG alphanumeric string (e.g. 8-char client_id/stream_id, 6-char connection_id).
[[nodiscard]] std::string GenerateRandomId(size_t length);

}  // namespace openpico::protocol
