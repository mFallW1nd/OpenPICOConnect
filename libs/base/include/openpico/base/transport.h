#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/base/framing.h"
#include "openpico/base/net_utils.h"
#include "openpico/base/task_queue.h"
#include "openpico/base/unique_handle.h"

namespace openpico::base {

enum class TransportType : uint32_t {
  kTcp = 0,
  kUdp = 1,
  kAoa = 2,             // Unsupported on desktop (matches upstream)
  kFileDescriptor = 3,  // Android-only (matches upstream)
  kUsb = 4,
  kDomain = 5,
  kBinder = 6,          // Android-only (matches upstream)
  kLocalStream = 7,
};

[[nodiscard]] std::string_view ToString(TransportType type) noexcept;

struct TransportMediaMetadata {
  uint8_t media_type = 0;      // 2 = encoded video, 0 = audio/control
  uint32_t frame_index = 0;
  bool droppable = false;
  bool is_closed_rap = false;  // True only when closed random access point (IDR)
};

// Byte-exact 40-byte TCP_INFO snapshot shared between TCP3 and ABR (WP-2 §2.3 & WP-5 §5.5).
struct TcpInfoSnapshot {
  uint8_t valid = 0;
  uint8_t reserved[7] = {};
  uint32_t rtt_us = 0;
  uint32_t bytes_in_flight = 0;
  uint64_t bytes_sent = 0;
  uint32_t cwnd_bytes = 0;
  uint32_t snd_wnd_bytes = 0;
  uint32_t bytes_retrans = 0;
  uint32_t retrans_timeouts = 0;
};
static_assert(sizeof(TcpInfoSnapshot) == 40U);

struct TcpPendingSend {
  // Legacy combined wire buffer kept for backward-compatible callers/tests (e.g. DropQueuedMedia).
  // Fast zero-copy TCP3 sends leave wire_bytes null and populate header_bytes + payload_bytes.
  std::shared_ptr<std::vector<std::byte>> wire_bytes{};
  std::array<std::byte, 5> header_bytes{};
  uint8_t header_len = 0;
  std::vector<std::byte> payload_bytes{};
  size_t sent_offset = 0;
  int64_t enqueue_ts_ms = 0;
  uint8_t channel = kChannelInvalid;
  TransportMediaMetadata media_metadata{};

  [[nodiscard]] size_t TotalWireBytes() const noexcept {
    if (wire_bytes != nullptr) {
      return wire_bytes->size();
    }
    return static_cast<size_t>(header_len) + payload_bytes.size();
  }

  [[nodiscard]] size_t RemainingWireBytes() const noexcept {
    const size_t total = TotalWireBytes();
    return (total > sent_offset) ? (total - sent_offset) : 0U;
  }
};

struct QueuedMediaDropResult {
  uint64_t dropped_packets = 0;
  uint64_t dropped_frames = 0;
  uint64_t dropped_bytes = 0;
  int64_t max_dropped_age_ms = 0;
};

// Mirrors ps_base::DropQueuedMedia (0x65cfc): skips in-flight front if skip_front is true,
// and purges only entries with media_type == 2 && droppable && !is_closed_rap.
[[nodiscard]] QueuedMediaDropResult DropQueuedMedia(std::deque<TcpPendingSend>& queue,
                                                    bool skip_front, int64_t now_ms);

struct UsbDeviceDescriptorInfo {
  uint16_t vendor_id = 0;
  uint16_t product_id = 0;
  uint8_t interface_number = 0;
  uint8_t alt_or_ep_out = 0xFFU;
  uint8_t alt_or_ep_in = 0xFFU;
  uint8_t pad = 0;
};
static_assert(sizeof(UsbDeviceDescriptorInfo) == 8U);

using UsbDeviceDescriptorFilter = UsbDeviceDescriptorInfo;

struct TransportSessionConfig {
  TransportType type = TransportType::kTcp;
  FramingMode framing{};
  bool fd_sharing_flag = false;
  bool broadcast_flag = false;
  NetworkEndpoint local_addr{};
  NetworkEndpoint remote_addr{};
  uint32_t send_buffer_bytes = 262144U;
  uint32_t recv_buffer_bytes = 2U * 1024U * 1024U;
  uint8_t dscp_tos = 0x88U;                    // AF41 (DSCP 34) for TCP3 media
  uint32_t usb_send_timeout_ms = 2000U;        // 0 = use transport default (2000 ms)
  std::size_t usb_max_inflight_out_bytes = 0U; // 0 = use transport default (8 MiB)
  uint32_t first_data_watchdog_ms = 0U;        // 0 = use transport default
};

struct TransportServerConfig {
  TransportType type = TransportType::kTcp;
  NetworkEndpoint local_addr{};
  FramingMode session_framing{};
  bool fd_sharing_flag = false;
  uint32_t accept_buffer_bytes = 1U * 1024U * 1024U;
  uint32_t session_send_buffer_bytes = 262144U;
  uint32_t session_recv_buffer_bytes = 2U * 1024U * 1024U;
  uint8_t dscp_tos = 0x88U;
  uint32_t socket_mode = 0600U;  // Applied on LocalStream sockets (ADR-0002)
  std::vector<UsbDeviceDescriptorInfo> usb_allowlist;
  uint32_t usb_poll_interval_ms = 300U;
};

struct TransportClientConfig {
  TransportType type = TransportType::kTcp;
  FramingMode framing{};
  bool fd_sharing_flag = false;
  NetworkEndpoint remote_addr{};
  NetworkEndpoint local_addr{};
  uint32_t send_buffer_bytes = 262144U;
  uint32_t recv_buffer_bytes = 2U * 1024U * 1024U;
  uint8_t dscp_tos = 0x88U;
};

class ITransportSessionObserver {
 public:
  virtual ~ITransportSessionObserver() = default;
  virtual void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                             const NetworkEndpoint& peer) = 0;
  virtual void OnReceiveFd(UniqueFd /*fd*/, std::vector<std::byte> /*payload*/) {}
  virtual void OnClosed(int32_t transport_error_code, std::string_view reason) = 0;
  virtual void OnRecovering(uint32_t /*remaining_budget_ms*/) {}
  virtual void OnRecovered() {}
};

class ITransportSession {
 public:
  virtual ~ITransportSession() = default;
  [[nodiscard]] virtual TransportType Type() const = 0;
  [[nodiscard]] virtual NetworkEndpoint LocalEndpoint() const = 0;
  [[nodiscard]] virtual NetworkEndpoint RemoteEndpoint() const = 0;
  virtual void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) = 0;
  virtual bool Start() = 0;
  virtual void Close() = 0;
  virtual bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                        const TransportMediaMetadata& meta = {}) = 0;
  virtual bool SendTo(const NetworkEndpoint& /*dest*/, std::span<const std::byte> /*payload*/) {
    return false;
  }

  // ABR / backpressure queue hooks (implemented by TCP3 and USB2; no-op on Local/UDP2):
  [[nodiscard]] virtual size_t QueuedBytes() const { return 0; }
  [[nodiscard]] virtual uint64_t OldestQueuedAgeMs() const { return 0; }
  virtual size_t DropQueuedMedia(bool /*skip_front*/) { return 0; }
  virtual bool PollTcpInfo(TcpInfoSnapshot* /*out_snapshot*/) const { return false; }

  // SCM_RIGHTS fd passing (implemented by Domain):
  virtual bool SendFd(int /*fd*/, std::span<const std::byte> /*payload*/) { return false; }
};

using ITransportClient = ITransportSession;

class ITransportServerObserver {
 public:
  virtual ~ITransportServerObserver() = default;
  virtual void OnSessionAccepted(std::shared_ptr<ITransportSession> session) = 0;
  virtual void OnServerError(int32_t error_code, std::string_view reason) = 0;
};

class ITransportServer {
 public:
  virtual ~ITransportServer() = default;
  virtual bool Start(std::weak_ptr<ITransportServerObserver> observer) = 0;
  virtual void Stop() = 0;
  [[nodiscard]] virtual NetworkEndpoint BoundEndpoint() const = 0;
};

// Factory entrypoints mirroring TransportServer/Client/SessionFactory::Create (WP-2 §1.1).
[[nodiscard]] std::shared_ptr<ITransportServer> CreateTransportServer(
    const TransportServerConfig& config, std::shared_ptr<TaskQueue> task_queue = nullptr);

[[nodiscard]] std::shared_ptr<ITransportClient> CreateTransportClient(
    const TransportClientConfig& config, std::shared_ptr<TaskQueue> task_queue = nullptr);

[[nodiscard]] std::shared_ptr<ITransportSession> CreateTransportSession(
    const TransportSessionConfig& config, std::shared_ptr<TaskQueue> task_queue = nullptr);

}  // namespace openpico::base
