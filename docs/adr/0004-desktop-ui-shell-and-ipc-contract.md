# ADR-0004: Desktop UI Shell, Orchestrator & `window.apis` IPC Contract

- **Status:** `Accepted`
- **Date:** `2026-12-26`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@docs-architect`, `@unpacker`
- **Related Docs:**
  - KB Specifications: [../kb/08-capture-display-input-clipboard.md](../kb/08-capture-display-input-clipboard.md), [../kb/09-app-orchestration-and-ui-ipc.md](../kb/09-app-orchestration-and-ui-ipc.md), [../kb/10-sca-oss-bom.md](../kb/10-sca-oss-bom.md)
  - Engineering Design Doc: [../design/0001-openpicoconnect-architecture.md](../design/0001-openpicoconnect-architecture.md)
  - Pitfalls: [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md) (`PIT-WIRE-06`, `PIT-BUILD-01`, `PIT-RE-07`)
  - Roadmap Phase / Risk: [../ROADMAP.md](../ROADMAP.md) (`Phase 4D`, `R-07`)

---

## 1. Context & Problem Statement

Full verification of `WP-8` (`WP8_MAIN_ORCHESTRATION.md`), `WP-9` (`KB-09`), and `WP-10` (`KB-10`) uncovered the complete anatomy of PICO Connect's desktop application layer:
- **Upstream Desktop Bloat (`>525 MB`):** ByteDance's custom Electron 36.4.0 fork (`368 MB`) bundles `lynx.framework` (`62.6 MB`), `RenderkitMacOS` (`33 MB`), `SwiftShader` (`21.6 MB`), `libsscronet` (`16.6 MB`), `ANGLE` (`15.4 MB`), `Parfait` (`9.6 MB`), `libMetaSecML` (`9.6 MB`), unused `libffmpeg` (`7.2 MB`), `libcapture_service_client` (`6.6 MB`), Nodeguard V8 bytecode DRM (`darwin*.node` + `10.9 MB` `Common.Build-*.node`), `40` internal ByteDance npm packages, and `69 MB` of dev bloat (`typescript@4.9.5`) shipped in production `dependencies`.
- **Clean Reusable Visual & IPC Core (`WP-9` & `WP-10`):**
  - The actual frontend is a compact **React 18 + TypeScript + `@douyinfe/semi-ui@2.73.0`** (public `MIT` on npm!) app (`~354 KB` stripped JS for the `990×600` main window + `~110 KB` for the `880×600` offscreen VR overlay, `629` CN/EN i18n keys).
  - The entire renderer <-> host boundary is a crisp, fully enumerated `window.apis` contract (**6** helpers, **20** `invoke` RPCs, **47** functional `send` channels + **38** telemetry `track-*` no-ops, and **45** unique main->renderer `ipcRendererOn` push events).
- **Complete Main-Process Orchestration Logic (`WP-8`):**
  - Connects to `libpico_connect_core` (`44` C ABI exports, `10` callbacks), manages `settings.json` (with exact `zN` schema, 8 resolution presets, codec/bitrate gates, `lp()`/`up()`/`pp()` config serializers), runs the `AddVirtualDisplay` event-coalescing/compaction queue (`Ca`/`Oa`/`Ea`/`Sa` preventing display topology storms), polls clipboard (`1,000 ms`, `1 MB` cap, echo guard `ou`), enforces version matching (`major.minor`, e.g. `20.6.*`) & wireless guest confirmation (`30 s` timeout), monitors `ps_server` health (`15 s` reconnect loop), and exports diagnostic logs.
- **Host Environment Reality (`LINUX_ENV.md`):** `libgtk-3-dev` (3.24), `libwebkit2gtk-4.1-dev` (2.52), and `libayatana-appindicator3-dev` (0.5.94) are **all pre-installed (DEV READY)** on `devbox`, along with `node 24.20` and `pnpm 11.22`. Qt6/GTK4 `-dev` headers and Electron are not installed, and Rust `libclang-dev` is missing.

We must choose the Linux desktop UI shell architecture, main-process orchestrator language, JS<->native IPC transport, and CLI parity strategy.

---

## 2. Decision Drivers

- **D1 — Eliminate `>500 MB` Electron & Proprietary Baggage:** Target `< 5 MB` native shell binary + `< 10 MB` static React UI bundle and `< 60 MB` idle RSS.
- **D2 — Direct In-Process Integration with `libopenpico_connect_core.so`:** Avoid building and maintaining a separate Node N-API addon (`addon_linux_x64.node`) or Rust C-FFI wrapper layer when our core capture/client SDK is already native C++23.
- **D3 — 100% WP-9 `window.apis` Contract & Visual Parity:** Preserve the exact `window.apis` TypeScript interface, `990×600` frosted-glass main window, `880×600` dark VR overlay, 8 resolution presets, codec/bitrate gates, battery/perf panel, and CN/EN i18n using public MIT `@douyinfe/semi-ui@2.73.0`, while fixing all 5 verified upstream renderer bugs and `"linux"` platform gaps (`PIT-WIRE-06`).
- **D4 — Zero-Sudo Buildability & Single-Toolchain Simplicity:** Build cleanly inside the same CMake/Ninja C++23 workspace (`apps/desktop_shell/`) plus `pnpm` (`ui/`).
- **D5 — First-Class Headless Linux CLI (`openpico-cli`):** Linux users and CI pipelines must never be forced to open a GUI to probe GPUs, discover/connect headsets, edit settings, or export diagnostics.

---

## 3. Considered Options

1. **Option A — Native C++23 GTK3 + WebKitGTK-4.1 + Ayatana AppIndicator3 Shell (`openpico-connect`) + Vite/React 18/Semi-UI (`ui/`) + First-Class `openpico-cli`**
   - Thin C++23 native shell (`apps/desktop_shell/`) linking `libopenpico_connect_core.so` directly in-process, implementing the WP-8 orchestrator cleanly in C++23, serving `ui/dist/` via a custom `openpico://app/` `WebKitURISchemeHandler`, and injecting the exact WP-9 `window.apis` bridge via `WebKitUserContentManager`.
2. **Option B — Tauri 2.x (Rust Shell) + Vite/React 18/Semi-UI**
   - Same GTK3 + WebKitGTK-4.1 webview underneath, but orchestrated in Rust (`cargo`) calling `libopenpico_connect_core.so` over manual `extern "C"` FFI.
3. **Option C — Stock Electron + Node N-API `addon_linux_x64.node`**
   - Mirror upstream Electron architecture with a Linux N-API addon.
4. **Option D — Pure Native Qt6 / GTK4 GUI Rewrite (No WebView)**
   - Reimplement all screens, presets, animations, and VR overlay widgets in native Qt6 QML or GTK4.

---

## 4. Decision Outcome

**Chosen Option:** **Option A — Native C++23 GTK3 + WebKitGTK-4.1 + Ayatana AppIndicator3 Shell (`openpico-connect`) + Vite/React 18/TypeScript/`@douyinfe/semi-ui` (`ui/`) + First-Class `openpico-cli`**.

**Rationale:**
- **Zero Extra Toolchain, Zero FFI Glue:** Tauri 2.x on Linux is itself a thin wrapper around the exact same three C libraries (`libgtk-3`, `libwebkit2gtk-4.1`, `libayatana-appindicator3`) already pre-installed on `devbox`. Writing the thin shell directly in C++23 inside our existing CMake/Ninja monorepo eliminates Rust/Cargo build coordination, eliminates Node/N-API (`addon_*.node`), eliminates Rust `extern "C"` unsafe FFI wrappers around all 44 C ABI symbols + 10 callbacks, and lets `openpico-connect` share `openpico::common` headers and `nlohmann::json` schemas directly with `openpico-server` and `openpico-cli`.
- **Zero Localhost Port Exposure:** Using `webkit_web_context_register_uri_scheme("openpico", ...)` serves `ui/dist/` from memory/disk under `openpico://app/index.html` and `openpico://app/overlay.html` with strict Content Security Policy (CSP), zero open TCP port, and zero `--disable-features=OutOfBlinkCors` hacks.
- **100% WP-9 Visual & Contract Parity Without Electron Bloat:** Keeps React 18 + `@douyinfe/semi-ui@2.73.0` + `react-i18next` + `lottie-web` (~10 MB total) while cutting >500 MB of Chromium/Lynx/Flutter/telemetry bloat.

### 4.1 Native `WebKitUserContentManager` <-> `window.apis` Bridge Specification

1. **Bootstrap Script Injection (`WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START`):**
   - Injects `window.apis` before any React code executes, exposing the exact 111-property surface from `KB-09` §3:
     - **6 Helpers:** `platform() -> "linux"`, `region() -> config.region` (`"cn"` / `"global"`), `buildFlavor() -> "main"`, `setTimeoutTimers(cb, ms)`, `ipcRendererOn(channel, cb)`, `removeIpcListeners(channel)`.
     - **20 `invoke` RPCs:** Generate monotonic `reqId`, store `{resolve, reject}` in a JS `Map`, call `window.webkit.messageHandlers.openpicoIpc.postMessage({kind:"invoke", id:reqId, channel, args})`. C++ resolves/rejects by evaluating `window.__openpicoResolve(id, ok, jsonPayload)` on the GTK main thread via `g_idle_add`.
     - **47 Functional `send` Channels:** Post `{kind:"send", channel, args}` directly to `openpicoIpc`.
     - **38 `track-*` Telemetry Channels:** No-op immediately in JS (zero native IPC round-trips, zero cloud telemetry).
     - **45 Unique Main -> Renderer Events:** C++ pushes events onto the GTK main thread via `window.__openpicoEmit(channel, jsonArgs)` (protecting both `pages/app` and `pages/offscreen` listeners; never leaking listeners on teardown).
2. **Thread-Safety Invariant:** All 10 callbacks fired by `libopenpico_connect_core.so` (`Center` / capture / GPU monitor threads) marshal payloads onto the GTK main loop via `g_idle_add_full` before touching any GTK3 / WebKitGTK widget or `AppIndicator`.

### 4.2 C++23 WP-8 Main-Process Orchestrator Mapping (`apps/desktop_shell/`)

| WP-8 Upstream Component | OpenPICOConnect C++23 Component (`openpico::shell`) | Exact Linux Behavior & Upstream Bug Fixes |
|---|---|---|
| `darwin*.node` + `Common.Build-*.node` | Plain compiled C++23 `openpico-connect` | **Zero bytecode DRM**; single-instance enforced via `GtkApplication` D-Bus ID (`org.openpicoconnect.App`) |
| `Gu` (`990×600`) + `Vp` (`880×600`) + `Xp` Tray | `MainWindow` (GTK3 `990×600`, non-resizable) + `OverlayWindow` (`880×600`) + `TrayIndicator` (`Ayatana AppIndicator3`) | 3-state tray icons (`idle` / `wired` / `wireless`), Show/Quit localized menu, `closeToTray` support, optional `--open-as-hidden` autostart flag |
| `SettingsStore` (`PICO Connect TMP/` + `SimpleKVStore`) | `SettingsStore` in `$XDG_CONFIG_HOME/openpicoconnect/` (`settings.json`, `discovery.json`, `swift.ini`, `controller_pose/*.json`, `virtual_displays.json`) | Atomic `.tmp` + `fsync` + `rename()`; exact `zN` schema, legacy migration, bitrate bounds (`20–1000 Mbps` AVC non-smooth/sd, `20–600 Mbps` other), `lp()`/`up()`/`pp()` serializers (including `sharpenRate` float normalization `val < 95 ? val / 100.0 : 0.95` for both `game` & `desktop`, and flat `{ autoConnect, verification: bool, token: string, confirmWirelessConnect, autoKmReverseControl }` `connect` payload), 5 controller pose presets |
| `AddVirtualDisplay` Queue (`Ca`/`Oa`/`Ea`/`Sa`/`Na`) | `VirtualDisplayQueue` | Serialized creation (`10 s` timeout), buffers `UpdateDisplay*` events during creation, compacts canceling `add->remove` pairs before flushing `AddVirtualDisplayResponse` first |
| `ServiceSupervisor` (`SMAppService` + `ps_service_launcher`) | `ServiceSupervisor` | Checks `systemctl --user is-active openpicoconnect-daemon.service` + `/tmp/pico_connect_pipe` connect (`15 s` retry loop); starts user unit or spawns `openpico-server` fallback; maps cleanly to `set-service-state` (`0/1/2/3`) |
| Offline Guest Flow & Wireless Confirm | `SessionOrchestrator` | **Defaults to Guest Mode (`guestMode=true`, `connect.verification=false`, `connect.token=""`)** — instant local LAN/USB with zero cloud SSO! Enforces `major.minor` match (`20.6.*`), instant USB approval, and 30s `wireless-connect-confirm` modal for Wi-Fi |
| `au`/`cu` Clipboard Monitor | `ClipboardMonitor` | `1,000 ms` poll / Wayland `IClipboardBackend` event, `1 MB` cap, echo suppression `ou`, priority `image/png -> text/html -> application/rtf -> text/plain` |
| `export-pc-logs` | `LogExporter` | GTK `GtkFileChooserNative` save dialog -> archives `$XDG_STATE_HOME/openpicoconnect/logs/` + `manifest.json` + hardware probe report into `.tar.gz`/`.zip` locally (zero TOS upload) |
| Upstream Renderer Quirks (`PIT-WIRE-06`) | `ui/` React 18 + `@douyinfe/semi-ui@2.73.0` | **Fixes all 5 verified WP-9 bugs:** (1) `video` reset dirty-check uses `"avc"`, (2) `audio` reset dirty-check matches Linux default `volume: 80`/`output: "both"`, (3) reset diff includes `legend`/`legendplus`, (4) `"frequency"` spelling, (5) English `"Wireless Connection"` i18n fix; enables `"linux"` in Export Logs, Game Perf Panel, 3-option audio (`hmd`/`pc`/`both`), and HEVC Main10 when hardware-probed |

### 4.3 First-Class Linux CLI (`apps/cli/` -> `openpico-cli`)
Shares `openpico_client_sdk`, `openpico_common`, and `openpico_media` probe APIs without linking GTK3/WebKitGTK:
- `openpico-cli status` — daemon status, connected HMD, transport type (Wi-Fi/USB), live video/audio stats JSON or table.
- `openpico-cli probe [--json]` — enumerates `/dev/dri/renderD*` encoders (NVENC/VA-API/Vulkan/SW), PipeWire nodes, XDG portals, `/dev/uinput`, and USB PICO devices.
- `openpico-cli discover [--timeout 5s]` — lists discovered headsets over mDNS, UDP `61537`, and USB2.
- `openpico-cli config {get|set|reset}` — edits the exact same `$XDG_CONFIG_HOME/openpicoconnect/settings.json` used by `openpico-connect`.
- `openpico-cli diagnostics export -o <file.tar.gz>` — headless diagnostic bundle export.
- `openpico-cli loopback-test` — triggers self-contained local streaming self-check.

### Positive Consequences
- Total installed shell + UI footprint `< 15 MB` (vs `>525 MB` Electron DMG) with sub-second startup and `< 60 MB` idle RSS.
- 100% single-repo C++23 build for all native components; zero `libclang` or Node-ABI version-skew issues (`PIT-BUILD-01`, `PIT-BUILD-04`).
- `ui/` can still be developed and hot-reloaded rapidly in any browser (`pnpm dev`) using a TypeScript mock `window.apis` shim (`ui/src/ipc/mock_apis.ts`).

### Negative Consequences / Trade-Offs
- WebKitGTK-4.1 rendering subtle CSS differences vs Chromium (`backdrop-filter: blur(100px)` performance on software compositors) require testing on GNOME Wayland and tuning CSS blur radius cleanly.
- Maintaining our custom `window.apis` JSON marshaler (~300 LOC C++) instead of Tauri's code-generated command macros.

### Mitigations & Pitfalls to Track
- Provide a single typed TypeScript contract file (`ui/src/ipc/contract.ts`) + C++ channel constant header (`apps/desktop_shell/src/ipc_channels.h`) verified by unit tests against all 111 WP-9 channel names.
- Clamp expensive `backdrop-filter` blur radius gracefully on Linux WebKitGTK while preserving `#101319`/`#1A1C22` dark overlay and frosted light-mode aesthetics.

---

## 5. Detailed Option Comparison

| Criterion | Option A: C++23 GTK3+WebKitGTK + React/Semi-UI | Option B: Tauri 2.x (Rust) + React/Semi-UI | Option C: Electron + N-API Addon | Option D: Pure Native Qt6/GTK4 |
|---|---|---|---|---|
| **WP-9 `window.apis` & Visual Parity** | **100%** (reuses React 18 + MIT Semi-UI directly) | 100% | 100% | Low (full widget/CSS/Lottie rewrite) |
| **Installed Size / Idle RSS** | **`~15 MB` / `< 60 MB`** | `~15 MB` / `< 60 MB` | `>380 MB` / `>250 MB` | `~20 MB` / `~40 MB` |
| **Integration with `libopenpico_connect_core.so`** | **Direct in-process C++23 link (0 FFI glue)** | Manual Rust `unsafe extern "C"` FFI for 44 fns + 10 callbacks | Extra C++ N-API `.node` addon + Node header skew (`PIT-BUILD-04`) | Direct C++ link |
| **Host Build Friction (`LINUX_ENV`)** | **Zero** (`gtk+-3.0`, `webkit2gtk-4.1`, `ayatana-appindicator3`, `pnpm` ALL ready) | Medium (dual CMake+Cargo build; `clippy`/`rustfmt`/`libclang` missing) | High (downloads Electron binaries + Node ABI pin) | **Blocked** (`qt6-base-dev` / `libgtk-4-dev` missing on host) |
| **Testability (Headless / CI)** | **High** (C++ orchestrator unit-tested headless; React UI tested via Vitest + mock `window.apis`) | High | Medium | Medium |
| **Maintenance Cost** | **Low** (1 C++23 native stack + 1 clean Vite TS app) | Medium (3 languages: C++, Rust, TS) | High (Chromium/Electron upgrades + Node ABI churn) | High (divergent UI maintenance per upstream DMG) |

---

## 6. Verification & Rollback Plan

- **Verification Criteria:**
  1. C++ GoogleTest suite verifying `SettingsStore` validation/migration/serialization (`lp()`/`up()`/`pp()`), `VirtualDisplayQueue` event compaction, `SessionOrchestrator` version-gate & 30s wireless confirm state machine, and all 111 IPC channel route registrations without needing an X11/Wayland display.
  2. Frontend `pnpm typecheck && pnpm lint && pnpm test && pnpm build` passing with 0 errors/warnings under strict TypeScript, verifying all 8 resolution presets, codec/bitrate gates (`600 Mbps` countdown modal), and all 5 fixed WP-9 bugs.
  3. Live desktop launch test on `devbox` GNOME Wayland verifying `openpico-connect` renders `990×600` main window via `openpico://app/`, displays AppIndicator3 tray icon, connects to `openpico-server` over `/tmp/pico_connect_pipe`, and passes `openpico-cli probe`.
- **Reversibility:** Because `ui/` depends strictly on the standard `window.apis` contract and all capture/streaming logic lives in `libopenpico_connect_core.so` (44-export C ABI), swapping the thin GTK3/WebKitGTK wrapper (`apps/desktop_shell/`) for Tauri 2.x, GTK4/WebKitGTK-6.0, or an Electron host requires zero changes to `libs/*`, `daemons/server`, `apps/cli`, or `ui/`.
