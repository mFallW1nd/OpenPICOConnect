#include "openpico/protocol/usb_fault_telemetry.h"

#include <utility>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/protocol/discovery.h"

namespace openpico::protocol {

std::string_view ToString(UsbFaultLayer layer) noexcept {
  switch (layer) {
    case UsbFaultLayer::kSystem:
      return "system";
    case UsbFaultLayer::kTransport:
      return "transport";
    case UsbFaultLayer::kRpc:
      return "rpc";
    case UsbFaultLayer::kSession:
      return "session";
    case UsbFaultLayer::kMedia:
      return "media";
    case UsbFaultLayer::kApplication:
      return "application";
  }
  return "unknown";
}

std::string_view ToString(UsbFaultPhase phase) noexcept {
  switch (phase) {
    case UsbFaultPhase::kDiscovery:
      return "discovery";
    case UsbFaultPhase::kHandshake:
      return "handshake";
    case UsbFaultPhase::kStreaming:
      return "streaming";
    case UsbFaultPhase::kTeardown:
      return "teardown";
  }
  return "discovery";
}

std::string_view ClassifyUsbTransportFaultCode(int32_t transport_code) noexcept {
  if (transport_code == kUsbSessionOfflineSubcode) {
    return "usb_session_offline";
  }
  return "usb_transport_error";
}

UsbFaultTelemetry::UsbFaultTelemetry(std::string report_side, EmitCallback emit_cb,
                                     std::string trace_id)
    : report_side_(report_side.empty() ? "pc" : std::move(report_side)),
      trace_id_(trace_id.empty() ? GenerateRandomAlnum(kUsbFaultIdLength) : std::move(trace_id)),
      emit_cb_(std::move(emit_cb)) {}

std::string UsbFaultTelemetry::SerializeEventJson(const UsbFaultEventRecord& event) {
  nlohmann::json j{
      {"schema_version", event.schema_version},
      {"action", event.action},
      {"report_side", event.report_side},
      {"trace_id", event.trace_id},
      {"fault_id", event.fault_id},
      {"correlation_scope", event.correlation_scope},
      {"root_layer", ToString(event.root_layer)},
      {"phase", ToString(event.phase)},
      {"fault_code", event.fault_code},
      {"normalized_code", event.normalized_code},
      {"native_domain", event.native_domain},
      {"native_code", event.native_code},
      {"operation", event.operation},
      {"stop_origin", event.stop_origin},
      {"stream_content", event.stream_content},
      {"kernel_evidence", event.kernel_evidence},
      {"gadget_evidence", event.gadget_evidence},
      {"driver_evidence", event.driver_evidence},
      {"outcome", event.outcome},
      {"elapsed_ms", event.elapsed_ms},
      {"no_data_ms", event.no_data_ms},
      {"transport_last_success_age_ms", event.transport_last_success_age_ms},
      {"rpc_last_success_age_ms", event.rpc_last_success_age_ms},
      {"session_last_success_age_ms", event.session_last_success_age_ms},
      {"media_last_success_age_ms", event.media_last_success_age_ms},
  };
  return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void UsbFaultTelemetry::RecordLayerSuccess(UsbFaultLayer layer, int64_t now_ms) {
  const auto index = static_cast<size_t>(layer);
  if (index >= last_success_ms_.size()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  last_success_ms_[index] = now_ms;
}

bool UsbFaultTelemetry::ReportFault(const UsbFaultDescriptor& fault, int64_t now_ms) {
  std::string payload;
  EmitCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Upstream dedupe: suppress while elapsed < 10001 ms (i.e. <= 10000 ms) with active fault.
    if (has_active_fault_ && (now_ms - active_fault_ts_ms_) <= kUsbFaultDedupeWindowMs) {
      return false;
    }

    has_active_fault_ = true;
    active_fault_ts_ms_ = now_ms;
    active_fault_id_ = GenerateRandomAlnum(kUsbFaultIdLength);
    active_fault_ = fault;

    UsbFaultEventRecord rec{};
    rec.schema_version = kUsbFaultSchemaVersion;
    rec.action = "fault_detected";
    rec.report_side = report_side_;
    rec.trace_id = trace_id_;
    rec.fault_id = active_fault_id_;
    rec.correlation_scope =
        fault.correlation_scope.empty() ? "local_only" : fault.correlation_scope;
    rec.root_layer = fault.root_layer;
    rec.phase = fault.phase;
    rec.fault_code = fault.fault_code;
    rec.normalized_code = fault.normalized_code;
    rec.native_domain = fault.native_domain;
    rec.native_code = fault.native_code;
    rec.operation = fault.operation;
    rec.stop_origin = fault.stop_origin;
    rec.stream_content = fault.stream_content;
    rec.elapsed_ms = fault.elapsed_ms;
    rec.no_data_ms = fault.no_data_ms;
    rec.transport_last_success_age_ms =
        ComputeSuccessAgeMsLocked(UsbFaultLayer::kTransport, now_ms);
    rec.rpc_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kRpc, now_ms);
    rec.session_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kSession, now_ms);
    rec.media_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kMedia, now_ms);

    payload = SerializeEventJson(rec);
    cb = emit_cb_;
  }

  OPENPICO_LOG_WARN("[usb-fault-tea] {}", payload);
  if (cb != nullptr) {
    cb(payload);
  }
  return true;
}

bool UsbFaultTelemetry::ReportStreamOutcome(std::string_view outcome, int64_t elapsed_ms,
                                            int64_t no_data_ms, int64_t now_ms,
                                            std::string_view stop_origin,
                                            std::string_view stream_content) {
  std::string payload;
  EmitCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);

    UsbFaultEventRecord rec{};
    rec.schema_version = kUsbFaultSchemaVersion;
    rec.action = "stream_outcome";
    rec.report_side = report_side_;
    rec.trace_id = trace_id_;
    rec.fault_id =
        has_active_fault_ ? active_fault_id_ : GenerateRandomAlnum(kUsbFaultIdLength);
    rec.correlation_scope = has_active_fault_ && !active_fault_.correlation_scope.empty()
                                ? active_fault_.correlation_scope
                                : "local_only";
    rec.root_layer = has_active_fault_ ? active_fault_.root_layer : UsbFaultLayer::kSession;
    rec.phase = has_active_fault_ ? active_fault_.phase : UsbFaultPhase::kStreaming;
    rec.fault_code = has_active_fault_ ? active_fault_.fault_code : "";
    rec.normalized_code = has_active_fault_ ? active_fault_.normalized_code : "";
    rec.native_domain = has_active_fault_ ? active_fault_.native_domain : "";
    rec.native_code = has_active_fault_ ? active_fault_.native_code : 0;
    rec.operation = has_active_fault_ ? active_fault_.operation : "";
    rec.stop_origin = !stop_origin.empty()
                          ? std::string(stop_origin)
                          : (has_active_fault_ ? active_fault_.stop_origin : "");
    rec.stream_content = !stream_content.empty()
                             ? std::string(stream_content)
                             : (has_active_fault_ ? active_fault_.stream_content : "");
    rec.outcome = std::string(outcome);
    rec.elapsed_ms = elapsed_ms;
    rec.no_data_ms = no_data_ms;
    rec.transport_last_success_age_ms =
        ComputeSuccessAgeMsLocked(UsbFaultLayer::kTransport, now_ms);
    rec.rpc_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kRpc, now_ms);
    rec.session_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kSession, now_ms);
    rec.media_last_success_age_ms = ComputeSuccessAgeMsLocked(UsbFaultLayer::kMedia, now_ms);

    has_active_fault_ = false;
    active_fault_ts_ms_ = 0;
    active_fault_id_.clear();
    active_fault_ = UsbFaultDescriptor{};

    payload = SerializeEventJson(rec);
    cb = emit_cb_;
  }

  OPENPICO_LOG_INFO("[usb-fault-tea] {}", payload);
  if (cb != nullptr) {
    cb(payload);
  }
  return true;
}

std::string UsbFaultTelemetry::TraceId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return trace_id_;
}

std::string UsbFaultTelemetry::ReportSide() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return report_side_;
}

bool UsbFaultTelemetry::HasActiveFault() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return has_active_fault_;
}

int64_t UsbFaultTelemetry::ComputeSuccessAgeMsLocked(UsbFaultLayer layer, int64_t now_ms) const {
  const auto index = static_cast<size_t>(layer);
  if (index >= last_success_ms_.size() || last_success_ms_[index] < 0) {
    return -1;
  }
  const int64_t age = now_ms - last_success_ms_[index];
  return (age < 0) ? 0 : age;
}

}  // namespace openpico::protocol
