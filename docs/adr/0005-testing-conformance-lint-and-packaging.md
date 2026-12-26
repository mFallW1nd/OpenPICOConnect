# ADR-0005: Testing Pyramid, Wire Conformance, Lint Gates & Linux Packaging

- **Status:** `Accepted`
- **Date:** `2026-12-26`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@docs-architect`, `@unpacker`
- **Related Docs:**
  - KB Specifications: [../kb/02-protobuf-and-wire-models.md](../kb/02-protobuf-and-wire-models.md), [../kb/03-transport-and-usb-aoa.md](../kb/03-transport-and-usb-aoa.md), [../kb/06-video-pipeline-and-abr.md](../kb/06-video-pipeline-and-abr.md), [../kb/07-audio-pipeline-and-pipewire.md](../kb/07-audio-pipeline-and-pipewire.md), [../kb/08-capture-display-input-clipboard.md](../kb/08-capture-display-input-clipboard.md)
  - Engineering Design Doc: [../design/0001-openpicoconnect-architecture.md](../design/0001-openpicoconnect-architecture.md)
  - Coding Standards: [../CODING_STANDARDS_AND_LINT.md](../CODING_STANDARDS_AND_LINT.md)
  - Roadmap Phase / Risk: [../ROADMAP.md](../ROADMAP.md) (`Phase 5`, `R-04`, `R-05`, `R-07`, `R-08`)

---

## 1. Context & Problem Statement

`OpenPICOConnect` faces two classic systems-engineering validation risks:
1. **No Physical PICO Headset in CI (`R-08`):** Development hosts (including `devbox` during Phases 3–4) and GitHub Actions CI runners do not have a physical PICO headset connected over Wi-Fi or USB. Any silent byte-level drift (e.g., forgetting the `+1` enum shift in `PIT-WIRE-01`, accidentally adding a `ps_rpc::Rpc` header on a bare Switch channel in `PIT-WIRE-02`, reversing endianness on IEEE-754 floats in `PicoDynamicPacket` in `PIT-WIRE-03`, or emitting HEVC CRA `21` in `PIT-GPU-02`) would otherwise remain invisible until Phase 5 hardware lab testing.
2. **Host Tooling & Linux Packaging Realities (`PIT-BUILD-05`, `PIT-USB-01`, `PIT-AUDIO-01`):**
   - `devbox` has `g++ 15.2`, `cmake 4.2`, `ninja`, `protoc 29.3`, `node 24`/`pnpm 11`, PipeWire `1.6.2`, and live dual GPUs (RTX 3060 + AMD iGPU), but lacks optional `clang-format`/`clang-tidy` locally.
   - End users on Ubuntu/Debian/Fedora/Arch need rootless USB access to all **30** PICO/Qualcomm VID:PID pairs (`udev`), automatic user-session daemon management (`systemd --user` replacing macOS `SMAppService` + `ps_service_launcher`), and standard desktop integration (`.desktop` + icons) without manual shell hacks.

We must lock down our multi-layer verification pyramid, wire-conformance golden test strategy, lint/sanitizer gates, and Linux packaging artifacts.

---

## 2. Decision Drivers

- **D1 — 100% Hardware-Free Protocol & Media Confidence:** Catch every wire framing, endianness, state-machine, encoder bitstream, audio jitter/PLC, and keycode regression automatically in `ctest` without a physical HMD.
- **D2 — Zero Memory Safety / Race Regressions on Untrusted Wire Inputs:** Enforce ASan, UBSan, TSan, and parser fuzzing on every network, USB, IPC, and media decoder path.
- **D3 — Real Linux Hardware Validation Where Available:** Automatically execute live NVENC/VA-API/Vulkan Video encode tests and PipeWire virtual node tests on Linux hosts with GPU/PipeWire (via CTest labels) while keeping headless CI green.
- **D4 — Rootless, Crash-Safe Linux System Integration:** Ship verified `systemd --user`, `udev`, and XDG `.desktop` packaging directly in-repo under `packaging/`.

---

## 3. Considered Options

1. **Option A — 4-Layer Test Pyramid (GoogleTest Unit + Byte-Exact Golden Wire Vectors + Live GPU/PipeWire Labeled Tests + Full Mock-HMD Loopback E2E) + CMake Presets + `packaging/` Native Artifacts**
   - Standardized CMake presets (`debug`, `release`, `asan-ubsan`, `tsan`), CTest labels (`unit`, `golden`, `gpu`, `pipewire`, `e2e`), unified `scripts/lint.sh`, and first-class `packaging/{systemd,udev,desktop}/` + CPack (`.deb`, `.tar.gz`).
2. **Option B — Unit Tests Only + Manual Hardware Testing in Phase 5**
   - Skip mock-HMD loopback and live GPU/PipeWire integration tests until physical headsets arrive.
3. **Option C — Docker-Only CI & Packaging (Flatpak-First)**
   - Run all tests and distribute exclusively via Flatpak/containers.

---

## 4. Decision Outcome

**Chosen Option:** **Option A — 4-Layer Test Pyramid + Sanitizer Presets + `scripts/lint.sh` + Native Linux `packaging/` (with AppImage/Flatpak in Phase 5)**.

**Rationale:**
- **Catches Subtle Wire Bugs Before Hardware Arrives:** Golden byte-vector tests directly encode every verified constant, header offset, enum mapping, and packet layout from `WP-1`–`WP-7`, while the **`MockPICOHeadset` loopback harness** drives the real compiled `openpico-server` binary over real loopback sockets (`127.0.0.1` TCP3 + UDP `61537` + `"PUPB"` + `/tmp/pico_connect_pipe`) exercising the exact asymmetric handshake (`"hmd_" < "xre_"`, HMD-initiated `0x65`, `ClockSync` `3002`, bare Switch `ch=S`, `0x20C9` EventStream, video/audio streaming, and disconnect teardown).
- **Zero-Friction Local & CI Linting:** `scripts/lint.sh` runs all universally available checks locally (`protoc` descriptor validation, CMake policy checks, header/newline hygiene, OSS license checks, `pnpm typecheck/lint`, markdown link validation) and gracefully skips missing optional tools (`clang-format`, `clang-tidy`) with clear guidance, while CI runs the complete strict matrix.
- **Clean Rootless Packaging:** Shipping `systemd --user` + `udev` (`99-pico-vr.rules`) + `.desktop` + CPack `.deb`/`.tar.gz` first covers Ubuntu/Debian/Fedora/Arch developers immediately, whereas Flatpak sandboxing restricts `/dev/uinput` and raw `libusb` access and is better layered carefully in Phase 5.

### 4.1 Four-Layer Verification Pyramid

| Layer | CTest Label | Target / Location | What It Verifies | Runs In |
|---|---|---|---|---|
| **L1 — Unit & Byte-Level Golden Wire Conformance** | `unit`, `golden` | `tests/proto_smoke_test.cc`, `tests/base/`, `tests/common/`, `tests/protocol/`, `tests/media/`, `tests/capture/`, `tests/shell/` | - All 26 `.proto` round-trips (`openpico_proto`)<br>- 0/1/4/5B BE framing (`1 <= len <= 32 MiB`), 16B/17B `PRC1` `MSG_PEEK` hello, Linux symbolic `IsTransientNetworkError`, 30-entry USB allowlist (`0x00cc` omitted) + `"swan"`/`"space"` filter<br>- All 138 packed `Result` codes & **`+1` shifted `proto_cvt` enums** (`DeviceType`, `SideType`, `DeviceTrackingOrigin`, `SessionStateType`)<br>- `ps_rpc::Rpc` (`0x10`/`0x2000\|cmd`/`0x30`/`0x40`), bare Switch `EventMessage` (unqualified `Descriptor::name()`), `0x20C9` EventStream<br>- 60-B `PicoDynamicPacket` + all 7 `PICODynamicExtensionPacket` TLVs (exact BE int + IEEE-754 LE float byte vectors), `0xBD 0x01`, `IsClosedRandomAccessPoint` (rejecting HEVC CRA `21`; AV1 32-OBU scan), `MeshUtils` AADT curves, 52-key ABR state machine, 40-B BE `"PUPB"` (`seq=1`)<br>- 0-B audio PCM wire (`1,920 B`), `AudioJitterBufferSimple` (`[40..150] ms`), `1,000 ms` holdoff, Hann/50Hz HPF PLC<br>- 44 C ABI `static_assert(sizeof/offsetof)`, composed `AKEYCODE->evdev` + JP(14)/DE(6)/UK(1) + `g_6e088` tables, `NormalizeDisplays`, WP-8 `SettingsStore` & `VirtualDisplayQueue` | Every commit (Headless CI + `devbox`) under **`debug`**, **`asan-ubsan`**, and **`tsan`** |
| **L2 — Live Linux Hardware & Subsystem Integration** | `gpu`, `pipewire` | `tests/media/video/hw_encoder_live_test.cc`, `tests/media/audio/pipewire_live_test.cc` | - Live `ProbeSystemEncoders()` across `/dev/dri/renderD*`<br>- Live RTX 3060 NVENC & Vulkan Video H.264/HEVC + AMD VA-API H.264/HEVC encode -> closed-RAP Annex-B verification + hot `UpdateBitrate`<br>- Live PipeWire virtual `Audio/Sink` + `Audio/Source` creation, `1,920 B` chunk verification, `"both"` `.monitor` test, and `SIGKILL` `audio_restore.json` recovery | `devbox` & GPU-equipped Linux runners (auto-skipped cleanly if no GPU/PipeWire) |
| **L3 — Mock PICO HMD Loopback E2E** | `e2e` | `tests/e2e/mock_hmd_loopback_test.cc` | Spawns real `openpico-server` (with `SyntheticTestCapture` + `NullAudioBackend` + `SoftwareEncoder`) + in-process `MockPICOHeadset` over `127.0.0.1` TCP3 / UDP `61537` / `"PUPB"` / `/tmp/pico_connect_pipe`:<br>1. Local client registers `PICOConnectExternal` + `InitializePICOConnectInfoEvent`<br>2. UDP `61537` discovery -> PC dials outbound TCP3 (`"hmd_" < "xre_"`)<br>3. `KeepAlive` (`0xBB9`) -> Mock HMD initiates `ConnectToPeerService` (`0x65`) -> `ClockSync` (`0xBBA`) -> `AllocateSwitchChannel` (`0xC9`)<br>4. Bare Switch `ApplyConnectPermission` -> `ConnectToExternalDevice` -> `StartDisplayStreaming` -> `SetStreamingSessionParam`<br>5. Streams >=30 video frames (`PackageType=4`), triggers `0xBD 0x01` IDR, exchanges 100 ms PCM audio chunks, exchanges `0x20C9` EventStream poses, injects synthetic keyboard/mouse input, simulates TCP3 `PRC1` drop & recovery, and cleanly disconnects with 0 leaks | Every commit (Headless CI + `devbox`) under **`debug`** & **`asan-ubsan`** |
| **L4 — Fuzzing & Phase-5 Real Hardware Soak** | `fuzz`, `hardware` | `tests/fuzz/` + Phase 5 Hardware Lab | - LibFuzzer harnesses (`clang++ -fsanitize=fuzzer,address,undefined` in CI) on `PacketParser`, `RpcEndpoint`, `DeserializeVideoPacket` (TLVs), `Av1Parser`, `BroadcastMessage`, and `EventMessage`<br>- 60-minute real PICO 4 / 4 Ultra / Space Pro Wi-Fi + USB 3.x soak test, 5s USB replug recovery, multi-compositor matrix (GNOME/KDE/Hyprland/X11) | Nightly CI & Phase 5 Lab |

### 4.2 CMake Build Presets, Compiler Warnings & `scripts/lint.sh`
- **CMake Presets (`CMakePresets.json`):**
  - `debug`: `-O0 -g3 -Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow -Wnon-virtual-dtor -Woverloaded-virtual -Wformat=2 -Wnull-dereference`
  - `release`: `-O3 -DNDEBUG` + same warning flags
  - `asan-ubsan`: `-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all`
  - `tsan`: `-O1 -g -fno-omit-frame-pointer -fsanitize=thread`
- **Unified Lint Script (`scripts/lint.sh`):**
  1. Verifies all 26 `proto/**/*.proto` compile with `protoc 29.3 --descriptor_set_out=/dev/null` (0 errors/warnings).
  2. Verifies C++ formatting (`clang-format --dry-run --Werror`, gracefully warns & skips if `clang-format` absent on local host; mandatory in CI) and static analysis (`clang-tidy` when installed / CI).
  3. Verifies license hygiene (rejects any static link to `x264`/`x265`/GPL libs in CMake targets).
  4. Runs frontend `pnpm --dir ui typecheck && pnpm --dir ui lint` when `ui/package.json` is present.
  5. Validates packaging configs (`systemd-analyze verify`, `udevadm verify`, `desktop-file-validate` when available) and shell scripts (`bash -n` + optional `shellcheck`).

### 4.3 Linux Packaging Artifacts (`packaging/`)

1. **`systemd --user` Unit (`packaging/systemd/openpicoconnect-daemon.service`):**
   - Replaces macOS `com.picoxr.streaming.swan.service.agent.plist` + `ps_service_launcher` (`SMAppService`).
   - Runs `/usr/bin/openpico-server` (unprivileged user session), `After=pipewire.service wireplumber.service avahi-daemon.service`, `Restart=on-failure`, `RestartSec=2`, `Environment=XDG_RUNTIME_DIR=%t`, clean `SIGTERM` stop (`TimeoutStopSec=5`).
   - Enabled/queried cleanly via `systemctl --user enable --now openpicoconnect-daemon.service`.
2. **Rootless USB `udev` Rules (`packaging/udev/99-pico-vr.rules`):**
   - Grants `TAG+="uaccess", MODE="0660", GROUP="plugdev"` for **all 30 verified VID:PID pairs** (`KB-03` §5.1):
     - `ATTRS{idVendor}=="2d40"`, `ATTRS{idProduct}=="00b[4-7]|00c[0-9a-b]|00c[d-f]|00d[0-8]"` (explicitly omitting `0x00cc` to match upstream allowlist)
     - `ATTRS{idVendor}=="05c6"`, `ATTRS{idProduct}=="9101|9102"`
3. **Desktop Entry & Autostart (`packaging/desktop/openpicoconnect.desktop`):**
   - Registers `openpico-connect`, icons (`idle`/`wired`/`wireless` SVG/PNG), categories `Utility;Network;AudioVideo;`, and optional `~/.config/autostart/openpicoconnect.desktop` (`--open-as-hidden`) implementing WP-8 `update-login-item-settings`.
4. **Distribution Packages (CPack + Phase 5):**
   - Phase 4: CPack `.deb` (Ubuntu 24.04/26.04 & Debian, declaring runtime deps only — no `-dev` packages — and running `udevadm control --reload-rules` in `postinst`) and `.tar.gz` + `scripts/install-user.sh` for rootless local install.
   - Phase 5: Arch `PKGBUILD` (AUR), Fedora `.rpm` (CPack RPM), and portable AppImage (noting Flatpak requires host-portal permissions for `libusb`/PipeWire and will be scoped separately in Phase 5).

### Positive Consequences
- 100% of protocol wire regressions and memory/threading bugs are caught automatically in seconds on every PR without hardware.
- Developers on `devbox` can validate live NVENC, VA-API, Vulkan Video, and PipeWire behavior with a single `ctest --preset debug -L "gpu|pipewire"` invocation.
- End users install cleanly via `.deb` or `scripts/install-user.sh` with rootless USB plug-and-play and `systemd --user` persistence.

### Negative Consequences / Trade-Offs
- Writing and maintaining `MockPICOHeadset` (~800–1,000 LOC in `tests/e2e/`) requires upfront investment in Phase 4 Wave 3.
- `udev` rules require a one-time privileged install (`sudo cp ... /etc/udev/rules.d/` or `.deb` package install) for rootless USB access on Linux (standard Linux kernel requirement).

### Mitigations & Pitfalls to Track
- Keep `MockPICOHeadset` built on the same `openpico_proto` schemas and golden fixtures so updating a `.proto` for future `v20.7.x+` updates updates both server and mock tests cleanly.
- Document exact one-liner `udev` installation in `packaging/README.md` and emit a helpful actionable diagnostic from `openpico-cli probe` if `/dev/bus/usb` returns `LIBUSB_ERROR_ACCESS` (`PIT-USB-01`).

---

## 5. Detailed Option Comparison

| Criterion | Option A: 4-Layer Pyramid + Native Linux Packaging | Option B: Unit Tests Only + Manual Phase 5 | Option C: Docker/Flatpak-Only |
|---|---|---|---|
| **Wire Compatibility Assurance** | **Maximum** (golden byte vectors + full loopback E2E + fuzzing) | Weak (integration bugs hide until real HMD arrives) | High for headless, poor for hardware |
| **Memory & Race Safety** | **Strict** (ASan + UBSan + TSan presets) | Partial | Partial |
| **Linux Distro / USB Usability** | **Optimal** (native `.deb`/`.rpm`/`PKGBUILD` + `udev` + `systemd --user`) | Poor (manual setup) | **Blocked** (Flatpak sandboxing breaks `libusb`/`uinput`/`systemd --user` daemon) |
| **Host Build Friction (`LINUX_ENV`)** | **Zero** (`ctest`, GoogleTest FetchContent, `scripts/lint.sh`) | Zero | Medium |
| **Testability (Headless / Mock HMD)** | **100%** (L1 & L3 run completely headless) | Low | High |
| **Maintenance Cost** | Medium (high ROI catching bugs early) | Low initially, massive debugging cost in Phase 5 | Medium-High |

---

## 6. Verification & Rollback Plan

- **Verification Criteria:**
  1. `cmake --preset asan-ubsan && cmake --build --preset asan-ubsan && ctest --preset asan-ubsan -L "unit|golden|e2e" --output-on-failure` exits `0` with 0 warnings and 0 sanitizer errors.
  2. `ctest --preset debug -L "gpu|pipewire" --output-on-failure` passes on `devbox` dual-GPU + PipeWire 1.6.2.
  3. `scripts/lint.sh` exits `0`.
  4. `systemd-analyze verify packaging/systemd/openpicoconnect-daemon.service` and `udevadm verify packaging/udev/99-pico-vr.rules` pass with 0 errors.
- **Reversibility:** Packaging definitions (`packaging/`) and CI workflows are fully decoupled from core libraries; adding Flatpak, Nix flake, or Snap manifests later requires zero core code changes.
