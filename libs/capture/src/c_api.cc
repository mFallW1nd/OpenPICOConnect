#include "openpico/capture/core_handler.h"
#include "openpico/capture/pico_connect_core_c_api.h"

extern "C" {

// -----------------------------------------------------------------------------
// 1. Callback Registration (10 Exports)
// -----------------------------------------------------------------------------

void SetConnectToServiceCallback(ConnectToServiceCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetConnectToServiceCallback(cb);
}

void SetDisconnectFromServiceCallback(DisconnectFromServiceCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetDisconnectFromServiceCallback(cb);
}

void SetReceiveJsonEventCallback(ReceiveJsonEventCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetReceiveJsonEventCallback(cb);
}

void SetVirtualDisplayAddedCallback(VirtualDisplayAddedCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetVirtualDisplayAddedCallback(cb);
}

void SetVirtualDisplayRemovedCallback(VirtualDisplayRemovedCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetVirtualDisplayRemovedCallback(cb);
}

void SetCaptureSourceSizeChangeCallback(CaptureSourceSizeChangeCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetCaptureSourceSizeChangeCallback(cb);
}

void SetCaptureErrorStoppedCallback(CaptureErrorStoppedCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetCaptureErrorStoppedCallback(cb);
}

void SetUpdateGPUUtilizationCallback(UpdateGPUUtilizationCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetUpdateGPUUtilizationCallback(cb);
}

void SetUpdateClipboardCallback(UpdateClipboardCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetUpdateClipboardCallback(cb);
}

void SetPcUserActivityChangedCallback(PcUserActivityChangedCallbackFn cb) {
  openpico::capture::GlobalCoreHandler().SetPcUserActivityChangedCallback(cb);
}

// -----------------------------------------------------------------------------
// 2. Lifecycle, Logging & Permissions (7 Exports)
// -----------------------------------------------------------------------------

void NotifyPcUserActivityChanged(const char* s0, const char* s1, uint64_t u2, int64_t i3) {
  openpico::capture::GlobalCoreHandler().NotifyPcUserActivityChanged(s0, s1, u2, i3);
}

void SetLogPrefix(const char* log_path) {
  openpico::capture::GlobalCoreHandler().SetLogPrefix(log_path);
}

void SetLogLevel(int32_t level) {
  openpico::capture::GlobalCoreHandler().SetLogLevel(level);
}

void RequestScreenCapturePermission(bool reset) {
  openpico::capture::GlobalCoreHandler().RequestScreenCapturePermission(reset);
}

int32_t Initialize(void) {
  return openpico::capture::GlobalCoreHandler().Initialize();
}

int32_t Finalize(void) {
  return openpico::capture::GlobalCoreHandler().Finalize();
}

const char* GetClientId(void) {
  return openpico::capture::GlobalCoreHandler().GetClientId();
}

// -----------------------------------------------------------------------------
// 3. Service Connection & JSON IPC (3 Exports)
// -----------------------------------------------------------------------------

int32_t ConnectToService(void) {
  return openpico::capture::GlobalCoreHandler().ConnectToService();
}

int32_t DisconnectFromService(void) {
  return openpico::capture::GlobalCoreHandler().DisconnectFromService();
}

int32_t SendJsonEvent(const char* type, size_t type_len, const char* json, size_t json_len) {
  return openpico::capture::GlobalCoreHandler().SendJsonEvent(type, type_len, json, json_len);
}

// -----------------------------------------------------------------------------
// 4. Remote Config (6 Exports)
// -----------------------------------------------------------------------------

int32_t GetRemoteConfigIntValue(const char* key, int32_t default_val) {
  return openpico::capture::GlobalCoreHandler().GetRemoteConfigIntValue(key, default_val);
}

int64_t GetRemoteConfigInt64Value(const char* key, int64_t default_val) {
  return openpico::capture::GlobalCoreHandler().GetRemoteConfigInt64Value(key, default_val);
}

float GetRemoteConfigFloatValue(const char* key, float default_val) {
  return openpico::capture::GlobalCoreHandler().GetRemoteConfigFloatValue(key, default_val);
}

double GetRemoteConfigDoubleValue(const char* key, double default_val) {
  return openpico::capture::GlobalCoreHandler().GetRemoteConfigDoubleValue(key, default_val);
}

size_t GetRemoteConfigStringValue(const char* key, const char* default_val, char* out_buf,
                                  size_t out_buf_size) {
  return openpico::capture::GlobalCoreHandler().GetRemoteConfigStringValue(key, default_val,
                                                                           out_buf, out_buf_size);
}

bool IsRemoteConfigCodeSwitchEnabled(const char* key, bool default_val) {
  return openpico::capture::GlobalCoreHandler().IsRemoteConfigCodeSwitchEnabled(key, default_val);
}

// -----------------------------------------------------------------------------
// 5. Capture, Virtual Display & Display Layout (11 Exports)
// -----------------------------------------------------------------------------

void RefreshCaptureObjectList(void) {
  openpico::capture::GlobalCoreHandler().RefreshCaptureObjectList();
}

void GetCaptureObjectList(CaptureObject* out_arr, uint64_t* in_out_count) {
  openpico::capture::GlobalCoreHandler().GetCaptureObjectList(out_arr, in_out_count);
}

void AddVirtualDisplay(uint32_t fps, uint64_t internal_id) {
  openpico::capture::GlobalCoreHandler().AddVirtualDisplay(fps, internal_id);
}

void RemoveVirtualDisplay(uint64_t display_id) {
  openpico::capture::GlobalCoreHandler().RemoveVirtualDisplay(display_id);
}

bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) {
  return openpico::capture::GlobalCoreHandler().SetResolutionForDisplay(display_id, res_index);
}

bool SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count) {
  return openpico::capture::GlobalCoreHandler().SetOriginForDisplay(origins, count);
}

bool ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count) {
  return openpico::capture::GlobalCoreHandler().ArrangeDisplaysHorizontally(origins, count);
}

bool SetPrivacyForDisplay(uint64_t display_id, int32_t state) {
  return openpico::capture::GlobalCoreHandler().SetPrivacyForDisplay(display_id, state);
}

bool StartCapture(uint64_t object_id, double width, double height, int32_t fps) {
  return openpico::capture::GlobalCoreHandler().StartCapture(object_id, width, height, fps);
}

void StopCapture(uint64_t object_id) {
  openpico::capture::GlobalCoreHandler().StopCapture(object_id);
}

void StopCaptureAll(void) {
  openpico::capture::GlobalCoreHandler().StopCaptureAll();
}

// -----------------------------------------------------------------------------
// 6. GPU Monitor, SteamVR Check, Codec & Clipboard (7 Exports)
// -----------------------------------------------------------------------------

void StartGPUMonitor(GPUInfo* out_info) {
  openpico::capture::GlobalCoreHandler().StartGPUMonitor(out_info);
}

void StopGPUMonitor(void) {
  openpico::capture::GlobalCoreHandler().StopGPUMonitor();
}

int32_t StartSteamVRAppCheck(void) {
  return openpico::capture::GlobalCoreHandler().StartSteamVRAppCheck();
}

void StopSteamVRAppCheck(void) {
  openpico::capture::GlobalCoreHandler().StopSteamVRAppCheck();
}

bool CheckIfSupportSuchCodecType(int32_t codec_type) {
  return openpico::capture::GlobalCoreHandler().CheckIfSupportSuchCodecType(codec_type);
}

int64_t GetClipboardChangeCount(void) {
  return openpico::capture::GlobalCoreHandler().GetClipboardChangeCount();
}

void SendClipboardUpdate(const char* mime, const char* tag, const uint8_t* data, size_t len) {
  openpico::capture::GlobalCoreHandler().SendClipboardUpdate(mime, tag, data, len);
}

}  // extern "C"
