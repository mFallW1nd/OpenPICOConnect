#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include <boost/asio/error.hpp>
#include <gtest/gtest.h>

#include "openpico/base/data_buffer.h"
#include "openpico/base/framing.h"
#include "openpico/base/log.h"
#include "openpico/base/module_info.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/rate_statistics.h"
#include "openpico/base/shm_ring.h"
#include "openpico/base/time_util.h"
#include "openpico/base/transport.h"
#include "openpico/base/usb2_transport.h"

namespace openpico::base {
namespace {

std::vector<std::byte> BytesFromString(std::string_view text) {
  std::vector<std::byte> out(text.size());
  std::memcpy(out.data(), text.data(), text.size());
  return out;
}

TEST(BasePrimitivesTest, ModuleInfoAndMonotonicTime) {
  EXPECT_EQ(ModuleName(), "openpico_base");
  const int64_t t1_us = TimeUtil::MonotonicTimestampUs();
  const int64_t t1_ms = TimeUtil::MonotonicTimestampMs();
  EXPECT_GT(t1_us, 0);
  EXPECT_GT(t1_ms, 0);
  EXPECT_GE(TimestampUs(), t1_us);
  EXPECT_GE(TimestampMs(), t1_ms);
}

TEST(BasePrimitivesTest, DataBufferGrowthAndReader) {
  DataBuffer buf(8U);
  EXPECT_EQ(buf.Capacity(), 8U);
  EXPECT_TRUE(buf.Empty());

  const auto payload = BytesFromString("0123456789ABCDEF");
  buf.SetData(payload);
  EXPECT_EQ(buf.Size(), 16U);
  EXPECT_GE(buf.Capacity(), 16U);

  buf.AdvanceOffset(4U);
  EXPECT_EQ(buf.Offset(), 4U);
  EXPECT_EQ(buf.Size(), 12U);
  EXPECT_EQ(static_cast<char>(buf.Data()[0]), '4');

  buf.Compact();
  EXPECT_EQ(buf.Offset(), 0U);
  EXPECT_EQ(buf.Size(), 12U);
  EXPECT_EQ(static_cast<char>(buf.Data()[0]), '4');

  // Verify EnsureCapacityWithHeadroom shifts in-place when total fits AND reallocates when needed.
  buf.EnsureCapacityWithHeadroom(12U, 4U);
  EXPECT_GE(buf.Offset(), 4U);
  EXPECT_EQ(buf.Size(), 12U);
  EXPECT_EQ(static_cast<char>(buf.Data()[0]), '4');
  EXPECT_EQ(static_cast<char>(buf.Data()[11]), 'F');

  buf.EnsureCapacityWithHeadroom(32U, 8U);
  EXPECT_GE(buf.Offset(), 8U);
  EXPECT_GE(buf.Capacity(), 40U);
  EXPECT_EQ(buf.Size(), 12U);
  EXPECT_EQ(static_cast<char>(buf.Data()[0]), '4');
  EXPECT_EQ(static_cast<char>(buf.Data()[11]), 'F');

  // Reader endianness checks
  const std::array<std::byte, 15> raw = {
      std::byte{0xAB},
      std::byte{0x12}, std::byte{0x34},
      std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04},
      std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44},
      std::byte{0x55}, std::byte{0x66}, std::byte{0x77}, std::byte{0x88},
  };
  DataBufferReader reader(raw);
  uint8_t u8 = 0;
  uint16_t u16 = 0;
  uint32_t u32 = 0;
  uint64_t u64 = 0;
  ASSERT_TRUE(reader.ReadU8(&u8));
  ASSERT_TRUE(reader.ReadBe16(&u16));
  ASSERT_TRUE(reader.ReadBe32(&u32));
  ASSERT_TRUE(reader.ReadBe64(&u64));
  EXPECT_EQ(u8, 0xABU);
  EXPECT_EQ(u16, 0x1234U);
  EXPECT_EQ(u32, 0x01020304U);
  EXPECT_EQ(u64, 0x1122334455667788ULL);
  EXPECT_TRUE(reader.Empty());
  EXPECT_FALSE(reader.ReadU8(&u8));
}

TEST(BasePrimitivesTest, PatternSearchHorspool) {
  const auto haystack = BytesFromString("ababcababdababcab");
  const auto needle = BytesFromString("ababc");
  PatternSearch search(needle);
  EXPECT_EQ(search.FindFirst(haystack), 0U);
  const auto all = search.FindAll(haystack);
  ASSERT_EQ(all.size(), 2U);
  EXPECT_EQ(all[0], 0U);
  EXPECT_EQ(all[1], 10U);
}

TEST(FramingGoldenTest, FiveByteChannelAndLengthFrame) {
  const auto payload = BytesFromString("hello");
  std::vector<std::byte> wire;
  ASSERT_TRUE(EncodeFrame({.enable_packet = true, .enable_channel = true}, 0x05U, payload, wire));

  // Golden vector: [ch=0x05][be32=0x00000005]["hello"]
  const std::array<uint8_t, 10> expected = {
      0x05, 0x00, 0x00, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o',
  };
  ASSERT_EQ(wire.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(wire[i]), expected[i]) << "at byte " << i;
  }

  // Feed 1 byte at a time into PacketParser
  PacketParser parser({.enable_packet = true, .enable_channel = true}, 64U);
  std::vector<std::pair<uint8_t, std::vector<std::byte>>> frames;
  for (size_t i = 0; i < wire.size(); ++i) {
    ASSERT_TRUE(parser.Feed(std::span<const std::byte>(wire.data() + i, 1U),
                            [&](uint8_t ch, std::span<const std::byte> body) {
                              frames.emplace_back(ch,
                                                  std::vector<std::byte>(body.begin(), body.end()));
                            }));
  }
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(frames[0].first, 0x05U);
  EXPECT_EQ(frames[0].second, payload);
}

TEST(FramingGoldenTest, FourOneAndZeroByteModes) {
  const auto payload = BytesFromString("ABCD");

  // 4-byte mode (enable_packet=true, enable_channel=false) -> receiver emits channel 0xFF
  {
    std::vector<std::byte> wire;
    ASSERT_TRUE(
        EncodeFrame({.enable_packet = true, .enable_channel = false}, 0x07U, payload, wire));
    ASSERT_EQ(wire.size(), 8U);
    EXPECT_EQ(static_cast<uint8_t>(wire[0]), 0x00U);
    EXPECT_EQ(static_cast<uint8_t>(wire[1]), 0x00U);
    EXPECT_EQ(static_cast<uint8_t>(wire[2]), 0x00U);
    EXPECT_EQ(static_cast<uint8_t>(wire[3]), 0x04U);

    PacketParser parser({.enable_packet = true, .enable_channel = false}, 64U);
    uint8_t got_ch = 0;
    std::vector<std::byte> got_body;
    ASSERT_TRUE(parser.Feed(wire, [&](uint8_t ch, std::span<const std::byte> body) {
      got_ch = ch;
      got_body.assign(body.begin(), body.end());
    }));
    EXPECT_EQ(got_ch, kChannelInvalid);
    EXPECT_EQ(got_body, payload);
  }

  // 1-byte mode (enable_packet=false, enable_channel=true)
  {
    std::vector<std::byte> wire;
    ASSERT_TRUE(
        EncodeFrame({.enable_packet = false, .enable_channel = true}, 0x2AU, payload, wire));
    ASSERT_EQ(wire.size(), 5U);
    EXPECT_EQ(static_cast<uint8_t>(wire[0]), 0x2AU);

    PacketParser parser({.enable_packet = false, .enable_channel = true}, 64U);
    uint8_t got_ch = 0;
    std::vector<std::byte> got_body;
    ASSERT_TRUE(parser.Feed(wire, [&](uint8_t ch, std::span<const std::byte> body) {
      got_ch = ch;
      got_body.assign(body.begin(), body.end());
    }));
    EXPECT_EQ(got_ch, 0x2AU);
    EXPECT_EQ(got_body, payload);
  }

  // 0-byte mode (enable_packet=false, enable_channel=false)
  {
    std::vector<std::byte> wire;
    ASSERT_TRUE(
        EncodeFrame({.enable_packet = false, .enable_channel = false}, 0x2AU, payload, wire));
    EXPECT_EQ(wire, payload);

    PacketParser parser({.enable_packet = false, .enable_channel = false}, 64U);
    uint8_t got_ch = 0;
    std::vector<std::byte> got_body;
    ASSERT_TRUE(parser.Feed(wire, [&](uint8_t ch, std::span<const std::byte> body) {
      got_ch = ch;
      got_body.assign(body.begin(), body.end());
    }));
    EXPECT_EQ(got_ch, kChannelInvalid);
    EXPECT_EQ(got_body, payload);
  }
}

TEST(FramingGoldenTest, RejectsZeroLengthAndOversizedPayload) {
  std::vector<std::byte> wire;
  EXPECT_FALSE(EncodeFrame({.enable_packet = true, .enable_channel = true}, 0U, {}, wire));

  // Zero-length frame in PacketParser triggers fatal error
  {
    const std::array<std::byte, 5> zero_hdr = {
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
    PacketParser parser({.enable_packet = true, .enable_channel = true}, 64U);
    EXPECT_FALSE(parser.Feed(zero_hdr, [](uint8_t, std::span<const std::byte>) {}));
    EXPECT_TRUE(parser.HasError());
  }

  // Over-32MiB frame (0x02000001) triggers fatal error
  {
    const std::array<std::byte, 5> huge_hdr = {
        std::byte{0x01}, std::byte{0x02}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
    PacketParser parser({.enable_packet = true, .enable_channel = true}, 64U);
    EXPECT_FALSE(parser.Feed(huge_hdr, [](uint8_t, std::span<const std::byte>) {}));
    EXPECT_TRUE(parser.HasError());
  }
}

TEST(FramingGoldenTest, Prc1Hello17ByteAnd16ByteGoldenVectors) {
  constexpr uint64_t kToken = 0x0102030405060708ULL;

  // 17-byte channel_flag == true golden vector
  const auto hello17 = BuildPrc1Hello(/*channel_flag=*/true, kToken);
  const std::array<uint8_t, 17> expected17 = {
      0xFE, 0x00, 0x00, 0x00, 0x0C, 0x50, 0x52, 0x43, 0x31,
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
  };
  ASSERT_EQ(hello17.size(), expected17.size());
  for (size_t i = 0; i < expected17.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(hello17[i]), expected17[i]) << "at byte " << i;
  }

  uint64_t out_token = 0;
  size_t out_len = 0;
  for (size_t partial = 0; partial < hello17.size(); ++partial) {
    EXPECT_EQ(ClassifyHelloPrefix(std::span<const std::byte>(hello17.data(), partial), &out_token,
                                  &out_len),
              HelloClassification::kIncomplete);
  }
  EXPECT_EQ(ClassifyHelloPrefix(hello17, &out_token, &out_len), HelloClassification::kMatched);
  EXPECT_EQ(out_token, kToken);
  EXPECT_EQ(out_len, 17U);

  // 16-byte channel_flag == false golden vector
  const auto hello16 = BuildPrc1Hello(/*channel_flag=*/false, kToken);
  const std::array<uint8_t, 16> expected16 = {
      0x00, 0x00, 0x00, 0x0C, 0x50, 0x52, 0x43, 0x31,
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
  };
  ASSERT_EQ(hello16.size(), expected16.size());
  for (size_t i = 0; i < expected16.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(hello16[i]), expected16[i]) << "at byte " << i;
  }

  out_token = 0;
  out_len = 0;
  EXPECT_EQ(ClassifyHelloPrefix(hello16, &out_token, &out_len), HelloClassification::kMatched);
  EXPECT_EQ(out_token, kToken);
  EXPECT_EQ(out_len, 16U);

  // Non-hello traffic (e.g. legacy channel 0 RPC frame) -> kNotHello
  const std::array<std::byte, 6> legacy = {
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x10}, std::byte{0x30}};
  EXPECT_EQ(ClassifyHelloPrefix(legacy, &out_token, &out_len), HelloClassification::kNotHello);
}

TEST(FramingGoldenTest, EncodeFrameHeaderAndZeroCopyParserEdgeCases) {
  // 1. Direct EncodeFrameHeader parity across all 4 framing modes + error rejections.
  {
    std::array<std::byte, 5> hdr{};
    uint8_t hdr_len = 0U;
    ASSERT_TRUE(EncodeFrameHeader({.enable_packet = true, .enable_channel = true}, 0x09U, 0x1234U,
                                  hdr, &hdr_len));
    EXPECT_EQ(hdr_len, 5U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[0]), 0x09U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[1]), 0x00U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[2]), 0x00U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[3]), 0x12U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[4]), 0x34U);

    ASSERT_TRUE(EncodeFrameHeader({.enable_packet = true, .enable_channel = false}, 0x09U, 0x0102U,
                                  hdr, &hdr_len));
    EXPECT_EQ(hdr_len, 4U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[2]), 0x01U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[3]), 0x02U);

    ASSERT_TRUE(EncodeFrameHeader({.enable_packet = false, .enable_channel = true}, 0x7EU, 12U, hdr,
                                  &hdr_len));
    EXPECT_EQ(hdr_len, 1U);
    EXPECT_EQ(static_cast<uint8_t>(hdr[0]), 0x7EU);

    ASSERT_TRUE(EncodeFrameHeader({.enable_packet = false, .enable_channel = false}, 0x7EU, 12U,
                                  hdr, &hdr_len));
    EXPECT_EQ(hdr_len, 0U);

    EXPECT_FALSE(
        EncodeFrameHeader({.enable_packet = true, .enable_channel = true}, 1U, 0U, hdr, &hdr_len));
    EXPECT_FALSE(EncodeFrameHeader({.enable_packet = true, .enable_channel = true}, 1U,
                                   kMaxPacketPayloadBytes + 1U, hdr, &hdr_len));
    EXPECT_TRUE(
        EncodeFrameHeader({.enable_packet = true, .enable_channel = true}, 1U, 4U, hdr, nullptr));
  }

  // 2. Build a 48-frame mixed-size stream and feed through zero-copy fast path + prime chunking.
  const FramingMode mode{.enable_packet = true, .enable_channel = true};
  std::vector<std::pair<uint8_t, std::vector<std::byte>>> expected_frames;
  std::vector<std::byte> wire_stream;
  for (size_t i = 0U; i < 48U; ++i) {
    const uint8_t ch = static_cast<uint8_t>(i % 7U);
    const size_t len = (i % 5U == 0U) ? 1U : ((i * 37U) % 257U + 3U);
    std::vector<std::byte> body(len);
    for (size_t j = 0U; j < len; ++j) {
      body[j] = static_cast<std::byte>((i * 13U + j * 7U) & 0xFFU);
    }
    std::vector<std::byte> framed;
    ASSERT_TRUE(EncodeFrame(mode, ch, body, framed));
    wire_stream.insert(wire_stream.end(), framed.begin(), framed.end());
    expected_frames.emplace_back(ch, std::move(body));
  }

  // Single contiguous chunk (pure zero-copy fast path) + odd/prime splits exercising slow->fast.
  for (size_t chunk_sz : {wire_stream.size(), size_t{1U}, size_t{2U}, size_t{3U}, size_t{7U},
                          size_t{19U}, size_t{61U}, size_t{251U}}) {
    PacketParser parser(mode, 64U);
    std::vector<std::pair<uint8_t, std::vector<std::byte>>> got;
    for (size_t pos = 0U; pos < wire_stream.size(); pos += chunk_sz) {
      const size_t n = std::min(chunk_sz, wire_stream.size() - pos);
      ASSERT_TRUE(parser.Feed(std::span<const std::byte>(wire_stream.data() + pos, n),
                              [&](uint8_t ch, std::span<const std::byte> payload) {
                                got.emplace_back(ch, std::vector<std::byte>(payload.begin(),
                                                                            payload.end()));
                              }))
          << "chunk_sz=" << chunk_sz << " pos=" << pos;
    }
    EXPECT_EQ(parser.BufferedBytes(), 0U) << "chunk_sz=" << chunk_sz;
    ASSERT_EQ(got.size(), expected_frames.size()) << "chunk_sz=" << chunk_sz;
    for (size_t i = 0U; i < expected_frames.size(); ++i) {
      EXPECT_EQ(got[i].first, expected_frames[i].first) << "chunk_sz=" << chunk_sz << " i=" << i;
      EXPECT_EQ(got[i].second, expected_frames[i].second) << "chunk_sz=" << chunk_sz << " i=" << i;
    }
  }

  // 3. Re-entrant Reset() inside callback mid-batch cleanly aborts remaining batch & recovers.
  {
    PacketParser parser(mode, 64U);
    size_t count = 0U;
    ASSERT_TRUE(parser.Feed(wire_stream, [&](uint8_t, std::span<const std::byte>) {
      count += 1U;
      if (count == 2U) {
        parser.Reset();
      }
    }));
    EXPECT_EQ(count, 2U);
    EXPECT_EQ(parser.BufferedBytes(), 0U);
    EXPECT_FALSE(parser.HasError());

    // Parser must accept fresh frames immediately after re-entrant Reset().
    std::vector<std::byte> fresh_wire;
    const auto fresh_payload = BytesFromString("post_reset_ok");
    ASSERT_TRUE(EncodeFrame(mode, 3U, fresh_payload, fresh_wire));
    std::vector<std::byte> got_fresh;
    uint8_t got_ch = 0U;
    ASSERT_TRUE(parser.Feed(fresh_wire, [&](uint8_t ch, std::span<const std::byte> body) {
      got_ch = ch;
      got_fresh.assign(body.begin(), body.end());
    }));
    EXPECT_EQ(got_ch, 3U);
    EXPECT_EQ(got_fresh, fresh_payload);
  }

  // 4. Split invalid header across slow->fast boundary still sets error cleanly.
  {
    PacketParser parser(mode, 64U);
    const std::array<std::byte, 2> bad_part1 = {std::byte{0x02}, std::byte{0x02}};
    const std::array<std::byte, 3> bad_part2 = {std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
    ASSERT_TRUE(parser.Feed(bad_part1, [](uint8_t, std::span<const std::byte>) {}));
    EXPECT_EQ(parser.BufferedBytes(), 2U);
    EXPECT_FALSE(parser.Feed(bad_part2, [](uint8_t, std::span<const std::byte>) {}));
    EXPECT_TRUE(parser.HasError());
  }
}

TEST(TransportLogicTest, DropQueuedMediaPurgesOnlyDroppableNonRapVideo) {
  std::deque<TcpPendingSend> queue;
  // Index 0: in-flight droppable non-RAP video -> MUST be preserved when skip_front == true
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(100U),
      .sent_offset = 10U,
      .enqueue_ts_ms = 1000,
      .channel = 1U,
      .media_metadata = {
          .media_type = 2U, .frame_index = 1U, .droppable = true, .is_closed_rap = false},
  });
  // Index 1: control frame -> keep
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(50U),
      .sent_offset = 0U,
      .enqueue_ts_ms = 1010,
      .channel = 0U,
      .media_metadata = {
          .media_type = 0U, .frame_index = 0U, .droppable = true, .is_closed_rap = false},
  });
  // Index 2: droppable non-RAP P-frame -> DROP (age 80ms)
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(2000U),
      .sent_offset = 0U,
      .enqueue_ts_ms = 1020,
      .channel = 1U,
      .media_metadata = {
          .media_type = 2U, .frame_index = 2U, .droppable = true, .is_closed_rap = false},
  });
  // Index 3: closed-RAP IDR keyframe -> KEEP
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(5000U),
      .sent_offset = 0U,
      .enqueue_ts_ms = 1030,
      .channel = 1U,
      .media_metadata = {
          .media_type = 2U, .frame_index = 3U, .droppable = true, .is_closed_rap = true},
  });
  // Index 4: non-droppable video -> KEEP
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(300U),
      .sent_offset = 0U,
      .enqueue_ts_ms = 1040,
      .channel = 1U,
      .media_metadata = {
          .media_type = 2U, .frame_index = 4U, .droppable = false, .is_closed_rap = false},
  });
  // Index 5: droppable non-RAP P-frame -> DROP (age 50ms)
  queue.push_back(TcpPendingSend{
      .wire_bytes = std::make_shared<std::vector<std::byte>>(1500U),
      .sent_offset = 0U,
      .enqueue_ts_ms = 1050,
      .channel = 1U,
      .media_metadata = {
          .media_type = 2U, .frame_index = 5U, .droppable = true, .is_closed_rap = false},
  });

  const auto res = DropQueuedMedia(queue, /*skip_front=*/true, /*now_ms=*/1100);
  EXPECT_EQ(res.dropped_packets, 2U);
  EXPECT_EQ(res.dropped_frames, 2U);
  EXPECT_EQ(res.dropped_bytes, 3500U);
  EXPECT_EQ(res.max_dropped_age_ms, 80);
  ASSERT_EQ(queue.size(), 4U);
  EXPECT_EQ(queue[0].media_metadata.frame_index, 1U);  // In-flight front kept
  EXPECT_EQ(queue[1].channel, 0U);                     // Control kept
  EXPECT_EQ(queue[2].media_metadata.frame_index, 3U);  // IDR kept
  EXPECT_EQ(queue[3].media_metadata.frame_index, 4U);  // Non-droppable kept
}

TEST(TransportLogicTest, LinuxTransientErrorsAndWatchdogNonTransient) {
  for (int err : {EPIPE, ENETDOWN, ENETUNREACH, ECONNABORTED, ECONNRESET, ENOTCONN, ETIMEDOUT,
                  EHOSTDOWN, EHOSTUNREACH, ECANCELED}) {
    EXPECT_TRUE(IsTransientNetworkError(std::error_code(err, std::generic_category())))
        << "errno=" << err;
  }
  EXPECT_TRUE(IsTransientNetworkError(boost::asio::error::eof));
  EXPECT_FALSE(IsTransientNetworkError(std::error_code(EINVAL, std::generic_category())));
  // Synthetic watchdog error_code(123, generic_category()) MUST NEVER be transient.
  EXPECT_FALSE(IsTransientNetworkError(MakeWatchdogNoDataError(), false));
  EXPECT_FALSE(IsTransientNetworkError(MakeWatchdogNoDataError(), true));
}

TEST(TransportLogicTest, LocalInterfacesAndIpsNoLeak) {
  const auto all_ifaces = GetLocalInterfaces(/*include_virtual=*/true);
  bool found_lo = false;
  for (const auto& info : all_ifaces) {
    if (info.ipv4 == "127.0.0.1") {
      found_lo = true;
    }
  }
  EXPECT_TRUE(found_lo);

  const auto phys_ifaces = GetLocalInterfaces(/*include_virtual=*/false);
  const auto phys_ips = GetLocalIps(/*include_virtual=*/false);
  EXPECT_EQ(phys_ifaces.size(), phys_ips.size());
  for (const auto& info : phys_ifaces) {
    EXPECT_NE(info.ipv4, "127.0.0.1");
    // Case-insensitive virtual/VPN interface filtering (e.g. FlClash, docker0, br-*).
    EXPECT_NE(info.name, "FlClash");
    EXPECT_NE(info.name, "docker0");
  }

  const auto bcasts = GetLocalBroadcastAddresses(/*include_virtual=*/false);
  std::set<std::string> unique_bcasts(bcasts.begin(), bcasts.end());
  EXPECT_EQ(unique_bcasts.size(), bcasts.size());
  for (const auto& bcast : bcasts) {
    EXPECT_FALSE(bcast.empty());
    EXPECT_NE(bcast, "0.0.0.0");
    EXPECT_FALSE(bcast.starts_with("127."));
    EXPECT_FALSE(bcast.starts_with("198.18."));
  }

  EXPECT_TRUE(IsVirtualInterfaceName("FlClash"));
  EXPECT_TRUE(IsVirtualInterfaceName("docker0"));
  EXPECT_TRUE(IsVirtualInterfaceName("tun0"));
  EXPECT_FALSE(IsVirtualInterfaceName("wlp7s0"));
  EXPECT_FALSE(IsVirtualInterfaceName("eth0"));
  (void)GetDefaultRouteInterface();
}

TEST(TransportLogicTest, WirelessSysfsDirSupportsWextAndWextLessKernels) {
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("openpico_sysfs_net_test_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  ASSERT_TRUE(std::filesystem::create_directories(root));
  struct DirCleanup {
    std::filesystem::path dir;
    ~DirCleanup() {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(dir, cleanup_ec);
    }
  } cleanup{root};

  EXPECT_FALSE(IsWirelessSysfsDir({}));
  EXPECT_FALSE(IsWirelessSysfsDir(root / "nonexistent_nic"));

  // 1. Wired ethernet sysfs dir: no wireless/, no phy80211/, plain uevent.
  const auto wired_dir = root / "enp4s0";
  ASSERT_TRUE(std::filesystem::create_directories(wired_dir));
  {
    std::ofstream uevent(wired_dir / "uevent");
    uevent << "INTERFACE=enp4s0\nIFINDEX=2\n";
  }
  EXPECT_FALSE(IsWirelessSysfsDir(wired_dir));

  // 2. Legacy WEXT wireless sysfs dir (wireless/ exists).
  const auto wext_dir = root / "wlan_wext";
  ASSERT_TRUE(std::filesystem::create_directories(wext_dir / "wireless"));
  EXPECT_TRUE(IsWirelessSysfsDir(wext_dir));

  // 3. Modern WEXT-less kernel (phy80211/ exists, wireless/ absent).
  const auto phy_dir = root / "wlp3s0_phy";
  ASSERT_TRUE(std::filesystem::create_directories(phy_dir / "phy80211"));
  EXPECT_TRUE(IsWirelessSysfsDir(phy_dir));

  // 4. Modern WEXT-less kernel (uevent DEVTYPE=wlan, no wireless/ or phy80211/).
  const auto uevent_dir = root / "wlp4s0_uevent";
  ASSERT_TRUE(std::filesystem::create_directories(uevent_dir));
  {
    std::ofstream uevent(uevent_dir / "uevent");
    uevent << "DEVTYPE=wlan\nINTERFACE=wlp4s0\nIFINDEX=3\n";
  }
  EXPECT_TRUE(IsWirelessSysfsDir(uevent_dir));

  // 5. CRLF uevent line still matches exact DEVTYPE=wlan.
  const auto crlf_dir = root / "wlp5s0_crlf";
  ASSERT_TRUE(std::filesystem::create_directories(crlf_dir));
  {
    std::ofstream uevent(crlf_dir / "uevent", std::ios::binary);
    uevent << "INTERFACE=wlp5s0\r\nDEVTYPE=wlan\r\n";
  }
  EXPECT_TRUE(IsWirelessSysfsDir(crlf_dir));

  // 6. Non-exact DEVTYPE values must NOT false-positive as wireless.
  const auto non_wlan_dir = root / "br_not_wlan";
  ASSERT_TRUE(std::filesystem::create_directories(non_wlan_dir));
  {
    std::ofstream uevent(non_wlan_dir / "uevent");
    uevent << "DEVTYPE=wlan_bridge\nFOO_DEVTYPE=wlan\nDEVTYPE=bridge\nDEVTYPE=vlan\n";
  }
  EXPECT_FALSE(IsWirelessSysfsDir(non_wlan_dir));
}

TEST(TransportLogicTest, VirtualInterfaceFilterCoversVpnsContainersAndPreservesPhysicalNics) {
  const std::array<std::string_view, 34> kExpectedVirtual = {
      "lo",         "tun0",        "tap0",        "wg0",           "utun3",
      "docker0",    "br-1234abcd", "virbr0",      "lxcbr0",        "lxdbr0",
      "podman0",    "veth9a8b",    "cni0",        "flannel.1",     "kube-ipvs0",
      "FlClash",    "clash0",      "mihomo",      "tailscale0",    "zt012345",
      "nordlynx",   "Mullvad-US",  "proton0",     "singbox_tun",   "sing-box",
      "xray0",      "v2ray_tun",   "nekoray-tun", "Meta",          "warp0",
      "Cloudflare", "cscotun0",    "ppp0",        "vboxnet0",
  };
  for (std::string_view name : kExpectedVirtual) {
    EXPECT_TRUE(IsVirtualInterfaceName(name)) << "expected virtual: " << name;
  }

  const std::array<std::string_view, 11> kMoreVirtual = {
      "vmnet8",  "incusbr0", "waydroid0", "anbox0",  "cilium_host", "cali1234",
      "weave",   "dummy0",   "sit0",      "ip6tnl0", "gre0",
  };
  for (std::string_view name : kMoreVirtual) {
    EXPECT_TRUE(IsVirtualInterfaceName(name)) << "expected virtual: " << name;
  }

  const std::array<std::string_view, 15> kPhysicalNics = {
      "",         "eth0",     "eth1",            "enp4s0",   "eno1",
      "ens33",    "enx001122334455", "wlan0",    "wlp3s0",   "wlo1",
      "wlx001122334455", "usb0",     "rndis0",   "wwan0",    "bond0",
  };
  for (std::string_view name : kPhysicalNics) {
    EXPECT_FALSE(IsVirtualInterfaceName(name)) << "expected physical: " << name;
  }
}

TEST(RateStatisticsTest, SlidingWindowAndWp5Scale) {
  RateStatistics bps(1000, 8000.0F);
  EXPECT_FALSE(bps.Rate(1000).has_value());
  EXPECT_EQ(bps.RateOrSentinel(1000), RateStatistics::kInvalidRate);

  // Feed 1000 bytes every 100 ms over 1000 ms => 10,000 B/s = 80,000 bps.
  for (int64_t t = 100; t <= 1000; t += 100) {
    bps.Update(1000, t);
  }
  const auto rate = bps.Rate(1000);
  ASSERT_TRUE(rate.has_value());
  EXPECT_GE(*rate, 75000U);
  EXPECT_LE(*rate, 90000U);

  // Advance past window -> expired
  EXPECT_FALSE(bps.Rate(2500).has_value());

  // WP-5 scale = 7.8125f (1000/128 -> kbps from bytes)
  RateStatistics kbps(1000, 7.8125F);
  for (int64_t t = 100; t <= 1000; t += 100) {
    kbps.Update(12800, t);  // 128,000 B/s = 1000 kbps
  }
  const auto krate = kbps.Rate(1000);
  ASSERT_TRUE(krate.has_value());
  EXPECT_GE(*krate, 950U);
  EXPECT_LE(*krate, 1150U);
}

TEST(SharedSingleBufferTest, FixedOffsetReadWriteAndCleanUnlink) {
  const std::string shm_name = "openpico_test_shm_" + std::to_string(::getpid());
  SharedSingleBuffer::Unlink(shm_name);

  SharedSingleBuffer shm;
  ASSERT_TRUE(shm.Init(shm_name, 256U));

  const auto msg = BytesFromString("OFFSET_BUG_FIXED!");
  // Upstream macOS SharedSingleBufferImpl broke when offset > 0; verify our clean fix works!
  const ptrdiff_t written = shm.Write(64U, msg);
  ASSERT_EQ(written, static_cast<ptrdiff_t>(msg.size()));

  std::vector<std::byte> readback(msg.size());
  const ptrdiff_t nread = shm.Read(64U, readback);
  ASSERT_EQ(nread, static_cast<ptrdiff_t>(msg.size()));
  EXPECT_EQ(readback, msg);

  // Out-of-bounds offset fails cleanly
  EXPECT_EQ(shm.Write(256U, msg), -1);
  EXPECT_EQ(shm.Read(256U, readback), -1);

  shm.ResetAndUnlink();
  EXPECT_FALSE(shm.IsInitialized());
}

TEST(TransportFactoryTest, UnsupportedTypesReturnNullptr) {
  EXPECT_EQ(ToString(TransportType::kTcp), "tcp");
  EXPECT_EQ(ToString(TransportType::kUdp), "udp");
  EXPECT_EQ(ToString(TransportType::kAoa), "aoa");
  EXPECT_EQ(ToString(TransportType::kUsb), "usb");
  EXPECT_EQ(ToString(TransportType::kDomain), "domain");
  EXPECT_EQ(ToString(TransportType::kLocalStream), "local_stream");

  for (TransportType t : {TransportType::kUdp, TransportType::kAoa, TransportType::kFileDescriptor,
                          TransportType::kBinder}) {
    TransportServerConfig cfg{};
    cfg.type = t;
    EXPECT_EQ(CreateTransportServer(cfg), nullptr);
  }
  for (TransportType t : {TransportType::kUdp, TransportType::kAoa, TransportType::kFileDescriptor,
                          TransportType::kUsb, TransportType::kBinder}) {
    TransportClientConfig cfg{};
    cfg.type = t;
    EXPECT_EQ(CreateTransportClient(cfg), nullptr);
  }
  for (TransportType t : {TransportType::kTcp, TransportType::kAoa, TransportType::kUsb,
                          TransportType::kDomain, TransportType::kLocalStream}) {
    TransportSessionConfig cfg{};
    cfg.type = t;
    EXPECT_EQ(CreateTransportSession(cfg), nullptr);
  }
}

TEST(Usb2FilterTest, Exact30EntryAllowlistProductFilterAndFaultMap) {
  EXPECT_EQ(kDefaultUsbDeviceDescriptorInfoList.size(), 30U);

  uint8_t iface = 99U;
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00c0U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 0U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00cbU, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 0U);
  // 0x2d40:0x00cc is intentionally omitted in ps_server:0x1003f0820!
  EXPECT_FALSE(MatchesUsbAllowlist(0x2d40U, 0x00ccU, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00cdU, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 0U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00d8U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 0U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00b4U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 0U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x2d40U, 0x00b7U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 1U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x05c6U, 0x9101U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 1U);
  EXPECT_TRUE(MatchesUsbAllowlist(0x05c6U, 0x9102U, kDefaultUsbDeviceDescriptorInfoList, &iface));
  EXPECT_EQ(iface, 1U);
  EXPECT_FALSE(MatchesUsbAllowlist(0x18d1U, 0x2d00U, kDefaultUsbDeviceDescriptorInfoList, &iface));

  EXPECT_TRUE(MatchesPicoProductString("PICO 4 Ultra SWAN"));
  EXPECT_TRUE(MatchesPicoProductString("PICO Space Pro"));
  EXPECT_TRUE(MatchesPicoProductString("swan_hmd"));
  EXPECT_FALSE(MatchesPicoProductString("Generic Android ADB"));
  EXPECT_FALSE(MatchesPicoProductString(""));

  // Fault code mappings (WP-2 §4.5)
  EXPECT_EQ(MapLibusbTransferStatusToFault(0, true), 0);
  EXPECT_EQ(MapLibusbTransferStatusToFault(1, true), kUsbFaultRecvError);
  EXPECT_EQ(MapLibusbTransferStatusToFault(1, false), kUsbFaultSendError);
  EXPECT_EQ(MapLibusbTransferStatusToFault(2, true), kUsbFaultTimeout);
  EXPECT_EQ(MapLibusbTransferStatusToFault(3, true), kUsbFaultCancelled);
  EXPECT_EQ(MapLibusbTransferStatusToFault(3, false), 0);
  EXPECT_EQ(MapLibusbTransferStatusToFault(4, true), kUsbFaultStall);
  EXPECT_EQ(MapLibusbTransferStatusToFault(5, true), kUsbFaultNoDevice);
  EXPECT_EQ(MapLibusbTransferStatusToFault(6, true), kUsbFaultOverflow);

  EXPECT_EQ(MapLibusbErrorToFault(-1), kUsbFaultIo);
  EXPECT_EQ(MapLibusbErrorToFault(-2), kUsbFaultInvalidParam);
  EXPECT_EQ(MapLibusbErrorToFault(-3), kUsbFaultAccess);
  EXPECT_EQ(MapLibusbErrorToFault(-4), kUsbFaultNoDevice);
  EXPECT_EQ(MapLibusbErrorToFault(-5), kUsbFaultNotFound);
  EXPECT_EQ(MapLibusbErrorToFault(-6), kUsbFaultBusy);
  EXPECT_EQ(MapLibusbErrorToFault(-7), kUsbFaultTimeout);
  EXPECT_EQ(MapLibusbErrorToFault(-8), kUsbFaultOverflow);
  EXPECT_EQ(MapLibusbErrorToFault(-9), kUsbFaultStall);
}

}  // namespace
}  // namespace openpico::base
