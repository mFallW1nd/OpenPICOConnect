<p align="center">
  <img src="packaging/icons/openpico-connect.svg" width="84" height="84" alt="OpenPICOConnect Logo" />
</p>

<h1 align="center">OpenPICOConnect</h1>

<p align="center">
  <strong>Native Linux client, daemon &amp; SteamVR driver for PICO Space Pro</strong><br />
  4K@90fps HDR10/AV1 desktop &amp; SteamVR PCVR streaming, built-in VRCFT OSC, DP-VR direct mode, PipeWire audio &amp; Wayland Smart Type/PCH — 100% wire-compatible with stock PICO Connect (v20.6.7 &amp; v10.6; also compatible with PICO 4 Ultra / PICO 4 / PICO Neo3).
</p>

<p align="center">
  <strong>English</strong> | <a href="README.zh-CN.md">简体中文</a> | <a href="llms.txt">llms.txt</a>
</p>

<p align="center">
  <a href="https://github.com/mFallW1nd/OpenPICOConnect/actions/workflows/ci.yml"><img src="https://github.com/mFallW1nd/OpenPICOConnect/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache--2.0-blue.svg" alt="License: Apache-2.0" /></a>
  <img src="https://img.shields.io/badge/Platform-Linux%20(Wayland%20%2F%20X11)-2ea44f.svg" alt="Platform: Linux (Wayland / X11)" />
  <img src="https://img.shields.io/badge/Stack-C%2B%2B23%20%2B%20React%2018-00599C.svg" alt="Stack: C++23 + React 18" />
  <img src="https://img.shields.io/badge/Protocol-PICO%20Connect%20v20.6.7%20%2F%20v10.6-529DFF.svg" alt="Protocol: PICO Connect v20.6.7 / v10.6" />
  <img src="https://img.shields.io/badge/Packages-.deb%20%2F%20.rpm%20%2F%20Arch%20%2F%20Nix-282828.svg" alt="Packages: .deb / .rpm / Arch / Nix" />
  <img src="https://img.shields.io/badge/Tests-476%20Passing-08CB6D.svg" alt="Tests: 476 Passing" />
</p>

---

## Screenshots

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/connected-light.png" alt="OpenPICOConnect Connected View (Light Mode)" /><br />
      <sub><strong>Connected Dashboard (Light)</strong> — Frameless 990×600 native GTK3 + WebKitGTK window</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/connected-dark.png" alt="OpenPICOConnect Connected View (Dark Mode)" /><br />
      <sub><strong>Connected Dashboard (Dark)</strong> — Live telemetry, battery &amp; virtual display controls</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/auto-optimize-modal-light.png" alt="One-Click Hardware Auto-Optimize Modal" /><br />
      <sub><strong>One-Click Hardware Auto-Optimize</strong> — GPU, VRAM, encoder, LAN &amp; HMD-aware tuning</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/screenshots/settings-dropdown-light.png" alt="Streaming Settings & Resolution Presets" /><br />
      <sub><strong>Settings &amp; Presets</strong> — Zero-dependency primitives, 35 KB total CSS</sub>
    </td>
  </tr>
</table>

<details>
<summary>View waiting screen screenshot</summary>
<p align="center">
  <img src="docs/assets/screenshots/connect-idle-light.png" width="720" alt="OpenPICOConnect Waiting Screen" />
</p>
</details>

---

## Why OpenPICOConnect?

PICO Connect officially supports Windows and macOS only. **OpenPICOConnect** is a clean-room, open-source Linux host built primarily for **PICO Space Pro** (`swan`, `PICO Connect v20.6.7.8`) — and also wire-compatible with **PICO 4 Ultra**, **PICO 4**, and **PICO Neo3** — working out of the box with the **unmodified stock PICO Connect app** preinstalled on PICO headsets.

| Feature | Official PICO Connect (macOS / Windows) | OpenPICOConnect (Linux) |
|---|---|---|
| **Headset Compatibility** | Stock PICO Connect headset app | **Stock PICO Connect headset app** (zero sideloading, zero root, zero ADB hacks) |
| **Linux Support** | None | **Native Linux** (Wayland-first + X11 fallback, `systemd --user`, `udev`) |
| **Package & UI Footprint** | `>525 MB` Electron + proprietary frameworks | **`~11 MB` native `.deb` / `.rpm` / Arch `.pkg.tar.zst` / NixOS Flake** (GTK3 + WebKitGTK-4.1, pure React 18, **`32.73 KiB` CSS**, zero Electron) |
| **SteamVR PCVR &amp; Tracking** | Windows-only SteamVR driver | **Native Linux OpenVR 2.x Direct-Mode driver** (`driver_openpico_linux.so`) + One Euro 31-bone hand tracking + **built-in VRCFaceTracking OSC/OSCQuery** + **DP-VR Direct Mode** (`wp_drm_lease_v1` / `VK_KHR_display` / AADT) |
| **4K HDR10 &amp; AV1 Encoding** | VideoToolbox / NVENC / AMF | **CUDA `ARGB` NVENC** (`7.69 ms` 4K HEVC = **130 FPS**, HDR10 HEVC Main10 + NVENC AV1) + **AMD/Intel VA-API** (H.264 / HEVC Main10) + AVX2 10-bit PQ BT.2020 (`3.51 ms` 4K) |
| **Wayland Capture, Virtual Displays &amp; Input** | N/A | **Zero-prompt ScreenCast v5** (`Registry.Register`) + PipeWire 10-bit HDR + **Wayland Virtual Displays** (`SourceType=4` / Hyprland / Sway) + **dual `/dev/uinput` Smart Type** + **Native Wayland PCH** (`InputCapture` + `libei`) |
| **Virtual Audio** | CoreAudio HAL / Windows driver | **Userspace PipeWire** 48 kHz virtual speaker &amp; mic (`hmd`/`pc`/`both` `.monitor`) + crash-safe default restore |
| **One-Click Tuning** | Manual preset selection | **Hardware Auto-Optimize** (`openpico-cli optimize` &amp; GUI modal) grounded in live GPU/VRAM/encoder/LAN/HMD probes |
| **VPN / Clash Compatibility** | Broadcast often lost on TUN VPNs | **Directed subnet LAN broadcasts** (`192.168.x.255:61537`) bypass Clash / Mihomo / WireGuard TUN policy routes |
| **Wireless UX &amp; Privacy** | Cloud SSO + telemetry (`TeaSDK`, `Parfait`) | **Offline-first Guest Mode**, first-time-only trusted wireless reconnect (`trustedDevices`), **zero telemetry**, redacted log export |

---

## Linux Compatibility Matrix ("Works With")

| Category | Status | Details |
|---|---|---|
| **PICO Space Pro (`swan`)** | **Primary Target — Live Verified** | Verified live on Ubuntu Wayland + RTX 3060 + PipeWire + Dual `/dev/uinput` Smart Type + 4K@90fps HEVC 10-bit (stock PICO Connect `v20.6.7`) |
| **Other PICO Headsets** | Protocol-Compatible | **PICO 4 Ultra**, **PICO 4**, **PICO Neo3** (stock PICO Connect `v20.6.x` wire protocol) |
| **Linux Distros** | Native Packages &amp; Flake | **Ubuntu 22.04–26.04** &amp; **Debian 12/13** (`.deb`), **Fedora 40–43** &amp; **openSUSE Tumbleweed** (`.rpm`), **Arch / CachyOS / SteamOS** (`.pkg.tar.zst` &amp; [`PKGBUILD`](packaging/arch/PKGBUILD)), **NixOS** ([`flake.nix`](flake.nix) &amp; `nix/module.nix`) |
| **Compositors &amp; Display** | Live Verified / Supported | **GNOME Wayland** (live-verified on GNOME 49 / Ubuntu 26.04), **KDE Plasma 6**, **Hyprland**, **Sway / wlroots**, **COSMIC**, **X11** (`XShm` / `XRandR` / `XTest`) |
| **GPUs &amp; Encoders** | Live Verified | **NVIDIA** (NVENC H.264 / HEVC 8-bit &amp; 10-bit / AV1 on Ada+ via runtime `dlopen`, verified on RTX 3060), **AMD** (VA-API H.264 / HEVC, verified on RDNA/VCN), **Intel** (VA-API) |
| **Audio &amp; Input** | Live Verified | **PipeWire + WirePlumber** (48 kHz stereo S16LE virtual speaker &amp; mic) · **Dual `/dev/uinput`** (cross-distro `uaccess` + `modules-load.d`) / **`libei`** / **`XTest`** |

---

## 30-Second Quickstart

### Option A: Ubuntu / Debian / Linux Mint / Pop!_OS (`.deb`)

Download the latest `openpicoconnect_*.deb` from [GitHub Releases](https://github.com/mFallW1nd/OpenPICOConnect/releases):

```bash
# 1. Install daemon, CLI, desktop app, SteamVR driver, udev uaccess rules, uinput autoload & systemd unit
sudo apt install ./openpicoconnect_2.0.0_amd64.deb

# 2. Verify GPU encoding, Wayland/PipeWire, clipboard, udev & VPN routing (with live ffmpeg pixel decode)
openpico-cli doctor --deep

# 3. Preview and apply optimal settings matched to your GPU, VRAM, LAN & headset
openpico-cli optimize --dry-run
openpico-cli optimize

# 4. Enable the background daemon and launch OpenPICOConnect from your app launcher (or terminal)
systemctl --user enable --now openpico-server.service
openpico-connect
```

### Option B: Fedora / openSUSE (`.rpm`)

Download the latest `openpicoconnect-*.rpm` from [GitHub Releases](https://github.com/mFallW1nd/OpenPICOConnect/releases):

```bash
# Fedora 40-43
sudo dnf install ./openpicoconnect-2.0.0-1.x86_64.rpm

# openSUSE Tumbleweed
sudo zypper install --allow-unsigned-rpm ./openpicoconnect-2.0.0-1.x86_64.rpm

# Verify, optimize, and launch
openpico-cli doctor --deep
systemctl --user enable --now openpico-server.service
openpico-connect
```

### Option C: Arch Linux / CachyOS / EndeavourOS / SteamOS (`PKGBUILD`)

```bash
# Build & install natively using the included Apache-2.0 Arch PKGBUILD
cd packaging/arch
makepkg -si

# Enable daemon & launch
systemctl --user enable --now openpico-server.service
openpico-connect
```

Then open the stock **PICO Connect** app inside your headset — your Linux PC appears automatically over Wi-Fi or USB.

<details>
<summary><strong>Option D: Build from Source (All Distros), One-Command Deps, Package (.deb / .rpm / .tar.gz) &amp; Tests</strong></summary>

#### 1. Install Dependencies in One Command (`apt` / `dnf` / `pacman` / `zypper`)
```bash
# Auto-detects your distro package manager (use --mode runtime for runtime-only deps)
./packaging/scripts/install-deps.sh --dry-run
./packaging/scripts/install-deps.sh --mode build --yes
```

#### 2. Build C++23 Daemon, CLI &amp; Native Desktop Shell
```bash
cmake --preset release
cmake --build --preset release -j"$(nproc)"
```

#### 3. Build Frontend UI (`ui/dist/`)
```bash
cd ui
pnpm install --frozen-lockfile
pnpm build
cd ..
```

#### 4. Run Locally Without Installing
```bash
# Self-check + one-click hardware auto-optimize
./build/release/apps/cli/openpico-cli doctor --deep
./build/release/apps/cli/openpico-cli optimize --dry-run

# Terminal 1: Start background streaming daemon (/tmp/pico_connect_pipe)
./build/release/daemons/server/openpico-server

# Terminal 2: Launch native frameless 990x600 GTK3 + WebKitGTK desktop client
./build/release/apps/desktop_shell/openpico-connect --ui-dir ui/dist
```

#### 5. System Integration &amp; Distributable Packaging (`.deb` / `.rpm` / `.tar.gz`)
```bash
# Install udev uaccess rules (30 PICO USB VID/PIDs + /dev/uinput), modules-load.d, systemd --user unit & .desktop entry
./packaging/scripts/install-system-integration.sh --dry-run
./packaging/scripts/install-system-integration.sh

# Build .deb, .tar.gz, and/or .rpm packages via CPack
cmake --preset release -B build/pkg -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build/pkg -j"$(nproc)"
(cd build/pkg && cpack -G "TGZ;DEB")   # Debian / Ubuntu
(cd build/pkg && cpack -G "RPM")       # Fedora / openSUSE (requires rpm-build)
```

#### 6. Test Suites, Sanitizers &amp; Lint Gates (`407` Automated Tests)
```bash
# Unified CI gate (--quick: lint + debug + UI; --full: lint + 4 C++ presets + UI + smoke + CPack)
./scripts/ci.sh --quick
./scripts/ci.sh --full

# Or run individual gates (GCC 14/15 & Clang 18 clean under -Werror):
for preset in debug release asan-ubsan tsan; do
  cmake --preset "$preset"
  cmake --build --preset "$preset" -j"$(nproc)"
  ctest --preset "$preset" --output-on-failure
done
(cd ui && pnpm typecheck && pnpm lint && pnpm format:check && pnpm test -- --run && pnpm build)
./scripts/lint.sh
```
</details>

---

## Frequently Asked Questions (FAQ)

### Is there an official Linux version of PICO Connect for PICO Space Pro?
No. PICO officially ships PICO Connect host software only for Windows and macOS. **OpenPICOConnect** is an independent, Apache-2.0 clean-room Linux host implementation built primarily for **PICO Space Pro** (`swan`) — and wire-compatible with PICO 4 Ultra / PICO 4 / PICO Neo3 — speaking the exact `PICO Connect v20.6.7` protocol natively on Linux.

### How do I connect PICO Space Pro to Linux (Ubuntu / Wayland)?
Install OpenPICOConnect (`.deb` or source build), start `openpico-server.service` and `openpico-connect`, ensure your Linux PC and **PICO Space Pro** (or PICO 4 Ultra / PICO 4) are on the same LAN (or connected over USB-C), and open the stock PICO Connect app inside the headset. Approve the one-time wireless pairing prompt (remembered automatically in `general.trustedDevices`), grant the GNOME ScreenCast portal share dialog once (saved via `persist_mode=2`), and your desktop streams at up to 4K@90fps HEVC 10-bit with PipeWire audio and Wayland Smart Type input.

### Do I need to install or sideload anything on my PICO headset?
No. OpenPICOConnect is 100% wire-compatible with the **unmodified, preinstalled PICO Connect app** on PICO OS (`v20.6.x`). No APK sideloading, developer mode, ADB forwarding, or headset root is required.

### Does PICO Smart Type (mouse &amp; keyboard control) work on Wayland?
Yes. On Wayland (verified on GNOME 49 / Ubuntu 26.04), OpenPICOConnect avoids XWayland `XTest` traps by creating two dedicated `libinput`-recognized `/dev/uinput` virtual devices — a clean keyboard (`EV_KEY`) and an absolute pointer (`EV_ABS` + scroll wheel, no `REL_X/Y`) — paired with `ToggleVirtualKeyboardEvent` handling, `/dev/uinput` `uaccess` udev rules, and dynamic `SPA_META_Cursor` compositing.

### Why can't my PICO headset discover my Linux PC when using Clash / VPN / TUN?
Many Linux proxy/VPN clients (such as Clash / FlClash / Mihomo or WireGuard TUN setups) install policy routing rules that capture `255.255.255.255:61537` UDP discovery broadcasts and route them into the virtual TUN interface instead of your physical LAN/Wi-Fi adapter. OpenPICOConnect enumerates active physical `IFF_BROADCAST` interfaces and transmits directed subnet broadcasts (e.g., `192.168.1.255:61537`) alongside `255.255.255.255`, while `openpico-cli doctor` detects active TUN route hijacks automatically.

### How does OpenPICOConnect handle NVIDIA NVENC vs AMD VA-API?
At runtime, OpenPICOConnect probes every `/dev/dri/renderD*` node plus `libnvidia-encode.so.1` via `dlopen` (zero proprietary compile-time SDK required). On NVIDIA GPUs (including dual-GPU NVIDIA + AMD laptops/desktops), it selects native CUDA `ARGB` GPU color-space conversion into NVENC with BT.709 Full-Range VUI, 250 ms VBV, and Spatial AQ (`7.69 ms` 4K HEVC on RTX 3060); on AMD and Intel GPUs, it uses native `libva-drm` VA-API hardware encoding. Production builds never silently fall back to fake software encoders.

---

## Architecture

```mermaid
flowchart TB
    subgraph HMD["PICO VR Headset (Unmodified Stock PICO Connect App)"]
        HMD_NET["Wi-Fi LAN (Avahi _picoxrss2._tcp + Directed UDP 61537 + TCP3/PRC1 + UDP2)"]
        HMD_USB["Wired USB-C (libusb-1.0 USB2 Bulk, 30 PICO VID/PIDs + udev)"]
    end

    subgraph DAEMON["openpico-server (Linux Streaming Daemon, ~8.5 MB)"]
        DISC["openpico::protocol_discovery (Avahi, UDP 61537, ManualServer, ClockSync, USB 5s Grace)"]
        TRANS["openpico::base (TCP3/PRC1, UDP2, USB2 dlopen, LocalStream, Domain SCM_RIGHTS)"]
        RPC["openpico::protocol_rpc (ps_rpc Envelope, Bare Switch, EventStream 0x20C9)"]
        VENC["openpico::media_video (CUDA ARGB NVENC / VA-API + BT.709 VUI + 7 TLVs + 52-Key ABR)"]
        AUD["openpico::media_audio (PipeWire Virtual Sink/Source + 0-B PCM + Adaptive JB/PLC)"]
        TRANS --- DISC
        TRANS --- RPC
        TRANS --- VENC
        TRANS --- AUD
    end

    subgraph DESKTOP["openpico::capture_core (libopenpico_connect_core.so, 44 C ABI) + openpico::client_sdk"]
        CAP["Capture & Virtual Displays (ScreenCast v5 + PipeWire / X11 + Sealed 4-Slot memfd IPC)"]
        INP["Input & Clipboard (Dual /dev/uinput / libei / XTest + Keymaps + wl-clipboard)"]
        IPC_CLI["PICOConnectExternal (/tmp/pico_connect_pipe + frames.sock)"]
        CAP --> IPC_CLI
        INP --> IPC_CLI
    end

    subgraph APPS["Desktop Client & CLI"]
        GUI["openpico-connect (Frameless 990x600 GTK3 + WebKitGTK-4.1) + Pure React 18 UI"]
        CLI["openpico-cli (doctor --deep, optimize, status, config, logs export)"]
    end

    HMD_NET <--> TRANS
    HMD_USB <--> TRANS
    IPC_CLI <--> TRANS
    GUI <--> IPC_CLI
    CLI <--> TRANS
```

---

## Engineering Documentation & Knowledge Base

### Governance, Architecture & Quality Gates
| Document | Purpose |
|---|---|
| [docs/ROADMAP.md](docs/ROADMAP.md) | 5-phase engineering roadmap, dependency DAG, risk register, 6 permanent quality gates, and reusable `v20.7.x+` upgrade playbook |
| [docs/PROGRESS.md](docs/PROGRESS.md) | Live phase, work-package &amp; 14-module tracker, feature parity matrix, and verified test ledger (`371` tests) |
| [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) | C++23 / TypeScript / Protobuf standards, sanitizers, OSS license gate (§9), and 6 Permanent Structural Quality Gates (`QG-1`..`QG-6`) |
| [docs/PITFALLS_AND_GOTCHAS.md](docs/PITFALLS_AND_GOTCHAS.md) | Battle-tested troubleshooting catalog (`PIT-RE-*`, `PIT-BUILD-01..10`, `PIT-WIRE-01..11`, `PIT-IMPL-01..26`) |
| [docs/RSI_LOG.md](docs/RSI_LOG.md) | Blameless real-hardware postmortem, before/after KPI benchmarks, and Recursive Self-Improvement ledger |
| [docs/design/0001-openpicoconnect-architecture.md](docs/design/0001-openpicoconnect-architecture.md) | Master C++23 modular architecture, subsystem interfaces &amp; implementation DAG |
| [docs/adr/0001-tech-stack-and-oss-reuse.md](docs/adr/0001-tech-stack-and-oss-reuse.md) · [0002](docs/adr/0002-process-ipc-and-wire-compatibility.md) · [0003](docs/adr/0003-linux-video-audio-capture-input-backends.md) · [0004](docs/adr/0004-desktop-ui-shell-and-ipc-contract.md) · [0005](docs/adr/0005-testing-conformance-lint-and-packaging.md) | Five accepted Architecture Decision Records (`ADR-0001` .. `ADR-0005`) |

<details>
<summary><strong>Protocol Engineering Knowledge Base (<code>docs/kb/</code> — 11/11 Verified Specifications)</strong></summary>

| Document | Topic | Status |
|---|---|---|
| [docs/kb/README.md](docs/kb/README.md) | Master KB index, citation standards &amp; verification taxonomy | `ACTIVE` |
| [docs/kb/00-re-methodology-and-zword.md](docs/kb/00-re-methodology-and-zword.md) | Reusable extraction, Mach-O slicing, `zword` CLI &amp; Protobuf recovery runbook | `VERIFIED` |
| [docs/kb/01-system-topology-and-linux-map.md](docs/kb/01-system-topology-and-linux-map.md) | macOS -> Linux subsystem mapping matrix &amp; host capability baseline | `VERIFIED` |
| [docs/kb/02-protobuf-and-wire-models.md](docs/kb/02-protobuf-and-wire-models.md) | `26` `ps_rpc` / `service_detector` `.proto` schemas (`0` diffs) &amp; `138` error codes | `VERIFIED` |
| [docs/kb/03-transport-and-usb-aoa.md](docs/kb/03-transport-and-usb-aoa.md) | `TCP3`/`PRC1`, `UDP2`, `USB2` (30-entry allowlist), `LocalStream`/`Domain` &amp; SHM | `VERIFIED` |
| [docs/kb/04-discovery-pairing-clocksync.md](docs/kb/04-discovery-pairing-clocksync.md) | `_picoxrss2._tcp` mDNS, UDP `61537`, `"hmd_"<"xre_"` TCP3, USB 5 s grace &amp; `ClockSync` | `VERIFIED` |
| [docs/kb/05-rpc-and-switch-protocol.md](docs/kb/05-rpc-and-switch-protocol.md) | `ps_rpc::Rpc` envelope, `/tmp/pico_connect_pipe` IPC, bare `Switch*` &amp; `EventStream` (`0x20C9`) | `VERIFIED` |
| [docs/kb/06-video-pipeline-and-abr.md](docs/kb/06-video-pipeline-and-abr.md) | Dynamic/Extension packetizers (7 TLVs), strict closed-RAP, AADT &amp; 52-key ABR | `VERIFIED` |
| [docs/kb/07-audio-pipeline-and-pipewire.md](docs/kb/07-audio-pipeline-and-pipewire.md) | 0-B raw PCM wire, `micVolume 0..100 / 100.0f`, `[40..150] ms` JB + PLC &amp; PipeWire blueprint | `VERIFIED` |
| [docs/kb/08-capture-display-input-clipboard.md](docs/kb/08-capture-display-input-clipboard.md) | `44` C ABI exports, capture, virtual displays, `144+119+10+JP/DE/UK` keymaps &amp; Linux blueprint | `VERIFIED` |
| [docs/kb/09-app-orchestration-and-ui-ipc.md](docs/kb/09-app-orchestration-and-ui-ipc.md) | Main-process lifecycle, `31` JSON events, wire transforms, `111` `window.apis` &amp; `zN` settings | `VERIFIED` |
| [docs/kb/10-sca-oss-bom.md](docs/kb/10-sca-oss-bom.md) | Software Composition Analysis, permissive OSS BOM (`0` copyleft deps) &amp; clean-room frontend | `VERIFIED` |
</details>

---

## Contributing & Community

Contributions, bug reports from diverse Linux distros/compositors/GPUs, and protocol conformance tests are welcome!

- Read [CONTRIBUTING.md](CONTRIBUTING.md) for setup, `./scripts/lint.sh`, `./scripts/ci.sh`, and our clean-room policy.
- Report security issues privately via [SECURITY.md](SECURITY.md).
- See release history in [CHANGELOG.md](CHANGELOG.md).
- If OpenPICOConnect helps you use your PICO headset on Linux, please consider starring the repository on [GitHub](https://github.com/mFallW1nd/OpenPICOConnect).

---

## Legal & Clean-Room Notice

OpenPICOConnect is an **independent, community clean-room implementation** licensed under the [Apache License 2.0](LICENSE). It is not affiliated with, endorsed by, or sponsored by ByteDance or PICO. This repository contains **zero** proprietary ByteDance/PICO binaries, firmware blobs, fonts, or copyrighted UI artwork; all source code, SVG artwork, and protocol implementations are original clean-room work written for interoperability.
