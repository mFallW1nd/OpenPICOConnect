#include "openpico/base/usb2_transport.h"

#include <sys/time.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <set>
#include <utility>

#include "openpico/base/log.h"

namespace openpico::base {

// Stable libusb-1.0 C ABI structures (runtime dlopen, zero static LGPL, zero -dev dep).
namespace {

constexpr uint8_t kLibusbTransferTypeBulk = 2U;
constexpr uint8_t kLibusbEndpointDirMask = 0x80U;
constexpr uint8_t kLibusbEndpointIn = 0x80U;

constexpr int kLibusbTransferCompleted = 0;
constexpr int kLibusbTransferError = 1;
constexpr int kLibusbTransferTimedOut = 2;
constexpr int kLibusbTransferCancelled = 3;
constexpr int kLibusbTransferStall = 4;
constexpr int kLibusbTransferNoDevice = 5;
constexpr int kLibusbTransferOverflow = 6;

struct LibusbContext;
struct LibusbDevice;
struct LibusbDeviceHandle;
struct LibusbTransfer;

using LibusbTransferCbFn = void (*)(LibusbTransfer* transfer);

struct LibusbDeviceDescriptor {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint16_t bcdUSB;
  uint8_t bDeviceClass;
  uint8_t bDeviceSubClass;
  uint8_t bDeviceProtocol;
  uint8_t bMaxPacketSize0;
  uint16_t idVendor;
  uint16_t idProduct;
  uint16_t bcdDevice;
  uint8_t iManufacturer;
  uint8_t iProduct;
  uint8_t iSerialNumber;
  uint8_t bNumConfigurations;
};

struct LibusbEndpointDescriptor {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint8_t bEndpointAddress;
  uint8_t bmAttributes;
  uint16_t wMaxPacketSize;
  uint8_t bInterval;
  uint8_t bRefresh;
  uint8_t bSynchAddress;
  const unsigned char* extra;
  int extra_length;
};

struct LibusbInterfaceDescriptor {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint8_t bInterfaceNumber;
  uint8_t bAlternateSetting;
  uint8_t bNumEndpoints;
  uint8_t bInterfaceClass;
  uint8_t bInterfaceSubClass;
  uint8_t bInterfaceProtocol;
  uint8_t iInterface;
  const LibusbEndpointDescriptor* endpoint;
  const unsigned char* extra;
  int extra_length;
};

struct LibusbInterface {
  const LibusbInterfaceDescriptor* altsetting;
  int num_altsetting;
};

struct LibusbConfigDescriptor {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint16_t wTotalLength;
  uint8_t bNumInterfaces;
  uint8_t bConfigurationValue;
  uint8_t iConfiguration;
  uint8_t bmAttributes;
  uint8_t MaxPower;
  const LibusbInterface* interface;
  const unsigned char* extra;
  int extra_length;
};

struct LibusbTransfer {
  LibusbDeviceHandle* dev_handle;
  uint8_t flags;
  unsigned char endpoint;
  unsigned char type;
  unsigned int timeout;
  int status;
  int length;
  int actual_length;
  LibusbTransferCbFn callback;
  void* user_data;
  unsigned char* buffer;
  int num_iso_packets;
};

// Compile-time ABI layout guards for hand-written libusb-1.0 structs.
static_assert(sizeof(LibusbDeviceDescriptor) == 18U, "libusb_device_descriptor ABI mismatch");
static_assert(offsetof(LibusbDeviceDescriptor, idVendor) == 8U);
static_assert(offsetof(LibusbDeviceDescriptor, idProduct) == 10U);
static_assert(offsetof(LibusbDeviceDescriptor, iProduct) == 15U);
static_assert(offsetof(LibusbTransfer, dev_handle) == 0U);
static_assert(offsetof(LibusbTransfer, timeout) == offsetof(LibusbTransfer, type) + 2U);
static_assert(offsetof(LibusbTransfer, status) == offsetof(LibusbTransfer, timeout) + 4U);
static_assert(offsetof(LibusbTransfer, length) == offsetof(LibusbTransfer, status) + 4U);
static_assert(offsetof(LibusbTransfer, actual_length) == offsetof(LibusbTransfer, length) + 4U);

constexpr size_t kMinUsbBulkInBufferBytes = 16U * 1024U;
constexpr int kLibusbErrorNotSupported = -12;

size_t ComputeUsbBulkInBufferSize(uint16_t max_packet_size) noexcept {
  const size_t pkt = static_cast<size_t>(std::max<uint16_t>(max_packet_size, 64U));
  const size_t min_aligned = ((kMinUsbBulkInBufferBytes + pkt - 1U) / pkt) * pkt;
  return std::max(min_aligned, pkt * 4U);
}

bool ShouldLogRateLimited(uint64_t count) noexcept {
  return count <= 5U || (count % 64U) == 0U;
}

uint64_t MakeScanErrorKey(uint16_t vid, uint16_t pid, uint16_t port_key) noexcept {
  return (static_cast<uint64_t>(vid) << 32U) | (static_cast<uint64_t>(pid) << 16U) |
         static_cast<uint64_t>(port_key);
}

struct BulkInCallbackCtx {
  std::shared_ptr<TransportSessionUsb2> session;
};

struct BulkOutCallbackCtx {
  std::shared_ptr<TransportSessionUsb2> session;
  std::vector<std::byte> wire_bytes;
};

extern "C" void OnLibusbBulkInComplete(LibusbTransfer* transfer) {
  if (transfer == nullptr || transfer->user_data == nullptr) {
    return;
  }
  std::unique_ptr<BulkInCallbackCtx> ctx(static_cast<BulkInCallbackCtx*>(transfer->user_data));
  transfer->user_data = nullptr;
  auto session = std::move(ctx->session);
  ctx.reset();
  if (session != nullptr) {
    session->HandleBulkInComplete(transfer->status, transfer,
                                  reinterpret_cast<const std::byte*>(transfer->buffer),
                                  transfer->actual_length);
  }
}

extern "C" void OnLibusbBulkOutComplete(LibusbTransfer* transfer) {
  if (transfer == nullptr || transfer->user_data == nullptr) {
    return;
  }
  std::unique_ptr<BulkOutCallbackCtx> ctx(static_cast<BulkOutCallbackCtx*>(transfer->user_data));
  transfer->user_data = nullptr;
  auto session = std::move(ctx->session);
  ctx.reset();
  if (session != nullptr) {
    session->HandleBulkOutComplete(transfer->status, transfer);
  }
}

}  // namespace

struct LibusbApi {
  int (*init)(LibusbContext** ctx) = nullptr;
  void (*exit)(LibusbContext* ctx) = nullptr;
  ssize_t (*get_device_list)(LibusbContext* ctx, LibusbDevice*** list) = nullptr;
  void (*free_device_list)(LibusbDevice** list, int unref_devices) = nullptr;
  int (*get_device_descriptor)(LibusbDevice* dev, LibusbDeviceDescriptor* desc) = nullptr;
  int (*get_active_config_descriptor)(LibusbDevice* dev,
                                      LibusbConfigDescriptor** config) = nullptr;
  void (*free_config_descriptor)(LibusbConfigDescriptor* config) = nullptr;
  uint8_t (*get_bus_number)(LibusbDevice* dev) = nullptr;
  uint8_t (*get_port_number)(LibusbDevice* dev) = nullptr;
  int (*open)(LibusbDevice* dev, LibusbDeviceHandle** dev_handle) = nullptr;
  void (*close)(LibusbDeviceHandle* dev_handle) = nullptr;
  int (*get_string_descriptor_ascii)(LibusbDeviceHandle* dev_handle, uint8_t desc_index,
                                     unsigned char* data, int length) = nullptr;
  int (*set_auto_detach_kernel_driver)(LibusbDeviceHandle* dev_handle, int enable) = nullptr;
  int (*claim_interface)(LibusbDeviceHandle* dev_handle, int interface_number) = nullptr;
  int (*release_interface)(LibusbDeviceHandle* dev_handle, int interface_number) = nullptr;
  int (*clear_halt)(LibusbDeviceHandle* dev_handle, unsigned char endpoint) = nullptr;
  LibusbTransfer* (*alloc_transfer)(int iso_packets) = nullptr;
  void (*free_transfer)(LibusbTransfer* transfer) = nullptr;
  int (*submit_transfer)(LibusbTransfer* transfer) = nullptr;
  int (*cancel_transfer)(LibusbTransfer* transfer) = nullptr;
  int (*handle_events_timeout_completed)(LibusbContext* ctx, timeval* tv,
                                         int* completed) = nullptr;
  LibusbDevice* (*ref_device)(LibusbDevice* dev) = nullptr;
  void (*unref_device)(LibusbDevice* dev) = nullptr;
};

struct LibusbBundle {
  UniqueDlHandle handle;
  LibusbApi api;
};

struct LibusbContextHolder {
  std::shared_ptr<const LibusbApi> api;
  LibusbContext* ctx = nullptr;

  ~LibusbContextHolder() {
    if (api != nullptr && ctx != nullptr) {
      api->exit(ctx);
      ctx = nullptr;
    }
  }
};

struct TransportSessionUsb2::DeviceState {
  LibusbDeviceHandle* handle = nullptr;
  uint16_t port_key = 0;
  uint16_t vendor_id = 0;
  uint16_t product_id = 0;
  uint8_t interface_number = 0;
  uint8_t ep_out = 0;
  uint8_t ep_in = 0;
  uint16_t max_packet_size = 512U;
  std::string product_string;
};

bool MatchesUsbAllowlist(uint16_t vendor_id, uint16_t product_id,
                         std::span<const UsbDeviceDescriptorInfo> allowlist,
                         uint8_t* out_interface) noexcept {
  for (const auto& entry : allowlist) {
    if (entry.vendor_id == vendor_id && entry.product_id == product_id) {
      if (out_interface != nullptr) {
        *out_interface = entry.interface_number;
      }
      return true;
    }
  }
  return false;
}

bool MatchesPicoProductString(std::string_view product_string) noexcept {
  if (product_string.empty()) {
    return false;
  }
  std::string lower;
  lower.reserve(product_string.size());
  for (char ch : product_string) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return lower.find("swan") != std::string::npos || lower.find("space") != std::string::npos;
}

int32_t MapLibusbTransferStatusToFault(int status, bool is_recv) noexcept {
  switch (status) {
    case kLibusbTransferCompleted:
      return 0;
    case kLibusbTransferError:
      return is_recv ? kUsbFaultRecvError : kUsbFaultSendError;
    case kLibusbTransferTimedOut:
      return kUsbFaultTimeout;
    case kLibusbTransferCancelled:
      return is_recv ? kUsbFaultCancelled : 0;
    case kLibusbTransferStall:
      return kUsbFaultStall;
    case kLibusbTransferNoDevice:
      return kUsbFaultNoDevice;
    case kLibusbTransferOverflow:
      return kUsbFaultOverflow;
    default:
      return is_recv ? kUsbFaultRecvError : kUsbFaultSendError;
  }
}

int32_t MapLibusbErrorToFault(int libusb_err) noexcept {
  switch (libusb_err) {
    case -1:  // LIBUSB_ERROR_IO
      return kUsbFaultIo;
    case -2:  // LIBUSB_ERROR_INVALID_PARAM
      return kUsbFaultInvalidParam;
    case -3:  // LIBUSB_ERROR_ACCESS
      return kUsbFaultAccess;
    case -4:  // LIBUSB_ERROR_NO_DEVICE
      return kUsbFaultNoDevice;
    case -5:  // LIBUSB_ERROR_NOT_FOUND
      return kUsbFaultNotFound;
    case -6:  // LIBUSB_ERROR_BUSY
      return kUsbFaultBusy;
    case -7:  // LIBUSB_ERROR_TIMEOUT
      return kUsbFaultTimeout;
    case -8:  // LIBUSB_ERROR_OVERFLOW
      return kUsbFaultOverflow;
    case -9:  // LIBUSB_ERROR_PIPE
      return kUsbFaultStall;
    default:
      return kUsbFaultIo;
  }
}

const LibusbApi* LibusbDynamicLoader::Api() const noexcept {
  return bundle_ != nullptr ? &bundle_->api : nullptr;
}

std::shared_ptr<const LibusbApi> LibusbDynamicLoader::SharedApi() const noexcept {
  if (bundle_ == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<const LibusbApi>(bundle_, &bundle_->api);
}

bool LibusbDynamicLoader::Load(const char* library_name) {
  if (bundle_ != nullptr) {
    return true;
  }
  auto handle = UniqueDlHandle::Open(library_name);
  if (!handle.Valid()) {
    return false;
  }

  auto bundle = std::make_shared<LibusbBundle>();
  auto* api = &bundle->api;
  api->init = handle.LoadSymbol<decltype(api->init)>("libusb_init");
  api->exit = handle.LoadSymbol<decltype(api->exit)>("libusb_exit");
  api->get_device_list =
      handle.LoadSymbol<decltype(api->get_device_list)>("libusb_get_device_list");
  api->free_device_list =
      handle.LoadSymbol<decltype(api->free_device_list)>("libusb_free_device_list");
  api->get_device_descriptor =
      handle.LoadSymbol<decltype(api->get_device_descriptor)>("libusb_get_device_descriptor");
  api->get_active_config_descriptor =
      handle.LoadSymbol<decltype(api->get_active_config_descriptor)>(
          "libusb_get_active_config_descriptor");
  api->free_config_descriptor =
      handle.LoadSymbol<decltype(api->free_config_descriptor)>("libusb_free_config_descriptor");
  api->get_bus_number = handle.LoadSymbol<decltype(api->get_bus_number)>("libusb_get_bus_number");
  api->get_port_number =
      handle.LoadSymbol<decltype(api->get_port_number)>("libusb_get_port_number");
  api->open = handle.LoadSymbol<decltype(api->open)>("libusb_open");
  api->close = handle.LoadSymbol<decltype(api->close)>("libusb_close");
  api->get_string_descriptor_ascii = handle.LoadSymbol<decltype(api->get_string_descriptor_ascii)>(
      "libusb_get_string_descriptor_ascii");
  api->set_auto_detach_kernel_driver =
      handle.LoadSymbol<decltype(api->set_auto_detach_kernel_driver)>(
          "libusb_set_auto_detach_kernel_driver");
  api->claim_interface =
      handle.LoadSymbol<decltype(api->claim_interface)>("libusb_claim_interface");
  api->release_interface =
      handle.LoadSymbol<decltype(api->release_interface)>("libusb_release_interface");
  api->clear_halt = handle.LoadSymbol<decltype(api->clear_halt)>("libusb_clear_halt");
  api->alloc_transfer = handle.LoadSymbol<decltype(api->alloc_transfer)>("libusb_alloc_transfer");
  api->free_transfer = handle.LoadSymbol<decltype(api->free_transfer)>("libusb_free_transfer");
  api->submit_transfer =
      handle.LoadSymbol<decltype(api->submit_transfer)>("libusb_submit_transfer");
  api->cancel_transfer =
      handle.LoadSymbol<decltype(api->cancel_transfer)>("libusb_cancel_transfer");
  api->handle_events_timeout_completed =
      handle.LoadSymbol<decltype(api->handle_events_timeout_completed)>(
          "libusb_handle_events_timeout_completed");
  api->ref_device = handle.LoadSymbol<decltype(api->ref_device)>("libusb_ref_device");
  api->unref_device = handle.LoadSymbol<decltype(api->unref_device)>("libusb_unref_device");

  const bool all_ok = api->init && api->exit && api->get_device_list && api->free_device_list &&
                      api->get_device_descriptor && api->get_active_config_descriptor &&
                      api->free_config_descriptor && api->get_bus_number && api->get_port_number &&
                      api->open && api->close && api->get_string_descriptor_ascii &&
                      api->set_auto_detach_kernel_driver && api->claim_interface &&
                      api->release_interface && api->clear_halt && api->alloc_transfer &&
                      api->free_transfer && api->submit_transfer && api->cancel_transfer &&
                      api->handle_events_timeout_completed;
  if (!all_ok) {
    return false;
  }

  bundle->handle = std::move(handle);
  bundle_ = std::move(bundle);
  return true;
}

// -----------------------------------------------------------------------------
// TransportSessionUsb2
// -----------------------------------------------------------------------------

TransportSessionUsb2::TransportSessionUsb2(std::shared_ptr<const LibusbApi> api,
                                           std::shared_ptr<LibusbContextHolder> ctx_holder,
                                           std::shared_ptr<DeviceState> device,
                                           const TransportSessionConfig& config,
                                           std::function<void(uint16_t)> on_removed)
    : api_(std::move(api)),
      ctx_holder_(std::move(ctx_holder)),
      device_(std::move(device)),
      config_(config),
      on_removed_(std::move(on_removed)),
      parser_(config.framing, kDefaultReceiverInitialCapacity),
      bulk_in_buf_(ComputeUsbBulkInBufferSize(device_->max_packet_size)) {}

TransportSessionUsb2::~TransportSessionUsb2() {
  closing_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  FinalizeCloseIfIdle();
}

NetworkEndpoint TransportSessionUsb2::LocalEndpoint() const {
  return NetworkEndpoint{.host = "usb", .port = device_->port_key};
}

NetworkEndpoint TransportSessionUsb2::RemoteEndpoint() const {
  return NetworkEndpoint{.host = device_->product_string, .port = device_->port_key};
}

uint16_t TransportSessionUsb2::PortKey() const noexcept {
  return device_ ? device_->port_key : 0U;
}

void TransportSessionUsb2::SetObserver(std::weak_ptr<ITransportSessionObserver> observer) {
  std::lock_guard<std::mutex> lock(observer_mutex_);
  observer_ = std::move(observer);
}

bool TransportSessionUsb2::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  if (api_ == nullptr || device_ == nullptr || device_->handle == nullptr) {
    running_.store(false, std::memory_order_release);
    return false;
  }

  int32_t submit_fault = 0;
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    bulk_in_transfer_ = api_->alloc_transfer(0);
    if (bulk_in_transfer_ == nullptr) {
      running_.store(false, std::memory_order_release);
      return false;
    }
    submit_fault = SubmitBulkInLocked();
  }
  if (submit_fault != 0) {
    BeginClose(submit_fault, "USB2 initial bulk IN submit failed");
    return false;
  }
  return running_.load(std::memory_order_acquire);
}

void TransportSessionUsb2::Close() {
  BeginClose(kUsbFaultSessionStop, "TransportSessionUsb2 stopped");
}

bool TransportSessionUsb2::SendData(uint8_t channel_id, std::vector<std::byte> payload,
                                    const TransportMediaMetadata& meta) {
  if (!running_.load(std::memory_order_acquire) || closing_.load(std::memory_order_acquire) ||
      api_ == nullptr || device_ == nullptr || device_->handle == nullptr) {
    return false;
  }

  std::vector<std::byte> framed;
  if (!EncodeFrame(config_.framing, channel_id, payload, framed)) {
    return false;
  }
  const std::size_t wire_len = framed.size();
  if (wire_len > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return false;
  }

  int32_t fatal_fault = 0;
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (closing_.load(std::memory_order_acquire) || device_->handle == nullptr) {
      return false;
    }

    const std::size_t max_video_inflight = config_.usb_max_inflight_out_bytes > 0U
                                               ? config_.usb_max_inflight_out_bytes
                                               : kMaxUsbInflightOutBytes;
    const bool is_control_lane = (meta.media_type != 2U || channel_id == kChannelControlRpc);
    const std::size_t max_inflight =
        is_control_lane ? (max_video_inflight + kUsbControlReserveOutBytes) : max_video_inflight;
    const std::size_t current_queued = queued_out_bytes_.load(std::memory_order_acquire);
    if (wire_len > max_inflight || current_queued > max_inflight - wire_len) {
      const uint64_t drop_n =
          bulk_out_drop_count_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
      if (ShouldLogRateLimited(drop_n)) {
        OPENPICO_LOG_WARN(
            "USB2 bulk OUT backpressure drop (port=0x{:04x}, ch={}, lane={}, queued={}B, "
            "frame={}B, cap={}B, droppable={}, closed_rap={}, drops={})",
            device_->port_key, static_cast<unsigned>(channel_id),
            is_control_lane ? "control" : "video", current_queued, wire_len, max_inflight,
            meta.droppable, meta.is_closed_rap, drop_n);
      }
      return false;
    }

    LibusbTransfer* xfer = api_->alloc_transfer(0);
    if (xfer == nullptr) {
      return false;
    }

    auto ctx = std::make_unique<BulkOutCallbackCtx>(BulkOutCallbackCtx{
        .session = shared_from_this(),
        .wire_bytes = std::move(framed),
    });

    const uint32_t out_timeout_ms =
        config_.usb_send_timeout_ms > 0U ? config_.usb_send_timeout_ms : kUsbBulkOutTimeoutMs;

    xfer->dev_handle = device_->handle;
    xfer->flags = 0;
    xfer->endpoint = device_->ep_out;
    xfer->type = kLibusbTransferTypeBulk;
    xfer->timeout = out_timeout_ms;
    xfer->length = static_cast<int>(wire_len);
    xfer->callback = &OnLibusbBulkOutComplete;
    xfer->buffer = reinterpret_cast<unsigned char*>(ctx->wire_bytes.data());
    xfer->user_data = ctx.release();

    active_bulk_out_transfers_.emplace(xfer, wire_len);
    queued_out_bytes_.fetch_add(wire_len, std::memory_order_acq_rel);
    inflight_transfers_.fetch_add(1, std::memory_order_acq_rel);
    const int rc = api_->submit_transfer(xfer);
    if (rc != 0) {
      auto it = active_bulk_out_transfers_.find(xfer);
      if (it != active_bulk_out_transfers_.end()) {
        queued_out_bytes_.fetch_sub(it->second, std::memory_order_acq_rel);
        active_bulk_out_transfers_.erase(it);
      }
      inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
      std::unique_ptr<BulkOutCallbackCtx> reclaim(
          static_cast<BulkOutCallbackCtx*>(xfer->user_data));
      xfer->user_data = nullptr;
      reclaim.reset();
      api_->free_transfer(xfer);
      const int32_t fault = MapLibusbErrorToFault(rc);
      const uint64_t err_n = bulk_out_error_count_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
      if (ShouldLogRateLimited(err_n)) {
        OPENPICO_LOG_WARN(
            "USB2 bulk OUT submit failed (port=0x{:04x}, ch={}, rc={}, fault=0x{:x}, count={})",
            device_->port_key, static_cast<unsigned>(channel_id), rc, fault, err_n);
      }
      if (fault == kUsbFaultNoDevice) {
        no_device_ = true;
        fatal_fault = fault;
      } else if (fault == kUsbFaultStall) {
        out_stalled_ = true;
        fatal_fault = fault;
      }
      if (fatal_fault == 0) {
        return false;
      }
    } else {
      return true;
    }
  }
  BeginClose(fatal_fault, "USB2 bulk OUT submit fatal error");
  return false;
}

int32_t TransportSessionUsb2::SubmitBulkInLocked() {
  if (closing_.load(std::memory_order_acquire) || bulk_in_transfer_ == nullptr ||
      device_->handle == nullptr) {
    return 0;
  }

  auto* xfer = static_cast<LibusbTransfer*>(bulk_in_transfer_);
  auto ctx = std::make_unique<BulkInCallbackCtx>(BulkInCallbackCtx{.session = shared_from_this()});

  xfer->dev_handle = device_->handle;
  xfer->flags = 0;
  xfer->endpoint = device_->ep_in;
  xfer->type = kLibusbTransferTypeBulk;
  xfer->timeout = kUsbBulkInTimeoutMs;
  xfer->length = static_cast<int>(bulk_in_buf_.size());
  xfer->callback = &OnLibusbBulkInComplete;
  xfer->user_data = ctx.release();
  xfer->buffer = reinterpret_cast<unsigned char*>(bulk_in_buf_.data());

  bulk_in_inflight_ = true;
  inflight_transfers_.fetch_add(1, std::memory_order_acq_rel);
  const int rc = api_->submit_transfer(xfer);
  if (rc != 0) {
    bulk_in_inflight_ = false;
    inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
    std::unique_ptr<BulkInCallbackCtx> reclaim(static_cast<BulkInCallbackCtx*>(xfer->user_data));
    xfer->user_data = nullptr;
    reclaim.reset();
    const int32_t fault = MapLibusbErrorToFault(rc);
    if (fault == kUsbFaultNoDevice) {
      no_device_ = true;
    } else if (fault == kUsbFaultStall) {
      in_stalled_ = true;
    }
    return fault;
  }
  return 0;
}

void TransportSessionUsb2::HandleBulkInComplete(int status, void* transfer_ptr,
                                                const std::byte* data, int actual_length) {
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    bulk_in_inflight_ = false;
    if (closing_.load(std::memory_order_acquire)) {
      if (bulk_in_transfer_ != nullptr && api_ != nullptr) {
        api_->free_transfer(static_cast<LibusbTransfer*>(bulk_in_transfer_));
        bulk_in_transfer_ = nullptr;
      }
      inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
      goto finalize_close;
    }
  }
  (void)transfer_ptr;

  if (status == kLibusbTransferCompleted) {
    if (data != nullptr && actual_length > 0) {
      std::shared_ptr<ITransportSessionObserver> obs;
      {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        obs = observer_.lock();
      }
      const NetworkEndpoint peer = RemoteEndpoint();
      const bool parse_ok = parser_.Feed(
          std::span<const std::byte>(data, static_cast<size_t>(actual_length)),
          [&obs, &peer](uint8_t ch, std::span<const std::byte> payload) {
            if (obs != nullptr) {
              std::vector<std::byte> copy(payload.begin(), payload.end());
              obs->OnReceiveData(ch, std::move(copy), peer);
            }
          });
      if (!parse_ok) {
        inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
        BeginClose(kUsbFaultRecvError, "USB2 framing parse error");
        return;
      }
    }
    int32_t submit_fault = 0;
    bool was_closing = false;
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      if (closing_.load(std::memory_order_acquire)) {
        was_closing = true;
      } else {
        submit_fault = SubmitBulkInLocked();
      }
      inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (was_closing) {
      FinalizeCloseIfIdle();
    } else if (submit_fault != 0) {
      BeginClose(submit_fault, "USB2 bulk IN resubmit failed");
    }
    return;
  }

  // Upstream ReceiveCallback (0xabb38): TIMED_OUT (1000ms) is NON-FATAL and resubmits immediately!
  if (status == kLibusbTransferTimedOut) {
    int32_t submit_fault = 0;
    bool was_closing = false;
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      if (closing_.load(std::memory_order_acquire)) {
        was_closing = true;
      } else {
        submit_fault = SubmitBulkInLocked();
      }
      inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (was_closing) {
      FinalizeCloseIfIdle();
    } else if (submit_fault != 0) {
      BeginClose(submit_fault, "USB2 bulk IN timeout resubmit failed");
    }
    return;
  }

  {
    const int32_t fault = MapLibusbTransferStatusToFault(status, /*is_recv=*/true);
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      if (status == kLibusbTransferStall) {
        in_stalled_ = true;
      } else if (status == kLibusbTransferNoDevice) {
        no_device_ = true;
      }
      inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
    }
    BeginClose(fault, "USB2 bulk IN transfer failed");
    return;
  }

finalize_close:
  FinalizeCloseIfIdle();
}

void TransportSessionUsb2::HandleBulkOutComplete(int status, void* transfer_ptr) {
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (transfer_ptr != nullptr) {
      auto it = active_bulk_out_transfers_.find(transfer_ptr);
      if (it != active_bulk_out_transfers_.end()) {
        queued_out_bytes_.fetch_sub(it->second, std::memory_order_acq_rel);
        active_bulk_out_transfers_.erase(it);
      }
      if (api_ != nullptr) {
        api_->free_transfer(static_cast<LibusbTransfer*>(transfer_ptr));
      }
    }
    inflight_transfers_.fetch_sub(1, std::memory_order_acq_rel);
  }
  if (closing_.load(std::memory_order_acquire)) {
    FinalizeCloseIfIdle();
    return;
  }
  if (status == kLibusbTransferCompleted || status == kLibusbTransferCancelled) {
    return;
  }

  const int32_t fault = MapLibusbTransferStatusToFault(status, /*is_recv=*/false);
  const uint64_t err_n = bulk_out_error_count_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
  if (ShouldLogRateLimited(err_n)) {
    OPENPICO_LOG_WARN(
        "USB2 bulk OUT transfer failed (port=0x{:04x}, status={}, fault=0x{:x}, count={})",
        PortKey(), status, fault, err_n);
  }
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (status == kLibusbTransferStall) {
      out_stalled_ = true;
    } else if (status == kLibusbTransferNoDevice) {
      no_device_ = true;
    }
  }
  if (status == kLibusbTransferStall || status == kLibusbTransferNoDevice) {
    BeginClose(fault, "USB2 bulk OUT fatal transfer error");
  }
}

void TransportSessionUsb2::BeginClose(int32_t fault_code, std::string_view reason) {
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    bool expected = false;
    if (closing_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      pending_fault_code_ = fault_code;
      pending_close_reason_ = std::string(reason);
    }
    running_.store(false, std::memory_order_release);
    if (api_ != nullptr) {
      if (bulk_in_transfer_ != nullptr && bulk_in_inflight_) {
        (void)api_->cancel_transfer(static_cast<LibusbTransfer*>(bulk_in_transfer_));
      }
      for (const auto& [out_xfer, out_bytes] : active_bulk_out_transfers_) {
        (void)out_bytes;
        if (out_xfer != nullptr) {
          (void)api_->cancel_transfer(static_cast<LibusbTransfer*>(out_xfer));
        }
      }
    }
  }
  // Defer clear_halt/release_interface/close until inflight_transfers_ == 0 (WP-2 §4.5).
  FinalizeCloseIfIdle();
}

void TransportSessionUsb2::FinalizeCloseIfIdle() {
  int32_t fault_code = kUsbFaultSessionStop;
  std::string reason;
  {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (!closing_.load(std::memory_order_acquire) ||
        inflight_transfers_.load(std::memory_order_acquire) > 0) {
      return;
    }
    bool expected = false;
    if (!finalized_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      return;
    }
    fault_code = pending_fault_code_;
    reason = pending_close_reason_;

    if (api_ != nullptr && bulk_in_transfer_ != nullptr) {
      api_->free_transfer(static_cast<LibusbTransfer*>(bulk_in_transfer_));
      bulk_in_transfer_ = nullptr;
    }
    if (api_ != nullptr && device_ != nullptr && device_->handle != nullptr) {
      if (!no_device_) {
        if (out_stalled_ && device_->ep_out != 0U) {
          (void)api_->clear_halt(device_->handle, device_->ep_out);
        }
        if (in_stalled_ && device_->ep_in != 0U) {
          (void)api_->clear_halt(device_->handle, device_->ep_in);
        }
      }
      (void)api_->release_interface(device_->handle, static_cast<int>(device_->interface_number));
      api_->close(device_->handle);
      device_->handle = nullptr;
    }
  }

  if (on_removed_) {
    on_removed_(PortKey());
  }

  std::shared_ptr<ITransportSessionObserver> obs;
  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    obs = observer_.lock();
  }
  if (obs != nullptr) {
    obs->OnClosed(fault_code, reason);
  }
}

// -----------------------------------------------------------------------------
// TransportServerUsb2
// -----------------------------------------------------------------------------

TransportServerUsb2::TransportServerUsb2(const TransportServerConfig& config) : config_(config) {
  if (config_.usb_allowlist.empty()) {
    config_.usb_allowlist.assign(kDefaultUsbDeviceDescriptorInfoList.begin(),
                                 kDefaultUsbDeviceDescriptorInfoList.end());
  }
}

TransportServerUsb2::~TransportServerUsb2() {
  Stop();
}

bool TransportServerUsb2::Start(std::weak_ptr<ITransportServerObserver> observer) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observer_ = std::move(observer);
  }

  if (!loader_.Load()) {
    OPENPICO_LOG_WARN("USB2 transport unavailable: dlopen(libusb-1.0.so.0) failed");
    running_.store(false, std::memory_order_release);
    return false;
  }

  LibusbContext* ctx = nullptr;
  const int rc = loader_.Api()->init(&ctx);
  if (rc != 0 || ctx == nullptr) {
    OPENPICO_LOG_WARN("USB2 libusb_init failed (rc={})", rc);
    running_.store(false, std::memory_order_release);
    return false;
  }
  auto holder = std::make_shared<LibusbContextHolder>();
  holder->api = loader_.SharedApi();
  holder->ctx = ctx;
  ctx_holder_ = std::move(holder);

  event_thread_ = std::jthread([this](std::stop_token st) { EventLoop(std::move(st)); });
  poll_thread_ = std::jthread([this](std::stop_token st) { PollLoop(std::move(st)); });
  return true;
}

void TransportServerUsb2::Stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

  if (poll_thread_.joinable()) {
    poll_thread_.request_stop();
    poll_thread_.join();
  }

  std::vector<std::shared_ptr<TransportSessionUsb2>> sessions;
  {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    for (auto& [key, sess] : active_sessions_) {
      sessions.push_back(std::move(sess));
    }
    active_sessions_.clear();
  }
  for (auto& sess : sessions) {
    sess->Close();
  }

  // Keep event_thread_ pumping libusb events so cancelled IN + OUT URBs complete cleanly.
  const auto drain_start = std::chrono::steady_clock::now();
  const auto drain_deadline = drain_start + std::chrono::milliseconds(2000);
  bool recancelled = false;
  int remaining_inflight = 0;
  while (std::chrono::steady_clock::now() < drain_deadline) {
    remaining_inflight = 0;
    for (const auto& sess : sessions) {
      remaining_inflight += sess->InflightTransfers();
    }
    if (remaining_inflight <= 0) {
      break;
    }
    if (!recancelled &&
        (std::chrono::steady_clock::now() - drain_start) >= std::chrono::milliseconds(500)) {
      recancelled = true;
      for (auto& sess : sessions) {
        if (sess->InflightTransfers() > 0) {
          sess->Close();
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (remaining_inflight > 0) {
    OPENPICO_LOG_WARN("USB2 Stop() timed out draining {} inflight transfer(s) after 2000 ms",
                      remaining_inflight);
  }

  if (event_thread_.joinable()) {
    event_thread_.request_stop();
    event_thread_.join();
  }

  sessions.clear();
  ctx_holder_.reset();
}

NetworkEndpoint TransportServerUsb2::BoundEndpoint() const {
  return NetworkEndpoint{.host = "usb", .port = 0U};
}

void TransportServerUsb2::PollLoop(std::stop_token stop_token) {
  const uint32_t interval_ms =
      config_.usb_poll_interval_ms > 0U ? config_.usb_poll_interval_ms : kUsbPollIntervalMs;
  while (!stop_token.stop_requested() && running_.load(std::memory_order_acquire)) {
    ScanDevices();
    const auto wake_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
    while (!stop_token.stop_requested() && std::chrono::steady_clock::now() < wake_at) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
}

void TransportServerUsb2::EventLoop(std::stop_token stop_token) {
  auto holder = ctx_holder_;
  if (holder == nullptr || holder->api == nullptr || holder->ctx == nullptr) {
    return;
  }
  while (!stop_token.stop_requested()) {
    timeval tv{.tv_sec = 0, .tv_usec = 50000};
    int completed = 0;
    (void)holder->api->handle_events_timeout_completed(holder->ctx, &tv, &completed);
  }
}

void TransportServerUsb2::ScanDevices() {
  auto holder = ctx_holder_;
  if (holder == nullptr || holder->api == nullptr || holder->ctx == nullptr) {
    return;
  }
  const auto* api = holder->api.get();
  LibusbContext* ctx = holder->ctx;

  LibusbDevice** list = nullptr;
  const ssize_t count = api->get_device_list(ctx, &list);
  if (count < 0 || list == nullptr) {
    return;
  }

  std::set<uint64_t> seen_error_keys;
  auto log_scan_err = [this, &seen_error_keys](uint16_t vid, uint16_t pid, uint16_t port_key,
                                               int err_code, auto&& log_fn) {
    const uint64_t key = MakeScanErrorKey(vid, pid, port_key);
    seen_error_keys.insert(key);
    auto it = logged_scan_errors_.find(key);
    if (it == logged_scan_errors_.end() || it->second != err_code) {
      logged_scan_errors_[key] = err_code;
      log_fn();
    }
  };

  for (ssize_t i = 0; i < count; ++i) {
    LibusbDevice* dev = list[i];
    if (dev == nullptr) {
      continue;
    }
    LibusbDeviceDescriptor desc{};
    if (api->get_device_descriptor(dev, &desc) != 0) {
      continue;
    }

    uint8_t iface_num = 0;
    if (!MatchesUsbAllowlist(desc.idVendor, desc.idProduct, config_.usb_allowlist, &iface_num)) {
      continue;
    }

    const uint16_t port_key = static_cast<uint16_t>(
        (static_cast<uint16_t>(api->get_bus_number(dev)) << 8U) |
        static_cast<uint16_t>(api->get_port_number(dev)));

    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      if (active_sessions_.contains(port_key)) {
        continue;
      }
    }

    LibusbDeviceHandle* handle = nullptr;
    const int open_rc = api->open(dev, &handle);
    if (open_rc != 0 || handle == nullptr) {
      log_scan_err(desc.idVendor, desc.idProduct, port_key, open_rc, [&]() {
        OPENPICO_LOG_WARN(
            "USB2 libusb_open failed for {:04x}:{:04x} (port=0x{:04x}, rc={}) — "
            "check /etc/udev/rules.d/99-pico-vr.rules permissions",
            desc.idVendor, desc.idProduct, port_key, open_rc);
      });
      continue;
    }

    unsigned char prod_buf[256] = {};
    int prod_len = 0;
    if (desc.iProduct != 0U) {
      prod_len = api->get_string_descriptor_ascii(handle, desc.iProduct, prod_buf,
                                                  static_cast<int>(sizeof(prod_buf) - 1U));
    }
    const std::string prod_str =
        prod_len > 0 ? std::string(reinterpret_cast<const char*>(prod_buf),
                                   static_cast<size_t>(prod_len))
                     : std::string{};
    if (!MatchesPicoProductString(prod_str)) {
      log_scan_err(desc.idVendor, desc.idProduct, port_key, -1001, [&]() {
        OPENPICO_LOG_WARN(
            "USB2 skipped {:04x}:{:04x} (port=0x{:04x}): iProduct='{}' lacks 'swan'/'space'",
            desc.idVendor, desc.idProduct, port_key, prod_str);
      });
      api->close(handle);
      continue;
    }

    // Critical Linux fix (PIT-USB-01): auto-detach kernel driver before claiming interface.
    const int detach_rc = api->set_auto_detach_kernel_driver(handle, 1);
    if (detach_rc != 0 && detach_rc != kLibusbErrorNotSupported) {
      log_scan_err(desc.idVendor, desc.idProduct, port_key, detach_rc - 2000, [&]() {
        OPENPICO_LOG_WARN(
            "USB2 set_auto_detach_kernel_driver failed for {:04x}:{:04x} (port=0x{:04x}, rc={})",
            desc.idVendor, desc.idProduct, port_key, detach_rc);
      });
    }
    const int claim_rc = api->claim_interface(handle, static_cast<int>(iface_num));
    if (claim_rc != 0) {
      log_scan_err(desc.idVendor, desc.idProduct, port_key, claim_rc - 1000, [&]() {
        OPENPICO_LOG_WARN(
            "USB2 libusb_claim_interface(iface={}) failed for {:04x}:{:04x} "
            "(port=0x{:04x}, rc={}) — interface may be held by ADB/MTP",
            static_cast<unsigned>(iface_num), desc.idVendor, desc.idProduct, port_key, claim_rc);
      });
      api->close(handle);
      continue;
    }

    uint8_t ep_out = 0;
    uint8_t ep_in = 0;
    uint16_t max_pkt = 512U;
    LibusbConfigDescriptor* cfg = nullptr;
    if (api->get_active_config_descriptor(dev, &cfg) == 0 && cfg != nullptr) {
      for (uint8_t idx = 0; idx < cfg->bNumInterfaces; ++idx) {
        const LibusbInterface& iface = cfg->interface[idx];
        for (int alt = 0; alt < iface.num_altsetting; ++alt) {
          const LibusbInterfaceDescriptor& idesc = iface.altsetting[alt];
          if (idesc.bInterfaceNumber != iface_num) {
            continue;
          }
          for (uint8_t e = 0; e < idesc.bNumEndpoints; ++e) {
            const LibusbEndpointDescriptor& ep = idesc.endpoint[e];
            if ((ep.bmAttributes & 0x03U) != kLibusbTransferTypeBulk) {
              continue;
            }
            if ((ep.bEndpointAddress & kLibusbEndpointDirMask) == kLibusbEndpointIn) {
              if (ep_in == 0U) {
                ep_in = ep.bEndpointAddress;
                max_pkt = ep.wMaxPacketSize;
              }
            } else if (ep_out == 0U) {
              ep_out = ep.bEndpointAddress;
            }
          }
        }
      }
      api->free_config_descriptor(cfg);
    }

    if (ep_in == 0U || ep_out == 0U) {
      log_scan_err(desc.idVendor, desc.idProduct, port_key, -1002, [&]() {
        OPENPICO_LOG_WARN(
            "USB2 missing bulk endpoints on {:04x}:{:04x} iface={} "
            "(ep_in=0x{:02x}, ep_out=0x{:02x})",
            desc.idVendor, desc.idProduct, static_cast<unsigned>(iface_num),
            static_cast<unsigned>(ep_in), static_cast<unsigned>(ep_out));
      });
      (void)api->release_interface(handle, static_cast<int>(iface_num));
      api->close(handle);
      continue;
    }

    logged_scan_errors_.erase(MakeScanErrorKey(desc.idVendor, desc.idProduct, port_key));

    auto state = std::make_shared<TransportSessionUsb2::DeviceState>();
    state->handle = handle;
    state->port_key = port_key;
    state->vendor_id = desc.idVendor;
    state->product_id = desc.idProduct;
    state->interface_number = iface_num;
    state->ep_out = ep_out;
    state->ep_in = ep_in;
    state->max_packet_size = max_pkt;
    state->product_string = prod_str;

    TransportSessionConfig sess_cfg{};
    sess_cfg.type = TransportType::kUsb;
    sess_cfg.framing = config_.session_framing;
    sess_cfg.usb_send_timeout_ms = kUsbBulkOutTimeoutMs;
    sess_cfg.usb_max_inflight_out_bytes = kMaxUsbInflightOutBytes;

    // Owning aliasing shared_ptr + ctx_holder keep libusb_context & libusb-1.0.so.0 alive
    // until every session closes its device handle, even if a session outlives the server.
    std::shared_ptr<const LibusbApi> api_view = loader_.SharedApi();
    std::weak_ptr<TransportServerUsb2> weak_srv = shared_from_this();
    auto session = std::make_shared<TransportSessionUsb2>(
        std::move(api_view), holder, std::move(state), sess_cfg, [weak_srv](uint16_t key) {
          if (auto srv = weak_srv.lock()) {
            srv->OnSessionRemoved(key);
          }
        });

    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      active_sessions_[port_key] = session;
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

  for (auto it = logged_scan_errors_.begin(); it != logged_scan_errors_.end();) {
    if (!seen_error_keys.contains(it->first)) {
      it = logged_scan_errors_.erase(it);
    } else {
      ++it;
    }
  }

  api->free_device_list(list, 1);
}

void TransportServerUsb2::OnSessionRemoved(uint16_t port_key) {
  std::lock_guard<std::mutex> lock(sessions_mutex_);
  active_sessions_.erase(port_key);
}

// -----------------------------------------------------------------------------
// Deterministic Fake-Libusb Test Harness
// -----------------------------------------------------------------------------

namespace testing {

struct Usb2SessionTestHarnessImpl {
  LibusbDeviceHandle* fake_handle = nullptr;
  std::shared_ptr<TransportSessionUsb2> session;
  LibusbTransfer* pending_in = nullptr;
  std::vector<LibusbTransfer*> pending_out;
  int next_submit_out_error = 0;
  std::size_t submitted_out_count = 0;
  std::size_t cancelled_out_count = 0;
  std::size_t freed_transfer_count = 0;
};

namespace {

struct MockUsbRegistry {
  std::mutex mutex;
  std::unordered_map<LibusbDeviceHandle*, std::weak_ptr<Usb2SessionTestHarnessImpl>> by_handle;
  std::unordered_map<LibusbTransfer*, std::unique_ptr<LibusbTransfer>> transfers;
  std::unordered_map<LibusbTransfer*, std::weak_ptr<Usb2SessionTestHarnessImpl>> owner_by_xfer;
};

MockUsbRegistry& GetMockUsbRegistry() {
  static MockUsbRegistry registry;
  return registry;
}

LibusbTransfer* MockAllocTransfer(int /*iso_packets*/) {
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto xfer = std::make_unique<LibusbTransfer>();
  LibusbTransfer* raw = xfer.get();
  reg.transfers.emplace(raw, std::move(xfer));
  return raw;
}

void MockFreeTransfer(LibusbTransfer* xfer) {
  if (xfer == nullptr) {
    return;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto owner_it = reg.owner_by_xfer.find(xfer);
  if (owner_it != reg.owner_by_xfer.end()) {
    if (auto impl = owner_it->second.lock()) {
      impl->freed_transfer_count += 1U;
    }
    reg.owner_by_xfer.erase(owner_it);
  }
  reg.transfers.erase(xfer);
}

int MockSubmitTransfer(LibusbTransfer* xfer) {
  if (xfer == nullptr) {
    return -2;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto it = reg.by_handle.find(xfer->dev_handle);
  if (it == reg.by_handle.end()) {
    return -4;
  }
  auto impl = it->second.lock();
  if (impl == nullptr) {
    return -4;
  }
  reg.owner_by_xfer[xfer] = impl;
  const bool is_in = (xfer->endpoint & kLibusbEndpointDirMask) == kLibusbEndpointIn;
  if (is_in) {
    impl->pending_in = xfer;
    return 0;
  }
  if (impl->next_submit_out_error != 0) {
    const int err = impl->next_submit_out_error;
    impl->next_submit_out_error = 0;
    return err;
  }
  impl->submitted_out_count += 1U;
  impl->pending_out.push_back(xfer);
  return 0;
}

int MockCancelTransfer(LibusbTransfer* xfer) {
  if (xfer == nullptr) {
    return -2;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto it = reg.by_handle.find(xfer->dev_handle);
  if (it == reg.by_handle.end()) {
    return -4;
  }
  auto impl = it->second.lock();
  if (impl == nullptr) {
    return -4;
  }
  if ((xfer->endpoint & kLibusbEndpointDirMask) != kLibusbEndpointIn) {
    impl->cancelled_out_count += 1U;
  }
  return 0;
}

int MockClearHalt(LibusbDeviceHandle* /*handle*/, unsigned char /*ep*/) {
  return 0;
}

int MockReleaseInterface(LibusbDeviceHandle* /*handle*/, int /*iface*/) {
  return 0;
}

void MockClose(LibusbDeviceHandle* /*handle*/) {}

}  // namespace

Usb2SessionTestHarness::Usb2SessionTestHarness(const TransportSessionConfig& config)
    : impl_(std::make_shared<Usb2SessionTestHarnessImpl>()) {
  auto api = std::make_shared<LibusbApi>();
  api->alloc_transfer = &MockAllocTransfer;
  api->free_transfer = &MockFreeTransfer;
  api->submit_transfer = &MockSubmitTransfer;
  api->cancel_transfer = &MockCancelTransfer;
  api->clear_halt = &MockClearHalt;
  api->release_interface = &MockReleaseInterface;
  api->close = &MockClose;

  impl_->fake_handle = reinterpret_cast<LibusbDeviceHandle*>(impl_.get());
  {
    auto& reg = GetMockUsbRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.by_handle[impl_->fake_handle] = impl_;
  }

  auto dev = std::make_shared<TransportSessionUsb2::DeviceState>();
  dev->handle = impl_->fake_handle;
  dev->port_key = 0x0102U;
  dev->vendor_id = 0x2d40U;
  dev->product_id = 0x00c0U;
  dev->interface_number = 0U;
  dev->ep_out = 0x01U;
  dev->ep_in = 0x81U;
  dev->max_packet_size = 512U;
  dev->product_string = "PICO_Swan_Mock";

  TransportSessionConfig sess_cfg = config;
  sess_cfg.type = TransportType::kUsb;

  impl_->session = std::make_shared<TransportSessionUsb2>(
      std::move(api), nullptr, std::move(dev), sess_cfg, [](uint16_t) {});
}

Usb2SessionTestHarness::~Usb2SessionTestHarness() {
  if (impl_ != nullptr) {
    if (impl_->session != nullptr) {
      impl_->session->Close();
    }
    CompleteAllPendingOut(kLibusbTransferCancelled);
    (void)CompletePendingIn(kLibusbTransferCancelled);
    auto& reg = GetMockUsbRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.by_handle.erase(impl_->fake_handle);
  }
}

std::shared_ptr<TransportSessionUsb2> Usb2SessionTestHarness::Session() const noexcept {
  return impl_ != nullptr ? impl_->session : nullptr;
}

void Usb2SessionTestHarness::SetNextSubmitOutError(int libusb_error) noexcept {
  if (impl_ == nullptr) {
    return;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  impl_->next_submit_out_error = libusb_error;
}

std::vector<RecordedUsbOutTransfer> Usb2SessionTestHarness::PendingOutTransfers() const {
  std::vector<RecordedUsbOutTransfer> out;
  if (impl_ == nullptr) {
    return out;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  out.reserve(impl_->pending_out.size());
  for (LibusbTransfer* xfer : impl_->pending_out) {
    if (xfer != nullptr) {
      out.push_back(RecordedUsbOutTransfer{
          .transfer = xfer,
          .endpoint = xfer->endpoint,
          .timeout_ms = xfer->timeout,
          .length = static_cast<std::size_t>(std::max(0, xfer->length)),
      });
    }
  }
  return out;
}

std::size_t Usb2SessionTestHarness::SubmittedOutCount() const noexcept {
  if (impl_ == nullptr) {
    return 0U;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  return impl_->submitted_out_count;
}

std::size_t Usb2SessionTestHarness::CancelledOutCount() const noexcept {
  if (impl_ == nullptr) {
    return 0U;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  return impl_->cancelled_out_count;
}

std::size_t Usb2SessionTestHarness::FreedTransferCount() const noexcept {
  if (impl_ == nullptr) {
    return 0U;
  }
  auto& reg = GetMockUsbRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  return impl_->freed_transfer_count;
}

bool Usb2SessionTestHarness::CompleteOutTransfer(void* transfer, int libusb_status) {
  if (impl_ == nullptr || transfer == nullptr) {
    return false;
  }
  LibusbTransfer* target = nullptr;
  {
    auto& reg = GetMockUsbRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = std::find(impl_->pending_out.begin(), impl_->pending_out.end(),
                        static_cast<LibusbTransfer*>(transfer));
    if (it == impl_->pending_out.end()) {
      return false;
    }
    target = *it;
    impl_->pending_out.erase(it);
    target->status = libusb_status;
  }
  OnLibusbBulkOutComplete(target);
  return true;
}

void Usb2SessionTestHarness::CompleteAllPendingOut(int libusb_status) {
  if (impl_ == nullptr) {
    return;
  }
  std::vector<LibusbTransfer*> batch;
  {
    auto& reg = GetMockUsbRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    batch.swap(impl_->pending_out);
    for (LibusbTransfer* xfer : batch) {
      if (xfer != nullptr) {
        xfer->status = libusb_status;
      }
    }
  }
  for (LibusbTransfer* xfer : batch) {
    if (xfer != nullptr) {
      OnLibusbBulkOutComplete(xfer);
    }
  }
}

bool Usb2SessionTestHarness::CompletePendingIn(int libusb_status) {
  if (impl_ == nullptr) {
    return false;
  }
  LibusbTransfer* target = nullptr;
  {
    auto& reg = GetMockUsbRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    if (impl_->pending_in == nullptr) {
      return false;
    }
    target = impl_->pending_in;
    impl_->pending_in = nullptr;
    target->status = libusb_status;
    target->actual_length = 0;
  }
  OnLibusbBulkInComplete(target);
  return true;
}

}  // namespace testing

}  // namespace openpico::base
