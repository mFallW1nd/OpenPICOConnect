# ADR-0003: Linux Video, Audio, Capture, Virtual Display & Input Backends

- **Status:** `Accepted`
- **Date:** `2026-12-26`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@docs-architect`, `@unpacker`
- **Related Docs:**
  - KB Specifications: [../kb/06-video-pipeline-and-abr.md](../kb/06-video-pipeline-and-abr.md), [../kb/07-audio-pipeline-and-pipewire.md](../kb/07-audio-pipeline-and-pipewire.md), [../kb/08-capture-display-input-clipboard.md](../kb/08-capture-display-input-clipboard.md)
  - Engineering Design Doc: [../design/0001-openpicoconnect-architecture.md](../design/0001-openpicoconnect-architecture.md)
  - Pitfalls: [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md) (`PIT-GPU-01..02`, `PIT-WAYLAND-01`, `PIT-AUDIO-01`, `PIT-INPUT-01`)
  - Roadmap Phase / Risk: [../ROADMAP.md](../ROADMAP.md) (`Phase 4B`, `Phase 4C`, `R-01`, `R-02`, `R-03`, `R-04`, `R-06`)

---

## 1. Context & Problem Statement

Replacing Apple's tightly integrated macOS media and desktop frameworks (`VideoToolbox`, `Metal`, `IOSurface`, `ScreenCaptureKit`, `CGVirtualDisplay`, `CoreAudio` HAL plugins, `CGEvent`/`EventTap`, `NSPasteboard`) on modern Linux requires addressing four fragmented Linux subsystem realities verified in `LINUX_ENV.md` and `WP-5`–`WP-7`:

1. **Dual-GPU Heterogeneity (`PIT-GPU-01`):** On hybrid hosts like `devbox` (NVIDIA RTX 3060 on `/dev/dri/renderD128` running GNOME Shell + AMD Radeon iGPU on `/dev/dri/renderD129`), NVIDIA supports **NVENC** (`libnvidia-encode.so.1`) and **Vulkan Video** H.264/HEVC (no VA-API, no AV1 on Ampere), while AMD supports **VA-API** (`libva-drm`) and **Vulkan Video** H.264/HEVC (no AV1). Hardcoding `/dev/dri/renderD128` for VA-API fails immediately, and encoding on the wrong GPU forces costly PCIe DMA-BUF readbacks.
2. **Strict HMD Bitstream & ABR Invariants (`PIT-GPU-02`):** PICO's HMD decoder and ABR IDR gate require **4-byte Annex-B `00 00 00 01`**, **0 B-frames**, **closed GOP**, **inline SPS/PPS(/VPS)** on every keyframe, and **strict closed RAP** (`IsClosedRandomAccessPoint` explicitly **rejects HEVC CRA `21`** and scans at most **32 AV1 OBUs**), plus hot bitrate reconfiguration without tearing down the encoder session.
3. **Rootless Audio & Quantum Mismatch (`PIT-AUDIO-01`):** PICO streams uncompressed **48 kHz / 2ch / S16LE** PCM in exact **10.00 ms (`1,920 B`)** chunks with a **0-byte audio wire header**, while host PipeWire defaults to `quantum=1024` (`21.3 ms`). Furthermore, macOS HAL plugins require root installation and cannot capture physical speakers in `"both"` mode — whereas Linux PipeWire can solve both cleanly in userspace if protected against leaving the host muted on crash.
4. **Wayland Security Model vs. X11 Legacy (`R-01`, `R-03`, `R-06`):** Wayland blocks raw screen scraping, global input hooks, and XTest injection. Modern GNOME/KDE/wlroots expose `xdg-desktop-portal` (`ScreenCast`, `RemoteDesktop`, `InputCapture`, `Clipboard`, `GlobalShortcuts`), PipeWire DMA-BUF streams (`SPA_DATA_DmaBuf` + `SPA_META_Cursor`), and **`libei-1.0`** (`libei-dev 1.5.0` pre-installed), while X11 sessions require `XShm`/`XDamage`/`XRandR`/`XTest` and `/dev/uinput`.

---

## 2. Decision Drivers

- **D1 — Zero-Copy Latency Budget (`< 10 ms` encode, `< 20 ms` audio):** Avoid CPU pixel copies on Wayland -> GPU encoder paths; use `GraphicsImageType::VulkanMemoryFd (20002)` already defined in PICO's upstream protobufs.
- **D2 — Compositor-Matched Multi-Vendor GPU Support:** Work seamlessly across NVIDIA, AMD, Intel, and dual-GPU hybrid laptops/desktops with accurate runtime codec capability reporting (`avc`, `hevc`, `hevc10`, `av1`).
- **D3 — Wayland-First with Graceful X11 & Headless Fallbacks:** Every platform backend (`IVideoEncoder`, `IAudioBackend`, `ICaptureBackend`, `IVirtualDisplayBackend`, `IInputBackend`, `IClipboardBackend`, `IGpuMonitorBackend`) must have deterministic mock/synthetic implementations for headless CI.
- **D4 — Crash-Safe Host Restoration:** Never leave the user's Linux desktop muted, trapped on a dead virtual audio sink, or stuck with blanked privacy displays after a `SIGTERM`/`SIGKILL`.
- **D5 — Zero `sudo` Build & Runtime (`Apache-2.0` Clean):** No out-of-tree kernel modules, no missing `libav*-dev` build dependencies, and zero static GPL encoders.

---

## 3. Considered Options

1. **Option A — Pluggable Native Linux Backends per Subsystem (Direct NVENC/VA-API/Vulkan Video + PipeWire Native Nodes + Wayland Portal/DMA-BUF/`libei` + X11/`uinput` Fallbacks)**
   - Drive hardware encoders directly via minimal thin backends (`NvencEncoder` via `dlopen` + MIT `nv-codec-headers`, `VaapiEncoder` via `libva-drm`, `VulkanVideoEncoder` via `VK_KHR_video_encode_*`, permissive BSD `OpenH264`/synthetic SW fallback) with a single Vulkan compute pass for 64-px align, color adjustment, `32×32` AADT warp, and RGB->NV12/P010 CSC.
   - Drive PipeWire directly via `libpipewire-0.3` for virtual `Audio/Sink`, virtual `Audio/Source`, `.monitor` `"both"` capture, and ScreenCast DMA-BUF capture.
   - Drive Wayland input via `RemoteDesktop` + `InputCapture` portals + `libei-1.0`, falling back to `/dev/uinput` (`libevdev`) and X11 `XTest`/`XInput2`.
2. **Option B — FFmpeg (`libavcodec` / `libavfilter`) + GStreamer Pipeline Wrapper**
   - Delegate capture, scaling, encoding, and audio routing to GStreamer (`pipewiresrc`, `nvcodec`, `va`) or `libav*`.
3. **Option C — X11-Only + PulseAudio + `/dev/uinput` Legacy Stack**
   - Target X11/Xwayland (`XShm` + `XTest` + `libpulse`) exclusively.

---

## 4. Decision Outcome

**Chosen Option:** **Option A — Pluggable Native Linux Backends Behind Pure Abstract C++23 Interfaces**.

**Rationale:**
- **Zero-Sudo Immediate Build:** `libpipewire-0.3-dev`, `libvulkan-dev` (with `vk_video` encode headers), `libva-dev`, `libdrm-dev`, `libgbm-dev`, `libei-dev`, `libevdev-dev`, `gio-2.0`, and all X11 `-dev` headers are **already installed** on `devbox`, whereas `libav*-dev` and GStreamer `nvcodec`/`va`/`vulkan` plugins are absent (`LINUX_ENV.md` §5.1).
- **Exact Protocol & Low-Latency Control:** Direct NVENC / VA-API / Vulkan Video control guarantees `B-frames = 0`, `closed_gop = 1`, `disableCRA = 1`, inline SPS/PPS(/VPS), instant `0xBD 0x01` IDR injection, and hot bitrate reconfiguration (`nvEncReconfigureEncoder` / `VAEncMiscParameterRateControl` / `vkCmdControlVideoCodingKHR`) without FFmpeg buffering quirks or GPL contamination.
- **Native Wayland Parity:** Modern Ubuntu/Fedora/KDE desktops default to Wayland where X11-only capture (`Option C`) sees black windows and XTest fails across Wayland surfaces.

### Subsystem Backend Specifications

#### 4.1 Video Preprocessing, Multi-GPU Probing & Hardware Encoders (`libs/media/video`)
1. **Per-Node Runtime Capability Probe (`ProbeSystemEncoders()`):**
   - Scans all `/dev/dri/renderD*` nodes (plus NVIDIA driver presence via `dlopen("libnvidia-encode.so.1")`).
   - Resolves the compositor's primary DRM render node (from Wayland `linux-dmabuf` feedback / EGL device query) and prefers an encoder on the **same GPU** to keep DMA-BUF zero-copy.
   - Only advertises `hevc10` (`VideoBitDepth::k10Bit`) and `av1` (`VideoCodecType::kAv1`) to `CheckIfSupportSuchCodecType` and the UI after verifying actual hardware entrypoint support (e.g., on `devbox` RTX 3060: H.264 + HEVC 8/10-bit = `true`, AV1 = `false`).
2. **Encoder Selection Priority per Render Node:**
   - **NVIDIA GPU:** `NvencEncoder` (`dlopen("libnvidia-encode.so.1")` + `dlopen("libcuda.so.1")` + vendored MIT `nv-codec-headers`; `ULTRA_LOW_LATENCY`, `frameIntervalP=1`, `disableCRA=1`, `repeatSPSPPS=1`, `enableLookahead=0`, `zeroReorderDelay=1`) -> fallback `VulkanVideoEncoder` (`VK_KHR_video_encode_h264/h265`).
   - **AMD / Intel GPU:** `VaapiEncoder` (`libva-drm` DMA-BUF import, `low_power=1`, `ip_period=1`, packed VPS/SPS/PPS headers) -> fallback `VulkanVideoEncoder`.
   - **Headless / CI Fallback:** `SoftwareEncoder` (`OpenH264` `BSD-2-Clause` or deterministic synthetic Annex-B encoder for unit/loopback tests — **never** static GPL `libx264`/`libx265`).
3. **Single-Pass Vulkan GPU Preprocessor:** Imports PipeWire DMA-BUF (`VK_EXT_external_memory_dma_buf`) into Vulkan, applies 64-px desktop alignment, `ImageProcessingParam` (`bright`, `saturation`, `contrast`, `gamma`, `color_mode`), optional `32×32` `MeshUtils` AADT foveated warp (exact Curve 1 & Curve 2 presets from `KB-06` §3), and BGRA -> NV12 / P010 conversion directly into encoder input surfaces.
4. **Strict Post-Encode Validation & Linux `TCP_INFO` ABR:** Every encoded keyframe is verified via `IsClosedRandomAccessPoint()` before releasing the 3-state ABR IDR gate (`0=NORMAL`, `1=AWAITING_IDR`, `2=IDR_IN_FLIGHT`). Unlike macOS's stubbed `PollTcpInfo`, Linux populates all 40 bytes of `TcpInfoSnapshot` via `getsockopt(IPPROTO_TCP, TCP_INFO)` (`tcpi_rtt`, `tcpi_unacked * tcpi_snd_mss`, `tcpi_bytes_sent`, `tcpi_snd_cwnd * tcpi_snd_mss`, `tcpi_snd_wnd`, `tcpi_bytes_retrans`, `tcpi_retransmits`), powering all 52 ABR keys at `50 ms` ticks alongside the 40-B `"PUPB"` UDP probe.

#### 4.2 Audio Engine (`PipeWireAudioBackend` — `libs/media/audio`)
1. **Userspace Virtual Nodes (`libpipewire-0.3` on 1 RT `pw_thread_loop`):**
   - **Virtual Speaker:** `pw_stream` (`PW_DIRECTION_INPUT`, `media.class="Audio/Sink"`, `node.name="pico_virtual_speaker"`, `node.description="PICO Virtual Speaker"`, `48000 Hz`, `2 ch`, `S16_LE`, `node.latency="480/48000"`, `node.force-quantum="480"`, `node.virtual="true"`, `node.always-process="true"`, `priority.session="100"`). Lock-free SPSC repacketizer guarantees exact **`1,920 B` (`480` frames = `10.00 ms`)** wire chunks regardless of active PipeWire quantum (`PIT-AUDIO-01`).
   - **Virtual Microphone:** `pw_stream` (`PW_DIRECTION_OUTPUT`, `media.class="Audio/Source"`, `node.name="pico_virtual_microphone"`, `node.description="PICO Virtual Microphone"`, `48000 Hz`, `2 ch`, `S16_LE`, `node.latency="480/48000"`, `node.always-process="true"`). `on_process` pulls from `AudioJitterBufferSimple` (`1,000 ms` startup holdoff, `[40..150] ms` adaptive target, Hann fade-in/crossfade + progressive smooth mute + 50 Hz 1-pole HPF PLC) and applies `mic`/`micVolume` (`[0.0, 1.0]`).
2. **Full `"hmd"` / `"pc"` / `"both"` Routing Parity:**
   - `"hmd"`: switch PipeWire `default` metadata `default.configured.audio.sink` to `pico_virtual_speaker`.
   - `"pc"`: restore physical sink, stop speaker capture.
   - **`"both"` (Beats macOS!):** keep user's physical sink as default AND open a capture `pw_stream` with `PW_KEY_STREAM_CAPTURE_SINK="true"` tapping the physical sink's `.monitor` ports (explicitly guarding against ever tapping `pico_virtual_speaker`!).
3. **3-Tier Fallback & 3-Layer Crash Safety:** Never record `pico_virtual_*` in history. Fallback tiers: (1) USB/Bluetooth/headset -> (2) internal PCI speaker/mic -> (3) any non-PICO node. Crash safety: **(L1)** restore `pw_metadata` before `pw_stream_destroy()` on clean exit/`SIGTERM`; **(L2)** PipeWire auto-destroys virtual nodes immediately on `SIGKILL`; **(L3)** persist prior defaults in `$XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json` and auto-recover on next daemon boot.

#### 4.3 Desktop Capture, Virtual Displays & Privacy (`libs/capture`)
1. **Wayland Primary (`PortalPipeWireCapture`):** D-Bus `org.freedesktop.portal.ScreenCast` (`CreateSession` -> `SelectSources` with `persist_mode=2` restore token saved in `$XDG_STATE_HOME/openpicoconnect/portal_tokens.json` -> `Start` -> `OpenPipeWireRemote`) + `libpipewire-0.3` `pw_stream` negotiating `SPA_DATA_DmaBuf` (`BGRx`/`BGRA`) -> exported as **`GraphicsImageType::VulkanMemoryFd (20002)`** (fallback `SPA_DATA_MemFd`). Reads `SPA_META_Cursor` directly from stream metadata (**0 polling overhead**) to map cursor styles `0..11` (and preserves `1 s` `DetectMouseLost`).
2. **X11 Fallback (`X11ShmCapture`) & CI (`SyntheticTestCapture`):** `XShmGetImage` + `XDamage` + `XFixesGetCursorImage` (`50 ms` poll) on X11; synthetic 60/90 Hz RGBA pattern generator on headless CI. Preserves `7`-slot ring, `fps+5` headroom, `500 ms` resize cooldown, `220 ms` restart coalescing, and `< 0.5 px` scale-jitter suppression.
3. **Virtual Displays & Layout (`IVirtualDisplayBackend`):**
   - Primary (Wayland): `org.freedesktop.portal.ScreenCast` `source_type = VIRTUAL (4)` / GNOME `org.gnome.Mutter.DisplayConfig` virtual monitors (and `wlr-output-management-unstable-v1` on wlroots); Secondary (Universal/Headless): Linux kernel `VKMS` `configfs` virtual connectors (Kernel 6.14+/7.0); Fallback (X11): `XRandR` virtual CRTC/mode.
   - Preserves max **3** virtual displays (`"PICO Streaming Display 0..2"`), 4 exact 16:9 HiDPI logical modes (`1280×720@2x` .. `1920×1080@2x`), `object_id = did | (type << 48)`, `[50, 100, 200] ms` readiness probes, `10 s` timeout, and exact pure-geometry `NormalizeDisplays` (`w1=1.0, w2=1.0`).
   - **Privacy Screen (`SetPrivacyForDisplay`):** Rejects `state == 2` on primary display; X11 applies zeroed `XRRSetCrtcGamma` LUTs (`state=1`) / clone (`state=2`); Wayland applies fullscreen opaque black surface / compositor brightness dim; guaranteed unconditional restore on disconnect/`Finalize()`.

#### 4.4 Input Injection, HMD Control, Clipboard & GPU Monitor (`libs/capture`)
1. **Input Injection & Capture (`IInputBackend`):**
   - **Wayland Primary (`LibeiInputBackend`):** `org.freedesktop.portal.RemoteDesktop` (HMD->PC injection via `ei_device_pointer_absolute`, `ei_device_pointer`, `ei_device_scroll_discrete/delta`, `ei_device_keyboard`) + `org.freedesktop.portal.InputCapture` (PC->HMD seamless edge barriers + keyboard capture) + `org.freedesktop.portal.GlobalShortcuts` (`Ctrl+Alt+K` -> `UnConnectJsonCommandEvent`).
   - **Fallback (`UinputInputBackend` / `XTestInputBackend`):** `/dev/uinput` via `libevdev` (already user `rw-` on `devbox`!) and `XTest`/`XInput2` on X11.
   - **Keycode Simplification (`WP-7` §9):** Compose WP-7 Table B (`144` `AKEYCODE_* -> macVK`) + Table A (`119` `macVK -> evdev`) at compile time into a direct **`AKEYCODE_* -> Linux evdev`** lookup table + JP(`14`)/DE(`6`)/UK(`1`) layout overrides (queried via `libxkbcommon`/XKB) + outgoing `g_6e088` numpad normalization (`71..82`). Zero double-hop translation! Preserves anti-echo (`0x91c0`), `Super+Q` suppression, `500 ms` multi-click, `500 ms / 100 ms` key-hold repeat, `KBD_FIX` stuck-key bitsets + `type=0` reset, `8 ms / >=3 px` mouse coalescing, and `60 ms / 350 ms` scroll debounce.
2. **Clipboard (`IClipboardBackend`):** Wayland `org.freedesktop.portal.Clipboard` / `ext-data-control-v1` + X11 `XFixes` selection change counter (preserving `1 MB` cap, priority `image/png -> text/html -> application/rtf -> text/plain`, and echo-suppression guard `ou`).
3. **GPU Monitor (`IGpuMonitorBackend`):** `dlopen("libnvidia-ml.so.1")` (3D, encode, VRAM utilization on NVIDIA) + `/sys/class/drm/card*/device/gpu_busy_percent` & `mem_info_vram_*` on AMD/Intel, fixing macOS's `MonitorDummy` stub.

### Positive Consequences
- True zero-copy Wayland capture -> Vulkan CSC/AADT -> NVENC/VA-API/Vulkan Video encode path.
- Full `"both"` audio output mode and real GPU utilization metrics — exceeding macOS `v20.6.7.8` capabilities!
- Zero kernel modules, zero `sudo` at runtime, and 100% deterministic CI testing via `SyntheticTestCapture`, `NullAudioBackend`, `MockInputBackend`, and `SoftwareEncoder`.

### Negative Consequences / Trade-Offs
- Maintaining 3 hardware encoder backends (NVENC, VA-API, Vulkan Video) plus Wayland & X11 capture/input backends increases implementation surface area in Phase 4B/4C.
- Wayland virtual monitor APIs vary across compositors (Mutter vs KWin vs wlroots).

### Mitigations & Pitfalls to Track
- Isolate each backend into its own `.cc` file behind narrow abstract interfaces (`IVideoEncoder`, `ICaptureBackend`, `IVirtualDisplayBackend`, `IInputBackend`) with CMake feature detection (`OPENPICO_HAS_VAAPI`, `OPENPICO_HAS_VULKAN`, `OPENPICO_HAS_PIPEWIRE`, `OPENPICO_HAS_LIBEI`, `OPENPICO_HAS_X11`).
- Use `persist_mode=2` restore tokens (`PIT-WAYLAND-01`) so Wayland users approve `ScreenCast` once instead of every reconnect.
- Track `PIT-GPU-01`, `PIT-GPU-02`, `PIT-WAYLAND-01`, `PIT-AUDIO-01`, `PIT-INPUT-01` in [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md).

---

## 5. Detailed Option Comparison

| Criterion | Option A: Native Pluggable Backends | Option B: FFmpeg + GStreamer Wrapper | Option C: X11-Only + PulseAudio + `uinput` |
|---|---|---|---|
| **Wire Compatibility** | **100%** (strict closed-RAP, 0 B-frames, 1920B PCM, `20002` FD) | Medium (harder to guarantee `disableCRA`, exact IDR timing & 0-frame buffering) | 100% wire, broken on Wayland UX |
| **Latency / Performance** | **Optimal** (zero-copy DMA-BUF, RT PipeWire SPSC) | Good, but extra GStreamer pipeline/pad buffering | Poor on Wayland (Xwayland cannot capture native Wayland windows) |
| **Linux Distro / GPU Portability** | **Excellent** (NVIDIA/AMD/Intel, GNOME/KDE/wlroots/X11) | Fragile (distro GStreamer `nvcodec`/`va` plugin availability varies wildly) | Poor (Ubuntu/Fedora/GNOME/KDE default to Wayland) |
| **Host Build Friction (`LINUX_ENV`)** | **Zero** (all headers pre-installed; `dlopen` NVENC/NVML) | **Blocked** (`libav*-dev` & `libgstreamer*-dev` missing on `devbox`) | Low |
| **Testability (Headless / Mock HMD)** | **Excellent** (clean mock/synthetic backend per interface) | Harder (opaque GStreamer pipeline internals) | Medium |
| **Maintenance Cost** | Medium (well-isolated per-backend files) | Medium (plugin version drift across distros) | Low, but obsolete on Wayland |

---

## 6. Verification & Rollback Plan

- **Verification Criteria:**
  1. **Live Dual-GPU Encode Test on `devbox`:** Encode 60 synthetic frames on RTX 3060 (`NVENC` & `Vulkan Video` H.264/HEVC) and AMD iGPU (`VA-API` H.264/HEVC); assert 100% pass `IsClosedRandomAccessPoint()` on IDR frames, `0` B-frames, `4`-byte Annex-B start codes, hot `UpdateBitrate` succeeds without session restart, and `ProbeSystemEncoders()` accurately reports AV1=`false` on both nodes.
  2. **Live PipeWire Audio Test on `devbox`:** Create `pico_virtual_speaker` + `pico_virtual_microphone`, feed 440 Hz sine PCM, verify exact `1,920 B` chunks, test `"hmd"`/`"pc"`/`"both"` routing, kill test process via `SIGKILL` and verify startup recovery restores original default sink from `audio_restore.json`.
  3. **Input & Display Unit Tests:** 100% golden verification of composed `AKEYCODE -> evdev` + JP/DE/UK + `g_6e088` tables, `NormalizeDisplays` geometry, and `PortalPipeWireCapture` / `X11ShmCapture` / `SyntheticTestCapture` smoke tests.
- **Reversibility:** Every hardware/OS backend is strictly behind a virtual interface and selected by a runtime factory (`CreateBestEncoder`, `CreateCaptureBackend`, `CreateInputBackend`). Adding or replacing a backend (e.g., adding Intel QSV or switching primary NVIDIA path from NVENC to Vulkan Video) requires zero changes to `libs/protocol`, `daemons/server`, or `apps/`.
