#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/capture/pico_connect_core_c_api.h"
#include "openpico/capture/system_info.h"

namespace openpico::shell {

// Observer interface mirroring the 10 ConnSDK callbacks (WP-7 §2.1 / WP-8 §5.3).
class IConnectCoreCallbacks {
 public:
  virtual ~IConnectCoreCallbacks() = default;

  virtual void OnConnectToService(int32_t err, std::string_view client_id) = 0;
  virtual void OnDisconnectFromService(int32_t err) = 0;
  virtual void OnReceiveJsonEvent(std::string_view event_type,
                                  std::string_view json_payload) = 0;
  virtual void OnVirtualDisplayAdded(uint64_t internal_id, uint64_t display_id) = 0;
  virtual void OnVirtualDisplayRemoved(bool ok, uint64_t display_id) = 0;
  virtual void OnCaptureSourceSizeChange(double width, double height, uint64_t object_id) = 0;
  virtual void OnCaptureErrorStopped(uint64_t object_id) = 0;
  virtual void OnUpdateGpuUtilization(const GPUUtilization& util) = 0;
  virtual void OnUpdateClipboard(std::string_view mime, std::string_view tag,
                                 const uint8_t* data, size_t len) = 0;
  virtual void OnPcUserActivityChanged(std::string_view s0, std::string_view s1,
                                       uint64_t u2, int64_t i3) = 0;
};

// Injectable C++ adapter over libopenpico_connect_core's 44 C ABI exports + SystemInfo.
class IConnectCoreAdapter {
 public:
  virtual ~IConnectCoreAdapter() = default;

  virtual int32_t Initialize(IConnectCoreCallbacks* callbacks,
                             std::string_view log_prefix) = 0;
  virtual int32_t Finalize() = 0;
  virtual int32_t ConnectToService() = 0;
  virtual int32_t DisconnectFromService() = 0;
  virtual int32_t SendJsonEvent(std::string_view event_type,
                                std::string_view json_payload) = 0;

  [[nodiscard]] virtual std::string GetRemoteConfigStringValue(
      std::string_view key, std::string_view default_val) const = 0;
  [[nodiscard]] virtual bool IsRemoteConfigCodeSwitchEnabled(
      std::string_view key, bool default_val) const = 0;

  [[nodiscard]] virtual bool CheckCodecSupport(capture::CodecType codec) const = 0;
  [[nodiscard]] virtual capture::CodecSupportReport ProbeHardwareCodecs() const = 0;

  virtual void RefreshCaptureObjectList() = 0;
  [[nodiscard]] virtual std::vector<CaptureObject> GetCaptureObjectList() = 0;
  virtual void AddVirtualDisplay(uint32_t fps, uint64_t internal_id) = 0;
  virtual void RemoveVirtualDisplay(uint64_t display_id) = 0;
  virtual bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) = 0;
  virtual bool SetOriginForDisplay(const std::vector<DisplayOrigin>& origins) = 0;
  virtual bool ArrangeDisplaysHorizontally(std::vector<DisplayOrigin>* origins) = 0;
  virtual bool SetPrivacyForDisplay(uint64_t display_id, int32_t state) = 0;
  virtual bool StartCapture(uint64_t object_id, double width, double height, int32_t fps) = 0;
  virtual void StopCapture(uint64_t object_id) = 0;
  virtual void StopCaptureAll() = 0;

  virtual void StartGpuMonitor(GPUInfo* out_info) = 0;
  virtual void StopGpuMonitor() = 0;
  [[nodiscard]] virtual int64_t GetClipboardChangeCount() = 0;
  virtual void SetClipboardSyncEnabled(bool enabled) = 0;
  virtual void SendClipboardUpdate(std::string_view mime, std::string_view tag,
                                   const uint8_t* data, size_t len) = 0;
  virtual void RequestScreenCapturePermission(bool reset) = 0;

  [[nodiscard]] virtual std::vector<std::string> GetGpus() const = 0;
  [[nodiscard]] virtual int32_t GetSystemNetType(std::string_view ip) const = 0;
  [[nodiscard]] virtual int32_t GetSystemPowerType() const = 0;
};

// Production adapter directly binding libopenpico_connect_core's C ABI and SystemInfo.
class RealConnectCoreAdapter final : public IConnectCoreAdapter {
 public:
  RealConnectCoreAdapter() = default;
  ~RealConnectCoreAdapter() override;

  int32_t Initialize(IConnectCoreCallbacks* callbacks,
                     std::string_view log_prefix) override;
  int32_t Finalize() override;
  int32_t ConnectToService() override;
  int32_t DisconnectFromService() override;
  int32_t SendJsonEvent(std::string_view event_type,
                        std::string_view json_payload) override;

  [[nodiscard]] std::string GetRemoteConfigStringValue(
      std::string_view key, std::string_view default_val) const override;
  [[nodiscard]] bool IsRemoteConfigCodeSwitchEnabled(
      std::string_view key, bool default_val) const override;

  [[nodiscard]] bool CheckCodecSupport(capture::CodecType codec) const override;
  [[nodiscard]] capture::CodecSupportReport ProbeHardwareCodecs() const override;

  void RefreshCaptureObjectList() override;
  [[nodiscard]] std::vector<CaptureObject> GetCaptureObjectList() override;
  void AddVirtualDisplay(uint32_t fps, uint64_t internal_id) override;
  void RemoveVirtualDisplay(uint64_t display_id) override;
  bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index) override;
  bool SetOriginForDisplay(const std::vector<DisplayOrigin>& origins) override;
  bool ArrangeDisplaysHorizontally(std::vector<DisplayOrigin>* origins) override;
  bool SetPrivacyForDisplay(uint64_t display_id, int32_t state) override;
  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps) override;
  void StopCapture(uint64_t object_id) override;
  void StopCaptureAll() override;

  void StartGpuMonitor(GPUInfo* out_info) override;
  void StopGpuMonitor() override;
  [[nodiscard]] int64_t GetClipboardChangeCount() override;
  void SetClipboardSyncEnabled(bool enabled) override;
  void SendClipboardUpdate(std::string_view mime, std::string_view tag,
                           const uint8_t* data, size_t len) override;
  void RequestScreenCapturePermission(bool reset) override;

  [[nodiscard]] std::vector<std::string> GetGpus() const override;
  [[nodiscard]] int32_t GetSystemNetType(std::string_view ip) const override;
  [[nodiscard]] int32_t GetSystemPowerType() const override;

 private:
  static void OnConnectTrampoline(int32_t err, const char* client_id);
  static void OnDisconnectTrampoline(int32_t err);
  static void OnReceiveJsonTrampoline(const char* type, const char* json);
  static void OnVirtualDisplayAddedTrampoline(uint64_t internal_id, uint64_t display_id);
  static void OnVirtualDisplayRemovedTrampoline(bool ok, uint64_t display_id);
  static void OnCaptureSizeChangeTrampoline(double width, double height, uint64_t object_id);
  static void OnCaptureErrorStoppedTrampoline(uint64_t object_id);
  static void OnGpuUtilTrampoline(const GPUUtilization* util);
  static void OnClipboardTrampoline(const char* mime, const char* tag,
                                    const uint8_t* data, size_t len);
  static void OnUserActivityTrampoline(const char* s0, const char* s1,
                                       uint64_t u2, int64_t i3);

  bool initialized_ = false;
};

}  // namespace openpico::shell
