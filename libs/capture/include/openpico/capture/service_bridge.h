#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/common/models.h"
#include "openpico/common/video_frame.h"

namespace openpico::capture {

// Observer implemented by CoreHandler to receive asynchronous callbacks from
// the local IPC client (libs/client_sdk in Wave 2B/3, or LoopbackServiceBridge in tests).
class ICoreServiceBridgeObserver {
 public:
  virtual ~ICoreServiceBridgeObserver() = default;

  virtual void OnConnectToService(int32_t err, std::string_view client_id) = 0;
  virtual void OnDisconnectFromService(int32_t err) = 0;
  virtual void OnReceiveJsonEvent(std::string_view type, std::string_view json) = 0;
  virtual void OnInputDeviceEvent(const common::InputDeviceEvent& event) = 0;
  virtual void OnMotionEvent(const MotionInputEvent& event) = 0;
  virtual void OnControllerButtonEvent(const common::ControllerButton& event) = 0;
  virtual void OnXrShellInputEvent(const XrShellInputEvent& event) = 0;
  virtual void OnClipboardUpdate(std::string_view mime, std::string_view tag,
                                 std::span<const uint8_t> data) = 0;
  virtual void OnPchEnableEvent(bool enabled) = 0;
  virtual void OnPchActiveEvent(bool active, int32_t arg2) = 0;
};

// Decoupled service bridge interface isolating libs/capture from libs/client_sdk.
// Wave 2B/3 registers a PICOConnectExternal-backed factory via RegisterDefaultServiceBridgeFactory.
class ICoreServiceBridge {
 public:
  virtual ~ICoreServiceBridge() = default;

  virtual void SetObserver(ICoreServiceBridgeObserver* observer) = 0;
  virtual int32_t Connect() = 0;
  virtual int32_t Disconnect() = 0;
  [[nodiscard]] virtual std::string GetClientId() const = 0;

  virtual int32_t SendJsonEvent(std::string_view type, std::string_view json) = 0;
  virtual bool SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                                const common::GraphicsImage& image) = 0;
  // Full captured frame handoff preserving 64-bit object_id, CPU BGRA pixels, and DMA-BUF
  // metadata. Default delegates to SubmitVideoFrame with full 64-bit object_id string.
  virtual bool SubmitCapturedFrame(const CapturedFrame& frame) {
    const std::string did_str = std::to_string(frame.object_id);
    return SubmitVideoFrame(frame.timestamp_ms, did_str, frame.image);
  }
  virtual bool SendInputDeviceEvent(const common::InputDeviceEvent& event) = 0;
  virtual bool SendMouseCursorStyle(MouseCursorStyle style) = 0;
  virtual bool SendClipboardUpdate(std::string_view mime, std::string_view tag,
                                   std::span<const uint8_t> data) = 0;
  virtual bool SendPchRequest(uint64_t display_id, double x, double y, bool edge_triggered) = 0;
  virtual bool SendPchActive(bool active) = 0;
};

using ServiceBridgeFactory = std::function<std::unique_ptr<ICoreServiceBridge>()>;

// Registers an application-wide factory (used by Wave 2B/3 libs/client_sdk integration).
void RegisterDefaultServiceBridgeFactory(ServiceBridgeFactory factory);

// Creates a service bridge using the registered factory, falling back to LoopbackServiceBridge.
[[nodiscard]] std::unique_ptr<ICoreServiceBridge> CreateDefaultServiceBridge();

// Deterministic in-memory loopback/recording bridge for unit tests and offline mode.
class LoopbackServiceBridge final : public ICoreServiceBridge {
 public:
  struct RecordedJsonEvent {
    std::string type;
    std::string json;
  };

  struct RecordedFrame {
    int64_t timestamp_ms = 0;
    std::string display_id;
    common::GraphicsImage image{};
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t frame_index = 0;
    size_t bgra_bytes = 0;
  };

  struct RecordedClipboard {
    std::string mime;
    std::string tag;
    std::vector<uint8_t> data;
  };

  explicit LoopbackServiceBridge(std::string client_id = "loopback");
  ~LoopbackServiceBridge() override = default;

  void SetObserver(ICoreServiceBridgeObserver* observer) override;
  int32_t Connect() override;
  int32_t Disconnect() override;
  [[nodiscard]] std::string GetClientId() const override;

  int32_t SendJsonEvent(std::string_view type, std::string_view json) override;
  bool SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                        const common::GraphicsImage& image) override;
  bool SubmitCapturedFrame(const CapturedFrame& frame) override;
  bool SendInputDeviceEvent(const common::InputDeviceEvent& event) override;
  bool SendMouseCursorStyle(MouseCursorStyle style) override;
  bool SendClipboardUpdate(std::string_view mime, std::string_view tag,
                           std::span<const uint8_t> data) override;
  bool SendPchRequest(uint64_t display_id, double x, double y, bool edge_triggered) override;
  bool SendPchActive(bool active) override;

  // Test injection helpers simulating inbound events from ps_server.
  void SimulateReceiveJsonEvent(std::string_view type, std::string_view json);
  void SimulateInputDeviceEvent(const common::InputDeviceEvent& event);
  void SimulateMotionEvent(const MotionInputEvent& event);
  void SimulateControllerButtonEvent(const common::ControllerButton& event);
  void SimulateXrShellInputEvent(const XrShellInputEvent& event);
  void SimulateClipboardUpdate(std::string_view mime, std::string_view tag,
                               std::span<const uint8_t> data);
  void SimulatePchActiveEvent(bool active, int32_t arg2 = 0);

  [[nodiscard]] std::vector<RecordedJsonEvent> SentJsonEvents() const;
  [[nodiscard]] std::vector<RecordedFrame> SubmittedFrames() const;
  [[nodiscard]] std::vector<common::InputDeviceEvent> SentInputEvents() const;
  [[nodiscard]] std::vector<MouseCursorStyle> SentCursorStyles() const;
  [[nodiscard]] std::vector<RecordedClipboard> SentClipboardUpdates() const;
  void ClearRecorded();

 private:
  mutable std::mutex mutex_;
  ICoreServiceBridgeObserver* observer_ = nullptr;
  std::string client_id_;
  bool connected_ = false;
  std::vector<RecordedJsonEvent> sent_json_;
  std::vector<RecordedFrame> submitted_frames_;
  std::vector<common::InputDeviceEvent> sent_input_;
  std::vector<MouseCursorStyle> sent_cursors_;
  std::vector<RecordedClipboard> sent_clipboard_;
};

}  // namespace openpico::capture
