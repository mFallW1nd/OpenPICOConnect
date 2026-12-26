# OpenPICOConnect Recursive Self-Improvement (RSI) Log & Blameless Postmortem

> **Purpose:** Permanent institutional record of why real-hardware defects escaped automated testing, the structural engineering gates enacted to prevent recurrence, and measurable KPI improvements across every RSI cycle.
> **Related Governance:** [CODING_STANDARDS_AND_LINT.md](CODING_STANDARDS_AND_LINT.md) · [ROADMAP.md](ROADMAP.md) · [PITFALLS_AND_GOTCHAS.md](PITFALLS_AND_GOTCHAS.md) · [PROGRESS.md](PROGRESS.md)

---

## 1. Blameless Postmortem: Why 207 Green Tests Still Failed on Real Hardware (`v0.1.0` -> `v0.1.1`)

### 1.1 Incident Timeline & Impact
At `v0.1.0` (`602caf8`), OpenPICOConnect passed **`207/207` C++ GTests across 4 build presets** (`Debug`, `Release`, `ASan+UBSan`, `TSan`), `18/18` Vitest UI tests, a live 3-process smoke test, and clean CPack `.deb`/`.tar.gz` verification. Yet the very first live Wi-Fi session against a real physical **PICO headset (`hmd_q4W63LI9` / `PB3210MGLC070181B` / `swan` v`2.5.6.7`)** on Ubuntu 26.04 GNOME Wayland (`DP-6 3840x2160`, RTX 3060 + AMD iGPU, `FlClash` TUN VPN) exposed three consecutive end-to-end failures:

1. **Failure 1 — Invisible PC on Real HMD (`PIT-IMPL-12`):** TCP3, KeepAlive (`3001`), ClockSync (`3002`), and Switch channel allocation all succeeded, yet the PC never appeared in the headset's "Available Computers" list and zero UDP `61537` PC broadcasts reached `wlp7s0`.
2. **Failure 2 — Permanent Black Screen After Connect (`PIT-IMPL-13`):** Once pairing succeeded, the HMD entered desktop streaming and stayed permanently black — zero real frames reached the encoder, NVENC silently emitted P-frames instead of mid-stream IDRs, and desktop wire negotiation used VR packet types and inverted RPC order.
3. **Failure 3 — `target=5400x3037@90005fps` Capture/Encoder Rejection:** After Wayland capture and zero-copy `DesktopFrameIpc` came online, the headset echoed `90000` (from our own `refresh_rate_khz = fps * 1000` miscalculation) + `+5` capture headroom -> `90005fps` and requested an upscaled odd-height `5400x3037` surface exceeding hardware encoder limits, while hidden behind quiet `DEBUG` logs.

### 1.2 The Four Systemic Root Causes

This was **not** bad luck or isolated typos — four structural engineering blind spots systematically allowed green unit tests to mask broken real-world behavior:

#### Root Cause 1: Mock-Illusion Blind Spots
- **What escaped:**
  - `SyntheticTestCapture` passed every capture unit test while real Wayland `PortalPipeWireCapture::OpenPortalStream()` unconditionally returned `false` right after `CreateSession`.
  - In-process mock bridges (`LoopbackServiceBridge`) passed frames in memory while real cross-process boundaries dropped CPU BGRA pixels and process-local DMA-BUF FDs at `ICoreServiceBridge`, and `openpico-server` treated `SubmitVideoFramesEvent` as a silent `return;` no-op.
  - Our self-authored `MockPICOHeadset` E2E harness mirrored our **own** implementation assumptions rather than strict binary-verified PICO firmware expectations — so it happily accepted missing `ResetConnectPermissionEvent(0x100003fd)` after Switch channel prep, `StartDisplayStreamingResponse` sent *before* `SetStreamingSessionParamRequest`, `render_width/height = 0`, VR `PackageType::kDynamicExtension (4)` instead of desktop `kDynamic (3)`, and non-empty `event_type = "Result"`.
- **Why tests missed it:** Mocks tested *internal self-consistency* instead of *external reality* (upstream `ps_server`/HMD binary contracts + real Linux OS IPC/portal boundaries).
- **Structural fix:** Enact **Gate 1 (Zero Silent Production Stubs)**, **Gate 2 (Binary-Oracle & Real-Decoder Verification)**, and **Gate 5 (Real Cross-Process + OS-Reality Testing)**.

#### Root Cause 2: Unverified External ABI & Hardware Assumptions
- **What escaped:**
  - Hand-written `NV_ENC_PIC_FLAGS` shifted `NV_ENC_PIC_FLAG_FORCEIDR` to `0x04` and `OUTPUT_SPSPPS` to `0x20` instead of the real NVIDIA ABI `0x02` (`1<<1`) and `0x04` (`1<<2`). Live NVENC tests only verified frame `0` (which NVENC always forces as an IDR automatically!) and never tested mid-stream `frame >= 2` forced IDR (`0xBD 0x01`) or decoded the Annex-B bitstream back to RGB pixels with `ffmpeg`.
  - `NvencEncoder` silently encoded solid gray on unsupported `kDmaBufFd` surfaces instead of returning `kNotSupported`.
  - Both `NvencEncoder` and `VaapiEncoder` rejected active `1280×720`/`1920×1080` frames fed into 64-px aligned `1280×768`/`1920×1088` surfaces rather than uploading top-left active pixels with black padding.
  - Misleading upstream protobuf field name `DisplayInfo.refresh_rate_khz` was assumed to mean millihertz (`fps * 1000`), whereas `mod_91524_all.asm.txt:22142-22143` writes `obj.refreshRate` directly in **Hz** — causing the real PICO 4 Ultra to echo `90000` back into `StartDisplayStreamingRequest.frame_rate`.
- **Why tests missed it:** External C ABIs and wire units were checked against intuition or only on trivial frame-0 / synthetic cases, never end-to-end through an independent real decoder (`ffmpeg`) or binary-derived golden assertions.
- **Structural fix:** Enact **Gate 2 (Strict Binary-Oracle & Real-Decoder Verification)**: every hand-written external ABI and encoder path must be proven with mid-stream IDR tests + independent `ffmpeg` pixel decode verifying actual non-black RGB fidelity.

#### Root Cause 3: Fragmented Cross-Module Contracts
- **What escaped:**
  - Independent modules evolved conflicting units, keys, and ID widths for the exact same wire entity:
    - **FPS & resolution:** `90000 mHz` vs `90 Hz`, `5400×3037` odd upscaled dimensions vs `<= 3840×2160` NVENC/VA-API caps (with clamping logic duplicated independently in `apps/desktop_shell` and `daemons/server`).
    - **Audio gain:** `audio.micVolume` sent as `0..100` by `apps/desktop_shell` vs `0.0..1.0` expected by `libs/media/audio` and sent by `apps/cli` (upstream `ps_server 0x10015c524` divides `0..100` by `100.0f`).
    - **Display IDs:** 16-bit truncated `ExtractRawDisplayId` in `CoreHandler` vs full 64-bit `CaptureObject.id` in `DesktopOrchestrator` and `StreamingServiceDaemon`.
    - **JSON keys:** `game.bitrate` vs `game.bitrateMbps`, top-level vs `game.bodyTracker`, partial `ChangeConfigEvent` overwriting `connect.{verification,token}`.
    - **OS networking & IPC:** `255.255.255.255:61537` black-holed by Linux `FlClash` TUN policy routing (`lookup 2022`); transient 2nd `PICOConnectExternal` client evicting the live GUI instead of returning `kClientExisted`.
- **Why tests missed it:** Each module was unit-tested in isolation with its own local fixture JSON/helpers rather than sharing a single canonical contract header and testing across real process boundaries.
- **Structural fix:** Enact **Gate 3 (Single-Source Shared Contracts in `libs/common`)** and **Gate 5 (Real Cross-Process + OS-Reality Testing)**.

#### Root Cause 4: Silent Failure & Low Runtime Observability
- **What escaped:**
  - Falling back from hardware NVENC/VA-API to stub `SoftwareFallbackEncoder` happened without a loud `WARN`.
  - `StartDisplayStreamingRequest`/`Response`, active encoder backend/resolution/fps, `DesktopFrameIpc` frame ingress, first encoded `Video TX` packets, and `SubmitVideoFrame`/TX failures were either unlogged or buried at `DEBUG`, making live triage require attaching `tcpdump` and `strace` just to learn whether frame `0` was ever encoded.
- **Why tests missed it:** Passing unit tests assert happy-path return values and rarely check whether degraded fallbacks emit visible operational diagnostics.
- **Structural fix:** Enact **Gate 4 (Mandatory Pipeline Observability)** across daemon, capture, encoder, and CLI `doctor`.

---

## 2. The 6 Permanent Engineering Quality Gates (Codified in RSI-1 + UI Overhaul)

All six gates are now mandatory release & PR requirements codified in [CODING_STANDARDS_AND_LINT.md](CODING_STANDARDS_AND_LINT.md) §10 and [ROADMAP.md](ROADMAP.md) §5:

| # | Gate Name | Core Rule | Automated / Review Enforcement |
|---|---|---|---|
| **QG-1** | **Zero Silent Production Stubs** | No production backend or wire handler may silently `return;`, `return false;`, or emit fake gray/black frames. Unimplemented paths MUST return `kNotSupported` + emit a loud `WARN`/`ERROR`. | `scripts/lint.sh` + PR audit + dead `stub.cc` elimination |
| **QG-2** | **Strict Binary-Oracle & Real-Decoder Verification** | Every wire sequence & external ABI (`NVENC`, `VA-API`, `libusb`, `PipeWire`, `Portal`) must cite verified binary addresses/SDK headers, test mid-stream state transitions (`frame >= 2` forced IDR), and decode encoded output via independent **`ffmpeg`** asserting real non-black RGB pixel fidelity. | `openpico_media_video_test` (`ffmpeg` pixel decode) + strict `MockPICOHeadset` protocol state machine |
| **QG-3** | **Single-Source Shared Contracts in `libs/common`** | Wire units (`Hz` vs `mHz`, `micVolume 0..100`, 64-bit `display_id`), desktop resolution clamping, frame IPC PODs, and JSON event schemas live **once** in `libs/common` — zero duplicate clamping/serialization copies across `apps/` and `daemons/`. | Header ownership rule + `AllOutgoingJsonEventsPassClientSdkJsonToProto` |
| **QG-4** | **Mandatory Pipeline Observability** | Every streaming lifecycle milestone (`Start/Change/StopDisplayStreaming`, active HW encoder backend/device/dims/fps, fallback to SW, first N `DesktopFrameIpc` frames & `Video TX` packets, rate-limited drop/error counters, real encode latency ms) MUST log at `INFO`/`WARN` and surface in Perf Panel / `openpico-cli doctor`. | Runtime log + metrics checklist in PR review & live smoke |
| **QG-5** | **Real Cross-Process & OS-Reality Testing** | At least one automated E2E test must spawn real `openpico-server` + real `openpico-connect`/client over real Unix sockets (`/tmp/pico_connect_pipe` + `frames.sock` `memfd`/`SCM_RIGHTS`), and `openpico-cli doctor` must verify live HW encode-decode health & active TUN/VPN broadcast routing. | Real 2-process E2E test + `openpico-cli doctor` + `scripts/ci.sh` |
| **QG-6** | **Visual Screenshot & Anti-Slop UI Gate** | Every UI or window-chrome change MUST capture and visually inspect `990×600@2x` Headless Chrome screenshots across all primary views (light & dark), enforce `0` raw `<select>`/`<input type="range">` controls, guarantee single-titlebar `hasCustomTitlebar` negotiation, and uphold authentic borderless pearl tonal elevation & calm consumer microcopy. | `pnpm test` DOM assertions + `990×600@2x` Headless Chrome screenshot audit (`#283`) |

---

## 3. RSI Iteration 1 + UI Visual Overhaul: Verified Before vs After KPI Table (`#253`–`#283`)

| KPI / Capability | `v0.1.0` Baseline (Pre-Live-HMD) | RSI-1 / Visual Target | Verified Post-RSI-1 + Overhaul Outcome | Verification Evidence |
|---|---|---|---|---|
| **RTX 3060 4K HEVC `3840×2160→2176` Encode** | `34 ms` live (`21.86 ms` bench, 46 fps) | `< 11.11 ms` (90 fps budget) | **`7.69 ms` p50 (130 FPS, 2.8×–4.4× faster)** — `P1` + CUDA `ARGB` GPU CSC | `#265` live RTX 3060 `-O3` bench |
| **RTX 3060 4K H.264 / HEVC 10-bit / 1080p** | H.264 4K `18.98 ms`; HEVC 10b **SIGSEGV**; 1080p `5.53 ms` | Zero crashes; `< 3 ms` 1080p; `>= 90 fps` 4K | **H.264 4K `8.36 ms` (120 FPS)** · **HEVC 10b 4K `7.81 ms` (128 FPS, crash fixed)** · **1080p `2.20 ms` (455 FPS)** | `#265` (`kBufFmtYuv42010Bit` ABI fix + CUDA `ARGB`) |
| **Open Forensic Audit Findings (P0 / P1)** | `11 P0 / 16 P1` (`RSI_AUDIT_{CORE,APP}.md`) | `0 P0 / 0 P1` | **`0 P0 / 0 P1`** across **BOTH** Core (`#267`) and App/Capture/UI/Packaging (`#273`) | `re-verifier-core` `#267` · `re-verifier-app` `#273` |
| **Real `/usr/bin/ffmpeg` Pixel-Decoded Video Tests** | `0` tests (header/frame-0 only) | `>= 2` automated gates + CLI probe | **2 GTest suites** (multi-codec RTX 3060 NVENC + AMD VA-API 4-quadrant RGB unit `#265` + real 2-process `openpico-server` → `DesktopFrameIpc` → `MockPICOHeadset` → `ffmpeg` E2E `#262`) + **`openpico-cli doctor --deep`** (`0.76 ms/frame` RTX 3060 forced-IDR decode `#258`) | `#258`, `#262`, `#265`, `#267` |
| **Wayland Input, Cursor & PICO Smart Type** | XWayland `XTest` hijack; invisible cursor; unwired `ToggleVirtualKeyboardEvent`; clipboard stub | Native Wayland input + visible cursor + Smart Type + real clipboard | **Dual `/dev/uinput` keyboard + `EV_ABS`-only pointer live-verified on GNOME 49 Wayland** + visible cursor (`cursor_mode=2` + `SPA_META_Cursor` compositing) + `ToggleVirtualKeyboardEvent` wired + real `wl-paste`/`wl-copy` clipboard | `#259`, `#268`, `#273` |
| **PipeWire Bidirectional Audio** | `both` mode stale default sink; dangling `pico_virtual_*` defaults; RT network I/O; `vol^2` gain bug | Zero RT I/O; clean default restore; single-stage gain; real loopback test | **All fixed** (`ResolveEffectiveDefaultDevice`, non-RT SPSC dispatch thread, tmpfs-reboot orphan recovery, single-stage mic gain) + **live PipeWire 440/880 Hz bidirectional tone loopback PASS** | `#255`, `#262`, `#267` |
| **IPC, SHM & Security Hardening** | Unsealed `memfd` (`SIGBUS` risk); 3-slot SHM tearing; `bind`/`chmod` TOCTOU; unguarded `unlink` | Seal-verified tear-proof SHM + TOCTOU-free UID-verified Unix sockets | **`F_SEAL_SHRINK\|GROW\|SEAL`, 4-slot lock-free `std::atomic_ref` SHM, `mprotect(PROT_READ)`, `S_ISSOCK`, pre-bind `fchmod(0600)`, `SO_PEERCRED`** | `#254`, `#257`, `#267` |
| **UI Anti-Slop Visual Parity, CSS & Window Chrome** | Double GTK+Web titlebar; `602 KiB` Semi-UI CSS; raw `<select>`/`<input type="range">`; SaaS borders/shadows; badge spam; jargon copy | Frameless `990×600` single titlebar; `< 35 KiB` CSS; 0 raw form controls; authentic borderless pearl tonal UI | **Removed `@douyinfe/semi-ui` & `@douyinfe/semi-icons` (`-153` pkgs); CSS `602 KiB → 34.86 KiB` (`7.31 KiB` gzip, `-94%`)**; 4 custom primitives (`PicoSwitch`/`Dropdown`/`Slider`/`Modal`), `0` raw `<select>`/`range`; frameless `990×600` `gtk_window_set_decorated(FALSE)` + `hasCustomTitlebar` + `gtk_window_begin_move_drag` + `#eceef1`/`#101319` paint; **11 `990×600@2x` Headless Chrome screenshots verified** | `#279`, `#282`, `#283` |
| **CLI, GUI, Packaging & CI Automation** | `openpico-cli status` false `OFFLINE`; GTK `TrayIcon::Dispose()` UAF; no `/dev/uinput` rule; manual CI | Non-intrusive status; 0 GTK UAFs; VPN check; `/dev/uinput` rule; `scripts/ci.sh` | **ControlShim `online: true` (`0` stderr); 0 GTK warnings on `SIGTERM`; `FlClash` VPN route hijack detection; `/dev/uinput` udev rule; `scripts/ci.sh --quick/--full` + upgraded `scripts/lint.sh`** | `#254`, `#258`, `#260`, `#267`, `#273` |
| **Single-Source Shared Contracts & Stub Hygiene** | Duplicate clampers across processes; silent `SoftwareFallbackEncoder` default; dead stubs | Single `libs/common` contract; `allow_software_fallback = false` in prod; `0` silent stubs | **`libs/common/include/openpico/common/desktop_stream_params.h`** shared by `daemons/server` & `apps/desktop_shell`; `allow_software_fallback=false` in prod (`ERROR` on HW fail); `scripts/lint.sh` **5 passed, 0 failed** | `#257`, `#260`, `#262`, `#267` |
| **Automated Test Coverage (14 Modules)** | `225` (`207` C++ + `18` UI) | `>= 250` (`0` warnings/leaks/races) | **`283` verified tests** (**`263`** C++ GTests + **`20`** Vitest UI tests, `+58` tests) | `#253`–`#283` |

---

## 4. Recursive Self-Improvement Iteration Ledger

| Iteration | Date | Trigger | Key Outcomes | Status |
|---|---|---|---|---|
| **Iter 0 (`v0.1.0`)** | 2026-12-26 | Initial clean-room Linux build from verified `v20.6.7.8` RE | `10/10` WPs verified, `14/14` modules built, `207/207` C++ × 4 presets + `18/18` UI + `8.4 MB` `.deb` installed (`602caf8`) | `DONE` |
| **Iter 0.5 (`v0.1.1` Live-HMD Triage)** | 2026-12-26 | First real physical PICO headset (`hmd_q4W63LI9` / `swan` v`2.5.6.7`) Wi-Fi run | Fixed discovery trigger (`0x100003fd`), `FlClash` TUN directed broadcasts, `kClientExisted` IPC guard (`PIT-IMPL-12`), NVENC `0x02`/`0x04` ABI + 64-px pad, desktop `kDynamic (3)` + RPC order, GNOME ScreenCast v5 + `DesktopFrameIpc` (`PIT-IMPL-13`), and `5400x3037@90005fps` clamping (`#222/#228`) | `DONE` |
| **Iter 1 (RSI-1 Structural Upgrade)** | 2026-12-26 | User directive to analyze why bugs escaped 207 tests & permanently close all 4 systemic blind spots | **10/10 modules complete, Core (`#267`) & App (`#273`) BOTH PASS (`0 P0 / 0 P1`)**: RTX 3060 4K HEVC `34 ms → 7.69 ms` (`130 FPS`) + 10-bit SIGSEGV fixed (`#265`), real `ffmpeg` pixel decode unit + 2-process E2E + `doctor --deep`, Wayland dual `/dev/uinput` Smart Type + visible cursor (`#259/#268`), PipeWire RT decoupling + `440/880 Hz` loopback (`#255`), sealed 4-slot tear-proof SHM (`#257`), ControlShim `status`, GTK `TrayIcon` UAF fix (`#260`), `scripts/ci.sh` | `DONE` |
| **Iter 1.5 (UI Visual Overhaul & QG-6)** | 2026-12-26 | User visual review against original PICO Connect `v20.6.7.8` (anti-slop & double-titlebar mandate) | Removed `@douyinfe/semi-ui` & `@douyinfe/semi-icons` (`-153` pkgs), CSS **`602 KiB → 34.86 KiB` (`7.31 KiB` gzip, `-94%`)**, 4 custom primitives (`0` raw `<select>`/`range`), frameless `990×600` composited GTK3 chrome + `hasCustomTitlebar` + native `gtk_window_begin_move_drag`, borderless pearl tonal elevation, industrial hardware SVGs, 3-col Perf Panel, calm CN/EN copy, **11 `990×600@2x` Headless Chrome screenshots verified** (`#279/#282/#283`), **`283` tests** (`263` C++ + `20` UI) | `DONE` |
| **Iter 2 (RSI-2 Full-Stack Gap Closure)** | 2026-12-26 | End-to-end "差缺补漏" audit across all 14 modules + RSI-1 P2 backlog | **10/10 modules + unified CI PASS** (`#309`–`#327`): `SPA_META_Cursor` bounds check, `5760×5760` portrait 4K capture, honest Wayland `ApplyPrivacy`, `ReleaseAllRemoteInputs`, unified scroll detents, fixed auto-repeat/left-stick/Android keymaps, default-OFF clipboard privacy gate; mid-stream `hmd`/`pc`/`both` audio switch, merged HMD `decode_time_cost`, sleep `SetSkipEncode` + wake IDR + live ABR config, `MultiMotion`/`MultipleTouch` fast-path, USB-C authoritative `connection_type` + `discoveryMode` + `-4` redundant threads, USB2 `8 MiB` backpressure + `2000 ms` timeout, `allow_software_fallback=false` default, `control_shim` pre-bind `fchmod(0600)`, target-scoped `-Wnull-dereference`, atomic `NullTestAudioBackend`; redacted + `journalctl` log export, `general.theme`/`performancePanel` persistence, SteamVR launch snapshot, Wayland drag timestamp, monochrome SVG icon, `./scripts/lint.sh` **7 passed, 0 failed**, **`./scripts/ci.sh --full` 16/16 stages — `305/305` tests** (`284` C++ × 4 presets + `21` UI), `doctor --deep` `13 ok / 1 warn / 0 error`, `8.9 MB` `.deb` live-reinstalled (`#327`) | `VERIFIED` |

---

## 5. RSI Iteration 2 — Full-Stack Gap Closure ("差缺补漏") Summary & Backlog Resolution

### 5.1 RSI-2 Completed Tracks (`10/10` Modules Landed, `#309`, `#310`, `#312`–`#319`)
| Track / Modules | Key Gaps Closed | Verified Outcome |
|---|---|---|
| **Input & Capture** (`libs/capture`, `#312`) | `SPA_META_Cursor` `meta->size` OOB fix; `5760×5760` portrait 4K capture; honest Wayland `ApplyPrivacy` (`false` + `WARN`); `ReleaseAllRemoteInputs` preventing stuck keys/modifiers/buttons; unified 1.0-detent scroll contract (fixing 32× mismatch); fixed `IsAutoRepeatableEvdev` (arrows/Delete on, Ctrl/Shift off); debounced left-stick nav; Android→Linux keymap fixes (`Insert`/`ScrollLock`/`Pause`/`SysRq`/`Menu`/media/`@`/`#`/`+`); default-OFF `SetClipboardSyncEnabled` privacy gate | `30/30` GTests PASS (`debug`/`asan`/`tsan`), `44/44` C ABI exports preserved |
| **Server, Client SDK & E2E** (`daemons/server`, `libs/client_sdk`, `tests/e2e`, `#319`) | Mid-stream `hmd`/`pc`/`both` audio route switch; merged HMD `decode_time_cost` (5 s staleness, never wiped to `0 ms`) + distinct measured vs ceiling bitrate; HMD sleep `SetSkipEncode` + instant wake IDR + live ABR/bitrate `ChangeConfigEvent`; `control_shim_server.cc` pre-bind `fchmod(0600)`; `MultiMotionEvent`/`MultipleTouchEvent` fast-path dispatch | `13/13` server + `18/18` client_sdk + `8/8` E2E PASS (`debug`/`asan`/`tsan`) |
| **Audio, Discovery, Video, Base, Common & Proto** (`#309`, `#310`, `#313`, `#316`, `#317`) | Audio `latency`/`micDenoise`/`desktopSpatialAudioEnabled` wire parsing + `[0,200]` ms jitter target latency; USB-C authoritative `connection_type` + `discoveryMode` (`public`/`private`) enforcement + 4 redundant discovery `TaskQueue` threads eliminated; USB2 `8 MiB` bulk-OUT backpressure + `2000 ms` timeout + `QueuedBytes()`; `VideoEncoderParams::allow_software_fallback = false` struct default; target-scoped GCC `-Wnull-dereference` (`cmake/CompilerWarnings.cmake`); retired unused `input_models.h`/`session_models.h` + raw-Hz comment on `desktop.proto` | `31/31` audio, `31/31` discovery, `31/31` video, `28/28` base, `34/34` common PASS (`0` `-Werror` warnings) |
| **Desktop Shell, UI, CLI, Packaging & CI** (`#314`, `#315`, `#316`, `#318`) | Real bounded `journalctl` capture + recursive secret redaction in BOTH GUI & CLI log export; `general.theme` + `game.performancePanel` persistence + live WebKitGTK background sync; `vrserver` launch snapshot for SteamVR restart; complete wire settings (`latency`/`refreshRate`/`quic`/`bodyTracking`/`runtime`/`discoveryMode`); real `/dev/dri/renderD*` probe; cached GTK `button-press-event` timestamp for Wayland drag; GNOME Dock/Alt+Tab `openpico-connect` icon + localized tray; `ConnectedView` `Total Latency` fix (`—`) + USB `Auto Bitrate`; `isSettingsDirty` fix; `PicoModal` backdrop close; `doctor` clipboard check; `wl-clipboard` `RECOMMENDS` + `xclip, ffmpeg` `SUGGESTS`; monochrome visor desktop SVG icon; `scripts/lint.sh` **7-check gate** (`desktop-file-validate` + `udevadm verify`); `scripts/ci.sh --full` desktop `--smoke-test` + `dpkg-deb -I` check | `31/31` shell, `21/21` UI Vitest (`34.75 KiB` CSS), `9/9` CLI PASS; `./scripts/lint.sh` **7 passed, 0 failed** |

### 5.2 RSI-2 Backlog Resolution Ledger (All `#267` & `#273` Items Closed!)
1. ~~`daemons/server/src/control_shim_server.cc` pre-bind `fchmod(0600)`~~ — **RESOLVED (`#319`)**.
2. ~~`libs/media/video/include/openpico/media/video/video_encoder.h` `allow_software_fallback = false` struct default~~ — **RESOLVED (`#310`)**.
3. ~~`libs/capture/src/portal_pipewire_capture.cc` `SPA_META_Cursor` `meta->size` bounds check~~ — **RESOLVED (`#312`)**.
4. ~~`libs/capture/src/virtual_display_manager.cc` honest Wayland `ApplyPrivacy` (`false` + `WARN`)~~ — **RESOLVED (`#312` + `#318`)**.
5. ~~Remaining P2 cleanups (`input_models.h`/`session_models.h`, redundant discovery threads, target-scoped `-Wnull-dereference`, `desktop.proto` Hz comment)~~ — **RESOLVED (`#309`, `#316`, `#317`, `#326`)**.
6. ~~`NullTestAudioBackend` multi-threaded getter TSan hygiene (`libs/media/audio/include/openpico/media/audio/audio_backend.h`)~~ — **RESOLVED (`#323`, all 10 getter-backed fields converted to `std::atomic` with acquire/release ordering)**.
- **Unified RSI-2 Release Gate Verified (`#327`):** `./scripts/ci.sh --full` **16/16 stages PASS** — **`305/305` tests (`284` C++ × 4 presets + `21` UI)**, `./scripts/lint.sh` **7 passed, 0 failed**, `openpico-cli doctor --deep` **13 ok, 1 warn (`vpn_route` FlClash), 0 error** (`0.52 ms/frame` RTX 3060 NVENC + `ffmpeg` decode), and `8.9 MB` `.deb` live-reinstalled cleanly!
