#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "openpico/base/framing.h"
#include "openpico/base/transport.h"
#include "openpico/base/unique_handle.h"

namespace openpico::base {

// Exact 30-entry PICO USB VID/PID/interface allowlist from ps_server:0x1003f0820 (WP-2 §4.3).
// Note: 0x2d40:0x00cc is intentionally omitted per upstream binary.
inline constexpr std::array<UsbDeviceDescriptorInfo, 30> kDefaultUsbDeviceDescriptorInfoList = {{
    {0x2d40U, 0x00c0U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00c1U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00c2U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00c3U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00c4U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00c5U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00c6U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00c7U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00c8U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00c9U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00caU, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00cbU, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00cdU, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00ceU, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00cfU, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00d0U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00d1U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00d2U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00d3U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00d4U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00d5U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00d6U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00d7U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00d8U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00b4U, 0U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00b5U, 0U, 0xFFU, 0xFFU, 0U},
    {0x2d40U, 0x00b6U, 1U, 0xFFU, 0xFFU, 0U}, {0x2d40U, 0x00b7U, 1U, 0xFFU, 0xFFU, 0U},
    {0x05c6U, 0x9101U, 1U, 0xFFU, 0xFFU, 0U}, {0x05c6U, 0x9102U, 1U, 0xFFU, 0xFFU, 0U},
}};

// Upstream USB2 fault codes (WP-2 §4.5, libps_base fault table @ 0xd7e8c).
inline constexpr int32_t kUsbFaultAccess = 0x44E;
inline constexpr int32_t kUsbFaultInvalidParam = 0x450;
inline constexpr int32_t kUsbFaultBusy = 0x456;
inline constexpr int32_t kUsbFaultNotFound = 0x458;
inline constexpr int32_t kUsbFaultIo = 0x460;
inline constexpr int32_t kUsbFaultRecvError = 0x461;
inline constexpr int32_t kUsbFaultTimeout = 0x462;
inline constexpr int32_t kUsbFaultOverflow = 0x463;
inline constexpr int32_t kUsbFaultStall = 0x464;
inline constexpr int32_t kUsbFaultCancelled = 0x465;
inline constexpr int32_t kUsbFaultSendError = 0x466;
inline constexpr int32_t kUsbFaultNoDevice = 0x46C;
inline constexpr int32_t kUsbFaultSessionStop = 0x46E;

inline constexpr uint32_t kUsbPollIntervalMs = 300U;
inline constexpr uint32_t kUsbBulkInTimeoutMs = 1000U;
inline constexpr uint32_t kUsbBulkOutTimeoutMs = 2000U;
inline constexpr std::size_t kMaxUsbInflightOutBytes = 8U * 1024U * 1024U;
// Dedicated bulk-OUT headroom reserved for Control/KeepAlive/RPC/Input/Audio above the 8 MiB
// video cap so video bursts can never starve ch0 RPC or KeepAlive frames on USB2.
inline constexpr std::size_t kUsbControlReserveOutBytes = 2U * 1024U * 1024U;

// Checks (vid, pid) against allowlist; populates out_interface if matched.
[[nodiscard]] bool MatchesUsbAllowlist(uint16_t vendor_id, uint16_t product_id,
                                       std::span<const UsbDeviceDescriptorInfo> allowlist,
                                       uint8_t* out_interface = nullptr) noexcept;

// Upstream UsbHostAsync::CheckInDevice (0xaece4) requires lowercased iProduct to contain
// "swan" or "space".
[[nodiscard]] bool MatchesPicoProductString(std::string_view product_string) noexcept;

// Maps libusb_transfer_status (0..6) -> upstream PICO fault code (0x461..0x46c).
[[nodiscard]] int32_t MapLibusbTransferStatusToFault(int status, bool is_recv) noexcept;

// Maps libusb_error (-9..-1) -> upstream PICO fault code (0x44e..0x46c).
[[nodiscard]] int32_t MapLibusbErrorToFault(int libusb_err) noexcept;

// Runtime dlopen("libusb-1.0.so.0") ABI wrapper (ADR-0001: zero static LGPL, zero -dev dep).
struct LibusbApi;
struct LibusbBundle;
struct LibusbContextHolder;

class LibusbDynamicLoader {
 public:
  LibusbDynamicLoader() = default;
  ~LibusbDynamicLoader() = default;

  [[nodiscard]] bool Load(const char* library_name = "libusb-1.0.so.0");
  [[nodiscard]] bool IsLoaded() const noexcept { return bundle_ != nullptr; }
  [[nodiscard]] const LibusbApi* Api() const noexcept;
  // Returns an aliasing shared_ptr tied to the loaded library handle so dlclose()
  // is deferred until every server and session finishes using libusb.
  [[nodiscard]] std::shared_ptr<const LibusbApi> SharedApi() const noexcept;

 private:
  std::shared_ptr<LibusbBundle> bundle_;
};

class TransportSessionUsb2 : public ITransportSession,
                             public std::enable_shared_from_this<TransportSessionUsb2> {
 public:
  struct DeviceState;

  TransportSessionUsb2(std::shared_ptr<const LibusbApi> api,
                       std::shared_ptr<LibusbContextHolder> ctx_holder,
                       std::shared_ptr<DeviceState> device,
                       const TransportSessionConfig& config,
                       std::function<void(uint16_t)> on_removed);
  ~TransportSessionUsb2() override;

  [[nodiscard]] TransportType Type() const override { return TransportType::kUsb; }
  [[nodiscard]] NetworkEndpoint LocalEndpoint() const override;
  [[nodiscard]] NetworkEndpoint RemoteEndpoint() const override;

  void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) override;
  bool Start() override;
  void Close() override;
  bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                const TransportMediaMetadata& meta = {}) override;
  [[nodiscard]] std::size_t QueuedBytes() const override {
    return queued_out_bytes_.load(std::memory_order_acquire);
  }

  [[nodiscard]] uint16_t PortKey() const noexcept;
  [[nodiscard]] int InflightTransfers() const noexcept {
    return inflight_transfers_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t BulkOutDropCount() const noexcept {
    return bulk_out_drop_count_.load(std::memory_order_acquire);
  }

  // Invoked from libusb event loop callbacks.
  void HandleBulkInComplete(int status, void* transfer_ptr, const std::byte* data,
                            int actual_length);
  void HandleBulkOutComplete(int status, void* transfer_ptr);

 private:
  // Returns 0 on success or upstream PICO fault code on libusb_submit_transfer error.
  int32_t SubmitBulkInLocked();
  void BeginClose(int32_t fault_code, std::string_view reason);
  void FinalizeCloseIfIdle();

  std::shared_ptr<const LibusbApi> api_;
  std::shared_ptr<LibusbContextHolder> ctx_holder_;
  std::shared_ptr<DeviceState> device_;
  TransportSessionConfig config_;
  std::function<void(uint16_t)> on_removed_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportSessionObserver> observer_;

  std::mutex io_mutex_;
  PacketParser parser_;
  std::vector<std::byte> bulk_in_buf_;
  void* bulk_in_transfer_ = nullptr;
  bool bulk_in_inflight_ = false;
  std::unordered_map<void*, std::size_t> active_bulk_out_transfers_;
  std::atomic<std::size_t> queued_out_bytes_{0};
  std::atomic<uint64_t> bulk_out_error_count_{0};
  std::atomic<uint64_t> bulk_out_drop_count_{0};
  std::atomic<int> inflight_transfers_{0};
  std::atomic<bool> running_{false};
  std::atomic<bool> closing_{false};
  std::atomic<bool> finalized_{false};
  int32_t pending_fault_code_ = kUsbFaultSessionStop;
  std::string pending_close_reason_;
  bool in_stalled_ = false;
  bool out_stalled_ = false;
  bool no_device_ = false;
};

class TransportServerUsb2 : public ITransportServer,
                            public std::enable_shared_from_this<TransportServerUsb2> {
 public:
  explicit TransportServerUsb2(const TransportServerConfig& config);
  ~TransportServerUsb2() override;

  bool Start(std::weak_ptr<ITransportServerObserver> observer) override;
  void Stop() override;
  [[nodiscard]] NetworkEndpoint BoundEndpoint() const override;

  [[nodiscard]] bool IsLibusbLoaded() const noexcept { return loader_.IsLoaded(); }

 private:
  void PollLoop(std::stop_token stop_token);
  void EventLoop(std::stop_token stop_token);
  void ScanDevices();
  void OnSessionRemoved(uint16_t port_key);

  TransportServerConfig config_;
  LibusbDynamicLoader loader_;
  std::shared_ptr<LibusbContextHolder> ctx_holder_;

  mutable std::mutex observer_mutex_;
  std::weak_ptr<ITransportServerObserver> observer_;

  std::mutex sessions_mutex_;
  std::map<uint16_t, std::shared_ptr<TransportSessionUsb2>> active_sessions_;
  std::map<uint64_t, int> logged_scan_errors_;

  std::atomic<bool> running_{false};
  std::jthread poll_thread_;
  std::jthread event_thread_;
};

namespace testing {

struct RecordedUsbOutTransfer {
  void* transfer = nullptr;
  uint8_t endpoint = 0;
  uint32_t timeout_ms = 0;
  std::size_t length = 0;
};

struct Usb2SessionTestHarnessImpl;

// Deterministic fake-libusb harness for unit testing TransportSessionUsb2
// (QueuedBytes accounting, 8 MiB backpressure cap, finite timeout, cancel/error paths)
// without physical USB hardware.
class Usb2SessionTestHarness {
 public:
  explicit Usb2SessionTestHarness(const TransportSessionConfig& config = {});
  ~Usb2SessionTestHarness();

  Usb2SessionTestHarness(const Usb2SessionTestHarness&) = delete;
  Usb2SessionTestHarness& operator=(const Usb2SessionTestHarness&) = delete;

  [[nodiscard]] std::shared_ptr<TransportSessionUsb2> Session() const noexcept;
  void SetNextSubmitOutError(int libusb_error) noexcept;
  [[nodiscard]] std::vector<RecordedUsbOutTransfer> PendingOutTransfers() const;
  [[nodiscard]] std::size_t SubmittedOutCount() const noexcept;
  [[nodiscard]] std::size_t CancelledOutCount() const noexcept;
  [[nodiscard]] std::size_t FreedTransferCount() const noexcept;
  bool CompleteOutTransfer(void* transfer, int libusb_status);
  void CompleteAllPendingOut(int libusb_status);
  bool CompletePendingIn(int libusb_status);

 private:
  std::shared_ptr<Usb2SessionTestHarnessImpl> impl_;
};

}  // namespace testing

}  // namespace openpico::base
