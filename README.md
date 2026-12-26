# OpenPICOConnect

**Open-source, clean-room Linux implementation of the PICO Connect host stack**, delivering byte-accurate wire interoperability with unmodified PICO VR headsets against the **`PICO Connect v20.6.7.8`** (macOS universal CN) protocol baseline.

> **Project Status:** **Phases 1–4 + RSI-1/2 + UI Overhaul + Auto-Optimize + Live-HMD Color/ABR/Trust Polish 100% COMPLETE** (`14/14` modules, **`320` automated tests** [`297` C++ GTests across `Debug`/`Release`/`ASan+UBSan`/`TSan` + `23` Vitest UI tests], `scripts/lint.sh` **7-check gate PASS**) · **Live Real PICO 4 Ultra Interop Verified:** Trusted Wi-Fi Discovery + **4K BT.709 Full-Range NVENC (250 ms VBV/AQ, `>=30–32 Mbps` ABR floor)** + PipeWire Bidirectional Audio + GNOME 49 Wayland Smart Type
> See live tracker: [docs/PROGRESS.md](docs/PROGRESS.md) · RSI Postmortem & KPIs: [docs/RSI_LOG.md](docs/RSI_LOG.md)

---

## Mission & Capabilities

PICO Connect officially ships host software for Windows and macOS, leaving Linux desktops without native low-latency wired (USB) and wireless (LAN/mDNS) VR desktop streaming, virtual displays, bidirectional audio, and session control.

**OpenPICOConnect** delivers:
1. **Protocol-Faithful Interoperability:** Wire-compatible discovery (`_picoxrss2._tcp` Avahi/mDNS + UDP `61537` broadcast + `ManualServer`), transport (`TCP3` with `PRC1` transparent reconnect, `UDP2`, `USB2` direct bulk via dynamic `libusb-1.0` across all `30` PICO VID/PIDs), `ps_rpc` Protobuf control plane (`26` `.proto` schemas, `0` diffs), `PICODynamicExtensionPacket` (7 TLVs) + 52-key ABR, and `48 kHz / 2ch / S16LE` raw PCM (`1,920 B` / 10 ms) audio compatible with unmodified PICO headset clients.
2. **Native Modern Linux Stack:** Wayland-first screen capture (`xdg-desktop-portal` ScreenCast + PipeWire DMA-BUF `20002`, X11 `XShm`/`XDamage` fallback), multi-vendor hardware encoding (NVENC via runtime `dlopen`, VA-API via `libva-drm`, Vulkan Video probe, permissive SW fallback), zero-kernel-module PipeWire virtual audio (`PICO Virtual Speaker` & `PICO Virtual Microphone` with full `"hmd"`/`"pc"`/`"both"` parity + 3-layer crash restore), and `libei`/`/dev/uinput`/`XTest` input injection.
3. **Lightweight, Authentic & Telemetry-Free:** Replaces macOS's `>525 MB` Electron/Lynx/RenderKit wrapper with a frameless `990×600` native C++23 GTK3 + WebKitGTK-4.1 + AppIndicator3 shell (`openpico-connect`, `~9.1 MB`) + pure React 18 & 4 zero-dependency clean-room UI primitives (`34.97 KiB` CSS / `7.50 KiB` gzip, `-94%` vs Semi-UI) + One-Click Hardware Auto-Optimize and `openpico-server` daemon (`~8.5 MB`) — zero cloud SSO, telemetry (`TeaSDK`), crash uploaders (`Parfait`), or anti-abuse (`libMetaSecML`).
4. **Repeatable Upgradeability:** Full binary extraction, `zword`-driven reverse-engineering, and Protobuf descriptor diffing workflow to track upstream PICO Connect releases (`v20.7.x+`) in [docs/ROADMAP.md](docs/ROADMAP.md).

---

## Quickstart (Build, Verify & Run on Linux)

### 1. Build C++23 Core, Daemon, CLI & Desktop Shell
```bash
# Release build (-O3, -Werror, Ninja)
cmake --preset release
cmake --build --preset release
```

### 2. Build Frontend Web UI (`ui/dist/`)
```bash
cd ui
pnpm install
pnpm build
cd ..
```

### 3. Hardware Self-Check & One-Click Auto-Optimize (`openpico-cli`)
```bash
# Quick check (GPU probes, PipeWire, Wayland/Portal, clipboard, udev, VPN route hijack, frames.sock):
./build/release/apps/cli/openpico-cli doctor

# Deep live hardware encode -> forced-IDR -> ffmpeg 4-quadrant RGB pixel-decode check:
./build/release/apps/cli/openpico-cli doctor --deep --json

# Preview or apply One-Click Hardware Auto-Optimize (GPU/VRAM/RAM/encoder/network/HMD-aware):
./build/release/apps/cli/openpico-cli optimize --dry-run
./build/release/apps/cli/openpico-cli optimize [--dry-run] [--json] [--usb] [--hmd "PICO 4 Ultra"]
```

### 4. Start the Streaming Daemon & Desktop UI
```bash
# Terminal 1: Start background streaming daemon (exposes /tmp/pico_connect_pipe)
./build/release/daemons/server/openpico-server

# Terminal 2: Launch native GTK3 + WebKitGTK-4.1 desktop UI (system tray + 990x600 window)
./build/release/apps/desktop_shell/openpico-connect --ui-dir ui/dist

# Optional: Check live daemon status via CLI
./build/release/apps/cli/openpico-cli status --json
```

### 5. Install System Integration (`udev` Rules, `systemd --user`, `.desktop` & Icon)
```bash
# Preview all actions first (dry-run):
./packaging/scripts/install-system-integration.sh --dry-run

# Install 30-VID/PID PICO udev rules (rootless USB access), systemd user unit & desktop entry:
./packaging/scripts/install-system-integration.sh
```

### 6. Build Distributable Packages (`.deb` & `.tar.gz`)
```bash
cmake --preset release -B build/pkg -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build/pkg
(cd build/pkg && cpack -G "TGZ;DEB")
```

### 7. Run Test Suites, Sanitizers & Static Lint Gates
```bash
# Unified local CI gate (--quick: lint + debug + UI; --full: lint + 4 C++ presets + UI + CPack)
./scripts/ci.sh --quick
./scripts/ci.sh --full

# Or run individual gates directly (297 C++ GTests incl. 2-process ffmpeg E2E + 23 UI Vitest):
for preset in debug release asan-ubsan tsan; do
  cmake --preset "$preset"
  cmake --build --preset "$preset"
  ctest --preset "$preset" --output-on-failure
done

(cd ui && pnpm typecheck && pnpm lint && pnpm format:check && pnpm test && pnpm build)

# Repository-wide 7-check hygiene, license, stub, proto, shell, desktop/udev & markdown link gate
./scripts/lint.sh
```

---

## High-Level Architecture

```mermaid
flowchart TB
    subgraph HMD["PICO VR Headset (Unmodified Client)"]
        HMD_NET["Wi-Fi LAN (Avahi mDNS _picoxrss2._tcp + UDP 61537 + TCP3/PRC1 + UDP2)"]
        HMD_USB["Wired USB (libusb-1.0 USB2 Bulk, 30 VID/PIDs + udev)"]
    end

    subgraph DAEMON["openpico-server (Linux Streaming Daemon)"]
        DISC["openpico::protocol_discovery (Avahi, UDP 61537, ManualServer, ClockSync, USB 5s Grace)"]
        TRANS["openpico::base (TCP3/PRC1, UDP2, USB2 dlopen, LocalStream, Domain SCM_RIGHTS)"]
        RPC["openpico::protocol_rpc (ps_rpc Envelope, Bare Switch, EventStream 0x20C9)"]
        VENC["openpico::media_video (NVENC / VA-API / Vulkan / SW + 7 TLVs + 52-Key ABR)"]
        AUD["openpico::media_audio (PipeWire Virtual Sink/Source + 0-B PCM + JB/PLC)"]
        TRANS --- DISC
        TRANS --- RPC
        TRANS --- VENC
        TRANS --- AUD
    end

    subgraph DESKTOP["openpico::capture_core (libopenpico_connect_core.so, 44 C ABI) + openpico::client_sdk"]
        CAP["Capture & Virtual Displays (XDG Portal ScreenCast + PipeWire DMA-BUF / X11 XShm)"]
        INP["Input & Clipboard (XDG RemoteDesktop + libei / uinput / XTest + Keymaps)"]
        IPC_CLI["PICOConnectExternal (/tmp/pico_connect_pipe LocalStream IPC)"]
        CAP --> IPC_CLI
        INP --> IPC_CLI
    end

    subgraph APPS["Desktop UI Shell & CLI"]
        GUI["openpico-connect (Frameless 990x600 GTK3 + WebKitGTK-4.1) + Pure React 18 UI"]
        CLI["openpico-cli (doctor, optimize, status, config, logs export)"]
    end

    HMD_NET <--> TRANS
    HMD_USB <--> TRANS
    IPC_CLI <--> TRANS
    GUI <--> IPC_CLI
    CLI <--> TRANS
```

### Parity Target Baseline

| Upstream Repository | Bundle Version | Branch | Upstream Commit | Role in macOS `v20.6.7.8` |
|---|---|---|---|---|
| `pico_connect_pc_swan` | `20.6.7.8` (CN) | `dev_release_20.6.7` | `c16db5277525338a6772f8ab0367e7f60ce3f998` | Electron desktop UI, preload IPC, N-API addon |
| `streaming_service` | `20.6.7.3` (pkg `2.5.6.7`, CN) | `dev_release_20.6.7` | `73a020a1eab30404365fd3d8252da6864e1a1e50` | Background streaming daemon (`ps_server`), virtual audio HAL |
| `desktop_capture` | `20.6.7.5` (CN) | `dev_release_20.6.7` | `dbd4098fa35a5fb555d1c547c2d54dc451dcdda6` | Capture (`ScreenCaptureKit`), virtual display, input, client SDK |

> **Scope Note:** The macOS `v20.6.7.8` baseline implements desktop/multi-monitor streaming, virtual displays, bidirectional audio, input, clipboard, and HMD session control. All cross-platform `ps_rpc` Protobuf schemas (SteamVR, OpenXR runtime, tracking, MR, passthrough) are compiled into `openpico_proto` and documented in the Knowledge Base for future Linux Monado/WiVRn/OpenXR integration.

---

## Documentation Navigation

### Engineering Governance & Planning
| Document | Purpose |
|---|---|
| [docs/ROADMAP.md](docs/ROADMAP.md) | 5-phase engineering roadmap, dependency DAG, exit gates, risk register, and **Reusable Upgrade Playbook** for newer DMGs (`v20.7.x+`) |
| [docs/PROGRESS.md](docs/PROGRESS.md) | Live phase, work-package & 14-module tracker, macOS -> Linux parity matrix, and verified test/gate ledger |
| [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) | Google-grade coding standards, sanitizers (ASan/UBSan/TSan), OSS license gate (§9), and 6 Permanent Structural Quality Gates (§10, incl. QG-6 Visual Gate) |
| [docs/PITFALLS_AND_GOTCHAS.md](docs/PITFALLS_AND_GOTCHAS.md) | Living troubleshooting catalog (`PIT-RE-*`, `PIT-BUILD-01..10`, `PIT-GPU/WAYLAND/AUDIO/USB-*`, `PIT-WIRE-01..11`, `PIT-IMPL-01..24`) |
| [docs/RSI_LOG.md](docs/RSI_LOG.md) | Blameless real-hardware postmortem (`v0.1.0` -> `v0.1.1`), 6 permanent quality gates (`QG-1`..`QG-6`), and Recursive Self-Improvement (RSI) KPI ledger |

### Architecture Design & ADRs
| Document | Scope |
|---|---|
| [docs/design/0001-openpicoconnect-architecture.md](docs/design/0001-openpicoconnect-architecture.md) | Master C++23 modular architecture, subsystem interfaces & 3-wave implementation DAG |
| [docs/adr/0001-tech-stack-and-oss-reuse.md](docs/adr/0001-tech-stack-and-oss-reuse.md) | **ADR-0001:** Tech Stack & Permissive OSS Reuse |
| [docs/adr/0002-process-ipc-and-wire-compatibility.md](docs/adr/0002-process-ipc-and-wire-compatibility.md) | **ADR-0002:** Process Boundaries, IPC & Wire Compatibility |
| [docs/adr/0003-linux-video-audio-capture-input-backends.md](docs/adr/0003-linux-video-audio-capture-input-backends.md) | **ADR-0003:** Linux Video, Audio, Capture & Input Backends |
| [docs/adr/0004-desktop-ui-shell-and-ipc-contract.md](docs/adr/0004-desktop-ui-shell-and-ipc-contract.md) | **ADR-0004:** Native Desktop UI Shell (GTK3 + WebKitGTK-4.1) & IPC Contract |
| [docs/adr/0005-testing-conformance-lint-and-packaging.md](docs/adr/0005-testing-conformance-lint-and-packaging.md) | **ADR-0005:** Testing, Conformance, Lint & Packaging |
| [docs/adr/0000-template.md](docs/adr/0000-template.md) · [docs/design/TEMPLATE.md](docs/design/TEMPLATE.md) | Google / MADR ADR & Engineering Design Doc templates |

### Engineering Knowledge Base (`docs/kb/` — 11/11 `VERIFIED`)
| Document | Topic | Status |
|---|---|---|
| [docs/kb/README.md](docs/kb/README.md) | Master KB index, citation standards, and verification taxonomy (`VERIFIED_BINARY` .. `NEEDS_HARDWARE_TEST`) | `ACTIVE` |
| [docs/kb/00-re-methodology-and-zword.md](docs/kb/00-re-methodology-and-zword.md) | Reusable APFS DMG / ASAR / XAR+CPIO extraction, Mach-O slicing, `zword` CLI runbook, and Protobuf extraction workflow | `VERIFIED` |
| [docs/kb/01-system-topology-and-linux-map.md](docs/kb/01-system-topology-and-linux-map.md) | Upstream provenance, 48-binary catalog, macOS -> Linux subsystem mapping matrix, and Linux host capability baseline | `VERIFIED` |
| [docs/kb/02-protobuf-and-wire-models.md](docs/kb/02-protobuf-and-wire-models.md) | Recovered `26` `ps_rpc` / `service_detector` `.proto` schemas (`0` diffs) and `libps_common` C++ wire models & 138 error codes | `VERIFIED` |
| [docs/kb/03-transport-and-usb-aoa.md](docs/kb/03-transport-and-usb-aoa.md) | `libps_base` 0/1/4/5-B framing, `TCP3`/`PRC1`, `UDP2`, `USB2` (30-entry allowlist, no AOA), `LocalStream`/`Domain`, SHM | `VERIFIED` |
| [docs/kb/04-discovery-pairing-clocksync.md](docs/kb/04-discovery-pairing-clocksync.md) | Browse-only `_picoxrss2._tcp`, UDP `61537`, `"hmd_"<"xre_"` outbound TCP3, HMD-init `0x65`, USB grace & `ClockSync` | `VERIFIED` |
| [docs/kb/05-rpc-and-switch-protocol.md](docs/kb/05-rpc-and-switch-protocol.md) | `ps_rpc::Rpc` wire framing, `/tmp/pico_connect_pipe` IPC, bare `Switch*` routing, and `EventStream` (`0x20C9`) | `VERIFIED` |
| [docs/kb/06-video-pipeline-and-abr.md](docs/kb/06-video-pipeline-and-abr.md) | Dynamic/Extension packetizers (7 TLVs), strict closed-RAP, AADT, encoder params, 52-key ABR & `"PUPB"` probe | `VERIFIED` |
| [docs/kb/07-audio-pipeline-and-pipewire.md](docs/kb/07-audio-pipeline-and-pipewire.md) | Lock-free HAL 512 KiB ring, 0-B raw PCM wire, `micVolume 0..100 / 100.0f`, `[40..150] ms` JB + Hann/50Hz HPF PLC, PipeWire blueprint | `VERIFIED` |
| [docs/kb/08-capture-display-input-clipboard.md](docs/kb/08-capture-display-input-clipboard.md) | `libpico_connect_core` (`44` C ABI) & `addon` (`37` N-API): capture, virtual displays, `144+119+10+JP/DE/UK` keymaps & Linux blueprint | `VERIFIED` |
| [docs/kb/09-app-orchestration-and-ui-ipc.md](docs/kb/09-app-orchestration-and-ui-ipc.md) | Nodeguard `.jsc` (`1,412` SFIs), daemon lifecycle, `31` JSON events, wire transforms (`WP-8`) + preload IPC (`111` props), `zN` settings & UI (`WP-9`) | `VERIFIED` |
| [docs/kb/10-sca-oss-bom.md](docs/kb/10-sca-oss-bom.md) | Deep SCA & OSS BOM: 5-lib core C++ stack, confirmed absences, 740 npm pkgs (`0` GPL/LGPL) & `Apache-2.0`/`MIT` reuse matrix | `VERIFIED` |

---

## Contributing & Verification Rules

- **Zero Guesswork on Wire Specs:** All protocol fields, magic bytes, offsets, ports, and enums in `docs/kb/` carry explicit verification tags (`VERIFIED_BINARY`, `VERIFIED_PROTO`, `VERIFIED_JS`) citing binary/symbol provenance.
- **Keep Proprietary Artifacts Out of Git:** Never commit extracted DMG binaries, `app.asar` contents, or `.zword` index stores into this repository. Always isolate RE stores via `zword --store <scratch_dir>`.
- **Follow Style & Quality Gates:** Review [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) and [docs/PITFALLS_AND_GOTCHAS.md](docs/PITFALLS_AND_GOTCHAS.md), and ensure `./scripts/lint.sh` and 4-preset `ctest` pass before opening changes.
