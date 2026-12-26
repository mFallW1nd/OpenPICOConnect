#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "openpico/base/data_buffer.h"

namespace openpico::base {

inline constexpr uint8_t kChannelControlRpc = 0x00;
inline constexpr uint8_t kChannelMaxApp = 0xFD;
inline constexpr uint8_t kChannelPrc1Hello = 0xFE;
inline constexpr uint8_t kChannelInvalid = 0xFF;

inline constexpr uint32_t kMinPacketPayloadBytes = 1U;
inline constexpr uint32_t kMaxPacketPayloadBytes = 32U * 1024U * 1024U;  // 0x02000000
inline constexpr size_t kDefaultParserInitialCapacity = 2U * 1024U * 1024U;
inline constexpr size_t kDefaultReceiverInitialCapacity = 5U * 1024U * 1024U;

inline constexpr std::array<std::byte, 4> kPrc1Magic = {
    std::byte{'P'}, std::byte{'R'}, std::byte{'C'}, std::byte{'1'}};
inline constexpr size_t kPrc1HelloChannelLen = 17U;
inline constexpr size_t kPrc1HelloNoChannelLen = 16U;

struct FramingMode {
  bool enable_packet = true;   // 4-byte BE length prefix (precedes channel flag in upstream)
  bool enable_channel = true;  // 1-byte channel id prefix

  [[nodiscard]] constexpr size_t HeaderBytes() const noexcept {
    return (enable_packet ? 4U : 0U) + (enable_channel ? 1U : 0U);
  }
  bool operator==(const FramingMode&) const = default;
};

// Encodes only the 0/1/4/5-byte wire header into a stack array (zero heap allocation).
// Fails if enable_packet && (payload_size == 0 || payload_size > kMaxPacketPayloadBytes).
[[nodiscard]] bool EncodeFrameHeader(FramingMode mode, uint8_t channel_id, size_t payload_size,
                                     std::array<std::byte, 5>& out_header,
                                     uint8_t* out_header_len) noexcept;

// Encodes 0/1/4/5-byte wire header + payload into out buffer (clears and populates out).
// Fails if enable_packet && (payload.empty() || payload.size() > kMaxPacketPayloadBytes).
[[nodiscard]] bool EncodeFrame(FramingMode mode, uint8_t channel_id,
                               std::span<const std::byte> payload,
                               std::vector<std::byte>& out);

class PacketFramer {
 public:
  explicit constexpr PacketFramer(FramingMode mode = {}) noexcept : mode_(mode) {}

  [[nodiscard]] constexpr FramingMode Mode() const noexcept { return mode_; }
  void SetMode(FramingMode mode) noexcept { mode_ = mode; }

  [[nodiscard]] bool Frame(uint8_t channel_id, std::span<const std::byte> payload,
                           std::vector<std::byte>& out) const {
    return EncodeFrame(mode_, channel_id, payload, out);
  }

 private:
  FramingMode mode_{};
};

// Stream reassembly parser matching upstream ps_base::PacketParser & TransportDataReceiverRaw.
class PacketParser {
 public:
  using FrameCallback = std::function<void(uint8_t channel_id, std::span<const std::byte> payload)>;

  explicit PacketParser(FramingMode mode = {},
                        size_t initial_capacity = kDefaultParserInitialCapacity);

  void Reset() noexcept;
  void SetMode(FramingMode mode) noexcept;
  [[nodiscard]] FramingMode Mode() const noexcept { return mode_; }
  [[nodiscard]] bool HasError() const noexcept { return error_; }
  [[nodiscard]] size_t BufferedBytes() const noexcept { return buffer_.Size(); }

  // Feeds an incoming byte chunk. Returns false on fatal framing error
  // (len == 0 or len > kMaxPacketPayloadBytes in packet mode).
  [[nodiscard]] bool Feed(std::span<const std::byte> chunk, const FrameCallback& on_frame);

 private:
  FramingMode mode_{};
  DataBuffer buffer_;
  bool error_ = false;
  uint64_t reset_generation_ = 0;
};

// Builds the 17-byte (channel_flag=true) or 16-byte (channel_flag=false) TCP3 PRC1 reconnect hello.
[[nodiscard]] std::vector<std::byte> BuildPrc1Hello(bool channel_flag, uint64_t reconnect_token);

enum class HelloClassification : uint8_t {
  kIncomplete = 0,
  kMatched = 1,
  kNotHello = 2,
};

// Mirrors ps_base::reconnect_control::ClassifyHelloPrefix (0x70afc).
// Auto-detects 17-byte (peek_buf[0] == 0xFE) vs 16-byte (peek_buf[0] != 0xFE) PRC1 hello.
[[nodiscard]] HelloClassification ClassifyHelloPrefix(std::span<const std::byte> peek_buf,
                                                      uint64_t* out_token,
                                                      size_t* out_prefix_len) noexcept;

}  // namespace openpico::base
