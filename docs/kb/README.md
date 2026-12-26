# OpenPICOConnect Engineering Knowledge Base (KB)

> **Purpose:** Single source of truth for verified reverse-engineering findings from `PICO Connect v20.6.7.8` (macOS universal CN) and their clean-room Linux architectural mappings.
> **Governance:** [../ROADMAP.md](../ROADMAP.md) · [../PROGRESS.md](../PROGRESS.md) · [../CODING_STANDARDS_AND_LINT.md](../CODING_STANDARDS_AND_LINT.md) · [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md)

---

## 1. Master Document Index

| # | Document | Covers | Source Work-Package(s) | Status |
|---|---|---|---|---|
| `00` | [00-re-methodology-and-zword.md](00-re-methodology-and-zword.md) | Reusable DMG/ASAR/PKG extraction, Mach-O slicing, `zword` CLI workflows, Protobuf `FileDescriptorProto` recovery | Phase 1 (`unpacker`, `zword-scout`) | `VERIFIED` |
| `01` | [01-system-topology-and-linux-map.md](01-system-topology-and-linux-map.md) | Upstream provenance, 48-binary catalog, macOS -> Linux subsystem mapping matrix, host capability baseline | Phase 1 (`unpacker`, `linux-platform-scout`) | `VERIFIED` |
| `02` | [02-protobuf-and-wire-models.md](02-protobuf-and-wire-models.md) | Recovered `26` `ps_rpc` / `service_detector` `.proto` schemas (`0` diffs) & `libps_common` wire structs/138 errors | `WP-1` (`unpacker`) | `VERIFIED` |
| `03` | [03-transport-and-usb-aoa.md](03-transport-and-usb-aoa.md) | `libps_base`: 0/1/4/5-B framing, `TCP3`/`PRC1`, `UDP2`, `USB2` (30-entry allowlist, no AOA), `LocalStream`/`Domain`, SHM | `WP-2` (`zword-scout`) | `VERIFIED` |
| `04` | [04-discovery-pairing-clocksync.md](04-discovery-pairing-clocksync.md) | `ps_service`: browse-only `_picoxrss2._tcp`, UDP `61537`, `ManualServer`, `"hmd_"<"xre_"` TCP3, HMD-init `0x65`, USB grace, `ClockSync` | `WP-3` (`re-discovery`) | `VERIFIED` |
| `05` | [05-rpc-and-switch-protocol.md](05-rpc-and-switch-protocol.md) | `ps_rpc::Rpc` envelope, local IPC (`/tmp/pico_connect_pipe`), bare `Switch*` routing, `EventStream` (`0x20C9`) | `WP-4` (`re-rpc`) | `VERIFIED` |
| `06` | [06-video-pipeline-and-abr.md](06-video-pipeline-and-abr.md) | `ps_engine` Video: Dynamic/Extension packetizers (7 TLVs), strict closed-RAP, AADT, 52-key ABR & `"PUPB"` probe | `WP-5` (`re-video`) | `VERIFIED` |
| `07` | [07-audio-pipeline-and-pipewire.md](07-audio-pipeline-and-pipewire.md) | Lock-free HAL 512 KiB ring, raw PCM 0-B wire, `[40..150] ms` JB + Hann/50Hz HPF PLC, PipeWire blueprint | `WP-6` (`re-audio`) | `VERIFIED` |
| `08` | [08-capture-display-input-clipboard.md](08-capture-display-input-clipboard.md) | `libpico_connect_core` (`44` C ABI) + `addon` (`37` N-API): capture (`30002`->`20002`), virtual displays, 119+144+JP/DE/UK keymaps, Linux blueprint | `WP-7` (`linux-platform-scout`) | `VERIFIED` |
| `09` | [09-app-orchestration-and-ui-ipc.md](09-app-orchestration-and-ui-ipc.md) | Nodeguard `.jsc` (`1,412` SFIs), daemon lifecycle, `31` JSON events, wire transforms (`WP-8`) + preload IPC (`111` props), `zN` settings & UI (`WP-9`) | `WP-8` (`re-mainproc`), `WP-9` (`re-frontend`) | `VERIFIED` |
| `10` | [10-sca-oss-bom.md](10-sca-oss-bom.md) | Deep SCA & Linux Reuse Matrix: 5-lib core C++ BOM, confirmed absences, >525 MB wrapper baggage, 740 npm pkgs (`0` GPL/LGPL), license verdict | `WP-10` (`unpacker`) | `VERIFIED` |

---

## 2. Verification Taxonomy & Evidence Standards

**Rule Zero:** Never fabricate or guess wire formats, magic numbers, port numbers, struct offsets, USB VID/PIDs, or enum values. Every factual specification claim in `docs/kb/` MUST carry one of the following verification tags:

| Tag | Meaning & Required Evidence |
|---|---|
| `VERIFIED_BINARY` | Directly observed via `zword` decompilation/disassembly/byte-read on the `v20.6.7.8` Mach-O binary (and independently spot-checked by `re-verifier-core` or `re-verifier-app`). Must cite binary, arch slice, symbol, and/or virtual address. |
| `VERIFIED_PROTO` | Losslessly extracted from embedded `descriptor_table_*` `FileDescriptorProto` binary blobs, reconstructed as `.proto`, compiled with `protoc` (0 errors), and verified descriptor-equivalent. |
| `VERIFIED_JS` | Directly observed in SHA-256-verified `_unpacked_asar/` plaintext JS (`preload/index.js`, stripped `pages/{app,offscreen}/*.js`) or cleanly unpacked `Common.Build-*.node` main-process JS. |
| `VERIFIED_ENV` | Live-verified on the target Linux host environment (`devbox` Ubuntu 26.04.1 LTS) via compiler, `ffmpeg` HW encode probe, `pw-cli`, D-Bus portal introspection, or `pkg-config`. |
| `NEEDS_HARDWARE_TEST` | Static binary/JS semantics are verified, OR an edge behavior depends on live PICO HMD firmware responses (e.g., USB AOA timing, HMD decoder quirks, real Wi-Fi ABR convergence) and awaits Phase 5 physical headset verification. |
| `PENDING WP-X VERIFICATION` | Placeholder section awaiting verified Phase 2 work-package delivery. Must contain **zero** fabricated wire specifications. |

---

## 3. Citation Format Convention

Use compact, greppable inline citations so any future engineer (or upgrade diff on `v20.7.x+`) can jump straight back to the exact binary symbol:

```text
[VERIFIED_BINARY: ps_server(arm64) :: ps_service::BroadcastServer::Start @ 0x100123450]
[VERIFIED_PROTO: ps_rpc/pico_connect/desktop.proto :: StartCaptureRequest (ps_server + external_sdk)]
[VERIFIED_JS: _unpacked_asar/preload/index.js :: ipcRenderer.invoke("get-discovery-mode")]
[VERIFIED_ENV: devbox :: ffmpeg h264_nvenc on /dev/dri/renderD128 (RTX 3060, driver 595.112.07)]
```

### Cross-Arch Verification Rule
When `zword` lifts an `arm64` function with `__opaque(...)` or `partial` status, cross-verify against `--image x86_64` and cite both slices (`arm64+x86_64`). When `libps_base.dylib` or `libps_common.dylib` differs between `PICO Connect.app` (`20.6.7.5`) and `PICOStreamingService.pkg` (`20.6.7.3`), cite both (`libps_base.app.dylib` vs `libps_base.svc.dylib`).
