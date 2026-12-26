#include "openpico/common/desktop_frame_ipc.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/common/desktop_stream_params.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define OPENPICO_COMMON_HAS_AVX2_DISPATCH 1
#else
#define OPENPICO_COMMON_HAS_AVX2_DISPATCH 0
#endif

namespace openpico::common {

namespace {

#if OPENPICO_COMMON_HAS_AVX2_DISPATCH
bool HasIpcAvx2Runtime() noexcept {
  static const bool kSupported = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kSupported;
}

__attribute__((target("avx2"))) void CopyFrameBytesStreamingAvx2(uint8_t* dst, const uint8_t* src,
                                                                 size_t bytes) noexcept {
  size_t off = 0U;
  const size_t misalign = reinterpret_cast<uintptr_t>(dst) & 31U;
  if (misalign != 0U) {
    const size_t head = std::min(32U - misalign, bytes);
    std::memcpy(dst, src, head);
    off += head;
  }
  for (; off + 128U <= bytes; off += 128U) {
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + off + 0U));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + off + 32U));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + off + 64U));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + off + 96U));
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + off + 0U), v0);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + off + 32U), v1);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + off + 64U), v2);
    _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + off + 96U), v3);
  }
  _mm_sfence();
  if (off < bytes) {
    std::memcpy(dst + off, src + off, bytes - off);
  }
}
#endif

// Uses non-temporal AVX2 streaming stores for large (>= 4 MiB) SHM frames so writing into a
// multi-slot 128 MiB 4K pool bypasses RFO cache-line fills without evicting L3 working sets.
void CopyFrameBytesFast(uint8_t* dst, const uint8_t* src, size_t bytes) noexcept {
#if OPENPICO_COMMON_HAS_AVX2_DISPATCH
  if (bytes >= 4U * 1024U * 1024U && HasIpcAvx2Runtime()) {
    CopyFrameBytesStreamingAvx2(dst, src, bytes);
    return;
  }
#endif
  std::memcpy(dst, src, bytes);
}

constexpr size_t kMaxClients = 16U;
constexpr size_t kMaxPoolsPerClient = 16U;
constexpr size_t kMaxClientOwnedPools = 16U;
constexpr int kSocketBufferBytes = 256 * 1024;
constexpr size_t kMaxReceivedCmsgFds = 4U;

constexpr bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 100U) == 0U;
}

bool FillUnixAddress(std::string_view path, sockaddr_un* out_addr, socklen_t* out_len) noexcept {
  if (out_addr == nullptr || out_len == nullptr || path.empty() ||
      path.size() >= sizeof(out_addr->sun_path)) {
    return false;
  }
  std::memset(out_addr, 0, sizeof(*out_addr));
  out_addr->sun_family = AF_UNIX;
  std::memcpy(out_addr->sun_path, path.data(), path.size());
  out_addr->sun_path[path.size()] = '\0';
  *out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1U);
  return true;
}

bool ValidateDmaBufBounds(uint32_t width, uint32_t height, uint32_t stride, uint32_t fourcc,
                          uint64_t size_bytes) noexcept {
  uint64_t min_frame_bytes = 0U;
  if (!ComputeDesktopFrameLayout(width, height, stride, fourcc, nullptr, &min_frame_bytes)) {
    return false;
  }
  return size_bytes >= min_frame_bytes && size_bytes <= kMaxShmPoolBytes;
}

bool EnsureSecureParentDir(const std::string& socket_path) {
  std::error_code ec;
  const std::filesystem::path parent = std::filesystem::path(socket_path).parent_path();
  if (parent.empty() || parent == "/tmp" || parent == "/") {
    return true;
  }
  struct stat st {};
  if (::lstat(parent.c_str(), &st) == 0) {
    if (!S_ISDIR(st.st_mode)) {
      OPENPICO_LOG_ERROR("DesktopFrameIpc parent path '{}' is not a real directory",
                         parent.string());
      return false;
    }
    if (st.st_uid != ::geteuid()) {
      OPENPICO_LOG_ERROR("DesktopFrameIpc parent path '{}' owned by uid {} (expected {})",
                         parent.string(), st.st_uid, ::geteuid());
      return false;
    }
    (void)::chmod(parent.c_str(), 0700);
    return true;
  }
  std::filesystem::create_directories(parent, ec);
  if (ec) {
    OPENPICO_LOG_ERROR("DesktopFrameIpc failed to create parent dir '{}': {}", parent.string(),
                       ec.message());
    return false;
  }
  (void)::chmod(parent.c_str(), 0700);
  return true;
}

bool ResetHeaderSlotsForRegistration(uint8_t* mapped, uint32_t slot_count) noexcept {
  if (mapped == nullptr || slot_count == 0U || slot_count > kMaxFramePoolSlotCount) {
    return false;
  }
  auto* hdr = reinterpret_cast<FramePoolHeader*>(mapped);
  hdr->magic = kFramePoolHeaderMagic;
  hdr->version = kFrameIpcVersion;
  hdr->slot_count = slot_count;
  hdr->reserved = 0U;
  for (uint32_t i = 0U; i < slot_count; ++i) {
    std::atomic_ref<uint64_t> ctrl_ref(hdr->slots[i].ctrl);
    const uint64_t cur = ctrl_ref.load(std::memory_order_acquire);
    const uint64_t next_gen = SlotCtrlGen(cur) + 1U;
    ctrl_ref.store(MakeSlotCtrl(next_gen, FrameSlotState::kFree), std::memory_order_release);
    hdr->slots[i].frame_index = 0U;
    hdr->slots[i].width = 0U;
    hdr->slots[i].height = 0U;
    hdr->slots[i].stride = 0U;
    hdr->slots[i].reserved = 0U;
  }
  return true;
}

class SlotReleaseGuard {
 public:
  SlotReleaseGuard(std::atomic_ref<uint64_t> ctrl, uint64_t expected_reading,
                   std::atomic<uint64_t>* torn_counter, uint32_t pool_id,
                   uint32_t slot_index) noexcept
      : ctrl_(ctrl),
        expected_reading_(expected_reading),
        torn_counter_(torn_counter),
        pool_id_(pool_id),
        slot_index_(slot_index) {}

  SlotReleaseGuard(const SlotReleaseGuard&) = delete;
  SlotReleaseGuard& operator=(const SlotReleaseGuard&) = delete;

  ~SlotReleaseGuard() {
    uint64_t expected = expected_reading_;
    const uint64_t free_val = MakeSlotCtrl(SlotCtrlGen(expected_reading_), FrameSlotState::kFree);
    if (!ctrl_.compare_exchange_strong(expected, free_val, std::memory_order_release,
                                       std::memory_order_relaxed)) {
      const uint64_t count = torn_counter_->fetch_add(1U, std::memory_order_relaxed) + 1U;
      if (ShouldLogRateLimited(count)) {
        OPENPICO_LOG_WARN(
            "DesktopFrameIpcServer slot control modified during read (count={}, pool={}, slot={})",
            count, pool_id_, slot_index_);
      }
    }
  }

 private:
  std::atomic_ref<uint64_t> ctrl_;
  uint64_t expected_reading_;
  std::atomic<uint64_t>* torn_counter_;
  uint32_t pool_id_;
  uint32_t slot_index_;
};

}  // namespace

std::string DefaultFrameSocketPath() {
  std::string candidate = DefaultRuntimeDir() + "/frames.sock";
  if (candidate.size() < sizeof(sockaddr_un::sun_path)) {
    return candidate;
  }
  return "/tmp/pico_connect_frames_" + std::to_string(::geteuid()) + ".sock";
}

bool SafeUnlinkSocketIfStale(const std::string& socket_path) noexcept {
  if (socket_path.empty()) {
    return false;
  }
  struct stat st {};
  if (::lstat(socket_path.c_str(), &st) != 0) {
    return errno == ENOENT;
  }
  if (!S_ISSOCK(st.st_mode)) {
    OPENPICO_LOG_ERROR("Refusing to unlink non-socket path '{}'", socket_path);
    return false;
  }
  if (::unlink(socket_path.c_str()) != 0 && errno != ENOENT) {
    OPENPICO_LOG_WARN("Failed to unlink stale Unix socket '{}': errno={}", socket_path, errno);
    return false;
  }
  return true;
}

bool VerifyPeerUid(int sock_fd, uid_t expected_uid, uid_t* out_peer_uid) noexcept {
  if (sock_fd < 0) {
    return false;
  }
  ucred cred{};
  socklen_t len = sizeof(cred);
  if (::getsockopt(sock_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
      len != sizeof(cred)) {
    return false;
  }
  if (out_peer_uid != nullptr) {
    *out_peer_uid = cred.uid;
  }
  return cred.uid == expected_uid;
}

bool VerifyPeerSameUid(int sock_fd, uid_t* out_peer_uid) noexcept {
  return VerifyPeerUid(sock_fd, ::geteuid(), out_peer_uid);
}

// -----------------------------------------------------------------------------
// DesktopFrameIpcClient::ClientShmPool
// -----------------------------------------------------------------------------

DesktopFrameIpcClient::ClientShmPool::ClientShmPool(ClientShmPool&& other) noexcept
    : pool_id(other.pool_id),
      slot_count(other.slot_count),
      slot_size(other.slot_size),
      total_bytes(other.total_bytes),
      width(other.width),
      height(other.height),
      stride(other.stride),
      fourcc(other.fourcc),
      next_slot(other.next_slot),
      registered_conn_gen(other.registered_conn_gen),
      slot_frame_indices(other.slot_frame_indices),
      memfd(std::move(other.memfd)),
      mapped(std::exchange(other.mapped, nullptr)) {
  other.total_bytes = 0U;
}

DesktopFrameIpcClient::ClientShmPool& DesktopFrameIpcClient::ClientShmPool::operator=(
    ClientShmPool&& other) noexcept {
  if (this != &other) {
    Reset();
    pool_id = other.pool_id;
    slot_count = other.slot_count;
    slot_size = other.slot_size;
    total_bytes = other.total_bytes;
    width = other.width;
    height = other.height;
    stride = other.stride;
    fourcc = other.fourcc;
    next_slot = other.next_slot;
    registered_conn_gen = other.registered_conn_gen;
    slot_frame_indices = other.slot_frame_indices;
    memfd = std::move(other.memfd);
    mapped = std::exchange(other.mapped, nullptr);
    other.total_bytes = 0U;
  }
  return *this;
}

DesktopFrameIpcClient::ClientShmPool::~ClientShmPool() { Reset(); }

void DesktopFrameIpcClient::ClientShmPool::Reset() noexcept {
  if (mapped != nullptr && total_bytes > 0U) {
    (void)::munmap(mapped, static_cast<size_t>(total_bytes));
  }
  mapped = nullptr;
  total_bytes = 0U;
  memfd.Reset();
}

// -----------------------------------------------------------------------------
// DesktopFrameIpcClient
// -----------------------------------------------------------------------------

DesktopFrameIpcClient::DesktopFrameIpcClient(DesktopFrameIpcClientConfig config)
    : socket_path_(config.socket_path.empty() ? DefaultFrameSocketPath()
                                              : std::move(config.socket_path)),
      reconnect_backoff_(config.reconnect_backoff),
      slot_count_(std::clamp(config.slot_count, 1U, kMaxFramePoolSlotCount)) {}

DesktopFrameIpcClient::~DesktopFrameIpcClient() { Disconnect(); }

bool DesktopFrameIpcClient::IsConnected() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return sock_fd_.Valid();
}

bool DesktopFrameIpcClient::Connect() {
  std::lock_guard<std::mutex> lock(mutex_);
  has_attempted_connect_ = false;
  return EnsureConnectedLocked();
}

void DesktopFrameIpcClient::Disconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  DisconnectLocked();
  pools_.clear();
}

void DesktopFrameIpcClient::DisconnectLocked() noexcept {
  if (sock_fd_.Valid()) {
    sock_fd_.Reset();
    ++conn_gen_;
  }
}

void DesktopFrameIpcClient::RecordDrop(std::string_view reason) noexcept {
  const uint64_t count = dropped_frames_.fetch_add(1U, std::memory_order_relaxed) + 1U;
  if (ShouldLogRateLimited(count)) {
    OPENPICO_LOG_WARN("DesktopFrameIpcClient dropped frame (count={}, reason={})", count, reason);
  }
}

bool DesktopFrameIpcClient::EnsureConnectedLocked() {
  if (sock_fd_.Valid()) {
    return true;
  }
  const auto now = std::chrono::steady_clock::now();
  if (has_attempted_connect_ && (now - last_connect_attempt_) < reconnect_backoff_) {
    return false;
  }
  has_attempted_connect_ = true;
  last_connect_attempt_ = now;

  sockaddr_un addr{};
  socklen_t addr_len = 0;
  if (!FillUnixAddress(socket_path_, &addr, &addr_len)) {
    OPENPICO_LOG_WARN("DesktopFrameIpcClient invalid socket path '{}'", socket_path_);
    return false;
  }

  base::UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!fd.Valid()) {
    OPENPICO_LOG_WARN("DesktopFrameIpcClient socket() failed: errno={}", errno);
    return false;
  }
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_SNDBUF, &kSocketBufferBytes,
                     sizeof(kSocketBufferBytes));

  int rc = ::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), addr_len);
  if (rc != 0 && errno == EINPROGRESS) {
    pollfd pfd{};
    pfd.fd = fd.Get();
    pfd.events = POLLOUT;
    const int prc = ::poll(&pfd, 1U, 10);
    if (prc <= 0) {
      return false;
    }
    int so_err = 0;
    socklen_t opt_len = sizeof(so_err);
    if (::getsockopt(fd.Get(), SOL_SOCKET, SO_ERROR, &so_err, &opt_len) != 0 || so_err != 0) {
      return false;
    }
    rc = 0;
  }
  if (rc != 0) {
    return false;
  }

  sock_fd_ = std::move(fd);
  ++conn_gen_;
  return true;
}

int DesktopFrameIpcClient::SendMessageLocked(const FrameIpcMessage& msg, int optional_fd) {
  if (!sock_fd_.Valid()) {
    return ENOTCONN;
  }

  iovec iov{};
  iov.iov_base = const_cast<FrameIpcMessage*>(&msg);
  iov.iov_len = sizeof(msg);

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

  ssize_t sent = 0;
  do {
    sent = ::sendmsg(sock_fd_.Get(), &hdr, MSG_NOSIGNAL | MSG_DONTWAIT);
  } while (sent < 0 && errno == EINTR);

  if (sent == static_cast<ssize_t>(sizeof(msg))) {
    return 0;
  }
  const int err = (sent < 0) ? errno : EIO;
  if (err != EAGAIN && err != EWOULDBLOCK) {
    DisconnectLocked();
  }
  return err;
}

bool DesktopFrameIpcClient::RegisterPoolLocked(uint64_t display_id, ClientShmPool& pool) {
  // Reset any stale slot state from a previous server connection before re-registering.
  if (!ResetHeaderSlotsForRegistration(pool.mapped, pool.slot_count)) {
    return false;
  }
  pool.next_slot = 0U;
  pool.slot_frame_indices.fill(0U);

  const FrameIpcMessage reg = FrameIpcMessage::MakeRegisterShmPool(
      pool.pool_id, pool.slot_count, pool.slot_size, pool.width, pool.height, pool.stride,
      pool.fourcc, display_id);
  const int err = SendMessageLocked(reg, pool.memfd.Get());
  if (err != 0) {
    OPENPICO_LOG_WARN("DesktopFrameIpcClient RegisterShmPool failed (pool={}, errno={})",
                      pool.pool_id, err);
    return false;
  }
  pool.registered_conn_gen = conn_gen_;
  return true;
}

bool ComputeDesktopFrameLayout(uint32_t width, uint32_t height, uint32_t stride, uint32_t fourcc,
                               uint64_t* out_min_stride, uint64_t* out_total_bytes) noexcept {
  if (width == 0U || height == 0U || stride == 0U) {
    return false;
  }
  uint64_t bytes_per_pixel = 4ULL;
  bool is_p010 = false;
  if (fourcc == kFrameFourccAbgr16161616F || fourcc == kFrameFourccXbgr16161616F) {
    bytes_per_pixel = 8ULL;
  } else if (fourcc == kFrameFourccP010) {
    bytes_per_pixel = 2ULL;
    is_p010 = true;
  }
  const uint64_t min_stride = static_cast<uint64_t>(width) * bytes_per_pixel;
  if (static_cast<uint64_t>(stride) < min_stride) {
    return false;
  }
  const uint64_t total_rows =
      is_p010 ? (static_cast<uint64_t>(height) + ((static_cast<uint64_t>(height) + 1ULL) / 2ULL))
              : static_cast<uint64_t>(height);
  if (total_rows == 0U || static_cast<uint64_t>(stride) > kMaxShmPoolBytes / total_rows) {
    return false;
  }
  const uint64_t total = static_cast<uint64_t>(stride) * total_rows;
  if (total == 0U || total > kMaxShmPoolBytes) {
    return false;
  }
  if (out_min_stride != nullptr) {
    *out_min_stride = min_stride;
  }
  if (out_total_bytes != nullptr) {
    *out_total_bytes = total;
  }
  return true;
}

bool DesktopFrameIpcClient::EnsurePoolReadyLocked(uint64_t display_id, uint32_t width,
                                                  uint32_t height, uint32_t stride,
                                                  uint32_t fourcc, ClientShmPool** out_pool) {
  uint64_t slot_bytes = 0U;
  if (!ComputeDesktopFrameLayout(width, height, stride, fourcc, nullptr, &slot_bytes)) {
    return false;
  }
  if (slot_bytes >
      (kMaxShmPoolBytes - kFramePoolHeaderBytes) / static_cast<uint64_t>(slot_count_)) {
    return false;
  }
  const uint64_t total_bytes =
      kFramePoolHeaderBytes + slot_bytes * static_cast<uint64_t>(slot_count_);
  if (total_bytes <= kFramePoolHeaderBytes || total_bytes > kMaxShmPoolBytes) {
    return false;
  }

  auto it = pools_.find(display_id);
  const bool need_alloc =
      (it == pools_.end()) || !it->second.memfd.Valid() || it->second.mapped == nullptr ||
      it->second.width != width || it->second.height != height || it->second.stride != stride ||
      it->second.fourcc != fourcc || it->second.slot_count != slot_count_ ||
      it->second.slot_size != slot_bytes;

  if (need_alloc) {
    if (it == pools_.end() && pools_.size() >= kMaxClientOwnedPools) {
      pools_.erase(pools_.begin());
    }
    base::UniqueFd fd(::memfd_create("openpico-frame-pool", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!fd.Valid()) {
      OPENPICO_LOG_WARN("DesktopFrameIpcClient memfd_create failed: errno={}", errno);
      return false;
    }
    if (::ftruncate(fd.Get(), static_cast<off_t>(total_bytes)) != 0) {
      OPENPICO_LOG_WARN("DesktopFrameIpcClient ftruncate({}) failed: errno={}", total_bytes, errno);
      return false;
    }
    // Pre-allocate backing pages once before sealing so the first 4K frames do not stall on
    // thousands of kernel minor page faults in the hot streaming path. Fall back gracefully to
    // ftruncate sizing on older/container tmpfs kernels where fallocate returns EOPNOTSUPP/EINVAL/
    // ENOSYS, while failing fast on genuine ENOSPC/ENOMEM to prevent downstream SIGBUS crashes.
    int falloc_rc = 0;
    do {
      falloc_rc = ::fallocate(fd.Get(), 0, 0, static_cast<off_t>(total_bytes));
    } while (falloc_rc != 0 && errno == EINTR);
    if (falloc_rc != 0) {
      const int falloc_err = errno;
      if (falloc_err == ENOSPC || falloc_err == ENOMEM) {
        OPENPICO_LOG_WARN("DesktopFrameIpcClient fallocate({}) out of space: errno={}",
                          total_bytes, falloc_err);
        return false;
      }
      if (falloc_err != EOPNOTSUPP && falloc_err != EINVAL && falloc_err != ENOSYS) {
        OPENPICO_LOG_DEBUG("DesktopFrameIpcClient fallocate({}) skipped: errno={}", total_bytes,
                           falloc_err);
      }
    }
    if (::fcntl(fd.Get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
      OPENPICO_LOG_WARN("DesktopFrameIpcClient F_ADD_SEALS failed: errno={}", errno);
      return false;
    }
#ifdef MAP_POPULATE
    void* ptr = ::mmap(nullptr, static_cast<size_t>(total_bytes), PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_POPULATE, fd.Get(), 0);
    if (ptr == MAP_FAILED) {
      ptr = ::mmap(nullptr, static_cast<size_t>(total_bytes), PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd.Get(), 0);
    }
#else
    void* ptr = ::mmap(nullptr, static_cast<size_t>(total_bytes), PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd.Get(), 0);
#endif
    if (ptr == MAP_FAILED) {
      OPENPICO_LOG_WARN("DesktopFrameIpcClient mmap({}) failed: errno={}", total_bytes, errno);
      return false;
    }

    ClientShmPool pool;
    pool.pool_id = next_pool_id_++;
    if (next_pool_id_ == 0U) {
      next_pool_id_ = 1U;
    }
    pool.slot_count = slot_count_;
    pool.slot_size = slot_bytes;
    pool.total_bytes = total_bytes;
    pool.width = width;
    pool.height = height;
    pool.stride = stride;
    pool.fourcc = fourcc;
    pool.next_slot = 0U;
    pool.registered_conn_gen = 0U;
    pool.memfd = std::move(fd);
    pool.mapped = static_cast<uint8_t*>(ptr);
    (void)ResetHeaderSlotsForRegistration(pool.mapped, pool.slot_count);

    auto [inserted_it, _] = pools_.insert_or_assign(display_id, std::move(pool));
    it = inserted_it;
  }

  if (it->second.registered_conn_gen != conn_gen_) {
    if (!RegisterPoolLocked(display_id, it->second)) {
      return false;
    }
  }

  *out_pool = &it->second;
  return true;
}

bool DesktopFrameIpcClient::SubmitFrameInPlace(
    uint64_t display_id, uint64_t timestamp_ms, uint64_t frame_index, uint32_t width,
    uint32_t height, uint32_t stride, uint32_t fourcc,
    const std::function<bool(std::span<uint8_t>)>& writer) {
  uint64_t needed = 0U;
  if (!writer || !ComputeDesktopFrameLayout(width, height, stride, fourcc, nullptr, &needed)) {
    RecordDrop("invalid_bgra_frame_dims");
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (!EnsureConnectedLocked()) {
    RecordDrop("not_connected");
    return false;
  }

  ClientShmPool* pool = nullptr;
  if (!EnsurePoolReadyLocked(display_id, width, height, stride, fourcc, &pool)) {
    RecordDrop("pool_alloc_or_register_failed");
    return false;
  }

  auto* header = reinterpret_cast<FramePoolHeader*>(pool->mapped);
  uint32_t chosen_slot = pool->slot_count;
  uint64_t chosen_gen = 0U;

  // Pass 1: Prefer a kFree slot round-robin so unread frames are preserved when possible.
  for (uint32_t i = 0U; i < pool->slot_count; ++i) {
    const uint32_t cand = (pool->next_slot + i) % pool->slot_count;
    std::atomic_ref<uint64_t> ctrl_ref(header->slots[cand].ctrl);
    uint64_t cur = ctrl_ref.load(std::memory_order_acquire);
    if (SlotCtrlState(cur) == FrameSlotState::kFree) {
      const uint64_t next_gen = SlotCtrlGen(cur) + 1U;
      const uint64_t writing = MakeSlotCtrl(next_gen, FrameSlotState::kWriting);
      if (ctrl_ref.compare_exchange_strong(cur, writing, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
        chosen_slot = cand;
        chosen_gen = next_gen;
        break;
      }
    }
  }

  // Pass 2: If consumer fell behind, reclaim the oldest unread kReady slot (NEVER kReading).
  if (chosen_slot == pool->slot_count) {
    for (uint32_t attempt = 0U; attempt < pool->slot_count && chosen_slot == pool->slot_count;
         ++attempt) {
      uint32_t best = pool->slot_count;
      uint64_t best_ctrl = 0U;
      uint64_t oldest_frame = std::numeric_limits<uint64_t>::max();
      for (uint32_t i = 0U; i < pool->slot_count; ++i) {
        const uint32_t cand = (pool->next_slot + i) % pool->slot_count;
        std::atomic_ref<uint64_t> ctrl_ref(header->slots[cand].ctrl);
        const uint64_t cur = ctrl_ref.load(std::memory_order_acquire);
        if (SlotCtrlState(cur) == FrameSlotState::kReady &&
            (best == pool->slot_count || pool->slot_frame_indices[cand] < oldest_frame)) {
          best = cand;
          best_ctrl = cur;
          oldest_frame = pool->slot_frame_indices[cand];
        }
      }
      if (best == pool->slot_count) {
        break;
      }
      std::atomic_ref<uint64_t> ctrl_ref(header->slots[best].ctrl);
      const uint64_t next_gen = SlotCtrlGen(best_ctrl) + 1U;
      const uint64_t writing = MakeSlotCtrl(next_gen, FrameSlotState::kWriting);
      uint64_t expected = best_ctrl;
      if (ctrl_ref.compare_exchange_strong(expected, writing, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
        chosen_slot = best;
        chosen_gen = next_gen;
        break;
      }
    }
  }

  if (chosen_slot == pool->slot_count) {
    RecordDrop("all_slots_reading_busy");
    return false;
  }

  FramePoolSlotControl& slot_ctrl = header->slots[chosen_slot];
  const uint64_t offset =
      kFramePoolHeaderBytes + static_cast<uint64_t>(chosen_slot) * pool->slot_size;
  std::span<uint8_t> slot_span(pool->mapped + offset, static_cast<size_t>(needed));
  if (!writer(slot_span)) {
    const uint64_t free_ctrl = MakeSlotCtrl(chosen_gen, FrameSlotState::kFree);
    std::atomic_ref<uint64_t>(slot_ctrl.ctrl).store(free_ctrl, std::memory_order_release);
    RecordDrop("in_place_writer_failed");
    return false;
  }

  slot_ctrl.frame_index = frame_index;
  slot_ctrl.width = width;
  slot_ctrl.height = height;
  slot_ctrl.stride = stride;
  pool->slot_frame_indices[chosen_slot] = frame_index;

  const uint64_t ready_ctrl = MakeSlotCtrl(chosen_gen, FrameSlotState::kReady);
  std::atomic_ref<uint64_t>(slot_ctrl.ctrl).store(ready_ctrl, std::memory_order_release);
  pool->next_slot = (chosen_slot + 1U) % pool->slot_count;

  const FrameIpcMessage ready = FrameIpcMessage::MakeShmSlotReady(
      display_id, timestamp_ms, frame_index, width, height, stride, pool->pool_id, chosen_slot,
      fourcc, needed);
  const int err = SendMessageLocked(ready, -1);
  if (err != 0) {
    uint64_t expected_ready = ready_ctrl;
    const uint64_t free_ctrl = MakeSlotCtrl(chosen_gen, FrameSlotState::kFree);
    (void)std::atomic_ref<uint64_t>(slot_ctrl.ctrl)
        .compare_exchange_strong(expected_ready, free_ctrl, std::memory_order_acq_rel,
                                 std::memory_order_relaxed);
    RecordDrop(err == EAGAIN || err == EWOULDBLOCK ? "sendmsg_eagain" : "sendmsg_error");
    return false;
  }
  sent_frames_.fetch_add(1U, std::memory_order_relaxed);
  return true;
}

bool DesktopFrameIpcClient::SubmitBgraFrame(uint64_t display_id, uint64_t timestamp_ms,
                                            uint64_t frame_index, uint32_t width, uint32_t height,
                                            uint32_t stride, std::span<const uint8_t> bgra,
                                            uint32_t fourcc) {
  uint64_t needed = 0U;
  if (!ComputeDesktopFrameLayout(width, height, stride, fourcc, nullptr, &needed) ||
      bgra.size() < needed) {
    RecordDrop("invalid_bgra_frame_dims");
    return false;
  }
  return SubmitFrameInPlace(display_id, timestamp_ms, frame_index, width, height, stride, fourcc,
                            [&](std::span<uint8_t> dst) {
                              CopyFrameBytesFast(dst.data(), bgra.data(),
                                                 static_cast<size_t>(needed));
                              return true;
                            });
}

bool DesktopFrameIpcClient::SubmitDmaBufFrame(uint64_t display_id, uint64_t timestamp_ms,
                                              uint64_t frame_index, uint32_t width, uint32_t height,
                                              uint32_t stride, uint32_t fourcc,
                                              uint64_t drm_modifier, uint64_t size_bytes,
                                              int dmabuf_fd) {
  if (dmabuf_fd < 0 || !ValidateDmaBufBounds(width, height, stride, fourcc, size_bytes)) {
    RecordDrop("invalid_dmabuf_frame_bounds");
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (!EnsureConnectedLocked()) {
    RecordDrop("not_connected");
    return false;
  }

  const FrameIpcMessage msg = FrameIpcMessage::MakeDmaBufFrame(
      display_id, timestamp_ms, frame_index, width, height, stride, fourcc, drm_modifier,
      size_bytes);
  const int err = SendMessageLocked(msg, dmabuf_fd);
  if (err != 0) {
    RecordDrop(err == EAGAIN || err == EWOULDBLOCK ? "dmabuf_sendmsg_eagain"
                                                   : "dmabuf_sendmsg_error");
    return false;
  }
  sent_frames_.fetch_add(1U, std::memory_order_relaxed);
  return true;
}

// -----------------------------------------------------------------------------
// DesktopFrameIpcServer::MappedShmPool
// -----------------------------------------------------------------------------

DesktopFrameIpcServer::MappedShmPool::MappedShmPool(MappedShmPool&& other) noexcept
    : pool_id(other.pool_id),
      slot_count(other.slot_count),
      slot_size(other.slot_size),
      total_bytes(other.total_bytes),
      width(other.width),
      height(other.height),
      stride(other.stride),
      fourcc(other.fourcc),
      register_seq(other.register_seq),
      mapped(std::exchange(other.mapped, nullptr)) {
  other.total_bytes = 0U;
}

DesktopFrameIpcServer::MappedShmPool& DesktopFrameIpcServer::MappedShmPool::operator=(
    MappedShmPool&& other) noexcept {
  if (this != &other) {
    Reset();
    pool_id = other.pool_id;
    slot_count = other.slot_count;
    slot_size = other.slot_size;
    total_bytes = other.total_bytes;
    width = other.width;
    height = other.height;
    stride = other.stride;
    fourcc = other.fourcc;
    register_seq = other.register_seq;
    mapped = std::exchange(other.mapped, nullptr);
    other.total_bytes = 0U;
  }
  return *this;
}

DesktopFrameIpcServer::MappedShmPool::~MappedShmPool() { Reset(); }

void DesktopFrameIpcServer::MappedShmPool::Reset() noexcept {
  if (mapped != nullptr && total_bytes > 0U) {
    (void)::munmap(mapped, static_cast<size_t>(total_bytes));
  }
  mapped = nullptr;
  total_bytes = 0U;
}

// -----------------------------------------------------------------------------
// DesktopFrameIpcServer
// -----------------------------------------------------------------------------

DesktopFrameIpcServer::DesktopFrameIpcServer(std::string socket_path)
    : socket_path_(socket_path.empty() ? DefaultFrameSocketPath() : std::move(socket_path)),
      expected_peer_uid_(::geteuid()) {}

DesktopFrameIpcServer::~DesktopFrameIpcServer() { Stop(); }

void DesktopFrameIpcServer::SetFrameCallback(FrameCallback cb) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  callback_ = std::move(cb);
}

void DesktopFrameIpcServer::RecordRejection(std::string_view reason) noexcept {
  const uint64_t count = rejected_messages_.fetch_add(1U, std::memory_order_relaxed) + 1U;
  if (ShouldLogRateLimited(count)) {
    OPENPICO_LOG_WARN("DesktopFrameIpcServer rejected message (count={}, reason={})", count,
                      reason);
  }
}

void DesktopFrameIpcServer::RecordTornOrStale(std::string_view reason) noexcept {
  const uint64_t count = torn_frames_dropped_.fetch_add(1U, std::memory_order_relaxed) + 1U;
  if (ShouldLogRateLimited(count)) {
    OPENPICO_LOG_WARN("DesktopFrameIpcServer skipped torn/stale frame (count={}, reason={})",
                      count, reason);
  }
}

bool DesktopFrameIpcServer::Start(FrameCallback cb) {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return false;
  }
  if (cb) {
    std::lock_guard<std::mutex> cb_lock(callback_mutex_);
    callback_ = std::move(cb);
  }

  sockaddr_un addr{};
  socklen_t addr_len = 0;
  if (!FillUnixAddress(socket_path_, &addr, &addr_len)) {
    OPENPICO_LOG_ERROR("DesktopFrameIpcServer invalid socket path '{}'", socket_path_);
    return false;
  }
  if (!EnsureSecureParentDir(socket_path_)) {
    return false;
  }
  if (!SafeUnlinkSocketIfStale(socket_path_)) {
    return false;
  }

  base::UniqueFd lfd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (!lfd.Valid()) {
    OPENPICO_LOG_ERROR("DesktopFrameIpcServer socket() failed: errno={}", errno);
    return false;
  }
  (void)::setsockopt(lfd.Get(), SOL_SOCKET, SO_RCVBUF, &kSocketBufferBytes,
                     sizeof(kSocketBufferBytes));

  // Atomically constrain inode mode before bind() so the socket is never transiently
  // group/world-accessible (thread-safe alternative to mutating process-global umask).
  (void)::fchmod(lfd.Get(), 0600);
  if (::bind(lfd.Get(), reinterpret_cast<const sockaddr*>(&addr), addr_len) != 0) {
    OPENPICO_LOG_ERROR("DesktopFrameIpcServer bind('{}') failed: errno={}", socket_path_, errno);
    return false;
  }
  (void)::chmod(socket_path_.c_str(), 0600);

  if (::listen(lfd.Get(), 16) != 0) {
    OPENPICO_LOG_ERROR("DesktopFrameIpcServer listen('{}') failed: errno={}", socket_path_, errno);
    (void)SafeUnlinkSocketIfStale(socket_path_);
    return false;
  }

  base::UniqueFd wfd(::eventfd(0U, EFD_NONBLOCK | EFD_CLOEXEC));
  if (!wfd.Valid()) {
    OPENPICO_LOG_ERROR("DesktopFrameIpcServer eventfd() failed: errno={}", errno);
    (void)SafeUnlinkSocketIfStale(socket_path_);
    return false;
  }

  listen_fd_ = std::move(lfd);
  wakeup_fd_ = std::move(wfd);
  bound_socket_ = true;
  stop_requested_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);

  worker_ = std::jthread([this]() { WorkerLoop(); });
  return true;
}

void DesktopFrameIpcServer::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (!running_.load(std::memory_order_acquire) && !worker_.joinable()) {
    return;
  }
  stop_requested_.store(true, std::memory_order_release);
  WakeWorker();
  if (worker_.joinable()) {
    worker_.join();
  }
  running_.store(false, std::memory_order_release);
  listen_fd_.Reset();
  wakeup_fd_.Reset();
  if (bound_socket_) {
    (void)SafeUnlinkSocketIfStale(socket_path_);
    bound_socket_ = false;
  }
}

void DesktopFrameIpcServer::WakeWorker() noexcept {
  if (!wakeup_fd_.Valid()) {
    return;
  }
  const uint64_t one = 1U;
  const ssize_t written = ::write(wakeup_fd_.Get(), &one, sizeof(one));
  (void)written;
}

void DesktopFrameIpcServer::InvokeFrameCallback(const ReceivedDesktopFrame& frame) {
  FrameCallback cb;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    cb = callback_;
  }
  if (cb) {
    cb(frame);
  }
}

void DesktopFrameIpcServer::AcceptPendingClients(
    std::unordered_map<int, ClientSession>& clients) {
  while (!stop_requested_.load(std::memory_order_acquire)) {
    const int cfd = ::accept4(listen_fd_.Get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    base::UniqueFd client_fd(cfd);
    const uid_t expected_uid = expected_peer_uid_.load(std::memory_order_acquire);
    uid_t peer_uid = static_cast<uid_t>(-1);
    if (!VerifyPeerUid(client_fd.Get(), expected_uid, &peer_uid)) {
      const uint64_t count = rejected_messages_.fetch_add(1U, std::memory_order_relaxed) + 1U;
      if (ShouldLogRateLimited(count)) {
        OPENPICO_LOG_WARN(
            "DesktopFrameIpcServer rejected peer with unauthorized UID (count={}, peer_uid={}, "
            "expected_uid={})",
            count, peer_uid, expected_uid);
      }
      continue;
    }
    if (clients.size() >= kMaxClients) {
      RecordRejection("max_clients_reached");
      continue;
    }
    (void)::setsockopt(client_fd.Get(), SOL_SOCKET, SO_RCVBUF, &kSocketBufferBytes,
                       sizeof(kSocketBufferBytes));
    const int raw_fd = client_fd.Get();
    ClientSession session;
    session.fd = std::move(client_fd);
    clients.emplace(raw_fd, std::move(session));
  }
}

void DesktopFrameIpcServer::HandleRegisterShmPool(ClientSession& client, const FrameIpcMessage& msg,
                                                  base::UniqueFd memfd) {
  if (!memfd.Valid()) {
    RecordRejection("register_pool_missing_fd");
    return;
  }
  const uint32_t pool_id = msg.PoolId();
  const uint32_t slot_count = msg.SlotCount();
  const uint64_t slot_size = msg.SlotSize();
  uint64_t min_frame_bytes = 0U;
  if (pool_id == 0U || slot_count == 0U || slot_count > kMaxFramePoolSlotCount ||
      !ComputeDesktopFrameLayout(msg.width, msg.height, msg.stride, msg.fourcc, nullptr,
                                 &min_frame_bytes) ||
      slot_size < min_frame_bytes) {
    RecordRejection("register_pool_invalid_params");
    return;
  }
  if (slot_size >
      (kMaxShmPoolBytes - kFramePoolHeaderBytes) / static_cast<uint64_t>(slot_count)) {
    RecordRejection("register_pool_exceeds_max_bytes");
    return;
  }
  const uint64_t total_bytes =
      kFramePoolHeaderBytes + slot_size * static_cast<uint64_t>(slot_count);

  // Verify F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL BEFORE fstat so the file size and seal
  // flags are immutable before mapping (prevents post-map truncate SIGBUS & seal tampering).
  constexpr int kRequiredSeals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
  const int seals = ::fcntl(memfd.Get(), F_GET_SEALS);
  if (seals < 0 || (seals & kRequiredSeals) != kRequiredSeals) {
    RecordRejection("register_pool_missing_required_seals");
    return;
  }

  struct stat st {};
  if (::fstat(memfd.Get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) < total_bytes) {
    RecordRejection("register_pool_fstat_size_too_small");
    return;
  }

  void* ptr = ::mmap(nullptr, static_cast<size_t>(total_bytes), PROT_READ | PROT_WRITE, MAP_SHARED,
                     memfd.Get(), 0);
  if (ptr == MAP_FAILED) {
    RecordRejection("register_pool_mmap_failed");
    return;
  }

  auto* mapped = static_cast<uint8_t*>(ptr);
  const auto* hdr = reinterpret_cast<const FramePoolHeader*>(mapped);
  if (hdr->magic != kFramePoolHeaderMagic || hdr->version != kFrameIpcVersion ||
      hdr->slot_count != slot_count) {
    (void)::munmap(mapped, static_cast<size_t>(total_bytes));
    RecordRejection("register_pool_invalid_shm_header");
    return;
  }

  // Enforce read-only page protection on pixel buffers while keeping the 4 KiB header page
  // writable for lock-free kReady <-> kReading -> kFree atomic CAS transitions.
  const long page_size = ::sysconf(_SC_PAGESIZE);
  if (page_size > 0 && (kFramePoolHeaderBytes % static_cast<uint64_t>(page_size)) == 0U) {
    (void)::mprotect(mapped + kFramePoolHeaderBytes,
                     static_cast<size_t>(total_bytes - kFramePoolHeaderBytes), PROT_READ);
  }

  // Evict oldest pool if per-client cap reached (avoids unbounded VMA growth on resize churn).
  if (!client.pools.contains(pool_id) && client.pools.size() >= kMaxPoolsPerClient) {
    auto oldest = std::min_element(
        client.pools.begin(), client.pools.end(), [](const auto& a, const auto& b) {
          return a.second.register_seq < b.second.register_seq;
        });
    if (oldest != client.pools.end()) {
      client.pools.erase(oldest);
    }
  }

  MappedShmPool pool;
  pool.pool_id = pool_id;
  pool.slot_count = slot_count;
  pool.slot_size = slot_size;
  pool.total_bytes = total_bytes;
  pool.width = msg.width;
  pool.height = msg.height;
  pool.stride = msg.stride;
  pool.fourcc = msg.fourcc;
  pool.register_seq = client.next_register_seq++;
  pool.mapped = mapped;
  client.pools.insert_or_assign(pool_id, std::move(pool));
}

void DesktopFrameIpcServer::HandleShmSlotReady(ClientSession& client, const FrameIpcMessage& msg) {
  const uint32_t pool_id = msg.PoolId();
  const uint32_t slot_index = msg.SlotIndex();
  auto it = client.pools.find(pool_id);
  if (it == client.pools.end()) {
    RecordRejection("slot_ready_unknown_pool");
    return;
  }
  MappedShmPool& pool = it->second;
  if (pool.mapped == nullptr || slot_index >= pool.slot_count) {
    RecordRejection("slot_ready_oob_slot");
    return;
  }
  if (msg.fourcc != pool.fourcc) {
    RecordRejection("slot_ready_fourcc_mismatch");
    return;
  }
  uint64_t needed = 0U;
  if (!ComputeDesktopFrameLayout(msg.width, msg.height, msg.stride, msg.fourcc, nullptr, &needed)) {
    RecordRejection("slot_ready_invalid_dims");
    return;
  }
  if (msg.SizeBytes() != 0U && msg.SizeBytes() < needed) {
    RecordRejection("slot_ready_truncated_size");
    return;
  }
  const uint64_t offset =
      kFramePoolHeaderBytes + static_cast<uint64_t>(slot_index) * pool.slot_size;
  if (needed > pool.slot_size || offset > pool.total_bytes ||
      needed > (pool.total_bytes - offset)) {
    RecordRejection("slot_ready_oob_payload");
    return;
  }

  auto* header = reinterpret_cast<FramePoolHeader*>(pool.mapped);
  FramePoolSlotControl& slot_ctrl = header->slots[slot_index];
  std::atomic_ref<uint64_t> ctrl_ref(slot_ctrl.ctrl);
  uint64_t cur = ctrl_ref.load(std::memory_order_acquire);
  const FrameSlotState st = SlotCtrlState(cur);
  if (st != FrameSlotState::kReady) {
    RecordTornOrStale(st == FrameSlotState::kWriting ? "slot_writing_in_progress"
                                                     : "slot_not_ready");
    return;
  }

  const uint64_t reading_val = MakeSlotCtrl(SlotCtrlGen(cur), FrameSlotState::kReading);
  if (!ctrl_ref.compare_exchange_strong(cur, reading_val, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
    RecordTornOrStale("slot_contested_cas");
    return;
  }

  if (slot_ctrl.frame_index != msg.frame_index || slot_ctrl.width != msg.width ||
      slot_ctrl.height != msg.height || slot_ctrl.stride != msg.stride) {
    uint64_t expected_reading = reading_val;
    const uint64_t restored_ready = MakeSlotCtrl(SlotCtrlGen(reading_val), FrameSlotState::kReady);
    (void)ctrl_ref.compare_exchange_strong(expected_reading, restored_ready,
                                           std::memory_order_release, std::memory_order_relaxed);
    RecordTornOrStale("slot_superseded_stale_msg");
    return;
  }

  SlotReleaseGuard release_guard(ctrl_ref, reading_val, &torn_frames_dropped_, pool_id, slot_index);

  ReceivedDesktopFrame frame;
  frame.display_id = msg.display_id;
  frame.timestamp_ms = msg.timestamp_ms;
  frame.frame_index = msg.frame_index;
  frame.width = msg.width;
  frame.height = msg.height;
  frame.stride = msg.stride;
  frame.fourcc = msg.fourcc;
  frame.size_bytes = needed;
  frame.bgra_view = std::span<const uint8_t>(pool.mapped + offset, static_cast<size_t>(needed));

  received_frames_.fetch_add(1U, std::memory_order_relaxed);
  InvokeFrameCallback(frame);
}

void DesktopFrameIpcServer::HandleDmaBufFrame(const FrameIpcMessage& msg,
                                              base::UniqueFd dmabuf_fd) {
  if (!dmabuf_fd.Valid() ||
      !ValidateDmaBufBounds(msg.width, msg.height, msg.stride, msg.fourcc, msg.SizeBytes())) {
    RecordRejection("dmabuf_invalid_bounds_or_fd");
    return;
  }

  ReceivedDesktopFrame frame;
  frame.display_id = msg.display_id;
  frame.timestamp_ms = msg.timestamp_ms;
  frame.frame_index = msg.frame_index;
  frame.width = msg.width;
  frame.height = msg.height;
  frame.stride = msg.stride;
  frame.fourcc = msg.fourcc;
  frame.drm_modifier = msg.DrmModifier();
  frame.size_bytes = msg.SizeBytes();
  frame.SetOwnedDmaBufFd(std::move(dmabuf_fd));

  received_frames_.fetch_add(1U, std::memory_order_relaxed);
  InvokeFrameCallback(frame);
}

bool DesktopFrameIpcServer::HandleClientReadable(ClientSession& client) {
  while (!stop_requested_.load(std::memory_order_acquire)) {
    FrameIpcMessage msg{};
    iovec iov{};
    iov.iov_base = &msg;
    iov.iov_len = sizeof(msg);

    alignas(cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int) * kMaxReceivedCmsgFds)];
    std::memset(cmsg_buf, 0, sizeof(cmsg_buf));

    msghdr hdr{};
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1U;
    hdr.msg_control = cmsg_buf;
    hdr.msg_controllen = sizeof(cmsg_buf);

    ssize_t n = 0;
    do {
      n = ::recvmsg(client.fd.Get(), &hdr, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return true;
      }
      return false;
    }

    // Wrap every received FD immediately in UniqueFd so malformed packets can never leak FDs.
    std::vector<base::UniqueFd> received_fds;
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
      if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
          static_cast<size_t>(cmsg->cmsg_len) >= static_cast<size_t>(CMSG_LEN(sizeof(int)))) {
        const size_t data_bytes =
            static_cast<size_t>(cmsg->cmsg_len) - static_cast<size_t>(CMSG_LEN(0));
        const size_t fd_count = data_bytes / sizeof(int);
        const auto* fds_ptr = reinterpret_cast<const unsigned char*>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < fd_count; ++i) {
          int raw_fd = -1;
          std::memcpy(&raw_fd, fds_ptr + i * sizeof(int), sizeof(int));
          if (raw_fd >= 0) {
            received_fds.emplace_back(raw_fd);
          }
        }
      }
    }

    if (n == 0) {
      return false;  // Clean peer EOF
    }

    if (static_cast<size_t>(n) != sizeof(FrameIpcMessage) ||
        (hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 || !msg.HasValidHeader()) {
      RecordRejection("malformed_or_truncated_header");
      continue;
    }

    switch (msg.MessageType()) {
      case FrameIpcMessageType::kRegisterShmPool:
        if (received_fds.size() != 1U) {
          RecordRejection("register_pool_wrong_fd_count");
          break;
        }
        HandleRegisterShmPool(client, msg, std::move(received_fds[0]));
        break;
      case FrameIpcMessageType::kShmSlotReady:
        HandleShmSlotReady(client, msg);
        break;
      case FrameIpcMessageType::kDmaBufFrame:
        if (received_fds.size() != 1U) {
          RecordRejection("dmabuf_wrong_fd_count");
          break;
        }
        HandleDmaBufFrame(msg, std::move(received_fds[0]));
        break;
      default:
        RecordRejection("unknown_message_type");
        break;
    }
  }
  return true;
}

void DesktopFrameIpcServer::WorkerLoop() {
  std::unordered_map<int, ClientSession> clients;
  std::vector<pollfd> pfds;

  while (!stop_requested_.load(std::memory_order_acquire)) {
    pfds.clear();
    pfds.push_back(pollfd{.fd = wakeup_fd_.Get(), .events = POLLIN, .revents = 0});
    pfds.push_back(pollfd{.fd = listen_fd_.Get(), .events = POLLIN, .revents = 0});
    for (const auto& [fd, _] : clients) {
      pfds.push_back(pollfd{.fd = fd, .events = POLLIN, .revents = 0});
    }

    const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), -1);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }

    if ((pfds[0].revents & POLLIN) != 0) {
      uint64_t drained = 0U;
      while (::read(wakeup_fd_.Get(), &drained, sizeof(drained)) > 0) {
      }
      if (stop_requested_.load(std::memory_order_acquire)) {
        break;
      }
    }

    if ((pfds[1].revents & POLLIN) != 0) {
      AcceptPendingClients(clients);
    }

    std::vector<int> dead_clients;
    for (size_t i = 2U; i < pfds.size(); ++i) {
      const short rev = pfds[i].revents;
      if (rev == 0) {
        continue;
      }
      auto it = clients.find(pfds[i].fd);
      if (it == clients.end()) {
        continue;
      }
      if ((rev & POLLIN) != 0) {
        if (!HandleClientReadable(it->second)) {
          dead_clients.push_back(pfds[i].fd);
          continue;
        }
      }
      if ((rev & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        dead_clients.push_back(pfds[i].fd);
      }
    }
    for (int fd : dead_clients) {
      clients.erase(fd);
    }
  }

  clients.clear();  // Unmaps all MappedShmPool regions and closes all client sockets cleanly.
}

}  // namespace openpico::common
