#include "openpico/base/tcp3_transport.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#if defined(__linux__) && !defined(TCP_NOTSENT_LOWAT)
#define TCP_NOTSENT_LOWAT 25
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <future>
#include <limits>
#include <random>
#include <type_traits>
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/socket_base.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::base {
namespace {

constexpr size_t kTcpRecvChunkBytes = 256U * 1024U;
constexpr size_t kTcpMaxSyncSendBatches = 8U;
constexpr size_t kTcpMaxSyncRecvReads = 8U;
constexpr size_t kReconnectNoChannelMaxPayloadBytes = 256U;
constexpr int kTcpListenBacklog = 128;
constexpr int kTcpAcceptBackoffMs = 50;

// ABI-exact prefix of Linux UAPI `struct tcp_info` (<linux/tcp.h>) up to `tcpi_snd_wnd`.
// Boost.Asio transitively includes <netinet/tcp.h>, which conflicts with <linux/tcp.h> and on
// glibc <= 2.39 (Ubuntu 24.04) omits tcpi_bytes_sent / tcpi_bytes_retrans / tcpi_snd_wnd.
struct LinuxTcpInfoUapi {
  uint8_t tcpi_state = 0;
  uint8_t tcpi_ca_state = 0;
  uint8_t tcpi_retransmits = 0;
  uint8_t tcpi_probes = 0;
  uint8_t tcpi_backoff = 0;
  uint8_t tcpi_options = 0;
  uint8_t tcpi_wscale = 0;
  uint8_t tcpi_flags = 0;

  uint32_t tcpi_rto = 0;
  uint32_t tcpi_ato = 0;
  uint32_t tcpi_snd_mss = 0;
  uint32_t tcpi_rcv_mss = 0;

  uint32_t tcpi_unacked = 0;
  uint32_t tcpi_sacked = 0;
  uint32_t tcpi_lost = 0;
  uint32_t tcpi_retrans = 0;
  uint32_t tcpi_fackets = 0;

  uint32_t tcpi_last_data_sent = 0;
  uint32_t tcpi_last_ack_sent = 0;
  uint32_t tcpi_last_data_recv = 0;
  uint32_t tcpi_last_ack_recv = 0;

  uint32_t tcpi_pmtu = 0;
  uint32_t tcpi_rcv_ssthresh = 0;
  uint32_t tcpi_rtt = 0;
  uint32_t tcpi_rttvar = 0;
  uint32_t tcpi_snd_ssthresh = 0;
  uint32_t tcpi_snd_cwnd = 0;
  uint32_t tcpi_advmss = 0;
  uint32_t tcpi_reordering = 0;

  uint32_t tcpi_rcv_rtt = 0;
  uint32_t tcpi_rcv_space = 0;

  uint32_t tcpi_total_retrans = 0;

  uint64_t tcpi_pacing_rate = 0;
  uint64_t tcpi_max_pacing_rate = 0;
  uint64_t tcpi_bytes_acked = 0;
  uint64_t tcpi_bytes_received = 0;
  uint32_t tcpi_segs_out = 0;
  uint32_t tcpi_segs_in = 0;

  uint32_t tcpi_notsent_bytes = 0;
  uint32_t tcpi_min_rtt = 0;
  uint32_t tcpi_data_segs_in = 0;
  uint32_t tcpi_data_segs_out = 0;

  uint64_t tcpi_delivery_rate = 0;

  uint64_t tcpi_busy_time = 0;
  uint64_t tcpi_rwnd_limited = 0;
  uint64_t tcpi_sndbuf_limited = 0;

  uint32_t tcpi_delivered = 0;
  uint32_t tcpi_delivered_ce = 0;

  uint64_t tcpi_bytes_sent = 0;
  uint64_t tcpi_bytes_retrans = 0;
  uint32_t tcpi_dsack_dups = 0;
  uint32_t tcpi_reord_seen = 0;

  uint32_t tcpi_rcv_ooopack = 0;
  uint32_t tcpi_snd_wnd = 0;
};

static_assert(std::is_standard_layout_v<LinuxTcpInfoUapi>);
static_assert(std::is_trivially_copyable_v<LinuxTcpInfoUapi>);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_retransmits) == 2U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_retransmits) ==
              offsetof(struct tcp_info, tcpi_retransmits));
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_snd_mss) == 16U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_snd_mss) ==
              offsetof(struct tcp_info, tcpi_snd_mss));
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_unacked) == 24U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_unacked) ==
              offsetof(struct tcp_info, tcpi_unacked));
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_rtt) == 68U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_rtt) == offsetof(struct tcp_info, tcpi_rtt));
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_snd_cwnd) == 80U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_snd_cwnd) ==
              offsetof(struct tcp_info, tcpi_snd_cwnd));
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_bytes_sent) == 200U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_bytes_retrans) == 208U);
static_assert(offsetof(LinuxTcpInfoUapi, tcpi_snd_wnd) == 228U);
static_assert(sizeof(LinuxTcpInfoUapi) == 232U);

// Value-type ConstBufferSequence passed into socket_.async_write_some() for single-syscall writev.
struct ConstBufferBatch {
  std::array<boost::asio::const_buffer, kTcp3MaxBatchBuffers> buffers{};
  size_t count = 0U;

  [[nodiscard]] const boost::asio::const_buffer* begin() const noexcept {
    return buffers.data();
  }
  [[nodiscard]] const boost::asio::const_buffer* end() const noexcept {
    return buffers.data() + count;
  }
};

void AppendPendingBuffers(const TcpPendingSend& entry, ConstBufferBatch* out) noexcept {
  if (entry.wire_bytes != nullptr) {
    const size_t total = entry.wire_bytes->size();
    if (entry.sent_offset < total && out->count < kTcp3MaxBatchBuffers) {
      out->buffers[out->count++] =
          boost::asio::buffer(entry.wire_bytes->data() + entry.sent_offset,
                              total - entry.sent_offset);
    }
    return;
  }

  const size_t hdr_len = static_cast<size_t>(entry.header_len);
  const size_t pay_len = entry.payload_bytes.size();
  if (entry.sent_offset < hdr_len) {
    if (out->count < kTcp3MaxBatchBuffers) {
      out->buffers[out->count++] =
          boost::asio::buffer(entry.header_bytes.data() + entry.sent_offset,
                              hdr_len - entry.sent_offset);
    }
    if (pay_len > 0U && out->count < kTcp3MaxBatchBuffers) {
      out->buffers[out->count++] = boost::asio::buffer(entry.payload_bytes.data(), pay_len);
    }
    return;
  }

  const size_t pay_off = entry.sent_offset - hdr_len;
  if (pay_off < pay_len && out->count < kTcp3MaxBatchBuffers) {
    out->buffers[out->count++] =
        boost::asio::buffer(entry.payload_bytes.data() + pay_off, pay_len - pay_off);
  }
}

template <typename BatchType>
[[nodiscard]] ConstBufferBatch BuildConstBufferBatch(const BatchType& batch) noexcept {
  ConstBufferBatch out{};
  for (size_t i = 0U; i < batch.count; ++i) {
    AppendPendingBuffers(batch.entries[i], &out);
  }
  return out;
}

template <typename BatchType>
[[nodiscard]] size_t AdvanceInflightBatch(BatchType& batch, size_t bytes_sent) noexcept {
  size_t left = bytes_sent;
  for (size_t i = 0U; i < batch.count; ++i) {
    const size_t rem = batch.entries[i].RemainingWireBytes();
    if (left >= rem) {
      left -= rem;
      batch.entries[i].sent_offset = batch.entries[i].TotalWireBytes();
    } else {
      batch.entries[i].sent_offset += left;
      return i;
    }
  }
  return batch.count;
}

[[nodiscard]] size_t DropQueuedVideoEntriesLocked(std::deque<TcpPendingSend>& queue,
                                                  bool skip_front) {
  if (queue.empty()) {
    return 0U;
  }
  size_t dropped = 0U;
  auto it = queue.begin();
  if (skip_front) {
    ++it;
  }
  while (it != queue.end()) {
    const auto& meta = it->media_metadata;
    if (meta.media_type == 2U && meta.droppable && !meta.is_closed_rap) {
      it = queue.erase(it);
      dropped += 1U;
    } else {
      ++it;
    }
  }
  return dropped;
}

template <typename BatchType>
void RestoreUntornInflightLocked(const std::shared_ptr<BatchType>& active_batch,
                                 std::deque<TcpPendingSend>& control_queue,
                                 std::deque<TcpPendingSend>& video_queue) {
  if (active_batch == nullptr || active_batch->count == 0U) {
    return;
  }
  auto& target = (static_cast<uint8_t>(active_batch->lane) == 1U) ? control_queue : video_queue;
  // Read-only copy from immutable in-flight batch so cancelled async ops never race.
  for (size_t idx = active_batch->count; idx > 0U; --idx) {
    const auto& entry = active_batch->entries[idx - 1U];
    if (entry.sent_offset == 0U && entry.channel != kChannelPrc1Hello &&
        entry.RemainingWireBytes() > 0U) {
      target.push_front(entry);
    }
  }
}

bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 64U) == 0U;
}

uint32_t ClampTcp3SendBufferBytes(uint32_t requested) noexcept {
  if (requested == 0U) {
    return kTcp3DefaultSendBufferBytes;
  }
  return std::clamp(requested, kTcp3MinSendBufferBytes, kTcp3MaxSendBufferBytes);
}

size_t QueryLinuxTcpOutQueueBytes(int fd) noexcept {
  if (fd < 0) {
    return 0U;
  }
#ifdef TIOCOUTQ
  int unsent = 0;
  if (::ioctl(fd, TIOCOUTQ, &unsent) == 0 && unsent > 0) {
    return static_cast<size_t>(unsent);
  }
#endif
  return 0U;
}

void PruneCompletedFrontLocked(std::deque<TcpPendingSend>& queue) {
  while (!queue.empty()) {
    if (queue.front().RemainingWireBytes() == 0U) {
      queue.pop_front();
      continue;
    }
    break;
  }
}

NetworkEndpoint FromAsioEndpoint(const boost::asio::ip::tcp::endpoint& ep) {
  return NetworkEndpoint{
      .host = ep.address().to_string(),
      .port = ep.port(),
  };
}

}  // namespace

void ApplyTcp3SocketOptions(int fd, bool is_ipv6, uint32_t send_buffer_bytes,
                            uint32_t recv_buffer_bytes, uint8_t dscp_tos,
                            const Tcp3TimingConfig& timing) {
  if (fd < 0) {
    return;
  }

  const int one = 1;
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  const int clamped_snd = static_cast<int>(ClampTcp3SendBufferBytes(send_buffer_bytes));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &clamped_snd, sizeof(clamped_snd));

#ifdef TCP_NOTSENT_LOWAT
  const int notsent_lowat = static_cast<int>(kTcp3NotSentLowatBytes);
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &notsent_lowat, sizeof(notsent_lowat));
#endif

  if (recv_buffer_bytes > 0) {
    const uint32_t max_int = static_cast<uint32_t>(std::numeric_limits<int>::max());
    const int clamped = static_cast<int>(std::min<uint32_t>(recv_buffer_bytes, max_int));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &clamped, sizeof(clamped));
  }

  (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  const int idle = timing.keepalive_idle_sec;
  const int intvl = timing.keepalive_intvl_sec;
  const int cnt = timing.keepalive_cnt;
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  (void)::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));

  const int tos = static_cast<int>(dscp_tos);
  if (is_ipv6) {
    (void)::setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &tos, sizeof(tos));
  } else {
    (void)::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
  }
}

bool PollLinuxTcpInfo(int fd, TcpInfoSnapshot* out_snapshot) noexcept {
  if (out_snapshot == nullptr) {
    return false;
  }
  *out_snapshot = TcpInfoSnapshot{};
  if (fd < 0) {
    return false;
  }
  LinuxTcpInfoUapi info{};
  socklen_t len = static_cast<socklen_t>(sizeof(info));
  if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) != 0) {
    return false;
  }
  const size_t returned = static_cast<size_t>(len);
  const auto has_field = [returned](size_t off, size_t sz) noexcept {
    return returned >= off + sz;
  };
  if (!has_field(offsetof(LinuxTcpInfoUapi, tcpi_snd_cwnd), sizeof(info.tcpi_snd_cwnd))) {
    return false;
  }

  out_snapshot->valid = 1U;
  out_snapshot->rtt_us = info.tcpi_rtt;
  const uint64_t mss = info.tcpi_snd_mss > 0 ? static_cast<uint64_t>(info.tcpi_snd_mss) : 1460ULL;
  const uint64_t inflight = static_cast<uint64_t>(info.tcpi_unacked) * mss;
  out_snapshot->bytes_in_flight = static_cast<uint32_t>(
      std::min<uint64_t>(inflight, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  if (has_field(offsetof(LinuxTcpInfoUapi, tcpi_bytes_sent), sizeof(info.tcpi_bytes_sent))) {
    out_snapshot->bytes_sent = info.tcpi_bytes_sent;
  }
  const uint64_t cwnd = static_cast<uint64_t>(info.tcpi_snd_cwnd) * mss;
  out_snapshot->cwnd_bytes = static_cast<uint32_t>(
      std::min<uint64_t>(cwnd, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  if (has_field(offsetof(LinuxTcpInfoUapi, tcpi_snd_wnd), sizeof(info.tcpi_snd_wnd))) {
    out_snapshot->snd_wnd_bytes = info.tcpi_snd_wnd;
  }
  if (has_field(offsetof(LinuxTcpInfoUapi, tcpi_bytes_retrans), sizeof(info.tcpi_bytes_retrans))) {
    out_snapshot->bytes_retrans = static_cast<uint32_t>(
        std::min<uint64_t>(info.tcpi_bytes_retrans,
                           static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
  }
  out_snapshot->retrans_timeouts = static_cast<uint32_t>(info.tcpi_retransmits);
  return true;
}

// -----------------------------------------------------------------------------
// TransportSessionTcp3
// -----------------------------------------------------------------------------

TransportSessionTcp3::TransportSessionTcp3(std::shared_ptr<TaskQueue> task_queue,
                                           boost::asio::ip::tcp::socket socket,
                                           const TransportSessionConfig& config,
                                           uint64_t reconnect_token,
                                           const Tcp3TimingConfig& timing)
    : task_queue_(std::move(task_queue)),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(std::move(socket)),
      config_(config),
      timing_(timing),
      reconnect_token_(reconnect_token),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kTcpRecvChunkBytes),
      first_byte_timer_(strand_),
      recovery_deadline_timer_(strand_),
      rebind_confirm_timer_(strand_),
      remaining_recovery_budget_ms_(timing.recovery_window_ms) {
  config_.framing.enable_packet = true;
  boost::system::error_code ec;
  if (socket_.is_open()) {
    native_fd_.store(socket_.native_handle(), std::memory_order_release);
    const auto loc = socket_.local_endpoint(ec);
    if (!ec) {
      local_endpoint_ = FromAsioEndpoint(loc);
    }
    ec.clear();
    const auto rem = socket_.remote_endpoint(ec);
    if (!ec) {
      remote_endpoint_ = FromAsioEndpoint(rem);
    }
  }
}

TransportSessionTcp3::~TransportSessionTcp3() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  CloseSocketQuietly();
}

NetworkEndpoint TransportSessionTcp3::LocalEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return local_endpoint_;
}

NetworkEndpoint TransportSessionTcp3::RemoteEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return remote_endpoint_;
}

void TransportSessionTcp3::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionTcp3::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (closed_.load(std::memory_order_acquire)) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    self->ApplySocketOptionsLocked();
    self->ArmFirstByteWatchdog();
    const uint64_t gen = self->socket_generation_.load(std::memory_order_acquire);
    self->StartAsyncRecv(gen);
    self->StartAsyncSend(gen);
  });
  return true;
}

void TransportSessionTcp3::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  auto clear_queues = [](TransportSessionTcp3& target) {
    std::lock_guard<std::mutex> lock(target.queue_mutex_);
    target.control_send_queue_.clear();
    target.video_send_queue_.clear();
    target.control_queued_bytes_ = 0U;
    target.video_queued_bytes_ = 0U;
    target.inflight_queued_bytes_ = 0U;
    target.inflight_oldest_video_ts_ms_ = 0;
    target.active_inflight_batch_.reset();
    target.inflight_batch_pool_.reset();
    target.sending_ = false;
    target.send_kick_pending_ = false;
    target.active_send_lane_ = ActiveSendLane::kNone;
    target.PublishQueuedAtomicsLocked();
  };
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    first_byte_timer_.cancel();
    recovery_deadline_timer_.cancel();
    rebind_confirm_timer_.cancel();
    CloseSocketQuietly();
    clear_queues(*this);
    return;
  }
  if (!task_queue_->IsCurrentThread()) {
    auto self = weak_from_this().lock();
    bool closed_on_strand = false;
    if (self != nullptr) {
      auto weak_self = weak_from_this();
      auto done = std::make_shared<std::promise<void>>();
      auto fut = done->get_future();
      boost::asio::post(strand_, [weak_self, done, clear_queues]() {
        if (auto locked = weak_self.lock()) {
          locked->first_byte_timer_.cancel();
          locked->recovery_deadline_timer_.cancel();
          locked->rebind_confirm_timer_.cancel();
          locked->CloseSocketQuietly();
          clear_queues(*locked);
        }
        done->set_value();
      });
      closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
    }
    if (!closed_on_strand) {
      first_byte_timer_.cancel();
      recovery_deadline_timer_.cancel();
      rebind_confirm_timer_.cancel();
      CloseSocketQuietly();
      clear_queues(*this);
    }
    return;
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clear_queues]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->first_byte_timer_.cancel();
    self->recovery_deadline_timer_.cancel();
    self->rebind_confirm_timer_.cancel();
    self->CloseSocketQuietly();
    clear_queues(*self);
  });
}

bool TransportSessionTcp3::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                    const TransportMediaMetadata& meta) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }

  // Drop droppable video while waiting for PRC1 socket recovery so rebind never blasts stale video.
  if (recovering_.load(std::memory_order_acquire) && meta.media_type == 2U && meta.droppable &&
      !meta.is_closed_rap) {
    return false;
  }

  std::array<std::byte, 5> header_bytes{};
  uint8_t header_len = 0U;
  if (!EncodeFrameHeader(config_.framing, channel_id, payload.size(), header_bytes, &header_len)) {
    return false;
  }
  const size_t framed_len = static_cast<size_t>(header_len) + payload.size();

  TcpPendingSend pending{};
  pending.header_bytes = header_bytes;
  pending.header_len = header_len;
  pending.payload_bytes = std::move(payload);
  pending.sent_offset = 0U;
  pending.enqueue_ts_ms = TimestampMs();
  pending.channel = channel_id;
  pending.media_metadata = meta;

  bool need_kick = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (meta.media_type == 2U) {
      const size_t total_video_bytes =
          video_queued_bytes_ +
          ((active_send_lane_ == ActiveSendLane::kVideo) ? inflight_queued_bytes_ : 0U);
      if (framed_len > kTcp3MaxVideoQueueBytes ||
          total_video_bytes > kTcp3MaxVideoQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 session video queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              total_video_bytes, framed_len, kTcp3MaxVideoQueueBytes, drop_n);
        }
        return false;
      }
      video_send_queue_.push_back(std::move(pending));
      video_queued_bytes_ += framed_len;
    } else {
      const size_t total_ctrl_bytes =
          control_queued_bytes_ +
          ((active_send_lane_ == ActiveSendLane::kControl) ? inflight_queued_bytes_ : 0U);
      if (framed_len > kTcp3MaxControlQueueBytes ||
          total_ctrl_bytes > kTcp3MaxControlQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 session control queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              total_ctrl_bytes, framed_len, kTcp3MaxControlQueueBytes, drop_n);
        }
        return false;
      }
      control_send_queue_.push_back(std::move(pending));
      control_queued_bytes_ += framed_len;
    }
    PublishQueuedAtomicsLocked();
    if (!sending_ && !send_kick_pending_) {
      send_kick_pending_ = true;
      need_kick = true;
    }
  }

  if (need_kick) {
    auto weak_self = weak_from_this();
    boost::asio::post(strand_, [weak_self]() {
      auto self = weak_self.lock();
      if (!self) {
        return;
      }
      if (!self->running_.load(std::memory_order_acquire) ||
          self->closed_.load(std::memory_order_acquire) ||
          self->recovering_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(self->queue_mutex_);
        self->send_kick_pending_ = false;
        return;
      }
      self->StartAsyncSend(self->socket_generation_.load(std::memory_order_acquire));
    });
  }
  return true;
}

size_t TransportSessionTcp3::QueuedBytes() const {
  const size_t userspace_bytes = queued_bytes_.load(std::memory_order_acquire);
  if (closed_.load(std::memory_order_acquire)) {
    return userspace_bytes;
  }
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  const int fd = native_fd_.load(std::memory_order_acquire);
  return userspace_bytes + QueryLinuxTcpOutQueueBytes(fd);
}

uint64_t TransportSessionTcp3::OldestQueuedAgeMs() const {
  const int64_t oldest = oldest_queued_ts_ms_.load(std::memory_order_acquire);
  if (oldest <= 0) {
    return 0;
  }
  const int64_t diff = TimestampMs() - oldest;
  return diff > 0 ? static_cast<uint64_t>(diff) : 0U;
}

size_t TransportSessionTcp3::DropQueuedMedia(bool skip_front) {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  const bool video_in_flight = sending_ && active_send_lane_ == ActiveSendLane::kVideo;
  const bool video_front_partial =
      !video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0U;
  const bool effective_skip = video_front_partial || (skip_front && !video_in_flight);
  const size_t dropped = DropQueuedVideoEntriesLocked(video_send_queue_, effective_skip);
  RecalculateQueuedStatsLocked();
  return dropped;
}

bool TransportSessionTcp3::PollTcpInfo(TcpInfoSnapshot* out_snapshot) const {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  return PollLinuxTcpInfo(native_fd_.load(std::memory_order_acquire), out_snapshot);
}

void TransportSessionTcp3::SetTcpSendBufferSize(uint32_t bytes) {
  if (bytes == 0 || bytes > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return;
  }
  const uint32_t clamped = ClampTcp3SendBufferBytes(bytes);
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clamped]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->config_.send_buffer_bytes = clamped;
    std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
    const int fd = self->native_fd_.load(std::memory_order_acquire);
    if (fd >= 0) {
      const int val = static_cast<int>(clamped);
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
#ifdef TCP_NOTSENT_LOWAT
      const int lowat = static_cast<int>(kTcp3NotSentLowatBytes);
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif
    }
  });
}

void TransportSessionTcp3::RebindSocket(boost::asio::ip::tcp::socket new_socket) {
  auto sock_holder = std::make_shared<boost::asio::ip::tcp::socket>(std::move(new_socket));
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, sock_holder]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      boost::system::error_code ec;
      sock_holder->close(ec);
      return;
    }

    const uint64_t new_gen = self->socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    {
      std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
      self->CloseSocketQuietlyLocked();
      self->socket_ = std::move(*sock_holder);
      self->native_fd_.store(self->socket_.is_open() ? self->socket_.native_handle() : -1,
                             std::memory_order_release);
    }

    boost::system::error_code ec;
    const auto loc = self->socket_.local_endpoint(ec);
    if (!ec) {
      std::lock_guard<std::mutex> lock(self->endpoint_mutex_);
      self->local_endpoint_ = FromAsioEndpoint(loc);
    }
    ec.clear();
    const auto rem = self->socket_.remote_endpoint(ec);
    if (!ec) {
      std::lock_guard<std::mutex> lock(self->endpoint_mutex_);
      self->remote_endpoint_ = FromAsioEndpoint(rem);
    }

    self->ApplySocketOptionsLocked();
    self->parser_.Reset();

    {
      std::lock_guard<std::mutex> lock(self->queue_mutex_);
      // Drop any torn front frame so wire boundaries remain clean after rebind.
      if (!self->control_send_queue_.empty() &&
          self->control_send_queue_.front().sent_offset > 0U) {
        self->control_send_queue_.pop_front();
      }
      if (!self->video_send_queue_.empty() && self->video_send_queue_.front().sent_offset > 0U) {
        self->video_send_queue_.pop_front();
      }
      RestoreUntornInflightLocked(self->active_inflight_batch_, self->control_send_queue_,
                                  self->video_send_queue_);
      self->active_inflight_batch_.reset();
      self->inflight_queued_bytes_ = 0U;
      self->inflight_oldest_video_ts_ms_ = 0;
      self->sending_ = false;
      self->send_kick_pending_ = false;
      self->active_send_lane_ = ActiveSendLane::kNone;
      self->RecalculateQueuedStatsLocked();
    }

    const bool was_recovering = self->recovering_.exchange(false, std::memory_order_acq_rel);
    self->recovery_deadline_timer_.cancel();
    self->rebind_confirm_timer_.cancel();

    if (was_recovering) {
      const int64_t now_ms = TimestampMs();
      const int64_t elapsed = std::max<int64_t>(0, now_ms - self->recovery_started_ms_);
      if (elapsed >= static_cast<int64_t>(self->remaining_recovery_budget_ms_)) {
        self->remaining_recovery_budget_ms_ = 0U;
      } else {
        self->remaining_recovery_budget_ms_ -= static_cast<uint32_t>(elapsed);
      }
      self->last_recovery_confirm_ms_ = now_ms;
      std::shared_ptr<ITransportSessionObserver> obs;
      {
        std::lock_guard<std::mutex> lock(self->observer_mutex_);
        obs = self->observer_.lock();
      }
      if (obs != nullptr) {
        obs->OnRecovered();
      }
    }

    self->StartAsyncRecv(new_gen);
    self->StartAsyncSend(new_gen);
  });
}

void TransportSessionTcp3::ApplySocketOptionsLocked() {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  if (!socket_.is_open()) {
    return;
  }
  boost::system::error_code nb_ec;
  socket_.non_blocking(true, nb_ec);
  boost::system::error_code ec;
  const auto ep = socket_.local_endpoint(ec);
  const bool is_ipv6 = !ec && ep.address().is_v6();
  ApplyTcp3SocketOptions(socket_.native_handle(), is_ipv6, config_.send_buffer_bytes,
                         config_.recv_buffer_bytes, config_.dscp_tos, timing_);
}

void TransportSessionTcp3::ArmFirstByteWatchdog() {
  const uint32_t watchdog_ms = config_.first_data_watchdog_ms > 0
                                   ? config_.first_data_watchdog_ms
                                   : timing_.first_byte_watchdog_ms;
  if (watchdog_ms == 0) {
    return;
  }
  first_byte_timer_.expires_after(std::chrono::milliseconds(watchdog_ms));
  auto weak_self = weak_from_this();
  first_byte_timer_.async_wait([weak_self](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || ec || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    if (self->total_recv_bytes_ == 0) {
      OPENPICO_LOG_WARN("TCP3 session receive no byte after {} ms",
                        self->timing_.first_byte_watchdog_ms);
      self->FailAndClose(kWatchdogNoDataErrorCode, "receive no byte after 3.5 seconds");
    }
  });
}

void TransportSessionTcp3::StartAsyncRecv(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open() || gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      boost::asio::bind_executor(
          strand_, [weak_self, gen](const boost::system::error_code& ec, size_t bytes_recvd) {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire) ||
                gen != self->socket_generation_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              self->TryRecoverFromNetworkError(ec, gen);
              return;
            }
            if (bytes_recvd > 0) {
              if (self->total_recv_bytes_ == 0) {
                self->first_byte_timer_.cancel();
              }
              self->total_recv_bytes_ += bytes_recvd;

              std::shared_ptr<ITransportSessionObserver> obs;
              {
                std::lock_guard<std::mutex> lock(self->observer_mutex_);
                obs = self->observer_.lock();
              }
              const NetworkEndpoint peer = self->RemoteEndpoint();
              auto deliver_frame = [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
                if (obs != nullptr) {
                  std::vector<std::byte> copy(payload.begin(), payload.end());
                  obs->OnReceiveData(ch, std::move(copy), peer);
                }
              };
              const bool ok = self->parser_.Feed(
                  std::span<const std::byte>(self->recv_chunk_.data(), bytes_recvd), deliver_frame);
              if (!ok) {
                self->FailAndClose(EINVAL, "TCP3 framing parse error");
                return;
              }
              // Drain additional immediately-available chunks synchronously without epoll churn.
              for (size_t drain = 0U; drain < kTcpMaxSyncRecvReads; ++drain) {
                if (!self->running_.load(std::memory_order_acquire) ||
                    self->closed_.load(std::memory_order_acquire) ||
                    gen != self->socket_generation_.load(std::memory_order_acquire) ||
                    !self->socket_.is_open()) {
                  return;
                }
                boost::system::error_code read_ec;
                const size_t extra =
                    self->socket_.read_some(boost::asio::buffer(self->recv_chunk_), read_ec);
                if (read_ec) {
                  if (read_ec == boost::asio::error::would_block ||
                      read_ec == boost::asio::error::try_again) {
                    break;
                  }
                  self->TryRecoverFromNetworkError(read_ec, gen);
                  return;
                }
                if (extra == 0U) {
                  break;
                }
                self->total_recv_bytes_ += extra;
                if (!self->parser_.Feed(std::span<const std::byte>(self->recv_chunk_.data(), extra),
                                        deliver_frame)) {
                  self->FailAndClose(EINVAL, "TCP3 framing parse error");
                  return;
                }
              }
            }
            self->StartAsyncRecv(gen);
          }));
}

void TransportSessionTcp3::StartAsyncSend(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      recovering_.load(std::memory_order_acquire) || !socket_.is_open() ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    send_kick_pending_ = false;
    return;
  }

  std::shared_ptr<InflightSendBatch> batch;
  for (size_t sync_iter = 0U; sync_iter < kTcpMaxSyncSendBatches; ++sync_iter) {
    if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
        recovering_.load(std::memory_order_acquire) || !socket_.is_open() ||
        gen != socket_generation_.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      send_kick_pending_ = false;
      if (batch != nullptr && inflight_batch_pool_ == nullptr) {
        inflight_batch_pool_ = std::move(batch);
      }
      return;
    }

    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      send_kick_pending_ = false;
      if (sending_) {
        if (batch != nullptr && inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        return;
      }
      PruneCompletedFrontLocked(control_send_queue_);
      PruneCompletedFrontLocked(video_send_queue_);

      ActiveSendLane chosen_lane = ActiveSendLane::kNone;
      if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0U) {
        chosen_lane = ActiveSendLane::kControl;
      } else if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0U) {
        chosen_lane = ActiveSendLane::kVideo;
      } else if (!control_send_queue_.empty()) {
        chosen_lane = ActiveSendLane::kControl;
      } else if (!video_send_queue_.empty()) {
        chosen_lane = ActiveSendLane::kVideo;
      }

      if (chosen_lane == ActiveSendLane::kNone) {
        if (batch != nullptr && inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        PublishQueuedAtomicsLocked();
        return;
      }

      if (batch == nullptr) {
        if (inflight_batch_pool_ != nullptr) {
          batch = std::move(inflight_batch_pool_);
        } else {
          batch = std::make_shared<InflightSendBatch>();
        }
      }
      batch->lane = chosen_lane;

      auto& lane_queue =
          (chosen_lane == ActiveSendLane::kControl) ? control_send_queue_ : video_send_queue_;
      size_t& lane_bytes =
          (chosen_lane == ActiveSendLane::kControl) ? control_queued_bytes_ : video_queued_bytes_;
      const size_t max_batch_bytes =
          (chosen_lane == ActiveSendLane::kControl) ? kTcp3MaxControlBatchBytes
                                                    : kTcp3MaxVideoBatchBytes;
      // Finish a single torn video frame before yielding immediately to waiting control traffic.
      const size_t max_frames =
          (chosen_lane == ActiveSendLane::kVideo && !control_send_queue_.empty())
              ? 1U
              : kTcp3MaxBatchFrames;

      while (!lane_queue.empty() && batch->count < max_frames) {
        const size_t rem = lane_queue.front().RemainingWireBytes();
        if (rem == 0U) {
          lane_queue.pop_front();
          continue;
        }
        if (batch->count > 0U && batch->total_bytes + rem > max_batch_bytes) {
          break;
        }
        const uint8_t ch = lane_queue.front().channel;
        if (batch->count > 0U && ch == kChannelPrc1Hello) {
          break;
        }
        batch->entries[batch->count] = std::move(lane_queue.front());
        lane_queue.pop_front();
        batch->count += 1U;
        batch->total_bytes += rem;
        lane_bytes = (lane_bytes >= rem) ? (lane_bytes - rem) : 0U;
        if (ch == kChannelPrc1Hello) {
          break;
        }
      }

      if (batch->count == 0U) {
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        PublishQueuedAtomicsLocked();
        return;
      }

      sending_ = true;
      active_send_lane_ = chosen_lane;
      active_inflight_batch_ = batch;
      inflight_queued_bytes_ = batch->total_bytes;
      inflight_oldest_video_ts_ms_ =
          (chosen_lane == ActiveSendLane::kVideo) ? batch->entries[0].enqueue_ts_ms : 0;
      PublishQueuedAtomicsLocked();
    }

    const ConstBufferBatch buf_batch = BuildConstBufferBatch(*batch);

    // Non-blocking synchronous writev fast path: drains ready batches without epoll round-trips.
    boost::system::error_code sync_ec;
    const size_t sync_sent = socket_.write_some(buf_batch, sync_ec);
    if (!sync_ec) {
      bool more_work = false;
      bool schedule_continuation = false;
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (active_inflight_batch_ != batch) {
          return;
        }
        const size_t first_unsent = AdvanceInflightBatch(*batch, sync_sent);
        if (first_unsent < batch->count) {
          auto& lane_queue = (batch->lane == ActiveSendLane::kControl) ? control_send_queue_
                                                                       : video_send_queue_;
          size_t& lane_bytes = (batch->lane == ActiveSendLane::kControl) ? control_queued_bytes_
                                                                         : video_queued_bytes_;
          for (size_t idx = batch->count; idx > first_unsent; --idx) {
            auto& entry = batch->entries[idx - 1U];
            const size_t rem = entry.RemainingWireBytes();
            if (rem > 0U) {
              lane_queue.push_front(std::move(entry));
              lane_bytes += rem;
            }
          }
        }
        active_inflight_batch_.reset();
        inflight_queued_bytes_ = 0U;
        inflight_oldest_video_ts_ms_ = 0;
        sending_ = false;
        active_send_lane_ = ActiveSendLane::kNone;
        PublishQueuedAtomicsLocked();
        more_work = !control_send_queue_.empty() || !video_send_queue_.empty();
        if (more_work && (sync_iter + 1U) >= kTcpMaxSyncSendBatches && !send_kick_pending_) {
          send_kick_pending_ = true;
          schedule_continuation = true;
        }
      }
      // Destroy completed payload vectors OUTSIDE queue_mutex_ to avoid malloc/mutex contention.
      batch->Clear();
      if (!more_work) {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        return;
      }
      if (schedule_continuation) {
        {
          std::lock_guard<std::mutex> lock(queue_mutex_);
          if (inflight_batch_pool_ == nullptr) {
            inflight_batch_pool_ = std::move(batch);
          }
        }
        auto weak_self = weak_from_this();
        boost::asio::post(strand_, [weak_self, gen]() {
          if (auto self = weak_self.lock()) {
            self->StartAsyncSend(gen);
          }
        });
        return;
      }
      continue;
    }

    if (sync_ec != boost::asio::error::would_block && sync_ec != boost::asio::error::try_again) {
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (active_inflight_batch_ == batch) {
          const size_t first_unsent = AdvanceInflightBatch(*batch, sync_sent);
          if (first_unsent < batch->count) {
            auto& lane_queue = (batch->lane == ActiveSendLane::kControl) ? control_send_queue_
                                                                         : video_send_queue_;
            for (size_t idx = batch->count; idx > first_unsent; --idx) {
              auto& entry = batch->entries[idx - 1U];
              if (entry.RemainingWireBytes() > 0U) {
                lane_queue.push_front(std::move(entry));
              }
            }
          }
          active_inflight_batch_.reset();
          inflight_queued_bytes_ = 0U;
          inflight_oldest_video_ts_ms_ = 0;
          sending_ = false;
          active_send_lane_ = ActiveSendLane::kNone;
          RecalculateQueuedStatsLocked();
        }
      }
      batch->Clear();
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
      }
      TryRecoverFromNetworkError(sync_ec, gen);
      return;
    }

    // Kernel send buffer full (EAGAIN/EWOULDBLOCK): arm epoll-driven async writev.
    auto weak_self = weak_from_this();
    socket_.async_write_some(
        buf_batch,
        boost::asio::bind_executor(
            strand_,
            [weak_self, batch, gen](const boost::system::error_code& ec,
                                    size_t bytes_sent) mutable {
              auto self = weak_self.lock();
              if (!self || gen != self->socket_generation_.load(std::memory_order_acquire)) {
                return;
              }
              if (!self->running_.load(std::memory_order_acquire) ||
                  self->closed_.load(std::memory_order_acquire)) {
                return;
              }

              {
                std::lock_guard<std::mutex> lock(self->queue_mutex_);
                if (self->active_inflight_batch_ != batch) {
                  return;
                }
                const size_t first_unsent = AdvanceInflightBatch(*batch, bytes_sent);
                if (first_unsent < batch->count) {
                  auto& lane_queue = (batch->lane == ActiveSendLane::kControl)
                                         ? self->control_send_queue_
                                         : self->video_send_queue_;
                  size_t& lane_bytes = (batch->lane == ActiveSendLane::kControl)
                                           ? self->control_queued_bytes_
                                           : self->video_queued_bytes_;
                  for (size_t idx = batch->count; idx > first_unsent; --idx) {
                    auto& entry = batch->entries[idx - 1U];
                    const size_t rem = entry.RemainingWireBytes();
                    if (rem > 0U) {
                      lane_queue.push_front(std::move(entry));
                      lane_bytes += rem;
                    }
                  }
                }
                self->active_inflight_batch_.reset();
                self->inflight_queued_bytes_ = 0U;
                self->inflight_oldest_video_ts_ms_ = 0;
                self->sending_ = false;
                self->active_send_lane_ = ActiveSendLane::kNone;
                if (ec) {
                  self->RecalculateQueuedStatsLocked();
                } else {
                  self->PublishQueuedAtomicsLocked();
                }
              }
              batch->Clear();
              {
                std::lock_guard<std::mutex> lock(self->queue_mutex_);
                if (self->inflight_batch_pool_ == nullptr) {
                  self->inflight_batch_pool_ = std::move(batch);
                }
              }

              if (ec) {
                self->TryRecoverFromNetworkError(ec, gen);
                return;
              }
              self->StartAsyncSend(gen);
            }));
    return;
  }
}

void TransportSessionTcp3::TryRecoverFromNetworkError(const boost::system::error_code& ec,
                                                      uint64_t gen) {
  if (gen != socket_generation_.load(std::memory_order_acquire) ||
      closed_.load(std::memory_order_acquire)) {
    return;
  }
  if (reconnect_token_ == 0 || !IsTransientNetworkError(ec, /*is_client=*/false)) {
    FailAndClose(ec.value(), ec.message());
    return;
  }
  if (recovering_.load(std::memory_order_acquire)) {
    return;
  }

  const int64_t now_ms = TimestampMs();
  if (last_recovery_confirm_ms_ == 0 ||
      (now_ms - last_recovery_confirm_ms_) >= static_cast<int64_t>(timing_.anti_flap_cooldown_ms)) {
    remaining_recovery_budget_ms_ = timing_.recovery_window_ms;
  }
  if (remaining_recovery_budget_ms_ == 0U) {
    FailAndClose(ec.value(), "TCP3 recovery budget exhausted");
    return;
  }

  recovering_.store(true, std::memory_order_release);
  recovery_started_ms_ = now_ms;
  CloseSocketQuietly();

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs) {
    obs->OnRecovering(remaining_recovery_budget_ms_);
  }

  recovery_deadline_timer_.expires_after(std::chrono::milliseconds(remaining_recovery_budget_ms_));
  auto weak_self = weak_from_this();
  recovery_deadline_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
    auto self = weak_self.lock();
    if (!self || timer_ec || !self->recovering_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    self->FailAndClose(ETIMEDOUT, "TCP3 server recovery window expired");
  });
}

void TransportSessionTcp3::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  first_byte_timer_.cancel();
  recovery_deadline_timer_.cancel();
  rebind_confirm_timer_.cancel();
  CloseSocketQuietly();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    control_send_queue_.clear();
    video_send_queue_.clear();
    control_queued_bytes_ = 0U;
    video_queued_bytes_ = 0U;
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
    active_inflight_batch_.reset();
    inflight_batch_pool_.reset();
    sending_ = false;
    send_kick_pending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
    PublishQueuedAtomicsLocked();
  }

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

void TransportSessionTcp3::PublishQueuedAtomicsLocked() noexcept {
  queued_bytes_.store(control_queued_bytes_ + video_queued_bytes_ + inflight_queued_bytes_,
                      std::memory_order_release);
  int64_t oldest_video_ts = inflight_oldest_video_ts_ms_;
  if (oldest_video_ts <= 0 && !video_send_queue_.empty()) {
    oldest_video_ts = video_send_queue_.front().enqueue_ts_ms;
  }
  oldest_queued_ts_ms_.store(oldest_video_ts, std::memory_order_release);
}

void TransportSessionTcp3::RecalculateQueuedStatsLocked() {
  size_t control_total = 0U;
  for (const auto& entry : control_send_queue_) {
    control_total += entry.RemainingWireBytes();
  }
  size_t video_total = 0U;
  for (const auto& entry : video_send_queue_) {
    video_total += entry.RemainingWireBytes();
  }
  control_queued_bytes_ = control_total;
  video_queued_bytes_ = video_total;
  if (active_inflight_batch_ == nullptr) {
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
  }
  PublishQueuedAtomicsLocked();
}

void TransportSessionTcp3::CloseSocketQuietlyLocked() {
  native_fd_.store(-1, std::memory_order_release);
  if (socket_.is_open()) {
    boost::system::error_code ec;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }
}

void TransportSessionTcp3::CloseSocketQuietly() {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  CloseSocketQuietlyLocked();
}

// -----------------------------------------------------------------------------
// TransportServerTcp3
// -----------------------------------------------------------------------------

struct TransportServerTcp3::PendingSocketGuard {
  explicit PendingSocketGuard(std::atomic<size_t>* counter) noexcept : counter_(counter) {
    if (counter_ != nullptr) {
      counter_->fetch_add(1U, std::memory_order_acq_rel);
    }
  }
  ~PendingSocketGuard() {
    if (counter_ != nullptr) {
      counter_->fetch_sub(1U, std::memory_order_acq_rel);
    }
  }
  PendingSocketGuard(const PendingSocketGuard&) = delete;
  PendingSocketGuard& operator=(const PendingSocketGuard&) = delete;

 private:
  std::atomic<size_t>* counter_ = nullptr;
};

TransportServerTcp3::TransportServerTcp3(const TransportServerConfig& config,
                                         std::shared_ptr<TaskQueue> task_queue,
                                         const Tcp3TimingConfig& timing)
    : config_(config),
      timing_(timing),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("tcp3-srv")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      acceptor_(strand_),
      accept_backoff_timer_(strand_) {
  config_.session_framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportServerTcp3::~TransportServerTcp3() {
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  accept_backoff_timer_.cancel();
  boost::system::error_code ec;
  acceptor_.close(ec);
}

bool TransportServerTcp3::Start(std::weak_ptr<ITransportServerObserver> observer) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observer_ = std::move(observer);
  }

  boost::system::error_code ec;
  boost::asio::ip::address bind_addr = boost::asio::ip::address_v4::any();
  if (!config_.local_addr.host.empty() && config_.local_addr.host != "0.0.0.0") {
    auto parsed = boost::asio::ip::make_address(config_.local_addr.host, ec);
    if (!ec) {
      bind_addr = parsed;
    } else {
      running_.store(false, std::memory_order_release);
      return false;
    }
  }

  const boost::asio::ip::tcp::endpoint ep(bind_addr, config_.local_addr.port);
  acceptor_.open(ep.protocol(), ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
  ec.clear();
  const int acc_snd_buf = static_cast<int>(ClampTcp3SendBufferBytes(
      config_.session_send_buffer_bytes));
  const int acc_rcv_buf = static_cast<int>(config_.accept_buffer_bytes);
  (void)::setsockopt(acceptor_.native_handle(), SOL_SOCKET, SO_SNDBUF, &acc_snd_buf,
                     sizeof(acc_snd_buf));
  (void)::setsockopt(acceptor_.native_handle(), SOL_SOCKET, SO_RCVBUF, &acc_rcv_buf,
                     sizeof(acc_rcv_buf));

  acceptor_.bind(ep, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  acceptor_.listen(kTcpListenBacklog, ec);
  if (ec) {
    acceptor_.close(ec);
    running_.store(false, std::memory_order_release);
    return false;
  }

  const auto bound = acceptor_.local_endpoint(ec);
  if (!ec) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    bound_endpoint_ = FromAsioEndpoint(bound);
  }

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    if (auto self = weak_self.lock()) {
      self->StartAccept();
    }
  });
  return true;
}

void TransportServerTcp3::Stop() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (was_running) {
    if (!task_queue_->IsRunning()) {
      (void)task_queue_->WaitUntilStopped();
      accept_backoff_timer_.cancel();
      boost::system::error_code ec;
      acceptor_.close(ec);
    } else if (!task_queue_->IsCurrentThread()) {
      auto self = weak_from_this().lock();
      bool closed_on_strand = false;
      if (self != nullptr) {
        auto weak_self = weak_from_this();
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        boost::asio::post(strand_, [weak_self, done]() {
          if (auto locked = weak_self.lock()) {
            locked->accept_backoff_timer_.cancel();
            boost::system::error_code ec;
            locked->acceptor_.cancel(ec);
            locked->acceptor_.close(ec);
          }
          done->set_value();
        });
        closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
      }
      if (!closed_on_strand) {
        accept_backoff_timer_.cancel();
        boost::system::error_code ec;
        acceptor_.cancel(ec);
        acceptor_.close(ec);
      }
    } else {
      auto weak_self = weak_from_this();
      boost::asio::post(strand_, [weak_self]() {
        if (auto self = weak_self.lock()) {
          self->accept_backoff_timer_.cancel();
          boost::system::error_code ec;
          self->acceptor_.cancel(ec);
          self->acceptor_.close(ec);
        }
      });
    }
  }
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

NetworkEndpoint TransportServerTcp3::BoundEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return bound_endpoint_;
}

void TransportServerTcp3::StartAccept() {
  if (!running_.load(std::memory_order_acquire) || !acceptor_.is_open()) {
    return;
  }
  auto client_sock = std::make_shared<boost::asio::ip::tcp::socket>(task_queue_->Executor());
  auto weak_self = weak_from_this();
  acceptor_.async_accept(*client_sock,
                         [weak_self, client_sock](const boost::system::error_code& ec) {
                           auto self = weak_self.lock();
                           if (!self || !self->running_.load(std::memory_order_acquire)) {
                             return;
                           }
                           if (!ec) {
                             if (self->pending_sockets_.load(std::memory_order_acquire) >=
                                 kTcp3MaxPendingSockets) {
                               const uint64_t rej_n = ++self->pending_reject_count_;
                               if (ShouldLogRateLimited(rej_n)) {
                                 OPENPICO_LOG_WARN(
                                     "TCP3 pending socket cap ({}) reached; rejecting client "
                                     "(count={})",
                                     kTcp3MaxPendingSockets, rej_n);
                               }
                               boost::system::error_code close_ec;
                               client_sock->close(close_ec);
                               self->StartAccept();
                               return;
                             }
                             auto guard =
                                 std::make_shared<PendingSocketGuard>(&self->pending_sockets_);
                             self->HandleAcceptedSocket(client_sock, std::move(guard));
                             self->StartAccept();
                             return;
                           }
                           if (ec == boost::asio::error::operation_aborted) {
                             return;
                           }
                           const uint64_t err_n = ++self->accept_error_count_;
                           if (ShouldLogRateLimited(err_n)) {
                             OPENPICO_LOG_WARN(
                                 "TCP3 accept error (backing off {} ms, count={}): {}",
                                 kTcpAcceptBackoffMs, err_n, ec.message());
                           }
                           self->accept_backoff_timer_.expires_after(
                               std::chrono::milliseconds(kTcpAcceptBackoffMs));
                           self->accept_backoff_timer_.async_wait(
                               [weak_self](const boost::system::error_code& timer_ec) {
                                 auto locked = weak_self.lock();
                                 if (locked && !timer_ec &&
                                     locked->running_.load(std::memory_order_acquire)) {
                                   locked->StartAccept();
                                 }
                               });
                         });
}

void TransportServerTcp3::HandleAcceptedSocket(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  auto peek_buf = std::make_shared<std::array<std::byte, 17>>();
  auto deadline_timer = std::make_shared<boost::asio::steady_timer>(strand_);
  auto retry_timer = std::make_shared<boost::asio::steady_timer>(strand_);
  auto finished = std::make_shared<std::atomic<bool>>(false);

  deadline_timer->expires_after(std::chrono::milliseconds(timing_.hello_peek_timeout_ms));
  auto weak_self = weak_from_this();
  deadline_timer->async_wait(
      [weak_self, socket, retry_timer, finished,
       pending_guard](const boost::system::error_code& ec) mutable {
        auto self = weak_self.lock();
        if (!self || ec || !self->running_.load(std::memory_order_acquire)) {
          return;
        }
        bool expected = false;
        if (finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
          retry_timer->cancel();
          boost::system::error_code cancel_ec;
          socket->cancel(cancel_ec);
          pending_guard.reset();
          self->CreateTransportSession(socket, 0U);
        }
      });

  PeekReconnectHello(std::move(socket), std::move(peek_buf), std::move(deadline_timer),
                     std::move(retry_timer), std::move(finished), std::move(pending_guard));
}

void TransportServerTcp3::PeekReconnectHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket,
    std::shared_ptr<std::array<std::byte, 17>> peek_buf,
    std::shared_ptr<boost::asio::steady_timer> deadline_timer,
    std::shared_ptr<boost::asio::steady_timer> retry_timer,
    std::shared_ptr<std::atomic<bool>> finished,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  if (!running_.load(std::memory_order_acquire) || finished->load(std::memory_order_acquire)) {
    return;
  }
  auto weak_self = weak_from_this();
  socket->async_receive(
      boost::asio::buffer(*peek_buf), boost::asio::socket_base::message_peek,
      boost::asio::bind_executor(
          strand_,
          [weak_self, socket, peek_buf, deadline_timer, retry_timer, finished,
           pending_guard](const boost::system::error_code& ec, size_t n) mutable {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire) ||
                finished->load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              bool expected = false;
              if (finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                deadline_timer->cancel();
                retry_timer->cancel();
                boost::system::error_code close_ec;
                socket->close(close_ec);
              }
              return;
            }

            uint64_t token = 0;
            size_t prefix_len = 0;
            const auto cls = ClassifyHelloPrefix(std::span<const std::byte>(peek_buf->data(), n),
                                                 &token, &prefix_len);
            if (cls == HelloClassification::kIncomplete) {
              const auto retry_delay = std::chrono::milliseconds(self->timing_.hello_peek_retry_ms);
              retry_timer->expires_after(retry_delay);
              retry_timer->async_wait(
                  [weak_self, socket, peek_buf, deadline_timer, retry_timer, finished,
                   pending_guard](const boost::system::error_code& wait_ec) mutable {
                    auto locked = weak_self.lock();
                    if (locked && !wait_ec && !finished->load(std::memory_order_acquire)) {
                      locked->PeekReconnectHello(socket, peek_buf, deadline_timer, retry_timer,
                                                 finished, std::move(pending_guard));
                    }
                  });
              return;
            }

            bool expected = false;
            if (!finished->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
              return;
            }
            deadline_timer->cancel();
            retry_timer->cancel();

            if (cls == HelloClassification::kMatched) {
              self->DrainReconnectHello(socket, token, prefix_len, std::move(pending_guard));
            } else {
              pending_guard.reset();
              self->CreateTransportSession(socket, 0U);
            }
          }));
}

void TransportServerTcp3::DrainReconnectHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token, size_t prefix_len,
    std::shared_ptr<PendingSocketGuard> pending_guard) {
  auto drain_buf = std::make_shared<std::vector<std::byte>>(prefix_len);
  auto weak_self = weak_from_this();
  boost::asio::async_read(
      *socket, boost::asio::buffer(*drain_buf), boost::asio::transfer_all(),
      boost::asio::bind_executor(
          strand_, [weak_self, socket, drain_buf, token,
                    pending_guard](const boost::system::error_code& ec, size_t) mutable {
            auto self = weak_self.lock();
            if (!self || !self->running_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              OPENPICO_LOG_WARN("TCP3 drain reconnect hello failed (closing socket): {}",
                                ec.message());
              boost::system::error_code close_ec;
              socket->close(close_ec);
              return;
            }
            pending_guard.reset();
            self->DispatchAfterHello(socket, token);
          }));
}

void TransportServerTcp3::PruneExpiredSessionsLocked() {
  for (auto it = sessions_by_token_.begin(); it != sessions_by_token_.end();) {
    if (it->second.expired()) {
      it = sessions_by_token_.erase(it);
    } else {
      ++it;
    }
  }
}

void TransportServerTcp3::DispatchAfterHello(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token) {
  std::shared_ptr<TransportSessionTcp3> existing;
  if (token != 0U) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    PruneExpiredSessionsLocked();
    auto it = sessions_by_token_.find(token);
    if (it != sessions_by_token_.end()) {
      auto locked = it->second.lock();
      if (locked != nullptr && locked->IsRunning()) {
        existing = std::move(locked);
      } else {
        sessions_by_token_.erase(it);
      }
    }
  }

  if (existing != nullptr) {
    existing->RebindSocket(std::move(*socket));
  } else {
    CreateTransportSession(std::move(socket), token);
  }
}

void TransportServerTcp3::CreateTransportSession(
    std::shared_ptr<boost::asio::ip::tcp::socket> socket, uint64_t token) {
  TransportSessionConfig sess_cfg{};
  sess_cfg.type = TransportType::kTcp;
  sess_cfg.framing = config_.session_framing;
  sess_cfg.framing.enable_packet = true;
  sess_cfg.send_buffer_bytes = config_.session_send_buffer_bytes;
  sess_cfg.recv_buffer_bytes = config_.session_recv_buffer_bytes;
  sess_cfg.dscp_tos = config_.dscp_tos;

  auto session = std::make_shared<TransportSessionTcp3>(task_queue_, std::move(*socket), sess_cfg,
                                                        token, timing_);
  if (token != 0U) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    PruneExpiredSessionsLocked();
    sessions_by_token_[token] = session;
  }

  std::shared_ptr<ITransportServerObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnSessionAccepted(std::move(session));
  } else {
    session->Close();
  }
}

// -----------------------------------------------------------------------------
// TransportClientTcp3
// -----------------------------------------------------------------------------

TransportClientTcp3::TransportClientTcp3(const TransportClientConfig& config,
                                         std::shared_ptr<TaskQueue> task_queue,
                                         const Tcp3TimingConfig& timing)
    : config_(config),
      timing_(timing),
      owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue) : std::make_shared<TaskQueue>("tcp3-cli")),
      strand_(boost::asio::make_strand(task_queue_->Executor())),
      socket_(strand_),
      remote_endpoint_(config.remote_addr),
      parser_(FramingMode{.enable_packet = true, .enable_channel = config.framing.enable_channel},
              kDefaultParserInitialCapacity),
      recv_chunk_(kTcpRecvChunkBytes),
      connect_timer_(strand_),
      recovery_deadline_timer_(strand_),
      reconnect_attempt_timer_(strand_),
      reconnect_confirm_timer_(strand_),
      remaining_recovery_budget_ms_(timing.recovery_window_ms) {
  config_.framing.enable_packet = true;
  if (owns_task_queue_) {
    task_queue_->Start();
  }
}

TransportClientTcp3::~TransportClientTcp3() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
  CloseSocketQuietly();
}

NetworkEndpoint TransportClientTcp3::LocalEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return local_endpoint_;
}

NetworkEndpoint TransportClientTcp3::RemoteEndpoint() const {
  std::lock_guard<std::mutex> lock(endpoint_mutex_);
  return remote_endpoint_;
}

void TransportClientTcp3::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

uint64_t TransportClientTcp3::GenerateNonZeroToken() {
  std::random_device rd;
  const uint64_t seed =
      (static_cast<uint64_t>(rd()) << 32U) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(TimestampMs());
  std::mt19937_64 rng(seed);
  uint64_t tok = 0;
  while (tok == 0U) {
    tok = rng();
  }
  return tok;
}

bool TransportClientTcp3::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (!config_.remote_addr.IsValid()) {
    running_.store(false, std::memory_order_release);
    return false;
  }
  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  boost::system::error_code ec;
  const auto addr = boost::asio::ip::make_address(config_.remote_addr.host, ec);
  if (ec) {
    running_.store(false, std::memory_order_release);
    return false;
  }
  remote_asio_endpoint_ = boost::asio::ip::tcp::endpoint(addr, config_.remote_addr.port);
  reconnect_token_ = GenerateNonZeroToken();

  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    const uint64_t gen = self->socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    boost::system::error_code open_ec;
    self->socket_.open(self->remote_asio_endpoint_.protocol(), open_ec);
    if (open_ec) {
      self->FailAndClose(open_ec.value(), open_ec.message());
      return;
    }

    if (!self->config_.local_addr.host.empty()) {
      boost::system::error_code bind_ec;
      const auto local_ip = boost::asio::ip::make_address(self->config_.local_addr.host, bind_ec);
      if (!bind_ec) {
        self->socket_.bind(boost::asio::ip::tcp::endpoint(local_ip, self->config_.local_addr.port),
                           bind_ec);
      }
    }

    self->connect_timer_.expires_after(std::chrono::milliseconds(self->timing_.connect_timeout_ms));
    self->connect_timer_.async_wait([weak_self, gen](const boost::system::error_code& timer_ec) {
      auto locked = weak_self.lock();
      if (!locked || timer_ec ||
          gen != locked->socket_generation_.load(std::memory_order_acquire) ||
          locked->connected_once_ || locked->closed_.load(std::memory_order_acquire)) {
        return;
      }
      locked->FailAndClose(ETIMEDOUT, "TCP3 initial connect timeout");
    });

    self->socket_.async_connect(
        self->remote_asio_endpoint_,
        [weak_self, gen](const boost::system::error_code& conn_ec) {
          if (auto locked = weak_self.lock()) {
            locked->HandleInitialConnect(conn_ec, gen);
          }
        });
  });
  return true;
}

void TransportClientTcp3::Close() {
  closed_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  auto clear_queues = [](TransportClientTcp3& target) {
    std::lock_guard<std::mutex> lock(target.queue_mutex_);
    target.control_send_queue_.clear();
    target.video_send_queue_.clear();
    target.control_queued_bytes_ = 0U;
    target.video_queued_bytes_ = 0U;
    target.inflight_queued_bytes_ = 0U;
    target.inflight_oldest_video_ts_ms_ = 0;
    target.active_inflight_batch_.reset();
    target.inflight_batch_pool_.reset();
    target.sending_ = false;
    target.send_kick_pending_ = false;
    target.active_send_lane_ = ActiveSendLane::kNone;
    target.PublishQueuedAtomicsLocked();
  };
  if (!task_queue_->IsRunning()) {
    (void)task_queue_->WaitUntilStopped();
    connect_timer_.cancel();
    recovery_deadline_timer_.cancel();
    reconnect_attempt_timer_.cancel();
    reconnect_confirm_timer_.cancel();
    CloseSocketQuietly();
    clear_queues(*this);
    if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return;
  }
  if (!task_queue_->IsCurrentThread()) {
    auto self = weak_from_this().lock();
    bool closed_on_strand = false;
    if (self != nullptr) {
      auto weak_self = weak_from_this();
      auto done = std::make_shared<std::promise<void>>();
      auto fut = done->get_future();
      boost::asio::post(strand_, [weak_self, done, clear_queues]() {
        if (auto locked = weak_self.lock()) {
          locked->connect_timer_.cancel();
          locked->recovery_deadline_timer_.cancel();
          locked->reconnect_attempt_timer_.cancel();
          locked->reconnect_confirm_timer_.cancel();
          locked->CloseSocketQuietly();
          clear_queues(*locked);
        }
        done->set_value();
      });
      closed_on_strand = WaitForTaskQueueFuture(*task_queue_, fut);
    }
    if (!closed_on_strand) {
      connect_timer_.cancel();
      recovery_deadline_timer_.cancel();
      reconnect_attempt_timer_.cancel();
      reconnect_confirm_timer_.cancel();
      CloseSocketQuietly();
      clear_queues(*this);
    }
    if (owns_task_queue_ && task_queue_ != nullptr) {
      task_queue_->Stop();
    }
    return;
  }
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clear_queues]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->connect_timer_.cancel();
    self->recovery_deadline_timer_.cancel();
    self->reconnect_attempt_timer_.cancel();
    self->reconnect_confirm_timer_.cancel();
    self->CloseSocketQuietly();
    clear_queues(*self);
  });
}

bool TransportClientTcp3::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                   const TransportMediaMetadata& meta) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire)) {
    return false;
  }

  // Upstream client reconnect send-filter (WP-2 §2.4): while reconnecting, drop all non-control
  // frames (keep only ch == 0 when channel_flag, or payload_size <= 256 when !channel_flag).
  if (reconnecting_.load(std::memory_order_acquire)) {
    const bool keep = config_.framing.enable_channel
                          ? (channel_id == kChannelControlRpc)
                          : (payload.size() <= kReconnectNoChannelMaxPayloadBytes);
    if (!keep) {
      return false;
    }
  }

  std::array<std::byte, 5> header_bytes{};
  uint8_t header_len = 0U;
  if (!EncodeFrameHeader(config_.framing, channel_id, payload.size(), header_bytes, &header_len)) {
    return false;
  }
  const size_t framed_len = static_cast<size_t>(header_len) + payload.size();

  TcpPendingSend pending{};
  pending.header_bytes = header_bytes;
  pending.header_len = header_len;
  pending.payload_bytes = std::move(payload);
  pending.sent_offset = 0U;
  pending.enqueue_ts_ms = TimestampMs();
  pending.channel = channel_id;
  pending.media_metadata = meta;

  bool need_kick = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (meta.media_type == 2U) {
      const size_t total_video_bytes =
          video_queued_bytes_ +
          ((active_send_lane_ == ActiveSendLane::kVideo) ? inflight_queued_bytes_ : 0U);
      if (framed_len > kTcp3MaxVideoQueueBytes ||
          total_video_bytes > kTcp3MaxVideoQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 client video queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              total_video_bytes, framed_len, kTcp3MaxVideoQueueBytes, drop_n);
        }
        return false;
      }
      video_send_queue_.push_back(std::move(pending));
      video_queued_bytes_ += framed_len;
    } else {
      const size_t total_ctrl_bytes =
          control_queued_bytes_ +
          ((active_send_lane_ == ActiveSendLane::kControl) ? inflight_queued_bytes_ : 0U);
      if (framed_len > kTcp3MaxControlQueueBytes ||
          total_ctrl_bytes > kTcp3MaxControlQueueBytes - framed_len) {
        const uint64_t drop_n = ++send_drop_count_;
        if (ShouldLogRateLimited(drop_n)) {
          OPENPICO_LOG_WARN(
              "TCP3 client control queue cap reached (queued={}B, frame={}B, cap={}B, drops={})",
              total_ctrl_bytes, framed_len, kTcp3MaxControlQueueBytes, drop_n);
        }
        return false;
      }
      control_send_queue_.push_back(std::move(pending));
      control_queued_bytes_ += framed_len;
    }
    PublishQueuedAtomicsLocked();
    if (!sending_ && !send_kick_pending_) {
      send_kick_pending_ = true;
      need_kick = true;
    }
  }

  if (need_kick) {
    auto weak_self = weak_from_this();
    boost::asio::post(strand_, [weak_self]() {
      auto self = weak_self.lock();
      if (!self) {
        return;
      }
      if (!self->running_.load(std::memory_order_acquire) ||
          self->closed_.load(std::memory_order_acquire) ||
          !self->socket_connected_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(self->queue_mutex_);
        self->send_kick_pending_ = false;
        return;
      }
      self->StartAsyncSend(self->socket_generation_.load(std::memory_order_acquire));
    });
  }
  return true;
}

size_t TransportClientTcp3::QueuedBytes() const {
  const size_t userspace_bytes = queued_bytes_.load(std::memory_order_acquire);
  if (closed_.load(std::memory_order_acquire)) {
    return userspace_bytes;
  }
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  const int fd = native_fd_.load(std::memory_order_acquire);
  return userspace_bytes + QueryLinuxTcpOutQueueBytes(fd);
}

uint64_t TransportClientTcp3::OldestQueuedAgeMs() const {
  const int64_t oldest = oldest_queued_ts_ms_.load(std::memory_order_acquire);
  if (oldest <= 0) {
    return 0;
  }
  const int64_t diff = TimestampMs() - oldest;
  return diff > 0 ? static_cast<uint64_t>(diff) : 0U;
}

size_t TransportClientTcp3::DropQueuedMedia(bool skip_front) {
  std::lock_guard<std::mutex> lock(queue_mutex_);
  const bool video_in_flight = sending_ && active_send_lane_ == ActiveSendLane::kVideo;
  const bool video_front_partial =
      !video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0U;
  const bool effective_skip = video_front_partial || (skip_front && !video_in_flight);
  const size_t dropped = DropQueuedVideoEntriesLocked(video_send_queue_, effective_skip);
  RecalculateQueuedStatsLocked();
  return dropped;
}

bool TransportClientTcp3::PollTcpInfo(TcpInfoSnapshot* out_snapshot) const {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  return PollLinuxTcpInfo(native_fd_.load(std::memory_order_acquire), out_snapshot);
}

void TransportClientTcp3::SetTcpSendBufferSize(uint32_t bytes) {
  if (bytes == 0 || bytes > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return;
  }
  const uint32_t clamped = ClampTcp3SendBufferBytes(bytes);
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self, clamped]() {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->config_.send_buffer_bytes = clamped;
    std::lock_guard<std::mutex> fd_lock(self->fd_mutex_);
    const int fd = self->native_fd_.load(std::memory_order_acquire);
    if (fd >= 0) {
      const int val = static_cast<int>(clamped);
      (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &val, sizeof(val));
#ifdef TCP_NOTSENT_LOWAT
      const int lowat = static_cast<int>(kTcp3NotSentLowatBytes);
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif
    }
  });
}

void TransportClientTcp3::SimulateSocketDropForTest() {
  auto weak_self = weak_from_this();
  boost::asio::post(strand_, [weak_self]() {
    auto self = weak_self.lock();
    if (!self || !self->running_.load(std::memory_order_acquire) ||
        self->closed_.load(std::memory_order_acquire)) {
      return;
    }
    const uint64_t gen = self->socket_generation_.load(std::memory_order_acquire);
    self->CloseSocketQuietly();
    self->TryRecoverFromNetworkError(
        boost::system::error_code(ECONNRESET, boost::system::system_category()), gen);
  });
}

void TransportClientTcp3::EnqueueReconnectHelloLocked() {
  // Strip any unsent leading PRC1 hello from a prior retry so we never emit duplicate PRC1 frames.
  while (!control_send_queue_.empty() &&
         control_send_queue_.front().channel == kChannelPrc1Hello) {
    control_send_queue_.pop_front();
  }
  TcpPendingSend hello{};
  hello.header_len = 0U;
  hello.payload_bytes = BuildPrc1Hello(config_.framing.enable_channel, reconnect_token_);
  hello.sent_offset = 0U;
  hello.enqueue_ts_ms = TimestampMs();
  hello.channel = kChannelPrc1Hello;
  hello.media_metadata = {};
  control_send_queue_.push_front(std::move(hello));
  RecalculateQueuedStatsLocked();
}

void TransportClientTcp3::ApplySocketOptionsLocked() {
  int fd = -1;
  {
    std::lock_guard<std::mutex> fd_lock(fd_mutex_);
    if (!socket_.is_open()) {
      return;
    }
    boost::system::error_code nb_ec;
    socket_.non_blocking(true, nb_ec);
    fd = socket_.native_handle();
    native_fd_.store(fd, std::memory_order_release);
    const bool is_ipv6 = remote_asio_endpoint_.address().is_v6();
    ApplyTcp3SocketOptions(fd, is_ipv6, config_.send_buffer_bytes, config_.recv_buffer_bytes,
                           config_.dscp_tos, timing_);
  }
  boost::system::error_code ec;
  const auto loc = socket_.local_endpoint(ec);
  if (!ec) {
    std::lock_guard<std::mutex> lock(endpoint_mutex_);
    local_endpoint_ = FromAsioEndpoint(loc);
  }
}

void TransportClientTcp3::HandleInitialConnect(const boost::system::error_code& ec, uint64_t gen) {
  connect_timer_.cancel();
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }
  if (ec) {
    FailAndClose(ec.value(), ec.message());
    return;
  }

  connected_once_ = true;
  ApplySocketOptionsLocked();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    EnqueueReconnectHelloLocked();
  }
  socket_connected_.store(true, std::memory_order_release);
  StartAsyncRecv(gen);
  StartAsyncSend(gen);
}

void TransportClientTcp3::StartAsyncRecv(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_.is_open() || gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }

  auto weak_self = weak_from_this();
  socket_.async_read_some(
      boost::asio::buffer(recv_chunk_),
      [weak_self, gen](const boost::system::error_code& ec, size_t bytes_recvd) {
        auto self = weak_self.lock();
        if (!self || !self->running_.load(std::memory_order_acquire) ||
            self->closed_.load(std::memory_order_acquire) ||
            gen != self->socket_generation_.load(std::memory_order_acquire)) {
          return;
        }
        if (ec) {
          self->TryRecoverFromNetworkError(ec, gen);
          return;
        }

        if (bytes_recvd > 0) {
          if (self->reconnecting_.exchange(false, std::memory_order_acq_rel)) {
            self->recovery_deadline_timer_.cancel();
            self->reconnect_attempt_timer_.cancel();
            self->reconnect_confirm_timer_.cancel();
            const int64_t now_ms = TimestampMs();
            const int64_t elapsed = std::max<int64_t>(0, now_ms - self->recovery_started_ms_);
            if (elapsed >= static_cast<int64_t>(self->remaining_recovery_budget_ms_)) {
              self->remaining_recovery_budget_ms_ = 0U;
            } else {
              self->remaining_recovery_budget_ms_ -= static_cast<uint32_t>(elapsed);
            }
            self->last_recovery_confirm_ms_ = now_ms;
            std::shared_ptr<ITransportSessionObserver> obs;
            {
              std::lock_guard<std::mutex> lock(self->observer_mutex_);
              obs = self->observer_.lock();
            }
            if (obs != nullptr) {
              obs->OnRecovered();
            }
          }

          std::shared_ptr<ITransportSessionObserver> obs;
          {
            std::lock_guard<std::mutex> lock(self->observer_mutex_);
            obs = self->observer_.lock();
          }
          const NetworkEndpoint peer = self->RemoteEndpoint();
          auto deliver_frame = [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
            if (obs != nullptr) {
              std::vector<std::byte> copy(payload.begin(), payload.end());
              obs->OnReceiveData(ch, std::move(copy), peer);
            }
          };
          const bool ok = self->parser_.Feed(
              std::span<const std::byte>(self->recv_chunk_.data(), bytes_recvd), deliver_frame);
          if (!ok) {
            self->FailAndClose(EINVAL, "TCP3 client framing parse error");
            return;
          }
          for (size_t drain = 0U; drain < kTcpMaxSyncRecvReads; ++drain) {
            if (!self->running_.load(std::memory_order_acquire) ||
                self->closed_.load(std::memory_order_acquire) ||
                gen != self->socket_generation_.load(std::memory_order_acquire) ||
                !self->socket_.is_open()) {
              return;
            }
            boost::system::error_code read_ec;
            const size_t extra =
                self->socket_.read_some(boost::asio::buffer(self->recv_chunk_), read_ec);
            if (read_ec) {
              if (read_ec == boost::asio::error::would_block ||
                  read_ec == boost::asio::error::try_again) {
                break;
              }
              self->TryRecoverFromNetworkError(read_ec, gen);
              return;
            }
            if (extra == 0U) {
              break;
            }
            if (!self->parser_.Feed(std::span<const std::byte>(self->recv_chunk_.data(), extra),
                                    deliver_frame)) {
              self->FailAndClose(EINVAL, "TCP3 client framing parse error");
              return;
            }
          }
        }
        self->StartAsyncRecv(gen);
      });
}

void TransportClientTcp3::StartAsyncSend(uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !socket_connected_.load(std::memory_order_acquire) || !socket_.is_open() ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    send_kick_pending_ = false;
    return;
  }

  std::shared_ptr<InflightSendBatch> batch;
  for (size_t sync_iter = 0U; sync_iter < kTcpMaxSyncSendBatches; ++sync_iter) {
    if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
        !socket_connected_.load(std::memory_order_acquire) || !socket_.is_open() ||
        gen != socket_generation_.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      send_kick_pending_ = false;
      if (batch != nullptr && inflight_batch_pool_ == nullptr) {
        inflight_batch_pool_ = std::move(batch);
      }
      return;
    }

    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      send_kick_pending_ = false;
      if (sending_) {
        if (batch != nullptr && inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        return;
      }
      PruneCompletedFrontLocked(control_send_queue_);
      PruneCompletedFrontLocked(video_send_queue_);

      ActiveSendLane chosen_lane = ActiveSendLane::kNone;
      if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0U) {
        chosen_lane = ActiveSendLane::kControl;
      } else if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0U) {
        chosen_lane = ActiveSendLane::kVideo;
      } else if (!control_send_queue_.empty()) {
        chosen_lane = ActiveSendLane::kControl;
      } else if (!video_send_queue_.empty()) {
        chosen_lane = ActiveSendLane::kVideo;
      }

      if (chosen_lane == ActiveSendLane::kNone) {
        if (batch != nullptr && inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        PublishQueuedAtomicsLocked();
        return;
      }

      if (batch == nullptr) {
        if (inflight_batch_pool_ != nullptr) {
          batch = std::move(inflight_batch_pool_);
        } else {
          batch = std::make_shared<InflightSendBatch>();
        }
      }
      batch->lane = chosen_lane;

      auto& lane_queue =
          (chosen_lane == ActiveSendLane::kControl) ? control_send_queue_ : video_send_queue_;
      size_t& lane_bytes =
          (chosen_lane == ActiveSendLane::kControl) ? control_queued_bytes_ : video_queued_bytes_;
      const size_t max_batch_bytes =
          (chosen_lane == ActiveSendLane::kControl) ? kTcp3MaxControlBatchBytes
                                                    : kTcp3MaxVideoBatchBytes;
      const size_t max_frames =
          (chosen_lane == ActiveSendLane::kVideo && !control_send_queue_.empty())
              ? 1U
              : kTcp3MaxBatchFrames;

      while (!lane_queue.empty() && batch->count < max_frames) {
        const size_t rem = lane_queue.front().RemainingWireBytes();
        if (rem == 0U) {
          lane_queue.pop_front();
          continue;
        }
        if (batch->count > 0U && batch->total_bytes + rem > max_batch_bytes) {
          break;
        }
        const uint8_t ch = lane_queue.front().channel;
        if (batch->count > 0U && ch == kChannelPrc1Hello) {
          break;
        }
        batch->entries[batch->count] = std::move(lane_queue.front());
        lane_queue.pop_front();
        batch->count += 1U;
        batch->total_bytes += rem;
        lane_bytes = (lane_bytes >= rem) ? (lane_bytes - rem) : 0U;
        if (ch == kChannelPrc1Hello) {
          break;
        }
      }

      if (batch->count == 0U) {
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        PublishQueuedAtomicsLocked();
        return;
      }

      sending_ = true;
      active_send_lane_ = chosen_lane;
      active_inflight_batch_ = batch;
      inflight_queued_bytes_ = batch->total_bytes;
      inflight_oldest_video_ts_ms_ =
          (chosen_lane == ActiveSendLane::kVideo) ? batch->entries[0].enqueue_ts_ms : 0;
      PublishQueuedAtomicsLocked();
    }

    const ConstBufferBatch buf_batch = BuildConstBufferBatch(*batch);

    // Non-blocking synchronous writev fast path: drains ready batches without epoll round-trips.
    boost::system::error_code sync_ec;
    const size_t sync_sent = socket_.write_some(buf_batch, sync_ec);
    if (!sync_ec) {
      bool more_work = false;
      bool schedule_continuation = false;
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (active_inflight_batch_ != batch) {
          return;
        }
        const size_t first_unsent = AdvanceInflightBatch(*batch, sync_sent);
        if (first_unsent < batch->count) {
          auto& lane_queue = (batch->lane == ActiveSendLane::kControl) ? control_send_queue_
                                                                       : video_send_queue_;
          size_t& lane_bytes = (batch->lane == ActiveSendLane::kControl) ? control_queued_bytes_
                                                                         : video_queued_bytes_;
          for (size_t idx = batch->count; idx > first_unsent; --idx) {
            auto& entry = batch->entries[idx - 1U];
            const size_t rem = entry.RemainingWireBytes();
            if (rem > 0U) {
              lane_queue.push_front(std::move(entry));
              lane_bytes += rem;
            }
          }
        }
        active_inflight_batch_.reset();
        inflight_queued_bytes_ = 0U;
        inflight_oldest_video_ts_ms_ = 0;
        sending_ = false;
        active_send_lane_ = ActiveSendLane::kNone;
        PublishQueuedAtomicsLocked();
        more_work = !control_send_queue_.empty() || !video_send_queue_.empty();
        if (more_work && (sync_iter + 1U) >= kTcpMaxSyncSendBatches && !send_kick_pending_) {
          send_kick_pending_ = true;
          schedule_continuation = true;
        }
      }
      batch->Clear();
      if (!more_work) {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
        return;
      }
      if (schedule_continuation) {
        {
          std::lock_guard<std::mutex> lock(queue_mutex_);
          if (inflight_batch_pool_ == nullptr) {
            inflight_batch_pool_ = std::move(batch);
          }
        }
        auto weak_self = weak_from_this();
        boost::asio::post(strand_, [weak_self, gen]() {
          if (auto self = weak_self.lock()) {
            self->StartAsyncSend(gen);
          }
        });
        return;
      }
      continue;
    }

    if (sync_ec != boost::asio::error::would_block && sync_ec != boost::asio::error::try_again) {
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (active_inflight_batch_ == batch) {
          const size_t first_unsent = AdvanceInflightBatch(*batch, sync_sent);
          if (first_unsent < batch->count) {
            auto& lane_queue = (batch->lane == ActiveSendLane::kControl) ? control_send_queue_
                                                                         : video_send_queue_;
            for (size_t idx = batch->count; idx > first_unsent; --idx) {
              auto& entry = batch->entries[idx - 1U];
              if (entry.RemainingWireBytes() > 0U) {
                lane_queue.push_front(std::move(entry));
              }
            }
          }
          active_inflight_batch_.reset();
          inflight_queued_bytes_ = 0U;
          inflight_oldest_video_ts_ms_ = 0;
          sending_ = false;
          active_send_lane_ = ActiveSendLane::kNone;
          RecalculateQueuedStatsLocked();
        }
      }
      batch->Clear();
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (inflight_batch_pool_ == nullptr) {
          inflight_batch_pool_ = std::move(batch);
        }
      }
      TryRecoverFromNetworkError(sync_ec, gen);
      return;
    }

    auto weak_self = weak_from_this();
    socket_.async_write_some(
        buf_batch,
        [weak_self, batch, gen](const boost::system::error_code& ec, size_t bytes_sent) mutable {
          auto self = weak_self.lock();
          if (!self || gen != self->socket_generation_.load(std::memory_order_acquire)) {
            return;
          }
          if (!self->running_.load(std::memory_order_acquire) ||
              self->closed_.load(std::memory_order_acquire)) {
            return;
          }

          {
            std::lock_guard<std::mutex> lock(self->queue_mutex_);
            if (self->active_inflight_batch_ != batch) {
              return;
            }
            const size_t first_unsent = AdvanceInflightBatch(*batch, bytes_sent);
            if (first_unsent < batch->count) {
              auto& lane_queue = (batch->lane == ActiveSendLane::kControl)
                                     ? self->control_send_queue_
                                     : self->video_send_queue_;
              size_t& lane_bytes = (batch->lane == ActiveSendLane::kControl)
                                       ? self->control_queued_bytes_
                                       : self->video_queued_bytes_;
              for (size_t idx = batch->count; idx > first_unsent; --idx) {
                auto& entry = batch->entries[idx - 1U];
                const size_t rem = entry.RemainingWireBytes();
                if (rem > 0U) {
                  lane_queue.push_front(std::move(entry));
                  lane_bytes += rem;
                }
              }
            }
            self->active_inflight_batch_.reset();
            self->inflight_queued_bytes_ = 0U;
            self->inflight_oldest_video_ts_ms_ = 0;
            self->sending_ = false;
            self->active_send_lane_ = ActiveSendLane::kNone;
            if (ec) {
              self->RecalculateQueuedStatsLocked();
            } else {
              self->PublishQueuedAtomicsLocked();
            }
          }
          batch->Clear();
          {
            std::lock_guard<std::mutex> lock(self->queue_mutex_);
            if (self->inflight_batch_pool_ == nullptr) {
              self->inflight_batch_pool_ = std::move(batch);
            }
          }

          if (ec) {
            self->TryRecoverFromNetworkError(ec, gen);
            return;
          }
          self->StartAsyncSend(gen);
        });
    return;
  }
}

void TransportClientTcp3::TryRecoverFromNetworkError(const boost::system::error_code& ec,
                                                     uint64_t gen) {
  if (gen != socket_generation_.load(std::memory_order_acquire) ||
      closed_.load(std::memory_order_acquire)) {
    return;
  }
  if (!connected_once_ || !IsTransientNetworkError(ec, /*is_client=*/true)) {
    FailAndClose(ec.value(), ec.message());
    return;
  }

  const bool already_recovering = reconnecting_.exchange(true, std::memory_order_acq_rel);
  if (!already_recovering) {
    const int64_t now_ms = TimestampMs();
    if (last_recovery_confirm_ms_ == 0 ||
        (now_ms - last_recovery_confirm_ms_) >=
            static_cast<int64_t>(timing_.anti_flap_cooldown_ms)) {
      remaining_recovery_budget_ms_ = timing_.recovery_window_ms;
    }
    if (remaining_recovery_budget_ms_ == 0U) {
      FailAndClose(ec.value(), "TCP3 client recovery budget exhausted");
      return;
    }
    recovery_started_ms_ = now_ms;

    std::shared_ptr<ITransportSessionObserver> obs;
    {
      std::lock_guard<std::mutex> lock(observer_mutex_);
      obs = observer_.lock();
    }
    if (obs) {
      obs->OnRecovering(remaining_recovery_budget_ms_);
    }

    recovery_deadline_timer_.expires_after(
        std::chrono::milliseconds(remaining_recovery_budget_ms_));
    auto weak_self = weak_from_this();
    recovery_deadline_timer_.async_wait([weak_self](const boost::system::error_code& timer_ec) {
      auto self = weak_self.lock();
      if (!self || timer_ec || !self->reconnecting_.load(std::memory_order_acquire) ||
          self->closed_.load(std::memory_order_acquire)) {
        return;
      }
      self->FailAndClose(ETIMEDOUT, "TCP3 client recovery window expired");
    });
  }

  AttemptReconnect();
}

void TransportClientTcp3::AttemptReconnect() {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      !reconnecting_.load(std::memory_order_acquire)) {
    return;
  }

  reconnect_attempt_timer_.cancel();
  reconnect_confirm_timer_.cancel();
  const uint64_t gen = socket_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
  CloseSocketQuietly();

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    RestoreUntornInflightLocked(active_inflight_batch_, control_send_queue_, video_send_queue_);
    active_inflight_batch_.reset();
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
    sending_ = false;
    send_kick_pending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
    RecalculateQueuedStatsLocked();
  }

  auto weak_self = weak_from_this();
  boost::system::error_code open_ec;
  socket_.open(remote_asio_endpoint_.protocol(), open_ec);
  if (open_ec) {
    reconnect_attempt_timer_.expires_after(
        std::chrono::milliseconds(timing_.reconnect_attempt_timeout_ms));
    reconnect_attempt_timer_.async_wait([weak_self](const boost::system::error_code& ec) {
      if (auto self = weak_self.lock(); self && !ec) {
        self->AttemptReconnect();
      }
    });
    return;
  }

  reconnect_attempt_timer_.expires_after(
      std::chrono::milliseconds(timing_.reconnect_attempt_timeout_ms));
  reconnect_attempt_timer_.async_wait([weak_self, gen](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self || ec || gen != self->socket_generation_.load(std::memory_order_acquire) ||
        !self->reconnecting_.load(std::memory_order_acquire)) {
      return;
    }
    self->AttemptReconnect();
  });

  socket_.async_connect(
      remote_asio_endpoint_,
      [weak_self, gen](const boost::system::error_code& conn_ec) {
        if (auto self = weak_self.lock()) {
          self->HandleReconnectConnect(conn_ec, gen);
        }
      });
}

void TransportClientTcp3::HandleReconnectConnect(const boost::system::error_code& ec,
                                                 uint64_t gen) {
  if (!running_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire) ||
      gen != socket_generation_.load(std::memory_order_acquire)) {
    return;
  }
  reconnect_attempt_timer_.cancel();

  if (ec) {
    auto weak_self = weak_from_this();
    reconnect_attempt_timer_.expires_after(std::chrono::milliseconds(50));
    reconnect_attempt_timer_.async_wait([weak_self, gen](const boost::system::error_code& wait_ec) {
      auto self = weak_self.lock();
      if (self && !wait_ec && gen == self->socket_generation_.load(std::memory_order_acquire)) {
        self->AttemptReconnect();
      }
    });
    return;
  }

  ApplySocketOptionsLocked();
  parser_.Reset();

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!control_send_queue_.empty() && control_send_queue_.front().sent_offset > 0U) {
      control_send_queue_.pop_front();
    }
    if (!video_send_queue_.empty() && video_send_queue_.front().sent_offset > 0U) {
      video_send_queue_.pop_front();
    }
    RestoreUntornInflightLocked(active_inflight_batch_, control_send_queue_, video_send_queue_);
    active_inflight_batch_.reset();
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
    sending_ = false;
    send_kick_pending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
    EnqueueReconnectHelloLocked();
  }
  socket_connected_.store(true, std::memory_order_release);

  // Arm 2,000 ms post-reconnect data-confirmation timer (WP-2 §2.4).
  auto weak_self = weak_from_this();
  reconnect_confirm_timer_.expires_after(
      std::chrono::milliseconds(timing_.reconnect_confirm_timeout_ms));
  reconnect_confirm_timer_.async_wait([weak_self, gen](const boost::system::error_code& timer_ec) {
    auto self = weak_self.lock();
    if (!self || timer_ec || gen != self->socket_generation_.load(std::memory_order_acquire) ||
        !self->reconnecting_.load(std::memory_order_acquire)) {
      return;
    }
    self->AttemptReconnect();
  });

  StartAsyncRecv(gen);
  StartAsyncSend(gen);
}

void TransportClientTcp3::FailAndClose(int32_t error_code, std::string_view reason) {
  bool expected = false;
  if (!closed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  running_.store(false, std::memory_order_release);
  reconnecting_.store(false, std::memory_order_release);
  connect_timer_.cancel();
  recovery_deadline_timer_.cancel();
  reconnect_attempt_timer_.cancel();
  reconnect_confirm_timer_.cancel();
  CloseSocketQuietly();
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    control_send_queue_.clear();
    video_send_queue_.clear();
    control_queued_bytes_ = 0U;
    video_queued_bytes_ = 0U;
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
    active_inflight_batch_.reset();
    inflight_batch_pool_.reset();
    sending_ = false;
    send_kick_pending_ = false;
    active_send_lane_ = ActiveSendLane::kNone;
    PublishQueuedAtomicsLocked();
  }

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(error_code, reason);
  }
}

void TransportClientTcp3::PublishQueuedAtomicsLocked() noexcept {
  queued_bytes_.store(control_queued_bytes_ + video_queued_bytes_ + inflight_queued_bytes_,
                      std::memory_order_release);
  int64_t oldest_video_ts = inflight_oldest_video_ts_ms_;
  if (oldest_video_ts <= 0 && !video_send_queue_.empty()) {
    oldest_video_ts = video_send_queue_.front().enqueue_ts_ms;
  }
  oldest_queued_ts_ms_.store(oldest_video_ts, std::memory_order_release);
}

void TransportClientTcp3::RecalculateQueuedStatsLocked() {
  size_t control_total = 0U;
  for (const auto& entry : control_send_queue_) {
    control_total += entry.RemainingWireBytes();
  }
  size_t video_total = 0U;
  for (const auto& entry : video_send_queue_) {
    video_total += entry.RemainingWireBytes();
  }
  control_queued_bytes_ = control_total;
  video_queued_bytes_ = video_total;
  if (active_inflight_batch_ == nullptr) {
    inflight_queued_bytes_ = 0U;
    inflight_oldest_video_ts_ms_ = 0;
  }
  PublishQueuedAtomicsLocked();
}

void TransportClientTcp3::CloseSocketQuietlyLocked() {
  socket_connected_.store(false, std::memory_order_release);
  native_fd_.store(-1, std::memory_order_release);
  if (socket_.is_open()) {
    boost::system::error_code ec;
    socket_.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }
}

void TransportClientTcp3::CloseSocketQuietly() {
  std::lock_guard<std::mutex> fd_lock(fd_mutex_);
  CloseSocketQuietlyLocked();
}

}  // namespace openpico::base
