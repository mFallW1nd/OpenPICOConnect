# KB-09: App Orchestration, Main-Process Lifecycle, UI & Preload IPC Contract

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_JS`) — **App Cross-Layer Certified (`WP-9 <-> WP-8 <-> WP-7 <-> WP-4/3/1`)**
- **Source Work-Packages:**
  - `WP-8` — Electron Main Process Loader, Daemon Lifecycle, IPC & Streaming Orchestration (Author: `re-mainproc` · Independent Verifier: `re-verifier-app` — **PASS**, `#63`)
  - `WP-9` — Frontend UI, Settings Schema, Presets & Preload IPC Contract (Author: `re-frontend` · Independent Verifier: `re-verifier-app` — **PASS**, `#24`, `#63`)
- **Verified Targets (`v20.6.7.8`, `pico_connect_pc_swan` commit `c16db527`, Electron `36.4.0`, Node `v22.15.1`, ABI `135`, V8 `13.6.233.8`):**
  - `Contents/Resources/__META-INF__/darwinarm64.node` (unstripped Mach-O, `1,623` symbols) & `Common.Build-20261202T0948833.node` (`10,915,482 B` Nodeguard V8 `.jsc` container)
  - `_unpacked_asar/index.js` (`166 B`), `_unpacked_asar/preload/index.js` (`7,217 B`, `111` `window.apis` properties)
  - `_slices/arm64/{ps_service_launcher,permcli}`, `_unpacked_pkg/scripts/{preinstall,postinstall}`, `ps_server_wrapper.sh`, `com.picoxr.streaming.swan.service.agent.plist`
  - `_unpacked_asar/pages/app/index.048b8be9a3f920785937.js` (`17.64 MB` -> `353.8 KB` stripped JS after removing `37` inline base64 images)
  - `_unpacked_asar/pages/offscreen/index.5771a4d9a629ce7abb87.js` (`1.87 MB` -> `109.9 KB` stripped JS after removing `37` base64 images)
  - Embedded CN/EN localization (`629` keys), `PICO Sans` WOFF2 fonts (`12` files, `30 MB`), tray icon templates

---

## 1. Main-Process Bytecode Loader, Helper Binaries & Daemon Lifecycle (`VERIFIED_BINARY` / `VERIFIED_JS` — WP-8)

### 1.1 Nodeguard Bytecode Container (`darwinarm64.node` & `Common.Build-20261202T0948833.node`)
- **Bootstrap (`_unpacked_asar/index.js`, `166 B`):** Loads `../__META-INF__/<platform><arch>.node` and calls `nodeguard.link(..., file_id=625099971, subpath="")`.
- **Native Unpacker (`darwinarm64.node :: LinkMethod @0xf888`, `findFileByPrefix @0x145d8`, `bspatch::bspatchdata @0x1497c`):**
  1. Sets V8 flags `--no-lazy` and `--no-flush-bytecode`, then compiles dummy `new vm.Script("0", { produceCachedData: true })` to capture live V8 `kFlagHash` (`[12..15]`) and `kReadOnlySnapshotChecksum` (`[16..19]`).
  2. Locates `Common.Build-20261202T0948833.node` (`10,915,482 B`) and derives key from filename stem bytes `b[22..28]` (`"0948833"`):
     `key = b[24]*10000 + b[25]*1000 + b[26]*100 + (b[27]-b[22])*10 + (b[28]-b[23]) - 0x82140 = 48824 (0xbeb8)`.
  3. Parses footer backwards (`uint32_le`): `abi_list = "x64135,arm64135"`, `ver_list = "22"`, `file_ids = [625099971]`, placeholder token range `[16..3403]` (comma-delimited tokens `A="async ("`, `K="class "`, `C="class"`, `N="\n"`, decimal `N="."*N` -> exact `2,386,189 B` / `0x2469ad` source matching V8 `kSourceHash`). Optional `BSDIFF40`/`BZ2_bzDecompress` minor-version delta is unused in `v20.6.7.8`.
  4. De-obfuscates each `.jsc` byte via `out[i] = (b - (key % (i + 0x10B))) & 0xFF`, reverses byte order (yielding V8 `13.6` magic `0xc0de0692` and exact sizes `x64135 = 5,455,968 B`, `arm64135 = 5,456,040 B`), patches bytes `[12:20]`, and runs via `vm.Script`.
  5. **Static V8 `13.6` Disassembly (zero execution, `0` errors):** `5,455,936 B` payload -> `110,351` V8 heap objects, `11,889` SFIs, `311/311` `ReadOnlySpace` refs resolved from `v8_context_snapshot.x86_64.bin`. **100% of PICO Connect's own Electron main-process logic lives in Webpack module `91524` (`SFI#81909`, `647` context locals, `1,412` SFIs).**

### 1.2 Helper Binaries, LaunchAgent, PKG Scripts & Direct Control Sockets
- **`ps_service_launcher` (`_slices/arm64/ps_service_launcher`, `SMAppService` on `com.picoxr.streaming.swan.service.agent.plist`):**
  - `register` (`0x100004f1c`) / `unregister` (`0x100005010`) -> stdout `"0\n"` (ok) or `"1\n"` (error), exit `0`.
  - `status` (`0x100005104`) -> raw `SMAppServiceStatus`: `"0"` (notRegistered), `"1"` (enabled), `"2"` (requiresApproval), `"3"` (notFound). No-arg mode (`0x100005350`) runs an interactive `r/u/s/q` REPL.
- **`permcli` (`_slices/arm64/permcli :: _main @0x100003ea4`):** Queries `[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]` and prints `"success not-determined|restricted|denied|granted|unknown"` (exit `0`). Has **`0` direct references** in main-process JS — invoked internally by `ps_server` when servicing `/tmp/ps_server_control_swan`.
- **LaunchAgent & PKG Install Scripts:** `com.picoxr.streaming.swan.service.agent.plist` (`KeepAlive=true`, `RunAtLoad=true`) runs `ps_server_wrapper.sh` (`PICO_REGION=$(cat REGION) ps_server 1>>stdout 2>>stderr`). PKG `preinstall`/`postinstall` snapshot HAL `PicoVirtual{Speaker,Microphone}.driver` versions into `/tmp/pico_driver_update.txt`, run `killall -TERM coreaudiod` if changed, then `ps_service_launcher unregister && register`.
- **macOS Health Check & Update Tracking (`Tl`/`Il`/`Dl`/`ip`, `SFI#85653..87322`):**
  - Checks `ps_service_launcher status === "1"` AND `ps -ef | grep MacOS/ps_server` (`> 2` lines). Maps to `serviceStatus`: `0` (Healthy), `1` (Not Installed), `3` (Installed / Not Running — retries once after **`100 ms`** before emitting `set-service-state`).
  - Tracks bundled `PICOStreamingService.pkg` updates via atomic `.tmp` + `rename` writes to `service_install_state.json` (`targetAppBundleChangeTimeMs`, `baselineServiceBundleChangeTimeMs`, `installedServiceBundleChangeTimeMs`, `status: "pending"|"completed"`).
  - Reconnect loop `Ll` (`SFI#85801`) calls `la.ConnectToService()` every **`15,000 ms`** until connected.
- **Direct Control Socket `/tmp/ps_server_control_swan` (`ru` `SFI#85977`):** Separate from `libpico_connect_core`'s protobuf socket (`/tmp/pico_connect_pipe`, KB-05). Line-oriented Unix stream socket (`cmd + "\n"` -> single `\n` reply -> close):
  - `"check_permission microphone"` (`nu` `SFI#86025`): expects `"success <state>"`; if reply does not start with `"success"`, sleeps **`3,000 ms`** and retries once.
  - `"request_permission microphone"` (`SFI#107637`): sent only when state is `"not-determined"`; denied/restricted opens macOS Privacy Settings.
- **Windows Diagnostics Pipe (`SFI#86960..87015`):** `\\.\pipe\PICOStreamingServiceDiagnostics` accepts `"CREATE_DUMP\n"` and returns JSON `{ status: "ok", path: ".../ps_server_<pid>_<YYYYMMDD>_<HHMMSS>_<mmm>.dmp" }` for `export-pc-logs`.

---

## 2. Main-Process Orchestration, Native Bridge & Wire Transforms (`VERIFIED_JS` / `VERIFIED_BINARY` — WP-8)

### 2.1 Startup, Windows, Global Hotkeys & Graceful Shutdown
- **Startup (`SFI#95781`, `SFI#95907`):** Single-instance lock; exits if argv contains `"inspect"` or `"remote-debugging-port"`; registers URL scheme **`pico-connect-sw://`** *(note `Info.plist` declares `picoconnectpcswan` — scheme drift)*; app bundle ID `"com.bytedance.picoconnectpcswan.desktop"`.
- **Windows & Tray:** Main window `Gu` (`990×600`, frameless transparent, `setVibrancy("fullscreen-ui")` on macOS / `la.SetVibrancy(hwndBuf, {material:0, width, height, x:0, y:0, resizeMask:2})` on Windows, resize clamped `[990×600..1200×700]`); offscreen VR overlay `Vp` (`880×600`, scale `1.5`, paints BGRA frames to `Kc.SubmitTexture`); Tray `Xp` (`"PICO Connect"`, Idle / Wired / Wireless icons).
- **Global Shortcuts (`SFI#95907`):** **`Control+Cmd+K`** (macOS) / **`Control+Alt+K`** (Win/Linux) -> `wc()` sends `UnConnectJsonCommandEvent` with raw string `"Control+Command+K"` to release HMD KM reverse control; `Cmd+Q` sends `close-app-confirm` if connected (`_p`), else calls `od()`.
- **Exact Shutdown Sequence (`od` `SFI#89109` -> `SFI#89161`):** (1) stop `1,000 ms` clipboard timer `cu()` -> (2) hide `Gu` -> (3) destroy tray `Xp` & overlay `Vp` -> (4) write `version.txt` -> (5) stop `15s` service reconnect `Ml()` -> (6) release single-instance lock -> (7) **`200 ms` grace timer** -> if connected: send `DisconnectFromPeerDeviceRequest` (`dc`), clear state (`oc`), stop all captures (`Cc`), remove virtual displays (`xc`) -> `la.DisconnectFromService()` -> `Kc.FinalizeOverlaySDK()` -> `la.Finalize()` -> `app.exit()`.

### 2.2 Native Addon Bridge (`la` ConnSDK / `Kc` OverlaySDK / `cl` SystemInfo)
Cross-checked 1:1 with WP-7 ([kb/08-capture-display-input-clipboard.md](08-capture-display-input-clipboard.md) §8):
- **`25` `la.*` (`ConnSDK`) methods:** `Initialize(corePath, callbacks[10], sdkLogDir)`, `Finalize()`, `ConnectToService()`, `DisconnectFromService()`, `SendJsonEvent(type, json)`, `GetRemoteConfigStringValue(k, def)`, `IsRemoteConfigCodeSwitchEnabled("EnableDpPcvrUI")`, `CheckIfSupportSuchCodecType("av1"|"hevc")`, `GetCaptureObjectList()`, `StartCapture(id, w, h, fps)`, `StopCapture(id)`, `AddVirtualDisplay(fps, internalId)`, `RemoveVirtualDisplay(id)`, `SetResolutionForDisplay(id, idx)`, **`SetOriginForDisplay(originsArr, originsArr.length)`** (2 args), `SetPrivacyForDisplay(id, state)`, `StartGPUMonitor()`, `StopGPUMonitor()`, `GetClipboardChangeCount()`, **`SendClipboardUpdate(mime, "", buf)`** (3 args, `tag=""`), **`GetSystemNetType(localAddr)`** (`=== 6` Ethernet, `1` other/not-found), `GetSystemPowerType()`, `RequestScreenCapturePermission(reset)`, `SetVibrancy(hwndBuf, opts)` (2 args), `StartBodyTrackingCalibApp(false)` *(Windows-only)*.
- **`5` `Kc.*` (`OverlaySDK`) + `1` `cl.*` (`SystemInfo`) methods:** **`Kc.InitOverlaySDK(overlayBridgePath)`** (1 arg), **`Kc.Start(el, showName, exeName, memName, w, h)`** (6 args; Windows `pico_setting.exe` uses `Kc.StartDelegated`), `Kc.Stop(exe)`, `Kc.SubmitTexture(...)`, `Kc.FinalizeOverlaySDK()`, and `cl.GetGpus()`.
- **`10` Direct `la.Initialize` Callbacks (`SFI#88440`):** `connect-to-service`, `disconnect-from-service`, `update-clipboard` (sets echo-suppression flag `ou`), `receive-json-event` (31-case dispatcher), `capture-source-size-change` (no-op), `capture-error-stopped` (disconnects & resets), `update-gpu-utilization-callback`, `virtual-display-added`, `virtual-display-removed`, `pc-user-activity-changed`.

### 2.3 JSON Event Protocol (`SendJsonEvent` & All 31 `receive-json-event` Handlers)
- **Key Outgoing Events (`ac` `SFI#84649` -> `la.SendJsonEvent`):**
  - `InitializePICOConnectInfoEvent` (`SFI#87694`, sent on `connect-to-service`): `{ app_info: { app_version_code: 10, app_version_name, platform_type, platform_version_name, cpu_model, memory_size: "<N> GB", graphics_card }, config_json_string: JSON.stringify({ game, desktop, audio, connect, virtualDisplays }) }`.
  - `ChangeConfigEvent` (`lc`/`gc`/`yc`): `{ contents: JSON.stringify(partialConfig) }` carrying `game`, `desktop`, `audio`, `connect`, `{controllerOffset}`, or `{bodyTracker}`.
  - Session & Display Responses/Events: `ConnectToExternalDeviceResponse` (`kPICOConnectStateConnected` | `kPICOConnectStateIdle`), `DisconnectFromPeerDevice{Request,Response}`, `AddVirtualDisplayResponse`, `UpdateDisplayEvent`, `UpdateDisplayConnectedStateEvent`, `UpdateDisplayLayoutEvent`, `UpdateMainDisplayEvent`, `SetPrivacyModeResponse`, `{Start,Stop}DisplayDetectResponse`, `{Launch,Close}DisplayResponse`, `{Start,Stop,Change}DisplayStreaming*Response`, `SetDisplayResolutionResponse`, `UnConnectJsonCommandEvent` (`"Control+Command+K"`), SteamVR/BodyTracker/Stats (`UpdateSteamVRStateEvent`, `GetSteamVRStateResponse`, `LaunchSteamVRResponse`, `UpdateSteamVRAppEvent`, `StopStreamingResponse`, `UpdateGameEnvStateEvent`, `StartBodyTrackingCalibAppEvent`, `ChangeBodyTrackingStateEvent`, `UpdateStreamingStatisticsEvent`, `DynamicCommandEvent`, `RemoteConfig*Request`).
  - Canonical `<DisplayInfo>` (`hc` `SFI#84756`): `{ display_id, display_type (2=virtual), display_name, refresh_rate_khz, main_display, connected, capturable, origin_x, origin_y, current_resolution: {width, height, scale}, resolution_list, rotation_clockwise_degree }`.
- **All `31` Incoming `receive-json-event` Cases (`SFI#88473`):**
  1. Session/Auth (`4`): `ConnectToExternalDeviceRequest`, `CancelWifiConnectConfirmRequest`, `DisconnectFromPeerDeviceRequest`, `ManualDetectInfoEvent` (stores port `Ja`, emitted as `<ipv4>:<port>` in `update-network-interface`).
  2. Display & Capture (`12`): `StartDisplayDetectRequest`, `StopDisplayDetectRequest`, `CaptureObjectListChanged` (synthetic core event), `LaunchDisplayRequest`, `CloseDisplayRequest`, `StartDisplayStreamingRequest`, `StopDisplayStreamingRequest`, `ChangeDisplayStreamingParamRequest`, `AddVirtualDisplayRequest`, `ChangeDisplayWindowLayoutEvent`, `SetDisplayResolutionRequest`, `SetPrivacyModeRequest`.
  3. Live Metrics & Config (`5`): `UpdateDesktopStreamingStatisticsEvent`, `DesktopStreamingHmdEvent`, `DeviceBatteryVolumesEvent`, `ChangeConfigEvent` (incoming `performancePanel` / `audio` sync), `StopStreamingRequest` *(legacy event; absent from WP-1's 26 compiled `.proto` schemas)*.
  4. SteamVR / Body / System (`10`): `GetSteamVRStateRequest`, `OperateGameEnvCheckEvent`, `LaunchSteamVRRequest`, `UpdateSteamVRStateEvent`, `{Start,Stop}SteamVRStreamingRequest`, `UpdateBodyTrackerStateEvent`, `UsbFaultEvent`, `ServiceDiscoveryTrack`, `DynamicCommandEvent` (`take_over_keyboard_mouse[_off]`, `show_desktop_share_notification`, `pc_steamvr_*`, `pc_admin_registry_result`, `pc_upload_streaming_logs`).

### 2.4 `AddVirtualDisplay` Serialized Queue & Coalescing State Machine (`Ca`/`Oa`/`Ea`/`Sa`/`Na`)
- Virtual display creation triggers transient OS topology storms. `Tc` (`SFI#85082`) serializes requests in FIFO `Ca` under in-flight guard `Oa`.
- While `Ea === true`, `ac()` intercepts `{UpdateDisplayEvent, UpdateDisplayLayoutEvent, UpdateMainDisplayEvent, UpdateDisplayConnectedStateEvent}` into buffer `Sa`.
- On `virtual-display-added` (`SFI#88951`), `Pa()` checks `nv_gpu_only` (whether `"Internal Display"` is absent): if true, schedules deferred flush `Na()` after **`10,000 ms`** (triggered early if `"Internal Display"` re-appears in `UpdateMainDisplayEvent`); otherwise flushes immediately.
- Compactor **`SFI#84419`** drops canceling `add -> remove` pairs per `display_id`, collapses `remove -> add`, drops stale layout/state updates for removed displays, sends `AddVirtualDisplayResponse` first, then flushes compacted `Sa` events in deterministic order before draining `Ca`.

### 2.5 Connection Lifecycle & Version / Wireless Approval Gates

```mermaid
stateDiagram-v2
    [*] --> AppBoot: app.whenReady
    AppBoot --> ServiceConnecting: la.Initialize + ConnectToService (15s retry)
    ServiceConnecting --> ServiceReady: connect-to-service -> InitializePICOConnectInfoEvent
    ServiceReady --> ServiceConnecting: disconnect-from-service -> StopCapture + Reset + 15s retry
    ServiceReady --> VersionCheck: ConnectToExternalDeviceRequest
    VersionCheck --> ServiceReady: major.minor mismatch -> app-version-mismatch + Reply Failed
    VersionCheck --> WirelessConfirmWait: guestMode and confirmWirelessConnect and connType != 3
    VersionCheck --> Connected: USB (type=3) or Logged-in or confirm=false
    WirelessConfirmWait --> ServiceReady: 30s timeout or Cancel or User Reject -> Reply Failed
    WirelessConfirmWait --> Connected: User Allow -> Reply Success + hmd-connect
    Connected --> ServiceReady: Disconnect / stop-connecting / capture-error -> StopCapture + RemoveVirtualDisplay
```

- **Version Compatibility Gate (`SFI#87824`):** Splits `app.getVersion()` and `hmdAppInfo.appVersionName` on `.`; requires exact **`major.minor` equality** (e.g. `20.6.*`), else rejects and emits `app-version-mismatch`.
- **Wireless Confirm Gate (`SFI#87824`/`96309`):** Fires ONLY when `guestMode && confirmWirelessConnect && connectionType !== 3` (**USB bypasses modal**); starts **`30,000 ms`** timer `Dp`.
- **Post-Connect AV1 Guard (`after-hmd-connect` `SFI#87903`):** If connected HMD is neither `"4 ULTRA"` nor `"swan"` and `game.codec === "av1"`, forces fallback to `avc` 8-bit and emits `set-av1-option-state(false)`.

### 2.6 Critical Wire Transforms, Codec Gates, Persistence & Diagnostics (`VERIFIED_JS`)
> [!IMPORTANT]
> Cross-layer verification (`#60 -> #61 -> #63`) confirmed these exact wire transformations between UI `settings.json` and `ps_server` (`ChangeConfigEvent` / `InitializePICOConnectInfoEvent`). Getting any of them wrong breaks HMD pairing or video/audio fidelity!

1. **Flat `connect` JSON Schema (`SFI#84710` `lc`, `SFI#87684` — matches WP-3 `0x1000bbdd8`):**
   `{ autoConnect: bool, verification: bool /* privateAccessFlag */, token: string /* privateAccessFlag ? userId : "" */, confirmWirelessConnect?: bool, autoKmReverseControl?: bool }` — **flat**, NEVER a nested `verification` object!
2. **`sharpenRate` Float Normalization (`SFI#87453` `lp`, `SFI#87684`, `SFI#96324`):**
   BOTH `game.sharpenRate` and `desktop.sharpenRate` (`0..100` in UI/`settings.json`) serialize to `ps_server` as **`val < 95 ? val / 100 : 0.95`** (clamped at `0.95`).
3. **Game, DPVR, Audio & Body-Tracking Transforms (`lp`/`hp`/`up`/`pp`):**
   - Non-DPVR `gamma` scales as **`0.9 * game.gamma`** (DPVR uses raw `lab.dpvrGamma`); `controllerSensitivity = Math.round(0.5 * lab.controllerSensitivity)`; constants `bright: 1, saturation: 1.2, contrast: 1, hmdSensitivity: 33`.
   - `dpvrClarityMode`: `1 -> 2800×2588`, `2 -> 4200×3882`, `3 -> 5600×5176`.
   - `up()` maps `audio.volume` -> **`micVolume`** (`{ mic, micVolume, output, changeDefaultMic, micDenoise, desktopSpatialAudioEnabled }`, matching WP-6 `ChangeAudioConfig`).
   - `pp()` maps `swift.ini`'s 14 joints (`Waist`, `LeftHip`, `RightHip`, `LeftKnee`, `RightKnee`, `Chest`, `LeftFoot`, `RightFoot`, `LeftShoulder`, `RightShoulder`, `LeftElbow`, `RightElbow`, `LeftWrist`, `RightWrist`) to `jointType` IDs **`0, 1, 2, 4, 5, 9, 10, 11, 16, 17, 18, 19, 20, 21`**.
   - 5 built-in controller pose presets (`tr`, `rr`, `nr`, `ir`, `sr`) stored in `SFI#81909 cp[376..380]`.
4. **Codec Availability Gates (`Ac` `SFI#85060`, `rp` `SFI#87283`):**
   - **AV1:** Enabled iff `la.CheckIfSupportSuchCodecType("av1")` AND (`!connected` OR HMD is `"4 ULTRA"`/`"swan"`).
   - **HEVC Main10 (`rp()`):** Hardcoded `process.platform === "win32" && Ac("hevc") && GPU matches NVIDIA|AMD|RADEON` on macOS — **lift this gate on Linux** using live NVENC/VA-API/Vulkan 10-bit probes!
5. **100% IPC Cross-Check (`WP-8 <-> WP-9`):** **`20/20`** `invoke` (`get-current-wired-network-flag` evaluates `GetSystemNetType(local_addr) === 6`), **`84/85`** `send` (**`save-rate-info`** has `0` handlers — dead preload stub; plus 3 non-preload channels `save-version`, `update-check`, `update-config`), and **`45/45`** unique `ipcRendererOn` channels (`46` `webContents.send` incl. unused `show-discovery-mode-modal`).
6. **Persistence (`~/Library/Application Support/PICO Connect TMP/` + `SimpleKVStore("pico_connect_store")` dual-write):**
   `12` persisted artifacts: `version.txt`, `settings.json`, `discovery.json`, `assistant.ini`, `account_info.json`, `compare.json`, `detect_results.json`, `controller_pose/controller_pose_<app>.json`, `swift.ini`, `security.json` *(upstream bug in `q` `SFI#82551`: calls `P(r0)` instead of `G(r0)` when missing!)*, `service_install_state.json`, KV `user_virtual_displays` (default `2560×1440`), plus rotating `logs/pico_connect.log` (`2 MiB × 14`).
7. **Clipboard Monitor & Log Export:** `au()` polls `GetClipboardChangeCount()` every **`1,000 ms`** (suppressed by `ou` on incoming `update-clipboard`), priority `image/png|jpeg -> text/html -> rtf -> text/plain`, hard **`1,000,000 B` (~1 MB)** cap -> `la.SendClipboardUpdate(mime, "", buf)`. `export-pc-logs` zips app/SDK/daemon logs + `manifest.json` to `Desktop/PICO_Connect_logs_<YYYYMMDD_HHMMSS>.zip`.
8. **Offline-First Linux Clean-Room Blueprint (aligned with [ADR-0004](../adr/0004-desktop-ui-shell-and-ipc-contract.md)):**
   - Replace Nodeguard + Electron main with a plain native C++23 GTK3 + WebKitGTK-4.1 + AppIndicator3 desktop shell (zero bytecode packing, zero cloud SSO / `TeaSDK` / `Parfait` / `libMetaSecML`).
   - Replace `SMAppService`/`ps_service_launcher`/`permcli` with `systemd --user` (`openpicoconnect-daemon.service`) + `/tmp/pico_connect_pipe` health check + native PipeWire/XDG Portal permissions.
   - Store atomic JSON/INI configs in `$XDG_CONFIG_HOME/openpicoconnect/` and logs in `$XDG_STATE_HOME/openpicoconnect/logs/`; default to **Guest Mode (`verification: false, token: ""`)**; bind `Ctrl+Alt+K` / GlobalShortcuts portal to `UnConnectJsonCommandEvent`.

---

## 3. Complete Preload & Renderer IPC Contract (`VERIFIED_JS` — WP-9)

`_unpacked_asar/preload/index.js` exposes **`111` properties** on `window.apis`:
- **`6`** non-IPC helpers: `region() -> "cn"`, `buildFlavor() -> "main"`, `platform() -> process.platform`, `setTimeoutTimers(cb, ms)`, `removeIpcListeners(ch)`, `ipcRendererOn(ch, cb)`.
- **`20`** `ipcRenderer.invoke` RPCs (note: `save-discovery-mode` uses `send`, NOT `invoke`).
- **`85`** `ipcRenderer.send` channels (**47** functional + **38** `track-*` telemetry channels safe to no-op on Linux; `showUpgradeModal` is declared `async` around `ipcRenderer.send`).
- **`46`** `ipcRendererOn` listener registrations across both renderers (**40** in `pages/app`, **6** in `pages/offscreen`, **45** unique channel names — `change-language` is shared and never removed).
- **`13`** preload properties are defined but unused in both `v20.6.7` renderers (`getIfOpenBySystem`, `getDiscoveryMode`, `saveRateInfo`, `saveDetectResults`, `saveDiscoveryMode`, `showDiscoveryModeModel`, plus 7 `track-*`).

### 3.1 All 20 `ipcRenderer.invoke` RPCs (`VERIFIED_JS`)

| Channel | Parameters | Expected Return Shape |
|---|---|---|
| `get-language` | none | `Promise<LocaleCode>` (fallback `"zh-Hans-CN"`) |
| `get-app-version` | none | `Promise<string>` (e.g. `"20.6.7"`) |
| `get-feedback-group-link` | none | `Promise<string>` (overrides default Lark URL) |
| `get-first-install-flag` | none | `Promise<boolean>` (`true` -> `"account"`, `false` -> `"device"`) |
| `get-if-open-by-system` | none | `Promise<boolean>` *(unused in renderer)* |
| `check-site-status` | `url: string` | `Promise<boolean>` (checked for `https://sso.picoxr.com`; `false` redirects `"account"` -> `"device"`) |
| `get-login-status` | none | `Promise<{ accountLoginInfo: { loginFlag: boolean } }>` |
| `apply-dpvr-cloud-setting` | none | `Promise<boolean>` (gates DP-PCVR group visibility in Lab tab) |
| `export-pc-logs` | `title: string` | `Promise<{ status: "success" \| "error" \| string }>` |
| `get-detect-results` | none | `Promise<{ systemSpecs: HardwareDetectResult; steamvrInfo: SteamVrDetectResult }>` (shapes match `hardware-detect-finished` / `steamvr-detect-finished`) |
| `get-local-gpu-model` | none | `Promise<string>` (non-`darwin` connected page) |
| `get-local-cpu-model` | none | `Promise<string>` (`darwin` connected page) |
| `get-current-wired-network-flag` | none | `Promise<boolean>` (`true` = Ethernet, `false` = Wi-Fi) |
| `get-perf-panel-state` | none | `Promise<boolean>` (in-HMD game perf overlay switch) |
| `get-discovery-mode` | none | `Promise<string \| number>` *(unused in renderer)* |
| `update-xr-runtime` | `"steamxr" \| "openxr"` | `Promise<boolean>` (`false` shows error modal & reverts) |
| `check-ft-status` | none | `Promise<boolean>` (face-tracking capability) |
| `check-streaming-status` | none | `Promise<boolean>` (`true` disables DP-PCVR controls) |
| `detect-steamvr-process` | none | `Promise<{ processExists: boolean; defaultStreamingConfig: { resolution, bitrate, codec, bitDepth } }>` |
| `desktop-artifact-update-check` | none | `Promise<void>` (triggers async `update-upgrade-info` / `update-gray-upgrade-info`) |

### 3.2 Functional `ipcRenderer.send` Channels (47 Functional + 38 Telemetry `track-*`)

- **Lifecycle & Nav (11):** `open-external-link(url)`, `renderer-ready`, `close-app-check`, `close-app-to-tray(minimize)`, `close-app`, `app-minimize`, `save-rate-info` *(unused)*, `set-current-page(page)`, `on-page-scroll`, `set-current-overlay-page("controller"|"swift")`, `update-game-env-state`.
- **Account / Guest (4):** `login`, `update-guest-mode(enabled, noRemind)`, `check-account-info(force, reason)`, `account-logout`.
- **Diagnostics / Service / macOS Perms (10):** `save-detect-results` *(unused)*, `start-hardware-detect`, `start-steamvr-detect`, `start-software-detect`, `start-permission-detect`, `reinstall-service`, `ask-for-screen-permission`, `ask-for-accessibility-permission`, `ask-for-microphone-permission`, `select-steamvr-path(currentPath)`.
- **Connection & Streaming (7):** `start-connecting(navigator.onLine)`, `stop-connecting`, `wireless-connect-confirm-result(allow)`, `save-discovery-mode` *(unused)*, `show-discovery-mode-modal` *(unused)*, `update-perf-panel-state(enabled)`, `log-renderer-streaming-payload(tag, payload)`.
- **Settings & SteamVR (7):** `get-settings-state`, `update-settings(fullSettings, section, keyPath, value)` (accepts 2-element tuple `[v0, v1]` for paired updates), `update-multi-settings(fullSettings)`, `update-auto-connect-setting(bool)`, `change-language(locale)`, `update-login-item-settings(bool)`, `restart-steamvr`.
- **Updater & Feedback (5):** `show-upgrade-modal(autoDownload)`, `download-latest-release`, `install-latest-release`, `redownload-latest-release`, `submit-feedback(payload)` (11 fields: `hmd_model`, `fb_type_id` `5280..5288`, `content`, `device_type`, `pc_network_type`, `router`, `hmd_app_version`, `connection_type`, `accept_follow_up`, `email`, `upload_logs`).
- **Offscreen VR Overlay (3):** `update-device-pose({x,y,z,pitch,yaw,roll})`, `get-bone-settings-state`, `update-bone-settings(bones[], enabled)`.
- **Telemetry (`38` `track-*` channels):** Pure TEA analytics — safe to no-op cleanly in OpenPICOConnect.

### 3.3 Main -> Renderer `ipcRendererOn` Events (45 Unique Channels)

- **Main Window (`pages/app`, 40 listeners):**
  - Window / Modals / Updater: `set-close-type-modal-state`, `close-with-fiflag`, `close-app-confirm`, `app-version-mismatch`, `show-upgrade-modal`, `upgrade-download-progress(mb, pct)`, `upgrade-download-finished`, `upgrade-download-error`, `wireless-connect-confirm(visible)`, `update-upgrade-info`, `update-gray-upgrade-info`.
  - Auth / Diagnostics / Service: `update-account-info(loggedIn, info, guest)`, `hardware-detect-finished`, `steamvr-detect-finished`, `steamvr-path-selected`, `set-login-reminder-state(loggedIn, guest)`, `set-service-state({serviceStatus, serviceUpdateRequired})` (`0`=OK, `1`=Not Installed, `2`=Update Req, `3`=Not Running), `set-permission-state({screenCapture, accessibility, serviceMicrophone})`, `feedback-result` *(note upstream typo `"freqency"`!)*, `already-login`.
  - Connection & Live Metrics: `update-network-interface(ifaceOrSsid, ips[])`, `update-dp-state(bool)`, `hmd-connect(connectType, deviceName)` (`3`=USB, else Wi-Fi), `hmd-disconnect`, `set-device-frame-state("detection"|"connecting"|"connected")`, `set-perf-panel-state(bool)`, `update-battery-info(deviceType, side, pct)`, `update-desktop-streaming-statistics(DesktopStreamingStats)`, `update-desktop-streaming-hmd-event(DesktopStreamingHmdEvent)`.
    - **Display ID Matching Rule:** `update-desktop-streaming-statistics` renders the desktop perf panel iff `content_type === "kStreamingContentDesktop"`, matching `String(hmd.display_id[i])` against **`atob(stat.description).replace(/\0+$/g, "")`** (base64-decoded NUL-trimmed display ID!).
  - Settings & Nav: `set-av1-option-state(bool)`, `set-hevc-main10-option-state(bool)`, `set-restart-button-state(running, activeCfg)`, `enable-ft-settings(bool)`, `set-dpvr-settings-enabled(bool)`, `set-settings-state(settings, loggedIn, guest)`, `set-main-page(tab)`, `show-login-frame`, `account-login-complete`, `account-logout-complete`, `change-language(locale)`.
- **Offscreen VR Overlay (`pages/offscreen`, 6 listeners):** `update-controller-pose(mainPose)` (diffs & echoes `updateDevicePose`), `set-controller-pose-state(pose)`, `set-bone-settings-state(bones14)`, `set-device-name-state(name)`, `set-swift-tab-state(bool)`, `change-language(locale)`.

---

## 4. Master Settings Model, Presets & Upstream Quirks (`VERIFIED_JS` — WP-9)

### 4.1 Settings Schema (`zN` Default Structure)
- **`game`:** `resolution` (`"sd"`), `bitrate` (map of 8 presets -> Mbps), `autoBitrate` (`true`, rendered in **General** tab), `refreshRate` (`72`, schema-only), `frameBuffer` (`true`), `codec` (`"avc"|"hevc"|"av1"`, default `"avc"`), `bitDepth` (`8|10`, default `8`), `asw` (`false`), `sharpenRate` (`75`, `0..100`), `superResolution` (`false`), `gamma` (`1.0`, `0.50..1.50` step `0.01`), `colorMode` (`"none"|"default"|"rec2020"|"hsv1_4"`, default `"default"`; selecting **`"none"` also sets `gamma = 1.11`**!), `handTracking` (`false`). *(All Game video controls are disabled when `lab.dpvrMode === true`.)*
- **`desktop`:** `sharpenRate` (`0`, `0..100`), `mipmapBias` (`-1.00..0.50`, rec `-0.25`), `clipboard` (`false`), `privacyMode` (`false`, schema-only in v20.6.7 UI).
- **`audio`:** `mic` (`true`), `volume` (`80` darwin / `50` win32/linux, `0..100`), `output` (`"hmd"` darwin / `"both"` win32/linux; options `["hmd","pc"]` on darwin, `["hmd","pc","both"]` on win32/linux), `latency` (`30` ms, schema-only), `changeDefaultMic` (`true`), `micDenoise` (`true`), `desktopSpatialAudioEnabled` (`true`).
- **`general`:** `autoConnect` (`true`, schema-only), `language` (13 BCP-47 locales: `zh-Hans-CN`, `en-US`, `de-DE`, `es-ES`, `fr-FR`, `it-IT`, `ja-JP`, `ko-KR`, `pt-BR`, `ru-RU`, `th-TH`, `zh-Hant-HK`, `zh-Hant-TW`), `loginItem` (`true`), `closeToTray` (`false`), `confirmWirelessConnect` (`true`), `autoKmReverseControl` (`false`, `Ctrl+Alt+K` on Win/Linux).
- **`lab`:** `faceTrackingMode` (`0|1|4`) + `faceTrackingTransferProtocol` (`0|2`) -> UI dropdown: `0=Off [0,0]`, `1=Face Only [1,0]`, `4=Hybrid [4,0]`, `3=VRCFT [1,2]`; `controllerSensitivity` (`50`, `0..100`); `runtime` (`"steamxr"|"openxr"`); `developerMode` (`false` -> sub-toggles `alpha: true`, `depth: false`); `dpvrMode` (`false` -> `dpvrClarityMode: 1|2|3 [def 3]`, `dpvrColorMode`, `dpvrGamma`); `vstChromaKey` (`{ enabled: false, algorithm: 3, applyStage: 1, keyColor: [1, 0.35, 0.37], similarity: 0.1, smoothness: 0.03, spill: 0, saturationGuard: 0.18, svWeight: 0.25, transparency: 1, debugView: 0, historyColors: [], edgeSmoothing: true }` — slider formulas: `similarity = tol/100 * 0.6`, `smoothness = max(1e-4, smooth/100 * 0.3)`, `transparency = T/100`; 7 preset swatches, max 10 history). *(Note: `vstChromaKey`, `faceTracking*`, `controllerSensitivity` live under `lab.*` in JSON but render in the **Game** tab.)*

### 4.2 8 Resolution Presets & Codec/Bitrate Gates

| Preset `id` | Per-Eye Width | Default Bitrate | GPU Subtitle | Risk Confirm Modal |
|---|---:|---:|---|---|
| `smooth` | `1728` | `20 Mbps` | GTX 1070 / RX 5500-XT | No |
| `sd` *(default)* | `1920` | `60 Mbps` | RTX 2070 / RX 5700-XT | No |
| `hd` | `2208` | `100 Mbps` | RTX 3070 / RX 6800-XT | No |
| `ultra` | `2592` | `150 Mbps` | RTX 3090 / RX 6950-XT | No |
| `uhd` / `uhdplus` / `legend` / `legendplus` | `3120` / `3480` / `4320` / `5184` | `150 Mbps` | RTX 4090 / RX 7900-XTX | **Yes** |

- **Codec Dropdown:** `avc` (`codec:"avc", bitDepth:8`), `hevc` (`"hevc", 8`), `hevc10` (`"hevc", 10`, gated by `set-hevc-main10-option-state`, default `false`), `av1` (`"av1", 8`, gated by `set-av1-option-state`, default `true`).
- **Bitrate Bounds:** **`20–1000 Mbps`** ONLY when `codec === "avc" && resolution ∉ {"smooth", "sd"}` (with a **3-second mandatory countdown modal** when `> 600 Mbps` warning wireless auto-caps to `600 Mbps`); **`20–600 Mbps`** for all other codec/resolution combinations.
- **Persistence Timing:** `vstChromaKey` throttled `100 ms`; sliders & desktop/audio settings debounced `500 ms`; resolution/codec/switches immediate.

### 4.3 Verified Upstream Renderer Bugs (Fix in OpenPICOConnect Linux!)
1. `gU("video")` dirty-check compares `codec == "hevc"` while default/reset is `"avc"` -> Game Reset button is stuck enabled.
2. `gU("audio")` dirty-check hardcodes `volume: 50` while macOS default/reset is `80` -> Audio Reset button stuck enabled on macOS.
3. Game tab reset diff omits `legend` & `legendplus` from local SteamVR-restart comparison.
4. `feedback-result` checks typo string `"freqency"` (missing `u`).
5. English i18n `pico_connect_feedback_pc_to_router_wireless` is mistranslated as `"Wired Connection"`.

---

## 5. Visual Design System, Offscreen VR Overlay & Linux Platform Gaps (`VERIFIED_JS`)

- **Main Desktop Window (`990 × 600 px`, Light Frosted Glass):** Left sidebar `272 × 600` (`rgba(255,255,255,0.75)`) + Right pane `718 × 600` (`rgba(255,255,255,0.80)`), TopBar `990 × 40`, settings cards `622 px` (`rgba(255,255,255,0.20)`), modals `480 px` (`backdrop-filter: blur(100px)`), accents `#3D8BFF` / `#3377FF`, status `#08CB6D` (battery `>20%`) / `#FF5752` (`<=20%`) / `#FF4D4D` (Disconnect), primary CTA `#282828` pill (`radius: 102px`). Device names normalize `"swan" -> "PICO Space Pro"`, `"SPARROW" -> "PICO 4 Ultra"`.
- **Offscreen VR Overlay (`880 × 600 px`, Dark VR Theme):** Sidebar `240 × 600` (`#101319`) + Content `640 × 600` (`#1A1C22`). Two tabs: `controller` (6-DoF offsets: `x/y/z` `-10..+10 cm` step `0.1`, `pitch/yaw/roll` `-180..+180°` step `1`) and `swift` (14 bone keys mapped to 8 interactive toggle cards over PICO 4 / 4 Ultra silhouette).
- **Typography & Tray Assets:** `PICO Sans {SC,TC,JP,KR}` (`400/500/700`, Latin languages prefer `PICO Sans JP` for complete Latin glyphs); 3 tray icon states (Idle, Wired USB, Wireless Wi-Fi).
- **Linux Platform Conditionals to Fix (`platform() === "linux"`):**
  - Export Local Logs card currently checks `darwin || win32` (must add `linux`).
  - Game Perf Panel toggle currently checks `win32` only (enable on `linux` when PCVR/OpenXR active).
  - Auto-update manifest reads `manifest[platform()].version` (guard for missing `linux` key).
  - Default directly to local offline LAN/USB workflow without mandatory PICO cloud SSO or Starling CDN.
