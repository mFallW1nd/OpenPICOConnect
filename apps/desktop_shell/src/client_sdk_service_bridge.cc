#include "openpico/shell/client_sdk_service_bridge.h"

#include <utility>
#include <vector>

namespace openpico::shell {

namespace {

uint64_t ParseDisplayIdOrZero(std::string_view id_str) {
  if (id_str.empty()) {
    return 0;
  }
  try {
    return std::stoull(std::string(id_str));
  } catch (...) {
    return 0;
  }
}

int32_t ToBridgeErrorCode(const common::Result& res) noexcept {
  return res.ok() ? 0 : static_cast<int32_t>(res.code());
}

}  // namespace

ClientSdkServiceBridge::ClientSdkServiceBridge(std::string pipe_path)
    : state_(std::make_shared<SharedBridgeState>()) {
  client::PicoConnectExternalConfig cfg{};
  cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
  if (!pipe_path.empty()) {
    cfg.client_config.endpoint_host = std::move(pipe_path);
  }
  cfg.use_switch_channel = false;

  client::PicoConnectExternalCallbacks cb{};
  auto st = state_;

  cb.on_connect_result = [st](const common::Result& res) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer == nullptr) {
      return;
    }
    std::string client_id;
    if (auto cli = st->weak_client.lock()) {
      client_id = cli->GetClientId();
    }
    st->observer->OnConnectToService(ToBridgeErrorCode(res), client_id);
  };

  cb.on_disconnect = [st](const common::Result& reason) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnDisconnectFromService(ToBridgeErrorCode(reason));
    }
  };

  cb.on_json_event = [st](std::string_view event_type, std::string_view json) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnReceiveJsonEvent(event_type, json);
    }
  };

  cb.on_input_device_event = [st](const common::InputDeviceEvent& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnInputDeviceEvent(evt);
    }
  };

  cb.on_motion_event = [st](const client::MotionEventData& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer == nullptr) {
      return;
    }
    capture::MotionInputEvent m{};
    m.display_id = ParseDisplayIdOrZero(evt.display_id);
    m.action = static_cast<uint32_t>(evt.action_event);
    m.subtype = static_cast<uint32_t>(evt.axis_type);
    m.x_ratio = evt.normalized_x;
    m.y_ratio = evt.normalized_y;
    m.scroll_v = static_cast<float>(evt.axis_value);
    st->observer->OnMotionEvent(m);
  };

  cb.on_controller_button_event = [st](const common::ControllerButton& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnControllerButtonEvent(evt);
    }
  };

  cb.on_xr_shell_input_button = [st](const client::XrShellInputButtonData& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer == nullptr) {
      return;
    }
    capture::XrShellInputEvent x{};
    x.event_kind = static_cast<uint32_t>(evt.source_type);
    x.button_code = static_cast<uint32_t>(evt.button_id);
    x.down = evt.active;
    x.in_display_region = evt.active;
    st->observer->OnXrShellInputEvent(x);
  };

  cb.on_clipboard_update = [st](const client::ClipboardData& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer == nullptr) {
      return;
    }
    if (!evt.data.empty()) {
      std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(evt.data.data()),
                                     evt.data.size());
      st->observer->OnClipboardUpdate(evt.mime_type, evt.text, bytes);
    } else if (!evt.text.empty()) {
      std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(evt.text.data()),
                                     evt.text.size());
      st->observer->OnClipboardUpdate(evt.mime_type, evt.text, bytes);
    }
  };

  cb.on_pch_enable_event = [st](bool enabled) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnPchEnableEvent(enabled);
    }
  };

  cb.on_pch_active_event = [st](const client::PchActiveData& evt) {
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnPchActiveEvent(evt.active, evt.show_cursor ? 1 : 0);
    }
  };

  client_ = client::PICOConnectExternal::Create(std::move(cfg), std::move(cb));
  state_->weak_client = client_;
}

ClientSdkServiceBridge::~ClientSdkServiceBridge() {
  {
    std::lock_guard<std::recursive_mutex> lock(state_->mutex);
    state_->observer = nullptr;
  }
  if (client_) {
    client_->SetCallbacks({});
    (void)client_->DisconnectFromService();
    client_.reset();
  }
}

void ClientSdkServiceBridge::SetObserver(capture::ICoreServiceBridgeObserver* observer) {
  std::lock_guard<std::recursive_mutex> lock(state_->mutex);
  state_->observer = observer;
}

int32_t ClientSdkServiceBridge::Connect() {
  if (!client_) {
    return -1;
  }
  return ToBridgeErrorCode(client_->ConnectToService());
}

int32_t ClientSdkServiceBridge::Disconnect() {
  if (!client_) {
    return 0;
  }
  return ToBridgeErrorCode(client_->DisconnectFromService());
}

std::string ClientSdkServiceBridge::GetClientId() const {
  return client_ ? client_->GetClientId() : std::string{};
}

int32_t ClientSdkServiceBridge::SendJsonEvent(std::string_view type, std::string_view json) {
  if (!client_) {
    return -1;
  }
  return ToBridgeErrorCode(client_->SendJsonEvent(type, json));
}

bool ClientSdkServiceBridge::SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                                              const common::GraphicsImage& image) {
  if (!client_) {
    return false;
  }
  return client_->SubmitDesktopFrame(timestamp_ms, display_id, image).ok();
}

bool ClientSdkServiceBridge::SendInputDeviceEvent(const common::InputDeviceEvent& event) {
  if (!client_) {
    return false;
  }
  return client_->SendInputDeviceEvent(event).ok();
}

bool ClientSdkServiceBridge::SendMouseCursorStyle(capture::MouseCursorStyle style) {
  if (!client_) {
    return false;
  }
  const auto mapped = static_cast<client::MouseCursorStyle>(static_cast<int32_t>(style));
  return client_->SendMouseCursorStyle(mapped).ok();
}

bool ClientSdkServiceBridge::SendClipboardUpdate(std::string_view mime, std::string_view tag,
                                                 std::span<const uint8_t> data) {
  if (!client_) {
    return false;
  }
  return client_->SendClipboardUpdate(mime, tag, data).ok();
}

bool ClientSdkServiceBridge::SendPchRequest(uint64_t display_id, double x, double y,
                                            bool edge_triggered) {
  if (!client_) {
    return false;
  }
  return client_->SendPchRequest(display_id, static_cast<float>(x), static_cast<float>(y),
                                 edge_triggered)
      .ok();
}

bool ClientSdkServiceBridge::SendPchActive(bool active) {
  if (!client_) {
    return false;
  }
  return client_->SendPchActive(active).ok();
}

void RegisterClientSdkServiceBridgeFactory(std::string pipe_path) {
  capture::RegisterDefaultServiceBridgeFactory([pipe = std::move(pipe_path)]() {
    return std::make_unique<ClientSdkServiceBridge>(pipe);
  });
}

}  // namespace openpico::shell
