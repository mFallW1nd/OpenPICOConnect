#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <google/protobuf/message.h>

#include "openpico/base/task_queue.h"
#include "openpico/client/streaming_client.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"
#include "openpico/common/result.h"
#include "openpico/common/video_frame.h"
#include "openpico/common/video_frame_extensions.h"
#include "ps_rpc/event/event.pb.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::client {

// Mirrors ps_rpc::pico_connect::PICOConnectStateType (0..3).
enum class PeerConnectionState : uint8_t {
  kUndefined = 0,
  kIdle = 1,
  kConnecting = 2,
  kConnected = 3,
};

// Mirrors ps_rpc::pico_connect::MouseCursorStyle (0..11).
enum class MouseCursorStyle : int32_t {
  kUnknown = 0,
  kDefault = 1,
  kText = 2,
  kCrosshair = 3,
  kHand = 4,
  kResizeHorizontal = 5,
  kResizeVertical = 6,
  kResizeDiagonalNwSe = 7,
  kResizeDiagonalNeSw = 8,
  kGrab = 9,
  kGrabbing = 10,
  kNotAllowed = 11,
};

struct MotionEventData {
  int64_t timestamp_ms = 0;
  std::string display_id;
  int32_t device_id = 0;
  int32_t action_event = 0;
  float normalized_x = 0.0F;
  float normalized_y = 0.0F;
  int32_t axis_type = 0;
  int32_t axis_value = 0;

  friend bool operator==(const MotionEventData&, const MotionEventData&) noexcept = default;
};

struct XrShellInputButtonData {
  int64_t timestamp_ms = 0;
  int32_t source_type = 0;
  int32_t button_id = 0;
  bool active = false;

  friend bool operator==(const XrShellInputButtonData&,
                         const XrShellInputButtonData&) noexcept = default;
};

struct ClipboardData {
  int32_t index = 0;
  std::string mime_type;
  std::string text;
  std::vector<std::byte> data;

  friend bool operator==(const ClipboardData&, const ClipboardData&) noexcept = default;
};

struct PchActiveData {
  bool active = false;
  bool show_cursor = false;

  friend bool operator==(const PchActiveData&, const PchActiveData&) noexcept = default;
};

struct PeerDeviceState {
  common::DeviceInfo hmd_device_info;
  common::DeviceInfo external_device_info;
  common::ConnectionType connection_type = common::ConnectionType::kUndefined;
  PeerConnectionState state = PeerConnectionState::kUndefined;
  std::string config_json;
};

struct WirelessConfirmRequest {
  common::DeviceInfo hmd_device_info;
  common::DeviceInfo external_device_info;
  common::ConnectionType connection_type = common::ConnectionType::kUndefined;
  std::string local_address;
  std::string peer_address;
  bool is_only_km_reverse_control = false;
  ps_rpc::pico_connect::PICOConnectAppInfo app_info;
};

struct DesktopDisplayStreamParam {
  std::string display_id;
  float width = 0.0F;
  float height = 0.0F;
  double scale = 1.0;
  int32_t frame_rate = 60;
  int32_t bitrate_kbps = 0;
  int32_t rotation_clockwise_degree = 0;
};

struct RemoteConfigUpdate {
  std::optional<std::string> user_id;
  std::optional<std::string> device_id;
  std::optional<std::string> publish_version;
  bool trigger_refresh = true;
};

struct PicoConnectExternalConfig {
  StreamingClientConfig client_config;

  // When false (default, standard ps_server local IPC), events travel over ch=0 Notify 0x7D3.
  // When true, negotiates the bare "PICOConnect" Switch channel (cmd_id=0xC9) after connect
  // and sends/receives raw EventMessage frames on that channel.
  bool use_switch_channel = false;
};

struct PicoConnectExternalCallbacks {
  // Service connection lifecycle.
  std::function<void(StreamingClientState state, const common::Result& result)>
      on_service_state_changed;
  std::function<void(const common::Result& result)> on_connect_result;
  std::function<void(const common::Result& reason)> on_disconnect;

  // High-level peer lifecycle notifications (also forwarded via on_json_event).
  std::function<void(const PeerDeviceState& peer)> on_peer_connected;
  std::function<void(const common::DeviceInfo& hmd_device, const common::Result& reason)>
      on_peer_disconnected;
  std::function<void(const WirelessConfirmRequest& req)> on_wireless_confirm_request;
  std::function<void(std::string_view file_path)> on_remote_config_changed;

  // Generic JSON bridge callback for all non-fast-path events (MessageToJsonString).
  std::function<void(std::string_view event_type, std::string_view json)> on_json_event;

  // Binary C++ fast-path callbacks (parsed directly from protobuf, NEVER converted to JSON;
  // exact 9-event set verified in WP-4 §3.6).
  std::function<void(const MotionEventData& event)> on_motion_event;
  std::function<void(const XrShellInputButtonData& event)> on_xr_shell_input_button;
  std::function<void(const common::InputDeviceEvent& event)> on_input_device_event;
  std::function<void(const common::ControllerButton& event)> on_controller_button_event;
  std::function<void(bool enabled)> on_pch_enable_event;
  std::function<void(const PchActiveData& event)> on_pch_active_event;
  std::function<void(const ClipboardData& event)> on_clipboard_update;
  std::function<void(std::string_view payload)> on_usb_fault_event;
  std::function<void(int32_t state)> on_toggle_virtual_keyboard;
};

// High-level PICO Connect external client mirroring libps_pico_connect_external_sdk.dylib
// (ps_pico_connect::PICOConnectExternal, WP-4 §3.6 & DESIGN-0001 §4.5).
// Registers with role "PICOConnectExternal" (SwitchType "PICOConnect").
class PICOConnectExternal {
 public:
  explicit PICOConnectExternal(PicoConnectExternalConfig config = {},
                               PicoConnectExternalCallbacks callbacks = {},
                               std::shared_ptr<base::TaskQueue> task_queue = nullptr);
  ~PICOConnectExternal();

  PICOConnectExternal(const PICOConnectExternal&) = delete;
  PICOConnectExternal& operator=(const PICOConnectExternal&) = delete;

  [[nodiscard]] static std::shared_ptr<PICOConnectExternal> Create(
      PicoConnectExternalConfig config = {}, PicoConnectExternalCallbacks callbacks = {},
      std::shared_ptr<base::TaskQueue> task_queue = nullptr);

  // ---------------------------------------------------------------------------
  // Service Connection Lifecycle & Identity
  // ---------------------------------------------------------------------------
  common::Result ConnectToService();
  common::Result ConnectToServiceSync(
      std::chrono::milliseconds wait_timeout = std::chrono::milliseconds{2000});
  common::Result DisconnectFromService(int32_t reason_code = 0);

  [[nodiscard]] std::string GetClientId() const;
  [[nodiscard]] std::string GetServiceId() const;
  [[nodiscard]] std::string GetServiceVersion() const;
  [[nodiscard]] StreamingClientState ServiceState() const noexcept;
  [[nodiscard]] bool IsConnected() const noexcept;

  void SetCallbacks(PicoConnectExternalCallbacks callbacks);
  [[nodiscard]] std::shared_ptr<StreamingClient> Client() const noexcept { return client_; }

  // Allocates and binds the bare "PICOConnect" Switch channel (cmd_id=0xC9) on the client.
  void EnableSwitchChannel(StreamingClient::SwitchAllocateCallback on_done = {});
  [[nodiscard]] bool IsSwitchChannelPrepared() const;

  // ---------------------------------------------------------------------------
  // JSON <-> Protobuf Dynamic Bridge (WP-4 §3.6)
  // ---------------------------------------------------------------------------
  // Special case: event_type == "UnConnectJsonCommandEvent" places json verbatim into
  // command_msg without JSON-to-protobuf parsing. All other types resolve via
  // DescriptorPool::generated_pool() and google::protobuf::util::JsonStringToMessage.
  common::Result SendJsonEvent(std::string_view event_type, std::string_view json);
  common::Result SendProtoEvent(const google::protobuf::Message& msg, int32_t event_id = 0);
  common::Result SendEventMessage(const ps_rpc::EventMessage& event);

  [[nodiscard]] static std::unique_ptr<google::protobuf::Message> CreateProtobufMessage(
      std::string_view event_type);
  [[nodiscard]] static std::expected<std::string, common::Result> ProtoToJson(
      const google::protobuf::Message& msg);
  [[nodiscard]] static std::expected<std::unique_ptr<google::protobuf::Message>, common::Result>
  JsonToProto(std::string_view event_type, std::string_view json);

  // ---------------------------------------------------------------------------
  // Binary Fast Paths (Bypassing JSON, WP-4 §3.6 & DESIGN-0001 §4.5)
  // ---------------------------------------------------------------------------
  common::Result SendInputDeviceEvent(const common::InputDeviceEvent& event);

  common::Result SubmitDesktopFrame(const common::VideoFrame& frame);
  common::Result SubmitDesktopFrame(
      int64_t timestamp_ms, std::string_view display_id, const common::GraphicsImage& image,
      uint32_t frame_index = 0U,
      const common::VideoFrameExtensionList* extra_extensions = nullptr);
  common::Result SubmitDesktopFrames(std::span<const common::VideoFrame> frames);

  common::Result SendMouseCursorStyle(MouseCursorStyle style);

  common::Result SendClipboardUpdate(std::string_view mime_type, std::string_view text,
                                     std::span<const std::byte> data = {}, int32_t index = 0);
  common::Result SendClipboardUpdate(std::string_view mime_type, std::string_view text,
                                     std::span<const uint8_t> data, int32_t index = 0);

  common::Result SendPchRequest(uint64_t cursor_screen_object_id, float mouse_x, float mouse_y,
                                bool active);
  common::Result SendPchActive(bool active, bool show_cursor = true);

  // ---------------------------------------------------------------------------
  // High-Level PICO Connect Control Helpers (for libs/capture & apps/cli)
  // ---------------------------------------------------------------------------
  common::Result InitializeAppInfo(const ps_rpc::pico_connect::PICOConnectAppInfo& app_info,
                                   std::string_view config_json);
  common::Result SetConnectConfig(std::string_view config_json);

  common::Result RespondWirelessConfirm(
      const common::DeviceInfo& hmd_device_info, const common::DeviceInfo& external_device_info,
      common::ConnectionType connection_type, bool accept, std::string_view config_json = {},
      const common::Result& reject_reason = common::errors::service::kAccessDenied.ToResult());

  common::Result DisconnectPeerDevice(const common::DeviceInfo& hmd_device_info,
                                      const common::DeviceInfo& external_device_info,
                                      common::ConnectionType connection_type,
                                      const common::Result& reason = common::Result::Ok());

  common::Result StartDesktopStreaming(std::string_view request_id,
                                       std::span<const DesktopDisplayStreamParam> params);

  common::Result StopDesktopStreaming(std::string_view request_id, bool stop_all = true,
                                      std::span<const std::string> display_ids = {});

  common::Result ApplyRemoteConfig(const RemoteConfigUpdate& update);

 private:
  struct SharedState {
    mutable std::mutex mutex;
    bool destroyed = false;
    bool use_switch_channel = false;
    PicoConnectExternalCallbacks callbacks;
    std::optional<common::DeviceInfo> active_peer_hmd;
    std::weak_ptr<StreamingClient> weak_client;
  };

  static StreamingClientConfig NormalizeConfig(PicoConnectExternalConfig config);
  static void HandleIncomingEvent(const std::shared_ptr<SharedState>& state,
                                  const ps_rpc::EventMessage& event);
  static bool TryDispatchFastPath(const std::shared_ptr<SharedState>& state,
                                  const ps_rpc::EventMessage& event);
  static void MaybeDispatchPeerLifecycle(const std::shared_ptr<SharedState>& state,
                                         const ps_rpc::EventMessage& event,
                                         const google::protobuf::Message& msg);

  std::shared_ptr<SharedState> state_;
  std::shared_ptr<StreamingClient> client_;
};

}  // namespace openpico::client
