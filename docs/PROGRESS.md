# OpenPICOConnect Live Progress Ledger

> **Target Protocol Baseline:** `PICO Connect v20.6.7.8` (macOS universal CN)
> **Workspace Repository:** `OpenPICOConnect` (`master`)
> **Last Updated:** 2026-12-26 (Final Release Sync — **Phases 1–4 & Phase 5 Software Conformance / E2E / Packaging 100% COMPLETE & VERIFIED**: **14/14 Modules**, **`225` Automated Tests** [`207` C++ GTests × 4 presets + `18` Vitest UI tests] PASS · Physical HMD Soak `PENDING_PHYSICAL_HMD`)

**Status Legend:** `DONE` · `VERIFIED` · `IN_PROGRESS` · `IN_REVIEW` · `BLOCKED` · `PENDING` · `PENDING_PHYSICAL_HMD` · `DEFERRED`

---

## 1. Phase Dashboard

| Phase | Scope | Status | Exit Gate Summary |
|---|---|---|---|
| **Phase 1** | DMG Extraction, 48-Binary Catalog, `zword` Verification, Linux Host Audit, Docs/KB v1 | `DONE` | 34,899/34,899 ASAR SHA-256 pass; 80/80 pkg pass; `zword 0.2.3` verified; host GPU/Wayland/PipeWire audited; Docs/KB v1 landed |
| **Phase 2** | Byte-Accurate Reverse Engineering, Independent Verification & OSS SCA (`WP-1` .. `WP-10`) | `DONE` | **100% VERIFIED:** Core RE (`WP-1`..`WP-6`) Cross-WP Certified (#51); App RE (`WP-7`..`WP-9`) Cross-Layer Certified (#63); OSS SCA (`WP-10`) Certified (#54); all 11 KB docs (`00`–`10`) verified & ingested |
| **Phase 3** | System Architecture Design Doc, ADRs (`0001..0005`), CMake/Proto/Lint Repo Scaffold | `DONE` | `sys-architect` landed `docs/design/0001-*` + `ADR 0001..0005` (#65); `unpacker` landed C++23 CMake/Ninja + 26-proto `openpico_proto` + 7/7 GTests PASS (`debug`/`release`/`asan-ubsan`) + `scripts/lint.sh` PASS (#62) |
| **Phase 4** | Modular Linux Implementation (`proto/`, `libs/*`, `daemons/server`, `apps/{cli,desktop_shell}`, `ui/`, `packaging/`) | `DONE` | **14/14 Modules 100% `VERIFIED`:** `207` C++ GTests (`0` `-Werror` warnings across `debug`, `release`, `asan-ubsan`, `tsan`) + `18` Vitest UI tests (`976 KB` dist, `111/111` `window.apis`) + `30/30` udev rules + `lint.sh` PASS |
| **Phase 5** | Cross-Layer Alignment, `MockPICOHeadset` E2E, Packaging & Physical HMD Validation | `VERIFIED` *(SW/E2E)* · `PENDING_PHYSICAL_HMD` | Cross-layer wire fixes (`micVolume 0..100 / 100.0f`, `game.bitrateMbps`, `game.bodyTracker`, recursive `ChangeConfigEvent` merge), `MockPICOHeadset` E2E (`12/12` 4-preset stress), live 3-process smoke & CPack `.deb`/`.tar.gz` **COMPLETE**; physical PICO headset soak `PENDING_PHYSICAL_HMD` |

---

## 2. Phase 1 Verified Artifacts (Completed)

| Artifact | Owner | Status | Key Verified Metrics |
|---|---|---|---|
| `scratch/INVENTORY.md` | `unpacker` | `VERIFIED` | DMG UDIF/APFS extracted (201 files, 0 errors); `app.asar` unpacked (34,899/34,899 SHA-256); `PICOStreamingService.pkg` unpacked (80/80); 48 Mach-O binaries cataloged; 18 universal pairs pre-sliced |
| `scratch/ZWORD_GUIDE.md` | `zword-scout` | `VERIFIED` | `zword 0.2.3` zero-copy universal Mach-O verified; 33 MB benchmark (`prepare --wait` 1.01 s, warm `decompile` 0.06–0.20 s); 6 concurrent readers verified |
| `scratch/LINUX_ENV.md` | `linux-platform-scout` | `VERIFIED` | Ubuntu 26.04.1 LTS, Kernel 7.0.0, Ryzen 7 9700X, dual-GPU RTX 3060 (`h264/hevc_nvenc`, `h264/hevc_vulkan` PASS) + AMD iGPU (`h264/hevc_vaapi`, `h264_vulkan` PASS); GNOME Wayland + PipeWire 1.6.2 + XDG portals + Avahi + `/dev/uinput` |
| `README.md`, `docs/**` (v1 + Batch 2A/2B-1/2B-2) | `docs-architect` | `DONE` | Full governance docs, license gate, pitfalls ledger (`PIT-BUILD-01..08`, `PIT-WIRE-01..11`), templates, and all 11 KB docs (`00`–`10`) 100% `VERIFIED` |

---

## 3. Phase 2 Reverse-Engineering & SCA Work-Package Tracker (`WP-1` .. `WP-10`)

| WP | Subsystem | Author | Independent Verifier | Scratch Spec Output | Target KB Document | RE Status | Verifier Gate | KB Ingested |
|---|---|---|---|---|---|---|---|---|
| **WP-1** | Protobuf Schema Recovery (`26` `.proto`, `337` msgs, `0` diffs) & `libps_common` (`138` error codes) | `unpacker` | `re-verifier-core` | `scratch/re_specs/WP1_PROTO_AND_COMMON.md` + `protos/` | [kb/02-protobuf-and-wire-models.md](kb/02-protobuf-and-wire-models.md) | `DONE` | `VERIFIED` (#25, #51) | **Yes** |
| **WP-2** | Low-Level Transport (`TCP3`/`PRC1`, `UDP2`, `USB2` 30-entry allowlist, `LocalStream`/`Domain`, SHM) | `zword-scout` | `re-verifier-core` | `scratch/re_specs/WP2_TRANSPORT_BASE.md` | [kb/03-transport-and-usb-aoa.md](kb/03-transport-and-usb-aoa.md) | `DONE` | `VERIFIED` (#42, #51) | **Yes** |
| **WP-3** | Discovery (`_picoxrss2._tcp`, UDP `61537`, `ManualServer`), Pairing, USB Grace & `ClockSync` | `re-discovery` | `re-verifier-core` | `scratch/re_specs/WP3_DISCOVERY_SESSION.md` | [kb/04-discovery-pairing-clocksync.md](kb/04-discovery-pairing-clocksync.md) | `DONE` | `VERIFIED` (#44, #51) | **Yes** |
| **WP-4** | RPC Framing (`ps_rpc::Rpc`), Local IPC (`/tmp/pico_connect_pipe`), `Switch*` & `EventStream` | `re-rpc` | `re-verifier-core` | `scratch/re_specs/WP4_RPC_SWITCH.md` | [kb/05-rpc-and-switch-protocol.md](kb/05-rpc-and-switch-protocol.md) | `DONE` | `VERIFIED` (#29, #51) | **Yes** |
| **WP-5** | Video Pipeline, Dynamic/Extension Packetizers, 7 Wire TLVs, Closed-RAP, AADT & 52-Key ABR | `re-video` | `re-verifier-core` | `scratch/re_specs/WP5_VIDEO_PIPELINE.md` | [kb/06-video-pipeline-and-abr.md](kb/06-video-pipeline-and-abr.md) | `DONE` | `VERIFIED` (#39, #51) | **Yes** |
| **WP-6** | Audio Pipeline, Lock-Free HAL Ring, 0-B PCM Wire, `[40..150]ms` Jitter Buffer & PipeWire Blueprint | `re-audio` | `re-verifier-core` | `scratch/re_specs/WP6_AUDIO_PIPELINE.md` | [kb/07-audio-pipeline-and-pipewire.md](kb/07-audio-pipeline-and-pipewire.md) | `DONE` | `VERIFIED` (#34, #51) | **Yes** |
| **WP-7** | Desktop Capture (`44` C ABI), Virtual Displays, Input/Cursor/Keymaps, Clipboard & `addon` (`37` N-API) | `linux-platform-scout` | `re-verifier-app` | `scratch/re_specs/WP7_CAPTURE_INPUT_CORE.md` | [kb/08-capture-display-input-clipboard.md](kb/08-capture-display-input-clipboard.md) | `DONE` | `VERIFIED` (#52) | **Yes** |
| **WP-8** | Electron Main-Process Unpacker (`darwin*.node` / `Common.Build-*`, `1,412` SFIs) & Lifecycle | `re-mainproc` | `re-verifier-app` | `scratch/re_specs/WP8_MAIN_ORCHESTRATION.md` | [kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md) | `DONE` | `VERIFIED` (#63) | **Yes** |
| **WP-9** | Frontend UI, `zN` Settings, 8 Presets, 111 Preload Props, 46 Listeners & Design Tokens | `re-frontend` | `re-verifier-app` | `scratch/re_specs/WP9_FRONTEND_UI_IPC.md` | [kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md) | `DONE` | `VERIFIED` (#24, #63) | **Yes** |
| **WP-10** | Deep Software Composition Analysis (SCA), 5-Lib Core BOM, 740 npm Pkgs & License Matrix | `unpacker` | Coordinator | `scratch/re_specs/SCA_OSS_BOM.md` + `sca_sbom.json` | [kb/10-sca-oss-bom.md](kb/10-sca-oss-bom.md) | `DONE` | `VERIFIED` (#54) | **Yes** |

---

## 4. Feature Parity Matrix (`macOS v20.6.7.8` -> `Linux OpenPICOConnect`)

| Capability Domain | macOS `v20.6.7.8` Implementation | Linux Target Implementation | Spec Status | Code Status | Hardware Test |
|---|---|---|---|---|---|
| **Protobuf Schemas (`ps_rpc`, `service_detector`)** | 26 embedded `proto3` schemas (`337` msgs, `35` enums) | Generated `openpico_proto` (`7/7`) + `openpico_common` (`19/19`, `138/138` errors, `4` `+1` enums) | `VERIFIED` (WP-1) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Network Transport (`TCP3` / `PRC1` / `UDP2`)** | `libps_base` cleartext 0/1/4/5-B framing, `PRC1` reconnect, DSCP `0x88` | Wire-identical Linux `TCP3`/`PRC1`/`UDP2` + symbolic `<cerrno>` + 40B `TCP_INFO` (`libs/base` `24/24` 4-preset PASS) | `VERIFIED` (WP-2) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Wired USB Transport (`USB2`)** | `libps_base` + `libusb-1.0` direct bulk (30-entry allowlist + `"swan"`/`"space"`, no AOA) | Dynamic `dlopen("libusb-1.0.so.0")` + `auto_detach_kernel_driver` + `packaging/udev` (`30/30` rules PASS) | `VERIFIED` (WP-2/10) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Local IPC (`/tmp/pico_connect_pipe`)** | `LocalStream` Unix socket + `127.0.0.1:54000` (`ch=0`, `1 MiB` buf) | Drop-in Linux `LocalStream` + `Domain` (`SCM_RIGHTS` send/recv) + `libs/client_sdk` (`17/17` 4-preset PASS) | `VERIFIED` (WP-2/4) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **LAN Discovery, Pairing, USB Grace & ClockSync** | Browse-only `_picoxrss2._tcp`, UDP `61537`, `"hmd_"<"xre_"` outbound TCP3, HMD-init `0x65`, `steady_clock` us | Avahi/mDNS + UDP `61537` + `ManualServer` + USB bypass/keep-alive/5s grace + `ClockSync` (`libs/protocol/discovery` `24/24` PASS) | `VERIFIED` (WP-3) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **RPC Switch & EventStream** | `ps_rpc::Rpc` (`ch=0`), bare Switch `EventMessage` (`ch=S`), `EventServer` `0x20C9` (`ch=E`) | Wire-identical 3-layer RPC/Switch/EventStream router (`libs/protocol/rpc` `12/12` + `daemons/server` `12/12` PASS) | `VERIFIED` (WP-4) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Hardware Video Encoding (H.264 / HEVC / 10b / AV1)** | `VideoToolboxEncoder` (Annex-B, 0 B-frames, closed IDR, P3/sRGB/BT.709) | Pluggable NVENC (`dlopen`) / VA-API (`libva-drm`) / Vulkan Video + permissive SW fallback (`libs/media/video` `26/26` PASS, live RTX 3060 + AMD VCN PASS) | `VERIFIED` (WP-5/10) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Video Packetization, Frame Ext & ABR** | `PICODynamicExtensionPacket` (7 TLVs), `0xBD 0x01` IDR, 52-key ABR + `"PUPB"` probe (`seq=1`) | Byte-compatible packetizer, 7 TLVs, closed-RAP (`!CRA 21`), AADT, 52-key ABR + `TCP_INFO` (`libs/media/video` `26/26` PASS) | `VERIFIED` (WP-5) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Virtual Audio Speaker & Mic** | In-process CoreAudio HAL (`'pses'`/`'pmes'`, lock-free 512 KiB ring, no SHM) | Userspace PipeWire `Audio/Sink` + `Audio/Source` + `.monitor` `"both"` mirror + RT repacketizer (`libs/media/audio` `23/23` PASS) | `VERIFIED` (WP-6) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Audio Wire Codec & Jitter Buffer** | Raw PCM-only `48k/2ch/S16LE` (`1,920 B`/10 ms, 0-B hdr), `[40..150] ms` JB + Hann/50Hz HPF | Wire-identical raw PCM + `micVolume 0..100 / 100.0f` + `[40..150] ms` JB + PLC + 3-layer crash restore (`libs/media/audio` `23/23` PASS) | `VERIFIED` (WP-6) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Desktop Capture, Virtual Displays, Input & Clipboard** | `ScreenCaptureKit` (7-slot `IOSurface=30002`), `CGVirtualDisplay` (max 3), `CGEvent`/keymaps | `44/44` C ABI, Portal `ScreenCast`+PipeWire DMA-BUF (`20002`)/X11, virtual displays, `144+119+10+JP/DE/UK` keymaps, `libei`/`uinput`/`XTest`, NVML/DRM (`libs/capture` `19/19` PASS) | `VERIFIED` (WP-7) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Daemon Lifecycle, CLI & Main-Process Orchestration** | LaunchAgent (`SMAppService`), `/tmp/ps_server_control_swan`, Nodeguard `.jsc` (`1,412` SFIs) | `openpico-server` (`12/12` + `MockPICOHeadset` E2E), `openpico-cli` (`7/7` + `doctor`), `openpico-connect` (`17/17`), `systemd --user` + CPack (`packaging/` PASS) | `VERIFIED` (WP-8) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **Desktop UI, Settings, Perf Panel & VR Overlay** | Electron 36 (`368 MB`) + React 18 + Semi-UI (`111` preload props, `zN` settings, 8 presets) | Native GTK3 + WebKitGTK-4.1 + AppIndicator3 shell (`apps/desktop_shell` `17/17`) + React 18 / MIT `@douyinfe/semi-ui` UI (`ui/` `18/18` Vitest, `976 KB` dist) | `VERIFIED` (WP-9/10) | `VERIFIED` | `PENDING_PHYSICAL_HMD` |
| **XR / SteamVR / OpenXR / MR Bridge** | Full `ps_rpc` schemas compiled in (`steamvr`, `openxr_runtime`, tracking, MR, passthrough) | Future phase: Monado / WiVRn / OpenXR integration | `VERIFIED` (WP-1/4) | `DEFERRED` | `DEFERRED` |

---

## 5. Phase 3 Architecture Decisions, Design Docs & Build Scaffold Tracker

| Deliverable | Owner | Status | Notes |
|---|---|---|---|
| [adr/0000-template.md](adr/0000-template.md) & [design/TEMPLATE.md](design/TEMPLATE.md) | `docs-architect` | `DONE` | Repo ADR & Design Doc templates |
| [design/0001-openpicoconnect-architecture.md](design/0001-openpicoconnect-architecture.md) | `sys-architect` | `DONE` (#65) | Master C++23 modular architecture, interfaces & 3-wave Phase 4 DAG |
| [adr/0001-tech-stack-and-oss-reuse.md](adr/0001-tech-stack-and-oss-reuse.md) | `sys-architect` | `DONE` (#65) | C++23 core + permissive OSS reuse & SPDX/license boundaries |
| [adr/0002-process-ipc-and-wire-compatibility.md](adr/0002-process-ipc-and-wire-compatibility.md) | `sys-architect` | `DONE` (#65) | Process boundaries, `/tmp/pico_connect_pipe`, wire framers & enum converters |
| [adr/0003-linux-video-audio-capture-input-backends.md](adr/0003-linux-video-audio-capture-input-backends.md) | `sys-architect` | `DONE` (#65) | NVENC/VA-API/Vulkan Video, PipeWire audio, XDG Portal/X11 capture & `libei`/`uinput` |
| [adr/0004-desktop-ui-shell-and-ipc-contract.md](adr/0004-desktop-ui-shell-and-ipc-contract.md) | `sys-architect` | `DONE` (#65) | Native GTK3 + WebKitGTK-4.1 + AppIndicator3 shell + React 18 / Semi-UI IPC bridge |
| [adr/0005-testing-conformance-lint-and-packaging.md](adr/0005-testing-conformance-lint-and-packaging.md) | `sys-architect` | `DONE` (#65) | Golden wire tests, Fake HMD harness, ASan/UBSan/TSan, lint & `.deb`/`.rpm`/AppImage |
| Repo Build / Proto / Lint Scaffold (`CMakeLists.txt`, `CMakePresets.json`, `proto/`, `tests/`, `scripts/lint.sh`) | `unpacker` | `DONE` (#62) | C++23 CMake/Ninja + 26-proto `openpico_proto` + 7/7 GTests PASS (`debug`/`release`/`asan-ubsan`) + `lint.sh` PASS |

---

## 6. Phase 4–5 Modular Linux Implementation & Conformance Tracker (`14/14 VERIFIED`)

| Wave | Module / Target | Owner | Independent Verifier | Status | Verified Test & Gate Metrics (`0` `-Werror` warnings, `lint.sh` PASS) |
|---|---|---|---|---|---|
| **Base** | `proto/` (`openpico_proto`) | `unpacker` | `re-verifier-core` | `VERIFIED` (#62) | `26` `.proto` (`0` diffs); **`7/7` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`) |
| **Wave 1** | `libs/common` (`openpico::common`) | `unpacker` | `re-verifier-core` | `VERIFIED` (#79) | **`19/19` GTests PASS** (`debug`, `release`, `asan-ubsan`); `138/138` errors, `4` `+1` enums, `10` extensions, idempotent `ToProto`, NaN guard |
| **Wave 1** | `libs/base` (`openpico::base`) | `zword-scout` | `re-verifier-core` | `VERIFIED` (#90, #140) | **`24/24` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan` + 10× stress); 0/1/4/5B framing, `PRC1`, 40B `TCP_INFO`, `30/30` USB `dlopen`, `SCM_RIGHTS` |
| **Wave 1** | `ui/` (React 18 + Semi-UI) | `re-frontend` | `re-verifier-app` | `VERIFIED` (#87) | **`18/18` Vitest PASS** (`0` stderr warnings) + `tsc` + `eslint` + `format:check` + **`976 KB` dist** (`index`/`offscreen`); **`111/111`** `window.apis`, **`45/45`** listeners, `325/325` CN/EN i18n, `0` copyleft deps |
| **Wave 1** | `packaging/` (`udev`/`systemd`/`.desktop`/CPack) | `sys-architect` | `re-verifier-app` | `VERIFIED` (#75) | **`30/30` udev rules** (`udevadm verify`), `systemd-analyze --user verify`, `desktop-file-validate`, scripts `--dry-run` + `CPack DEB;TGZ` PASS |
| **Wave 2A** | `libs/protocol/rpc` (`openpico::protocol_rpc`) | `re-rpc` | `re-verifier-core` | `VERIFIED` (#111) | **`12/12` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`); `0x10`/`0x2000`/`0x30`/`0x40`, `ChannelMultiplexer`, bare Switch (6 roles), `0x20C9` `EventStream` |
| **Wave 2A** | `libs/protocol/discovery` (`openpico::protocol_discovery`) | `re-discovery` | `re-verifier-core` | `VERIFIED` (#131) | **`24/24` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan` + 5× stress); UDP `61537`, `ManualServer`, Avahi, `"hmd_"<"xre_"`, `"PUPB"`, `ClockSync`, USB 5 s grace |
| **Wave 2A** | `libs/media/video` (`openpico::media_video`) | `re-video` | `re-verifier-core` | `VERIFIED` (#119) | **`26/26` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`); 60B `PicoDynamicPacket`, 7 TLVs, closed-RAP (`!CRA 21`), AADT, 52-key ABR, live RTX 3060 NVENC + AMD VA-API (60–100 Mbps) PASS |
| **Wave 2A** | `libs/media/audio` (`openpico::media_audio`) | `re-audio` | `re-verifier-core` | `VERIFIED` (#115, #158) | **`23/23` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`); lock-free `1,920 B` repacketizer, 0-B PCM wire, `micVolume 0..100 / 100.0f`, `[40..150] ms` JB + Hann/50Hz HPF, live PipeWire virtual sink/source PASS |
| **Wave 2A** | `libs/capture` (`openpico::capture_core` + `libopenpico_connect_core.so`) | `linux-platform-scout` | `re-verifier-app` | `VERIFIED` (#122) | **`19/19` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan` + 5× stress); `44/44` C ABI exports, `144+119+10+JP/DE/UK` keymaps, Portal/PipeWire/X11, `libei`/`uinput`/`XTest`, NVML/DRM |
| **Wave 2B** | `libs/client_sdk` (`openpico::client_sdk`) | `unpacker` | `re-verifier-core` | `VERIFIED` (#137) | **`17/17` GTests PASS** (`debug`, `release` 10× stress, `asan-ubsan`, `tsan`); LocalStream/TCP IPC, `PICOConnectExternal` `JsonToProto`/`ProtoToJson` (`0x01000100`), 9 binary fast paths |
| **Wave 3** | `apps/cli` (`openpico-cli`) | `sys-architect` | `re-verifier-app` | `VERIFIED` (#147, #160) | **`7/7` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`); live `doctor --json` (`10` checks, `0` stderr), `game.bitrateMbps`, `audio.micVolume` `0..100`, safe `logs export` |
| **Wave 3** | `apps/desktop_shell` (`openpico-connect`) | `re-mainproc` | `re-verifier-app` | `VERIFIED` (#150, #160) | **`17/17` GTests PASS** (`debug`, `release`, `asan-ubsan`, `tsan`); GTK3+WebKitGTK-4.1+AppIndicator3, `111/111` `window.apis`, `AllOutgoingJsonEventsPassClientSdkJsonToProto`, `game.bodyTracker`, `--smoke-test` PASS (`9.1M`) |
| **Wave 3 / P5** | `daemons/server` (`openpico-server`) + `tests/e2e` (`MockPICOHeadset`) | `re-rpc` | `re-verifier-core` | `VERIFIED` (#162) | **`12/12` GTests PASS** (`9` `server.*` + `3` `e2e.*`, `debug`/`release` 5×/`asan-ubsan` 3×/`tsan` 3× stress); full `MockPICOHeadset` Wi-Fi/USB/video/1,920B PCM/Switch E2E PASS (`8.5M`) |

> **Total Verified Automated Coverage:** **`225` tests** (`207` C++ GTests across `Debug`/`Release`/`ASan+UBSan`/`TSan` + `18` Vitest UI tests), `0` compiler warnings (`-Werror`), `0` sanitizer errors/leaks/data races, `0` copyleft dependencies in core/UI, and `scripts/lint.sh` PASS. Real physical PICO headset soak testing over live Wi-Fi/USB remains tracked as `PENDING_PHYSICAL_HMD`.

---

## 7. Milestone Changelog

- **2026-12-26 (Iteration 4 — Final Release Sync — All 14 Modules + Phase 5 Cross-Layer E2E 100% VERIFIED):** Completed Wave 2A (`protocol/rpc` `#111`, `media/audio` `#115/#158`, `media/video` `#119`, `capture` `#122`, `protocol/discovery` `#131`), Wave 2B (`client_sdk` `#137`, `libs/base` teardown hardening `#140`), Wave 3 (`apps/cli` `#147/#160`, `apps/desktop_shell` `#150/#160`, `daemons/server` + `MockPICOHeadset` E2E `#162`), and Phase 5 cross-layer wire alignment (`audio.micVolume` `0..100 / 100.0f` per `ps_server 0x10015c524..0x10015c530`, `game.bitrateMbps`, `game.bodyTracker`, recursive `ChangeConfigEvent` merge). Updated KB-07 (`07-audio-pipeline-and-pipewire.md`), logged `PIT-IMPL-05..11` in `docs/PITFALLS_AND_GOTCHAS.md`, synced `docs/ROADMAP.md` & `docs/PROGRESS.md`, and published production Quickstart in `README.md`.
- **2026-12-26 (Iteration 3 — Phase 4 Wave 1 100% VERIFIED & Wave 2A Launched):** All 4 Wave 1 slices independently verified (`packaging/` `#75`, `libs/common` `#79`, `ui/` `#87`, `libs/base` `#90`) with **66/66** automated tests passing (`7` proto + `19` common + `22` base across Debug/Release/ASan/TSan + `18` Vitest), `111/111` `window.apis` & `30/30` udev rules verified. Logged 6 real Wave 1 engineering pitfalls (`PIT-BUILD-09..10`, `PIT-IMPL-01..04`) in `docs/PITFALLS_AND_GOTCHAS.md`. Launched Phase 4 Wave 2A (`libs/protocol/{rpc,discovery}`, `libs/media/{video,audio}`, `libs/capture`, `#91–#95`).
- **2026-12-26 (Iteration 2 — Batch 2B-2 — Phase 2 & Phase 3 COMPLETE):** Ingested independently verified **WP-8** into KB-09 (`09-app-orchestration-and-ui-ipc.md`, App Cross-Layer Certified `#63`), bringing Phase 2 RE + SCA to **100% VERIFIED (10/10 WPs, 11/11 KB docs)**. Added Phase 3 host build pitfalls (`PIT-BUILD-07..08`) and WP-8 wire/config pitfalls (`PIT-WIRE-11`) to `docs/PITFALLS_AND_GOTCHAS.md`. Recorded Phase 3 completion: Architecture Design Doc `0001` & ADRs `0001..0005` (`#65`) + CMake/26-Proto/7-GTest/`lint.sh` scaffold (`#62`).
- **2026-12-26 (Iteration 2 — Batch 2B-1):** Ingested verified **WP-3** (KB-04), **WP-7** (KB-08), and **WP-10 SCA** (new KB-10 `10-sca-oss-bom.md`). Added OSS License Compliance Gate (§9) to `docs/CODING_STANDARDS_AND_LINT.md` and 5 verified pitfalls (`PIT-BUILD-06`, `PIT-WIRE-07..10`) to `docs/PITFALLS_AND_GOTCHAS.md`. Phase 2 Core RE (`WP-1`..`WP-6`) 100% cross-WP certified (#51); Phase 3 Architecture & Build Scaffold launched (#56, #57).
- **2026-12-26 (Iteration 2 — Batch 2A + WP-2):** Ingested 6 independently verified Phase 2 specs (`WP-1`, `WP-2`, `WP-4`, `WP-5`, `WP-6`, `WP-9`) and populated `docs/PITFALLS_AND_GOTCHAS.md` §4 (`PIT-WIRE-01..06`).
- **2026-12-26 (Iteration 1):** Completed Phase 1 recon & landed Docs/KB v1 foundation.
