#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define OPENPICO_CAPTURE_API __attribute__((visibility("default")))
#else
#define OPENPICO_CAPTURE_API
#endif

// -----------------------------------------------------------------------------
// Byte-exact C ABI structs verified in WP-7 §8.3
// -----------------------------------------------------------------------------

// Stride = 0x20 (32 bytes)
typedef struct Resolution {
  double width;
  double height;
  bool preferred;
  double scale;
} Resolution;

// Size = 0xB30 (2864 bytes)
typedef struct CaptureObject {
  int32_t type;  // 1 = physical, 2 = virtual, 4 = PICO physical
  bool primaryDisplay;
  bool dead;
  uint64_t id;  // raw_did | (type << 48)
  double coordX;
  double coordY;
  uint64_t currentResolutionIndex;
  Resolution supportedResolutions[64];
  char name[768];
  uint32_t rotateDeg;
  uint32_t refreshRate;
} CaptureObject;

// Size = 0x28 (40 bytes)
typedef struct DisplayOrigin {
  uint64_t id;
  double x;
  double y;
  double width;
  double height;
} DisplayOrigin;

// Size = 0x18 (24 bytes)
typedef struct GPUUtilization {
  double percent3d;
  double percentEncode;
  double percentMemory;
} GPUUtilization;

// Size = 0x220 (544 bytes), offsetof(GPUInfo, name) == 1
typedef struct GPUInfo {
  uint8_t valid;
  char name[512];
  GPUUtilization utilization;
} GPUInfo;

#ifdef __cplusplus
static_assert(sizeof(Resolution) == 0x20, "Resolution must be 32 bytes");
static_assert(sizeof(CaptureObject) == 0xB30, "CaptureObject must be 2864 bytes");
static_assert(offsetof(CaptureObject, supportedResolutions) == 0x28);
static_assert(offsetof(CaptureObject, name) == 0x828);
static_assert(offsetof(CaptureObject, rotateDeg) == 0xB28);
static_assert(offsetof(CaptureObject, refreshRate) == 0xB2C);
static_assert(sizeof(DisplayOrigin) == 0x28, "DisplayOrigin must be 40 bytes");
static_assert(sizeof(GPUUtilization) == 0x18, "GPUUtilization must be 24 bytes");
static_assert(sizeof(GPUInfo) == 0x220, "GPUInfo must be 544 bytes");
static_assert(offsetof(GPUInfo, name) == 1);
static_assert(offsetof(GPUInfo, utilization) == 0x208);
#endif

// -----------------------------------------------------------------------------
// Callback typedefs (WP-7 §2.1 — 10 callbacks, 7 enforced non-null in Initialize)
// -----------------------------------------------------------------------------

typedef void (*ConnectToServiceCallbackFn)(int32_t err, const char* client_id);
typedef void (*DisconnectFromServiceCallbackFn)(int32_t err);
typedef void (*ReceiveJsonEventCallbackFn)(const char* type, const char* json);
typedef void (*VirtualDisplayAddedCallbackFn)(uint64_t internal_id, uint64_t display_id);
typedef void (*VirtualDisplayRemovedCallbackFn)(bool ok, uint64_t display_id);
typedef void (*CaptureSourceSizeChangeCallbackFn)(double width, double height, uint64_t object_id);
typedef void (*CaptureErrorStoppedCallbackFn)(uint64_t object_id);
typedef void (*UpdateGPUUtilizationCallbackFn)(const GPUUtilization* util);
typedef void (*UpdateClipboardCallbackFn)(const char* mime, const char* tag, const uint8_t* data,
                                          size_t len);
typedef void (*PcUserActivityChangedCallbackFn)(const char* s0, const char* s1, uint64_t u2,
                                                int64_t i3);

// -----------------------------------------------------------------------------
// 1. Callback Registration (10 Exports)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API void SetConnectToServiceCallback(ConnectToServiceCallbackFn cb);
OPENPICO_CAPTURE_API void SetDisconnectFromServiceCallback(DisconnectFromServiceCallbackFn cb);
OPENPICO_CAPTURE_API void SetReceiveJsonEventCallback(ReceiveJsonEventCallbackFn cb);
OPENPICO_CAPTURE_API void SetVirtualDisplayAddedCallback(VirtualDisplayAddedCallbackFn cb);
OPENPICO_CAPTURE_API void SetVirtualDisplayRemovedCallback(VirtualDisplayRemovedCallbackFn cb);
OPENPICO_CAPTURE_API void SetCaptureSourceSizeChangeCallback(CaptureSourceSizeChangeCallbackFn cb);
OPENPICO_CAPTURE_API void SetCaptureErrorStoppedCallback(CaptureErrorStoppedCallbackFn cb);
OPENPICO_CAPTURE_API void SetUpdateGPUUtilizationCallback(UpdateGPUUtilizationCallbackFn cb);
OPENPICO_CAPTURE_API void SetUpdateClipboardCallback(UpdateClipboardCallbackFn cb);
OPENPICO_CAPTURE_API void SetPcUserActivityChangedCallback(PcUserActivityChangedCallbackFn cb);

// -----------------------------------------------------------------------------
// 2. Lifecycle, Logging & Permissions (7 Exports)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API void NotifyPcUserActivityChanged(const char* s0, const char* s1, uint64_t u2,
                                                      int64_t i3);
OPENPICO_CAPTURE_API void SetLogPrefix(const char* log_path);
OPENPICO_CAPTURE_API void SetLogLevel(int32_t level);
OPENPICO_CAPTURE_API void RequestScreenCapturePermission(bool reset);
OPENPICO_CAPTURE_API int32_t Initialize(void);
OPENPICO_CAPTURE_API int32_t Finalize(void);
OPENPICO_CAPTURE_API const char* GetClientId(void);

// -----------------------------------------------------------------------------
// 3. Service Connection & JSON IPC (3 Exports)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API int32_t ConnectToService(void);
OPENPICO_CAPTURE_API int32_t DisconnectFromService(void);
OPENPICO_CAPTURE_API int32_t SendJsonEvent(const char* type, size_t type_len, const char* json,
                                           size_t json_len);

// -----------------------------------------------------------------------------
// 4. Remote Config (6 Exports, '|'-delimited path, empty segment rejected)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API int32_t GetRemoteConfigIntValue(const char* key, int32_t default_val);
OPENPICO_CAPTURE_API int64_t GetRemoteConfigInt64Value(const char* key, int64_t default_val);
OPENPICO_CAPTURE_API float GetRemoteConfigFloatValue(const char* key, float default_val);
OPENPICO_CAPTURE_API double GetRemoteConfigDoubleValue(const char* key, double default_val);
OPENPICO_CAPTURE_API size_t GetRemoteConfigStringValue(const char* key, const char* default_val,
                                                       char* out_buf, size_t out_buf_size);
OPENPICO_CAPTURE_API bool IsRemoteConfigCodeSwitchEnabled(const char* key, bool default_val);

// -----------------------------------------------------------------------------
// 5. Capture, Virtual Display & Display Layout (11 Exports)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API void RefreshCaptureObjectList(void);
OPENPICO_CAPTURE_API void GetCaptureObjectList(CaptureObject* out_arr, uint64_t* in_out_count);
OPENPICO_CAPTURE_API void AddVirtualDisplay(uint32_t fps, uint64_t internal_id);
OPENPICO_CAPTURE_API void RemoveVirtualDisplay(uint64_t display_id);
OPENPICO_CAPTURE_API bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index);
OPENPICO_CAPTURE_API bool SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count);
OPENPICO_CAPTURE_API bool ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count);
OPENPICO_CAPTURE_API bool SetPrivacyForDisplay(uint64_t display_id, int32_t state);
OPENPICO_CAPTURE_API bool StartCapture(uint64_t object_id, double width, double height,
                                       int32_t fps);
OPENPICO_CAPTURE_API void StopCapture(uint64_t object_id);
OPENPICO_CAPTURE_API void StopCaptureAll(void);

// -----------------------------------------------------------------------------
// 6. GPU Monitor, SteamVR Check, Codec & Clipboard (7 Exports)
// -----------------------------------------------------------------------------

OPENPICO_CAPTURE_API void StartGPUMonitor(GPUInfo* out_info);
OPENPICO_CAPTURE_API void StopGPUMonitor(void);
OPENPICO_CAPTURE_API int32_t StartSteamVRAppCheck(void);
OPENPICO_CAPTURE_API void StopSteamVRAppCheck(void);
OPENPICO_CAPTURE_API bool CheckIfSupportSuchCodecType(int32_t codec_type);
OPENPICO_CAPTURE_API int64_t GetClipboardChangeCount(void);
OPENPICO_CAPTURE_API void SendClipboardUpdate(const char* mime, const char* tag,
                                              const uint8_t* data, size_t len);

#ifdef __cplusplus
}  // extern "C"
#endif
