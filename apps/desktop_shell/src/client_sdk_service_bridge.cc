#include "openpico/shell/client_sdk_service_bridge.h"

#include "openpico/shell/webkit_ipc_codec.h"

#include <spdlog/spdlog.h>

#include <nlohmann/json.hpp>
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

common::DesktopFrameIpcClientConfig MakeFrameClientConfig(std::string socket_path) {
  common::DesktopFrameIpcClientConfig cfg{};
  cfg.socket_path = std::move(socket_path);
  return cfg;
}

}  // namespace

ClientSdkServiceBridge::ClientSdkServiceBridge(std::string pipe_path,
                                               std::string frame_socket_path)
    : state_(std::make_shared<SharedBridgeState>()),
      frame_ipc_client_(MakeFrameClientConfig(std::move(frame_socket_path))) {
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

  cb.on_usb_fault_event = [st](std::string_view payload) {
    spdlog::warn("ClientSdkServiceBridge: UsbFaultEvent payload={}", payload);
    const std::string json_payload =
        SafeJsonDump(nlohmann::json{{"payload", std::string(payload)}});
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnReceiveJsonEvent("UsbFaultEvent", json_payload);
    }
  };

  cb.on_toggle_virtual_keyboard = [st](int32_t vk_state) {
    spdlog::info("ClientSdkServiceBridge: ToggleVirtualKeyboardEvent state={}", vk_state);
    const std::string json_payload = SafeJsonDump(nlohmann::json{{"state", vk_state}});
    std::lock_guard<std::recursive_mutex> lock(st->mutex);
    if (st->observer != nullptr) {
      st->observer->OnReceiveJsonEvent("ToggleVirtualKeyboardEvent", json_payload);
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
  frame_ipc_client_.Disconnect();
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
  frame_ipc_client_.Disconnect();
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

bool ClientSdkServiceBridge::SubmitCapturedFrame(const capture::CapturedFrame& frame) {
  const uint64_t ts_ms = frame.timestamp_ms > 0 ? static_cast<uint64_t>(frame.timestamp_ms) : 0ULL;
  const uint32_t fourcc =
      frame.drm_fourcc != 0U ? frame.drm_fourcc : common::kFrameFourccArgb8888;

  bool ok = false;
  const char* kind = "fallback";
  if (frame.borrowed_src_pixels != nullptr && frame.width > 0U && frame.height > 0U &&
      frame.borrowed_src_width > 0U && frame.borrowed_src_height > 0U &&
      frame.borrowed_src_format <= static_cast<uint32_t>(capture::PixelFormat32::kRgbx)) {
    kind = "BGRA_INPLACE";
    const uint32_t stride = frame.stride > 0U ? frame.stride : (frame.width * 4U);
    const uint32_t src_stride = frame.borrowed_src_stride > 0U
                                    ? frame.borrowed_src_stride
                                    : (frame.borrowed_src_width * 4U);
    const auto src_fmt = static_cast<capture::PixelFormat32>(frame.borrowed_src_format);
    ok = frame_ipc_client_.SubmitFrameInPlace(
        frame.object_id, ts_ms, frame.frame_index, frame.width, frame.height, stride, fourcc,
        [&](std::span<uint8_t> dst) -> bool {
          const size_t needed =
              static_cast<size_t>(stride) * static_cast<size_t>(frame.height);
          if (dst.size() < needed) {
            return false;
          }
          std::lock_guard<std::mutex> lock(resize_scratch_mutex_);
          return capture::ConvertAndResizeToBgraInto(
              frame.borrowed_src_pixels, frame.borrowed_src_width, frame.borrowed_src_height,
              src_stride, src_fmt, frame.width, frame.height, dst.data(), &resize_scratch_,
              stride);
        });
  } else if (!frame.bgra_pixels.empty() && frame.width > 0U && frame.height > 0U) {
    kind = "BGRA";
    const uint32_t stride = frame.stride > 0U ? frame.stride : (frame.width * 4U);
    ok = frame_ipc_client_.SubmitBgraFrame(frame.object_id, ts_ms, frame.frame_index, frame.width,
                                           frame.height, stride, frame.bgra_pixels, fourcc);
  } else if (frame.image.type == common::GraphicsImageType::kVulkanMemoryFd &&
             frame.image.handle > 0U && frame.width > 0U && frame.height > 0U) {
    kind = "DMABUF";
    const uint32_t stride = frame.stride > 0U ? frame.stride : (frame.width * 4U);
    const uint64_t size_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(frame.height);
    ok = frame_ipc_client_.SubmitDmaBufFrame(
        frame.object_id, ts_ms, frame.frame_index, frame.width, frame.height, stride, fourcc,
        frame.drm_modifier, size_bytes, static_cast<int>(frame.image.handle));
  } else {
    ok = SubmitVideoFrame(frame.timestamp_ms, std::to_string(frame.object_id), frame.image);
  }

  if (ok) {
    const uint64_t sent = frames_submitted_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    if (sent <= 3U) {
      spdlog::info("ClientSdkServiceBridge: DesktopFrameIpc TX #{} ({}, display={}, {}x{}, idx={})",
                   sent, kind, frame.object_id, frame.width, frame.height, frame.frame_index);
    }
  } else {
    const uint64_t dropped = frames_dropped_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    if (dropped == 1U || (dropped % 30U) == 0U) {
      spdlog::warn(
          "ClientSdkServiceBridge: DesktopFrameIpc TX dropped (drops={}, kind={}, display={}, "
          "{}x{}, idx={})",
          dropped, kind, frame.object_id, frame.width, frame.height, frame.frame_index);
    }
  }
  return ok;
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

void RegisterClientSdkServiceBridgeFactory(std::string pipe_path,
                                           std::string frame_socket_path) {
  capture::RegisterDefaultServiceBridgeFactory(
      [pipe = std::move(pipe_path), frame_sock = std::move(frame_socket_path)]() {
        return std::make_unique<ClientSdkServiceBridge>(pipe, frame_sock);
      });
}

}  // namespace openpico::shell
