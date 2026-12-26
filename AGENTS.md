# AGENTS.md — OpenPICOConnect Engineering Guide for AI Coding Agents

> **Purpose:** Concise, authoritative operating manual for AI coding agents (Antigravity, Claude Code, Codex, Cursor, Gemini CLI, GitHub Copilot) contributing to **OpenPICOConnect**. Read this file before editing code.

## 1. Project Identity & Clean-Room Boundary

- **What this is:** Clean-room, Apache-2.0 Linux desktop streaming client, background daemon, and CLI wire-compatible with stock **PICO Connect (`v20.6.7`)** — built primarily and live-verified for **PICO Space Pro** (`swan`), and also compatible with PICO 4 Ultra / PICO 4 / PICO Neo3 headsets (no headset sideloading or root required).
- **Stack:** `C++23` (CMake 4 + Ninja, GCC 14/15, Protobuf `29.3`, Boost.Asio, PipeWire, libusb-1.0, NVENC/VA-API, `/dev/uinput`, GTK3 + WebKitGTK-4.1) + `React 18` / TypeScript / Vite (`ui/`, zero Electron, zero Semi-UI, `< 35 KiB` CSS).
- **Hard Clean-Room Rule:** NEVER commit proprietary binaries, ByteDance/PICO `.woff2` fonts, raster artwork, reverse-engineering dumps, or scratch artifacts into this repository. All code, shaders, icons, and docs must remain 100% clean-room Apache-2.0.

---

## 2. Repository Map

| Path | Role | Key Targets / Artifacts |
| --- | --- | --- |
| `proto/` | 26 wire-compatible `.proto` schemas (`ps_common`, `ps_rpc`) | `openpico_proto` |
| `libs/base/` | TaskQueue, logging, net utils, TCP3/`PRC1`, UDP2, USB2, LocalStream, Domain | `openpico_base` |
| `libs/common/` | Error codes, `proto_cvt` (`+1` enum shift), `DesktopFrameIpc`, `desktop_stream_params`, `hardware_auto_tune` | `openpico_common` |
| `libs/protocol/rpc/` | RPC engine, Switch channel multiplexing, EventStream | `openpico_protocol_rpc` |
| `libs/protocol/discovery/` | UDP `61537` broadcast, Avahi mDNS `_picoxrss2._tcp`, `PeerServiceManager`, `ClockSync` | `openpico_protocol_discovery` |
| `libs/media/video/` | NVENC (CUDA ARGB GPU CSC + BT.709 VUI), VA-API, packetizer, bitstream parser, ABR | `openpico_media_video` |
| `libs/media/audio/` | PipeWire virtual speaker/mic, WirePlumber restore, jitter buffer, RT SPSC decoupling | `openpico_media_audio` |
| `libs/client_sdk/` | Local IPC client (`PICOConnectExternal`), fast-path input/event dispatch | `openpico_client_sdk` |
| `libs/capture/` | Wayland Portal/PipeWire (zero-prompt `Registry.Register` + 10-bit HDR) & X11 capture, virtual displays, `InputCapture`+`libei` PCH, dual `/dev/uinput`, 44-symbol C ABI | `openpico_connect_core` |
| `libs/vr/` | One Euro 31-bone hand tracking, eye tracking, built-in VRCFT OSC/OSCQuery, DP-VR (`wp_drm_lease_v1` / `VK_KHR_display` / AADT / 457-bit metadata), `SteamVrIpc`, `SteamVrManager` | `openpico_vr` |
| `steamvr_driver/` | Clean-room OpenVR 2.x Linux Direct-Mode SteamVR driver (strictly 1 export: `HmdDriverFactory`) | `driver_openpico_linux.so` |
| `daemons/server/` | Background streaming daemon (`openpico-server`) + read-only `ControlShimServer` | `openpico-server` |
| `apps/desktop_shell/` | Native frameless `990×600` GTK3 + WebKitGTK-4.1 shell, tray, settings, orchestrator | `openpico-connect` |
| `apps/cli/` | Headless CLI (`status`, `doctor --deep`, `optimize`, `connect`, `audio`, `logs export`) | `openpico-cli` |
| `ui/` | Pure React 18 renderer + 4 zero-dependency primitives (`PicoSwitch/Dropdown/Slider/Modal`) | `ui/dist/` |
| `tests/e2e/` | Multi-process `openpico-server` + `DesktopFrameIpc` + `MockPICOHeadset` + `ffmpeg` pixel decode | `openpico_e2e_test` |
| `packaging/` | CPack `.deb`/`.tar.gz`, systemd user units, udev rules (30 VID/PIDs + `/dev/uinput`), desktop icon | `packaging/CMakeLists.txt` |
| `scripts/` | Static lint gate (`lint.sh`) and multi-preset CI runner (`ci.sh`) | `scripts/{lint,ci}.sh` |
| `docs/` | Architecture, ADRs, KB (`docs/kb/00..10-*.md`), coding standards, pitfalls (`PIT-IMPL-01..26`), RSI log | `docs/` |

---

## 3. Build, Lint & Test Commands

Run verification before declaring any change complete:

```bash
# 1. Static lint & hygiene gate (7 checks: protos, shellcheck/bash, C++ line-len/TODO/raw-new, TS, CMake, desktop/udev, MD links)
./scripts/lint.sh

# 2. Fast local CI (lint + UI typecheck/lint/format/test/build + Debug C++ build & ctest)
./scripts/ci.sh --quick

# 3. Full release CI (all 4 CMake presets: debug, release, asan-ubsan, tsan + UI + desktop --smoke-test + CPack + dpkg-deb)
./scripts/ci.sh --full

# 4. Individual CMake presets
cmake --preset debug      && cmake --build build/debug      -j$(nproc) && ctest --test-dir build/debug      --output-on-failure
cmake --preset release    && cmake --build build/release    -j$(nproc) && ctest --test-dir build/release    --output-on-failure
cmake --preset asan-ubsan && cmake --build build/asan-ubsan -j$(nproc) && ASAN_OPTIONS=detect_container_overflow=0 ctest --test-dir build/asan-ubsan --output-on-failure
cmake --preset tsan       && cmake --build build/tsan       -j$(nproc) && ctest --test-dir build/tsan       --output-on-failure

# 5. Frontend UI checks
cd ui && pnpm typecheck && pnpm lint && pnpm format:check && pnpm test -- --run && pnpm build

# 6. Live host diagnostics (when running on a Linux GPU host)
openpico-cli status --json
openpico-cli doctor --deep
openpico-cli optimize --dry-run
```

> **Sanitizer Note:** Prebuilt static `libprotobuf.a` is not ASan-instrumented; always pass `ASAN_OPTIONS=detect_container_overflow=0` (configured in `CMakePresets.json`). When multiple agents work concurrently, isolate build dirs (`build/w-<name>`) and remove them before committing.

---

## 4. Non-Negotiable Architecture, Wire & ABI Invariants

Breaking any item below causes real-hardware regressions on **PICO Space Pro** (`swan`) / GNOME Wayland (and compatible PICO 4 Ultra / PICO 4 / Neo3 headsets):

1. **Exact Proto & Enum Parity (`libs/common/src/proto_cvt.cc`):**
   - `ps_common` vs `ps_rpc` has a `+1` enum shift on `DeviceType`, `SideType`, `DeviceTrackingOrigin`, and `SessionStateType`. Always convert through `openpico::common::cvt::*`; never cast raw ints across proto namespaces.
   - `proto/ps_rpc/pico_connect/desktop.proto` field `refresh_rate_khz` is legacy-named: real PICO Connect populates **raw Hz** (e.g. `90`), NOT mHz/kHz. Always normalize via `openpico/common/desktop_stream_params.h`.
2. **Frozen Public ABIs:**
   - `libopenpico_connect_core.so` exports strictly **44** `OPENPICO_CAPTURE_API` C symbols (`libs/capture/openpico_connect_core.version`). Do not break or add exports arbitrarily.
   - `driver_openpico_linux.so` exports strictly **1** symbol (`HmdDriverFactory`, `steamvr_driver/driver_openpico_linux.version`).
   - Preload `window.apis` exposes strictly **111** upstream-compatible keys (`apps/desktop_shell/src/preload_script.cc`). Put Linux-specific extensions on `window.__OPENPICO_LINUX__` / `window.openpicoLinux`.
3. **Single-Source Shared Contracts (`libs/common`):**
   - FPS normalization, 4K resolution clamping, 64-px codec alignment, audio mic percent-to-gain, and runtime dir resolution live in `libs/common/include/openpico/common/desktop_stream_params.h`.
   - Hardware GPU tiering & optimal streaming config recommendations live in `libs/common/include/openpico/common/hardware_auto_tune.h` (shared by `apps/desktop_shell` and `apps/cli`). Never duplicate these formulas.
4. **Discovery & Session Handshake (`libs/protocol/discovery`, `daemons/server`):**
   - HMD (`service_type == 0`) is the sole initiator of `ConnectToPeerService (0x65)`.
   - `AllocateSwitchChannelEvent` `ch=0` reply uses empty `event_type = ""` and MUST flush before `ResetConnectPermissionEvent(0x100003fd)` is sent on `"PICOConnect"`.
   - Directed physical-interface UDP `61537` broadcasts (e.g. `192.168.1.255`) are mandatory so VPN/TUN policy routes (`FlClash` / `tun0`) do not swallow `255.255.255.255`.
   - Primary `PICOConnectExternal` slot is singleton: read-only CLI tools must query `ControlShimServer` (`/tmp/ps_server_control_swan`) instead of evicting the running GUI.
5. **Hardware Video, Colorimetry & Bitrate Stability (`libs/media/video`, `daemons/server`):**
   - NVENC v12 ABI constants: `NV_ENC_PIC_FLAG_FORCEIDR = 0x02`, `NV_ENC_PIC_FLAG_OUTPUT_SPSPPS = 0x04`, `NV_ENC_BUFFER_FORMAT_YUV420_10BIT = 0x00010000U`, `NV_ENC_BUFFER_FORMAT_ARGB = 0x01000000U`.
   - Always populate **BT.709 Full-Range VUI** (`colourMatrix=1, colourPrimaries=1, transferCharacteristics=1, videoFullRangeFlag=1`) on NVENC/VA-API; omitting VUI causes BT.601-in-BT.709 green tint on Snapdragon XR2 decoders (`PIT-IMPL-23`).
   - `VideoEncoderParams::allow_software_fallback` defaults to `false`. Never silently fall back to stub/software encoders in production.
   - Keep 250 ms VBV headroom (`>= 250 KB`) + Spatial AQ for crisp 4K keyframes, flush stale queued frames before arming ABR, deduplicate KeepAlive RTT samples, and respect wired-PC (`80 Mbps`) vs dual-Wi-Fi (`50 Mbps`) ceilings (`PIT-IMPL-24`, `PIT-IMPL-26`).
6. **TCP3 Zero-Bufferbloat & Priority Lane (`libs/base/src/tcp3_transport.cc`):**
   - Always enforce `TCP_NOTSENT_LOWAT = 64 KiB`, bounded TCP3 `SO_SNDBUF` (`256 KiB` default), `ioctl(TIOCOUTQ)` inside `QueuedBytes()`, and the 2-lane frame-atomic send queue where Control/KeepAlive/RPC/Input/Audio (`media_type != 2`) ALWAYS preempt Video (`media_type == 2`).
7. **Wayland Capture, Cursor & Smart Type Input (`libs/capture`):**
   - Prefer `cursor_mode = 4 (Metadata)` over `Embedded (2)` so `SetShowCursor(false)` dynamically hides the OS cursor during HMD control (eliminating double-cursor ghosting, `PIT-IMPL-25`), and validate `SPA_META_Cursor` strictly against `meta->size` (`PIT-IMPL-21`).
   - Never select XWayland `XTest` when `WAYLAND_DISPLAY` is set. Use separate `libinput`-recognized `/dev/uinput` keyboard and `EV_ABS`-only pointer devices (adding `REL_X/Y` breaks `POINTER_MOTION_ABSOLUTE`, `PIT-IMPL-14`).
   - `desktop.clipboard` defaults to `false`; gate both capture polling and remote application cleanly.
8. **PipeWire Audio & IPC Security (`libs/media/audio`, `libs/common`, `libs/base`):**
   - Never perform network I/O, mutex contention, heap allocation, or logging inside PipeWire's RT `OnCaptureProcess` callback; decouple via lock-free SPSC ring.
   - Apply mic volume gain in ONE stage only (`AudioDeviceManager` -> backend; keep `AudioReceiveStream` at unity `1.0f`, `PIT-IMPL-18`).
   - All Unix domain sockets must use `lstat()` + `S_ISSOCK` before `unlink`, pre-bind `fchmod(0600)`, and `SO_PEERCRED` same-UID verification; `DesktopFrameIpc` `memfd` pools must enforce `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` (`PIT-IMPL-19`).
9. **UI Anti-Slop Visual Governance (`ui/`, `apps/desktop_shell/`):**
   - Do NOT reintroduce `@douyinfe/semi-ui` or raw `<select>` / `<input type="range">` controls; keep built CSS `< 35 KiB`.
   - Zero `1px` borders or drop shadows on static cards/rows; use tonal elevation + `2px` grouped row gaps (`docs/CODING_STANDARDS_AND_LINT.md`).
   - Never create a double titlebar: `ShellWindow` negotiates `hasCustomTitlebar` via `gdk_screen_is_composited()` and feeds cached GTK `button-press-event` timestamps into `gtk_window_begin_move_drag()` (`PIT-IMPL-20`).

---

## 5. Mandatory Quality Gates (`QG-1`–`QG-6`)

Before finishing any PR or task, ensure all applicable gates pass (detailed in [`docs/CODING_STANDARDS_AND_LINT.md`](docs/CODING_STANDARDS_AND_LINT.md)):

- **QG-1 (Zero Silent Fallbacks):** No silent stubs, empty no-op handlers, or swallowed parse/transport errors in production paths.
- **QG-2 (Real-Boundary Verification):** Video changes must pass real `/usr/bin/ffmpeg` + `ffprobe` pixel & BT.709 VUI assertions; IPC/daemon changes must pass real socket/2-process E2E tests.
- **QG-3 (Single-Source Contracts):** Shared math, limits, and hardware rules belong in `libs/common/`, never copy-pasted.
- **QG-4 (Compile & Sanitizer Discipline):** Zero warnings under `-Wall -Wextra -Wpedantic -Werror`, zero raw owning `new`/`delete`, 100-char line limit, clean Debug + Release + ASan+UBSan + TSan runs.
- **QG-5 (Packaging & Systemd Hygiene):** `desktop-file-validate`, `udevadm verify`, `bash -n`, and `openpico-connect --smoke-test --ui-dir ui/dist` pass.
- **QG-6 (Visual Screenshot Gate):** Any UI change MUST be rendered at `990×600@2x` in Headless Chrome (`google-chrome --headless=new`) and visually inspected (no clipping, no unintended scrollbars, zero AI-slop chrome, CSS `< 35 KiB`).

---

## 6. Deep Reference Docs

- Architecture & ADRs: [`docs/design/0001-openpicoconnect-architecture.md`](docs/design/0001-openpicoconnect-architecture.md), [`docs/adr/`](docs/adr)
- Pitfalls & Battle-Tested Lessons (`PIT-IMPL-01..26`): [`docs/PITFALLS_AND_GOTCHAS.md`](docs/PITFALLS_AND_GOTCHAS.md)
- Coding Standards & Lint Policy: [`docs/CODING_STANDARDS_AND_LINT.md`](docs/CODING_STANDARDS_AND_LINT.md)
- Recursive Self-Improvement Log & KPIs: [`docs/RSI_LOG.md`](docs/RSI_LOG.md)
- Engineering Knowledge Base (Protocol, Video, Audio, Capture, SCA BOM): [`docs/kb/README.md`](docs/kb/README.md)
- AI Search / Crawler Map: [`llms.txt`](llms.txt)

## 7. Git Hygiene

- Use Conventional Commits (`feat:`, `fix:`, `docs:`, `refactor:`, `test:`, `chore:`).
- Never commit `build/`, `ui/dist/`, `node_modules/`, `*.deb`, `*.tar.gz`, secrets, or personal tokens.
- Verify `./scripts/lint.sh` passes and `git status --short` is clean before handoff.
