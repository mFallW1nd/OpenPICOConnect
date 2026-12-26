# KB-05: RPC Wire Framing, Local Client IPC & Switch Protocol (`ps_rpc` / `Switch*`)

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_PROTO`)
- **Source Work-Package:** `WP-4` (Author: `re-rpc` · Independent Verifier: `re-verifier-core` — **PASS**, 100% cross-verified against WP-1 protos)
- **Verified Binaries (`v20.6.7.8` arm64 slices):** `ps_server`, `libps_pico_connect_external_sdk.dylib`, `libps_base.svc.dylib`, `libpico_connect_core.dylib`

---

## 1. Three Multiplexed Protocol Layers (`VERIFIED_BINARY`)

All control and signaling traffic rides over the universal 5-byte outer transport framing `[uint8_t ch][be32 len][payload]` (`1 <= len <= 32 MiB`, see [KB-03](03-transport-and-usb-aoa.md)), split into three distinct layers:

| Layer | Transport & Channel | Inner Framing | Payload | Role |
|---|---|---|---|---|
| **A — Control RPC (`ps_rpc::Rpc`)** | Local IPC (`ch = 0`) & Peer TCP3/USB2 (`ch = 0`, permanently reserved) | 1 B (`0x10`/`0x30`/`0x40`) or 2 B (`0x2000 \| cmd_id`) | `ps_rpc::Request`, `Response`, or typed Notify proto | Peer connect/disconnect, `KeepAlive`, `ClockSync`, Switch channel alloc/release, local IPC registration |
| **B — Switch Channel (`SwitchConnectionManager`)** | Peer TCP3/USB2 (`ch = 1..254`, negotiated per `switch_type`) | **NONE (bare protobuf!)** | `ps_rpc::EventMessage` | Persistent bidirectional control events (`"PICOConnect"` or `"PDC"`) |
| **C — Session EventStream (`EventStreamImpl`)** | Peer TCP3/USB2 (`ch = 1..254`, negotiated in `SessionParam`) | **`ps_rpc::EventServer`** (`0x20C9` Notify / `0x30` `0x65` Req) | `ps_rpc::EventMessage` | Real-time tracking/poses, FOV/IPD, controller buttons/haptics, MR events, ABR QoS samples |

> [!WARNING]
> **Critical Framing Distinction (`PIT-WIRE-02`):** Channel `0` and EventStream (`ch = E`) carry `ps_rpc::Rpc` framing headers, whereas Switch Channels (`ch = S`) carry **bare serialized `ps_rpc::EventMessage` protobufs with ZERO `ps_rpc::Rpc` header byte**.

---

## 2. `ps_rpc::Rpc` Inner Envelope, `cmd_id` Tables & Routing Rule (`VERIFIED_BINARY`)

### 2.1 Header Byte Layout (`external_sdk:0x1f030..0x20120`, `ps_server:0x1001f8880`)

| `byte[0]` | `msg_type` (`>>4`) | Kind | Wire Layout | Semantics |
|---|---:|---|---|---|
| `0x10` | `1` | **Raw** | `[0x10][raw_bytes...]` | Raw pass-through |
| `0x20..0x2F` | `2` | **Notify** | `[uint16_t BE = 0x2000 \| (cmd_id & 0x0FFF)][proto_bytes...]` | One-way push (`12-bit cmd_id`: `((b[0] & 0x0F) << 8) \| b[1]`) |
| `0x30` | `3` | **Request** | `[0x30][serialized ps_rpc::Request { cmd_id, request_id, body }]` | Correlated RPC request |
| `0x40` | `4` | **Response** | `[0x40][serialized ps_rpc::Response { request_id, error_code, body }]` | Correlated RPC response |

- **`request_id`:** Initialized uniformly in **`[1, 10000]`** via `minstd_rand` seeded from `/dev/urandom`, then post-incremented.
- **`ps_rpc::Rpc` Error Codes:** `0` OK · `-1` RPC not running · `-2` stopped while in flight · `-3` transport send failed · `-5` request timeout · `-6` duplicate `request_id` · `-7` incoming request proto parse failed · `-8` incoming response proto parse failed.
- **Verified `EventMessage.event_type` Convention (`Descriptor::name()`):** Always the **unqualified short protobuf message name** (e.g., `"StartDisplayStreamingRequest"`), **NOT** package-qualified `full_name()`. Only two non-proto wrapper strings exist for OpenXR sync RPC forwarding over `ch=0` `cmd_id=0xC9`: **`"PICOConnectRequest"`** and **`"PDCRequest"`**.

### 2.2 Exhaustive `cmd_id` Tables (All 4 RPC Services)

| Service | `cmd_id` (Hex / Dec) | Kind | Method | Payload Proto(s) | Timeout / Period |
|---|---:|---|---|---|---|
| **`StreamingServer`** (Peer `ch=0`) | `0x065` / `101` | Req | `ConnectToPeerService` | `ConnectPeerService{Req,Resp}` | `100 ms` |
| | `0x066` / `102` | Req | `DisconnectFromPeerService` | `DisconnectPeerService{Req,Resp}` | — |
| | `0x0C9` / `201` | Req | `ProcessServiceRequest` | `EventMessage` <-> `EventMessage` | `500 ms` (`Allocate/ReleaseSwitchChannelEvent`, OpenXR req) |
| | `0x0CA` / `202` | Ntf | `ProcessServiceNotify` | `EventMessage` | — |
| | `0x3E9` / `1001` | Req | `CompatibleConnectToPeerService` | `CompatibleConnectPeerService{Req,Resp}` | Legacy compat |
| | `0x7D1` / `2001` | Req | `CompatibleCreateSession` | `CreateSession{Req,Resp}` | Legacy compat |
| | `0x7D2` / `2002` | Req | `CompatibleUpdateSessionState` | `UpdateSessionState{Req,Resp}` | Legacy compat |
| | `0x7D3` / `2003` | Ntf | `CompatibleUpdateClientInfo` | `CompatibleUpdateClientInfoNotify` | Legacy compat |
| | `0x7D4` / `2004` | Ntf | `CompatibleProcessServiceEvent` | `CompatibleServiceEventNotify` | Legacy compat |
| | `0xBB9` / `3001` | Req | `KeepAlive` | `KeepAlive{Req,Resp}` | Period `1000 ms`, timeout **`5000 ms`** |
| | `0xBBA` / `3002` | Req | `ClockSync` | `ClockSync{Req,Resp}` | NTP 4-ts (`t1/t2/t3_us`) |
| **`StreamingPeerClient` / `StreamingClient`** (Local IPC `ch=0`) | `0x3E9` / `1001` | Req | `ConnectToService` (C->S) | `ConnectToService{Req,Resp}` | `500 ms` |
| | `0x3EA` / `1002` | Req | `DisconnectFromService` (C->S) | `DisconnectFromService{Req,Resp}` | `100 ms` |
| | `0x7D1` / `2001` | Req | `ProcessClientRequest` (C->S) | `EventMessage` <-> `EventMessage` | OpenXR sync RPC |
| | `0x7D3` / `2003` | Ntf | `ProcessNotifyEvent` (Bi) | `EventMessage` | Primary IPC event push |
| | `0xBB9` / `3001` | Req | `DisconnectClient` (S->C) | `DisconnectClient{Req,Resp}` | Server kick |
| | `0xBBA` / `3002` | Req | `ProcessClientRequest` (S->C) | `EventMessage` <-> `EventMessage` | — |
| **`EventServer`** (EventStream `ch=E`) | `0x065` / `101` | Req | `ProcessRequestEvent` | `EventMessage` <-> `EventMessage` | Unused on macOS |
| | `0x0C9` / `201` | Ntf | `ProcessNotifyEvent` (`0x20C9`) | `EventMessage` | High-rate tracking/haptics/QoS |

---

## 3. Local Client <-> Daemon IPC (`VERIFIED_BINARY`)

- **Endpoints:**
  1. Primary POSIX (`TransportType = 7` `local_stream`): **`/tmp/pico_connect_pipe`** (`LocalEndpoint = "pico_connect_pipe"`, server `unlink()` + `SO_SNDBUF/RCVBUF = 1 MiB` + `listen(128)`, `ch = 0`, 5-B framing).
  2. TCP Variant (`StreamingTcpClientImpl`, `TransportType = 0`): **`127.0.0.1:54000`** (`0xd2f0`).
- **Handshake:** Client generates 8-char random `client_id`, connects, sends `ConnectToServiceReq` (`cmd_id = 0x3E9`, `500 ms`, `client_version = "2.5.6.7"`, `client_description = <role>`). No auth token; no local keepalive (liveness via Unix socket EOF -> `ps_client::kNetworkDisconnect` `0x20000007`).
- **6 Registered `client_description` Roles:**
  - `SwitchPicoConnectExternal` (`switch_type = "PICOConnect"`): `"PICOConnectExternal"` (desktop app singleton), `"SteamVRDriver"` (driver slot), `"OpenXRRuntimeApp"` (shares driver slot; enables `"PICOConnectRequest"`).
  - `SwitchPDCExternal` (`switch_type = "PDC"`): `"StreamingControl"`, `"StreamingSceneRender"`, `"OpenXRRuntimeEngine"` (enables `"PDCRequest"`).
- **`PICOConnectExternal` JSON <-> Protobuf Bridge (`external_sdk:0x5898..0x9e20`):**
  - App -> `ps_server`: `UnConnectJsonCommandEvent` passes raw string directly; all other `SendJsonEvent` calls parse JSON via `JsonStringToMessage` into protobuf. Binary fast-paths bypass JSON for `InputDeviceEvent`, `MouseCursorStyleEvent`, `SubmitVideoFramesEvent`, `ClipboardUpdateEvent`, `PCHRequestEvent`, `PCHActiveEvent`.
  - `ps_server` -> App: Binary fast-path callbacks for `MotionEvent`, `XRShellInputButtonEvent`, `InputDeviceEvent`, `ControllerButtonEvent`, `PCHEnableEvent`, `PCHActiveEvent`, `ClipboardUpdateEvent`, `UsbFaultEvent`, `ToggleVirtualKeyboardEvent`; all others converted via `MessageToJsonString`.

---

## 4. Switch Channel Handshake, Control Routing & `EventStream` (`VERIFIED_BINARY`)

### 4.1 Bidirectional Switch Channel Allocation (`SwitchConnectionManager`)
1. Local side calls `PeerServiceConnection::ApplyForChannel` (`1..254`) and sends `ch = 0` `ProcessServiceRequest` (`cmd_id = 0xC9`, `500 ms`) containing `EventMessage("AllocateSwitchChannelEvent", { switch_type, channel_id: local_ch })`.
2. Remote stores `proxy.remote_channel_id = local_ch` and replies `Result(kOk)`. Both ends perform this independently; once paired, `SendToConnection` sends **bare** `ps_rpc::EventMessage` directly to `proxy.remote_channel_id`.
3. Teardown sends `ReleaseSwitchChannelEvent` over `ch = 0` (`cmd_id = 0xC9`) and releases `local_ch`.

### 4.2 `SwitchPicoConnectExternal` Routing Highlights
- **App -> `ps_server` (`0x100088b40`):**
  - `InitializePICOConnectInfoEvent`: caches app info & config JSON, broadcasts compat/state to prepared HMDs.
  - `ConnectToExternalDeviceResponse`: transitions `kConnecting -> kConnected` (or `kIdle`), injects audio config, updates HMD & SteamVR state.
  - `StartDisplayStreamingResponse` / `ChangeDisplayStreamingParamResponse`: configures `StreamingSessionExternal` -> builds local `SessionParam` (Audio+EventStream+Video+UdpProbe) -> sends `SetStreamingSessionParamRequest` to HMD.
  - `ChangeConfigEvent`: updates audio (`ChangeAudioConfig`), SteamVR/driver params, and forwards to HMD.
  - `SubmitVideoFramesEvent`: routed directly to local `StreamingSessionExternal::SubmitVideoFrames`.
  - `DynamicCommandEvent`: intercepts `"pc_admin_registry"` & `"pc_capture_server"` (unsupported on macOS) and `"pc_steamvr"`, forwarding unrecognized commands to HMD.
  - All display (`*Display*`, `*VirtualDisplay*`, `*PrivacyMode*`), input (`InputDeviceEvent`, `MouseCursorStyleEvent`, `MultiMotionEvent`), clipboard/PCH, and tracking/SteamVR control events forward to target HMD when `state == kConnected (3)`.
- **HMD -> `ps_server` (`0x1000ba108`):**
  - `ApplyConnectPermissionRequest`: validates token against cached config JSON & replies `ApplyConnectPermissionResponse` directly.
  - `ConnectToExternalDeviceRequest`: sets `kConnecting (2)`, attaches local/peer detector addresses, forwards to Desktop App.
  - `SetStreamingSessionParamResponse`: calls `SetRemoteSessionParam` (starts audio, video, UDP probe, and binds EventStream `ch = E`).
  - `DisconnectFromPeerDeviceRequest`: resets session, sends `DynamicCommandEvent{"command":"pc_peer_disconnecting"}` + `DisconnectFromPeerDeviceRequest` to Desktop App, broadcasts `kIdle`, replies ack.
  - `DynamicCommandEvent`: intercepts **`"streaming_qos_sample"`** (ABR QoS) and **`"hmd_screen_state"`** (`screen_on == false` -> sets `audio.bypass = true` via `ChangeAudioConfig`), forwarding others to App.
  - `UpdateDesktopStreamingStatisticsEvent`: enriches `gpu_device_type` from encoder name before forwarding to App.
  - All display/input/clipboard/battery/HMD-event messages pass through to Desktop App; SteamVR requests manage Driver + `SetStreamingSessionParamRequest`.
- **`SwitchPDCExternal` (`switch_type = "PDC"`):** Mirrors the same pattern for `SelectDeviceEvent`, `StartHubService`/`StopHubService`, `StartStreaming`/`StopStreaming`, bare `SessionParam` negotiation, and `"PDCRequest"` OpenXR sync RPCs.

### 4.3 `EventStreamImpl` (`ch = E`) Wire Format
- Negotiated via `SessionParam.event_streams[0]` on the **same reliable peer TCP3/USB2 connection** (`kSendAndReceive = 3`, **NOT UDP**).
- One-way notify frame (zero RTP header):
  ```text
  [uint8_t remote_event_ch][be32 payload_len][0x20 0xC9][serialized ps_rpc::EventMessage]
  ```
- Carries high-frequency HMD -> PC poses/tracking (`DevicePoseEvent`, `ViewLocationsEvent`, `FovChangedEvent`, `IpdChangedEvent`, `ControllerButtonEvent`, `ControllerStateEvent`, `Hand/Body/Eye/Face/Motion` tracking, `FinishPresentEvent`, `SpatialEventData`, `DynamicCommandEvent("streaming_qos_sample")`) and PC -> HMD haptics (`ControllerVibrationEvent`).

---

## 5. End-to-End Signaling Flow (`VERIFIED_BINARY`)

```mermaid
sequenceDiagram
    participant App as Desktop App (libpico_connect_core)
    participant Svc as ps_server (SwitchPicoConnectExternal)
    participant HMD as PICO VR Headset

    App->>Svc: connect /tmp/pico_connect_pipe [ch=0]
    App->>Svc: [ch=0][0x30] ConnectToServiceReq (0x3E9, "PICOConnectExternal", "2.5.6.7")
    Svc-->>App: [ch=0][0x40] ConnectToServiceResp (result=0)
    Svc->>App: [ch=0][0x27D3] ManualDetectInfoEvent + RemoteConfigChangedEvent
    App->>Svc: [ch=0][0x27D3] InitializePICOConnectInfoEvent (app_info + config_json)

    Svc->>HMD: Outbound Wi-Fi TCP3 connect (or USB2 bulk) + KeepAlive (ch=0, 0xBB9, 1s/5s)
    HMD->>Svc: [ch=0][0x30] ConnectToPeerService (0x065, HMD sole initiator, 100ms)
    Svc-->>HMD: [ch=0][0x40] ConnectPeerServiceResp + ClockSync (0xBBA) + AllocateSwitchChannelEvent (0xC9, ch=S)

    HMD->>Svc: [ch=S bare] ApplyConnectPermissionRequest (token)
    Svc-->>HMD: [ch=S bare] ApplyConnectPermissionResponse (kIdle, app_info, config)
    HMD->>Svc: [ch=S bare] ConnectToExternalDeviceRequest
    Svc->>App: [ch=0][0x27D3] ConnectToExternalDeviceRequest
    App->>Svc: [ch=0][0x27D3] ConnectToExternalDeviceResponse (kConnected)
    Svc->>HMD: [ch=S bare] ConnectToExternalDeviceResponse + UpdateDeviceStateEvent (kConnected)

    HMD->>Svc: [ch=S bare] StartDisplayStreamingRequest
    Svc->>App: [ch=0][0x27D3] StartDisplayStreamingRequest
    App->>Svc: [ch=0][0x27D3] StartDisplayStreamingResponse
    Svc->>HMD: [ch=S bare] SetStreamingSessionParamRequest (Audio, Video, EventStream ch=E, UdpProbe)
    HMD-->>Svc: [ch=S bare] SetStreamingSessionParamResponse (remote channels)
    Note over App,HMD: Active Streaming: Video[ch=V] + Audio[ch=A] + EventStream[ch=E, 0x20C9] + Input/Stats[ch=S bare]
```
