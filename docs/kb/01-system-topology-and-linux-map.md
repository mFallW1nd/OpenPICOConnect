# KB-01: System Topology, Binary Catalog & Linux Subsystem Map

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_ENV`)
- **Upstream Baseline:** `PICOConnect-v20.6.7.8-darwin-universal-CN.dmg`
- **Target Host Baseline:** `devbox` — Ubuntu 26.04.1 LTS (`resolute`), Kernel `7.0.0-48-generic` (`x86_64`)

---

## 1. Upstream Build Provenance (3 Repositories)

Verified from `PICO Connect.app/Contents/Resources/__META-INF__/publish_info.json`, `Contents/Resources/PICO/__META-INF__/publish_info.json`, and `Contents/Resources/service_identity/version.txt` (`VERIFIED_BINARY`):

| Upstream Repo | Bundle Role | Version | Branch | Git Commit | Bundle Location |
|---|---|---|---|---|---|
| `pico_connect_pc_swan` | Electron desktop app, React UI, preload IPC, native N-API addon | `20.6.7.8` (base `20.6.7`, CN) | `dev_release_20.6.7` | `c16db5277525338a6772f8ab0367e7f60ce3f998` | `PICO Connect.app` (`app.asar`, `addon/*.node`, `__META-INF__/*`) |
| `streaming_service` | Background streaming daemon (`ps_server`), discovery, media engine, virtual audio HAL | `20.6.7.3` (pkg `2.5.6.7`, CN) | `dev_release_20.6.7` | `73a020a1eab30404365fd3d8252da6864e1a1e50` | `Contents/Resources/PICOStreamingService.pkg` |
| `desktop_capture` | macOS screen capture (`ScreenCaptureKit`), virtual display (`CGVirtualDisplay`), input, client SDK | `20.6.7.5` (CN) | `dev_release_20.6.7` | `dbd4098fa35a5fb555d1c547c2d54dc451dcdda6` | `Contents/Resources/PICO/` (`ps_connect_core_cn.zip`) |

---

## 2. macOS Baseline Architecture & Process Topology

```mermaid
flowchart TB
    subgraph APP["PICO Connect.app (com.bytedance.picoconnectpcswan.desktop v20.6.7)"]
        REN["Renderer: React 18 + Semi-UI + OKee (pages/app & pages/offscreen)"]
        PRE["Preload Bridge (preload/index.js: 85 send, 20 invoke, 46 events)"]
        MAIN["Main Process (index.js -> darwin*.node -> Common.Build-*.node)"]
        NAPI["N-API Addon (addon_arm64/x64.node: ConnSDK_*, OverlaySDK_*, SystemInfo)"]
        CORE["libpico_connect_core.dylib (psdc: SCStream, CGVirtualDisplay, Input, Clipboard)"]
        EXT["libps_pico_connect_external_sdk.dylib (ps_client + 34 ps_rpc protos)"]
        BASE1["libps_common.dylib + libps_base.dylib (Boost.Asio/IPC, libusb-1.0)"]
        REN <--> PRE <--> MAIN <--> NAPI --> CORE --> EXT --> BASE1
    end

    subgraph SVC["PICO Streaming Service.app (LaunchAgent com.picoxr.streaming.swan.service.agent)"]
        LAUNCH["ps_service_launcher (SMAppService) & permcli (AVFoundation)"]
        SRV["ps_server (17.75 MB universal, 90,791 symbols, PICO_REGION=CN)"]
        BASE2["libps_common.dylib + libps_base.dylib + libusb-1.0"]
        HAL["CoreAudio HAL Plug-Ins: PicoVirtualSpeaker & PicoVirtualMicrophone (SHM)"]
        LAUNCH -. manages .-> SRV
        SRV --> BASE2
        SRV <--> HAL
    end

    BASE1 <== "Local IPC (Unix Domain / LocalStream / TCP / SHM)" ==> SRV
    SRV <== "Wi-Fi (mDNS _picoxrss2._tcp + Broadcast + TCP3/UDP2) or USB (libusb/AOA/USB2)" ==> HMD["PICO VR Headset"]
```

### Runtime Metadata & Service Configuration (`VERIFIED_BINARY`)
- **Main App Bundle ID:** `com.bytedance.picoconnectpcswan.desktop` · URL Scheme: `picoconnectpcswan://` · Team ID: `Y3N9MZ2AHY`.
- **Streaming Service Bundle ID:** `com.picoxr.streaming.swan.service` (`v2.5.6.7`) · **Bonjour Service:** `_picoxrss2._tcp`.
- **LaunchAgent (`com.picoxr.streaming.swan.service.agent.plist`):** `RunAtLoad = true`, `KeepAlive = true`, invokes `ps_server_wrapper.sh` which `cd`s to `$HOME/Library/Application Support/PICO Streaming Service/swan` and runs `PICO_REGION=CN .../MacOS/ps_server`.
- **CoreAudio HAL Plugins (`/Library/Audio/Plug-Ins/HAL/`):**
  - `PicoVirtualSpeaker.driver` — UUID `920D8E5F-4286-45EC-9523-E971427CBCF0` (`v3.2`, build 4)
  - `PicoVirtualMicrophone.driver` — UUID `05CD8D24-570D-40DD-AFF9-469CF1CCEC15` (`v3.2`, build 4)
- **macOS vs Windows Scope Note:** Zero SteamVR/OpenVR/OpenXR native driver binaries and zero bundled `adb` exist in this macOS DMG. However, `ps_server` and `libps_pico_connect_external_sdk.dylib` compile in full `ps_rpc` schemas for SteamVR, OpenXR runtime, body/eye/face/hand/motion tracking, MR spatial anchors/meshes/sensing, and passthrough (`fb_passthrough.proto`).

---

## 3. Binary Catalog (48 Mach-O Binaries Audited)

Every core PICO proprietary binary is **UNSTRIPPED** (`VERIFIED_BINARY`).

### 3.1 Core PICO Proprietary Binaries (Primary RE Targets)

| Binary | Size | Archs | Type | Symbols | Key Namespaces / Responsibilities |
|---|---:|---|---|---|---|
| `ps_server` | 17.75 MB | `x86_64+arm64` | EXEC | **90,791** (unstripped) | `ps_service::*` (discovery/Bonjour/broadcast/peer/Switch/ClockSync/ABR), `ps_engine::*` (VideoToolbox/AV1/packetizers/AudioDeviceApple/jitter), `ps_rpc::*` (`27+` protos) |
| `libps_pico_connect_external_sdk.dylib` | 11.87 MB | `x86_64+arm64` | DYLIB | **73,621** (unstripped) | `ps_pico_connect::PICOConnectExternal`, `ps_client::Streaming{,Tcp}ClientImpl`, full `ps_rpc::*` (34 embedded `.proto` descriptors incl. `fb_passthrough.proto`) |
| `libps_base.dylib` (app / svc copies) | 3.67 / 3.65 MB | `x86_64+arm64` | DYLIB | **16,266** (unstripped) | `ps_base::*`: `TCP3`, `UDP2`, `USB2`/`libusb-1.0` AOA, `Domain`, `LocalStream`, `SharedSingleBufferImpl` (`boost::interprocess`), `boost::asio`, `spdlog`/`fmt` (note distinct `LC_UUID` between app & svc) |
| `libpico_connect_core.dylib` | 1.75 MB | `x86_64+arm64` | DYLIB | **6,468** (unstripped) | 373 C ABI exports (`Initialize`, `ConnectToService`, `StartCapture`, `AddVirtualDisplay`, `SendJsonEvent`, `SendClipboardUpdate`, 10 callbacks); `psdc::CaptureClientMac`/`CaptureWorker`, `Keyboard`, `gpu::CreateMonitor` |
| `libps_common.dylib` (app / svc copies) | 1.18 / 1.16 MB | `x86_64+arm64` | DYLIB | **6,711** (unstripped) | `ps_common::*`: `VideoCodecConfig`, `VideoFrameExtension*`, `AudioCodecConfig`, `ConnectionConfig`, `DevicePose`, `ControllerButton`, `RemoteConfigStore`, `Result` (distinct `LC_UUID` between app & svc) |
| `PicoVirtualSpeaker.driver` | 1.19 MB | `x86_64+arm64` | BUNDLE | **173** (local intact) | CoreAudio `AudioServerPlugIn` (`PicoAudio_Create`, `DoIOOperation`, `PicoRingRead`, `PicoSetEnabled`) — SHM ring buffer |
| `PicoVirtualMicrophone.driver` | 1.19 MB | `x86_64+arm64` | BUNDLE | **173** (local intact) | CoreAudio `AudioServerPlugIn` (virtual mic SHM ring buffer) |
| `darwinarm64.node` / `darwinx64.node` | 310 / 305 KB | single-arch | BUNDLE | **1,623 / 1,602** | Main-process JS loader/unpacker for `Common.Build-20261202T0948833.node` (`bspatch`, `libbz2`, `nlohmann::json`) |
| `libusb-1.0.0.dylib` (app & svc copies) | 292 KB | `x86_64+arm64` | DYLIB | **924** (unstripped) | Upstream `libusb-1.0` |
| `addon_arm64.node` / `addon_x64.node` | 186 / 157 KB | single-arch | BUNDLE | **1,333 / 1,341** | Electron N-API bridge (`ConnSDK_*`, `OverlaySDK_*`, `SetVibrancy`, `SystemInfo::*`); `dlopen`s `libpico_connect_core.dylib` |
| `ps_service_launcher` | 178 KB | `x86_64+arm64` | EXEC | **208** (unstripped) | LaunchAgent CLI (`register`/`unregister`/`status` via `SMAppService`) |
| `permcli` | 135 KB | `x86_64+arm64` | EXEC | **15** | macOS AVFoundation mic/camera permission checker |

### 3.2 Auxiliary / Non-Ported ByteDance & Electron Frameworks (31 Binaries — Reference Only)
These are proprietary ByteDance/Chromium runtime binaries that OpenPICOConnect intentionally replaces with a clean native Linux stack:
- **ByteDance Custom Electron `36.4.0-rs.29`:** `Electron Framework` (368.23 MB), 4 `Helper` apps, `libffmpeg.dylib` (`Lavf61.9.106`), `libEGL`/`libGLESv2`/`libvk_swiftshader`, `chrome_crashpad_handler`, `Squirrel`/`Mantle`/`ReactiveObjC`/`ShipIt`.
- **ByteDance UI/Net/Telemetry/Security SDKs (Omitted from Clean-Room Linux Rebuild):** `lynx.framework` (62.6 MB), `RenderkitMacOS.framework` (Flutter embedder, 33.0 MB), `libsscronet.dylib` (16.6 MB), `libMetaSecML.dylib` (9.6 MB), `libcapture_service_client.dylib` (6.6 MB + `hydra_crosscpp.metallib`), `Parfait.framework` (`v1.5.6.4` & `v1.4.4.1` + `parfait_crash_handler`).
- **Node `node_modules/` Native Addons (5 Mach-O):** `images` (`darwin-{x64,arm64}-binding.node`), `node-unix-socket` (Rust N-API), `@byted-service/fnv` (Rust N-API).

### 3.3 Core Third-Party Dependencies Found in Native PICO Binaries
`Boost` (`asio`, `interprocess`, `container`, `format`), `Google Protobuf` (full descriptor runtime), `libusb-1.0`, `nlohmann/json`, `spdlog` + `fmt`, `libbz2` + `bspatch`.

---

## 4. macOS -> Linux Subsystem Mapping Matrix

| Subsystem | macOS `v20.6.7.8` Mechanism | Linux OpenPICOConnect Primary Target | Linux Fallback / Alternative | Host Readiness (`devbox`) |
|---|---|---|---|---|
| **Service Lifecycle** | `LaunchAgent` (`SMAppService`) + `ps_server_wrapper.sh` | `systemd --user` service unit | Direct foreground CLI daemon | Ready (`systemd 259`) |
| **LAN Discovery (mDNS)** | Bonjour `dns_sd` (`_picoxrss2._tcp`) | Avahi D-Bus (`org.freedesktop.Avahi`) or `libavahi-client` | Standalone RFC 6762 UDP mDNS socket / Rust `mdns-sd` | `avahi-daemon` running; `libdbus`/`sd-bus` **DEV READY** (`libavahi-client` runtime-only) |
| **UDP Broadcast / TCP3 / UDP2** | `libps_base` (`boost::asio`) | Linux sockets (`boost::asio` / `tokio`) filtered to physical LAN NICs | — | `libboost1.90-dev` **DEV READY** |
| **Wired USB / AOA (`USB2`)** | `libusb-1.0.0.dylib` + IOKit | Linux `libusb-1.0` (or direct `usbfs` / Rust `nusb`) + `udev` `uaccess` rules | `adb forward` / `adb reverse` (`adb 1.0.41` installed) | `libusb-1.0.so.0` runtime-only; `/usr/include/linux/usbdevice_fs.h` **DEV READY** |
| **Local Client <-> Daemon IPC** | Unix Domain Socket / LocalStream + `boost::interprocess` SHM | Linux Unix Domain Socket (`$XDG_RUNTIME_DIR/openpico/`) + POSIX SHM / `memfd` | Localhost TCP loopback | **DEV READY** |
| **Desktop Capture** | `ScreenCaptureKit` (`SCStream` / `IOSurface`) | **Wayland:** XDG Portal `ScreenCast` (D-Bus) -> PipeWire DMA-BUF stream | **X11:** `XShm` + `XDamage` + `XRandR` | Portal + `libpipewire-0.3-dev` + full X11 dev **DEV READY** |
| **Virtual Displays** | `CGVirtualDisplay` private CoreGraphics API | Wayland Portal virtual monitor (`ScreenCast` virtual source) | Kernel `vkms` virtual output / X11 virtual randr output | Compositor-dependent (risk `R-03`) |
| **Hardware Video Encoding** | `VideoToolbox` (H.264 / HEVC / Main10) + `Av1Parser` | Pluggable per-GPU backend: **NVENC** (NVIDIA), **VA-API** (AMD/Intel), **Vulkan Video** (cross-vendor) | Software `libx264` / `libx265` / `libsvtav1` / OpenH264 | **LIVE VERIFIED** on RTX 3060 + AMD iGPU (see §5) |
| **Virtual Audio (Speaker & Mic)** | CoreAudio HAL plugins (`PicoVirtualSpeaker/Microphone.driver` + SHM) | **PipeWire** native virtual sink & virtual source (`libpipewire-0.3`) + host mirror | PulseAudio compat via `pipewire-pulse` (`libpulse-dev`) | `libpipewire-0.3-dev` 1.6.2 & `libpulse-dev` **DEV READY** |
| **Input Injection & Cursor** | `CGEvent` / HID + `PollMouseCursorStyle` | **Wayland:** XDG Portal `RemoteDesktop` + `libei-1.0` + `SPA_META_Cursor` | `/dev/uinput` (`rw-` ACL!) & **X11:** `XTest` / `XFixes` | `libei-dev` 1.5, `libevdev-dev`, `/dev/uinput` `rw-`, `libxtst-dev` **DEV READY** |
| **Clipboard Sync** | macOS `NSPasteboard` (`GetClipboardChangeCount`) | Wayland `xdg-desktop-portal` `Clipboard` / `wlr-data-control` | X11 `XFixes` selection notifications | `libdbus`/`gio`/`libxfixes-dev` **DEV READY** |
| **Desktop UI & System Tray** | Electron 36 + React 18 + Semi-UI + Lynx/Renderkit | Lightweight native Linux GUI / Tauri 2 (GTK3 + WebKitGTK 4.1) / Local Web UI + AppIndicator Tray + CLI | — | `libgtk-3-dev`, `libwebkit2gtk-4.1-dev`, `libayatana-appindicator3-dev`, `node 24`/`pnpm 11` **DEV READY** |

---

## 5. Verified Linux Host Capability Baseline (`devbox`, `VERIFIED_ENV`)

### 5.1 Hardware & Dual-GPU Live Hardware Encode Matrix

- **OS / CPU / RAM:** Ubuntu 26.04.1 LTS (`resolute`), Kernel `7.0.0-48-generic`, AMD Ryzen 7 9700X (8C/16T, AVX2 + AVX-512), 52 GiB RAM, Wi-Fi 7 (`wlp7s0`, `192.168.1.5/24`), active GNOME Wayland (`wayland-0` + Xwayland `:0`), PipeWire `1.6.2` (`48000 Hz`, default quantum `1024`), `avahi-daemon` running, `fallw1nd` has `rw-` ACLs on `/dev/uinput` and `/dev/dri/*`.

| PCI / Node | Device | Driver / Stack | Live Encode Verification (`ffmpeg 8.0.1`) |
|---|---|---|---|
| `01:00.0` (`/dev/dri/renderD128`) | **NVIDIA GeForce RTX 3060 12 GiB** (GA106 Ampere, primary display) | NVIDIA `595.112.07`, CUDA 13.2 runtime (`libnvidia-encode.so.1`, `libcuda.so.1`) | `h264_nvenc`: **PASS** · `hevc_nvenc`: **PASS** · `h264_vulkan`: **PASS** · `hevc_vulkan`: **PASS** · `av1_nvenc`: **UNSUPPORTED** · VA-API: **UNSUPPORTED** |
| `0d:00.0` (`/dev/dri/renderD129`) | **AMD Granite Ridge Radeon iGPU** | Mesa `26.0.8` (`radeonsi_drv_video.so`, `libvulkan_radeon.so`) | `h264_vaapi`: **PASS** · `hevc_vaapi`: **PASS** · `h264_vulkan`: **PASS** · `av1_vaapi`: **UNSUPPORTED** |
| CPU | **Ryzen 7 9700X** (16T, AVX-512) | FFmpeg `8.0.1` | `libx264`: **PASS** · `libx265` (8/10/12b): **PASS** · `libsvtav1` (2.3.0): **PASS** · `libopus`: **PASS** |

### 5.2 Toolchain & Dev Header Readiness Summary

- **Zero-Friction Ready (`DEV READY`):**
  - **Compilers/Build:** `g++ 15.2.0` (C++23/26), `cmake 4.2.3`, `ninja 1.13.2`, `pkg-config 2.5.1`, `rustc`/`cargo 1.93.1`, `node 24.20` / `pnpm 11.22` / `bun 1.4.3`, `python3 3.14.4` / `uv 0.12.5`, `vcpkg`, `gdb`/`perf`/`strace`/`renderdoc`.
  - **Local Protobuf + Abseil:** `protoc 29.3` + `libprotobuf.a` + full static Abseil under `~/.local/share/protobuf-29.3` (pass `-DCMAKE_PREFIX_PATH=/home/fallw1nd/.local/share/protobuf-29.3`).
  - **Linux System Headers:** `libvulkan-dev` 1.4.341 (**with `/usr/include/vk_video/vulkan_video_codec_{h264,h265,av1}std_{encode,decode}.h`**), `libva-dev` 2.23, `libdrm-dev`, `libgbm-dev`, `libegl-dev`, `libpipewire-0.3-dev` 1.6.2, `libpulse-dev`, `libasound2-dev`, `libsamplerate0-dev`, `libwayland-dev` + `wayland-protocols`, `libei-dev` 1.5, `libevdev-dev`, `libudev-dev`, `libdbus-1-dev` / `gio-2.0` / `libsystemd-dev`, full X11 (`XTest`/`XShm`/`XRandR`/`XDamage`/`XFixes`), `libssl-dev` 3.5.5, `libcurl4-gnutls-dev`, `libuv1-dev`, `libboost1.90-dev`, `libgtk-3-dev` + `libwebkit2gtk-4.1-dev` + `libayatana-appindicator3-dev`, `libsdl2-dev`.
- **Gaps Handled via Zero-Sudo FetchContent/Vendoring or Optional Apt:**
  - Runtime `.so` only (no `-dev` headers): `libnvidia-encode.so.1` (use header-only `FFmpeg/nv-codec-headers` + `dlopen`), `libav*` (FFmpeg 8.0.1), `libusb-1.0`, `libopus`, `libavahi-client`, `libgstreamer-1.0`, Qt6/GTK4.
  - Missing (optional apt / FetchContent): `clang`/`clang-format`/`clang-tidy`/`lld`/`libclang-dev`, `rust-clippy`/`rustfmt`, `googletest`, `openxr`/`openvr`, `vainfo`/`vulkan-tools`.
  - **Hardware Note:** No PICO VR headset is currently attached via USB/ADB; Phase 4 verification relies on live GPU encode tests + mock HMD loopback harnesses until Phase 5 hardware testing.
