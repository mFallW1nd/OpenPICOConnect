# OpenPICOConnect Engineering Roadmap

> **Baseline Target:** `PICO Connect v20.6.7.8` (macOS universal CN) -> Native Linux (Wayland-first + X11 fallback)
> **Live Status:** Tracked in [PROGRESS.md](PROGRESS.md) · **Coding Standards:** [CODING_STANDARDS_AND_LINT.md](CODING_STANDARDS_AND_LINT.md) · **Known Traps:** [PITFALLS_AND_GOTCHAS.md](PITFALLS_AND_GOTCHAS.md) · **RSI & Postmortem:** [RSI_LOG.md](RSI_LOG.md)

---

## 1. Phase Overview & Dependency DAG

```mermaid
flowchart LR
    P1["Phase 1: Recon & Environment Audit (DONE)"]
    P2A["Phase 2A: Core Protocol & Media RE WP-1..6 (DONE)"]
    P2B["Phase 2B: Capture, Main, UI & SCA WP-7..10 (DONE)"]
    V2["Phase 2 Gate: Independent Verification + KB 00..10 (DONE)"]
    P3["Phase 3: Architecture Design, ADRs 0001..0005 & Scaffold (DONE)"]
    P4A["Phase 4A: Proto, Common, Base, RPC & Discovery (DONE)"]
    P4B["Phase 4B: Video (NVENC/VA-API/Vulkan) & PipeWire Audio (DONE)"]
    P4C["Phase 4C: Capture, Virtual Display, Input & Client SDK (DONE)"]
    P4D["Phase 4D: Daemon, CLI, GTK3/WebKitGTK UI & Packaging (DONE)"]
    P5["Phase 5: Cross-Layer E2E & Packaging (DONE) / Physical HMD Soak (PENDING)"]

    P1 --> P2A
    P1 --> P2B
    P2A --> V2
    P2B --> V2
    V2 --> P3
    P3 --> P4A
    P4A --> P4B
    P4A --> P4C
    P4B --> P4D
    P4C --> P4D
    P4D --> P5
```

---

## 2. Phase Details & Exit Criteria (Quality Gates)

### Phase 1: Reconnaissance, Extraction & Host Audit — `DONE`
**Objective:** Establish verified ground truth for both the upstream macOS binary bundle and the target Linux development host.

- **Deliverables:**
  - Lossless, rootless extraction of `PICOConnect-v20.6.7.8-darwin-universal-CN.dmg` (APFS DMG, `app.asar` 34,899/34,899 SHA-256 verified, `PICOStreamingService.pkg` 80/80 verified, 18 pre-sliced thin Mach-O pairs).
  - Complete 48-binary catalog and 3-repository provenance (`pico_connect_pc_swan`, `streaming_service`, `desktop_capture`).
  - Verified `zword 0.2.3` RE workflow on universal Mach-O binaries.
  - Complete Linux host audit (dual-GPU RTX 3060 + AMD iGPU HW encode matrix, GNOME Wayland + PipeWire 1.6.2 + XDG portals, toolchains, installed dev headers, and gaps).
  - Repository engineering governance foundation (`README.md`, `ROADMAP.md`, `PROGRESS.md`, `CODING_STANDARDS_AND_LINT.md`, `PITFALLS_AND_GOTCHAS.md`, KB v1, ADR/Design templates).
- **Exit Gate (Passed):**
  - 0 extraction errors; 100% ASAR SHA-256 integrity pass.
  - All 9 non-overlapping RE work-packages scoped with exact target binaries and entry symbols.
  - Clean git repository (zero proprietary binaries or `.zword` stores committed).

---

### Phase 2: Byte-Accurate Reverse Engineering, SCA & Verification — `DONE`
**Objective:** Recover 100% byte-accurate, independently verified protocol, media, capture, UI, and OSS licensing contracts before writing implementation code.

- **Work-Packages (`10/10 VERIFIED`):**
  - **Core Protocol & Media Track (verified & cross-WP certified by `re-verifier-core`, `#51`):**
    - `WP-1`: Lossless Protobuf `FileDescriptorProto` recovery (`26` `.proto` files, `337` msgs, `0` diffs) + `libps_common` (`138` error codes) -> [kb/02-protobuf-and-wire-models.md](kb/02-protobuf-and-wire-models.md)
    - `WP-2`: `libps_base` transports (`TCP3`/`PRC1`, `UDP2`, `USB2` 30-entry allowlist direct bulk — no AOA, `LocalStream`/`Domain`, SHM) -> [kb/03-transport-and-usb-aoa.md](kb/03-transport-and-usb-aoa.md)
    - `WP-3`: `ps_service` discovery (`_picoxrss2._tcp` mDNS, UDP `61537`, `ManualServer`), `"hmd_"<"xre_"` pairing, USB 5 s grace, `ClockSync` -> [kb/04-discovery-pairing-clocksync.md](kb/04-discovery-pairing-clocksync.md)
    - `WP-4`: `ps_rpc` framing (`0x10`/`0x2000`/`0x30`/`0x40`), bare `Switch*` dispatch, `/tmp/pico_connect_pipe` IPC, `EventStream` (`0x20C9`) -> [kb/05-rpc-and-switch-protocol.md](kb/05-rpc-and-switch-protocol.md)
    - `WP-5`: `ps_engine` video pipeline, Dynamic/Extension packetizers (7 TLVs), strict closed-RAP, AADT, 52-key ABR & `"PUPB"` probe -> [kb/06-video-pipeline-and-abr.md](kb/06-video-pipeline-and-abr.md)
    - `WP-6`: Lock-free HAL 512 KiB ring, 0-B raw PCM wire (`48k/2ch/S16LE`, `1,920 B`), `[40..150] ms` JB + Hann/50Hz HPF PLC, PipeWire blueprint -> [kb/07-audio-pipeline-and-pipewire.md](kb/07-audio-pipeline-and-pipewire.md)
  - **Desktop Core, App & SCA Track (verified & cross-layer certified by `re-verifier-app`, `#63`, & Coordinator `#54`):**
    - `WP-7`: `libpico_connect_core` (`44` C ABI), capture handoff, virtual displays, `144+119+10+JP/DE/UK` keymaps, clipboard, `37` N-API exports -> [kb/08-capture-display-input-clipboard.md](kb/08-capture-display-input-clipboard.md)
    - `WP-8`: Unpacked Nodeguard V8 `.jsc` (`1,412` SFIs), `ps_service_launcher`/`permcli`, `/tmp/ps_server_control_swan`, `31` JSON events, wire transforms -> [kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md)
    - `WP-9`: Stripped renderer JS + `preload/index.js` (`111` `window.apis`, `45` listeners), `zN` settings, 8 presets, CN/EN i18n, visual tokens -> [kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md)
    - `WP-10`: Deep OSS SCA BOM (`5` core C++ libs, `740` npm pkgs, `0` GPL/LGPL copyleft dependencies) -> [kb/10-sca-oss-bom.md](kb/10-sca-oss-bom.md)
- **Exit Gate (Passed):**
  - All `26` `.proto` files compile cleanly via `protoc 29.3` with `0` descriptor diffs.
  - All `10/10` WPs independently verified; Core (`#51`) and App (`#63`) cross-layer audits PASS with `0` unresolved contradictions.
  - All `11` KB documents (`00`..`10`) verified with `VERIFIED_*` citations and zero remaining `PENDING` placeholders.

---

### Phase 3: System Architecture, ADRs & Build Scaffold — `DONE`
**Objective:** Lock down clean modular boundaries, permissive OSS dependency policy, testable interfaces, and build/lint/sanitizer presets before writing production code.

- **Accepted Architecture Artifacts (`docs/design/` & `docs/adr/`, `#65`):**
  - **Master Design Doc:** [design/0001-openpicoconnect-architecture.md](design/0001-openpicoconnect-architecture.md)
  - **ADR-0001:** [adr/0001-tech-stack-and-oss-reuse.md](adr/0001-tech-stack-and-oss-reuse.md) — C++23 core + permissive OSS reuse & SPDX/license boundaries
  - **ADR-0002:** [adr/0002-process-ipc-and-wire-compatibility.md](adr/0002-process-ipc-and-wire-compatibility.md) — Process boundaries, `/tmp/pico_connect_pipe`, wire framers & enum converters
  - **ADR-0003:** [adr/0003-linux-video-audio-capture-input-backends.md](adr/0003-linux-video-audio-capture-input-backends.md) — NVENC/VA-API/Vulkan Video, PipeWire virtual audio, XDG Portal/X11 capture & `libei`/`uinput`/`XTest`
  - **ADR-0004:** [adr/0004-desktop-ui-shell-and-ipc-contract.md](adr/0004-desktop-ui-shell-and-ipc-contract.md) — Native C++23 GTK3 + WebKitGTK-4.1 + AppIndicator3 shell + React 18 / MIT `@douyinfe/semi-ui` UI
  - **ADR-0005:** [adr/0005-testing-conformance-lint-and-packaging.md](adr/0005-testing-conformance-lint-and-packaging.md) — Golden wire tests, `MockPICOHeadset` harness, 4-preset sanitizers, lint & `.deb`/`.tar.gz` packaging
- **Build & Proto Scaffold (`#62`):** CMake/Ninja 4-preset scaffold (`debug`, `release`, `asan-ubsan`, `tsan`), `openpico_proto` (`26` `.proto`, `7/7` GTests PASS), and `scripts/lint.sh`.
- **Exit Gate (Passed):** All 5 P0 ADRs & Master Design Doc frozen; `openpico_proto` smoke tests and `scripts/lint.sh` pass across presets.

---

### Phase 4: Modular Linux Implementation — `DONE` (`14/14 Modules VERIFIED`)
**Objective:** Implement the Linux daemon, capture/input core, media pipelines, CLI, desktop UI shell, and system packaging in independently verified vertical slices.

- **Milestone 4A — Protocol, Transport, Discovery, RPC & Client SDK (`DONE`):**
  - `proto/` (`7/7`), `libs/common` (`19/19`), `libs/base` (`24/24`, `TCP3`/`PRC1`/`UDP2`/`USB2` `dlopen` 30-VID/PID/`LocalStream`/`Domain` `SCM_RIGHTS`), `libs/protocol/rpc` (`12/12`), `libs/protocol/discovery` (`24/24`), `libs/client_sdk` (`17/17`).
- **Milestone 4B — Video & Audio Pipelines (`DONE`):**
  - `libs/media/video` (`26/26`, live RTX 3060 NVENC + AMD VA-API 60–100 Mbps mid-stream IDR PASS, 7 TLVs, closed-RAP `!CRA 21`, AADT, 52-key ABR).
  - `libs/media/audio` (`23/23`, live PipeWire virtual speaker/mic smoke PASS, lock-free 10 ms repacketizer, 0-B PCM wire, `[40..150] ms` JB + Hann/50Hz HPF, 3-layer crash restore).
- **Milestone 4C — Desktop Capture, Virtual Displays, Input & Clipboard (`DONE`):**
  - `libs/capture` (`19/19`, `44/44` C ABI exports in `libopenpico_connect_core.so`, Portal `ScreenCast` + PipeWire DMA-BUF `20002` / X11, virtual displays, `144+119+10+JP/DE/UK` keymaps, `libei`/`uinput`/`XTest`, NVML/DRM GPU monitor).
- **Milestone 4D — Daemon, CLI, Desktop UI Shell & Packaging (`DONE`):**
  - `daemons/server` (`openpico-server`) + `tests/e2e` (`12/12`), `apps/cli` (`openpico-cli` `7/7` + `doctor`), `apps/desktop_shell` (`openpico-connect` `17/17` GTK3+WebKitGTK-4.1+AppIndicator3), `ui/` (`18/18` Vitest, `976 KB` dist, `111/111` `window.apis`), `packaging/` (`30/30` udev rules, `systemd --user`, `.desktop`, SVG icon, CPack `DEB;TGZ`).
- **Exit Gate (Passed):** All **14/14 modules** verified across `debug`, `release`, `asan-ubsan`, and `tsan` (`225` total automated tests, `0` `-Werror` warnings, `0` sanitizer/TSan errors, `scripts/lint.sh` PASS).

---

### Phase 5: Conformance Testing, Packaging & Hardware Interop — `VERIFIED` *(Software/E2E/Packaging)* · `PENDING_PHYSICAL_HMD`
**Objective:** Align cross-layer wire contracts end-to-end, validate full multi-process streaming & packaging, and run physical PICO VR hardware soak testing.

- **Completed Software Conformance & Packaging Gates (`DONE`):**
  - Cross-layer wire parity fixes (`audio.micVolume` `0..100 / 100.0f` matching `ps_server 0x10015c524..0x10015c530`, `game.bitrateMbps`, `game.bodyTracker`, recursive `ChangeConfigEvent` merge, `AllOutgoingJsonEventsPassClientSdkJsonToProto`).
  - Full `MockPICOHeadset` E2E conformance suite (`12/12` `server.*` + `e2e.*`, 3×–5× stress loops across `debug`/`release`/`asan-ubsan`/`tsan`, bit-exact 1,920 B PCM & Switch/video loopback).
  - Live 3-process smoke (`openpico-server` <-> `openpico-cli` <-> `openpico-connect --smoke-test`), `udev` (`30/30`), `systemd --user`, `.desktop`, and CPack `.deb`/`.tar.gz` packaging verified.
- **Remaining Hardware Interop Gate (`PENDING_PHYSICAL_HMD`):**
  - Physical PICO headset soak testing over live Wi-Fi & USB (`PICO 4` / `PICO 4 Ultra` / `Neo 3` / `Space Pro`): real HMD discovery, pairing, USB2 hotplug/5 s grace recovery, H.264/HEVC/HEVC-10/AV1 streaming, ABR stress, multi-monitor + virtual displays, bidirectional audio (<1 frame A/V drift over 60 min), input & clipboard across Mutter/KWin/wlroots/X11.

---

## 3. Technical Risk Register

| ID | Risk | Severity | Likelihood | Mitigation Strategy |
|---|---|---|---|---|
| **R-01** | **Wayland Portal Capture vs X11 Parity:** Wayland requires user-approved `ScreenCast` portal tokens, restricts arbitrary window positioning/privacy screens, and varies across Mutter/KWin/wlroots. | High | High | Use `xdg-desktop-portal` `ScreenCast` v4+ `persist_mode=2` restore tokens for zero-prompt reconnects; detect compositor capabilities cleanly; provide X11 `XShm`/`XDamage`/`XRandR` backend for X11 sessions. |
| **R-02** | **Dual-GPU / Multi-Vendor HW Encode Parity:** Primary compositor GPU (e.g., NVIDIA RTX 3060) may lack VA-API while secondary iGPU (AMD) supports VA-API; Ampere lacks AV1 encode; DMA-BUF cross-GPU import triggers costly copies. | High | High | Probe encoder capabilities per DRM render node at runtime; never hardcode `/dev/dri/renderD128` for VA-API; prioritize NVENC / Vulkan Video on NVIDIA and VA-API / Vulkan Video on AMD/Intel matching the compositor GPU; support deterministic SW fallback. |
| **R-03** | **Virtual Display Creation on Linux:** macOS `CGVirtualDisplay` creates arbitrary virtual monitors on demand; Linux Wayland compositors lack a single universal virtual-output API (Mutter headless/ScreenCast virtual monitors vs KWin vs X11 dummy/xrandr). | High | Medium | Prefer `ScreenCast` `CreateSession` virtual monitor source (`source_type=VIRTUAL` where supported by Mutter/KWin), fall back to kernel `vkms`/EDID virtual outputs or X11 virtual outputs, and degrade gracefully with clear UI capability flags. |
| **R-04** | **PipeWire Virtual Audio Latency & Clock Drift:** Virtual sink/source quantum mismatch or improper sample-rate adaptation causes audio crackles, A/V desync, or orphaned default audio device after crash. | Medium | Medium | Native `libpipewire-0.3` nodes matching verified PICO sample rate/channels; adaptive resampling (`libsamplerate`/PipeWire SPA); atomic cleanup handler + systemd `ExecStopPost` to restore prior default sink/source. |
| **R-05** | **USB AOA Permissions & Kernel Driver Conflicts:** Linux requires `udev` rules for unprivileged `libusb` access to PICO/Google AOA VID:PIDs, and `adb` daemon (`adbd`) may contend for USB interfaces during AOA switch. | High | High | Ship verified `udev` rules (`TAG+="uaccess"`, `GROUP="plugdev"`) covering pre-AOA and AOA PIDs (`0x18D1:0x2D00..0x2D05` + PICO VIDs once verified in WP-2); implement explicit interface claim/kernel-driver detach and clean coexistence/fallback with `adb`. |
| **R-06** | **Input Injection Security & Keycode Drift:** Wayland blocks legacy XTest; `/dev/uinput` lacks display-relative cursor mapping on multi-monitor Wayland; macOS virtual keycodes differ from Linux evdev/XKB keycodes. | Medium | High | Primary path: `xdg-desktop-portal` `RemoteDesktop` + `libei-1.0` (supports absolute/relative pointer + XKB keysyms); fallback: `/dev/uinput` + `XTest`; maintain explicit, unit-tested bidirectional keycode translation tables derived from WP-7. |
| **R-07** | **Upstream Protocol Drift Across PICO Firmware (`v20.7.x+`):** ByteDance/PICO frequently bumps RPC fields, packet versions, or handshake checks between app and HMD OS releases. | High | High | Rely on structured Protobuf wire compatibility + explicit protocol version negotiation; run the **Reusable Upgrade Playbook (§4)** on every new DMG to diff `.proto` descriptors and `zword` symbol/function deltas automatically. |
| **R-08** | **No Physical HMD Attached During Early CI/Dev:** Hardware-only regressions cannot be caught on headless dev boxes. | Medium | High | Enforce strict hardware-abstraction interfaces; build a golden wire-capture fixture suite + synthetic mock PICO HMD loopback harness; mark hardware-dependent KB specs `NEEDS_HARDWARE_TEST` until Phase 5 sign-off. |

---

## 4. Reusable Upgrade Playbook (Tracking Upstream DMG `v20.7.x+`)

Whenever PICO releases a newer macOS DMG (e.g., `PICOConnect-v20.7.x-darwin-universal-*.dmg`), execute this repeatable 6-step diff pipeline in an isolated `$SCRATCH_DIR` **outside** the git repository.

> Detailed command syntax and `zword` recipes live in [kb/00-re-methodology-and-zword.md](kb/00-re-methodology-and-zword.md).

### Step 1: Extract & Verify New DMG Cleanly
```bash
export NEW_VER="20.7.0.0"
export SCRATCH_DIR="/tmp/pico_re_${NEW_VER}"
mkdir -p -m 0700 "$SCRATCH_DIR"/{extracted_dmg,zword_store,protos_new,diff_report}

# 1. Extract outer APFS DMG (rootless)
7z x -y -snl -o"$SCRATCH_DIR/extracted_dmg" "/path/to/PICOConnect-v${NEW_VER}-darwin-universal.dmg"

# 2. Unpack app.asar + verify 100% SHA-256 integrity
# 3. Unpack PICOStreamingService.pkg (7z XAR -> gzip -dc | cpio -idmu --no-absolute-filenames)
# 4. Compare publish_info.json commits across all 3 upstream repos (pico_connect_pc_swan, streaming_service, desktop_capture)
```

### Step 2: Diff Binary Inventory & Mach-O Build Metadata
- Compare the new `publish_info.json` versions/commits and Mach-O `LC_UUID` / symbol tables against the previous baseline documented in [kb/01-system-topology-and-linux-map.md](kb/01-system-topology-and-linux-map.md).
- Flag any newly added/removed frameworks, dylibs, HAL drivers, or N-API addons.
- Check whether `ps_server`, `libps_pico_connect_external_sdk.dylib`, `libps_base.dylib`, `libps_common.dylib`, and `libpico_connect_core.dylib` remain unstripped.

### Step 3: Automated Protobuf `FileDescriptorProto` Extraction & Diff
- Re-run the `descriptor_table_*` extractor on the new `ps_server` and `libps_pico_connect_external_sdk.dylib` arm64 slices into `$SCRATCH_DIR/protos_new/`.
- Compile with `protoc --descriptor_set_out=...` and run `diff -ru` (or `buf breaking`) against the repo's verified `.proto` baseline:
  - Identify new `.proto` files, added/deprecated RPC methods, changed field numbers/types/enums, and new `BroadcastMessage` fields.

### Step 4: Targeted `zword` Symbol & Decompilation Diff
- Import changed Mach-O binaries into a fresh version-matched `$SCRATCH_DIR/zword_store` (`zword prepare <bin> --image arm64 --wait --store "$ZSTORE"`).
- Diff exported/defined symbol lists (`zword symbols --view all`) for:
  - `libps_base.dylib` (`Transport*Tcp3`, `Udp2`, `Usb2`, `UsbHostAsync`, `SharedSingleBufferImpl`)
  - `ps_server` (`ServiceDetectorImpl`, `BroadcastServer`, `Switch*`, `ClockSynchronization*`, `VideoSender*`, `AbrController`, `Audio*`)
  - `libpico_connect_core.dylib` + `addon_arm64.node` (`ConnSDK_*`, `CaptureWorker`, input/keycode tables)
- Decompile only added/modified functions (`zword decompile "$BID" <sym> --text --store "$ZSTORE"`) to verify magic bytes, header sizes, ports, USB VID/PID tables, and state-machine deltas.

### Step 5: Frontend & Main-Process Diff
- Re-run the `darwin*.node` / `Common.Build-*.node` unpacker to diff Electron main-process orchestration and `ConnSDK_*` call sequences.
- Diff `_unpacked_asar/preload/index.js` and base64-stripped `pages/{app,offscreen}/*.js` to detect new IPC channels, settings keys, codec options, or preset limits.

### Step 6: Update Knowledge Base, ADRs & Conformance Tests
1. Record all verified deltas in `docs/kb/01`..`10` with the updated baseline version tag and `VERIFIED_*` citations.
2. Add any new breaking behaviors or quirks to [PITFALLS_AND_GOTCHAS.md](PITFALLS_AND_GOTCHAS.md) and update [RSI_LOG.md](RSI_LOG.md) if a new real-hardware regression occurred.
3. Add golden wire test vectors for the new protocol version, re-run all **6 Permanent Release Quality Gates (§5)**, and update [PROGRESS.md](PROGRESS.md) parity status.

---

## 5. Permanent Release & Upgrade Quality Gates (Enforced on Every Iteration & `v20.7.x+` Upgrade)

Every release candidate, RSI cycle, and upstream PICO firmware migration MUST pass all 6 structural gates codified in [CODING_STANDARDS_AND_LINT.md](CODING_STANDARDS_AND_LINT.md) §10 and [RSI_LOG.md](RSI_LOG.md):

1. **Zero Silent Production Stubs (`QG-1`):** Every unimplemented backend or unsupported pixel/transport format returns a typed error and logs a loud `WARN`/`ERROR` — zero silent `return;`/`return false;` or fake gray frames.
2. **Binary-Oracle & Real-Decoder Conformance (`QG-2`):** Every protocol state transition in `MockPICOHeadset` enforces exact `zword`-verified `ps_server`/HMD ordering (`ResetConnectPermissionEvent(0x100003fd)`, `SetStreamingSessionParamRequest`-before-response, `kDynamic(3)`), and live GPU encoder tests verify mid-stream IDRs (`frame >= 2`) decoded back to RGB pixels via **`ffmpeg`**.
3. **Single-Source Shared Contracts (`QG-3`):** Desktop resolution clamping, FPS/unit normalizers, 64-bit `display_id` formatting, and `DesktopFrameIpc` live once in `libs/common` — zero duplicated wire/unit helpers across processes.
4. **Mandatory Pipeline Observability (`QG-4`):** Live `INFO`/`WARN` telemetry covers stream negotiation, active GPU backend/dimensions/fps, `SoftwareFallbackEncoder` warnings, first-frame ingress/TX confirmation, and rate-limited drop counters.
5. **Real Cross-Process & OS-Reality Gate (`QG-5`):** Real multi-process `openpico-server` <-> `openpico-connect`/`openpico-cli` E2E over Unix sockets + `frames.sock` `memfd`, live `openpico-cli doctor` GPU encode-decode & VPN-route checks, 4-preset C++ sanitizers, UI tests, CPack `.deb`/`.tar.gz`, and `scripts/lint.sh` all pass via `scripts/ci.sh`.
6. **Visual Screenshot & Anti-Slop UI Gate (`QG-6`):** Every UI or window-chrome change captures and visually inspects `990×600@2x` Headless Chrome screenshots across all primary views (light & dark), enforces `0` raw `<select>`/`<input type="range">` controls via clean-room primitives, and verifies `hasCustomTitlebar` single-titlebar negotiation & calm borderless pearl tonal design.
