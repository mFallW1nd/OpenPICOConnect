#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace openpico::protocol {

// Exact upstream UsbFaultTelemetry constants (WP-3 §5.4, 0x10004d6bc..0x100050048).
inline constexpr int32_t kUsbFaultSchemaVersion = 1;
inline constexpr int64_t kUsbFaultDedupeWindowMs = 10000;  // Suppress while elapsed < 10001 ms
inline constexpr size_t kUsbFaultIdLength = 24U;           // 24-char trace_id & fault_id
inline constexpr int32_t kUsbSessionOfflineSubcode = 0x46C;  // 1132

enum class UsbFaultLayer : uint32_t {
  kSystem = 0,
  kTransport = 1,
  kRpc = 2,
  kSession = 3,
  kMedia = 4,
  kApplication = 5,
};

enum class UsbFaultPhase : uint32_t {
  kDiscovery = 0,
  kHandshake = 1,
  kStreaming = 2,
  kTeardown = 3,
};

[[nodiscard]] std::string_view ToString(UsbFaultLayer layer) noexcept;
[[nodiscard]] std::string_view ToString(UsbFaultPhase phase) noexcept;

// Maps transport code 0x46c (1132) -> "usb_session_offline", else "usb_transport_error".
[[nodiscard]] std::string_view ClassifyUsbTransportFaultCode(int32_t transport_code) noexcept;

struct UsbFaultDescriptor {
  UsbFaultLayer root_layer = UsbFaultLayer::kTransport;
  UsbFaultPhase phase = UsbFaultPhase::kDiscovery;
  std::string correlation_scope = "local_only";  // "local_only" | "cross_side"
  std::string fault_code;
  std::string normalized_code;
  std::string native_domain;
  int32_t native_code = 0;
  std::string operation;
  std::string stop_origin;
  std::string stream_content;
  int64_t elapsed_ms = 0;
  int64_t no_data_ms = 0;
};

// All 25 exact schema keys verified in UsbFaultTelemetry::Serialize (0x10004e704).
struct UsbFaultEventRecord {
  int32_t schema_version = kUsbFaultSchemaVersion;
  std::string action;             // "fault_detected" | "stream_outcome"
  std::string report_side;        // "pc" | "hmd"
  std::string trace_id;           // 24-char
  std::string fault_id;           // 24-char
  std::string correlation_scope;  // "local_only" | "cross_side"
  UsbFaultLayer root_layer = UsbFaultLayer::kTransport;
  UsbFaultPhase phase = UsbFaultPhase::kDiscovery;
  std::string fault_code;
  std::string normalized_code;
  std::string native_domain;
  int32_t native_code = 0;
  std::string operation;
  std::string stop_origin;
  std::string stream_content;
  std::string kernel_evidence;
  std::string gadget_evidence;
  std::string driver_evidence;
  std::string outcome;
  int64_t elapsed_ms = 0;
  int64_t no_data_ms = 0;
  int64_t transport_last_success_age_ms = -1;
  int64_t rpc_last_success_age_ms = -1;
  int64_t session_last_success_age_ms = -1;
  int64_t media_last_success_age_ms = -1;
};

// Per-USB-connection structured fault & outcome telemetry builder with 10s dedupe window.
class UsbFaultTelemetry {
 public:
  using EmitCallback = std::function<void(const std::string& json_payload)>;

  explicit UsbFaultTelemetry(std::string report_side = "pc", EmitCallback emit_cb = {},
                             std::string trace_id = {});

  [[nodiscard]] static std::string SerializeEventJson(const UsbFaultEventRecord& event);

  void RecordLayerSuccess(UsbFaultLayer layer, int64_t now_ms);

  // Emits a "fault_detected" event unless suppressed by the 10,000 ms unresolved-fault window.
  // Returns true if emitted, false if deduplicated/suppressed.
  bool ReportFault(const UsbFaultDescriptor& fault, int64_t now_ms);

  // Emits a "stream_outcome" event for the active fault (or standalone) and clears the active
  // fault dedupe window. Returns true if emitted.
  bool ReportStreamOutcome(std::string_view outcome, int64_t elapsed_ms, int64_t no_data_ms,
                           int64_t now_ms, std::string_view stop_origin = {},
                           std::string_view stream_content = {});

  [[nodiscard]] std::string TraceId() const;
  [[nodiscard]] std::string ReportSide() const;
  [[nodiscard]] bool HasActiveFault() const;

 private:
  [[nodiscard]] int64_t ComputeSuccessAgeMsLocked(UsbFaultLayer layer, int64_t now_ms) const;

  mutable std::mutex mutex_;
  std::string report_side_;
  std::string trace_id_;
  EmitCallback emit_cb_;

  // Indices 0..5 correspond to UsbFaultLayer::kSystem..kApplication; -1 means never recorded.
  std::array<int64_t, 6> last_success_ms_{-1, -1, -1, -1, -1, -1};

  bool has_active_fault_ = false;
  int64_t active_fault_ts_ms_ = 0;
  std::string active_fault_id_;
  UsbFaultDescriptor active_fault_{};
};

}  // namespace openpico::protocol
