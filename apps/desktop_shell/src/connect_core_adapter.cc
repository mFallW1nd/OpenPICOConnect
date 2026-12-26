#include "openpico/shell/connect_core_adapter.h"

#include <algorithm>
#include <atomic>

#include "openpico/capture/core_handler.h"

namespace openpico::shell {

namespace {

std::atomic<IConnectCoreCallbacks*> g_active_callbacks{nullptr};
std::atomic<bool> g_clipboard_sync_enabled{false};

}  // namespace

RealConnectCoreAdapter::~RealConnectCoreAdapter() {
  if (initialized_) {
    (void)Finalize();
  }
}

void RealConnectCoreAdapter::OnConnectTrampoline(int32_t err, const char* client_id) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnConnectToService(err, client_id != nullptr ? client_id : "");
  }
}

void RealConnectCoreAdapter::OnDisconnectTrampoline(int32_t err) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnDisconnectFromService(err);
  }
}

void RealConnectCoreAdapter::OnReceiveJsonTrampoline(const char* type, const char* json) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnReceiveJsonEvent(type != nullptr ? type : "", json != nullptr ? json : "");
  }
}

void RealConnectCoreAdapter::OnVirtualDisplayAddedTrampoline(uint64_t internal_id,
                                                             uint64_t display_id) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnVirtualDisplayAdded(internal_id, display_id);
  }
}

void RealConnectCoreAdapter::OnVirtualDisplayRemovedTrampoline(bool ok, uint64_t display_id) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnVirtualDisplayRemoved(ok, display_id);
  }
}

void RealConnectCoreAdapter::OnCaptureSizeChangeTrampoline(double width, double height,
                                                           uint64_t object_id) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnCaptureSourceSizeChange(width, height, object_id);
  }
}

void RealConnectCoreAdapter::OnCaptureErrorStoppedTrampoline(uint64_t object_id) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnCaptureErrorStopped(object_id);
  }
}

void RealConnectCoreAdapter::OnGpuUtilTrampoline(const GPUUtilization* util) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr && util != nullptr) {
    cb->OnUpdateGpuUtilization(*util);
  }
}

void RealConnectCoreAdapter::OnClipboardTrampoline(const char* mime, const char* tag,
                                                   const uint8_t* data, size_t len) {
  if (!g_clipboard_sync_enabled.load(std::memory_order_acquire)) {
    return;
  }
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnUpdateClipboard(mime != nullptr ? mime : "", tag != nullptr ? tag : "", data, len);
  }
}

void RealConnectCoreAdapter::OnUserActivityTrampoline(const char* s0, const char* s1,
                                                      uint64_t u2, int64_t i3) {
  auto* cb = g_active_callbacks.load(std::memory_order_acquire);
  if (cb != nullptr) {
    cb->OnPcUserActivityChanged(s0 != nullptr ? s0 : "", s1 != nullptr ? s1 : "", u2, i3);
  }
}

int32_t RealConnectCoreAdapter::Initialize(IConnectCoreCallbacks* callbacks,
                                           std::string_view log_prefix) {
  g_active_callbacks.store(callbacks, std::memory_order_release);
  if (!log_prefix.empty()) {
    std::string prefix_str(log_prefix);
    ::SetLogPrefix(prefix_str.c_str());
  }
  ::SetConnectToServiceCallback(&OnConnectTrampoline);
  ::SetDisconnectFromServiceCallback(&OnDisconnectTrampoline);
  ::SetReceiveJsonEventCallback(&OnReceiveJsonTrampoline);
  ::SetVirtualDisplayAddedCallback(&OnVirtualDisplayAddedTrampoline);
  ::SetVirtualDisplayRemovedCallback(&OnVirtualDisplayRemovedTrampoline);
  ::SetCaptureSourceSizeChangeCallback(&OnCaptureSizeChangeTrampoline);
  ::SetCaptureErrorStoppedCallback(&OnCaptureErrorStoppedTrampoline);
  ::SetUpdateGPUUtilizationCallback(&OnGpuUtilTrampoline);
  ::SetUpdateClipboardCallback(&OnClipboardTrampoline);
  ::SetPcUserActivityChangedCallback(&OnUserActivityTrampoline);

  const int32_t rc = ::Initialize();
  initialized_ = (rc == 0);
  if (!initialized_) {
    IConnectCoreCallbacks* expected = callbacks;
    (void)g_active_callbacks.compare_exchange_strong(expected, nullptr,
                                                     std::memory_order_acq_rel);
  }
  return rc;
}

int32_t RealConnectCoreAdapter::Finalize() {
  g_active_callbacks.store(nullptr, std::memory_order_release);
  g_clipboard_sync_enabled.store(false, std::memory_order_release);
  if (!initialized_) {
    return 0;
  }
  initialized_ = false;
  return ::Finalize();
}

int32_t RealConnectCoreAdapter::ConnectToService() {
  return ::ConnectToService();
}

int32_t RealConnectCoreAdapter::DisconnectFromService() {
  return ::DisconnectFromService();
}

int32_t RealConnectCoreAdapter::SendJsonEvent(std::string_view event_type,
                                              std::string_view json_payload) {
  return ::SendJsonEvent(event_type.data(), event_type.size(),
                         json_payload.data(), json_payload.size());
}

std::string RealConnectCoreAdapter::GetRemoteConfigStringValue(
    std::string_view key, std::string_view default_val) const {
  std::string key_str(key);
  std::string def_str(default_val);
  std::string buf(1024, '\0');
  const size_t n = ::GetRemoteConfigStringValue(key_str.c_str(), def_str.c_str(),
                                                buf.data(), buf.size());
  if (n > 0 && n <= buf.size()) {
    buf.resize(n);
    while (!buf.empty() && buf.back() == '\0') {
      buf.pop_back();
    }
    return buf;
  }
  return def_str;
}

bool RealConnectCoreAdapter::IsRemoteConfigCodeSwitchEnabled(std::string_view key,
                                                             bool default_val) const {
  std::string key_str(key);
  return ::IsRemoteConfigCodeSwitchEnabled(key_str.c_str(), default_val);
}

bool RealConnectCoreAdapter::CheckCodecSupport(capture::CodecType codec) const {
  if (initialized_) {
    return ::CheckIfSupportSuchCodecType(static_cast<int32_t>(codec));
  }
  return capture::SystemInfo::CheckCodecSupport(codec);
}

capture::CodecSupportReport RealConnectCoreAdapter::ProbeHardwareCodecs() const {
  return capture::SystemInfo::ProbeHardwareCodecs();
}

void RealConnectCoreAdapter::RefreshCaptureObjectList() {
  ::RefreshCaptureObjectList();
}

std::vector<CaptureObject> RealConnectCoreAdapter::GetCaptureObjectList() {
  uint64_t count = capture::kMaxCaptureObjects;
  std::vector<CaptureObject> objs(static_cast<size_t>(count));
  ::GetCaptureObjectList(objs.data(), &count);
  const size_t actual = std::min<size_t>(static_cast<size_t>(count), objs.size());
  objs.resize(actual);
  return objs;
}

void RealConnectCoreAdapter::AddVirtualDisplay(uint32_t fps, uint64_t internal_id) {
  ::AddVirtualDisplay(fps, internal_id);
}

void RealConnectCoreAdapter::RemoveVirtualDisplay(uint64_t display_id) {
  ::RemoveVirtualDisplay(display_id);
}

bool RealConnectCoreAdapter::SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) {
  return ::SetResolutionForDisplay(display_id, res_index);
}

bool RealConnectCoreAdapter::SetOriginForDisplay(const std::vector<DisplayOrigin>& origins) {
  if (origins.empty()) return true;
  return ::SetOriginForDisplay(origins.data(), static_cast<uint64_t>(origins.size()));
}

bool RealConnectCoreAdapter::ArrangeDisplaysHorizontally(std::vector<DisplayOrigin>* origins) {
  if (origins == nullptr || origins->empty()) return false;
  return ::ArrangeDisplaysHorizontally(origins->data(), static_cast<uint64_t>(origins->size()));
}

bool RealConnectCoreAdapter::SetPrivacyForDisplay(uint64_t display_id, int32_t state) {
  return ::SetPrivacyForDisplay(display_id, state);
}

bool RealConnectCoreAdapter::StartCapture(uint64_t object_id, double width, double height,
                                          int32_t fps) {
  return ::StartCapture(object_id, width, height, fps);
}

void RealConnectCoreAdapter::StopCapture(uint64_t object_id) {
  ::StopCapture(object_id);
}

void RealConnectCoreAdapter::StopCaptureAll() {
  ::StopCaptureAll();
}

void RealConnectCoreAdapter::StartGpuMonitor(GPUInfo* out_info) {
  ::StartGPUMonitor(out_info);
}

void RealConnectCoreAdapter::StopGpuMonitor() {
  ::StopGPUMonitor();
}

int64_t RealConnectCoreAdapter::GetClipboardChangeCount() {
  return ::GetClipboardChangeCount();
}

void RealConnectCoreAdapter::SetClipboardSyncEnabled(bool enabled) {
  g_clipboard_sync_enabled.store(enabled, std::memory_order_release);
  capture::GlobalCoreHandler().SetClipboardSyncEnabled(enabled);
}

void RealConnectCoreAdapter::SendClipboardUpdate(std::string_view mime, std::string_view tag,
                                                 const uint8_t* data, size_t len) {
  if (!g_clipboard_sync_enabled.load(std::memory_order_acquire)) {
    return;
  }
  std::string mime_str(mime);
  std::string tag_str(tag);
  ::SendClipboardUpdate(mime_str.c_str(), tag_str.c_str(), data, len);
}

void RealConnectCoreAdapter::RequestScreenCapturePermission(bool reset) {
  ::RequestScreenCapturePermission(reset);
}

std::vector<std::string> RealConnectCoreAdapter::GetGpus() const {
  return capture::SystemInfo::GetGpus();
}

int32_t RealConnectCoreAdapter::GetSystemNetType(std::string_view ip) const {
  return capture::SystemInfo::GetSystemNetType(ip);
}

int32_t RealConnectCoreAdapter::GetSystemPowerType() const {
  return capture::SystemInfo::GetSystemPowerType();
}

}  // namespace openpico::shell
