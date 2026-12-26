#pragma once

#include <sys/types.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>

#include "openpico/base/unique_handle.h"

namespace openpico::common {

inline constexpr uint32_t kFrameIpcMagic = 0x5046524DU;         // "PFRM"
inline constexpr uint16_t kFrameIpcVersion = 1U;
inline constexpr uint32_t kFramePoolHeaderMagic = 0x50464844U;  // "PFHD"
inline constexpr uint64_t kFramePoolHeaderBytes = 4096U;
inline constexpr uint32_t kDefaultFramePoolSlotCount = 4U;
inline constexpr uint32_t kMaxFramePoolSlotCount = 8U;
inline constexpr uint64_t kMaxShmPoolBytes = 256ULL * 1024ULL * 1024ULL;  // 256 MiB cap

[[nodiscard]] constexpr uint32_t MakeFrameFourcc(char a, char b, char c, char d) noexcept {
  return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8U) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16U) |
         (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24U);
}

// Standard DRM little-endian 4CCs (8-bit ARGB/XRGB + 10-bit/FP16 HDR10 formats).
inline constexpr uint32_t kFrameFourccArgb8888 = MakeFrameFourcc('A', 'R', '2', '4');
inline constexpr uint32_t kFrameFourccXrgb8888 = MakeFrameFourcc('X', 'R', '2', '4');
inline constexpr uint32_t kFrameFourccAbgr2101010 = MakeFrameFourcc('A', 'B', '3', '0');
inline constexpr uint32_t kFrameFourccXbgr2101010 = MakeFrameFourcc('X', 'B', '3', '0');
inline constexpr uint32_t kFrameFourccArgb2101010 = MakeFrameFourcc('A', 'R', '3', '0');
inline constexpr uint32_t kFrameFourccXrgb2101010 = MakeFrameFourcc('X', 'R', '3', '0');
inline constexpr uint32_t kFrameFourccAbgr16161616F = MakeFrameFourcc('A', 'B', '4', 'H');
inline constexpr uint32_t kFrameFourccXbgr16161616F = MakeFrameFourcc('X', 'B', '4', 'H');
inline constexpr uint32_t kFrameFourccP010 = MakeFrameFourcc('P', '0', '1', '0');

// Overflow-safe, format-aware layout calculator shared by DesktopFrameIpc and openpico-server.
// Handles 4-bpp (AR24/XR24/AB30/XB30/AR30/XR30/default), 8-bpp (AB4H/XB4H), and semi-planar
// 10-bit 4:2:0 P010 (min_stride = width * 2, total = stride * (height + (height + 1) / 2)).
[[nodiscard]] bool ComputeDesktopFrameLayout(uint32_t width, uint32_t height, uint32_t stride,
                                             uint32_t fourcc, uint64_t* out_min_stride = nullptr,
                                             uint64_t* out_total_bytes = nullptr) noexcept;

enum class FrameIpcMessageType : uint16_t {
  kRegisterShmPool = 1U,
  kShmSlotReady = 2U,
  kDmaBufFrame = 3U,
};

// Lock-free per-slot ownership state packed into the low 2 bits of FramePoolSlotControl::ctrl.
// Bits [63:2] carry a monotonically increasing producer write generation.
enum class FrameSlotState : uint64_t {
  kFree = 0U,
  kWriting = 1U,
  kReady = 2U,
  kReading = 3U,
};

[[nodiscard]] constexpr uint64_t MakeSlotCtrl(uint64_t gen, FrameSlotState state) noexcept {
  return (gen << 2U) | (static_cast<uint64_t>(state) & 0x3ULL);
}

[[nodiscard]] constexpr FrameSlotState SlotCtrlState(uint64_t ctrl) noexcept {
  return static_cast<FrameSlotState>(ctrl & 0x3ULL);
}

[[nodiscard]] constexpr uint64_t SlotCtrlGen(uint64_t ctrl) noexcept { return ctrl >> 2U; }

// Cache-line-isolated lock-free control block per SHM slot (accessed via std::atomic_ref).
struct alignas(64) FramePoolSlotControl {
  uint64_t ctrl = 0U;         // [gen:62 | FrameSlotState:2]
  uint64_t frame_index = 0U;  // Published by producer under kWriting -> kReady release
  uint32_t width = 0U;
  uint32_t height = 0U;
  uint32_t stride = 0U;
  uint32_t reserved = 0U;
};

static_assert(sizeof(FramePoolSlotControl) == 64U,
              "FramePoolSlotControl must occupy exactly one 64-byte cache line");
static_assert(alignof(FramePoolSlotControl) == 64U,
              "FramePoolSlotControl must be 64-byte aligned");
static_assert(std::is_trivially_copyable_v<FramePoolSlotControl>,
              "FramePoolSlotControl must be trivially copyable");
static_assert(std::atomic_ref<uint64_t>::is_always_lock_free,
              "Lock-free 64-bit atomic_ref is required for cross-process SHM sync");

// Placed at byte offset 0 of every registered memfd pool (followed at kFramePoolHeaderBytes by
// slot_count contiguous pixel buffers of slot_size bytes each).
struct alignas(64) FramePoolHeader {
  uint32_t magic = kFramePoolHeaderMagic;
  uint32_t version = kFrameIpcVersion;
  uint32_t slot_count = 0U;
  uint32_t reserved = 0U;
  FramePoolSlotControl slots[kMaxFramePoolSlotCount];
};

static_assert(sizeof(FramePoolHeader) <= kFramePoolHeaderBytes,
              "FramePoolHeader must fit within kFramePoolHeaderBytes");
static_assert(std::is_trivially_copyable_v<FramePoolHeader>,
              "FramePoolHeader must be trivially copyable");

// Fixed 64-byte POD wire header for AF_UNIX SOCK_SEQPACKET desktop frame IPC.
// Layout uses explicit flat fields (zero padding, zero union aliasing UB).
struct FrameIpcMessage {
  uint32_t magic = kFrameIpcMagic;
  uint16_t version = kFrameIpcVersion;
  uint16_t type = 0U;
  uint64_t display_id = 0U;
  uint64_t timestamp_ms = 0U;
  uint64_t frame_index = 0U;
  uint32_t width = 0U;
  uint32_t height = 0U;
  uint32_t stride = 0U;
  uint32_t fourcc = kFrameFourccArgb8888;
  // aux0:
  //   kRegisterShmPool : low32 = pool_id, high32 = slot_count
  //   kShmSlotReady    : low32 = pool_id, high32 = slot_index
  //   kDmaBufFrame     : drm_modifier (uint64_t)
  uint64_t aux0 = 0U;
  // aux1:
  //   kRegisterShmPool : slot_size (bytes per slot)
  //   kShmSlotReady    : size_bytes (active frame payload bytes)
  //   kDmaBufFrame     : size_bytes (DMA-BUF buffer size)
  uint64_t aux1 = 0U;

  [[nodiscard]] constexpr FrameIpcMessageType MessageType() const noexcept {
    return static_cast<FrameIpcMessageType>(type);
  }
  [[nodiscard]] constexpr bool HasValidHeader() const noexcept {
    return magic == kFrameIpcMagic && version == kFrameIpcVersion;
  }

  [[nodiscard]] constexpr uint32_t PoolId() const noexcept {
    return static_cast<uint32_t>(aux0 & 0xFFFFFFFFULL);
  }
  [[nodiscard]] constexpr uint32_t SlotCount() const noexcept {
    return static_cast<uint32_t>(aux0 >> 32U);
  }
  [[nodiscard]] constexpr uint32_t SlotIndex() const noexcept {
    return static_cast<uint32_t>(aux0 >> 32U);
  }
  [[nodiscard]] constexpr uint64_t SlotSize() const noexcept { return aux1; }
  [[nodiscard]] constexpr uint64_t DrmModifier() const noexcept { return aux0; }
  [[nodiscard]] constexpr uint64_t SizeBytes() const noexcept { return aux1; }

  [[nodiscard]] static constexpr FrameIpcMessage MakeRegisterShmPool(
      uint32_t pool_id, uint32_t slot_count, uint64_t slot_size, uint32_t width, uint32_t height,
      uint32_t stride, uint32_t fourcc = kFrameFourccArgb8888, uint64_t display_id = 0U) noexcept {
    FrameIpcMessage msg{};
    msg.type = static_cast<uint16_t>(FrameIpcMessageType::kRegisterShmPool);
    msg.display_id = display_id;
    msg.width = width;
    msg.height = height;
    msg.stride = stride;
    msg.fourcc = fourcc;
    msg.aux0 = static_cast<uint64_t>(pool_id) | (static_cast<uint64_t>(slot_count) << 32U);
    msg.aux1 = slot_size;
    return msg;
  }

  [[nodiscard]] static constexpr FrameIpcMessage MakeShmSlotReady(
      uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index, uint32_t width,
      uint32_t height, uint32_t stride, uint32_t pool_id, uint32_t slot_index,
      uint32_t fourcc = kFrameFourccArgb8888, uint64_t size_bytes = 0U) noexcept {
    FrameIpcMessage msg{};
    msg.type = static_cast<uint16_t>(FrameIpcMessageType::kShmSlotReady);
    msg.display_id = display_id;
    msg.timestamp_ms = timestamp_ms;
    msg.frame_index = frame_index;
    msg.width = width;
    msg.height = height;
    msg.stride = stride;
    msg.fourcc = fourcc;
    msg.aux0 = static_cast<uint64_t>(pool_id) | (static_cast<uint64_t>(slot_index) << 32U);
    msg.aux1 = size_bytes;
    return msg;
  }

  [[nodiscard]] static constexpr FrameIpcMessage MakeDmaBufFrame(
      uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index, uint32_t width,
      uint32_t height, uint32_t stride, uint32_t fourcc, uint64_t drm_modifier,
      uint64_t size_bytes) noexcept {
    FrameIpcMessage msg{};
    msg.type = static_cast<uint16_t>(FrameIpcMessageType::kDmaBufFrame);
    msg.display_id = display_id;
    msg.timestamp_ms = timestamp_ms;
    msg.frame_index = frame_index;
    msg.width = width;
    msg.height = height;
    msg.stride = stride;
    msg.fourcc = fourcc;
    msg.aux0 = drm_modifier;
    msg.aux1 = size_bytes;
    return msg;
  }
};

static_assert(sizeof(FrameIpcMessage) == 64U, "FrameIpcMessage must be exactly 64 bytes");
static_assert(std::is_trivially_copyable_v<FrameIpcMessage>,
              "FrameIpcMessage must be trivially copyable");

// Returns "<DefaultRuntimeDir()>/frames.sock" (0700 parent dir created on bind),
// falling back to "/tmp/pico_connect_frames_<geteuid()>.sock" if too long for sun_path.
[[nodiscard]] std::string DefaultFrameSocketPath();

// Safely unlinks an existing path ONLY if lstat() verifies S_ISSOCK(st_mode).
// Returns true if path did not exist (ENOENT) or was unlinked; false for non-socket files.
[[nodiscard]] bool SafeUnlinkSocketIfStale(const std::string& socket_path) noexcept;

// Verifies via SO_PEERCRED that an accepted AF_UNIX peer matches expected_uid (or geteuid()).
[[nodiscard]] bool VerifyPeerUid(int sock_fd, uid_t expected_uid,
                                 uid_t* out_peer_uid = nullptr) noexcept;
[[nodiscard]] bool VerifyPeerSameUid(int sock_fd, uid_t* out_peer_uid = nullptr) noexcept;

// Delivered to DesktopFrameIpcServer's callback.
// - For CPU-BGRA frames: `bgra_view` points directly into the read-only-protected mmap'd memfd
//   slot (pinned in kReading for the duration of the callback) and `dmabuf_fd == -1`.
// - For DMA-BUF frames: `bgra_view` is empty and `dmabuf_fd >= 0`, owned by an internal
//   base::UniqueFd that closes automatically when the callback returns unless ownership is
//   transferred via `TakeDmaBufFd()`.
struct ReceivedDesktopFrame {
  uint64_t display_id = 0U;
  uint64_t timestamp_ms = 0U;
  uint64_t frame_index = 0U;
  uint32_t width = 0U;
  uint32_t height = 0U;
  uint32_t stride = 0U;
  uint32_t fourcc = kFrameFourccArgb8888;
  uint64_t drm_modifier = 0U;
  uint64_t size_bytes = 0U;
  std::span<const uint8_t> bgra_view;
  mutable int dmabuf_fd = -1;

  ReceivedDesktopFrame() = default;
  ReceivedDesktopFrame(const ReceivedDesktopFrame&) = delete;
  ReceivedDesktopFrame& operator=(const ReceivedDesktopFrame&) = delete;
  ReceivedDesktopFrame(ReceivedDesktopFrame&& other) noexcept
      : display_id(other.display_id),
        timestamp_ms(other.timestamp_ms),
        frame_index(other.frame_index),
        width(other.width),
        height(other.height),
        stride(other.stride),
        fourcc(other.fourcc),
        drm_modifier(other.drm_modifier),
        size_bytes(other.size_bytes),
        bgra_view(other.bgra_view),
        dmabuf_fd(other.dmabuf_fd),
        owned_dmabuf_fd_(std::move(other.owned_dmabuf_fd_)) {
    other.dmabuf_fd = -1;
  }
  ReceivedDesktopFrame& operator=(ReceivedDesktopFrame&&) = delete;
  ~ReceivedDesktopFrame() = default;

  [[nodiscard]] bool IsDmaBuf() const noexcept { return dmabuf_fd >= 0; }

  // Transfers ownership of dmabuf_fd out of this frame so it is not closed on callback return.
  [[nodiscard]] base::UniqueFd TakeDmaBufFd() const noexcept {
    dmabuf_fd = -1;
    return std::move(owned_dmabuf_fd_);
  }

  void SetOwnedDmaBufFd(base::UniqueFd fd) noexcept {
    owned_dmabuf_fd_ = std::move(fd);
    dmabuf_fd = owned_dmabuf_fd_.Get();
  }

 private:
  mutable base::UniqueFd owned_dmabuf_fd_;
};

struct DesktopFrameIpcClientConfig {
  std::string socket_path;  // Empty -> DefaultFrameSocketPath()
  std::chrono::milliseconds reconnect_backoff{250};
  uint32_t slot_count = kDefaultFramePoolSlotCount;
};

// Producer-side AF_UNIX SOCK_SEQPACKET client (used by openpico-connect).
// Maintains per-display sealed 4-slot memfd pools with lock-free anti-tearing synchronization
// and zero per-frame mmap/FD passing on steady-state CPU BGRA frames, plus single-FD
// SCM_RIGHTS handoff for DMA-BUF frames.
class DesktopFrameIpcClient {
 public:
  explicit DesktopFrameIpcClient(DesktopFrameIpcClientConfig config = {});
  ~DesktopFrameIpcClient();

  DesktopFrameIpcClient(const DesktopFrameIpcClient&) = delete;
  DesktopFrameIpcClient& operator=(const DesktopFrameIpcClient&) = delete;

  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }
  [[nodiscard]] bool IsConnected() const noexcept;
  [[nodiscard]] uint64_t SentFrames() const noexcept {
    return sent_frames_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t DroppedFrames() const noexcept {
    return dropped_frames_.load(std::memory_order_acquire);
  }

  // Explicitly attempts connection (also called lazily on Submit* with reconnect backoff).
  bool Connect();
  void Disconnect();

  // Zero-copy in-place producer handoff into a lock-free sealed memfd slot.
  // Acquires a kFree (or oldest unread kReady) slot via kWriting CAS, invokes `writer(slot_span)`
  // to populate pixels directly inside shared memory, publishes kReady on success, and rolls back
  // cleanly to kFree if `writer` returns false or sendmsg fails.
  bool SubmitFrameInPlace(uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index,
                          uint32_t width, uint32_t height, uint32_t stride, uint32_t fourcc,
                          const std::function<bool(std::span<uint8_t>)>& writer);

  // Zero-copy CPU-BGRA handoff via per-display sealed memfd pool (implemented via
  // SubmitFrameInPlace). Reallocates and re-registers automatically on resolution/stride change
  // or reconnect; never overwrites a slot actively being read by the server.
  bool SubmitBgraFrame(uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index,
                       uint32_t width, uint32_t height, uint32_t stride,
                       std::span<const uint8_t> bgra, uint32_t fourcc = kFrameFourccArgb8888);

  // Zero-copy DMA-BUF handoff via SCM_RIGHTS (borrows dmabuf_fd; caller retains ownership).
  // Validates bounds (<= 256 MiB, stride * height <= size_bytes) and drops cleanly on EAGAIN.
  bool SubmitDmaBufFrame(uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index,
                         uint32_t width, uint32_t height, uint32_t stride, uint32_t fourcc,
                         uint64_t drm_modifier, uint64_t size_bytes, int dmabuf_fd);

 private:
  struct ClientShmPool {
    uint32_t pool_id = 0U;
    uint32_t slot_count = 0U;
    uint64_t slot_size = 0U;
    uint64_t total_bytes = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t stride = 0U;
    uint32_t fourcc = kFrameFourccArgb8888;
    uint32_t next_slot = 0U;
    uint64_t registered_conn_gen = 0U;
    std::array<uint64_t, kMaxFramePoolSlotCount> slot_frame_indices{};
    base::UniqueFd memfd;
    uint8_t* mapped = nullptr;

    ClientShmPool() = default;
    ClientShmPool(const ClientShmPool&) = delete;
    ClientShmPool& operator=(const ClientShmPool&) = delete;
    ClientShmPool(ClientShmPool&& other) noexcept;
    ClientShmPool& operator=(ClientShmPool&& other) noexcept;
    ~ClientShmPool();

    void Reset() noexcept;
  };

  bool EnsureConnectedLocked();
  void DisconnectLocked() noexcept;
  bool EnsurePoolReadyLocked(uint64_t display_id, uint32_t width, uint32_t height, uint32_t stride,
                             uint32_t fourcc, ClientShmPool** out_pool);
  bool RegisterPoolLocked(uint64_t display_id, ClientShmPool& pool);
  int SendMessageLocked(const FrameIpcMessage& msg, int optional_fd);
  void RecordDrop(std::string_view reason) noexcept;

  std::string socket_path_;
  std::chrono::milliseconds reconnect_backoff_{250};
  uint32_t slot_count_ = kDefaultFramePoolSlotCount;

  mutable std::mutex mutex_;
  base::UniqueFd sock_fd_;
  uint64_t conn_gen_ = 0U;
  uint32_t next_pool_id_ = 1U;
  std::chrono::steady_clock::time_point last_connect_attempt_{};
  bool has_attempted_connect_ = false;
  std::unordered_map<uint64_t, ClientShmPool> pools_;

  std::atomic<uint64_t> sent_frames_{0U};
  std::atomic<uint64_t> dropped_frames_{0U};
};

// Consumer-side AF_UNIX SOCK_SEQPACKET server (used by openpico-server).
// Runs a poll()+eventfd worker thread accepting same-UID peers, verifying F_SEAL_SHRINK on
// every registered memfd pool, protecting pixel payloads read-only, enforcing lock-free
// tear-free slot handoff, and unmapping cleanly on disconnect/Stop.
class DesktopFrameIpcServer {
 public:
  using FrameCallback = std::function<void(const ReceivedDesktopFrame&)>;

  explicit DesktopFrameIpcServer(std::string socket_path = {});
  ~DesktopFrameIpcServer();

  DesktopFrameIpcServer(const DesktopFrameIpcServer&) = delete;
  DesktopFrameIpcServer& operator=(const DesktopFrameIpcServer&) = delete;

  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t ReceivedFrames() const noexcept {
    return received_frames_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t RejectedMessages() const noexcept {
    return rejected_messages_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t DroppedTornFrames() const noexcept {
    return torn_frames_dropped_.load(std::memory_order_acquire);
  }

  // Overrides expected SO_PEERCRED UID (defaults to ::geteuid()). Exposed for unit tests.
  void SetExpectedPeerUidForTesting(uid_t uid) noexcept {
    expected_peer_uid_.store(uid, std::memory_order_release);
  }

  void SetFrameCallback(FrameCallback cb);
  bool Start(FrameCallback cb = {});
  void Stop();

 private:
  struct MappedShmPool {
    uint32_t pool_id = 0U;
    uint32_t slot_count = 0U;
    uint64_t slot_size = 0U;
    uint64_t total_bytes = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t stride = 0U;
    uint32_t fourcc = kFrameFourccArgb8888;
    uint64_t register_seq = 0U;
    uint8_t* mapped = nullptr;

    MappedShmPool() = default;
    MappedShmPool(const MappedShmPool&) = delete;
    MappedShmPool& operator=(const MappedShmPool&) = delete;
    MappedShmPool(MappedShmPool&& other) noexcept;
    MappedShmPool& operator=(MappedShmPool&& other) noexcept;
    ~MappedShmPool();

    void Reset() noexcept;
  };

  struct ClientSession {
    base::UniqueFd fd;
    uint64_t next_register_seq = 1U;
    std::unordered_map<uint32_t, MappedShmPool> pools;
  };

  void WorkerLoop();
  void AcceptPendingClients(std::unordered_map<int, ClientSession>& clients);
  bool HandleClientReadable(ClientSession& client);
  void HandleRegisterShmPool(ClientSession& client, const FrameIpcMessage& msg,
                             base::UniqueFd memfd);
  void HandleShmSlotReady(ClientSession& client, const FrameIpcMessage& msg);
  void HandleDmaBufFrame(const FrameIpcMessage& msg, base::UniqueFd dmabuf_fd);
  void InvokeFrameCallback(const ReceivedDesktopFrame& frame);
  void WakeWorker() noexcept;
  void RecordRejection(std::string_view reason) noexcept;
  void RecordTornOrStale(std::string_view reason) noexcept;

  std::string socket_path_;
  std::mutex lifecycle_mutex_;
  std::mutex callback_mutex_;
  FrameCallback callback_;

  base::UniqueFd listen_fd_;
  base::UniqueFd wakeup_fd_;
  bool bound_socket_ = false;
  std::atomic<uid_t> expected_peer_uid_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::jthread worker_;

  std::atomic<uint64_t> received_frames_{0U};
  std::atomic<uint64_t> rejected_messages_{0U};
  std::atomic<uint64_t> torn_frames_dropped_{0U};
};

}  // namespace openpico::common
