#include "openpico/protocol/udp_probe_session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <random>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::protocol {
namespace {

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

[[nodiscard]] uint32_t ReadBe32(const std::byte* src) noexcept {
  return (static_cast<uint32_t>(std::to_integer<uint8_t>(src[0])) << 24U) |
         (static_cast<uint32_t>(std::to_integer<uint8_t>(src[1])) << 16U) |
         (static_cast<uint32_t>(std::to_integer<uint8_t>(src[2])) << 8U) |
         static_cast<uint32_t>(std::to_integer<uint8_t>(src[3]));
}

[[nodiscard]] uint64_t ReadBe64(const std::byte* src) noexcept {
  return (static_cast<uint64_t>(std::to_integer<uint8_t>(src[0])) << 56U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[1])) << 48U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[2])) << 40U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[3])) << 32U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[4])) << 24U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[5])) << 16U) |
         (static_cast<uint64_t>(std::to_integer<uint8_t>(src[6])) << 8U) |
         static_cast<uint64_t>(std::to_integer<uint8_t>(src[7]));
}

}  // namespace

std::vector<std::byte> EncodeUdpProbePacket(const UdpProbePacket& pkt, size_t total_bytes) {
  const size_t size = std::max(total_bytes, kUdpProbeHeaderBytes);
  std::vector<std::byte> out(size, std::byte{0});

  for (size_t i = 0; i < kUdpProbeMagic.size(); ++i) {
    out[i] = static_cast<std::byte>(kUdpProbeMagic[i]);
  }
  out[4] = static_cast<std::byte>(pkt.version);
  out[5] = static_cast<std::byte>(pkt.msg_type);
  out[6] = static_cast<std::byte>(pkt.flags);
  out[7] = static_cast<std::byte>(pkt.reserved);
  WriteBe64(&out[8], pkt.nonce);
  WriteBe32(&out[16], pkt.seq);
  WriteBe64(&out[20], pkt.send_ts_ms);
  WriteBe64(&out[28], pkt.peer_rx_bytes);
  WriteBe32(&out[36], pkt.peer_rx_pkts);
  return out;
}

std::optional<UdpProbePacket> DecodeUdpProbePacket(std::span<const std::byte> data) {
  if (data.size() < kUdpProbeHeaderBytes) {
    return std::nullopt;
  }

  for (size_t i = 0; i < kUdpProbeMagic.size(); ++i) {
    if (std::to_integer<uint8_t>(data[i]) != kUdpProbeMagic[i]) {
      return std::nullopt;
    }
  }

  const uint8_t version = std::to_integer<uint8_t>(data[4]);
  const uint8_t msg_type = std::to_integer<uint8_t>(data[5]);
  if (version != kUdpProbeVersion) {
    return std::nullopt;
  }
  if (msg_type != kUdpProbeTypeProbe && msg_type != kUdpProbeTypeAck) {
    return std::nullopt;
  }

  UdpProbePacket pkt{};
  pkt.version = version;
  pkt.msg_type = msg_type;
  pkt.flags = std::to_integer<uint8_t>(data[6]);
  pkt.reserved = std::to_integer<uint8_t>(data[7]);
  pkt.nonce = ReadBe64(&data[8]);
  pkt.seq = ReadBe32(&data[16]);
  pkt.send_ts_ms = ReadBe64(&data[20]);
  pkt.peer_rx_bytes = ReadBe64(&data[28]);
  pkt.peer_rx_pkts = ReadBe32(&data[36]);
  return pkt;
}

int32_t ComputeBurstProbeKbps(int32_t target_bitrate_kbps) noexcept {
  const int32_t scaled = target_bitrate_kbps / 20;
  return std::clamp(scaled, kUdpProbeMinBurstKbps, kUdpProbeMaxBurstKbps);
}

uint32_t ComputeBurstSpacingMs(int32_t probe_kbps) noexcept {
  const int32_t safe_kbps = (probe_kbps > 0) ? probe_kbps : kUdpProbeMinBurstKbps;
  const uint32_t denom = static_cast<uint32_t>(safe_kbps);
  return std::max<uint32_t>(1U, (9600U + denom - 1U) / denom);
}

uint64_t GenerateUdpProbeNonce() {
  uint64_t value = 0U;
  std::ifstream urandom("/dev/urandom", std::ios::in | std::ios::binary);
  if (urandom.is_open()) {
    urandom.read(reinterpret_cast<char*>(&value), sizeof(value));
    if (urandom.gcount() != static_cast<std::streamsize>(sizeof(value))) {
      value = 0U;
    }
  }

  if (value == 0U) {
    std::random_device rd;
    value = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
  }
  return (value == 0U) ? 1U : value;
}

UdpProbeSession::UdpProbeSession(std::shared_ptr<base::TaskQueue> task_queue)
    : owns_task_queue_(task_queue == nullptr),
      task_queue_(task_queue ? std::move(task_queue)
                             : std::make_shared<base::TaskQueue>("udp-probe-io")) {}

UdpProbeSession::~UdpProbeSession() {
  Stop();
  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

bool UdpProbeSession::Start(uint64_t nonce, bool is_initiator, std::string bind_host,
                            uint16_t bind_port) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  const uint64_t session_nonce = (nonce == 0U) ? GenerateUdpProbeNonce() : nonce;
  nonce_.store(session_nonce, std::memory_order_release);

  {
    std::lock_guard<std::mutex> lock(mutex_);
    is_initiator_ = is_initiator;
    next_seq_ = kUdpProbeInitialSeq;
    last_small_send_ms_ = 0;
    burst_cycle_start_ms_ = 0;
    last_burst_send_ms_ = 0;
    pending_probes_.clear();
    delivery_window_.clear();
    delivery_lost_count_ = 0;
    has_prev_rtt_ = false;
    prev_rtt_ms_ = 0;
    has_prev_peer_rx_ = false;
    prev_peer_rx_bytes_ = 0;
    prev_peer_rx_ts_ms_ = 0;
    stats_ = UdpProbeStats{};
  }

  if (owns_task_queue_ && !task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  const int max_attempts = (bind_port == 0U) ? 3 : 1;
  bool bound = false;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    base::TransportSessionConfig udp_cfg{};
    udp_cfg.type = base::TransportType::kUdp;
    udp_cfg.framing.enable_packet = false;
    udp_cfg.framing.enable_channel = false;
    udp_cfg.broadcast_flag = false;
    udp_cfg.local_addr = base::NetworkEndpoint{.host = bind_host, .port = bind_port};

    // Dedicated TaskQueue isolates libs/base TransportSessionUdp2's destructor (which always
    // calls task_queue_->Stop()) from our caller's TaskQueue and lets Stop() join the worker
    // thread before ~TransportSessionUdp2() runs.
    auto udp_tq = std::make_shared<base::TaskQueue>("udp-probe-sock");
    udp_tq->Start();
    auto session = std::make_shared<base::TransportSessionUdp2>(udp_cfg, udp_tq);
    session->SetObserver(weak_from_this());
    if (session->Start()) {
      const uint16_t bound_port = session->LocalEndpoint().port;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        udp_io_queue_ = std::move(udp_tq);
        udp_session_ = std::move(session);
      }
      local_port_.store(bound_port, std::memory_order_release);
      bound = true;
      break;
    }
    session->Close();
    udp_tq->Stop();
    session.reset();
    udp_tq.reset();
  }

  if (!bound) {
    OPENPICO_LOG_ERROR("UdpProbeSession failed to bind UDP socket on {}:{}", bind_host,
                       bind_port);
    local_port_.store(0U, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    if (owns_task_queue_ && !task_queue_->IsCurrentThread()) {
      task_queue_->Stop();
    }
    return false;
  }

  if (is_initiator) {
    ScheduleTick();
  }
  return true;
}

void UdpProbeSession::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  std::shared_ptr<base::TaskQueue> udp_tq;
  std::shared_ptr<base::TransportSessionUdp2> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tick_timer_.Cancel();
    sess = std::move(udp_session_);
    udp_tq = std::move(udp_io_queue_);
  }

  if (sess != nullptr) {
    sess->Close();
  }
  if (udp_tq != nullptr) {
    if (!udp_tq->IsCurrentThread()) {
      udp_tq->Stop();
    } else if (task_queue_ != nullptr && task_queue_->IsRunning()) {
      task_queue_->Post([udp_tq = std::move(udp_tq), sess = std::move(sess)]() mutable {
        udp_tq->Stop();
        sess.reset();
        udp_tq.reset();
      });
    }
  }
  sess.reset();
  udp_tq.reset();
  local_port_.store(0U, std::memory_order_release);

  if (owns_task_queue_ && task_queue_ != nullptr && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }
}

void UdpProbeSession::ConfigureRemote(std::string remote_host, uint16_t remote_port) {
  std::lock_guard<std::mutex> lock(mutex_);
  remote_endpoint_ = base::NetworkEndpoint{.host = std::move(remote_host), .port = remote_port};
  remote_configured_ = !remote_endpoint_.host.empty() && remote_endpoint_.port != 0U;
}

void UdpProbeSession::SetProbeMode(bool enable_small, bool enable_burst,
                                   int32_t target_bitrate_kbps) {
  std::lock_guard<std::mutex> lock(mutex_);
  small_enabled_ = enable_small;
  burst_enabled_ = enable_burst;
  if (target_bitrate_kbps > 0) {
    target_bitrate_kbps_ = target_bitrate_kbps;
  }
}

UdpProbeStats UdpProbeSession::GetStats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

bool UdpProbeSession::SendProbeNow(bool burst) {
  if (!running_.load(std::memory_order_acquire)) {
    return false;
  }

  const int64_t now_ms = base::TimestampMs();
  base::NetworkEndpoint dest{};
  UdpProbePacket pkt{};
  std::shared_ptr<base::TransportSessionUdp2> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!remote_configured_ || udp_session_ == nullptr) {
      return false;
    }
    sess = udp_session_;
    dest = remote_endpoint_;

    const uint32_t seq = next_seq_;
    next_seq_ = (next_seq_ == std::numeric_limits<uint32_t>::max()) ? kUdpProbeInitialSeq
                                                                    : (next_seq_ + 1U);
    pending_probes_[seq] = PendingProbe{.sent_ms = now_ms, .is_burst = burst};
    ++stats_.sent_probes;

    pkt.version = kUdpProbeVersion;
    pkt.msg_type = kUdpProbeTypeProbe;
    pkt.flags = burst ? kUdpProbeFlagBurst : kUdpProbeFlagSmall;
    pkt.reserved = 0U;
    pkt.nonce = nonce_.load(std::memory_order_acquire);
    pkt.seq = seq;
    pkt.send_ts_ms = (now_ms >= 0) ? static_cast<uint64_t>(now_ms) : 0U;
    pkt.peer_rx_bytes = stats_.rx_bytes;
    pkt.peer_rx_pkts = static_cast<uint32_t>(
        std::min<uint64_t>(stats_.rx_probes, std::numeric_limits<uint32_t>::max()));
  }

  const size_t total_bytes = burst ? kUdpProbeBurstBytes : kUdpProbeSmallBytes;
  const std::vector<std::byte> wire = EncodeUdpProbePacket(pkt, total_bytes);
  return sess->SendTo(dest, wire);
}

void UdpProbeSession::ProcessAckForTest(const UdpProbePacket& ack, int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  HandleAckLocked(ack, now_ms);
}

void UdpProbeSession::RecordPendingProbeForTest(uint32_t seq, int64_t sent_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  pending_probes_[seq] = PendingProbe{.sent_ms = sent_ms, .is_burst = false};
  ++stats_.sent_probes;
}

void UdpProbeSession::ExpirePendingProbesAtForTest(int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  ExpirePendingLocked(now_ms);
}

void UdpProbeSession::OnReceiveData(uint8_t /*channel_id*/, std::vector<std::byte> payload,
                                    const base::NetworkEndpoint& peer) {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }

  const auto decoded = DecodeUdpProbePacket(payload);
  if (!decoded.has_value()) {
    return;
  }
  if (decoded->nonce != nonce_.load(std::memory_order_acquire)) {
    return;
  }

  bool send_ack = false;
  uint64_t rx_bytes = 0U;
  uint32_t rx_pkts = 0U;
  const int64_t now_ms = base::TimestampMs();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!IsExpectedPeerLocked(peer)) {
      return;
    }

    if (decoded->msg_type == kUdpProbeTypeProbe) {
      ++stats_.rx_probes;
      stats_.rx_bytes += static_cast<uint64_t>(payload.size());
      rx_bytes = stats_.rx_bytes;
      rx_pkts = static_cast<uint32_t>(
          std::min<uint64_t>(stats_.rx_probes, std::numeric_limits<uint32_t>::max()));
      send_ack = true;
    } else if (decoded->msg_type == kUdpProbeTypeAck) {
      HandleAckLocked(*decoded, now_ms);
    }
  }

  if (send_ack) {
    SendAck(decoded->seq, decoded->send_ts_ms, rx_bytes, rx_pkts, peer);
  }
}

void UdpProbeSession::OnClosed(int32_t /*transport_error_code*/, std::string_view /*reason*/) {}

bool UdpProbeSession::IsExpectedPeerLocked(const base::NetworkEndpoint& peer) const noexcept {
  if (!remote_configured_) {
    return true;
  }
  if (!remote_endpoint_.host.empty() && remote_endpoint_.host != "0.0.0.0" &&
      peer.host != remote_endpoint_.host) {
    return false;
  }
  if (remote_endpoint_.port != 0U && peer.port != remote_endpoint_.port) {
    return false;
  }
  return true;
}

void UdpProbeSession::SendAck(uint32_t seq, uint64_t echo_send_ts_ms, uint64_t rx_bytes,
                              uint32_t rx_pkts, const base::NetworkEndpoint& dest) {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }
  std::shared_ptr<base::TransportSessionUdp2> sess;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sess = udp_session_;
  }
  if (sess == nullptr) {
    return;
  }

  UdpProbePacket ack{};
  ack.version = kUdpProbeVersion;
  ack.msg_type = kUdpProbeTypeAck;
  ack.flags = kUdpProbeFlagSmall;
  ack.reserved = 0U;
  ack.nonce = nonce_.load(std::memory_order_acquire);
  ack.seq = seq;
  ack.send_ts_ms = echo_send_ts_ms;
  ack.peer_rx_bytes = rx_bytes;
  ack.peer_rx_pkts = rx_pkts;

  const std::vector<std::byte> wire = EncodeUdpProbePacket(ack, kUdpProbeAckBytes);
  (void)sess->SendTo(dest, wire);
}

void UdpProbeSession::HandleAckLocked(const UdpProbePacket& ack, int64_t now_ms) {
  auto it = pending_probes_.find(ack.seq);
  if (it == pending_probes_.end()) {
    return;
  }
  pending_probes_.erase(it);

  const int64_t send_ts_ms = static_cast<int64_t>(ack.send_ts_ms);
  const int64_t rtt_ms = std::max<int64_t>(0, now_ms - send_ts_ms);

  ++stats_.acked_probes;
  stats_.valid = true;
  stats_.latest_rtt_ms = rtt_ms;
  if (!has_prev_rtt_ || rtt_ms < stats_.min_rtt_ms) {
    stats_.min_rtt_ms = rtt_ms;
  }

  if (has_prev_rtt_) {
    const double diff_ms = static_cast<double>(std::abs(rtt_ms - prev_rtt_ms_));
    stats_.jitter_ms += (diff_ms - stats_.jitter_ms) / 16.0;
  }
  has_prev_rtt_ = true;
  prev_rtt_ms_ = rtt_ms;

  RecordDeliveryLocked(true);

  if (!has_prev_peer_rx_) {
    has_prev_peer_rx_ = true;
    prev_peer_rx_bytes_ = ack.peer_rx_bytes;
    prev_peer_rx_ts_ms_ = now_ms;
    return;
  }

  const int64_t dt_ms = now_ms - prev_peer_rx_ts_ms_;
  if (dt_ms >= kUdpProbeRxRateMinDtMs) {
    if (ack.peer_rx_bytes >= prev_peer_rx_bytes_) {
      const uint64_t delta_bytes = ack.peer_rx_bytes - prev_peer_rx_bytes_;
      const uint64_t kbps = (delta_bytes * 8ULL) / static_cast<uint64_t>(dt_ms);
      stats_.rx_kbps =
          static_cast<uint32_t>(std::min<uint64_t>(kbps, std::numeric_limits<uint32_t>::max()));
    }
    prev_peer_rx_bytes_ = ack.peer_rx_bytes;
    prev_peer_rx_ts_ms_ = now_ms;
  }
}

void UdpProbeSession::ExpirePendingLocked(int64_t now_ms) {
  for (auto it = pending_probes_.begin(); it != pending_probes_.end();) {
    if (now_ms - it->second.sent_ms >= kUdpProbeAckTimeoutMs) {
      ++stats_.lost_probes;
      RecordDeliveryLocked(false);
      it = pending_probes_.erase(it);
    } else {
      ++it;
    }
  }
}

void UdpProbeSession::RecordDeliveryLocked(bool delivered) {
  delivery_window_.push_back(delivered);
  if (!delivered) {
    ++delivery_lost_count_;
  }
  while (delivery_window_.size() > kUdpProbeLossWindowSize) {
    if (!delivery_window_.front()) {
      --delivery_lost_count_;
    }
    delivery_window_.pop_front();
  }

  const size_t total = delivery_window_.size();
  if (total == 0U) {
    stats_.loss_percent = 0U;
    return;
  }
  stats_.loss_percent = static_cast<uint32_t>((delivery_lost_count_ * 100U + total / 2U) / total);
}

void UdpProbeSession::ScheduleTick() {
  if (!running_.load(std::memory_order_acquire) || task_queue_ == nullptr ||
      !task_queue_->IsRunning()) {
    return;
  }

  auto weak_self = weak_from_this();
  auto timer = task_queue_->PostDelayed(std::chrono::milliseconds(kUdpProbeTickIntervalMs),
                                        [weak_self]() {
                                          if (auto self = weak_self.lock()) {
                                            self->Tick();
                                          }
                                        });
  std::lock_guard<std::mutex> lock(mutex_);
  if (running_.load(std::memory_order_acquire)) {
    tick_timer_ = std::move(timer);
  } else {
    timer.Cancel();
  }
}

void UdpProbeSession::Tick() {
  if (!running_.load(std::memory_order_acquire)) {
    return;
  }

  const int64_t now_ms = base::TimestampMs();
  bool send_small = false;
  bool send_burst = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ExpirePendingLocked(now_ms);

    if (is_initiator_ && remote_configured_) {
      if (small_enabled_ &&
          (last_small_send_ms_ == 0 ||
           now_ms - last_small_send_ms_ >= static_cast<int64_t>(kUdpProbeSmallIntervalMs))) {
        last_small_send_ms_ = now_ms;
        send_small = true;
      }

      if (burst_enabled_) {
        if (burst_cycle_start_ms_ == 0 ||
            now_ms - burst_cycle_start_ms_ >= static_cast<int64_t>(kUdpProbeBurstPeriodMs)) {
          burst_cycle_start_ms_ = now_ms;
        }
        if (now_ms - burst_cycle_start_ms_ < static_cast<int64_t>(kUdpProbeBurstWindowMs)) {
          const int32_t probe_kbps = ComputeBurstProbeKbps(target_bitrate_kbps_);
          const int64_t spacing_ms = static_cast<int64_t>(ComputeBurstSpacingMs(probe_kbps));
          if (last_burst_send_ms_ == 0 || now_ms - last_burst_send_ms_ >= spacing_ms) {
            last_burst_send_ms_ = now_ms;
            send_burst = true;
          }
        }
      }
    }
  }

  if (send_small) {
    (void)SendProbeNow(false);
  }
  if (send_burst) {
    (void)SendProbeNow(true);
  }
  ScheduleTick();
}

}  // namespace openpico::protocol
