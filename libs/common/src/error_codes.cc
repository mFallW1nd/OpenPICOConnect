#include "openpico/common/error_codes.h"

#include <array>

namespace openpico::common {

Result TransportErrorCodeToResult(int32_t transport_err) {
  if (transport_err == 0) {
    return errors::service::kDisconnectByPeer;
  }

  switch (transport_err) {
    case 0x044d:
      return errors::service::kUsbDeviceOpenFailed;
    case 0x044e:
      return errors::service::kUsbDeviceNoPermission;
    case 0x044f:
      return errors::service::kUsbDeviceDescriptorFailed;
    case 0x0450:
      return errors::service::kUsbDeviceConfigFailed;
    case 0x0456:
      return errors::service::kUsbInterfaceClaimFailed;
    case 0x0458:
      return errors::service::kUsbEndpointNotFound;
    case 0x0459:
      return errors::service::kUsbInterfaceNotSupported;
    case 0x0460:
      return errors::service::kUsbTransferSubmitFailed;
    case 0x0461:
      return errors::service::kUsbTransferIOError;
    case 0x0462:
      return errors::service::kUsbTransferTimeout;
    case 0x0463:
      return errors::service::kUsbTransferOverflow;
    case 0x0464:
      return errors::service::kUsbTransferPipeError;
    case 0x0465:
      return errors::service::kUsbTransferCancelled;
    case 0x0466:
      return errors::service::kUsbTransferNotComplete;
    case 0x046a:
      return errors::service::kUsbSessionNotActivated;
    case 0x046c:
      return errors::service::kUsbSessionOffline;
    case 0x046d:
      return errors::service::kUsbSessionSendQueueFull;
    case 0x046e:
      return errors::service::kUsbSessionStoppedByUser;
    case 0x0474:
      return errors::service::kUsbContextInitFailed;
    case 0x0475:
      return errors::service::kUsbEventLoopFailed;
    default:
      break;
  }

  const uint32_t local_code = static_cast<uint32_t>(transport_err) & 0x00FFFFFFu;
  if (transport_err >= 1100 && transport_err <= 1199) {
    return Result(kDomainService, local_code, "USB Transport Error");
  }
  return Result(kDomainService, local_code, "Transport Error");
}

std::span<const ErrorDef> AllErrorDefs() noexcept {
  namespace e = errors::engine;
  namespace s = errors::service;
  namespace c = errors::client;
  namespace p = errors::pico_connect;

  static constexpr std::array<ErrorDef, 138> kAllErrors = {{
      // Domain 0x00 (1)
      errors::kOk,
      // Domain 0x01 (29)
      e::kEncoderNotExited,
      e::kMemoryError,
      e::kExternalTransportNotExisted,
      e::kInvalidMediaTransportCallback,
      e::kNotSupported,
      e::kInvalidLocalSessionParam,
      e::kInvalidRemoteSessionParam,
      e::kInvalidStreamID,
      e::kInvalidEncoderCallback,
      e::kInvalidEncoder,
      e::kVideoSourceAddSinkFailed,
      e::kInvalidVideoDecoderCallback,
      e::kVideoDecoderRegisterCallbackFailed,
      e::kStartVideoDecoderFailed,
      e::kInitVideoDecoderFailed,
      e::kVideoDecoderNotExited,
      e::kAudioDeviceInternalError,
      e::kPlatformAudioDeviceNotExisted,
      e::kAudioDeviceNotInited,
      e::kAudioDeviceInvalidParam,
      e::kAudioDeviceWindowsCoreAudioError,
      e::kAudioDeviceWindowsCoreAudioInited,
      e::kAudioDeviceWindowsNotSupported,
      e::kAudioDeviceWindowsSpeakerNotInited,
      e::kAudioDeviceWindowsMicrophoneNotInited,
      e::kAudioDeviceWindowsInvalidCall,
      e::kAudioDeviceVACError,
      e::kAudioDeviceAAudioError,
      e::kAudioDeviceAAudioNotSupported,
      // Domain 0x10 — General / RPC (11)
      s::kInvalidCall,
      s::kInvalidParam,
      s::kMemoryError,
      s::kTransportError,
      s::kClientExisted,
      s::kServiceManagerError,
      s::kClientManagerError,
      s::kInvalidRpcMsg,
      s::kRpcError,
      s::kNotSupported,
      s::kInvalidClientId,
      // Domain 0x10 — Connection & Switch (18)
      s::kKeepAliveTimeout,
      s::kConnectionNotStarted,
      s::kConnectionHasBeenConnected,
      s::kConnectionHasBeenStopped,
      s::kConnectionInternalError,
      s::kInvalidConnectionId,
      s::kDisconnectByPeer,
      s::kConnectionNotConnected,
      s::kNoIdleChannel,
      s::kInvalidChannelId,
      s::kInvalidSwitchType,
      s::kConnectionExisted,
      s::kInvalidClientType,
      s::kConnectionNotExisted,
      s::kSwitchInternalError,
      s::kLocalChannelExisted,
      s::kInvalidServiceDetector,
      s::kTransportInactiveTimeout,
      // Domain 0x10 — PICO Connect & Streaming Session (46)
      s::kConnectClientNotExisted,
      s::kConnectClientInited,
      s::kConnectClientNotInited,
      s::kConnectPermissionInited,
      s::kConnectPermissionReset,
      s::kInvalidPICOConnectStateType,
      s::kInvalidExternalDeviceInfo,
      s::kInvalidExternalDeviceState,
      s::kInvalidAccessPermission,
      s::kPeerConnectClientNotInited,
      s::kInvalidPeerPICOConnectStateType,
      s::kInvalidTargetDeviceInfo,
      s::kPeerConnectClientDisconnected,
      s::kInvalidStreamingContentParam,
      s::kDriverClientNotConnected,
      s::kInitVideoSourceFailed,
      s::kInvalidStreamingSession,
      s::kMediaSessionNotExisted,
      s::kMediaSessionSetLocalParamFailed,
      s::kMediaSessionSetRemoteParamFailed,
      s::kMediaSessionGetLocalParamFailed,
      s::kInvalidEventStreamCount,
      s::kGameActivityExisted,
      s::kStartGameActivityFailed,
      s::kInitVideoPostProcessFailed,
      s::kInitPerformancePanelFailed,
      s::kCreateOpenGLESContextFailed,
      s::kInvalidStreamID,
      s::kControllerModuleInitFailed,
      s::kStreamingSessionWithNoConnection,
      s::kInvalidMediaTransportCallback,
      s::kInvalidDisplayID,
      s::kInitAudioSinkFailed,
      s::kStreamingSessionNotConnected,
      s::kStreamingSessionStarted,
      s::kSteamVRDriverNotConnected,
      s::kInitDriverClientFailed,
      s::kInvalidVideoSource,
      s::kSteamVRStreamingNotStarted,
      s::kAccessDenied,
      s::kInvalidPICOConnectConfig,
      s::kConnectToOldVersionDevice,
      s::kAudioDeviceModuleNotInited,
      s::kPICOVirtualSpeakerNotExisted,
      s::kPDCClientNotExisted,
      s::kOpenXRError,
      // Domain 0x10 — USB Transport (20)
      s::kUsbDeviceOpenFailed,
      s::kUsbDeviceNoPermission,
      s::kUsbDeviceDescriptorFailed,
      s::kUsbDeviceConfigFailed,
      s::kUsbInterfaceClaimFailed,
      s::kUsbEndpointNotFound,
      s::kUsbInterfaceNotSupported,
      s::kUsbTransferSubmitFailed,
      s::kUsbTransferIOError,
      s::kUsbTransferTimeout,
      s::kUsbTransferOverflow,
      s::kUsbTransferPipeError,
      s::kUsbTransferCancelled,
      s::kUsbTransferNotComplete,
      s::kUsbSessionNotActivated,
      s::kUsbSessionOffline,
      s::kUsbSessionSendQueueFull,
      s::kUsbSessionStoppedByUser,
      s::kUsbContextInitFailed,
      s::kUsbEventLoopFailed,
      // Domain 0x20 (7)
      c::kNotSupported,
      c::kInvalidParam,
      c::kInvalidClientState,
      c::kInternalError,
      c::kNetworkError,
      c::kRpcError,
      c::kNetworkDisconnect,
      // Domain 0x21 (6)
      p::kParseJsonToMessageFailed,
      p::kProtobufError,
      p::kInvalidEventType,
      p::kInvalidEventContents,
      p::kMemoryError,
      p::kInvalidParam,
  }};
  return kAllErrors;
}

}  // namespace openpico::common
