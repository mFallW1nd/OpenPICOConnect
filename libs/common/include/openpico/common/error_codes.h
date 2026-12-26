#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "openpico/common/result.h"

namespace openpico::common {

// Verified upstream error domain bytes (WP-1 §5.2).
inline constexpr uint8_t kDomainCommon = 0x00;
inline constexpr uint8_t kDomainEngine = 0x01;
inline constexpr uint8_t kDomainService = 0x10;
inline constexpr uint8_t kDomainClient = 0x20;
inline constexpr uint8_t kDomainPicoConnect = 0x21;

// Compile-time error descriptor avoiding static initialization order issues.
// Implicitly converts to Result for ergonomic returns and comparisons.
struct ErrorDef {
  uint8_t domain;
  uint32_t local_code;
  std::string_view name;
  std::string_view description;

  [[nodiscard]] constexpr uint32_t Packed() const noexcept {
    return Result::Pack(domain, local_code);
  }
  [[nodiscard]] constexpr uint32_t code() const noexcept { return Packed(); }
  [[nodiscard]] constexpr uint32_t Code() const noexcept { return Packed(); }

  [[nodiscard]] Result ToResult() const { return Result(domain, local_code, description); }
  operator Result() const { return ToResult(); }  // NOLINT(google-explicit-constructor)

  friend bool operator==(const Result& lhs, const ErrorDef& rhs) noexcept {
    return lhs.code() == rhs.Packed();
  }
  friend bool operator==(const ErrorDef& lhs, const Result& rhs) noexcept {
    return lhs.Packed() == rhs.code();
  }
  friend bool operator!=(const Result& lhs, const ErrorDef& rhs) noexcept { return !(lhs == rhs); }
  friend bool operator!=(const ErrorDef& lhs, const Result& rhs) noexcept { return !(lhs == rhs); }
};

namespace errors {

// -----------------------------------------------------------------------------
// Domain 0x00 — ps_common (1 code)
// -----------------------------------------------------------------------------
inline constexpr ErrorDef kOk{kDomainCommon, 0x0000, "kOk", "Success"};

// -----------------------------------------------------------------------------
// Domain 0x01 — ps_engine::error (29 codes, verified ps_server 0x1001b625c)
// -----------------------------------------------------------------------------
namespace engine {

inline constexpr ErrorDef kEncoderNotExited{
    kDomainEngine, 0x03e9, "kEncoderNotExited", "Encoder Not Existed"};
inline constexpr ErrorDef kMemoryError{kDomainEngine, 0x03ea, "kMemoryError", "Memory Error"};
inline constexpr ErrorDef kExternalTransportNotExisted{
    kDomainEngine, 0x03eb, "kExternalTransportNotExisted", "External Transport Not Existed"};
inline constexpr ErrorDef kInvalidMediaTransportCallback{
    kDomainEngine, 0x03ec, "kInvalidMediaTransportCallback", "Invalid Media Transport Callback"};
inline constexpr ErrorDef kNotSupported{kDomainEngine, 0x03ed, "kNotSupported", "Not Supported"};
inline constexpr ErrorDef kInvalidLocalSessionParam{
    kDomainEngine, 0x03ee, "kInvalidLocalSessionParam", "Invalid Local Session Param"};
inline constexpr ErrorDef kInvalidRemoteSessionParam{
    kDomainEngine, 0x03ef, "kInvalidRemoteSessionParam", "Invalid Remote Session Param"};
inline constexpr ErrorDef kInvalidStreamID{
    kDomainEngine, 0x03f0, "kInvalidStreamID", "Invalid Stream ID"};
inline constexpr ErrorDef kInvalidEncoderCallback{
    kDomainEngine, 0x03fc, "kInvalidEncoderCallback", "Invalid Encoder Callback"};
inline constexpr ErrorDef kInvalidEncoder{
    kDomainEngine, 0x03fd, "kInvalidEncoder", "Invalid Encoder"};
inline constexpr ErrorDef kVideoSourceAddSinkFailed{
    kDomainEngine, 0x03fe, "kVideoSourceAddSinkFailed", "Video Source Add Sink Failed"};
inline constexpr ErrorDef kInvalidVideoDecoderCallback{
    kDomainEngine, 0x0410, "kInvalidVideoDecoderCallback", "Invalid Video Decoder Callback"};
inline constexpr ErrorDef kVideoDecoderRegisterCallbackFailed{
    kDomainEngine, 0x0411, "kVideoDecoderRegisterCallbackFailed",
    "Video Decoder Register Callback Failed"};
inline constexpr ErrorDef kStartVideoDecoderFailed{
    kDomainEngine, 0x0412, "kStartVideoDecoderFailed", "Start Video Decoder Failed"};
inline constexpr ErrorDef kInitVideoDecoderFailed{
    kDomainEngine, 0x0413, "kInitVideoDecoderFailed", "Init Video Decoder Failed"};
inline constexpr ErrorDef kVideoDecoderNotExited{
    kDomainEngine, 0x0414, "kVideoDecoderNotExited", "Video Decoder Not Existed"};
inline constexpr ErrorDef kAudioDeviceInternalError{
    kDomainEngine, 0x05dc, "kAudioDeviceInternalError", "Internal Audio Device Error"};
inline constexpr ErrorDef kPlatformAudioDeviceNotExisted{
    kDomainEngine, 0x05dd, "kPlatformAudioDeviceNotExisted", "Platform Audio Device Not Existed"};
inline constexpr ErrorDef kAudioDeviceNotInited{
    kDomainEngine, 0x05de, "kAudioDeviceNotInited", "Audio Device Not Inited"};
inline constexpr ErrorDef kAudioDeviceInvalidParam{
    kDomainEngine, 0x05df, "kAudioDeviceInvalidParam", "Audio Device Invalid Param"};
inline constexpr ErrorDef kAudioDeviceWindowsCoreAudioError{
    kDomainEngine, 0x05e0, "kAudioDeviceWindowsCoreAudioError", "Windows Core Audio API Error"};
inline constexpr ErrorDef kAudioDeviceWindowsCoreAudioInited{
    kDomainEngine, 0x05e1, "kAudioDeviceWindowsCoreAudioInited",
    "Windows Core Audio API Has Been Inited"};
inline constexpr ErrorDef kAudioDeviceWindowsNotSupported{
    kDomainEngine, 0x05e2, "kAudioDeviceWindowsNotSupported", "Not Supported Now On Windows"};
inline constexpr ErrorDef kAudioDeviceWindowsSpeakerNotInited{
    kDomainEngine, 0x05e3, "kAudioDeviceWindowsSpeakerNotInited", "Speaker Not Inited"};
inline constexpr ErrorDef kAudioDeviceWindowsMicrophoneNotInited{
    kDomainEngine, 0x05e4, "kAudioDeviceWindowsMicrophoneNotInited", "Microphone Not Inited"};
inline constexpr ErrorDef kAudioDeviceWindowsInvalidCall{
    kDomainEngine, 0x05e5, "kAudioDeviceWindowsInvalidCall", "Invalid Call"};
inline constexpr ErrorDef kAudioDeviceVACError{
    kDomainEngine, 0x05e6, "kAudioDeviceVACError", "Windows VAC Error"};
inline constexpr ErrorDef kAudioDeviceAAudioError{
    kDomainEngine, 0x05e7, "kAudioDeviceAAudioError", "Android AAudio Error"};
inline constexpr ErrorDef kAudioDeviceAAudioNotSupported{
    kDomainEngine, 0x05e8, "kAudioDeviceAAudioNotSupported", "Android AAudio Not Supported"};

}  // namespace engine

// -----------------------------------------------------------------------------
// Domain 0x10 — ps_service::error (95 codes, verified ps_server 0x1000250d4)
// -----------------------------------------------------------------------------
namespace service {

// General / RPC (11 codes)
inline constexpr ErrorDef kInvalidCall{kDomainService, 0x0001, "kInvalidCall", "Invalid Call"};
inline constexpr ErrorDef kInvalidParam{kDomainService, 0x0002, "kInvalidParam", "Invalid Param"};
inline constexpr ErrorDef kMemoryError{kDomainService, 0x0004, "kMemoryError", "Memory Error"};
inline constexpr ErrorDef kTransportError{
    kDomainService, 0x0006, "kTransportError", "Transport Error"};
inline constexpr ErrorDef kClientExisted{
    kDomainService, 0x0007, "kClientExisted", "Client Existed"};
inline constexpr ErrorDef kServiceManagerError{
    kDomainService, 0x0009, "kServiceManagerError", "Service Manager Error"};
inline constexpr ErrorDef kClientManagerError{
    kDomainService, 0x000a, "kClientManagerError", "Client Manager Error"};
inline constexpr ErrorDef kInvalidRpcMsg{
    kDomainService, 0x000d, "kInvalidRpcMsg", "Invalid RPC Message"};
inline constexpr ErrorDef kRpcError{kDomainService, 0x000e, "kRpcError", "RPC Error"};
inline constexpr ErrorDef kNotSupported{kDomainService, 0x000f, "kNotSupported", "Not Supported"};
inline constexpr ErrorDef kInvalidClientId{
    kDomainService, 0x0010, "kInvalidClientId", "Invalid Client ID"};

// Connection & Switch (18 codes)
inline constexpr ErrorDef kKeepAliveTimeout{
    kDomainService, 0x03e9, "kKeepAliveTimeout", "Keep Alive Timeout"};
inline constexpr ErrorDef kConnectionNotStarted{
    kDomainService, 0x03ea, "kConnectionNotStarted", "Connection Not Started"};
inline constexpr ErrorDef kConnectionHasBeenConnected{
    kDomainService, 0x03eb, "kConnectionHasBeenConnected", "Connection Has Been Connected"};
inline constexpr ErrorDef kConnectionHasBeenStopped{
    kDomainService, 0x03ec, "kConnectionHasBeenStopped", "Connection Has Been Stopped"};
inline constexpr ErrorDef kConnectionInternalError{
    kDomainService, 0x03ed, "kConnectionInternalError", "Connection Internal Error"};
inline constexpr ErrorDef kInvalidConnectionId{
    kDomainService, 0x03ee, "kInvalidConnectionId", "Invalid Connection ID"};
inline constexpr ErrorDef kDisconnectByPeer{
    kDomainService, 0x03ef, "kDisconnectByPeer", "Disconnect By Peer"};
inline constexpr ErrorDef kConnectionNotConnected{
    kDomainService, 0x03f0, "kConnectionNotConnected", "Connection Not Connected"};
inline constexpr ErrorDef kNoIdleChannel{
    kDomainService, 0x03f1, "kNoIdleChannel", "No Idle Channel"};
inline constexpr ErrorDef kInvalidChannelId{
    kDomainService, 0x03f2, "kInvalidChannelId", "Invalid Channel ID"};
inline constexpr ErrorDef kInvalidSwitchType{
    kDomainService, 0x03f3, "kInvalidSwitchType", "Invalid Switch Type"};
inline constexpr ErrorDef kConnectionExisted{
    kDomainService, 0x03f4, "kConnectionExisted", "Connection Existed"};
inline constexpr ErrorDef kInvalidClientType{
    kDomainService, 0x03f5, "kInvalidClientType", "Invalid Client Type"};
inline constexpr ErrorDef kConnectionNotExisted{
    kDomainService, 0x03f6, "kConnectionNotExisted", "Connect Not Existed"};
inline constexpr ErrorDef kSwitchInternalError{
    kDomainService, 0x03f7, "kSwitchInternalError", "Switch Internal Error"};
inline constexpr ErrorDef kLocalChannelExisted{
    kDomainService, 0x03f8, "kLocalChannelExisted", "Local Channel Existed"};
inline constexpr ErrorDef kInvalidServiceDetector{
    kDomainService, 0x03f9, "kInvalidServiceDetector", "Invalid Service Detector"};
inline constexpr ErrorDef kTransportInactiveTimeout{
    kDomainService, 0x0442, "kTransportInactiveTimeout", "Transport Inactive Timeout"};

// PICO Connect & Streaming Session (46 codes, preserving duplicate 0x042a per PIT-WIRE-01)
inline constexpr ErrorDef kConnectClientNotExisted{
    kDomainService, 0x03fa, "kConnectClientNotExisted", "Connect Client Not Existed"};
inline constexpr ErrorDef kConnectClientInited{
    kDomainService, 0x03fb, "kConnectClientInited", "Connect Client Has Been Inited"};
inline constexpr ErrorDef kConnectClientNotInited{
    kDomainService, 0x03fc, "kConnectClientNotInited", "Connect Client Not Inited"};
inline constexpr ErrorDef kConnectPermissionInited{
    kDomainService, 0x03fd, "kConnectPermissionInited", "Init Connect Permission"};
inline constexpr ErrorDef kConnectPermissionReset{
    kDomainService, 0x03fe, "kConnectPermissionReset", "Reset Connect Permission"};
inline constexpr ErrorDef kInvalidPICOConnectStateType{
    kDomainService, 0x03ff, "kInvalidPICOConnectStateType", "Invalid Local PICO Connect State"};
inline constexpr ErrorDef kInvalidExternalDeviceInfo{
    kDomainService, 0x0400, "kInvalidExternalDeviceInfo", "Invalid External Device Information"};
inline constexpr ErrorDef kInvalidExternalDeviceState{
    kDomainService, 0x0401, "kInvalidExternalDeviceState", "Invalid External Device State"};
inline constexpr ErrorDef kInvalidAccessPermission{
    kDomainService, 0x0402, "kInvalidAccessPermission", "Invalid Access Permission"};
inline constexpr ErrorDef kPeerConnectClientNotInited{
    kDomainService, 0x0403, "kPeerConnectClientNotInited", "Peer Connect Client Not Inited"};
inline constexpr ErrorDef kInvalidPeerPICOConnectStateType{
    kDomainService, 0x0404, "kInvalidPeerPICOConnectStateType", "Invalid Peer PICO Connect State"};
inline constexpr ErrorDef kInvalidTargetDeviceInfo{
    kDomainService, 0x0405, "kInvalidTargetDeviceInfo", "Invalid Target Device Information"};
inline constexpr ErrorDef kPeerConnectClientDisconnected{
    kDomainService, 0x0406, "kPeerConnectClientDisconnected", "Peer Connect Client Disconnected"};
inline constexpr ErrorDef kInvalidStreamingContentParam{
    kDomainService, 0x0407, "kInvalidStreamingContentParam", "Invalid Streaming Content Param"};
inline constexpr ErrorDef kDriverClientNotConnected{
    kDomainService, 0x0408, "kDriverClientNotConnected", "Driver Client Not Connected"};
inline constexpr ErrorDef kInitVideoSourceFailed{
    kDomainService, 0x0409, "kInitVideoSourceFailed", "Init Video Source Failed"};
inline constexpr ErrorDef kInvalidStreamingSession{
    kDomainService, 0x040a, "kInvalidStreamingSession", "Invalid Streaming Session"};
inline constexpr ErrorDef kMediaSessionNotExisted{
    kDomainService, 0x040b, "kMediaSessionNotExisted", "Media Session Not Existed"};
inline constexpr ErrorDef kMediaSessionSetLocalParamFailed{
    kDomainService, 0x040c, "kMediaSessionSetLocalParamFailed",
    "Set Local Param To Media Session Failed"};
// Upstream typo preserved verbatim ("Set Local Param To Media Session Failed" in ps_server).
inline constexpr ErrorDef kMediaSessionSetRemoteParamFailed{
    kDomainService, 0x040d, "kMediaSessionSetRemoteParamFailed",
    "Set Local Param To Media Session Failed"};
inline constexpr ErrorDef kMediaSessionGetLocalParamFailed{
    kDomainService, 0x040e, "kMediaSessionGetLocalParamFailed",
    "Get Local Param From Media Session Failed"};
inline constexpr ErrorDef kInvalidEventStreamCount{
    kDomainService, 0x040f, "kInvalidEventStreamCount", "Invalid Event Stream Count"};
inline constexpr ErrorDef kGameActivityExisted{
    kDomainService, 0x0410, "kGameActivityExisted", "Game Activity Existed"};
inline constexpr ErrorDef kStartGameActivityFailed{
    kDomainService, 0x0411, "kStartGameActivityFailed", "Start Game Activity Failed"};
inline constexpr ErrorDef kInitVideoPostProcessFailed{
    kDomainService, 0x0412, "kInitVideoPostProcessFailed", "Init Video Post Process Failed"};
inline constexpr ErrorDef kInitPerformancePanelFailed{
    kDomainService, 0x0413, "kInitPerformancePanelFailed", "Init Performance Panel Failed"};
inline constexpr ErrorDef kCreateOpenGLESContextFailed{
    kDomainService, 0x0414, "kCreateOpenGLESContextFailed", "Create OpenGLES Context Failed"};
inline constexpr ErrorDef kInvalidStreamID{
    kDomainService, 0x0415, "kInvalidStreamID", "Invalid Stream ID"};
inline constexpr ErrorDef kControllerModuleInitFailed{
    kDomainService, 0x041a, "kControllerModuleInitFailed", "Controller Module Init Failed"};
inline constexpr ErrorDef kStreamingSessionWithNoConnection{
    kDomainService, 0x041b, "kStreamingSessionWithNoConnection",
    "Streaming Session With No Connection"};
inline constexpr ErrorDef kInvalidMediaTransportCallback{
    kDomainService, 0x041c, "kInvalidMediaTransportCallback", "Invalid Media Transport Callback"};
inline constexpr ErrorDef kInvalidDisplayID{
    kDomainService, 0x041d, "kInvalidDisplayID", "Invalid Display ID"};
inline constexpr ErrorDef kInitAudioSinkFailed{
    kDomainService, 0x041e, "kInitAudioSinkFailed", "Init Audio Sink Failed"};
inline constexpr ErrorDef kStreamingSessionNotConnected{
    kDomainService, 0x041f, "kStreamingSessionNotConnected", "Streaming Session Not Existed"};
inline constexpr ErrorDef kStreamingSessionStarted{
    kDomainService, 0x0420, "kStreamingSessionStarted", "Streaming Session Already Started"};
inline constexpr ErrorDef kSteamVRDriverNotConnected{
    kDomainService, 0x0424, "kSteamVRDriverNotConnected", "SteamVR Driver Not Connected"};
inline constexpr ErrorDef kInitDriverClientFailed{
    kDomainService, 0x0425, "kInitDriverClientFailed", "Init SteamVR Driver Failed"};
inline constexpr ErrorDef kInvalidVideoSource{
    kDomainService, 0x0426, "kInvalidVideoSource", "Invalid Video Source"};
inline constexpr ErrorDef kSteamVRStreamingNotStarted{
    kDomainService, 0x0427, "kSteamVRStreamingNotStarted", "SteamVR Streaming Not Started"};
inline constexpr ErrorDef kAccessDenied{
    kDomainService, 0x0428, "kAccessDenied", "Access Denied To Find Device"};
inline constexpr ErrorDef kInvalidPICOConnectConfig{
    kDomainService, 0x0429, "kInvalidPICOConnectConfig", "Invalid PICO Connect Config"};
// NOTE (PIT-WIRE-01): Upstream assigns code 0x042a to BOTH constants below.
inline constexpr ErrorDef kConnectToOldVersionDevice{
    kDomainService, 0x042a, "kConnectToOldVersionDevice",
    "Connect To An Old Version External Device"};
inline constexpr ErrorDef kAudioDeviceModuleNotInited{
    kDomainService, 0x042a, "kAudioDeviceModuleNotInited", "Audio Device Not Inited"};
inline constexpr ErrorDef kPICOVirtualSpeakerNotExisted{
    kDomainService, 0x042b, "kPICOVirtualSpeakerNotExisted",
    "PICO Virtual Speaker Device Not Existed"};
inline constexpr ErrorDef kPDCClientNotExisted{
    kDomainService, 0x042e, "kPDCClientNotExisted", "PDC Client Not Existed"};
inline constexpr ErrorDef kOpenXRError{kDomainService, 0x0438, "kOpenXRError", "OpenXR Error"};

// USB Transport (20 codes, 0x044d..0x0475)
inline constexpr ErrorDef kUsbDeviceOpenFailed{
    kDomainService, 0x044d, "kUsbDeviceOpenFailed", "USB Device Open Failed"};
inline constexpr ErrorDef kUsbDeviceNoPermission{
    kDomainService, 0x044e, "kUsbDeviceNoPermission", "USB Device Access Denied"};
inline constexpr ErrorDef kUsbDeviceDescriptorFailed{
    kDomainService, 0x044f, "kUsbDeviceDescriptorFailed", "USB Device Descriptor Failed"};
inline constexpr ErrorDef kUsbDeviceConfigFailed{
    kDomainService, 0x0450, "kUsbDeviceConfigFailed", "USB Device Config Descriptor Failed"};
inline constexpr ErrorDef kUsbInterfaceClaimFailed{
    kDomainService, 0x0456, "kUsbInterfaceClaimFailed", "USB Interface Claim Failed"};
inline constexpr ErrorDef kUsbEndpointNotFound{
    kDomainService, 0x0458, "kUsbEndpointNotFound", "USB Bulk Endpoint Not Found"};
inline constexpr ErrorDef kUsbInterfaceNotSupported{
    kDomainService, 0x0459, "kUsbInterfaceNotSupported", "USB Interface Not Supported"};
inline constexpr ErrorDef kUsbTransferSubmitFailed{
    kDomainService, 0x0460, "kUsbTransferSubmitFailed", "USB Transfer Submit Failed"};
inline constexpr ErrorDef kUsbTransferIOError{
    kDomainService, 0x0461, "kUsbTransferIOError", "USB Transfer I/O Error"};
inline constexpr ErrorDef kUsbTransferTimeout{
    kDomainService, 0x0462, "kUsbTransferTimeout", "USB Transfer Timeout"};
inline constexpr ErrorDef kUsbTransferOverflow{
    kDomainService, 0x0463, "kUsbTransferOverflow", "USB Transfer Buffer Overflow"};
inline constexpr ErrorDef kUsbTransferPipeError{
    kDomainService, 0x0464, "kUsbTransferPipeError", "USB Transfer Pipe/Stall Error"};
inline constexpr ErrorDef kUsbTransferCancelled{
    kDomainService, 0x0465, "kUsbTransferCancelled", "USB Transfer Cancelled"};
inline constexpr ErrorDef kUsbTransferNotComplete{
    kDomainService, 0x0466, "kUsbTransferNotComplete", "USB Transfer Not Complete"};
inline constexpr ErrorDef kUsbSessionNotActivated{
    kDomainService, 0x046a, "kUsbSessionNotActivated", "USB Session Not Activated"};
inline constexpr ErrorDef kUsbSessionOffline{
    kDomainService, 0x046c, "kUsbSessionOffline", "USB Device Disconnected"};
inline constexpr ErrorDef kUsbSessionSendQueueFull{
    kDomainService, 0x046d, "kUsbSessionSendQueueFull", "USB Send Queue Full"};
inline constexpr ErrorDef kUsbSessionStoppedByUser{
    kDomainService, 0x046e, "kUsbSessionStoppedByUser", "USB Session Stopped By User"};
inline constexpr ErrorDef kUsbContextInitFailed{
    kDomainService, 0x0474, "kUsbContextInitFailed", "USB Context Init Failed"};
inline constexpr ErrorDef kUsbEventLoopFailed{
    kDomainService, 0x0475, "kUsbEventLoopFailed", "USB Event Loop Failed"};

}  // namespace service

// -----------------------------------------------------------------------------
// Domain 0x20 — ps_client (7 codes, verified external_sdk 0x16054)
// -----------------------------------------------------------------------------
namespace client {

inline constexpr ErrorDef kNotSupported{kDomainClient, 0x0001, "kNotSupported", "Not Supported"};
inline constexpr ErrorDef kInvalidParam{kDomainClient, 0x0002, "kInvalidParam", "Invalid Param"};
inline constexpr ErrorDef kInvalidClientState{
    kDomainClient, 0x0003, "kInvalidClientState", "Invalid Client State"};
inline constexpr ErrorDef kInternalError{kDomainClient, 0x0004, "kInternalError", "Internal Error"};
inline constexpr ErrorDef kNetworkError{kDomainClient, 0x0005, "kNetworkError", "Network Error"};
inline constexpr ErrorDef kRpcError{kDomainClient, 0x0006, "kRpcError", "RPC Error"};
inline constexpr ErrorDef kNetworkDisconnect{
    kDomainClient, 0x0007, "kNetworkDisconnect", "Network Disconnect"};

}  // namespace client

// -----------------------------------------------------------------------------
// Domain 0x21 — ps_pico_connect::error (6 codes, verified external_sdk 0xb3b8)
// -----------------------------------------------------------------------------
namespace pico_connect {

inline constexpr ErrorDef kParseJsonToMessageFailed{
    kDomainPicoConnect, 0x03e9, "kParseJsonToMessageFailed", "Parse Json To Message Failed"};
inline constexpr ErrorDef kProtobufError{
    kDomainPicoConnect, 0x03ea, "kProtobufError", "Protobuf Error"};
inline constexpr ErrorDef kInvalidEventType{
    kDomainPicoConnect, 0x03ed, "kInvalidEventType", "Invalid Event Type"};
inline constexpr ErrorDef kInvalidEventContents{
    kDomainPicoConnect, 0x03ee, "kInvalidEventContents", "Invalid Event Contents"};
inline constexpr ErrorDef kMemoryError{kDomainPicoConnect, 0x03ef, "kMemoryError", "Memory Error"};
inline constexpr ErrorDef kInvalidParam{
    kDomainPicoConnect, 0x03f0, "kInvalidParam", "Invalid Param"};

}  // namespace pico_connect

}  // namespace errors

// Exact upstream mapping verified at ps_server 0x10003680c:
//   0             -> kDisconnectByPeer (0x100003ef)
//   0x44d..0x475  -> specific kUsb* Result
//   other 1100..1199 -> Result(0x10, code, "USB Transport Error")
//   outside range -> Result(0x10, code, "Transport Error")
Result TransportErrorCodeToResult(int32_t transport_err);

// Complete registry of all 138 verified upstream ErrorDef entries.
std::span<const ErrorDef> AllErrorDefs() noexcept;

}  // namespace openpico::common
