#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/desktop_frame_ipc.h"

namespace openpico::shell {

// Concrete capture::ICoreServiceBridge backed by openpico::client::PICOConnectExternal,
// connecting openpico-connect directly to openpico-server over /tmp/pico_connect_pipe.
class ClientSdkServiceBridge final : public capture::ICoreServiceBridge {
 public:
  explicit ClientSdkServiceBridge(std::string pipe_path = {},
                                  std::string frame_socket_path = {});
  ~ClientSdkServiceBridge() override;

  ClientSdkServiceBridge(const ClientSdkServiceBridge&) = delete;
  ClientSdkServiceBridge& operator=(const ClientSdkServiceBridge&) = delete;

  void SetObserver(capture::ICoreServiceBridgeObserver* observer) override;
  int32_t Connect() override;
  int32_t Disconnect() override;
  [[nodiscard]] std::string GetClientId() const override;

  int32_t SendJsonEvent(std::string_view type, std::string_view json) override;
  bool SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                        const common::GraphicsImage& image) override;
  bool SubmitCapturedFrame(const capture::CapturedFrame& frame) override;
  bool SendInputDeviceEvent(const common::InputDeviceEvent& event) override;
  bool SendMouseCursorStyle(capture::MouseCursorStyle style) override;
  bool SendClipboardUpdate(std::string_view mime, std::string_view tag,
                           std::span<const uint8_t> data) override;
  bool SendPchRequest(uint64_t display_id, double x, double y, bool edge_triggered) override;
  bool SendPchActive(bool active) override;

 private:
  struct SharedBridgeState {
    std::recursive_mutex mutex;
    capture::ICoreServiceBridgeObserver* observer = nullptr;
    std::weak_ptr<client::PICOConnectExternal> weak_client;
  };

  std::shared_ptr<SharedBridgeState> state_;
  std::shared_ptr<client::PICOConnectExternal> client_;
  common::DesktopFrameIpcClient frame_ipc_client_;
  std::mutex resize_scratch_mutex_;
  capture::BgraResizeScratch resize_scratch_;
  std::atomic<uint64_t> frames_submitted_{0};
  std::atomic<uint64_t> frames_dropped_{0};
};

// Registers ClientSdkServiceBridge as libs/capture's default ICoreServiceBridge factory.
void RegisterClientSdkServiceBridgeFactory(std::string pipe_path = {},
                                           std::string frame_socket_path = {});

}  // namespace openpico::shell
