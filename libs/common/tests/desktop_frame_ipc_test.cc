#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "openpico/base/unique_handle.h"
#include "openpico/common/desktop_frame_ipc.h"

namespace openpico::common {
namespace {

using namespace std::chrono_literals;

std::atomic<uint64_t> g_sock_seq{0};

std::string MakeTempFrameSocket(std::string_view tag) {
  const uint64_t seq = g_sock_seq.fetch_add(1U, std::memory_order_relaxed);
  return "/tmp/openpico_frame_ipc_test_" + std::string(tag) + "_" + std::to_string(::getpid()) +
         "_" + std::to_string(seq) + ".sock";
}

std::vector<uint8_t> MakePatternBgra(uint32_t width, uint32_t height, uint32_t stride,
                                     uint8_t seed) {
  std::vector<uint8_t> buf(static_cast<size_t>(stride) * height, 0U);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const size_t idx = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4U;
      buf[idx + 0U] = static_cast<uint8_t>((seed + x) & 0xFFU);
      buf[idx + 1U] = static_cast<uint8_t>((seed + y) & 0xFFU);
      buf[idx + 2U] = static_cast<uint8_t>((seed + x + y) & 0xFFU);
      buf[idx + 3U] = 0xFFU;
    }
  }
  return buf;
}

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 2000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

base::UniqueFd ConnectRawSeqPacket(const std::string& path) {
  base::UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  if (!fd.Valid()) {
    return {};
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.data(), path.size());
  const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1U);
  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), len) != 0) {
    return {};
  }
  return fd;
}

bool SendRawPacket(int sock_fd, const void* data, size_t len, int optional_fd = -1) {
  iovec iov{};
  iov.iov_base = const_cast<void*>(data);
  iov.iov_len = len;
  msghdr hdr{};
  hdr.msg_iov = &iov;
  hdr.msg_iovlen = 1U;
  alignas(cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int))];
  if (optional_fd >= 0) {
    std::memset(cmsg_buf, 0, sizeof(cmsg_buf));
    hdr.msg_control = cmsg_buf;
    hdr.msg_controllen = sizeof(cmsg_buf);
    cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &optional_fd, sizeof(int));
  }
  return ::sendmsg(sock_fd, &hdr, MSG_NOSIGNAL) == static_cast<ssize_t>(len);
}

struct RawTestPool {
  base::UniqueFd fd;
  uint8_t* mapped = nullptr;
  size_t total_bytes = 0U;

  RawTestPool() = default;
  RawTestPool(const RawTestPool&) = delete;
  RawTestPool& operator=(const RawTestPool&) = delete;
  RawTestPool(RawTestPool&& other) noexcept
      : fd(std::move(other.fd)),
        mapped(std::exchange(other.mapped, nullptr)),
        total_bytes(std::exchange(other.total_bytes, 0U)) {}
  RawTestPool& operator=(RawTestPool&& other) noexcept {
    if (this != &other) {
      if (mapped != nullptr && total_bytes > 0U) {
        (void)::munmap(mapped, total_bytes);
      }
      fd = std::move(other.fd);
      mapped = std::exchange(other.mapped, nullptr);
      total_bytes = std::exchange(other.total_bytes, 0U);
    }
    return *this;
  }

  ~RawTestPool() {
    if (mapped != nullptr && total_bytes > 0U) {
      (void)::munmap(mapped, total_bytes);
    }
  }
};

RawTestPool CreateRawPool(uint32_t slot_count, uint64_t slot_size, bool allow_sealing,
                          int seals_to_add, uint32_t header_magic = kFramePoolHeaderMagic) {
  RawTestPool pool;
  pool.total_bytes = static_cast<size_t>(kFramePoolHeaderBytes + slot_count * slot_size);
  const unsigned int flags = MFD_CLOEXEC | (allow_sealing ? MFD_ALLOW_SEALING : 0U);
  pool.fd = base::UniqueFd(::memfd_create("raw-test-pool", flags));
  if (!pool.fd.Valid()) {
    return pool;
  }
  if (::ftruncate(pool.fd.Get(), static_cast<off_t>(pool.total_bytes)) != 0) {
    pool.fd.Reset();
    return pool;
  }
  if (seals_to_add != 0) {
    if (::fcntl(pool.fd.Get(), F_ADD_SEALS, seals_to_add) != 0) {
      pool.fd.Reset();
      return pool;
    }
  }
  void* ptr =
      ::mmap(nullptr, pool.total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, pool.fd.Get(), 0);
  if (ptr == MAP_FAILED) {
    pool.fd.Reset();
    return pool;
  }
  pool.mapped = static_cast<uint8_t*>(ptr);
  auto* hdr = reinterpret_cast<FramePoolHeader*>(pool.mapped);
  hdr->magic = header_magic;
  hdr->version = kFrameIpcVersion;
  hdr->slot_count = slot_count;
  return pool;
}

TEST(DesktopFrameIpcTest, HeaderLayoutAndDefaultPath) {
  static_assert(sizeof(FrameIpcMessage) == 64U);
  static_assert(kDefaultFramePoolSlotCount == 4U);
  static_assert(MakeSlotCtrl(42U, FrameSlotState::kReady) == ((42ULL << 2U) | 2ULL));
  static_assert(SlotCtrlGen(MakeSlotCtrl(42U, FrameSlotState::kReading)) == 42U);
  static_assert(SlotCtrlState(MakeSlotCtrl(42U, FrameSlotState::kReading)) ==
                FrameSlotState::kReading);

  const auto reg = FrameIpcMessage::MakeRegisterShmPool(7U, 4U, 8294400ULL, 1920U, 1080U, 7680U,
                                                        kFrameFourccArgb8888, 281474976710657ULL);
  EXPECT_TRUE(reg.HasValidHeader());
  EXPECT_EQ(reg.MessageType(), FrameIpcMessageType::kRegisterShmPool);
  EXPECT_EQ(reg.PoolId(), 7U);
  EXPECT_EQ(reg.SlotCount(), 4U);
  EXPECT_EQ(reg.SlotSize(), 8294400ULL);
  EXPECT_EQ(reg.display_id, 281474976710657ULL);

  const auto ready = FrameIpcMessage::MakeShmSlotReady(562949953449984ULL, 123456ULL, 42ULL, 1280U,
                                                       720U, 5120U, 7U, 2U, kFrameFourccXrgb8888,
                                                       3686400ULL);
  EXPECT_TRUE(ready.HasValidHeader());
  EXPECT_EQ(ready.MessageType(), FrameIpcMessageType::kShmSlotReady);
  EXPECT_EQ(ready.PoolId(), 7U);
  EXPECT_EQ(ready.SlotIndex(), 2U);
  EXPECT_EQ(ready.SizeBytes(), 3686400ULL);

  const auto dma = FrameIpcMessage::MakeDmaBufFrame(1ULL, 999ULL, 5ULL, 640U, 480U, 2560U,
                                                    kFrameFourccArgb8888, 0x0102030405060708ULL,
                                                    1228800ULL);
  EXPECT_TRUE(dma.HasValidHeader());
  EXPECT_EQ(dma.MessageType(), FrameIpcMessageType::kDmaBufFrame);
  EXPECT_EQ(dma.DrmModifier(), 0x0102030405060708ULL);
  EXPECT_EQ(dma.SizeBytes(), 1228800ULL);

  const std::string def_path = DefaultFrameSocketPath();
  EXPECT_FALSE(def_path.empty());
  EXPECT_LT(def_path.size(), sizeof(sockaddr_un::sun_path));
}

TEST(DesktopFrameIpcTest, BgraQuadBufferRoundTripAcrossSlotsAndMultiDisplay) {
  const std::string sock = MakeTempFrameSocket("bgra");
  struct CapturedCopy {
    uint64_t display_id = 0;
    uint64_t timestamp_ms = 0;
    uint64_t frame_index = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t fourcc = 0;
    std::vector<uint8_t> pixels;
  };
  std::mutex rec_mtx;
  std::vector<CapturedCopy> received;

  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    EXPECT_FALSE(frame.IsDmaBuf());
    EXPECT_EQ(frame.dmabuf_fd, -1);
    CapturedCopy copy{
        .display_id = frame.display_id,
        .timestamp_ms = frame.timestamp_ms,
        .frame_index = frame.frame_index,
        .width = frame.width,
        .height = frame.height,
        .stride = frame.stride,
        .fourcc = frame.fourcc,
        .pixels = std::vector<uint8_t>(frame.bgra_view.begin(), frame.bgra_view.end()),
    };
    std::lock_guard<std::mutex> lock(rec_mtx);
    received.push_back(std::move(copy));
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.reconnect_backoff = 10ms;
  DesktopFrameIpcClient client(cfg);

  constexpr uint64_t kPhysDisplayId = 281474976710657ULL;
  constexpr uint64_t kVirtDisplayId = 562949953449984ULL;

  // Send 8 frames across 4 slots (wrapping twice) on two displays of different resolutions.
  std::vector<std::vector<uint8_t>> expected_pixels;
  for (uint64_t i = 0; i < 8U; ++i) {
    const bool virt = (i % 2U == 1U);
    const uint64_t disp = virt ? kVirtDisplayId : kPhysDisplayId;
    const uint32_t w = virt ? 64U : 96U;
    const uint32_t h = virt ? 48U : 54U;
    const uint32_t stride = w * 4U;
    auto px = MakePatternBgra(w, h, stride, static_cast<uint8_t>(10U + i * 17U));
    expected_pixels.push_back(px);
    ASSERT_TRUE(client.SubmitBgraFrame(disp, 1000ULL + i * 11ULL, i, w, h, stride, px));
    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(rec_mtx);
      return received.size() == i + 1U;
    }));
  }

  EXPECT_EQ(client.SentFrames(), 8U);
  EXPECT_EQ(client.DroppedFrames(), 0U);
  EXPECT_EQ(server.ReceivedFrames(), 8U);
  EXPECT_EQ(server.RejectedMessages(), 0U);
  EXPECT_EQ(server.DroppedTornFrames(), 0U);

  std::lock_guard<std::mutex> lock(rec_mtx);
  ASSERT_EQ(received.size(), 8U);
  for (size_t i = 0; i < 8U; ++i) {
    const bool virt = (i % 2U == 1U);
    EXPECT_EQ(received[i].display_id, virt ? kVirtDisplayId : kPhysDisplayId);
    EXPECT_EQ(received[i].timestamp_ms, 1000ULL + i * 11ULL);
    EXPECT_EQ(received[i].frame_index, i);
    EXPECT_EQ(received[i].width, virt ? 64U : 96U);
    EXPECT_EQ(received[i].height, virt ? 48U : 54U);
    EXPECT_EQ(received[i].pixels, expected_pixels[i]);
  }
}

TEST(DesktopFrameIpcTest, ResolutionChangeReRegistersPool) {
  const std::string sock = MakeTempFrameSocket("resize");
  std::mutex rec_mtx;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> received;

  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    received.emplace_back(frame.width,
                          std::vector<uint8_t>(frame.bgra_view.begin(), frame.bgra_view.end()));
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  DesktopFrameIpcClient client(cfg);

  struct Mode {
    uint32_t w;
    uint32_t h;
    uint32_t stride;
    uint8_t seed;
  };
  const Mode modes[] = {
      {64U, 48U, 64U * 4U, 1U},
      {128U, 96U, 128U * 4U, 2U},
      {32U, 32U, 32U * 4U + 64U, 3U},  // Padded row stride
  };

  std::vector<std::vector<uint8_t>> expected;
  for (size_t i = 0; i < 3U; ++i) {
    auto px = MakePatternBgra(modes[i].w, modes[i].h, modes[i].stride, modes[i].seed);
    expected.push_back(px);
    ASSERT_TRUE(client.SubmitBgraFrame(99ULL, 2000ULL + i, i, modes[i].w, modes[i].h,
                                       modes[i].stride, px));
  }

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(rec_mtx);
    return received.size() == 3U;
  }));

  std::lock_guard<std::mutex> lock(rec_mtx);
  for (size_t i = 0; i < 3U; ++i) {
    EXPECT_EQ(received[i].first, modes[i].w);
    EXPECT_EQ(received[i].second, expected[i]);
  }
  EXPECT_EQ(server.RejectedMessages(), 0U);
  EXPECT_EQ(server.DroppedTornFrames(), 0U);
}

TEST(DesktopFrameIpcTest, DmaBufFdPassingOwnershipAndBoundsValidation) {
  const std::string sock = MakeTempFrameSocket("dmabuf");
  constexpr size_t kMockBytes = 4096U;
  std::vector<uint8_t> mock_payload(kMockBytes);
  for (size_t i = 0; i < kMockBytes; ++i) {
    mock_payload[i] = static_cast<uint8_t>((i * 31U + 7U) & 0xFFU);
  }

  base::UniqueFd mock_dmabuf(::memfd_create("mock-dmabuf", MFD_CLOEXEC));
  ASSERT_TRUE(mock_dmabuf.Valid());
  ASSERT_EQ(::ftruncate(mock_dmabuf.Get(), static_cast<off_t>(kMockBytes)), 0);
  ASSERT_EQ(::pwrite(mock_dmabuf.Get(), mock_payload.data(), mock_payload.size(), 0),
            static_cast<ssize_t>(kMockBytes));

  std::mutex rec_mtx;
  std::atomic<int> call_num{0};
  std::vector<uint8_t> first_read;
  base::UniqueFd taken_fd;
  uint64_t got_modifier = 0U;

  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    ASSERT_TRUE(frame.IsDmaBuf());
    ASSERT_GE(frame.dmabuf_fd, 0);
    EXPECT_TRUE(frame.bgra_view.empty());
    const int n = call_num.fetch_add(1, std::memory_order_acq_rel);
    if (n == 0) {
      std::vector<uint8_t> buf(kMockBytes, 0U);
      ASSERT_EQ(::pread(frame.dmabuf_fd, buf.data(), buf.size(), 0),
                static_cast<ssize_t>(kMockBytes));
      std::lock_guard<std::mutex> lock(rec_mtx);
      first_read = std::move(buf);
      got_modifier = frame.drm_modifier;
    } else {
      base::UniqueFd owned = frame.TakeDmaBufFd();
      EXPECT_EQ(frame.dmabuf_fd, -1);
      EXPECT_FALSE(frame.IsDmaBuf());
      std::lock_guard<std::mutex> lock(rec_mtx);
      taken_fd = std::move(owned);
    }
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  DesktopFrameIpcClient client(cfg);

  // Client rejects invalid DMA-BUF bounds before sending.
  EXPECT_FALSE(client.SubmitDmaBufFrame(77ULL, 5000ULL, 0ULL, 32U, 32U, 128U, kFrameFourccArgb8888,
                                        0U, 2048U, mock_dmabuf.Get()));  // size_bytes < stride*h
  EXPECT_FALSE(client.SubmitDmaBufFrame(77ULL, 5000ULL, 0ULL, 32U, 32U, 128U, kFrameFourccArgb8888,
                                        0U, kMaxShmPoolBytes + 1U, mock_dmabuf.Get()));
  EXPECT_FALSE(client.SubmitDmaBufFrame(77ULL, 5000ULL, 0ULL, 65536U, 65536U, 262144U,
                                        kFrameFourccArgb8888, 0U, 4096U, mock_dmabuf.Get()));

  // Server also rejects malformed raw DMA-BUF frames (stride*h > size_bytes, > 256 MiB, overflow).
  base::UniqueFd raw = ConnectRawSeqPacket(sock);
  ASSERT_TRUE(raw.Valid());
  const auto dma_small = FrameIpcMessage::MakeDmaBufFrame(77ULL, 1ULL, 1ULL, 32U, 32U, 128U,
                                                          kFrameFourccArgb8888, 0U, 1024U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &dma_small, sizeof(dma_small), mock_dmabuf.Get()));
  const auto dma_huge = FrameIpcMessage::MakeDmaBufFrame(
      77ULL, 2ULL, 2ULL, 32U, 32U, 128U, kFrameFourccArgb8888, 0U, kMaxShmPoolBytes + 4096U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &dma_huge, sizeof(dma_huge), mock_dmabuf.Get()));
  const auto dma_overflow = FrameIpcMessage::MakeDmaBufFrame(
      77ULL, 3ULL, 3ULL, 65536U, 65536U, 262144U, kFrameFourccArgb8888, 0U, kMaxShmPoolBytes);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &dma_overflow, sizeof(dma_overflow), mock_dmabuf.Get()));
  ASSERT_TRUE(WaitUntil([&]() { return server.RejectedMessages() == 3U; }));

  // Valid DMA-BUF frames still succeed cleanly.
  ASSERT_TRUE(client.SubmitDmaBufFrame(77ULL, 5000ULL, 1ULL, 32U, 32U, 128U, kFrameFourccArgb8888,
                                       0x1122334455667788ULL, kMockBytes, mock_dmabuf.Get()));
  ASSERT_TRUE(client.SubmitDmaBufFrame(77ULL, 5016ULL, 2ULL, 32U, 32U, 128U, kFrameFourccArgb8888,
                                       0x1122334455667788ULL, kMockBytes, mock_dmabuf.Get()));

  ASSERT_TRUE(WaitUntil([&]() { return call_num.load(std::memory_order_acquire) == 2; }));

  std::lock_guard<std::mutex> lock(rec_mtx);
  EXPECT_EQ(first_read, mock_payload);
  EXPECT_EQ(got_modifier, 0x1122334455667788ULL);
  ASSERT_TRUE(taken_fd.Valid());
  std::vector<uint8_t> second_read(kMockBytes, 0U);
  ASSERT_EQ(::pread(taken_fd.Get(), second_read.data(), second_read.size(), 0),
            static_cast<ssize_t>(kMockBytes));
  EXPECT_EQ(second_read, mock_payload);
}

TEST(DesktopFrameIpcTest, ClientDisconnectReconnectAndServerRestart) {
  const std::string sock = MakeTempFrameSocket("reconnect");
  std::atomic<int> received_count{0};
  std::mutex rec_mtx;
  std::vector<uint8_t> last_pixels;

  auto cb = [&](const ReceivedDesktopFrame& frame) {
    {
      std::lock_guard<std::mutex> lock(rec_mtx);
      last_pixels.assign(frame.bgra_view.begin(), frame.bgra_view.end());
    }
    received_count.fetch_add(1, std::memory_order_acq_rel);
  };

  auto server = std::make_unique<DesktopFrameIpcServer>(sock);
  ASSERT_TRUE(server->Start(cb));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.reconnect_backoff = 20ms;
  DesktopFrameIpcClient client(cfg);

  const auto frame1 = MakePatternBgra(32U, 32U, 128U, 5U);
  ASSERT_TRUE(client.SubmitBgraFrame(1ULL, 100ULL, 1ULL, 32U, 32U, 128U, frame1));
  ASSERT_TRUE(WaitUntil([&]() { return received_count.load() == 1; }));

  // Stop server abruptly (simulating openpico-server restart).
  server->Stop();
  server.reset();

  // Client notices broken pipe and drops cleanly without crashing.
  const auto frame_drop = MakePatternBgra(32U, 32U, 128U, 6U);
  EXPECT_FALSE(client.SubmitBgraFrame(1ULL, 116ULL, 2ULL, 32U, 32U, 128U, frame_drop));
  EXPECT_FALSE(client.SubmitBgraFrame(1ULL, 132ULL, 3ULL, 32U, 32U, 128U, frame_drop));
  EXPECT_GE(client.DroppedFrames(), 2U);

  // Restart server on the same socket path and wait past reconnect_backoff.
  server = std::make_unique<DesktopFrameIpcServer>(sock);
  ASSERT_TRUE(server->Start(cb));
  std::this_thread::sleep_for(30ms);

  // Client auto-reconnects, resets/re-registers its sealed memfd pool, and delivers intact pixels.
  const auto frame2 = MakePatternBgra(32U, 32U, 128U, 99U);
  ASSERT_TRUE(client.SubmitBgraFrame(1ULL, 200ULL, 4ULL, 32U, 32U, 128U, frame2));
  ASSERT_TRUE(WaitUntil([&]() { return received_count.load() == 2; }));
  {
    std::lock_guard<std::mutex> lock(rec_mtx);
    EXPECT_EQ(last_pixels, frame2);
  }
}

TEST(DesktopFrameIpcTest, RejectsUnsealedMemfdAndMalformedMessages) {
  const std::string sock = MakeTempFrameSocket("malformed");
  std::atomic<int> received_count{0};
  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame&) {
    received_count.fetch_add(1, std::memory_order_acq_rel);
  }));

  // Verify socket permissions are 0600.
  struct stat st {};
  ASSERT_EQ(::stat(sock.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);

  base::UniqueFd raw = ConnectRawSeqPacket(sock);
  ASSERT_TRUE(raw.Valid());

  // 1. Truncated packet.
  const uint32_t tiny = kFrameIpcMagic;
  ASSERT_TRUE(SendRawPacket(raw.Get(), &tiny, sizeof(tiny)));

  // 2. Bad magic.
  FrameIpcMessage bad_magic = FrameIpcMessage::MakeShmSlotReady(1U, 1U, 1U, 16U, 16U, 64U, 1U, 0U);
  bad_magic.magic = 0xDEADBEEFU;
  ASSERT_TRUE(SendRawPacket(raw.Get(), &bad_magic, sizeof(bad_magic)));

  // 3. Unknown pool_id.
  const auto unknown_pool = FrameIpcMessage::MakeShmSlotReady(1U, 1U, 1U, 16U, 16U, 64U, 999U, 0U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &unknown_pool, sizeof(unknown_pool)));

  // 4. RegisterShmPool missing FD.
  const auto reg_no_fd = FrameIpcMessage::MakeRegisterShmPool(1U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_no_fd, sizeof(reg_no_fd)));

  // 5. Unsealed memfd (no MFD_ALLOW_SEALING / no F_SEAL_SHRINK -> must be rejected!).
  RawTestPool unsealed = CreateRawPool(2U, 1024U, false, 0);
  ASSERT_TRUE(unsealed.fd.Valid());
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_no_fd, sizeof(reg_no_fd), unsealed.fd.Get()));

  // 6. Partially sealed memfd (F_SEAL_GROW without F_SEAL_SHRINK -> must be rejected!).
  RawTestPool no_shrink_seal = CreateRawPool(2U, 1024U, true, F_SEAL_GROW);
  ASSERT_TRUE(no_shrink_seal.fd.Valid());
  const auto reg_p2 = FrameIpcMessage::MakeRegisterShmPool(2U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_p2, sizeof(reg_p2), no_shrink_seal.fd.Get()));

  // 7. Sealed memfd with invalid FramePoolHeader magic -> rejected.
  RawTestPool bad_hdr =
      CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL, 0xBAD0F00DU);
  ASSERT_TRUE(bad_hdr.fd.Valid());
  const auto reg_p3 = FrameIpcMessage::MakeRegisterShmPool(3U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_p3, sizeof(reg_p3), bad_hdr.fd.Get()));

  // 8. Truncated sealed memfd (smaller than header + slot_count * slot_size -> no SIGBUS!).
  base::UniqueFd small_fd(::memfd_create("small-sealed", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(small_fd.Valid());
  ASSERT_EQ(::ftruncate(small_fd.Get(), 512), 0);
  ASSERT_EQ(::fcntl(small_fd.Get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL), 0);
  const auto reg_p4 = FrameIpcMessage::MakeRegisterShmPool(4U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_p4, sizeof(reg_p4), small_fd.Get()));

  // 9. Pool exceeding 256 MiB cap.
  const auto reg_huge =
      FrameIpcMessage::MakeRegisterShmPool(5U, 8U, 64ULL * 1024ULL * 1024ULL, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_huge, sizeof(reg_huge), small_fd.Get()));

  // 10. Valid sealed 2-slot pool (16x16x4 = 1024 B/slot), then OOB slot_index & oversized dims.
  RawTestPool valid_pool =
      CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
  ASSERT_TRUE(valid_pool.fd.Valid());
  const auto reg_ok = FrameIpcMessage::MakeRegisterShmPool(6U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_ok, sizeof(reg_ok), valid_pool.fd.Get()));

  const auto oob_slot = FrameIpcMessage::MakeShmSlotReady(1U, 1U, 1U, 16U, 16U, 64U, 6U, 2U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &oob_slot, sizeof(oob_slot)));
  const auto oob_dim = FrameIpcMessage::MakeShmSlotReady(1U, 1U, 1U, 32U, 32U, 128U, 6U, 0U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &oob_dim, sizeof(oob_dim)));

  // 11. DmaBufFrame missing FD.
  const auto dma_no_fd = FrameIpcMessage::MakeDmaBufFrame(1U, 1U, 1U, 16U, 16U, 64U,
                                                          kFrameFourccArgb8888, 0U, 1024U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &dma_no_fd, sizeof(dma_no_fd)));

  ASSERT_TRUE(WaitUntil([&]() { return server.RejectedMessages() >= 12U; }));
  EXPECT_EQ(received_count.load(), 0);

  // 12. Valid ready slot on pool 6 slot 1 succeeds cleanly.
  auto* hdr = reinterpret_cast<FramePoolHeader*>(valid_pool.mapped);
  hdr->slots[1].frame_index = 3U;
  hdr->slots[1].width = 16U;
  hdr->slots[1].height = 16U;
  hdr->slots[1].stride = 64U;
  std::atomic_ref<uint64_t>(hdr->slots[1].ctrl)
      .store(MakeSlotCtrl(1U, FrameSlotState::kReady), std::memory_order_release);
  const auto valid_ready = FrameIpcMessage::MakeShmSlotReady(1U, 2U, 3U, 16U, 16U, 64U, 6U, 1U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &valid_ready, sizeof(valid_ready)));
  ASSERT_TRUE(WaitUntil([&]() { return received_count.load() == 1; }));

  // Clean Stop() wakes immediately even with an open idle client socket and unlinks socket file.
  const auto t0 = std::chrono::steady_clock::now();
  server.Stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 500ms);
  EXPECT_FALSE(std::filesystem::exists(sock));
}

TEST(DesktopFrameIpcTest, SlowConsumerZeroTearingAndExplicitTearDetection) {
  const std::string sock = MakeTempFrameSocket("tearing");
  constexpr uint32_t kWidth = 64U;
  constexpr uint32_t kHeight = 64U;
  constexpr uint32_t kStride = kWidth * 4U;

  std::atomic<uint64_t> torn_bytes_seen{0U};
  std::atomic<uint64_t> delivered{0U};

  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    // Hold the slot in kReading for 4ms while verifying every byte matches frame_index.
    const uint8_t expected = static_cast<uint8_t>((frame.frame_index * 37U + 13U) & 0xFFU);
    for (uint8_t b : frame.bgra_view) {
      if (b != expected) {
        torn_bytes_seen.fetch_add(1U, std::memory_order_relaxed);
        break;
      }
    }
    std::this_thread::sleep_for(4ms);
    for (uint8_t b : frame.bgra_view) {
      if (b != expected) {
        torn_bytes_seen.fetch_add(1U, std::memory_order_relaxed);
        break;
      }
    }
    delivered.fetch_add(1U, std::memory_order_acq_rel);
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.slot_count = 4U;
  DesktopFrameIpcClient client(cfg);
  ASSERT_TRUE(client.Connect());

  constexpr uint64_t kTotalFrames = 60U;
  for (uint64_t f = 1U; f <= kTotalFrames; ++f) {
    const uint8_t fill = static_cast<uint8_t>((f * 37U + 13U) & 0xFFU);
    std::vector<uint8_t> frame_buf(static_cast<size_t>(kStride) * kHeight, fill);
    (void)client.SubmitBgraFrame(1ULL, f * 10ULL, f, kWidth, kHeight, kStride, frame_buf);
    if (f % 6U == 0U) {
      std::this_thread::sleep_for(1ms);
    }
  }

  ASSERT_TRUE(WaitUntil([&]() {
    return delivered.load(std::memory_order_acquire) + server.DroppedTornFrames() >=
           client.SentFrames();
  }));
  EXPECT_EQ(torn_bytes_seen.load(), 0U);
  EXPECT_GE(delivered.load(), 3U);
  EXPECT_GT(server.DroppedTornFrames(), 0U);

  // Explicit tear detection: raw peer leaves slot in kWriting while sending kShmSlotReady.
  const uint64_t before_delivered = delivered.load(std::memory_order_acquire);
  const uint64_t before_torn = server.DroppedTornFrames();
  base::UniqueFd raw = ConnectRawSeqPacket(sock);
  ASSERT_TRUE(raw.Valid());
  RawTestPool pool = CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
  ASSERT_TRUE(pool.fd.Valid());
  const auto reg = FrameIpcMessage::MakeRegisterShmPool(99U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg, sizeof(reg), pool.fd.Get()));

  auto* hdr = reinterpret_cast<FramePoolHeader*>(pool.mapped);
  std::atomic_ref<uint64_t>(hdr->slots[0].ctrl)
      .store(MakeSlotCtrl(1U, FrameSlotState::kWriting), std::memory_order_release);
  const auto torn_msg = FrameIpcMessage::MakeShmSlotReady(2U, 1U, 777U, 16U, 16U, 64U, 99U, 0U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &torn_msg, sizeof(torn_msg)));
  ASSERT_TRUE(WaitUntil([&]() { return server.DroppedTornFrames() > before_torn; }));
  EXPECT_EQ(delivered.load(std::memory_order_acquire), before_delivered);
}

TEST(DesktopFrameIpcTest, SingleSlotBusyDropsCleanlyWithoutOverwritingActiveRead) {
  const std::string sock = MakeTempFrameSocket("single_slot");
  std::atomic<bool> in_callback{false};
  std::atomic<bool> release_callback{false};
  std::atomic<bool> corrupted{false};

  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    in_callback.store(true, std::memory_order_release);
    while (!release_callback.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(2ms);
    }
    for (uint8_t b : frame.bgra_view) {
      if (b != 0xA5U) {
        corrupted.store(true, std::memory_order_release);
        break;
      }
    }
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.slot_count = 1U;
  DesktopFrameIpcClient client(cfg);

  const std::vector<uint8_t> first_frame(16U * 16U * 4U, 0xA5U);
  const std::vector<uint8_t> second_frame(16U * 16U * 4U, 0x5AU);
  ASSERT_TRUE(client.SubmitBgraFrame(1ULL, 10ULL, 1ULL, 16U, 16U, 64U, first_frame));
  ASSERT_TRUE(WaitUntil([&]() { return in_callback.load(std::memory_order_acquire); }));

  // While the only slot is kReading, SubmitBgraFrame must drop cleanly without touching pixels.
  EXPECT_FALSE(client.SubmitBgraFrame(1ULL, 20ULL, 2ULL, 16U, 16U, 64U, second_frame));
  EXPECT_EQ(client.DroppedFrames(), 1U);

  release_callback.store(true, std::memory_order_release);
  server.Stop();
  EXPECT_FALSE(corrupted.load(std::memory_order_acquire));
}

TEST(DesktopFrameIpcTest, PeerCredUidCheckAndSafeUnlinkSocketGuard) {
  // 1. SafeUnlinkSocketIfStale must NEVER delete regular files or symlinks.
  const std::string regular_path = MakeTempFrameSocket("not_a_socket");
  {
    std::ofstream ofs(regular_path);
    ofs << "keep-me";
  }
  ASSERT_TRUE(std::filesystem::exists(regular_path));
  EXPECT_FALSE(SafeUnlinkSocketIfStale(regular_path));
  EXPECT_TRUE(std::filesystem::exists(regular_path));

  // DesktopFrameIpcServer::Start must also refuse to overwrite a non-socket file.
  DesktopFrameIpcServer refused_server(regular_path);
  EXPECT_FALSE(refused_server.Start());
  EXPECT_TRUE(std::filesystem::exists(regular_path));
  std::filesystem::remove(regular_path);

  // 2. VerifyPeerSameUid / VerifyPeerUid helper check on real AF_UNIX socketpair.
  int pair_fds[2] = {-1, -1};
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair_fds), 0);
  base::UniqueFd fd0(pair_fds[0]);
  base::UniqueFd fd1(pair_fds[1]);
  uid_t peer_uid = static_cast<uid_t>(-1);
  EXPECT_TRUE(VerifyPeerSameUid(fd0.Get(), &peer_uid));
  EXPECT_EQ(peer_uid, ::geteuid());
  EXPECT_FALSE(VerifyPeerUid(fd0.Get(), ::geteuid() + 1U));

  // 3. Server rejects client when SO_PEERCRED UID does not match expected UID.
  const std::string sock = MakeTempFrameSocket("peercred");
  std::atomic<int> received{0};
  DesktopFrameIpcServer server(sock);
  server.SetExpectedPeerUidForTesting(::geteuid() + 1U);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame&) {
    received.fetch_add(1, std::memory_order_acq_rel);
  }));

  base::UniqueFd rejected_client = ConnectRawSeqPacket(sock);
  ASSERT_TRUE(rejected_client.Valid());
  ASSERT_TRUE(WaitUntil([&]() { return server.RejectedMessages() >= 1U; }));
  EXPECT_EQ(received.load(), 0);
}

TEST(DesktopFrameIpcTest, SubmitFrameInPlaceDirectWriteRollbackAndAntiTearing) {
  // 1. Direct zero-copy write + writer-failure rollback on a single-slot pool.
  {
    const std::string sock = MakeTempFrameSocket("inplace_basic");
    std::mutex rec_mtx;
    std::vector<std::vector<uint8_t>> received_pixels;
    std::vector<uint64_t> received_indices;

    DesktopFrameIpcServer server(sock);
    ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
      std::lock_guard<std::mutex> lock(rec_mtx);
      received_pixels.emplace_back(frame.bgra_view.begin(), frame.bgra_view.end());
      received_indices.push_back(frame.frame_index);
    }));

    DesktopFrameIpcClientConfig cfg;
    cfg.socket_path = sock;
    cfg.slot_count = 1U;  // Proves kWriting -> kFree rollback does not leak the only slot!
    DesktopFrameIpcClient client(cfg);
    ASSERT_TRUE(client.Connect());

    constexpr uint32_t kW = 64U;
    constexpr uint32_t kH = 32U;
    constexpr uint32_t kStride = kW * 4U;
    const auto expected_1 = MakePatternBgra(kW, kH, kStride, 0x21U);
    const auto expected_2 = MakePatternBgra(kW, kH, kStride, 0x77U);

    // Null writer rejected cleanly.
    EXPECT_FALSE(client.SubmitFrameInPlace(10ULL, 100ULL, 1ULL, kW, kH, kStride,
                                           kFrameFourccArgb8888, {}));
    EXPECT_EQ(client.DroppedFrames(), 1U);

    // Failing writer must roll slot back to kFree, increment DroppedFrames, and NOT notify server.
    EXPECT_FALSE(client.SubmitFrameInPlace(
        10ULL, 110ULL, 2ULL, kW, kH, kStride, kFrameFourccArgb8888,
        [&](std::span<uint8_t> dst) {
          EXPECT_EQ(dst.size(), expected_1.size());
          std::memset(dst.data(), 0xEE, dst.size());
          return false;
        }));
    EXPECT_EQ(client.DroppedFrames(), 2U);
    EXPECT_EQ(client.SentFrames(), 0U);

    // Subsequent in-place write must acquire the rolled-back slot and deliver exact bytes.
    ASSERT_TRUE(client.SubmitFrameInPlace(
        10ULL, 120ULL, 3ULL, kW, kH, kStride, kFrameFourccArgb8888,
        [&](std::span<uint8_t> dst) {
          if (dst.size() != expected_1.size()) return false;
          std::memcpy(dst.data(), expected_1.data(), expected_1.size());
          return true;
        }));
    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(rec_mtx);
      return received_pixels.size() == 1U;
    }));

    // Second failing write after a successful frame also rolls back cleanly.
    EXPECT_FALSE(client.SubmitFrameInPlace(
        10ULL, 130ULL, 4ULL, kW, kH, kStride, kFrameFourccArgb8888,
        [](std::span<uint8_t>) { return false; }));
    ASSERT_TRUE(client.SubmitFrameInPlace(
        10ULL, 140ULL, 5ULL, kW, kH, kStride, kFrameFourccArgb8888,
        [&](std::span<uint8_t> dst) {
          std::memcpy(dst.data(), expected_2.data(), expected_2.size());
          return true;
        }));
    ASSERT_TRUE(WaitUntil([&]() {
      std::lock_guard<std::mutex> lock(rec_mtx);
      return received_pixels.size() == 2U;
    }));

    EXPECT_EQ(client.SentFrames(), 2U);
    EXPECT_EQ(client.DroppedFrames(), 3U);
    EXPECT_EQ(server.RejectedMessages(), 0U);
    EXPECT_EQ(server.DroppedTornFrames(), 0U);
    {
      std::lock_guard<std::mutex> lock(rec_mtx);
      ASSERT_EQ(received_indices.size(), 2U);
      EXPECT_EQ(received_indices[0], 3ULL);
      EXPECT_EQ(received_indices[1], 5ULL);
      EXPECT_EQ(received_pixels[0], expected_1);
      EXPECT_EQ(received_pixels[1], expected_2);
    }
  }

  // 2. Concurrent slow-consumer anti-tearing stress with SubmitFrameInPlace.
  {
    const std::string sock = MakeTempFrameSocket("inplace_tear");
    constexpr uint32_t kW = 128U;
    constexpr uint32_t kH = 64U;
    constexpr uint32_t kStride = kW * 4U;

    std::atomic<uint64_t> delivered{0};
    std::atomic<uint64_t> torn_bytes_seen{0};

    DesktopFrameIpcServer server(sock);
    ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
      ASSERT_FALSE(frame.bgra_view.empty());
      const uint8_t expected = frame.bgra_view[0];
      std::this_thread::sleep_for(4ms);
      for (uint8_t b : frame.bgra_view) {
        if (b != expected) {
          torn_bytes_seen.fetch_add(1U, std::memory_order_relaxed);
          break;
        }
      }
      delivered.fetch_add(1U, std::memory_order_release);
    }));

    DesktopFrameIpcClientConfig cfg;
    cfg.socket_path = sock;
    cfg.slot_count = 4U;
    DesktopFrameIpcClient client(cfg);
    ASSERT_TRUE(client.Connect());

    for (uint64_t f = 1U; f <= 60U; ++f) {
      const uint8_t fill = static_cast<uint8_t>((f * 41U + 7U) & 0xFFU);
      (void)client.SubmitFrameInPlace(
          1ULL, f * 10ULL, f, kW, kH, kStride, kFrameFourccArgb8888,
          [fill](std::span<uint8_t> dst) {
            std::memset(dst.data(), fill, dst.size());
            return true;
          });
      if (f % 6U == 0U) {
        std::this_thread::sleep_for(1ms);
      }
    }

    ASSERT_TRUE(WaitUntil([&]() {
      return delivered.load(std::memory_order_acquire) + server.DroppedTornFrames() >=
             client.SentFrames();
    }));
    EXPECT_EQ(torn_bytes_seen.load(), 0U);
    EXPECT_GE(delivered.load(), 3U);
  }
}

TEST(DesktopFrameIpcTest, Large4MiBUnalignedBgraRoundTripExercisesFallocateAndStreamingCopy) {
  const std::string sock = MakeTempFrameSocket("large_4mib");
  constexpr uint32_t kW = 1024U;
  constexpr uint32_t kH = 1025U;  // > 4 MiB triggers AVX2 streaming copy path on x86_64.
  constexpr uint32_t kStride = kW * 4U;
  constexpr size_t kFrameBytes = static_cast<size_t>(kStride) * kH;

  // Offset source by +3 bytes to verify misaligned loads are UBSan-clean on GCC & Clang.
  constexpr size_t kUnalignedOffset = 3U;
  std::vector<uint8_t> backing(kUnalignedOffset + kFrameBytes);
  std::span<uint8_t> src(backing.data() + kUnalignedOffset, kFrameBytes);
  for (size_t i = 0U; i < kFrameBytes; ++i) {
    src[i] = static_cast<uint8_t>((i * 29U + 11U) & 0xFFU);
  }

  std::atomic<bool> matched{false};
  std::atomic<int> received_count{0};
  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    const bool ok = frame.width == kW && frame.height == kH && frame.stride == kStride &&
                    frame.bgra_view.size() == kFrameBytes &&
                    std::memcmp(frame.bgra_view.data(), src.data(), kFrameBytes) == 0;
    matched.store(ok, std::memory_order_release);
    received_count.fetch_add(1, std::memory_order_acq_rel);
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.slot_count = 2U;
  DesktopFrameIpcClient client(cfg);
  ASSERT_TRUE(client.Connect());
  ASSERT_TRUE(client.SubmitBgraFrame(1ULL, 9001ULL, 1ULL, kW, kH, kStride, src));
  ASSERT_TRUE(WaitUntil([&]() { return received_count.load(std::memory_order_acquire) == 1; }));
  EXPECT_TRUE(matched.load(std::memory_order_acquire));
  EXPECT_EQ(server.RejectedMessages(), 0U);
  EXPECT_EQ(server.DroppedTornFrames(), 0U);
}

TEST(DesktopFrameIpcTest, TenBitAndFp16LayoutValidationAndRoundTrip) {
  // 1. Direct overflow & format-aware layout checks (AR24/AB30/AB4H/P010).
  uint64_t min_stride = 0U;
  uint64_t total_bytes = 0U;

  // AB30 / XB30: 4 bytes/pixel.
  ASSERT_TRUE(ComputeDesktopFrameLayout(64U, 32U, 64U * 4U, kFrameFourccAbgr2101010, &min_stride,
                                        &total_bytes));
  EXPECT_EQ(min_stride, 256ULL);
  EXPECT_EQ(total_bytes, 8192ULL);
  EXPECT_FALSE(ComputeDesktopFrameLayout(64U, 32U, 64U * 4U - 1U, kFrameFourccXbgr2101010));

  // AB4H / XB4H (RGBA16F): 8 bytes/pixel — stride == width*4 MUST be rejected!
  EXPECT_FALSE(ComputeDesktopFrameLayout(64U, 32U, 64U * 4U, kFrameFourccAbgr16161616F));
  EXPECT_FALSE(ComputeDesktopFrameLayout(64U, 32U, 64U * 8U - 4U, kFrameFourccXbgr16161616F));
  ASSERT_TRUE(ComputeDesktopFrameLayout(64U, 32U, 64U * 8U, kFrameFourccAbgr16161616F, &min_stride,
                                        &total_bytes));
  EXPECT_EQ(min_stride, 512ULL);
  EXPECT_EQ(total_bytes, 16384ULL);

  // P010 (10-bit 4:2:0 semi-planar): min_stride = width*2, total = stride * (h + (h+1)/2).
  EXPECT_FALSE(ComputeDesktopFrameLayout(64U, 32U, 64U * 2U - 1U, kFrameFourccP010));
  ASSERT_TRUE(
      ComputeDesktopFrameLayout(64U, 33U, 64U * 2U, kFrameFourccP010, &min_stride, &total_bytes));
  EXPECT_EQ(min_stride, 128ULL);
  EXPECT_EQ(total_bytes, 128ULL * (33ULL + 17ULL));  // Y=33 rows + UV=17 rows

  // Overflow guards on UINT32_MAX dimensions/strides.
  EXPECT_FALSE(ComputeDesktopFrameLayout(0x40000000U, 2U, 0xFFFFFFFFU, kFrameFourccAbgr16161616F));
  EXPECT_FALSE(ComputeDesktopFrameLayout(65536U, 65536U, 65536U * 8U, kFrameFourccAbgr16161616F));
  EXPECT_FALSE(ComputeDesktopFrameLayout(65536U, 65536U, 65536U * 2U, kFrameFourccP010));

  // 2. End-to-end sealed SHM round-trip for AB30, AB4H, and P010 + hostile raw rejections.
  const std::string sock = MakeTempFrameSocket("tenbit_hdr");
  std::mutex rec_mtx;
  std::vector<std::pair<uint32_t, size_t>> received_formats;
  DesktopFrameIpcServer server(sock);
  ASSERT_TRUE(server.Start([&](const ReceivedDesktopFrame& frame) {
    std::lock_guard<std::mutex> lock(rec_mtx);
    received_formats.emplace_back(frame.fourcc, frame.bgra_view.size());
  }));

  DesktopFrameIpcClientConfig cfg;
  cfg.socket_path = sock;
  cfg.slot_count = 2U;
  DesktopFrameIpcClient client(cfg);
  ASSERT_TRUE(client.Connect());

  // Client rejects under-strided AB4H and truncated P010 before sending.
  std::vector<uint8_t> small_buf(32U * 16U * 4U, 0x11U);
  EXPECT_FALSE(client.SubmitBgraFrame(1ULL, 10ULL, 1ULL, 32U, 16U, 32U * 4U, small_buf,
                                      kFrameFourccAbgr16161616F));
  EXPECT_FALSE(client.SubmitBgraFrame(1ULL, 11ULL, 2ULL, 32U, 16U, 32U * 2U,
                                      std::span<const uint8_t>(small_buf.data(), 32U * 16U * 2U),
                                      kFrameFourccP010));

  // Valid AB30, AB4H, and P010 frames all deliver intact byte counts.
  std::vector<uint8_t> ab30_buf(32U * 16U * 4U, 0x22U);
  std::vector<uint8_t> ab4h_buf(32U * 16U * 8U, 0x33U);
  std::vector<uint8_t> p010_buf(32U * (16U + 8U) * 2U, 0x44U);
  ASSERT_TRUE(client.SubmitBgraFrame(1ULL, 20ULL, 3ULL, 32U, 16U, 32U * 4U, ab30_buf,
                                     kFrameFourccAbgr2101010));
  ASSERT_TRUE(client.SubmitBgraFrame(2ULL, 21ULL, 4ULL, 32U, 16U, 32U * 8U, ab4h_buf,
                                     kFrameFourccAbgr16161616F));
  ASSERT_TRUE(
      client.SubmitBgraFrame(3ULL, 22ULL, 5ULL, 32U, 16U, 32U * 2U, p010_buf, kFrameFourccP010));

  ASSERT_TRUE(WaitUntil([&]() {
    std::lock_guard<std::mutex> lock(rec_mtx);
    return received_formats.size() == 3U;
  }));
  {
    std::lock_guard<std::mutex> lock(rec_mtx);
    EXPECT_EQ(received_formats[0], (std::pair<uint32_t, size_t>{kFrameFourccAbgr2101010,
                                                                ab30_buf.size()}));
    EXPECT_EQ(received_formats[1], (std::pair<uint32_t, size_t>{kFrameFourccAbgr16161616F,
                                                                ab4h_buf.size()}));
    EXPECT_EQ(received_formats[2],
              (std::pair<uint32_t, size_t>{kFrameFourccP010, p010_buf.size()}));
  }

  // Raw peer hostile checks: missing F_SEAL_GROW/F_SEAL_SEAL, under-strided AB4H pool, fourcc swap.
  base::UniqueFd raw = ConnectRawSeqPacket(sock);
  ASSERT_TRUE(raw.Valid());

  RawTestPool shrink_only = CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK);
  ASSERT_TRUE(shrink_only.fd.Valid());
  const auto reg_shrink_only = FrameIpcMessage::MakeRegisterShmPool(10U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_shrink_only, sizeof(reg_shrink_only),
                            shrink_only.fd.Get()));

  RawTestPool bad_ab4h =
      CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
  ASSERT_TRUE(bad_ab4h.fd.Valid());
  const auto reg_bad_ab4h = FrameIpcMessage::MakeRegisterShmPool(
      11U, 2U, 1024U, 16U, 16U, 64U, kFrameFourccAbgr16161616F);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_bad_ab4h, sizeof(reg_bad_ab4h), bad_ab4h.fd.Get()));

  RawTestPool ok_ar24 =
      CreateRawPool(2U, 1024U, true, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
  ASSERT_TRUE(ok_ar24.fd.Valid());
  const auto reg_ar24 = FrameIpcMessage::MakeRegisterShmPool(12U, 2U, 1024U, 16U, 16U, 64U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &reg_ar24, sizeof(reg_ar24), ok_ar24.fd.Get()));
  const auto mismatch_ready = FrameIpcMessage::MakeShmSlotReady(
      1U, 1U, 1U, 16U, 16U, 64U, 12U, 0U, kFrameFourccAbgr16161616F, 1024U);
  ASSERT_TRUE(SendRawPacket(raw.Get(), &mismatch_ready, sizeof(mismatch_ready)));

  ASSERT_TRUE(WaitUntil([&]() { return server.RejectedMessages() >= 3U; }));
}

}  // namespace
}  // namespace openpico::common
