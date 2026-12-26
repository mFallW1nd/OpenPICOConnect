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

bool EncodeFrameHeader(FramingMode mode, uint8_t channel_id, size_t payload_size,
                       std::array<std::byte, 5>& out_header, uint8_t* out_header_len) noexcept {
  if (mode.enable_packet) {
    if (payload_size < kMinPacketPayloadBytes || payload_size > kMaxPacketPayloadBytes) {
      return false;
    }
  }

  size_t pos = 0U;
  if (mode.enable_channel) {
    out_header[pos++] = static_cast<std::byte>(channel_id);
  }
  if (mode.enable_packet) {
    WriteBe32(out_header.data() + pos, static_cast<uint32_t>(payload_size));
    pos += 4U;
  }
  if (out_header_len != nullptr) {
    *out_header_len = static_cast<uint8_t>(pos);
  }
  return true;
}

bool EncodeFrame(FramingMode mode, uint8_t channel_id, std::span<const std::byte> payload,
                 std::vector<std::byte>& out) {
  std::array<std::byte, 5> header{};
  uint8_t header_len = 0U;
  if (!EncodeFrameHeader(mode, channel_id, payload.size(), header, &header_len)) {
    return false;
  }

  out.resize(static_cast<size_t>(header_len) + payload.size());
  if (header_len > 0U) {
    std::memcpy(out.data(), header.data(), static_cast<size_t>(header_len));
  }
  if (!payload.empty()) {
    std::memcpy(out.data() + static_cast<size_t>(header_len), payload.data(), payload.size());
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

  const size_t header_len = mode_.HeaderBytes();
  const size_t len_offset = mode_.enable_channel ? 1U : 0U;
  const uint64_t start_gen = reset_generation_;

  // If a partial frame is already buffered from an earlier Feed(), pull only the minimum bytes
  // needed to finish that single frame so the remainder of chunk runs on the zero-copy fast path.
  if (!buffer_.Empty()) {
    if (buffer_.Size() < header_len) {
      const size_t take = std::min(chunk.size(), header_len - buffer_.Size());
      buffer_.Append(chunk.subspan(0U, take));
      chunk = chunk.subspan(take);
      if (buffer_.Size() < header_len) {
        return true;
      }
    }

    const std::byte* head = buffer_.Data();
    const uint8_t channel_id =
        mode_.enable_channel ? static_cast<uint8_t>(head[0]) : kChannelInvalid;
    const uint32_t payload_len = ReadBe32(head + len_offset);
    if (payload_len < kMinPacketPayloadBytes || payload_len > kMaxPacketPayloadBytes) {
      error_ = true;
      return false;
    }

    const size_t frame_total = header_len + static_cast<size_t>(payload_len);
    if (buffer_.Size() < frame_total) {
      const size_t need = frame_total - buffer_.Size();
      if (chunk.size() < need) {
        buffer_.Append(chunk);
        return true;
      }
      buffer_.Append(chunk.subspan(0U, need));
      chunk = chunk.subspan(need);
    }

    if (on_frame) {
      on_frame(channel_id, buffer_.Span().subspan(header_len, payload_len));
      if (reset_generation_ != start_gen) {
        return !error_;
      }
    }
    buffer_.AdvanceOffset(frame_total);
  }

  // Zero-copy fast path: parse complete frames directly from chunk without touching buffer_.
  if (buffer_.Empty()) {
    size_t pos = 0U;
    const size_t total = chunk.size();
    const std::byte* data = chunk.data();
    while (total - pos >= header_len) {
      const std::byte* head = data + pos;
      const uint8_t channel_id =
          mode_.enable_channel ? static_cast<uint8_t>(head[0]) : kChannelInvalid;
      const uint32_t payload_len = ReadBe32(head + len_offset);
      if (payload_len < kMinPacketPayloadBytes || payload_len > kMaxPacketPayloadBytes) {
        error_ = true;
        return false;
      }
      const size_t frame_total = header_len + static_cast<size_t>(payload_len);
      if (total - pos < frame_total) {
        break;
      }
      if (on_frame) {
        on_frame(channel_id, std::span<const std::byte>(head + header_len, payload_len));
        if (reset_generation_ != start_gen) {
          return !error_;
        }
      }
      pos += frame_total;
    }
    if (pos < total) {
      buffer_.Append(chunk.subspan(pos));
    }
    return true;
  }

  // Defensive fallback if buffer_ somehow still held additional bytes.
  if (!chunk.empty()) {
    buffer_.Append(chunk);
  }
  while (buffer_.Size() >= header_len) {
    const std::byte* head = buffer_.Data();
    const uint8_t channel_id =
        mode_.enable_channel ? static_cast<uint8_t>(head[0]) : kChannelInvalid;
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
