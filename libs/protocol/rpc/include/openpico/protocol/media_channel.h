#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "openpico/base/framing.h"
#include "openpico/base/transport.h"
#include "openpico/common/enums.h"
#include "openpico/common/result.h"

namespace openpico::protocol {

// Exact PeerServiceConnection channel layout (WP-4 §2.1 & ps_server 0x100030fc4):
//   0x00        : permanently reserved for ps_rpc::Rpc control channel
//   0x01..0xFE  : 254 dynamically allocatable channels (1..254)
//   0xFF        : invalid / unallocated sentinel
inline constexpr uint8_t kChannelRpcControl = base::kChannelControlRpc;  // 0x00
inline constexpr uint8_t kMinDynamicChannel = 1U;
inline constexpr uint8_t kMaxDynamicChannel = 254U;                      // 0xFE
inline constexpr uint8_t kInvalidChannelId = base::kChannelInvalid;      // 0xFF
inline constexpr size_t kTotalChannelSlots = 255U;                       // 0..254

[[nodiscard]] constexpr bool IsDynamicChannelId(uint8_t ch) noexcept {
  return ch >= kMinDynamicChannel && ch <= kMaxDynamicChannel;
}

// MediaTransport abstraction bridging PeerServiceConnection channels 1..254 to libs/media
// and EventStream (DESIGN-0001 §4.3).
class IMediaChannel {
 public:
  virtual ~IMediaChannel() = default;

  [[nodiscard]] virtual uint8_t LocalChannelId() const = 0;
  [[nodiscard]] virtual uint8_t RemoteChannelId() const = 0;
  [[nodiscard]] virtual common::ConnectionType ConnectionType() const = 0;

  virtual bool SendMedia(std::vector<std::byte> data,
                         const base::TransportMediaMetadata& meta = {}) = 0;
  [[nodiscard]] virtual size_t QueuedBytes() const = 0;
  [[nodiscard]] virtual uint64_t OldestQueuedAgeMs() const = 0;
  virtual size_t DropQueuedMedia(bool skip_front) = 0;
  virtual bool PollTcpInfo(base::TcpInfoSnapshot* out) const = 0;
  virtual void SetReceiveCallback(std::function<void(std::vector<std::byte>)> cb) = 0;
};

// Concrete IMediaChannel bound to a ChannelMultiplexer slot with late remote-channel binding
// and transparent session rebind support (for USB 5000ms recovery).
class BoundMediaChannel : public IMediaChannel {
 public:
  BoundMediaChannel(uint8_t local_channel_id, uint8_t remote_channel_id,
                    common::ConnectionType conn_type,
                    std::shared_ptr<base::ITransportSession> session);
  ~BoundMediaChannel() override = default;

  [[nodiscard]] uint8_t LocalChannelId() const override { return local_channel_id_; }
  [[nodiscard]] uint8_t RemoteChannelId() const override;
  [[nodiscard]] common::ConnectionType ConnectionType() const override { return conn_type_; }

  void SetRemoteChannelId(uint8_t remote_channel_id);
  void RebindSession(std::shared_ptr<base::ITransportSession> session);

  bool SendMedia(std::vector<std::byte> data,
                 const base::TransportMediaMetadata& meta = {}) override;
  [[nodiscard]] size_t QueuedBytes() const override;
  [[nodiscard]] uint64_t OldestQueuedAgeMs() const override;
  size_t DropQueuedMedia(bool skip_front) override;
  bool PollTcpInfo(base::TcpInfoSnapshot* out) const override;
  void SetReceiveCallback(std::function<void(std::vector<std::byte>)> cb) override;

  // Invoked by ChannelMultiplexer when a frame arrives on local_channel_id_.
  void DeliverIncoming(std::vector<std::byte> payload);

 private:
  uint8_t local_channel_id_ = kInvalidChannelId;
  common::ConnectionType conn_type_ = common::ConnectionType::kUndefined;

  mutable std::mutex mutex_;
  uint8_t remote_channel_id_ = kInvalidChannelId;
  std::shared_ptr<base::ITransportSession> session_;
  std::function<void(std::vector<std::byte>)> receive_callback_;
};

// Thread-safe 255-slot channel allocator & demultiplexer over ITransportSession.
// Slot 0 is permanently reserved for control RPC; slots 1..254 are allocatable on demand.
class ChannelMultiplexer {
 public:
  using ChannelReceiveCallback = std::function<void(uint8_t channel_id,
                                                    std::vector<std::byte> payload)>;
  using ClosedCallback = std::function<void(int32_t error_code, std::string_view reason)>;

  explicit ChannelMultiplexer(
      std::shared_ptr<base::ITransportSession> session = nullptr,
      common::ConnectionType conn_type = common::ConnectionType::kUndefined);
  ~ChannelMultiplexer();

  ChannelMultiplexer(const ChannelMultiplexer&) = delete;
  ChannelMultiplexer& operator=(const ChannelMultiplexer&) = delete;

  // Attaches/detaches an internal observer bridge to the underlying ITransportSession.
  void AttachSession(std::shared_ptr<base::ITransportSession> session,
                     common::ConnectionType conn_type = common::ConnectionType::kUndefined);
  void DetachSession();
  void RebindSession(std::shared_ptr<base::ITransportSession> session);

  [[nodiscard]] std::shared_ptr<base::ITransportSession> Session() const;
  [[nodiscard]] common::ConnectionType ConnectionType() const noexcept;

  // Registers the channel-0 control RPC receive callback and optional transport-closed callback.
  void SetControlReceiveCallback(ChannelReceiveCallback cb);
  void SetClosedCallback(ClosedCallback cb);

  // Allocates the lowest free channel ID in [1..254] (returns kNoIdleChannel if exhausted).
  [[nodiscard]] std::expected<uint8_t, common::Result> AllocateChannel(ChannelReceiveCallback cb);

  // Allocates a specific channel ID in [1..254] (returns kInvalidChannelId / kLocalChannelExisted).
  [[nodiscard]] common::Result AllocateSpecificChannel(uint8_t channel_id,
                                                       ChannelReceiveCallback cb);

  // Updates the receive callback of an already-allocated channel in [1..254].
  [[nodiscard]] common::Result RebindChannelCallback(uint8_t channel_id,
                                                     ChannelReceiveCallback cb);

  // Releases a previously allocated channel in [1..254] (rejects channel 0 and 0xFF).
  [[nodiscard]] common::Result ReleaseChannel(uint8_t channel_id);

  // Convenience factory: allocates a dynamic slot in [1..254] and binds a BoundMediaChannel.
  [[nodiscard]] std::expected<std::shared_ptr<BoundMediaChannel>, common::Result>
  OpenMediaChannel(uint8_t remote_channel_id = kInvalidChannelId);

  [[nodiscard]] bool IsChannelAllocated(uint8_t channel_id) const;
  [[nodiscard]] size_t AllocatedDynamicChannelCount() const;

  // Sends payload on any valid channel (0..254) via the bound ITransportSession.
  bool SendOnChannel(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::TransportMediaMetadata& meta = {});

  // Manually dispatches one incoming frame (used when an external observer owns ITransportSession).
  void DispatchIncomingFrame(uint8_t channel_id, std::vector<std::byte> payload);
  void NotifyTransportClosed(int32_t error_code, std::string_view reason);

 private:
  struct Slot {
    bool allocated = false;
    ChannelReceiveCallback callback;
    std::weak_ptr<BoundMediaChannel> media_channel;
  };

  struct SharedState {
    mutable std::mutex mutex;
    std::shared_ptr<base::ITransportSession> session;
    common::ConnectionType conn_type = common::ConnectionType::kUndefined;
    std::array<Slot, kTotalChannelSlots> slots{};
    ClosedCallback closed_callback;
  };

  class ObserverBridge;

  static void DispatchFrame(const std::shared_ptr<SharedState>& state,
                            uint8_t channel_id, std::vector<std::byte> payload);
  static void HandleClosed(const std::shared_ptr<SharedState>& state,
                           int32_t error_code, std::string_view reason);

  std::shared_ptr<SharedState> state_;
  std::shared_ptr<ObserverBridge> observer_bridge_;
};

}  // namespace openpico::protocol
