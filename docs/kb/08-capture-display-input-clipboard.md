# KB-08: Desktop Capture, Virtual Displays, Input, Clipboard & N-API Bridge

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_ENV`)
- **Source Work-Package:** `WP-7` (Author: `linux-platform-scout` · Independent Verifier: `re-verifier-app` — **PASS**, cross-checked against WP-1 & WP-4)
- **Verified Binaries (`v20.6.7.8` arm64 slices):**
  - `libpico_connect_core.dylib` (`844,960 B`, `44` C ABI exports, `6,476` symbols)
  - `addon_arm64.node` (`186,000 B`, `37` N-API exports, `39` `dlsym`s, `10+1` TSFNs)

---

## 1. Architecture, Threading & C ABI Contract (`44` Exports, `VERIFIED_BINARY`)

- **Queue Topology:** `Center` (serializes SDK callbacks & HMD control state), `BackgroundWorker` (async `remote_config.json` reload), `CaptureClient` (`QOS_CLASS_USER_INTERACTIVE`: displays, input injection, `100 ms` key-hold, `50 ms` cursor poll), per-display GCD `video_sample_queue_<did>`, and dedicated `EventTap` `CFRunLoop` thread.
- **Callback Registration (`10` exports, `7` required by `Initialize()` returning `-2` if any is null):**
  - **Required (7):** `SetConnectToServiceCallback(err, client_id)`, `SetDisconnectFromServiceCallback(err)`, `SetReceiveJsonEventCallback(type, json)`, `SetCaptureSourceSizeChangeCallback(w, h, id)`, `SetCaptureErrorStoppedCallback(id)`, `SetUpdateGPUUtilizationCallback(GPUUtilization*)`, `SetUpdateClipboardCallback(mime, tag, data, len)`.
  - **Optional (3):** `SetVirtualDisplayAddedCallback(internal_id, did)`, `SetVirtualDisplayRemovedCallback(ok, did)`, `SetPcUserActivityChangedCallback(s0, s1, u2, i3)`.
- **Remaining 34 C ABI Exports:**
  - Lifecycle/Perms (7): `Initialize` (`0` OK / `-1` already init / `-2` missing callback), `Finalize`, `SetLogPrefix`, `SetLogLevel`, `RequestScreenCapturePermission(reset)`, `GetClientId` *(unused by addon)*, `NotifyPcUserActivityChanged` *(unused)*.
  - Service/JSON IPC (3): `ConnectToService` (`/tmp/pico_connect_pipe`, `"PICOConnectExternal"`), `DisconnectFromService`, `SendJsonEvent(type, type_len, json, json_len)`.
  - RemoteConfig (6, `'|'`-delimited keys): `GetRemoteConfig{Int,Int64,Float,Double,String}Value` (`String` returns `str.size() + 1` required buffer length), `IsRemoteConfigCodeSwitchEnabled`.
  - Capture / Virtual Display / Layout (11): `RefreshCaptureObjectList`, `GetCaptureObjectList`, `StartCapture(id, w, h, fps)`, `StopCapture`, `StopCaptureAll`, `AddVirtualDisplay(fps, internal_id)`, `RemoveVirtualDisplay`, `SetResolutionForDisplay`, `SetOriginForDisplay`, `ArrangeDisplaysHorizontally` *(unused by addon)*, `SetPrivacyForDisplay(id, state)`.
  - GPU / SteamVR / Codec / Clipboard (7): `StartGPUMonitor`/`StopGPUMonitor` (`gpu::MonitorDummy` stub on macOS), `StartSteamVRAppCheck`/`StopSteamVRAppCheck` *(unused stubs)*, `CheckIfSupportSuchCodecType` *(unconditionally returns `1` on macOS)*, `GetClipboardChangeCount` (`NSPasteboard.changeCount`), `SendClipboardUpdate(mime, tag, data, len)`.

### JSON Interception & HMD Control State Machine (`UpdateHmdControlByState @0x07eb8`)
- Invariant: `should_load_event_tap = (!steamvr_streaming_) && hmd_wearing_ && auto_enter_desktop_streaming_`.
- **Internal Consumption (NOT forwarded to JS):**
  - `"RemoteConfigChangedEvent"` -> async `RemoteConfigStore::UpdateFromFile(file_path)`.
  - `"DynamicCommandEvent"` containing nested `"command": "pc_peer_disconnecting"` -> sets `EventTap::SetPeerDisconnecting(true)`.
- **State Hooks (still forwarded to JS):** Outgoing `"ConnectToExternalDeviceResponse"` (`"Success"` sets `hmd_wearing=1`, parses `auto_enter_desktop_streaming`, clears `peer_disconnecting`); incoming `"DynamicCommandEvent"` substring checks `"wearon"`/`"wearoff"`/`"kbd_forward_on"`/`"kbd_forward_off"`; `"DisconnectFromPeerDevice{Request,Response}"`; `"{Start,Stop}SteamVRStreamingRequest"`; `"UpdateSteamVRStateEvent"`.
- **Synthetic Core Events:** Emits `CaptureObjectListChanged ("{}")` to JS on display topology change, and `UnConnectJsonCommandEvent ("Control+Command+K")` to `ps_server` on global hotkey. Auto-sends `RemoteConfigUpdateRequest ("{}")` upon `NotifyConnectToService(0)`.

---

## 2. Desktop Capture, Virtual Displays & Privacy Screen (`VERIFIED_BINARY`)

### 2.1 Capture Ring & `SCStream` Policies
- **7-Slot Zero-Copy Frame Ring (`0x3236c`):** `'BGRA'` `CVPixelBuffer`s backed by global `IOSurfaceID` wrapped as `GraphicsImage { type = 30002 (IOSurfaceId) }` -> `SubmitVideoFramesEvent`. *(Linux uses native `GraphicsImageType::VulkanMemoryFd = 20002` from [KB-02](02-protobuf-and-wire-models.md)!)*
- **Stream Params (`0x32660`):** `capturesAudio = NO`, `minimumFrameInterval = 1 / (fps + 5)` (**+5 FPS headroom**), `queueDepth = 5`, `showsCursor = NO` (toggled on 1 s mouse-lost), `5 s` bounded start wait. Accepts `SCFrameStatus` `{-1, 0, 4}`, drops `{1, 2, 3, 5}`.
- **Error Recovery & Debounce:** `-3817` (`UserStopped`) notifies JS `CaptureErrorStoppedCallback`; bitmask `0x30441` (`-3821/-3815/-3811/-3805/-3804`) triggers auto-restart / wake retry. Enforces **`500 ms` resize cooldown** + **`220 ms` restart coalescing**, wake-deferred starts, and `< 0.5 px` scale-jitter suppression.
- **Display `object_id` Bit Encoding:** `id = (uint64_t)did | ((uint64_t)type << 48)` where `type = 1` physical (refresh clamped `<= 90 Hz`), `type = 2` virtual (`"PICO Streaming Display "` prefix, uncapped Hz), `type = 4` PICO physical (`"lt"`/`"lontium"`/`"pico display"`).

### 2.2 Virtual Displays (`AddVirtualDisplay @0x3c5d4`) & Privacy (`0x4291c`)
- **Hard Limit:** Max **3** virtual displays (`sn ∈ {0, 1, 2}`); overflow emits `display_id = -1ULL`.
- **Descriptor:** Name `"PICO Streaming Display %d"`, max `5760 × 3240`, `596.7 × 335.7 mm`, `vendorID = 0x91c0`, `productID = 0x5723`, `serialNum = sn + 0x47`, Display P3 primaries, `hiDPI = YES`.
- **4 HiDPI 2× Modes:** `1280×720` (`2560×1440`), `1440×810` (`2880×1620`), `1600×900` (`3200×1800`), `1920×1080` (`3840×2160`).
- **Readiness State Machine:** Forces `1280×720@2x`, unmirrors if mirrored, probes at **`[50, 100, 200] ms`**, times out after **`10 s`** (`-1ULL`).
- **Multi-Monitor Layout (`NormalizeDisplays @0x2a21c`):** Anchors primary at `(0, 0)` and attaches remaining displays along non-overlapping edges minimizing `1.0 * (|x - tx| + |y - ty|) - 1.0 * ShareEdgeLength`.
- **Privacy Screen (`SetPrivacyForDisplay`):** `0` = restore gamma/unmirror, `1` = zero RGB gamma LUT blanking, `2` = blank + mirror onto primary (rejected on primary display).

---

## 3. Input Injection, `EventTap`, Cursor Polling & Complete Keymaps (`VERIFIED_BINARY`)

### 3.1 Anti-Echo, `InputDeviceEvent` (36 B) & Behavioral Rules
- **Anti-Echo Tag:** All synthetic events carry `kCGEventSourceUserData (42) = 0x91c0` so `EventTap` never echoes them back to HMD.
- **Incoming (`HMD -> PC`):** `type = 0` ResetKeyboard, `1` Mouse (`keycode`: `0`=scroll [`32.0f` discrete scale or continuous phase `1->1, 3->4, else 2`], `1`=left [`500 ms` multi-click + dedup], `2`=right, `4`=mid, `8/16`=btn3/4), `2` macVK Keyboard, `5` Android `AKEYCODE_*`. `MotionEvent` maps normalized `[0..1]` onto display frame with subpixel drag accumulators. Controller `state & 0x04` = right-click, `0x20` = mid-click, right stick `/ 0.15` = scroll, left stick `> 0.8` = `Control+Fn+Arrow`.
- **Keyboard Rules (`0x538d4`):** Suppresses **`Cmd+Q`** (`vk 0x0c` + Cmd); **`500 ms` delay / `100 ms` auto-repeat** for `vk <= 0x33`; `kFnTransKey` (6 pairs: BS->Del, arrows->PgUp/Dn/Home/End, Ret->KPEnt); `kFunctionKeys` F1–F12 -> media keys (`Brightness`/`Play`/`Mute`/`Vol`, F3–F6 macOS shell actions).
- **Outgoing `EventTap` (`PC -> HMD`):** Global hotkeys `Control+Command+K` (`UnConnectJsonCommandEvent`) & `Control+;` (toggle HMD control); mouse delta coalescing **`> 8 ms` OR `|dx| + |dy| >= 3`** (`keycode=100`); wheel **`60 ms`** (`101`), trackpad **`350 ms`** debounce (`102`); **`KBD_FIX`** tracks `forwarded_keys_down` + `local_keys_down` and flushes synthetic key-ups + `type=0` reset on deactivate; **`NormalizeOutgoingKeyboardEvent` (`0x07e18`)** remaps evdev numpad `71..82` (`0x47..0x52`) via `g_6e088 = {8, 9, 10, 74, 5, 6, 7, 78, 2, 3, 4, 11}`.
- **Cursor Styles (`50 ms` poll + `1 s` `DetectMouseLost`):** `0=Unknown`, `1=Arrow`, `2=IBeam`, `3=Crosshair`, `4=PointingHand`, `5=ResizeH`, `6=ResizeV`, `7/8=Diagonal (available on Linux)`, `9=OpenHand`, `10=ClosedHand`, `11=NotAllowed`.

### 3.2 Complete Keycode Translation Tables (`VERIFIED_BINARY`)

- **Table A — `InitializeUInputCode` (`0x5ef08`, `119` entries: macVK -> Linux `evdev`):**
  `00:30, 01:31, 02:32, 03:33, 04:35, 05:34, 06:44, 07:45, 08:46, 09:47, 0a:86, 0b:48, 0c:16, 0d:17, 0e:18, 0f:19, 10:21, 11:20, 12:2, 13:3, 14:4, 15:5, 16:7, 17:6, 18:13, 19:10, 1a:8, 1b:12, 1c:9, 1d:11, 1e:27, 1f:24, 20:22, 21:26, 22:23, 23:25, 24:28, 25:38, 26:36, 27:40, 28:37, 29:39, 2a:43, 2b:51, 2c:53, 2d:49, 2e:50, 2f:52, 30:15, 31:57, 32:41, 33:14, 35:1, 36:126, 37:125, 38:42, 39:58, 3a:56, 3b:29, 3c:54, 3d:100, 3e:97, 3f:464, 40:187, 41:83, 43:55, 45:78, 47:69, 48:115, 49:114, 4a:113, 4b:98, 4c:96, 4e:74, 4f:188, 50:189, 51:117, 52:82, 53:79, 54:80, 55:81, 56:75, 57:76, 58:77, 59:71, 5a:190, 5b:72, 5c:73, 5d:124, 5e:89, 5f:95, 60:63, 61:64, 62:65, 63:61, 64:66, 65:67, 66:94, 67:87, 68:93, 69:183, 6a:186, 6b:184, 6d:68, 6f:88, 71:185, 72:138, 73:102, 74:104, 75:111, 76:62, 77:107, 78:60, 79:109, 7a:59, 7b:105, 7c:106, 7d:108, 7e:103`.
- **Table B — `MapFromAndroid` (`0x65bdc` -> `InitializeKeymap @0x65c58`, `144` entries: `AKEYCODE_*` -> macVK):** Complete table archived in verified `WP7_CAPTURE_INPUT_CORE.md` §6.5 Table B; compose `Table A[Table B[akey]]` once at build time on Linux for **single-hop Android -> Linux `evdev`** translation!
- **Table C — `IsAndroidMediaKey` (`0x65e88`, `10` entries) & Layout Overrides (`RefreshJapaneseLayout @0x6574c`):**
  - Media keys: `[24, 25, 83, 84, 85, 87, 88, 164, 220, 221]`.
  - **Japanese (`0x65a40`, `14` entries, JIS `g_7ce80=42`):** `53->0x10`, `54->0x06`, `68->0x32`, `69->0x1b`, `70->0x18`, `71->0x21`, `72->0x1e`, `73->0x2a`, `74->0x29`, `75->0x27`, `76->0x2c`, `216->0x5d`, `217->0x5e`, `279->0x5e`.
  - **German (`0x65b84`, `6` entries):** **`53->0x06` (Y->Z)**, **`54->0x10` (Z->Y)**, `68->0x0a`, `69->0x2c`, `76->0x1b`, `81->0x32`.
  - **British (`0x65b70`, `1` entry):** `81->0x0a`.

---

## 4. `addon_arm64.node` N-API Bridge, Structs & Upstream Bugs (`VERIFIED_BINARY`)

- **37 JS Exports (`Init @0x9d34`):** `26` `ConnSDK_*`, `5` `OverlaySDK_*` (`InitOverlaySDK`, `FinalizeOverlaySDK`, `Start`, `Stop`, `SubmitTexture`), `6` System/Window (`GetGpus`, `GetGpuDriverVersion`, `GetOsName`, `GetSystemPowerType` [returns `-1` -> always throws on macOS], `GetSystemNetType(ip)` [Ethernet=`6`, other/IP-not-found=`1`, throws `-1` ONLY on `getifaddrs()` failure], `SetVibrancy`).
- **10+1 TSFN Callback Keys:** `"connect-to-service"`, `"disconnect-from-service"`, `"capture-source-size-change"`, `"capture-error-stopped"`, `"update-gpu-utilization-callback"`, `"update-clipboard"`, `"pc-user-activity-changed"`, `"receive-json-event"`, `"virtual-display-added"`, `"virtual-display-removed"`, plus OverlaySDK callback; drained cleanly via `tsfn_cv` on `Finalize()`.
- **Byte-Exact C Structs:** `Resolution` (`0x20` B: `w, h, preferred, scale=1.0`), `CaptureObject` (`0xb30` B: `type, primary, dead, id, coordX/Y, curResIdx, Resolution[64], name[768], rotateDeg, refreshRate`), `DisplayOrigin` (`0x28` B), `GPUUtilization` (`0x18` B: 3 `double`s), `GPUInfo` (`0x220` B: `valid` + `name[512]` at `+0x01` + `GPUUtilization` at `+0x208`).
- **5 Upstream Bugs (Fix in OpenPICOConnect Linux, `PIT-WIRE-10`):**
  1. `OverlaySDK_InitOverlaySDK` (`0x8af4`) checks `connect_core_dll == 0` instead of `overlay_bridge_dll == 0`.
  2. `ConnSDK_SetOriginForDisplay` (`0x7ca0`) discards return value and **always returns `false`** (+ copy-paste `"SetPrivacyForDisplay"` null error).
  3. 5 core exports (`ArrangeDisplaysHorizontally`, `GetClientId`, `NotifyPcUserActivityChanged`, `Start/StopSteamVRAppCheck`) are unbound.
  4. `CheckIfSupportSuchCodecType` hardcodes `true` (`"avc"->1`, `"hevc"->2`, other->`3`).
  5. Symbol/error typos (`JS_ReveiveJsonEventCallback`, `"SendClipboardUpdte"`).

---

## 5. Ubuntu / Linux Implementation Blueprint (`VERIFIED_ENV`)

| Subsystem | Wayland / PipeWire / Portal Primary | X11 / Rootless Fallback | Parity Notes |
|---|---|---|---|
| **Capture & Frame Ring** | `org.freedesktop.portal.ScreenCast` + `libpipewire-0.3` `SPA_DATA_DmaBuf` -> **`GraphicsImageType::VulkanMemoryFd = 20002`** (MemFd fallback) | `XShmGetImage` + `XDamage` | `>= 5–7` ring slots, `fps+5` headroom, `500 ms` resize cooldown + `220 ms` coalescing |
| **Virtual Displays & Layout** | `Mutter.DisplayConfig` / Portal `source_type = VIRTUAL (4)` (`persist_mode=2`) / Kernel 7.0 `VKMS` `configfs` | `XRandR` virtual output / dummy | Max `3` virtual displays, 4 HiDPI modes, `[50,100,200] ms` probe + `10 s` timeout, identical `NormalizeDisplays` math |
| **Privacy Screen** | Fullscreen black layer-shell / Mutter DPMS / DDC-CI | `XRRSetCrtcGamma` zero LUT + clone | Reject `state=2` on primary; restore unconditionally on disconnect/crash |
| **Input Injection & Capture** | `RemoteDesktop` + `InputCapture` + **`libei-1.0`** + `GlobalShortcuts` (`Ctrl+Super+K`) | `/dev/uinput` (`rw-` ACL) / `XTest` / `XInput2` | **Single-hop Android->evdev** incoming; **0-translation native evdev** outgoing (`type=4`); keep `KBD_FIX`, `8 ms/3 px`, `60/350 ms`, `g_6e088` numpad remap |
| **Cursor & Clipboard** | PipeWire `SPA_META_Cursor` (event-driven!) + Portal `Clipboard` / `ext-data-control-v1` | `XFixesGetCursorImage` (`50 ms`) + `XFixes` selection | Map to `MouseCursorStyle 0..11` (+ diagonal `7/8`); preserve `1 s` `DetectMouseLost` & monotonic clipboard count |
| **GPU Monitor & Codec Probe** | NVIDIA NVML (`libnvidia-ml.so.1`) + AMD/Intel sysfs `gpu_busy_percent` / `fdinfo`; real NVENC/VA-API/Vulkan probe | Same | Populate `GPUInfo` + real `CheckIfSupportSuchCodecType(1/2/3)` (never hardcode `true`) |
