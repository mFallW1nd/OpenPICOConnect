# KB-02: Protobuf Schemas (`ps_rpc` / `service_detector`) & `libps_common` Wire Models

- **Status:** `VERIFIED` (`VERIFIED_PROTO`, `VERIFIED_BINARY`)
- **Source Work-Package:** `WP-1` (Author: `unpacker` · Independent Verifier: `re-verifier-core` — **PASS**)
- **Verified Binaries (`v20.6.7.8` arm64 slices):**
  - `ps_server` (27 `descriptor_table_*`: 25 PICO + 2 Google)
  - `libps_pico_connect_external_sdk.dylib` (30 `descriptor_table_*`: 25 PICO + 5 Google)
  - `libps_common.app.dylib` & `libps_common.svc.dylib` (1,506 defined symbols each; 0 functional diffs)

---

## 1. Lossless Protobuf Schema Recovery (`VERIFIED_PROTO`)

### 1.1 Extraction & Equivalence Proof
- Parsed Mach-O `LC_SYMTAB` and `LC_SEGMENT_64` across all 5 core slices: `ps_server` and `libps_pico_connect_external_sdk.dylib` contain all embedded `FileDescriptorProto` blobs (`descriptor_table_protodef_*`); `libps_common`, `libps_base`, and `libpico_connect_core` embed **0** descriptor tables.
- **Cross-Binary Parity:** All **24 overlapping PICO `.proto` blobs** are byte-for-byte identical (matching SHA-256) between `ps_server` and `libps_pico_connect_external_sdk.dylib`. Adding the 2 binary-unique files (`service_detector/broadcast_message.proto` in `ps_server`; `ps_rpc/streaming/passthrough/fb_passthrough.proto` in `external_sdk`) yields **26 unique PICO `.proto` files** (`337` top-level messages, `35` top-level enums, all **`proto3`**, `0` gRPC `service` blocks — RPCs use manual `cmd_id` envelopes over `ps_rpc/request_base.proto`).
- **Compiler & Descriptor Equivalence Gate:** Compiled all 26 `.proto` files together with `protoc 29.3` (exit `0`, 0 errors/warnings) and structurally diffed recompiled `FileDescriptorProto`s against the raw binary blobs: **26 / 26 IDENTICAL (`mismatches = 0`)**.
- **Linux-Ready Enum Fields Already Present Upstream:**
  - `ps_rpc::GraphicsImageType::vulkan_memory_fd = 20002` (`ps_rpc/streaming/common.proto`)
  - `ps_rpc::pico_connect::InputDeviceType::kInputDeviceKeyboardUInput = 4` (`ps_rpc/pico_connect/desktop.proto`)

### 1.2 Complete 26-File `.proto` Catalog

| `.proto` Path | Package | Msgs | Enums | Raw B | SHA-256 (12) | Source | Key Wire Types |
|---|---|---:|---:|---:|---|---|---|
| `service_detector/broadcast_message.proto` | `ps_service` | 1 | 0 | 126 | `cadaffd49844` | `ps_server` | `BroadcastMessage { password, id, port }` |
| `ps_rpc/request_base.proto` | `ps_rpc` | 2 | 0 | 170 | `4f6c96b7694c` | both | `Request { cmd_id, request_id, body }`, `Response { request_id, error_code, body }` |
| `ps_rpc/common.proto` | `ps_rpc` | 3 | 4 | 719 | `0fdc9f6e1228` | both | `ConnectionType`, `DeviceType`, `SideType`, `StreamingServiceType`, `Result`, `DeviceInfo`, `ServiceInfo` |
| `ps_rpc/client.proto` | `ps_rpc` | 6 | 0 | 605 | `49969d189dad` | both | `ConnectToService{Req,Resp}`, `DisconnectFromService{Req,Resp}`, `DisconnectClient{Req,Resp}` |
| `ps_rpc/event/event.proto` | `ps_rpc` | 1 | 0 | 114 | `8cbbc6325172` | both | `EventMessage { event_id, event_type, contents }` |
| `ps_rpc/service.proto` | `ps_rpc` | 14 | 0 | 1,749 | `c9900a011452` | both | `ConnectPeerService*`, `CompatibleConnectPeerService*`, `KeepAlive*`, `ClockSync{Req,Resp}`, `{Allocate,Release}SwitchChannelEvent` |
| `ps_rpc/session.proto` | `ps_rpc` | 14 | 2 | 2,576 | `0813dafead8e` | both | `Direction`, `SessionState`, `ConnectionConfig`, `PackageConfig`, `RtpParam`, `{Audio,Video}CodecConfig`, `{Audio,Video,Event}Stream`, `UdpProbeParam`, `SessionParam`, `CreateSession*`, `UpdateSessionState*` |
| `ps_rpc/pico_connect/pico_connect.proto` | `ps_rpc.pico_connect` | 43 | 3 | 7,290 | `1adb9112f2bf` | both | `ListOperationType`, `PICOConnectStateType`, `StreamingContentType`, pairing/connect/disconnect, `SetStreamingSessionParam*`, `ChangeConfigEvent`, `ChangeAudioStreamParamEvent`, stats, `UsbFaultEvent`, `RemoteConfig*`, `ClipboardUpdateEvent`, `PCH*` |
| `ps_rpc/pico_connect/desktop.proto` | `ps_rpc.pico_connect` | 42 | 6 | 6,782 | `e13be255e987` | both | `DisplayType`, `TouchEventType`, `MultiMotion*`, `MouseCursorStyle`, `InputDeviceType` (`kInputDeviceKeyboardUInput = 4`), display detect/launch/virtual-display/close/privacy, input/cursor/clipboard |
| `ps_rpc/pico_connect/steamvr.proto` | `ps_rpc.pico_connect` | 30 | 2 | 2,949 | `f17967a0bcaa` | both | `SteamVRState`, `SteamVRAppOperation`, SteamVR driver/streaming/app control, pose/tracker adjustment, body tracker, `ClockSyncStatsEvent` |
| `ps_rpc/pdc/pdc.proto` | `ps_rpc.pdc` | 5 | 1 | 687 | `07fd0b255620` | both | `HMDDeviceStateType`, `SelectDeviceEvent`, `UpdateHMDStateEvent`, `UpdateStreamingStateEvent`, `{Start,Stop}Streaming` |
| `ps_rpc/pdc/hub_service.proto` | `ps_rpc.pdc` | 6 | 1 | 557 | `8ccddca6f5ca` | both | `HubServiceStateType`, `{Start,Stop}HubService`, `UpdateHubServiceStateEvent`, `MetricsDataEvent`, `DynamicCommandEvent` |
| `ps_rpc/openxr_runtime/openxr_runtime.proto` | `ps_rpc.openxr_runtime` | 3 | 1 | 602 | `9f47e02e36fa` | both | `OpenXrAppOperation`, `{Start,Stop}OpenXRStreaming`, `UpdateOpenXrAppEvent` |
| `ps_rpc/streaming/streaming.proto` | `ps_rpc` | 0 | 0 | 307 | `1d3a8f154ef9` | both | Umbrella `import public` aggregator for streaming/common, tracking, and MR |
| `ps_rpc/streaming/common.proto` | `ps_rpc` | 36 | 1 | 5,276 | `d7138b45932c` | both | `GraphicsImageType` (`vulkan_memory_fd = 20002`), `Pose`, `DevicePose`, `Controller*`, `Fov*`, `Ipd*`, `ImageProcessingParam`, `PresentEvent`, `VideoFrame`, `VideoFrameExtension*`, `StreamingDebugOptionsEvent`, `DeviceBatteryVolume` |
| `ps_rpc/streaming/body_tracking.proto` | `ps_rpc` | 9 | 0 | 1,554 | `f5ccbce412c2` | both | Body joint locations/velocities/accelerations |
| `ps_rpc/streaming/eye_tracking.proto` | `ps_rpc` | 5 | 0 | 1,494 | `0226d1a28f13` | both | `EyeTrackingDataKHR`, `EyeTrackingDataPICO`, `EyeGazeData2D`, `EyeTrackingDataEvent` |
| `ps_rpc/streaming/face_tracking.proto` | `ps_rpc` | 2 | 0 | 390 | `9ff2940cbcce` | both | Face tracking blendshapes/events |
| `ps_rpc/streaming/hand_tracking.proto` | `ps_rpc` | 8 | 0 | 1,332 | `a2cd83ba0235` | both | `HandJointLocations`, `HandJointVelocity`, `HandInteractionState` |
| `ps_rpc/streaming/motion_tracking.proto` | `ps_rpc` | 13 | 2 | 1,642 | `74eda4bc9ab8` | both | PICO Motion Tracker poses/velocities/calibration |
| `ps_rpc/streaming/mr/mr.proto` | `ps_rpc` | 26 | 0 | 4,254 | `3c2e700bdb37` | both | Mixed reality provider lifecycle & RPCs |
| `ps_rpc/streaming/mr/pico_scene_capture.proto` | `ps_rpc` | 3 | 0 | 380 | `f051bfba7c49` | both | MR scene capture provider |
| `ps_rpc/streaming/mr/pico_spatial_anchor.proto` | `ps_rpc` | 7 | 1 | 938 | `292fec6116bf` | both | Spatial anchor creation/location/persistence |
| `ps_rpc/streaming/mr/pico_spatial_mesh.proto` | `ps_rpc` | 1 | 1 | 473 | `1b4d7e7f7c04` | both | Spatial mesh provider |
| `ps_rpc/streaming/mr/pico_spatial_sensing.proto` | `ps_rpc` | 39 | 6 | 8,143 | `2b10edcffc28` | both | Spatial entities, 2D/3D bounding boxes, semantic labels, sensing queries |
| `ps_rpc/streaming/passthrough/fb_passthrough.proto` | `ps_rpc` | 18 | 4 | 3,200 | `e7a2c239732e` | `external_sdk` | Meta/FB-compatible passthrough layers & styles |

*(Well-known imports `google/protobuf/{any,descriptor,source_context,type,wrappers}.proto` are standard upstream protobuf definitions.)*

---

## 2. `libps_common.app.dylib` vs `libps_common.svc.dylib` Diff (`VERIFIED_BINARY`)

- **Defined Symbols:** `1,506` vs `1,506` (`0` added, `0` removed; `1,247/1,247` named functions identical).
- **Only Difference:** Compile-time `__FILE__` string prefix passed to `ps_base::LogMessage::Create` (`_deps/streaming_service-src/ps_common/src/...` in `desktop_capture` vs `streaming_service/ps_common/src/...` in `streaming_service`). Both copies are **100% behaviorally identical**.
- **No Embedded Version/Region Constants:** `libps_common` contains no hardcoded app version or `CN`/`GLOBAL` region strings. `DeviceInfo::ToString()` (`0x12200`) masks `device_id` via `DesensitizationHelper::Desensitize` iff `device_os_type == "Android"`.

---

## 3. Enum Tables & Critical `ps_common` <-> `ps_rpc` `+1` Shifts (`VERIFIED_BINARY`)

> [!WARNING]
> **Critical Wire Compatibility Trap (`PIT-WIRE-01`):** Four enums (`DeviceType`, `SideType`, `DeviceTrackingOrigin`, and `SessionStateType`) have **different numeric values** between C++ `ps_common::*` and Protobuf `ps_rpc::*` (`+1` shift). Verified directly in `ps_rpc::cvt::Convert` (`ps_server`).

| Enum | C++ `ps_common::*` Values | Protobuf `ps_rpc::*` Mapping |
|---|---|---|
| `ConnectionType` | `0=Undefined`, `1=Udp`, `2=Tcp`, `3=Usb` (`0x06184`, `@0x38498`) | **1:1 identity** (`ps_server:0x1001fbe68`) |
| `Direction` | `0=Undefined`, `1=Send`, `2=Receive`, `3=SendAndReceive` (`ReverseDirection @0x061ac`: `1<->2, 3->3`) | **1:1 identity** (`ps_server:0x1001ff424`) |
| `PackageType` | `0=Undefined`, `1=Rtp`, `2=Raw`, `3=Dynamic`, `4=DynamicExtension` | **1:1 identity** (`ps_server:0x1001ff58c`) |
| `AudioCodecType` | `0=Undefined`, `1=Pcm` | **1:1 identity** (`ps_server:0x1001ff650`) |
| `VideoCodecType` | `0=Undefined`, `1=H264`, `2=H265`, `3=AV1` | **1:1 identity** (`ps_server:0x1001ff72c`) |
| `VideoBitDepth` | `0=8Bit`, `1=10Bit` | **1:1 identity** (`ps_server:0x1001ff74c`) |
| `StreamingServiceType` | `0=MR`, `1=MRExternal` | **1:1 identity** (`ps_server:0x1001fbec0`) |
| `GraphicsImageType` | `0=Undef`, `10001=D3D11Texture`, `10002=D3D11SharedHandle`, `10003=D3D12Resource`, `20001=OpenGLESTexture`, **`20002=VulkanMemoryFd`**, `30001=CoreVideoPixelBuffer`, `30002=IOSurfaceId`, `-1=Invalid` | **1:1 numeric match** (`ps_server:0x1001fcfbc`/`0x1001fd008`; unknown -> `20001` on C++->proto, `-1` on proto->C++) |
| **`DeviceType`** | **`-1 (0xffffffff)=Undef`, `0=Head`, `1=HandController`, `2=View`, `3=HeadBackup`** | **SHIFTED +1:** `0=Undef, 1=Head, 2=HandController, 3=View, 4=HeadBackup` (`ps_server:0x1001fbe88`) |
| **`SideType`** | **`-1 (0xffffffff)=Undef`, `0=Left`, `1=Right`, `2=Both`** | **SHIFTED +1:** `0=Undef, 1=Left, 2=Right, 3=Both` (`ps_server:0x1001fbea4`) |
| **`DeviceTrackingOrigin`** | **`0=EyeLevel`, `1=FloorLevel`, `2=StageLevel`** | **SHIFTED +1:** `0=Undef, 1=Eye, 2=Floor, 3=Stage` (`ps_server:0x1001fce80`) |
| **`SessionStateType`** | **`0=kIdle`, `1=kTrying`, `2=kReady`, `3=kFinished`, `4=kError`** (`@0x38500`) | **SHIFTED +1:** `0=Undef, 1=Idle..5=Error` |
| `ColorModeType` | `0=kDefault`, `1=kREC2020`, `2=kHSV1_4`, `3=kNone` (`@0x387e8`) | Local `ImageProcessingParam` only |
| `AudioOutputType` | `0=HMD ("hmd")`, `1=Computer ("pc")`, `2=HMDAndComputer ("both")` (`@0x38808`) | JSON config string in `ChangeAudioConfig` |
| `PICOConnectConnectState` | `0=kPermitted`, `1=kRefused`, `2=kFinish`, `3=kError` (`@0x38820`) | Local / `ApplyConnectPermission*` |
| `HttpMethod` | `0=GET`, `1=POST`, `2=PUT`, `3=DELETE`, `4=PATCH`, `5=Custom` (`0x2c9ec`) | Internal HTTP client |
| `VideoFrameExtensionType` | `1=LayerInfo`, `2=TimeStatics`, `3=CodecInfo`, `4=View`, `5=DisplayInfo`, `6=AlphaBlend`, `7=PassthroughLayers`, `8=Depth`, `9=GazePoint2D`, `10=ExternalOffscreenFrameMetadata` | `ps_rpc::VideoFrameExtension` oneof tags `101..107` (see §4.2; `3/4/9` not in proto oneof) |

---

## 4. `libps_common` C++ Struct Layouts, Non-Zero Defaults & Semantics (`VERIFIED_BINARY`)

All offsets verified on ARM64 LP64 ABI (`sizeof(DataBuffer) = 0x20`, `sizeof(NetworkAddress) = 0x28`, `sizeof(std::string) = 0x18`).

### 4.1 Media, Stream & Session Models

- **`AudioCodecConfig`** (`0x10` B, `0x12eac`): `+0x00 codec_type` (`1=kPcm`), `+0x04 channels`, `+0x08 sample_depth`, `+0x0c sample_rate` (all `uint32_t`, default `0`).
- **`VideoCodecConfig`** (`0x2c` B, `0x13204`): `+0x00 codec_type`, `+0x04 codec_mode`, `+0x08 bit_depth`, `+0x0c width`, `+0x10 height`, `+0x14 bitrate_kbps`, `+0x18 fps`, `+0x1c color_format`, **`+0x20 bitrate_mode` (non-zero default `2`)**, `+0x24 bool slice_enabled`, `+0x28 uint32_t gop`.
- **`ConnectionConfig`** (`0x40` B, `0x05b90`): `+0x00 connection_type`, `+0x08 NetworkAddress addr`, `+0x30 direction`, **`+0x34 uint32_t role` (non-zero default `2`)**, `+0x38 uint32_t channel`.
- **`PackageConfig`** (`0x0c` B, `0x10064`): `+0x00 package_type`, **`+0x04 uint8_t rtp_param.payload_type` (non-zero default `0xff`)**, `+0x08 uint32_t rtp_param.ssrc`.
- **`AudioStream`** (`0x80` B, `0x05134`): `+0x00 DataBuffer stream_id` (max 31 B), `+0x20 AudioCodecConfig`, `+0x30 ConnectionConfig`, `+0x70 PackageConfig`.
- **`VideoStream`** (`0xd8` B, `0x08098`): `+0x00 DataBuffer stream_id`, `+0x20 DataBuffer description`, `+0x40 VideoCodecConfig`, `+0x70 ConnectionConfig`, `+0xb0 PackageConfig`, **`+0xbc uint32_t graphics_binding` (non-zero default `0xffffffff`)**, `+0xc4 render_width`, `+0xc8 render_height`, `+0xcc effective_width`, `+0xd0 effective_height`, `+0xd4 bool alpha_extension`.
- **`EventStream`** (`0x60` B, `0x10294`): `+0x00 DataBuffer stream_id`, `+0x20 ConnectionConfig`.
- **`EdgeCompressionConfig`** (`0x24` B, `0x061d0`): `+0x00 uint64_t original_width`, `+0x08 uint64_t original_height`, `+0x10 uint64_t edge_width`, `+0x18 uint64_t edge_height`, `+0x20 float compression`.
  - Valid iff `0.0f <= compression < 1.0f` (`CalculateCutVal @0x062f4`):
    ```c
    uint64_t cut_w = (uint64_t)((1.0f - compression) * (float)edge_width);
    uint64_t cut_h = (uint64_t)((1.0f - compression) * (float)edge_height);
    compressed_width  = original_width  - 2 * cut_w;
    compressed_height = original_height - 2 * cut_h;
    ```
- **`StreamParam`** (`0x58` B, `0x066c0`): dynamic arrays of `VideoStream` (`stride 0xd8`) and `AudioStream` (`stride 0x80`), plus `+0x30 EdgeCompressionConfig`.
- **`SessionParamImpl`** (`0x88` B, `0x0ca78`): vptr, `session_id_` (max 1023 B), `description_` (max 1023 B), `connection_type_`, plus vectors of `shared_ptr<{Audio,Video,Event}Stream>`.
- **`DriverMediaConfig`** (`0x0c` B, `0x0ba20`): `{ int32_t render_width, render_height, frame_rate }`.
- **`EventImpl`** (`0x38` B, `0x10c70`): vptr, `std::string event_type_`, `std::string contents_`.

### 4.2 `VideoFrame` & All 10 `VideoFrameExtension*` Subclasses

- **`VideoFrame`** (`0x60` B, `0x28dac`): `+0x00` `enable_shared_from_this` weak_ptr (`0x10` B), `+0x10 GraphicsImage` (`+0x00 uint32_t image_type` default `0xffffffff`, `+0x04 uint32_t io_surface_id`, `+0x08 uint64_t handle`), `+0x20 DataBuffer`, `+0x40 int64_t timestamp_ms`, `+0x48 uint32_t frame_index`, `+0x50 shared_ptr<VideoFrameExtensionList>`.

| Type ID | Class (`VideoFrameExtension*`) | `sizeof` | Key Fields & Non-Zero Defaults | `ps_rpc` Oneof Tag | Media Wire? |
|---:|---|---:|---|---:|:---:|
| `1` | `LayerInfo` (`0x2a130`) | `0x78` | `layer_index`, `pose`, `left_eye_pose`, `right_eye_pose`, `layer_frame_type`, `bounds` | `102` (`layer_info`) | Yes (28 B, see KB-06) |
| `2` | `TimeStatics` (`0x2a554`) | `0x20` | `pose_generated_tm_ns`, `capture_start_tm_ns`, `gpu_render_time_ns` | `101` (`time_statics`) | Yes (24 B) |
| `3` | `CodecInfo` (`0x2a8ac`) | `0x30` | `codec_type`, `frame_type`, `start_timestamp_ms`, `finish_timestamp_ms`, **`video_full_range_flag = -1`**, `color_standard`, `color_transfer`, `bit_depth` | *(none)* | Yes (16 B) |
| `4` | `View` (`0x2acb0`) | `0x20` | `texture_type`, `width`, `height`, `offset_x`, `offset_y` | *(none)* | No (local only) |
| `5` | `DisplayInfo` (`0x2afb4`) | `0x28` | `DataBuffer display_id` | `103` (`display_info`) | No (local RPC only) |
| `6` | `AlphaBlend` (`0x2b298`) | `0x20` | `environment_blend_mode`, `composition_layer_flags`, `use_alpha_blend_fb_extension` | `104` (`alpha_blend`) | Yes (17 B) |
| `7` | `PassthroughLayers` (`0x2b5e4`) | `0x20` | `vector<uint64_t> passthroughlayers` | `105` (`passthroughlayers`) | Yes (`4 + 8N` B) |
| `8` | `Depth` (`0x2bc98`) | `0x30` | `near_z`, `far_z`, `minz`, `maxz`, `vector<uint8_t> rawdata` | `106` (`depth`) | Yes (`20 + L` B) |
| `9` | `GazePoint2D` (`0x2c110`) | `0x10` | `float x`, `float y` | *(none)* | Yes (8 B) |
| `10` | `ExternalOffscreenFrameMetadata` (`0x2c360`) | `0xc0` | `left/right_view_pose_matrix[16]`, `center_{x,y,z}`, `depth_meters`, `ptw_single_point_aabb_{min,max}`, `producer_version`, `reprojection_mode_override`, `ptw_single_point_valid` | `107` (`external_offscreen_frame_metadata`) | No (local RPC only) |

### 4.3 Device, Tracking, Input & Config Models

- **Math & Tracking Primitives:** `Vector` (`0x0c` B: `x,y,z`), `Quaternion` (`0x10` B: `x,y,z,w`), `Pose` (`0x1c` B: `Quaternion` + `Vector`), `MotionParam` (`0x18` B: `velocity` + `acceleration`), `Bounds` (`0x10` B: `u_min,u_max,v_min,v_max`), `DevicePose` (`0x70` B: `device_type=-1, side_type=-1, active, timestamp_ns, position, rotation, linear, angular, location_flags`), `DeviceFovInfo` (`0x14` B: `side_type=-1, l,r,u,d`), `DeviceBattery` (`0x0c` B), `ControllerButton` (`0x24` B), `ControllerState` (`0x08` B), `ControllerVibration` (`0x10` B), `HmdStatisticsData` (`0x30` B), `EyeTrackingData` (`0xe8` B).
- **`InputDeviceEvent`** (`0x24` / 36 B, `0x28cfc`): `+0x00 int32_t type`, `+0x04 int32_t keycode`, `+0x08 bool down`, `+0x0c..+0x14 float rel_{x,y,z}`, `+0x18..+0x20 float abs_{x,y,z}`.
- **`VideoStreamStats`** (`0x40` B, `0x11c8c`): `+0x08 bitrate_kbps`, `+0x0c frame_rate`, `+0x18..+0x38` `encode`/`decode`/`capture`/`gpu_render`/`total` costs.
- **`ImageProcessingParam`** (`0x18` B, `0x11e90`): `{ float bright, saturation, contrast, gamma, sharpening; ColorModeType color_mode }`.
- **`DeviceInfo` (`0x60` B) / `ServiceInfo` (`0x50` B) / `ConnectionInfo` (`0xf0` B):** `ConnectionInfo` packs `connection_id`, `ConnectionType`, `DeviceInfo`, `ServiceInfo`, and `bool compatible`.
- **`RemoteConfigStore`** (`0x16e28`): Expects JSON `{ "data": { "settings": { ... } } }`, recursively flattens nested keys using **`|` (`0x7c`)** delimiter into `unordered_map<string, string>` (`nlohmann::json::dump()`), and additionally mirrors boolean leaves under `"CodeSwitchFlag"` into a dedicated `unordered_map<string, bool>` queried by `IsCodeSwitchEnabled(key, default_val)`.
- **`StreamingDebugManager`** (`0x08d58`): macOS stubs Windows registry loading to `0` (`500 ms` cooldown). `ApplyRegistryConfig(flags)` requires master enable bit **`0x02`**: `0x04` `video_save`, `0x08` `scene_panel_allowed`, `0x10` `monitor`, `0x20` `vrselfmode`, `0x40` `trace_body`, `0x80` `trace_face`, `0x100` `trace_controller`, `0x200` `trace_per_frame_performance`, `0x400` `trace_hand`.
- **`HttpRequest`** (`0x13b24`): default `GET (0)`, `10,000 ms` timeout, `follow_redirects = true`.

---

## 5. `ps_common::Result` & Error Code Registry (138 Constants, `VERIFIED_BINARY`)

### 5.1 Wire & Memory Encoding
- `sizeof(ps_common::Result) = 0x20` B (`0x137ac`):
  - `+0x00 uint32_t error_code_ = ((uint32_t)domain << 24) | (local_code & 0x00ffffff)`
  - `+0x08 std::string description_` (capped at **127 bytes**, `strnlen <= 0x7f`)
- Protobuf `ps_rpc::Result.result_code` (`int32`) carries the exact packed 32-bit `error_code_` (`0` == `kOk` `"Success"`).

### 5.2 Complete Domain Breakdown

| Domain | Prefix | Namespace | Count | Highlights & Verified Quirks |
|---:|---|---|---:|---|
| `0x00` | `0x00000000` | `ps_common::kOk` | 1 | `0x00000000` `"Success"` |
| `0x01` | `0x01xxxxxx` | `ps_engine::error` | 29 | Media/encoder/decoder (`1001..1008`, `1020..1022`, `1040..1044`) & audio device (`1500..1512`) |
| `0x10` | `0x10xxxxxx` | `ps_service::error` | 95 | General/RPC (`1..16`), connection/switch (`1001..1017`, `1090`), PICO Connect/streaming (`1018..1080`), USB transport (`1101..1141`, mapped by `TransportErrorCodeToResult @0x10003680c`: `0 -> kDisconnectByPeer 0x100003ef`; `0x44d..0x475` specific USB codes; other `1100..1199` -> `"USB Transport Error"`). **Verified duplicate:** `0x1000042a` is assigned to BOTH `kConnectToOldVersionDevice` and `kAudioDeviceModuleNotInited`! |
| `0x20` | `0x20xxxxxx` | `ps_client` | 7 | `1=kNotSupported`, `2=kInvalidParam`, `3=kInvalidClientState`, `4=kInternalError`, `5=kNetworkError`, `6=kRpcError`, `7=kNetworkDisconnect` |
| `0x21` | `0x21xxxxxx` | `ps_pico_connect::error` | 6 | `0x3e9=kParseJsonToMessageFailed`, `0x3ea=kProtobufError`, `0x3ed=kInvalidEventType`, `0x3ee=kInvalidEventContents`, `0x3ef=kMemoryError`, `0x3f0=kInvalidParam` |

*(Full per-constant hex table for all 138 codes is archived in verified `WP1_PROTO_AND_COMMON.md` §5.3.)*
