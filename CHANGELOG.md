# Changelog

All notable changes to **OpenPICOConnect** are documented in this file.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Conventional Commits](https://www.conventionalcommits.org/).

---

## [Unreleased]

---

## [2.0.0] — 2026-12-27

### Added
- **Clean-Room SteamVR Linux Direct-Mode PCVR & Full Tracking Engine (`libs/vr/`, `steamvr_driver/`):**
  - Native OpenVR 2.x Linux Direct-Mode driver (`driver_openpico_linux.so`, strictly **1** exported dynamic symbol `HmdDriverFactory`), bundled with `driver.vrdrivermanifest` and `pico_controller_profile.json` across `.deb`, `.rpm`, `.pkg.tar.zst`, `.tar.gz`, and Nix packages.
  - Lock-free `SteamVrIpc` (`AF_UNIX SOCK_SEQPACKET` + `SCM_RIGHTS` + `SO_PEERCRED` + 3-seal `memfd`) and atomic `SteamVrManager` (`openvrpaths.vrpath` native + Flatpak SteamVR discovery/registration).
  - Real-time `OneEuroFilter` + 31-bone OpenXR/PICO `HandGestureEngine` (`0.51 µs/frame`) with steady-pinch hysteresis, grip curl, and left palm-up menu gesture, plus `EyeTrackingProcessor` and full `steamvr.proto` RPC/tracking/haptic/eye-frame routing in `openpico-server`.
- **Built-in VRCFaceTracking (VRCFT) OSC 1.0 & OSCQuery Server (`libs/vr/`):**
  - Zero-dependency loopback (`127.0.0.1:9000` / `:9001`) OSC 1.0 UDP + HTTP OSCQuery server mapping PICO eye & facial blendshapes to standard VRChat parameters (`3.59 µs/packet`, 46 params), controllable via `openpico-cli vrcft` and GUI Settings.
- **PICO Space Pro DP-VR Direct Mode (`libs/vr/`):**
  - VESA EDID 1.4 & DisplayID 1.3/2.0 HMD display detection, Wayland `wp_drm_lease_v1` + Vulkan `VK_KHR_display` probing, AADT/ET-AADT foveated packing math, and 457-bit DSC-resilient in-frame metadata codec (`0.24 µs/frame`).
- **Full 10-Bit HDR10 PQ BT.2020 & AV1 Hardware Video Pipeline (`libs/media/video/`, `libs/capture/`):**
  - End-to-end 10-bit HDR PipeWire capture (`ABGR_210LE`/`xBGR_210LE`/`ARGB_210LE`/`xRGB_210LE` + PQ preview tone-map), AVX2+F16C `ABGR2101010`/`ARGB2101010`/`RGBA16F` -> `P010` converters (`3.51 ms` 4K `2.55×`, `5.21 ms` 1080p scRGB PQ `4.34×`), NVENC HDR10 HEVC Main10 + NVENC AV1, AMD Mesa `radeonsi` VA-API HEVC Main10, and AV1 OBU parser — verified live via real `ffprobe` BT.2020/PQ + `ffmpeg` 10-bit pixel decode on both RTX 3060 NVENC and AMD RDNA VA-API.
- **Multi-Compositor Wayland Virtual Displays & Native Wayland PCH (`libs/capture/`):**
  - Real Wayland virtual displays (`xdg-desktop-portal` ScreenCast Virtual `SourceType=4`, Hyprland headless, Sway headless, X11 RandR) and native Wayland PCH edge-crossing input (`org.freedesktop.portal.InputCapture` v1/v2 + `libei-1.0` `ei_new_receiver` + `Ctrl+Alt+Esc` emergency escape).
- **Legacy v10.6 Multi-Port Discovery, NixOS Flake/Module & Arch Release Pipeline:**
  - Multi-port UDP discovery (`61537` / `61375` / `61735`) + automatic `kV20_6` / `kV10_6` headset generation detection.
  - Clean-room Apache-2.0 `flake.nix` + `nix/{package,module}.nix` (`OPENPICO_USE_SYSTEM_DEPS`), and parallel 5-job GitHub Release CD building `.deb`, `.rpm`, Arch `.pkg.tar.zst`, `.tar.gz`, and `SHA256SUMS.txt`.
- **Full-Stack CLI & Anti-Slop UI Integration (`apps/cli/`, `apps/desktop_shell/`, `ui/`):**
  - New `openpico-cli` subcommands: `steamvr install|uninstall|status`, `vrcft status|test`, `dpvr probe|status`, `pch status`, and expanded `doctor --deep` probes.
  - New `window.__OPENPICO_LINUX__` capabilities and Settings/Diagnostics controls (SteamVR Linux Driver one-click install/uninstall, VRCFT OSC, HDR10/AV1, DP-VR probe, Wayland PCH edge) while preserving strictly **111** `window.apis` keys and **`32.73 KiB`** built CSS (QG-6 `990×600@2x` Headless Chrome verified).

### Fixed & Hardened (RSI-6 Full-Project Audit — `476` Automated Tests)
- **Zero-Prompt Wayland ScreenCast Re-Authorization Across All Launch Modes (`PIT-IMPL-28`):** Register a dedicated long-lived private portal D-Bus connection via `org.freedesktop.host.portal.Registry.Register("openpico-connect", {})` before calling `ScreenCast`, and scope `portal_tokens.json` by effective portal `app_id` (`<app_id>::monitor_<id>` + `<app_id>::monitor`, with transparent legacy migration), eliminating repeat "Share Screen" prompts across desktop-icon, autostart, systemd, terminal launches, and reboots.
- **ITU-T H.265 VUI Spec & AMD Mesa VA-API Main10 Fix (`PIT-IMPL-29`):** Removed spurious `vui_hrd_parameters_present_flag` bit when `vui_timing_info_present_flag == 0` in `BuildHevcSpsNal` and `RewriteHevcSpsVui` (verified 0 errors under `ffmpeg -bsf:v trace_headers`), and aligned VA-API HEVC Main10 buffer order (`VAEncSequenceParameterBufferHEVC` first), `VAEncMiscParameterHRD`, `rc.initial_qp = 0`, `cu_qp_delta_enabled_flag = 1`, and packed sequence headers.
- **Zero-Leak Wayland `wp_drm_lease_v1` Cleanup (`PIT-IMPL-30`):** Destroyed `wp_drm_lease_device_v1` proxies after roundtrip `release()` and detached Wayland `user_data` pointers before scope exit (`0` bytes leaked under live Wayland LSan).
- **Frozen ABI Linker Version Scripts (`PIT-IMPL-31`):** Added `libs/capture/openpico_connect_core.version` reducing `libopenpico_connect_core.so` exports from `20,651` internal symbols to strictly **`44`** C ABI symbols; verified `driver_openpico_linux.so` exports strictly **`1`** symbol (`HmdDriverFactory`) and `window.apis` exposes strictly **`111`** keys (moved `ipcRendererSend` to `window.openpicoLinux`).
- **Concurrency, IPC & Security Hardening (RSI-6):**
  - Unified single-source `common::ComputeDesktopFrameLayout` across `DesktopFrameIpc`, `SteamVrIpc`, and `openpico-server` (fixing 8-bpp `AB4H`/`XB4H` and semi-planar `P010` stride/buffer bounds), enforced 3-seal `memfd` + multi-FD flood defense, `O_NOFOLLOW` + 4 MiB cap on `openvrpaths.vrpath`, HTTP `413` + socket timeouts on VRCFT OSCQuery, held mouse button release + `libei` FD cleanup on `InputCapturePortal`, and compositor output allowlists on `VirtualDisplayManager`.
  - Fixed `EnsureSteamVrIpcStarted()` AB-BA deadlock, `TransportSessionTcp3::TryRecoverFromNetworkError` lock-held callback, `ActiveConnectionId()` lock-order inversion, `StreamingServiceDaemon::Start()` `ControlShimServer` vs `running_` startup race, WebKit Promise leaks on dispatch error, and hostile/NaN/Inf VR tracking payloads — **447/447 C++ GTests** across Debug / Release / ASan+UBSan+LSan (`0` leaks) / TSan (`0` races) + **29/29 UI Vitest**.

---

## [1.0.0] — 2026-12-26

### Added
- **Universal Linux Distribution, Compositor, Compiler & Packaging Support (RSI-5):**
  - Multi-compositor Wayland display enumeration (`GNOME Mutter D-Bus -> Hyprland -> Sway -> KDE Plasma 6 -> wlr-randr -> Linux DRM sysfs` zero-dependency fallback), X11 `xsel` + `xclip` clipboard fallback, and actionable `/dev/uinput` (`ENOENT`/`EACCES`) diagnostics.
  - Multi-distro Desktop Shell portability: `webkit2gtk-4.1` -> `4.0` fallback, `ayatana-appindicator3-0.1` -> legacy `appindicator3-0.1` -> optional headless/no-tray degrade, automatic **NVIDIA + Wayland WebKitGTK DMA-BUF mitigation** (`WEBKIT_DISABLE_DMABUF_RENDERER=1`, opt-out via `OPENPICO_WEBKIT_ALLOW_DMABUF=1`), and seamless **non-systemd** direct daemon management fallback.
  - Distro-aware `openpico-cli doctor`: `/etc/os-release` distro family detection (`apt`/`dnf`/`pacman`/`zypper`/`apk`/`nix` remediation hints), non-invasive `ufw`/`firewalld` UDP `61537` checks, and Wayland `xdg-desktop-portal-*` backend verification.
  - Modern WEXT-less Linux kernel Wi-Fi detection (`phy80211` + `uevent DEVTYPE=wlan`), expanded 45-prefix VPN/proxy/VM/container filter, cross-distro `udev` rules (`TAG+="uaccess"`, zero Debian-only `plugdev`), `modules-load.d/openpico-uinput.conf`, NixOS/multi-distro NVENC/CUDA loader fallbacks, quiet hybrid-GPU VA-API probing, PipeWire `0.3.48–1.4+` / WirePlumber `0.4–0.5` portability, and Clang 18+ / ARM64 (`aarch64`) zero-warning verification.
  - Native **CPack `.rpm`** (Fedora/openSUSE) alongside `.deb` and `.tar.gz`, **Arch Linux `PKGBUILD`**, universal `packaging/scripts/install-deps.sh`, multi-compiler (`gcc-14` + `clang-19`) + `fedora:41` RPM CI, and automated tag-driven GitHub Releases (`.deb`, `.rpm`, `.tar.gz`, `SHA256SUMS.txt`).
- **3×–26× Full-Pipeline Performance Engine & Benchmark Suite (RSI-4):**
  - Built-in micro/pipeline benchmark binary `openpico_perf_bench` (`perf.bench_smoke`).
  - Runtime AVX2 `NormalizeRowMajorToBgra` (`3.98×`), register-fused AVX2 bilinear/integer downscale (`6.51×`), zero-intermediate-copy live PipeWire-to-SHM submission (`3.12×`), CUDA async pinned-host LRU NVENC (`8.30 ms` / `120.5 fps` 4K HEVC on RTX 3060), fused AVX2 `BGRA->NV12`/`P010` (`3.15×`/`4.21×`), zero-copy `writev` TCP3 framing (`4.28×` throughput / `14.3×` fewer syscalls) & `PacketParser` (`9.0×`), AVX2 audio PCM/DSP (`9.4×–24.6×`), `26×` cached `AssetResolver`, and zero-render steady-state React UI (`32.61 KiB` CSS).
- **One-Click Hardware Auto-Optimize (`418cc65`):**
  - Single-source `openpico::common::hardware_auto_tune` engine (`ClassifyGpuTier` + `ComputeOptimalStreamingConfig`) covering NVIDIA/AMD/Intel desktop & mobile GPUs, VRAM/RAM guardrails, probed NVENC/VA-API/HEVC-10/AV1 capabilities, USB vs wired/wireless PC transport profiles, and HMD model awareness.
  - Native Desktop Shell IPC (`linux:get-optimal-config`, `linux:apply-optimal-config`) probing live `nvidia-smi`/DRM VRAM, CPU/RAM, encoders, network, and live HMD transport with atomic `settings.json` + live `ChangeConfigEvent` apply.
  - Minimalist `AutoOptimizeModal` in Diagnostics and Settings → Game (`34.97 KiB` total CSS, visually verified at `990×600@2x`).
  - CLI command `openpico-cli optimize [--dry-run] [--json] [--usb] [--hmd <model>]`.
- **First-Time-Only Wireless Confirmation (`418cc65`):** Persisted `general.trustedDevices` in `settings.json` so approved wireless headsets auto-reconnect without repeat modals, with inline `Clear Trusted (N)` revocation in Settings → General.
- **GitHub Public Launch & AI-Search Discoverability:** Flagship bilingual `README.md` & `README.zh-CN.md` highlighting **PICO Space Pro** (`swan`) as primary live-verified target (plus PICO 4 Ultra / PICO 4 / PICO Neo3 compatibility), curated `990×600@2x` UI screenshots, `llms.txt`, `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`, issue/PR templates, and GitHub Actions CI workflow.

### Fixed
- **BT.709 Full-Range VUI Colorimetry & 4K Text Sharpness (`418cc65`):** Populated NVENC v12 `h264VUIParameters`/`hevcVUIParameters` (`colourMatrix=1`, `colourPrimaries=1`, `transferCharacteristics=1`, `videoFullRangeFlag=1`) and aligned VA-API/SPS builders, eliminating Snapdragon XR2 green tint on `BGRx` (`alpha=0x00`) frames; upgraded VBV to 250 ms (`>= 250 KB`) + Spatial AQ (`280–503 KB` 4K IDRs).
- **4K Wi-Fi ABR Stability (`418cc65`):** Added pre-ABR stale queue flush (`DropQueuedMedia`) + `1500 ms` settle grace window across Start/Reconfigure, KeepAlive RTT sample deduplication (`LastKeepAliveMs`), `>= 30–32 Mbps` 4K desktop ABR floor, smoother Wi-Fi thresholds, and explicit `full_range = true` on desktop streams.
- **TCP3 Kernel Bufferbloat Freeze & Dual-Wi-Fi Airtime Protection:** Added `TCP_NOTSENT_LOWAT=64KiB`, bounded `SO_SNDBUF=256KiB`, frame-atomic 2-lane priority send queue (`control_send_queue_` preempting `video_send_queue_`), Linux `ioctl(TIOCOUTQ)` kernel+userspace backlog accounting in `QueuedBytes()`, and `50 Mbps` dual-Wi-Fi ceiling (`22 Mbps` 4K floor, `hard_limit_ms=120`) aligned across `daemons/server` and `hardware_auto_tune`.
- **Double-Cursor Mouse Ghosting on GNOME Wayland:** Switched `SelectPortalCursorMode()` priority to `cursor_mode=4 (Metadata)` (`SPA_META_Cursor` `128×128×4`), hiding the host OS cursor immediately on frame #1 HMD motion and compositing dynamically only on PC mouse-lost (`> 1 s`) without dropping held Smart Type keys.
- **GNOME Wayland IME Auto-Commit & Focus-Stealing Clipboard Fix (`PIT-IMPL-27`):** Probed `zwlr_data_control_manager_v1` via `libwayland-client` in `LinuxClipboardBackend` so GNOME Wayland routes clipboard sync through Mutter's zero-focus XWayland bridge (`xclip`/`xsel`) instead of invoking focus-stealing `wl-paste` popup windows every 1 s (which previously forced IBus-Rime/Fcitx5 to `focus_out`-commit uncommitted pinyin on both PICO Smart Type and direct PC keyboards), and suppressed duplicate synthetic `uinput` key-repeat events.
- **RSI-3 Anti-Flicker Performance Panel & UI Visual/A11y Overhaul (`34.72 KiB` CSS):** Unified steady 1 Hz merged desktop telemetry in `openpico-server` alongside UI `mergeDesktopStreamingStats` + fixed 3-column `tabular-nums` layout (eliminating `—` value flashes and column jitter); added key-order-independent 6-axis pose epsilon (`1e-4`) in `OffscreenApp` and `DesktopOrchestrator` (eliminating infinite `fsync()` loops); eliminated dark-mode launch flash via `useLayoutEffect`; improved dark-mode WCAG AA contrast, offscreen dark `BrandLogoIcon` cutout, flush slider thumbs, modal/dropdown keyboard A11y, and `UiErrorBoundary` (all 8 `@2x` screenshots verified).
- **RSI-3 Video, Audio, Capture & Transport Stability:**
  - **Video:** Fixed VA-API H.264/HEVC POC wrap past frames 32/256, guaranteed VA-API BT.709 VUI + `vaEndPicture()`, fixed `BitReader` EOF & `SkipH264ScalingList` UB, added `AbrConfig::Sanitize()`, `VideoSendStream` `submit_mutex_` & IDR-gate recovery, rejected unconfigured NVENC AV1 & silent gray fallbacks, guarded `AverageCalculator`/TLV timestamps, and added multi-GPU CUDA PCI Bus ID affinity.
  - **Audio RT-Safety:** Added lock-free quiescent `AudioSink::Reset()`, fixed observer `ReadableBytes()` underflow, switched RT pull to lock-free raw `AudioSink*` (zero `atomic<shared_ptr>` spinlocks or RT heap frees), made PipeWire `core_error` atomic with persistent reconnect retry, and hardened PCM/channel validation.
  - **Capture & Input:** Dispatched `on_error_stopped` asynchronously with self-join guards (eliminating GNOME Stop-Sharing deadlocks), removed blocking 60 s portal cancel locks + GLib lost-wakeup races, added `StartCapture`/`StopAll` epoch guards, `std::isfinite` + `[-64, 64]` XTest scroll clamping, `Libei` emulating/device-removed handling, bounded clipboard subprocess reaping, and `CoreHandler::Finalize()` lifecycle serialization.
  - **Transport, Discovery, Server & Auto-Tune:** Serialized `TaskQueue` lifecycle + bounded `500 ms` shutdown waits across 12 sites, stripped duplicate `PRC1` reconnect hellos, reserved `2 MiB` USB2 control-lane headroom, made USB grace recovery atomic (zero leaked USB handles/zombies), serialized `StreamingSessionRuntime` lifecycle/shutdown while preserving user audio `bypass` across screen-off/on, and added explicit `"space"` / `"PICO Space Pro"` recognition to `hardware_auto_tune`.

### Security
- **RSI-3 Deep Adversarial Hardening (`371` Automated Tests: `347` C++ GTests + `24` UI Vitest):**
  - Atomically rejected wireless pairing hijacks / concurrent `ConnectToExternalDeviceRequest` while a confirmation or session is active.
  - Hardened `WebKitBridge` with non-throwing ASCII-escaped `SafeJsonDump` (`U+2028`/`U+2029` & invalid UTF-8 safe), strict `ParseScriptMessageJson`, `GDestroyNotify` URI scheme lifetime, `vstChromaKey` validation, and bounded `RunCommandNoShell` timeouts.
  - Enforced `O_CREAT|O_EXCL|O_NOFOLLOW` (`0600`) atomic writes & UID-scoped `0700` fallback directories across portal tokens, `audio_restore.json`, `settings.json`, `optimize`, and `mkdtemp()` log export; hardened `Domain` sockets (`S_ISSOCK`/`0600`/`SO_PEERCRED` + dup FD in `FdRecvLoop`) and `0600` SHM permissions; verified `/proc` process identity in `DefaultIsPidAlive`.
  - Mitigated LAN/IPC DoS via `50 ms` `EMFILE` accept/recv backoff, pending socket/peer/client caps, `10 s` handshake timeout, `ControlShimServer` slow-loris write timeout, `kMaxJsonDepth = 32` JSON recursion cap + non-throwing `error_handler_t::replace` `dump()`, unified KV/JSON/journal secret redaction, `SanitizeTarEntryPath`, `32 MiB`/`500`-file archive caps, and nested `--out` refusal.

---

## [0.1.0] — 2026-12-26

### Added — Clean-Room Linux Host Stack (`602caf8`)
- Complete byte-verified clean-room Linux implementation targeting `PICO Connect v20.6.7.8`:
  - `proto/`: 26 recovered `ps_rpc` / `service_detector` `proto3` schemas (`0` descriptor diffs).
  - `libs/common`, `libs/base`, `libs/protocol/{rpc,discovery}`, `libs/client_sdk`: 138 error codes, `TCP3`/`PRC1`, `UDP2`, `USB2` (`dlopen("libusb-1.0.so.0")` across 30 PICO VID/PIDs), `LocalStream`/`Domain` (`SCM_RIGHTS`), Avahi `_picoxrss2._tcp` mDNS + UDP `61537` + `ManualServer` + `ClockSync`, 3-layer RPC/Switch/`EventStream`.
  - `libs/media/{video,audio}`: NVENC / VA-API / Vulkan probe video pipeline (7 wire TLVs, closed-RAP, 52-key ABR) and userspace PipeWire virtual speaker & microphone (48 kHz/2ch/S16LE raw PCM, `[40..150] ms` jitter buffer + PLC).
  - `libs/capture`: 44 C ABI exports (`libopenpico_connect_core.so`), Wayland ScreenCast v5 + PipeWire & X11 capture, virtual displays, keymaps, input injection, clipboard, and NVML/DRM GPU monitor.
  - `daemons/server` (`openpico-server`), `apps/cli` (`openpico-cli`), `apps/desktop_shell` (`openpico-connect`), `ui/`, and `packaging/` (`.deb`, `.tar.gz`, `systemd --user`, `udev` rules).

### Changed & Hardened — Real PICO Space Pro (`swan`) Live Interop, RSI-1, UI Rebuild & RSI-2 (`ed7505c`, `b8ddc62`, `77b07a8`)
- **Live PICO Space Pro (`swan`) Discovery & Desktop Streaming (`ed7505c`):** Fixed peer-prepared `ResetConnectPermissionEvent(0x100003fd)` trigger, directed subnet UDP `61537` broadcasts bypassing Clash/TUN VPNs, `kClientExisted` primary IPC guard, NVENC `NV_ENC_PIC_FLAGS` (`0x02`/`0x04`) & `kBufFmtYuv42010Bit` (`0x00010000U`) ABI constants, 64-px black-pad surfaces, desktop `PackageType::kDynamic (3)` + `SetStreamingSessionParamRequest`-first order, real GNOME ScreenCast v5 capture, and zero-copy sealed 4-slot `memfd` `DesktopFrameIpc`.
- **4K@130fps Performance & Wayland Smart Type (`ed7505c`):** Switched NVENC to native CUDA `ARGB` GPU CSC + `P1` preset (`34 ms -> 7.69 ms` p50 4K HEVC = 130 FPS on RTX 3060); added dual `/dev/uinput` keyboard + `EV_ABS` pointer devices for GNOME 49 Wayland Smart Type, real `/usr/bin/ffmpeg` 4-quadrant RGB pixel decode tests + 2-process E2E + `openpico-cli doctor --deep`, PipeWire non-RT SPSC capture & `440/880 Hz` bidirectional loopback, and `scripts/ci.sh`.
- **Authentic PICO Connect UI Visual Overhaul (`b8ddc62`):** Removed `@douyinfe/semi-ui` & `@douyinfe/semi-icons` (`-153` packages), slashing CSS `602 KiB -> 34.86 KiB` (`-94%`) via 4 zero-dependency custom primitives (`PicoSwitch`, `PicoDropdown`, `PicoSlider`, `PicoModal`); implemented frameless `990×600` composited GTK3 chrome (`hasCustomTitlebar` + native `gtk_window_begin_move_drag`); visually verified across 11 `990×600@2x` Headless Chrome screenshots.
- **RSI-2 Full-Stack Gap Closure (`77b07a8`):** Added `SPA_META_Cursor` bounds check, `5760×5760` portrait 4K capture, honest Wayland `ApplyPrivacy`, `ReleaseAllRemoteInputs`, unified 1.0-detent scroll, Android→Linux keymap fixes, default-OFF clipboard privacy gate, mid-stream `hmd`/`pc`/`both` audio switch, merged HMD `decode_time_cost`, sleep `SetSkipEncode` + wake IDR, USB2 `8 MiB` backpressure + `2000 ms` timeout, authoritative USB-C `connection_type` + `discoveryMode`, redacted `journalctl` log export, `general.theme`/`performancePanel` persistence, cached Wayland drag timestamp, monochrome SVG icon, and 7-check `./scripts/lint.sh`.
