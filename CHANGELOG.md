# Changelog

All notable changes to **OpenPICOConnect** are documented in this file.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Conventional Commits](https://www.conventionalcommits.org/).

---

## [Unreleased]

### Added
- **One-Click Hardware Auto-Optimize (`418cc65`):**
  - Single-source `openpico::common::hardware_auto_tune` engine (`ClassifyGpuTier` + `ComputeOptimalStreamingConfig`) covering NVIDIA/AMD/Intel desktop & mobile GPUs, VRAM/RAM guardrails, probed NVENC/VA-API/HEVC-10/AV1 capabilities, USB vs wired/wireless PC transport profiles, and HMD model awareness.
  - Native Desktop Shell IPC (`linux:get-optimal-config`, `linux:apply-optimal-config`) probing live `nvidia-smi`/DRM VRAM, CPU/RAM, encoders, network, and live HMD transport with atomic `settings.json` + live `ChangeConfigEvent` apply.
  - Minimalist `AutoOptimizeModal` in Diagnostics and Settings → Game (`34.97 KiB` total CSS, visually verified at `990×600@2x`).
  - CLI command `openpico-cli optimize [--dry-run] [--json] [--usb] [--hmd <model>]`.
- **First-Time-Only Wireless Confirmation (`418cc65`):** Persisted `general.trustedDevices` in `settings.json` so approved wireless headsets auto-reconnect without repeat modals, with inline `Clear Trusted (N)` revocation in Settings → General.
- **GitHub Public Launch & AI-Search Discoverability:** Flagship bilingual `README.md` & `README.zh-CN.md` with curated `990×600@2x` UI screenshots, `llms.txt`, `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`, issue/PR templates, and GitHub Actions CI workflow.

### Fixed
- **BT.709 Full-Range VUI Colorimetry & 4K Text Sharpness (`418cc65`):** Populated NVENC v12 `h264VUIParameters`/`hevcVUIParameters` (`colourMatrix=1`, `colourPrimaries=1`, `transferCharacteristics=1`, `videoFullRangeFlag=1`) and aligned VA-API/SPS builders, eliminating Snapdragon XR2 green tint on `BGRx` (`alpha=0x00`) frames; upgraded VBV to 250 ms (`>= 250 KB`) + Spatial AQ (`280–503 KB` 4K IDRs).
- **4K Wi-Fi ABR Stability (`418cc65`):** Added pre-ABR stale queue flush (`DropQueuedMedia`) + `1500 ms` settle grace window across Start/Reconfigure, KeepAlive RTT sample deduplication (`LastKeepAliveMs`), `>= 30–32 Mbps` 4K desktop ABR floor, smoother Wi-Fi thresholds, and explicit `full_range = true` on desktop streams.
- **TCP3 Kernel Bufferbloat Freeze & Dual-Wi-Fi Airtime Protection:** Added `TCP_NOTSENT_LOWAT=64KiB`, bounded `SO_SNDBUF=256KiB`, frame-atomic 2-lane priority send queue (`control_send_queue_` preempting `video_send_queue_`), Linux `ioctl(TIOCOUTQ)` kernel+userspace backlog accounting in `QueuedBytes()`, and `50 Mbps` dual-Wi-Fi ceiling (`22 Mbps` 4K floor, `hard_limit_ms=120`) aligned across `daemons/server` and `hardware_auto_tune` (`323` automated tests: `300` C++ + `23` UI).
- **Double-Cursor Mouse Ghosting on GNOME Wayland:** Switched `SelectPortalCursorMode()` priority to `cursor_mode=4 (Metadata)` (`SPA_META_Cursor` `128×128×4`), hiding the host OS cursor immediately on frame #1 HMD motion and compositing dynamically only on PC mouse-lost (`> 1 s`) without dropping held Smart Type keys.

---

## [0.1.0] — 2026-12-26

### Added — Clean-Room Linux Host Stack (`602caf8`)
- Complete byte-verified clean-room Linux implementation targeting `PICO Connect v20.6.7.8`:
  - `proto/`: 26 recovered `ps_rpc` / `service_detector` `proto3` schemas (`0` descriptor diffs).
  - `libs/common`, `libs/base`, `libs/protocol/{rpc,discovery}`, `libs/client_sdk`: 138 error codes, `TCP3`/`PRC1`, `UDP2`, `USB2` (`dlopen("libusb-1.0.so.0")` across 30 PICO VID/PIDs), `LocalStream`/`Domain` (`SCM_RIGHTS`), Avahi `_picoxrss2._tcp` mDNS + UDP `61537` + `ManualServer` + `ClockSync`, 3-layer RPC/Switch/`EventStream`.
  - `libs/media/{video,audio}`: NVENC / VA-API / Vulkan probe video pipeline (7 wire TLVs, closed-RAP, 52-key ABR) and userspace PipeWire virtual speaker & microphone (48 kHz/2ch/S16LE raw PCM, `[40..150] ms` jitter buffer + PLC).
  - `libs/capture`: 44 C ABI exports (`libopenpico_connect_core.so`), Wayland ScreenCast v5 + PipeWire & X11 capture, virtual displays, keymaps, input injection, clipboard, and NVML/DRM GPU monitor.
  - `daemons/server` (`openpico-server`), `apps/cli` (`openpico-cli`), `apps/desktop_shell` (`openpico-connect`), `ui/`, and `packaging/` (`.deb`, `.tar.gz`, `systemd --user`, `udev` rules).

### Changed & Hardened — Real PICO 4 Ultra Live Interop, RSI-1, UI Rebuild & RSI-2 (`ed7505c`, `b8ddc62`, `77b07a8`)
- **Live PICO 4 Ultra Discovery & Desktop Streaming (`ed7505c`):** Fixed peer-prepared `ResetConnectPermissionEvent(0x100003fd)` trigger, directed subnet UDP `61537` broadcasts bypassing Clash/TUN VPNs, `kClientExisted` primary IPC guard, NVENC `NV_ENC_PIC_FLAGS` (`0x02`/`0x04`) & `kBufFmtYuv42010Bit` (`0x00010000U`) ABI constants, 64-px black-pad surfaces, desktop `PackageType::kDynamic (3)` + `SetStreamingSessionParamRequest`-first order, real GNOME ScreenCast v5 capture, and zero-copy sealed 4-slot `memfd` `DesktopFrameIpc`.
- **4K@130fps Performance & Wayland Smart Type (`ed7505c`):** Switched NVENC to native CUDA `ARGB` GPU CSC + `P1` preset (`34 ms -> 7.69 ms` p50 4K HEVC = 130 FPS on RTX 3060); added dual `/dev/uinput` keyboard + `EV_ABS` pointer devices for GNOME 49 Wayland Smart Type, real `/usr/bin/ffmpeg` 4-quadrant RGB pixel decode tests + 2-process E2E + `openpico-cli doctor --deep`, PipeWire non-RT SPSC capture & `440/880 Hz` bidirectional loopback, and `scripts/ci.sh`.
- **Authentic PICO Connect UI Visual Overhaul (`b8ddc62`):** Removed `@douyinfe/semi-ui` & `@douyinfe/semi-icons` (`-153` packages), slashing CSS `602 KiB -> 34.86 KiB` (`-94%`) via 4 zero-dependency custom primitives (`PicoSwitch`, `PicoDropdown`, `PicoSlider`, `PicoModal`); implemented frameless `990×600` composited GTK3 chrome (`hasCustomTitlebar` + native `gtk_window_begin_move_drag`); visually verified across 11 `990×600@2x` Headless Chrome screenshots.
- **RSI-2 Full-Stack Gap Closure (`77b07a8`):** Added `SPA_META_Cursor` bounds check, `5760×5760` portrait 4K capture, honest Wayland `ApplyPrivacy`, `ReleaseAllRemoteInputs`, unified 1.0-detent scroll, Android→Linux keymap fixes, default-OFF clipboard privacy gate, mid-stream `hmd`/`pc`/`both` audio switch, merged HMD `decode_time_cost`, sleep `SetSkipEncode` + wake IDR, USB2 `8 MiB` backpressure + `2000 ms` timeout, authoritative USB-C `connection_type` + `discoveryMode`, redacted `journalctl` log export, `general.theme`/`performancePanel` persistence, cached Wayland drag timestamp, monochrome SVG icon, and 7-check `./scripts/lint.sh`.
