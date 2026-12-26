#include "openpico/base/framing.h"

#include <algorithm>
#include <cstring>

namespace openpico::base {
namespace {

constexpr std::array<std::byte, 9> kPrc1PrefixWithChannel = {
    std::byte{0xFE}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x0C},
    std::byte{'P'},  std::byte{'R'},  std::byte{'C'},  std::byte{'1'}};

constexpr std::array<std::byte, 8> kPrc1PrefixNoChannel = {
    std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x0C},
    std::byte{'P'},  std::byte{'R'},  std::byte{'C'},  std::byte{'1'}};

void WriteBe32(std::byte* dst, uint32_t value) noexcept {
  dst[0] = static_cast<std::byte>((value >> 24U) & 0xFFU);
  dst[1] = static_cast<std::byte>((value >> 16U) & 0xFFU);
  dst[2] = static_cast<std::byte>((value >> 8U) & 0xFFU);
  dst[3] = static_cast<std::byte>(value & 0xFFU);
}

void WriteBe64(std::byte* dst, uint64_t value) noexcept {
  dst[0] = static_cast<std::byte>((value >> 56U) & 0xFFU);
  dst[1] = static_cast<std::byte>((value >> 48U) & 0xFFU);
  dst[2] = static_cast<std::byte>((value >> 40U) & 0xFFU);
  dst[3] = static_cast<std::byte>((value >> 32U) & 0xFFU);
  dst[4] = static_cast<std::byte>((value >> 24U) & 0xFFU);
  dst[5] = static_cast<std::byte>((value >> 16U) & 0xFFU);
  dst[6] = static_cast<std::byte>((value >> 8U) & 0xFFU);
  dst[7] = static_cast<std::byte>(value & 0xFFU);
}

uint32_t ReadBe32(const std::byte* src) noexcept {
  return (static_cast<uint32_t>(src[0]) << 24U) | (static_cast<uint32_t>(src[1]) << 16U) |
         (static_cast<uint32_t>(src[2]) << 8U) | static_cast<uint32_t>(src[3]);
}

uint64_t ReadBe64(const std::byte* src) noexcept {
  return (static_cast<uint64_t>(src[0]) << 56U) | (static_cast<uint64_t>(src[1]) << 48U) |
         (static_cast<uint64_t>(src[2]) << 40U) | (static_cast<uint64_t>(src[3]) << 32U) |
         (static_cast<uint64_t>(src[4]) << 24U) | (static_cast<uint64_t>(src[5]) << 16U) |
         (static_cast<uint64_t>(src[6]) << 8U) | static_cast<uint64_t>(src[7]);
}

}  // namespace

bool EncodeFrame(FramingMode mode, uint8_t channel_id, std::span<const std::byte> payload,
                 std::vector<std::byte>& out) {
  if (mode.enable_packet) {
    if (payload.size() < kMinPacketPayloadBytes || payload.size() > kMaxPacketPayloadBytes) {
      return false;
    }
  }

  const size_t header_len = mode.HeaderBytes();
  out.resize(header_len + payload.size());

  size_t pos = 0;
  if (mode.enable_channel) {
    out[pos++] = static_cast<std::byte>(channel_id);
  }
  if (mode.enable_packet) {
    WriteBe32(out.data() + pos, static_cast<uint32_t>(payload.size()));
    pos += 4U;
  }
  if (!payload.empty()) {
    std::memcpy(out.data() + pos, payload.data(), payload.size());
  }
  return true;
}

PacketParser::PacketParser(FramingMode mode, size_t initial_capacity)
    : mode_(mode), buffer_(mode.enable_packet ? initial_capacity : 0U) {}

void PacketParser::Reset() noexcept {
  buffer_.Clear();
  error_ = false;
  ++reset_generation_;
}

void PacketParser::SetMode(FramingMode mode) noexcept {
  mode_ = mode;
  Reset();
}

bool PacketParser::Feed(std::span<const std::byte> chunk, const FrameCallback& on_frame) {
  if (error_) {
    return false;
  }
  if (chunk.empty()) {
    return true;
  }

  if (!mode_.enable_packet) {
    if (!mode_.enable_channel) {
      if (on_frame) {
        on_frame(kChannelInvalid, chunk);
      }
      return true;
    }
    const uint8_t channel_id = static_cast<uint8_t>(chunk[0]);
    if (on_frame) {
      on_frame(channel_id, chunk.subspan(1U));
    }
    return true;
  }

  buffer_.Append(chunk);
  const size_t header_len = mode_.HeaderBytes();
  const uint64_t start_gen = reset_generation_;

  while (buffer_.Size() >= header_len) {
    const std::byte* head = buffer_.Data();
    const uint8_t channel_id =
        mode_.enable_channel ? static_cast<uint8_t>(head[0]) : kChannelInvalid;
    const size_t len_offset = mode_.enable_channel ? 1U : 0U;
    const uint32_t payload_len = ReadBe32(head + len_offset);

    if (payload_len < kMinPacketPayloadBytes || payload_len > kMaxPacketPayloadBytes) {
      error_ = true;
      return false;
    }

    const size_t frame_total = header_len + static_cast<size_t>(payload_len);
    if (buffer_.Size() < frame_total) {
      break;
    }

    if (on_frame) {
      on_frame(channel_id, buffer_.Span().subspan(header_len, payload_len));
      if (reset_generation_ != start_gen) {
        // Callback invoked Reset() on this parser.
        return !error_;
      }
    }
    buffer_.AdvanceOffset(frame_total);
  }

  return true;
}

std::vector<std::byte> BuildPrc1Hello(bool channel_flag, uint64_t reconnect_token) {
  const size_t total = channel_flag ? kPrc1HelloChannelLen : kPrc1HelloNoChannelLen;
  std::vector<std::byte> out(total);
  if (channel_flag) {
    std::memcpy(out.data(), kPrc1PrefixWithChannel.data(), kPrc1PrefixWithChannel.size());
    WriteBe64(out.data() + kPrc1PrefixWithChannel.size(), reconnect_token);
  } else {
    std::memcpy(out.data(), kPrc1PrefixNoChannel.data(), kPrc1PrefixNoChannel.size());
    WriteBe64(out.data() + kPrc1PrefixNoChannel.size(), reconnect_token);
  }
  return out;
}

HelloClassification ClassifyHelloPrefix(std::span<const std::byte> peek_buf, uint64_t* out_token,
                                        size_t* out_prefix_len) noexcept {
  if (peek_buf.empty()) {
    return HelloClassification::kIncomplete;
  }

  if (peek_buf[0] == std::byte{kChannelPrc1Hello}) {
    const size_t cmp_len = std::min(peek_buf.size(), kPrc1PrefixWithChannel.size());
    if (std::memcmp(peek_buf.data(), kPrc1PrefixWithChannel.data(), cmp_len) != 0) {
      return HelloClassification::kNotHello;
    }
    if (peek_buf.size() < kPrc1HelloChannelLen) {
      return HelloClassification::kIncomplete;
    }
    if (out_token != nullptr) {
      *out_token = ReadBe64(peek_buf.data() + kPrc1PrefixWithChannel.size());
    }
    if (out_prefix_len != nullptr) {
      *out_prefix_len = kPrc1HelloChannelLen;
    }
    return HelloClassification::kMatched;
  }

  const size_t cmp_len = std::min(peek_buf.size(), kPrc1PrefixNoChannel.size());
  if (std::memcmp(peek_buf.data(), kPrc1PrefixNoChannel.data(), cmp_len) != 0) {
    return HelloClassification::kNotHello;
  }
  if (peek_buf.size() < kPrc1HelloNoChannelLen) {
    return HelloClassification::kIncomplete;
  }
  if (out_token != nullptr) {
    *out_token = ReadBe64(peek_buf.data() + kPrc1PrefixNoChannel.size());
  }
  if (out_prefix_len != nullptr) {
    *out_prefix_len = kPrc1HelloNoChannelLen;
  }
  return HelloClassification::kMatched;
}

}  // namespace openpico::base
