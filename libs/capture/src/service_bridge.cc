#include "openpico/capture/service_bridge.h"

#include <utility>

namespace openpico::capture {
namespace {

std::mutex& FactoryMutex() {
  static std::mutex m;
  return m;
}

ServiceBridgeFactory& RegisteredFactory() {
  static ServiceBridgeFactory factory;
  return factory;
}

}  // namespace

void RegisterDefaultServiceBridgeFactory(ServiceBridgeFactory factory) {
  std::lock_guard<std::mutex> lock(FactoryMutex());
  RegisteredFactory() = std::move(factory);
}

std::unique_ptr<ICoreServiceBridge> CreateDefaultServiceBridge() {
  ServiceBridgeFactory factory;
  {
    std::lock_guard<std::mutex> lock(FactoryMutex());
    factory = RegisteredFactory();
  }
  if (factory) {
    if (auto bridge = factory(); bridge != nullptr) {
      return bridge;
    }
  }
  return std::make_unique<LoopbackServiceBridge>();
}

LoopbackServiceBridge::LoopbackServiceBridge(std::string client_id)
    : client_id_(std::move(client_id)) {}

void LoopbackServiceBridge::SetObserver(ICoreServiceBridgeObserver* observer) {
  std::lock_guard<std::mutex> lock(mutex_);
  observer_ = observer;
}

int32_t LoopbackServiceBridge::Connect() {
  ICoreServiceBridgeObserver* obs = nullptr;
  std::string cid;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = true;
    obs = observer_;
    cid = client_id_;
  }
  if (obs != nullptr) {
    obs->OnConnectToService(0, cid);
  }
  return 0;
}

int32_t LoopbackServiceBridge::Disconnect() {
  ICoreServiceBridgeObserver* obs = nullptr;
  bool was_connected = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    was_connected = connected_;
    connected_ = false;
    obs = observer_;
  }
  if (was_connected && obs != nullptr) {
    obs->OnDisconnectFromService(0);
  }
  return 0;
}

std::string LoopbackServiceBridge::GetClientId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return client_id_;
}

int32_t LoopbackServiceBridge::SendJsonEvent(std::string_view type, std::string_view json) {
  std::lock_guard<std::mutex> lock(mutex_);
  sent_json_.push_back(RecordedJsonEvent{std::string(type), std::string(json)});
  return 0;
}

bool LoopbackServiceBridge::SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                                             const common::GraphicsImage& image) {
  std::lock_guard<std::mutex> lock(mutex_);
  submitted_frames_.push_back(RecordedFrame{
      .timestamp_ms = timestamp_ms,
      .display_id = std::string(display_id),
      .image = image,
  });
  return true;
}

bool LoopbackServiceBridge::SubmitCapturedFrame(const CapturedFrame& frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  const size_t bgra_bytes = !frame.bgra_pixels.empty()
                                ? frame.bgra_pixels.size()
                                : (frame.borrowed_src_pixels != nullptr
                                       ? static_cast<size_t>(frame.stride) *
                                             static_cast<size_t>(frame.height)
                                       : 0u);
  submitted_frames_.push_back(RecordedFrame{
      .timestamp_ms = frame.timestamp_ms,
      .display_id = std::to_string(frame.object_id),
      .image = frame.image,
      .width = frame.width,
      .height = frame.height,
      .stride = frame.stride,
      .frame_index = frame.frame_index,
      .bgra_bytes = bgra_bytes,
  });
  return true;
}

bool LoopbackServiceBridge::SendInputDeviceEvent(const common::InputDeviceEvent& event) {
  std::lock_guard<std::mutex> lock(mutex_);
  sent_input_.push_back(event);
  return true;
}

bool LoopbackServiceBridge::SendMouseCursorStyle(MouseCursorStyle style) {
  std::lock_guard<std::mutex> lock(mutex_);
  sent_cursors_.push_back(style);
  return true;
}

bool LoopbackServiceBridge::SendClipboardUpdate(std::string_view mime, std::string_view tag,
                                                std::span<const uint8_t> data) {
  std::lock_guard<std::mutex> lock(mutex_);
  sent_clipboard_.push_back(RecordedClipboard{std::string(mime), std::string(tag),
                                              std::vector<uint8_t>(data.begin(), data.end())});
  return true;
}

bool LoopbackServiceBridge::SendPchRequest(uint64_t /*display_id*/, double /*x*/, double /*y*/,
                                           bool /*edge_triggered*/) {
  return true;
}

bool LoopbackServiceBridge::SendPchActive(bool /*active*/) {
  return true;
}

void LoopbackServiceBridge::SimulateReceiveJsonEvent(std::string_view type, std::string_view json) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnReceiveJsonEvent(type, json);
}

void LoopbackServiceBridge::SimulateInputDeviceEvent(const common::InputDeviceEvent& event) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnInputDeviceEvent(event);
}

void LoopbackServiceBridge::SimulateMotionEvent(const MotionInputEvent& event) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnMotionEvent(event);
}

void LoopbackServiceBridge::SimulateControllerButtonEvent(const common::ControllerButton& event) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnControllerButtonEvent(event);
}

void LoopbackServiceBridge::SimulateXrShellInputEvent(const XrShellInputEvent& event) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnXrShellInputEvent(event);
}

void LoopbackServiceBridge::SimulateClipboardUpdate(std::string_view mime, std::string_view tag,
                                                    std::span<const uint8_t> data) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnClipboardUpdate(mime, tag, data);
}

void LoopbackServiceBridge::SimulatePchActiveEvent(bool active, int32_t arg2) {
  ICoreServiceBridgeObserver* obs = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    obs = observer_;
  }
  if (obs != nullptr) obs->OnPchActiveEvent(active, arg2);
}

std::vector<LoopbackServiceBridge::RecordedJsonEvent> LoopbackServiceBridge::SentJsonEvents()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sent_json_;
}

std::vector<LoopbackServiceBridge::RecordedFrame> LoopbackServiceBridge::SubmittedFrames() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return submitted_frames_;
}

std::vector<common::InputDeviceEvent> LoopbackServiceBridge::SentInputEvents() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sent_input_;
}

std::vector<MouseCursorStyle> LoopbackServiceBridge::SentCursorStyles() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sent_cursors_;
}

std::vector<LoopbackServiceBridge::RecordedClipboard> LoopbackServiceBridge::SentClipboardUpdates()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sent_clipboard_;
}

void LoopbackServiceBridge::ClearRecorded() {
  std::lock_guard<std::mutex> lock(mutex_);
  sent_json_.clear();
  submitted_frames_.clear();
  sent_input_.clear();
  sent_cursors_.clear();
  sent_clipboard_.clear();
}

}  // namespace openpico::capture
