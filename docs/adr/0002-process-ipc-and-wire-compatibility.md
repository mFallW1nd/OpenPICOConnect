# ADR-0002: Process Topology, Local IPC & 100% Wire Compatibility

- **Status:** `Accepted`
- **Date:** `2026-12-26`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@docs-architect`, `@unpacker`
- **Related Docs:**
  - KB Specifications: [../kb/02-protobuf-and-wire-models.md](../kb/02-protobuf-and-wire-models.md), [../kb/03-transport-and-usb-aoa.md](../kb/03-transport-and-usb-aoa.md), [../kb/04-discovery-pairing-clocksync.md](../kb/04-discovery-pairing-clocksync.md), [../kb/05-rpc-and-switch-protocol.md](../kb/05-rpc-and-switch-protocol.md)
  - Engineering Design Doc: [../design/0001-openpicoconnect-architecture.md](../design/0001-openpicoconnect-architecture.md)
  - Pitfalls: [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md) (`PIT-WIRE-01..05`, `PIT-USB-01`, `PIT-NET-01`)
  - Roadmap Phase / Risk: [../ROADMAP.md](../ROADMAP.md) (`Phase 4A`, `R-05`, `R-07`, `R-08`)

---

## 1. Context & Problem Statement

Reverse engineering of `PICO Connect v20.6.7.8` (`WP-1`–`WP-6`, `WP-8`) established a multi-client, two-tier process topology and an unforgiving set of exact wire invariants:
- Upstream runs a persistent background daemon (`ps_server`, `service_type = 1`, `service_id = "xre_<8>"`, `service_version = "2.5.6.7"`) serving local clients over `/tmp/pico_connect_pipe` (with optional TCP `127.0.0.1:54000` and line-oriented `/tmp/ps_server_control_swan`) across **6 client roles** (`PICOConnectExternal`, `SteamVRDriver`, `OpenXRRuntimeApp`, `StreamingSceneRender`, `StreamingControl`, `OpenXRRuntimeEngine`).
- Wire interoperability with an unmodified PICO headset requires **exact adherence** to multiple non-obvious protocol details:
  1. Universal 0/1/4/5-byte big-endian outer framing (`[u8 ch][be32 len][payload]`, `1 <= len <= 32 MiB`) with cleartext TCP3, `PRC1` reconnect hello (`0xFE` auto-detected via `MSG_PEEK`), DSCP AF41 (`0x88`), and `DropQueuedMedia`.
  2. Three distinct inner framing layers (`PIT-WIRE-02`): `ch=0` uses `ps_rpc::Rpc` (`0x10` / `0x2000|cmd` / `0x30` / `0x40`); Switch channels (`ch=S`, negotiated via `cmd_id=0xC9`) carry **bare `ps_rpc::EventMessage`** (0-byte RPC header, **unqualified** `Descriptor::name()`); `EventStream` (`ch=E`, reliable TCP3/USB2) uses `EventServer` (`0x20C9`).
  3. Asymmetric discovery & connection direction (`WP-3` <-> `WP-4`): PC is mDNS **browse-only** (`_picoxrss2._tcp`, TXT ignored, IPv4), runs UDP `61537` raw `BroadcastMessage` (41-byte password `"PicoStreamingServiceDiscoveryBroadcast000"`, 3-char prefix filter), runs `ManualServer` TCP `0.0.0.0:0`, dials **outbound TCP3** to HMD because `"hmd_" < "xre_"`, yet **HMD (`service_type == 0`) is the sole initiator of `ConnectToPeerService` (`cmd_id = 0x65`)** while PC waits passively!
  4. USB2 is **direct bulk** (NO Android Open Accessory on macOS), matching a 30-entry VID/PID allowlist (`0x2d40` skipping `0x00cc` + `0x05c6`) AND lowercased `iProduct` containing `"swan"`/`"space"`, bypassing `connect.verification`, staying alive on user disconnect, and supporting a `5,000 ms` cumulative grace recovery on `kUsbSessionOffline (0x1000046c)`.
  5. Four enums (`DeviceType`, `SideType`, `DeviceTrackingOrigin`, `SessionStateType`) have a **`+1` numeric shift** between C++ `ps_common` and Protobuf `ps_rpc` (`PIT-WIRE-01`), and video headers use **mixed endianness** (BE ints + IEEE-754 LE floats, `PIT-WIRE-03`).

We must decide the Linux process topology, local IPC contract, and wire-compatibility boundaries (including which upstream bugs to fix vs preserve).

---

## 2. Decision Drivers

- **D1 — 100% Drop-In HMD Wire Compatibility:** Unmodified PICO HMD firmware (`v20.6.x`) must discover, handshake, pair, clock-sync, stream video/audio/input, and recover over Wi-Fi and USB identically to macOS/Windows `ps_server`.
- **D2 — Headless Daemon + Multi-Client Extensibility:** Support simultaneous CLI (`openpico-cli`), GUI (`openpico-connect`), and future OpenXR/Monado/SteamVR driver clients without requiring a running GUI window.
- **D3 — Rootless Linux Security & Clean Recovery:** No root daemon; strict POSIX/Linux symbolic constants (`PIT-WIRE-04`); crash-safe IPC socket permissions and cleanup.
- **D4 — Zero-Cloud Offline-First Operation:** Work out of the box on local LAN and USB without ByteDance cloud accounts, `RemoteConfig` HTTP calls, or telemetry.

---

## 3. Considered Options

1. **Option A — Wire-Compatible Two-Process Architecture (`openpico-server` Daemon + `openpico-connect` / `openpico-cli` Clients over Upstream-Compatible Local IPC)**
   - Run `openpico-server` as an unprivileged `systemd --user` service exposing `/tmp/pico_connect_pipe` (exact 5-byte `ps_rpc` framing + optional `127.0.0.1:54000` flag) and `/tmp/ps_server_control_swan` compatibility shim.
   - Implement exact upstream wire protocols on the peer side (`TCP3` + `PRC1`, `UDP2` `61537`, Avahi mDNS browse, `ManualServer`, `USB2` direct bulk, `ClockSync` `3002`, `"PUPB"` probe, 3-layer framing) while fixing verified upstream platform bugs (`errno` constants, `GetLocalIps`, `auto_detach_kernel_driver`, `Domain` `recvmsg`).
2. **Option B — Single Monolithic Process (Daemon Embedded Inside GUI App)**
   - Eliminate `/tmp/pico_connect_pipe` and run `ps_server` threads inside the GUI binary.
3. **Option C — Custom Modernized Local IPC (gRPC / D-Bus) Between Daemon and Clients**
   - Keep peer HMD protocol wire-compatible, but replace `/tmp/pico_connect_pipe` with D-Bus or gRPC.

---

## 4. Decision Outcome

**Chosen Option:** **Option A — Wire-Compatible Two-Process Architecture (`openpico-server` + Local Clients over `/tmp/pico_connect_pipe`)**.

**Rationale:**
- **Exact Separation of Concerns:** Isolates privileged/long-lived media/transport/audio-restoration state (`openpico-server`) from UI crashes or GUI restarts, enables headless `openpico-cli` control and automated mock-HMD CI tests, and preserves upstream's exact 6-role client multiplexing (`PICOConnectExternal`, `SteamVRDriver`, `OpenXRRuntimeApp`, `StreamingControl`, `StreamingSceneRender`, `OpenXRRuntimeEngine`) so future Monado/OpenXR/SteamVR clients plug directly into `openpico_client_sdk`.
- **Zero Extra IPC Code:** Because `openpico_base` and `openpico_protocol` already implement 5-byte `LocalStream` + `ps_rpc::Rpc` for peer wire compatibility, reusing `/tmp/pico_connect_pipe` adds near-zero code and enables drop-in interoperability with upstream diagnostic tools or third-party clients.
- **Offline-First & Clean Bug Fixes:** We preserve every wire-visible HMD invariant verbatim while deliberately fixing upstream bugs that break Linux or waste resources:

### Exact Wire Compatibility vs. Linux Clean-Room Fix Matrix

| Protocol / Subsystem | Wire Contract Preserved Verbatim (for HMD Parity) | Linux Clean-Room Fix / Improvement |
|---|---|---|
| **Outer Framing (`openpico_base`)** | `[u8 ch][be32 len][payload]`, `1 <= len <= 32 MiB`; `ch=0` RPC, `ch=1..254` dynamic, `0xFE` hello, `0xFF` invalid | Strict bounds checks before allocation; ASan/UBSan + fuzzing coverage |
| **TCP3 & `PRC1` Reconnect** | Cleartext; `FE 00 00 00 0C "PRC1" <be64 token>` (17B) / 16B `MSG_PEEK` (`3000 ms`); DSCP AF41 (`0x88`); `3.5s` first-byte watchdog (`error_code(123)`); `5s` recovery / `3s` anti-flap; `DropQueuedMedia` preserves in-flight, control/audio & closed-RAP | Use Linux symbolic `<cerrno>` (`ECONNRESET=104`, etc.), Linux `TCP_KEEPIDLE=4`/`INTVL=5`/`CNT=6`, Linux `IP_TOS=1`/`IPV6_TCLASS=67`, and **real Linux `getsockopt(TCP_INFO)`** populating the full 40-B `TcpInfoSnapshot` (`PIT-WIRE-04`) |
| **Discovery (`ServiceDetector`)** | Avahi/mDNS browse-only `_picoxrss2._tcp` (TXT ignored, IPv4); UDP `61537` raw `BroadcastMessage` + `"PicoStreamingServiceDiscoveryBroadcast000"` (`500 ms` TX, `>=1501 ms` expiry, 3-char prefix filter); `ManualServer` TCP `0.0.0.0:0` (`"<id> <port>\n"`, `1s` timeout); `"hmd_" < "xre_"` outbound TCP3 | Implement clean `GetLocalInterfaces()` (`getifaddrs` + `freeifaddrs`, filtering out loopback/TUN/Docker/LXC bridges — fixing macOS stub leak `PIT-NET-01`); Avahi D-Bus (`org.freedesktop.Avahi`) primary + standalone RFC 6762 fallback |
| **Peer Handshake, Auth & `ClockSync`** | TCP first-packet guard (`ch=0`, `0x30`, `cmd_id ∈ {101,1001,3001,3002}`); HMD (`service_type=0`) sole initiator of `0x65`; PC (`service_type=1`, `"2.5.6.7"`) passive responder + `KeepAlive` (`0xBB9`, `1s`/`5s`); `ClockSync` (`0xBBA`, `steady_clock` us, `100ms`/`1000ms`/`500ms`); USB `type==3` bypasses `connect.verification`, stays alive on user disconnect, `5s` grace recovery (`0x1000046c`) | Offline-first default (`connect.verification = false`, Guest Mode) so LAN/USB connects with zero ByteDance cloud login |
| **3-Layer Control / Switch / EventStream** | `ch=0`: `ps_rpc::Rpc` (`0x10`/`0x2000\|cmd`/`0x30`/`0x40`); `ch=S`: **bare `EventMessage`** (0-byte RPC header, unqualified `Descriptor::name()`); `ch=E` (reliable TCP3/USB2): `EventServer` (`0x20C9` Notify) | Compile-time & unit-tested framing role separation preventing `PIT-WIRE-02` regressions |
| **USB2 Direct Bulk** | 30-entry VID/PID allowlist (`0x2d40:00c0..00cb,00cd..00d8,00b4..00b7`; `0x05c6:9101..9102`) + lowercased `iProduct` contains `"swan"`/`"space"`; `300 ms` poll; bulk IN `4×wMaxPacketSize` (`1000 ms` non-fatal timeout resubmit); `0x44e..0x46e` fault codes | `dlopen("libusb-1.0.so.0")` + mandatory **`libusb_set_auto_detach_kernel_driver(handle, 1)`** + `udev` `99-pico-vr.rules` (`PIT-USB-01`) |
| **Protobufs, Enums & Video/Audio Headers** | Exact 26 `.proto` files; `+1` shifts quarantined in `openpico::common::cvt`; 138 packed `Result` codes; 60B `PicoDynamicPacket` + 7 TLVs (`1/2/3/6/7/8/9`, BE ints + LE floats); `0xBD 0x01` IDR; 40B BE `"PUPB"` (`seq` starts at `1`); 0-B audio PCM `1920 B`/10 ms | Prefer `PackageType::kDynamicExtension (4)` to avoid `PicoDynamicPacket` `+0x38` ns-vs-ms quirk (`PIT-WIRE-03`) while keeping `Dynamic (3)` decoder/encoder byte-compatible |
| **Local IPC & SHM** | `/tmp/pico_connect_pipe` (`LocalStream`, `SO_SNDBUF/RCVBUF=1 MiB`, `2s` first-packet watchdog) + optional `127.0.0.1:54000` (off by default, `--enable-tcp-ipc` for debug/containers) + `/tmp/ps_server_control_swan` shim | Set `chmod 0600` on `/tmp/pico_connect_pipe` (preventing other local users from injecting IPC); fix upstream `Domain` `recvmsg` (`MSG_CMSG_CLOEXEC`) for DMA-BUF FD passing (`GraphicsImageType::VulkanMemoryFd = 20002`) and fix `SharedSingleBufferImpl` bugs (`PIT-WIRE-05`) |

### Positive Consequences
- Stock PICO headsets talk to `openpico-server` with zero firmware modifications or hacks.
- Lazy discovery (`PeerServiceManager` only starts while >=1 local client is attached, matching `WP-3` §5.2) keeps idle daemon CPU/network footprint at zero.
- Clean separation allows `openpico-cli` and `MockPICOHeadset` tests to drive `openpico-server` identically to the GUI.

### Negative Consequences / Trade-Offs
- Maintaining cleartext TCP3/UDP2 matches upstream HMD firmware (adding TLS would break interoperability with unmodified headsets).
- Supporting `/tmp/pico_connect_pipe` requires careful stale-socket cleanup (`unlink` + lockfile check so a second daemon instance doesn't hijack a running daemon's socket).

### Mitigations & Pitfalls to Track
- Acquire an exclusive `flock()` on `$XDG_RUNTIME_DIR/openpicoconnect/server.lock` (fallback `/tmp/openpico-server-<uid>.lock`) **before** unlinking `/tmp/pico_connect_pipe`, preventing accidental dual-daemon socket clobbering.
- Bind discovery sockets strictly to non-VPN/non-container physical LAN interfaces by default (`PIT-NET-01`), with CLI/config override (`--interface`).
- Restrict `127.0.0.1:54000` TCP IPC to opt-in flag (`--enable-tcp-ipc`) and `chmod 0600` on Unix sockets for multi-user Linux hygiene.

---

## 5. Detailed Option Comparison

| Criterion | Option A: 2-Process Upstream-Compat IPC | Option B: Single Monolithic App | Option C: 2-Process gRPC/D-Bus IPC |
|---|---|---|---|
| **Wire Compatibility** | **100%** (both HMD peer and local SDK roles) | 100% HMD peer, 0% local SDK compat | 100% HMD peer, 0% local SDK compat |
| **Latency / Performance** | **Optimal** (zero-copy `SCM_RIGHTS` DMA-BUF FD handoff + 1 MiB Unix socket) | Optimal (in-process pointer pass) | Higher serialization overhead (gRPC/D-Bus) |
| **Headless CLI / XR Extensibility** | **Full** (`systemd --user`, CLI, future Monado/SteamVR) | Poor (GUI must run to stream) | Good, but extra IDL/codegen maintenance |
| **Crash Isolation (Audio/Display)** | **Strong** (UI crash doesn't kill PipeWire restore or HMD teardown) | Weak (UI crash kills streaming + audio) | Strong |
| **Host Build Friction (`LINUX_ENV`)** | **Zero** (reuses `openpico_base` + `openpico_proto`) | Zero | Medium (`gRPC` not installed on `devbox`) |
| **Maintenance Cost** | **Low** (1:1 parity with `WP-2`–`WP-4`) | Low initially, hard to extend for VR | Medium (two divergent RPC stacks) |

---

## 6. Verification & Rollback Plan

- **Verification Criteria:**
  1. Golden byte-vector unit tests verifying: 0/1/4/5-byte framing, `PRC1` 16B/17B hello `MSG_PEEK` classification, all `+1` enum conversions, `ps_rpc::Rpc` `0x10`/`0x2000|cmd`/`0x30`/`0x40` envelopes, bare Switch `EventMessage` with unqualified `Descriptor::name()`, `0x20C9` EventStream, 40B `"PUPB"` (`seq=1`), and 30-entry USB allowlist + `"swan"`/`"space"` filter.
  2. Full loopback E2E test (`openpico-server` <-> `MockPICOHeadset` over `127.0.0.1` + `/tmp/pico_connect_pipe`) exercising discovery, outbound TCP3, HMD-initiated `0x65`, `ClockSync`, Switch allocation, permission check, streaming session setup, `PRC1` simulated socket drop recovery, and USB disconnect keep-alive.
  3. Phase 5 live hardware interop test against a real PICO headset over Wi-Fi and USB.
- **Reversibility:** `StreamingClient` and `PeerClientManager` sit behind clean `ITransportSession` interfaces; changing the default local socket path from `/tmp/pico_connect_pipe` to `$XDG_RUNTIME_DIR/openpicoconnect/pipe` (or adding an additional D-Bus control API) is a single-config change without touching protocol logic.
