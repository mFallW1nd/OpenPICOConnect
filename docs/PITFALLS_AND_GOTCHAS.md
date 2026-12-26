# OpenPICOConnect Engineering Pitfalls & Gotchas

> **Living Troubleshooting Knowledge Base:** Seeded with verified Phase 1 findings and updated continuously with verified Phase 2–5 discoveries. Every non-obvious failure mode (RE, build, Linux multimedia, or wire interop) is logged as **Symptom -> Root Cause -> Mitigation**.

---

## 1. Reverse Engineering & `zword` Pitfalls (`VERIFIED_PHASE_1`)

### PIT-RE-01: `zword` Default Store Pollutes the Git Repo & Causes Write Contention
- **Symptom:** Running `zword` inside `/home/fallw1nd/orca/projects/OpenPICOConnect/` creates an untracked `./.zword/` directory; concurrent workers writing `sweep-run` or `annotate` to one store contend.
- **Root Cause:** `zword 0.2.3` defaults to `--store ./.zword` and does **not** honor any `ZWORD_STORE` environment variable.
- **Mitigation:** **ALWAYS** pass `--store "$ZSTORE"` explicitly pointing to a mode-`0700` scratch directory outside the repo. Give each writing worker its own isolated store (`$SCRATCH/zword_stores/<worker>`).

### PIT-RE-02: `zword 0.2.3` CLI Flag & Compatibility Gotchas
- **Symptom:** `zword decompile ... --emit-c` exits `2`; `zword decompile ... --text --evidence` exits `1`; `zword types-apply` rejects struct pointers.
- **Root Cause:** `0.2.3` uses `--text` (not `0.2.4`'s `--emit-c`; never share stores across versions); `--text` and `--evidence` are mutually exclusive; `types-apply` requires `struct Name *` unless explicitly `typedef`'d.
- **Mitigation:** Follow exact copy-paste recipes in [kb/00-re-methodology-and-zword.md](kb/00-re-methodology-and-zword.md). Always inspect `.status` even when exit code is `0` (`partial`, `preparing`, `not_found`, `ambiguous`).

### PIT-RE-03: `zword` Huge-Function Graph Limit (`>2048` Blocks / `>8192` Instructions)
- **Symptom:** `zword decompile` exits `1` with `stored graph exceeds load limits`.
- **Root Cause:** Built-in CFG safety cap in `zword`.
- **Mitigation:** Use `find-string`/`xrefs` -> exact `sites` VA -> `instructions-at`, or fall back to Binary Ninja CLI (`bn`).

### PIT-RE-04: `umask 0002` Breaks `zword materialize-slice`
- **Symptom:** `zword materialize-slice` refuses to write into a newly created directory.
- **Root Cause:** Default Ubuntu `umask 0002` creates group-writable dirs (`0775`); `zword` rejects any group-writable non-sticky ancestor.
- **Mitigation:** Always create output/store dirs with `mkdir -p -m 0700 <dir>`, or use zero-copy `--image arm64`/`x86_64`.

### PIT-RE-05: Cross-Arch Lifting Artifacts (`__opaque(...)`) in Universal Mach-O
- **Symptom:** One architecture slice (`arm64` default) emits `__opaque(...)` or `partial` FP/SIMD pseudocode.
- **Mitigation:** Cross-check the identical symbol in `--image x86_64` (compiled from identical source).

### PIT-RE-06: Duplicate Dylib Build-UUID Drift (`PICO Connect.app` vs `PICOStreamingService.pkg`) — `RESOLVED IN WP-1/WP-2`
- **Symptom:** `libps_base.dylib` and `libps_common.dylib` ship in both `PICO Connect.app` (`20.6.7.5`) and `PICOStreamingService.pkg` (`20.6.7.3`) with distinct `LC_UUID`s and slight size deltas.
- **Verified Root Cause (`VERIFIED_BINARY`):** Exhaustive diff in WP-1 and WP-2 proved **0 functional differences** — the delta is solely longer `__FILE__` CI checkout paths (`_deps/streaming_service-src/...` vs `streaming_service/...`). Linux OpenPICOConnect only needs one shared copy of each library.

### PIT-RE-07: Renderer Bundle Bloat (98% Inline Base64 Images)
- **Symptom:** `pages/app/index.*.js` (`17.64 MB`, 3 lines) chokes editors and grep tools.
- **Root Cause:** `37` inline `data:image/*;base64,...` assets account for `17.28 MB` (`98.0%`; `app_037` login hero alone is `12.40 MB` decoded); only `354 KB` is JS.
- **Mitigation:** Strip `data:image/*` literals into an asset index and beautify before analysis.

---

## 2. Host Build & Toolchain Pitfalls (`VERIFIED_PHASE_1..4`)

### PIT-BUILD-01: Missing `libclang-dev` Breaks Rust `bindgen` Crates
- **Symptom:** `pipewire-rs`, `ffmpeg-sys-next`, or `bindgen`-enabled `libusb1-sys` fail with `Unable to find libclang`.
- **Mitigation:** Keep Rust strictly pure-Rust (`tokio`, `prost`, `nusb`, `mdns-sd`, `ashpd`, `zbus`, `evdev`) OR install `libclang-dev` via apt first.

### PIT-BUILD-02: Runtime-Only `.so` Libraries Without `-dev` Headers
- **Symptom:** `pkg-config`/CMake fail for FFmpeg (`libav*`), NVENC, `libusb-1.0`, `libopus`, `libavahi-client`, and Qt6/GTK4 despite `.so` files existing on host.
- **Mitigation:** Use header-only `FFmpeg/nv-codec-headers` + `dlopen("libnvidia-encode.so.1")` for NVENC, D-Bus/`sd-bus` for Avahi, CMake `FetchContent` for GoogleTest/OpenXR, or install the optional apt dev pack ([kb/01-system-topology-and-linux-map.md](kb/01-system-topology-and-linux-map.md)).

### PIT-BUILD-03: Local Static Protobuf 29.3 + Abseil Linkage & Version Skew
- **Symptom:** Unresolved `absl::*` symbols or header mismatch with Ubuntu's `libprotobuf-dev` 3.21.
- **Mitigation:** Pass `-DCMAKE_PREFIX_PATH=/home/fallw1nd/.local/share/protobuf-29.3` and link via imported `protobuf::libprotobuf`. Never mix `protoc 29.3` generated code with system Protobuf 3.21 headers.

### PIT-BUILD-04: GCC 15 C++23 Header Strictness & Node Header Skew
- **Symptom:** Missing indirect std headers on GCC 15.2; N-API builds picking up `/usr/include/nodejs` (v22) instead of `/usr/local/include/node` (v24).
- **Mitigation:** Enforce explicit IWYU standard includes; pin Node headers to `/usr/local/include/node` if building N-API modules.

### PIT-BUILD-05: Missing Local Linters (`clang-format`, `clang-tidy`, `clippy`, `rustfmt`)
- **Mitigation:** Make local pre-commit hooks warn gracefully when optional linters are absent, enforce `g++ 15.2 -Werror` locally, and require full lint gates in CI ([CODING_STANDARDS_AND_LINT.md](CODING_STANDARDS_AND_LINT.md)).

### PIT-BUILD-06: Boost `1.81.0` (Upstream) -> `1.90.0` (Host) Removed Asio APIs (`WP-10`)
- **Symptom:** Code ported from upstream `Boost 1.81.0` Asio patterns fails to compile against Ubuntu 26.04's `libboost1.90-dev` (`io_service`, `ip::address::from_string`, `tcp::resolver::query`, `post(io_ctx, ...)`).
- **Root Cause:** Boost 1.87–1.90 removed legacy deprecated Boost.Asio APIs.
- **Mitigation:** Always write modern Boost 1.90 Asio (`boost::asio::io_context`, `boost::asio::ip::make_address`, `resolver.resolve(host, port)`, `boost::asio::post(ctx, fn)`). Also avoid static GPL `libx264`/`libx265` or static LGPL `libusb.a` ([kb/10-sca-oss-bom.md](kb/10-sca-oss-bom.md)).

### PIT-BUILD-07: Non-ASan Static `libprotobuf.a` Triggers ASan `container-overflow` (`VERIFIED_PHASE_3`)
- **Symptom:** Running `asan-ubsan` tests against `~/.local/share/protobuf-29.3/lib/libprotobuf.a` aborts inside `RepeatedField::Grow` during `AddDescriptors` (both at CTest discovery and test execution).
- **Root Cause:** Mixing an ASan-instrumented binary with a prebuilt non-ASan static `libprotobuf.a` causes ASan's `std::vector` / container annotations to misfire on allocations created inside the uninstrumented archive.
- **Mitigation:** Set `ASAN_OPTIONS=detect_container_overflow=0` in `CMakePresets.json` (`asan-ubsan` test preset) and use `DISCOVERY_MODE PRE_TEST` in `openpico_discover_tests()` so `gtest_discover_tests` does not run unconfigured binaries during build time.

### PIT-BUILD-08: GCC 15.2 `-O3` False-Positive `-Wnull-dereference` in Boost 1.90 & CMake 4.2 Module Scan (`VERIFIED_PHASE_3`)
- **Symptom:** Release builds (`-O3 -Werror`) fail with `-Wnull-dereference` inside Boost 1.90 system header `boost/asio/detail/impl/scheduler.ipp:339`; CMake 4.2 adds unnecessary C++20 module dependency scanning latency.
- **Root Cause:** GCC 15.2 aggressive inlining at `-O3` emits a false-positive `-Wnull-dereference` inside `boost::asio::detail::scheduler`; CMake 4.2 enables `CMAKE_CXX_SCAN_FOR_MODULES` by default for C++23 targets.
- **Mitigation:** Scope `-Wno-null-dereference` solely to GCC non-Debug builds (keeping full `-Wnull-dereference -Werror` in Debug/ASan and Clang) and set `CMAKE_CXX_SCAN_FOR_MODULES OFF` in top-level `CMakeLists.txt`.

### PIT-BUILD-09: Root CMake `enable_testing()` Must Precede `add_subdirectory(...)` (`VERIFIED_PHASE_4` — `#76/#82`)
- **Symptom:** Running top-level `ctest --test-dir build/<preset>` discovers `0` tests for subdirectories added before `enable_testing()`, forcing manual `-test-dir build/<preset>/libs/<mod>` invocations.
- **Root Cause:** CMake only emits `add_test()` registrations into the root `CTestTestfile.cmake` for subdirectories processed **after** `enable_testing()` is called in the top-level `CMakeLists.txt`.
- **Mitigation:** Place `enable_testing()` (and `include(CTest)`) **before** the first `add_subdirectory(...)` in root `CMakeLists.txt` so every `libs/*`, `daemons/*`, and `apps/*` test suite auto-discovers at top-level `ctest`.

### PIT-BUILD-10: CPack Multi-Arg `set(CPACK_PACKAGE_DESCRIPTION "a" "b")` Semicolon Injection (`VERIFIED_PHASE_4` — `#73/#74`)
- **Symptom:** Generated `CPackConfig.cmake` and Debian `DEBIAN/control` inject literal leading `;` characters at the start of lines 2–N (`;implementation...`, `;desktop...`).
- **Root Cause:** Multi-argument `set(VAR "line1\n" "line2\n")` creates a `;`-delimited CMake list rather than a concatenated string.
- **Mitigation:** Always build multi-line CPack/metadata strings with `string(CONCAT CPACK_PACKAGE_DESCRIPTION ...)` (or a single string literal) and verify `CPackConfig.cmake` contains zero stray `;` separators.

---

## 3. Linux Multimedia, Wayland, PipeWire & USB Pitfalls

### PIT-GPU-01: Dual-GPU Node Mismatch (NVIDIA `renderD128` vs AMD `renderD129`) — `VERIFIED_ENV`
- **Symptom:** VA-API fails on `/dev/dri/renderD128`; `av1_nvenc` / `av1_vaapi` fail; cross-GPU DMA-BUF import triggers slow PCIe readbacks.
- **Root Cause:** On `devbox`, `renderD128` is NVIDIA RTX 3060 (NVENC + Vulkan Video H.264/HEVC only; no VA-API, no AV1) while `renderD129` is AMD iGPU (VA-API + Vulkan Video H.264/HEVC only; no AV1). GNOME renders on RTX 3060.
- **Mitigation:** Probe per-device encoder entrypoints across all `/dev/dri/renderD*` nodes; match encoder GPU to compositor GPU; only advertise AV1/HEVC-10bit after live probe succeeds.

### PIT-GPU-02: Low-Latency Hardware Encoder Bitstream Traps (HMD Decoder Compatibility) — `VERIFIED_BINARY`
- **Symptom:** PICO HMD stalls after packet drops, shows high decode latency, or rejects keyframes during ABR recovery.
- **Root Cause (verified in WP-5 `IsClosedRandomAccessPoint @0x1001a5308`):** HMD & ABR require **4-byte Annex-B `00 00 00 01`** (never AVCC/HVCC), **0 B-frames**, and **strict closed-RAP IDR** frames containing inline `SPS+PPS+IDR(5)` (H.264), `VPS+SPS+PPS+IDR(19/20)` (**HEVC CRA `21` is rejected!**), or `OBU_SEQUENCE_HEADER + strict KEY_FRAME` (AV1, within first 32 OBUs).
- **Mitigation:** Force `B-frames = 0`, `closed_gop = 1`, `disableCRA = 1`, `repeat_headers = 1`, explicit VUI colorimetry & `video_full_range_flag`, and verify every keyframe against the closed-RAP check.

### PIT-WAYLAND-01: GNOME Wayland `ScreenCast` Portal Persistence & Cursor Metadata
- **Mitigation:** Store portal restore tokens (`persist_mode = 2`), align `cursor_mode` (`SPA_META_Cursor`) with WP-7 cursor polling to avoid double cursors, and handle damage-driven sparse frames with steady encoder cadence.

### PIT-AUDIO-01: PipeWire Virtual Node Quantum, Clock Drift & Crash-Safe Default Restoration — `VERIFIED_BINARY`
- **Root Cause:** Host PipeWire defaults to `quantum=1024` (`21.3 ms`) while PICO expects exact **10.00 ms (`1,920 B` = `480` frames @ 48 kHz/2ch/S16LE)** raw PCM chunks with 0-byte audio header (WP-6). Switching default sink without crash cleanup silences desktop speakers if daemon crashes.
- **Mitigation:** Request `node.latency = "480/48000"` + SPSC repacketizer to emit exact `1,920 B` chunks; run `AudioJitterBufferSimple` (`[40..150] ms` + Hann/50 Hz HPF PLC); implement the 3-layer crash safety design in [kb/07-audio-pipeline-and-pipewire.md](kb/07-audio-pipeline-and-pipewire.md) §5.5 (explicit metadata restore, PipeWire auto-teardown on `SIGKILL`, and `$XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json` startup recovery).

### PIT-USB-01: Linux `libusb` Kernel Driver Detach, `udev` Permissions & Mandatory `iProduct` Filter — `VERIFIED_BINARY`
- **Symptom:** `LIBUSB_ERROR_ACCESS` without `sudo`; `LIBUSB_ERROR_BUSY` claiming USB interface; valid PICO VID/PID device silently ignored.
- **Root Cause (verified in WP-2):**
  1. macOS `libps_base` does **NOT** use AOA (`TransportType::aoa=2` returns `nullptr`) and does **NOT** import `libusb_set_auto_detach_kernel_driver`. On Linux, kernel drivers/ADB contend for composite interfaces (`0x2d40`, `0x05c6`).
  2. `UsbHostAsync::CheckInDevice` (`0xaece4`) requires BOTH a match in the 30-entry VID/PID allowlist (`0x2d40:0x00c0..0x00cb`, `0x00cd..0x00d8` [skipping `0x00cc`!], `0x00b4..0x00b7`; `0x05c6:0x9101..0x9102`) **AND** lowercased `iProduct` containing `"swan"` or `"space"`.
  3. Bulk IN `LIBUSB_TRANSFER_TIMED_OUT` (1,000 ms) is **non-fatal** and must immediately resubmit!
- **Mitigation:** Always call `libusb_set_auto_detach_kernel_driver(handle, 1)` before `libusb_claim_interface`, ship `udev` rules (`MODE="0660", TAG+="uaccess"`) for `2d40` & `05c6`, preserve the `"swan"`/`"space"` check, and treat bulk IN timeouts as non-fatal resubmits.

### PIT-INPUT-01: Wayland Input Injection (`libei`) vs `/dev/uinput` Multi-Monitor Mapping
- **Mitigation:** Prefer `RemoteDesktop` portal + `libei-1.0` on Wayland (`libei-dev 1.5.0` pre-installed), falling back to `/dev/uinput` or X11 `XTest`; use verified WP-7 keycode tables (note `ps_rpc` already defines `InputDeviceType::kInputDeviceKeyboardUInput = 4`).

### PIT-NET-01: Active VPN / TUN Interfaces Breaking LAN Discovery (`VERIFIED_ENV`)
- **Root Cause:** `devbox` runs active `FlClash` TUN (`198.18.0.1/30`) and Docker/LXC bridges alongside `wlp7s0` (`192.168.1.5/24`). Also note macOS `ps_base::GetLocalIps()` (`0x2ed2c`) is a broken stub that leaks `getifaddrs` and returns `{}`!
- **Mitigation:** Implement clean `getifaddrs` + `freeifaddrs` filtering out loopback/TUN/point-to-point/container bridges by default when binding mDNS and UDP broadcast.

---

## 4. Wire Protocol & Upstream Compatibility Pitfalls (`VERIFIED_BINARY` / `VERIFIED_JS` — WP-1..10 ALL VERIFIED)

### PIT-WIRE-01: `+1` Enum Numeric Shifts Between `ps_common` (C++) and `ps_rpc` (Protobuf) (`WP-1`)
- **Symptom:** HMD misidentifies headset as controller, left as right, or rejects tracking origin / session state.
- **Root Cause (`ps_rpc::cvt::Convert` in `ps_server`):** `ps_common::{DeviceType, SideType}` are 0-based with `-1 (0xffffffff)` = Undefined, while `ps_rpc::{DeviceType, SideType}` are 1-based with `0` = Undefined (`+1` shift). Same `+1` shift applies to `DeviceTrackingOrigin` and `SessionStateType`. (`ConnectionType`, `Direction`, `PackageType`, `Audio/VideoCodecType`, `VideoBitDepth`, `GraphicsImageType` are 1:1.)
- **Mitigation:** Centralize all C++ <-> Protobuf enum conversions in one unit-tested converter module matching [kb/02-protobuf-and-wire-models.md](kb/02-protobuf-and-wire-models.md) §3. Also beware duplicate error code `0x1000042a` (`kConnectToOldVersionDevice` & `kAudioDeviceModuleNotInited`).

### PIT-WIRE-02: Switch Channel (`ch=S`) Has NO `ps_rpc::Rpc` Header, While `ch=0` & EventStream (`ch=E`) DO (`WP-4`)
- **Symptom:** HMD drops every Switch control message with parse error, or EventStream fails to dispatch poses/haptics.
- **Root Cause:** Channel `0` uses `ps_rpc::Rpc` (`0x10`/`0x2000|cmd`/`0x30`/`0x40`) and EventStream (`ch = E`, reliable TCP3/USB2 — NOT UDP!) uses `ps_rpc::EventServer` (`0x20 0xC9` Notify), whereas Switch channels (`ch = S`) transmit **bare serialized `ps_rpc::EventMessage` protobufs with zero `ps_rpc::Rpc` header byte**. Furthermore, `EventMessage.event_type` MUST be the **unqualified** short message name (`Descriptor::name()`), NOT `full_name()`.
- **Mitigation:** Enforce distinct framers per channel role (`ControlRpc` vs `BareSwitch` vs `EventStreamServer`) and validate `event_type` has no `.` package prefix.

### PIT-WIRE-03: Mixed Endianness & `+0x38` Unit Bug in Video Headers (`WP-5`)
- **Symptom:** Corrupted HMD 6DoF pose reprojection, NaN gaze coordinates, or 1,000,000× inflated GPU render latency in `PicoDynamicPacket`.
- **Root Cause:**
  1. Across `PicoDynamicPacket` (60 B) and all 7 `PICODynamicExtensionPacket` TLVs, every integer (`u16`/`u32`/`i64`/`u64`) is **big-endian**, while every `float` is raw **IEEE-754 little-endian**!
  2. In `PicoDynamicPacket` (`PackageType = 3`) offset `+0x38`, upstream `VideoSenderDynamic` (`0x1001b04a0`) writes raw nanoseconds (`gpu_render_time_ns`), whereas `VideoReceiverDynamic` (`0x1001c78fc`) interprets `+0x38` as milliseconds (`* 1,000,000`).
  3. `VideoReceiverExtension` strips `CodecInfo` (ext `3`) before forwarding frames to the decoder.
- **Mitigation:** Write explicit endianness helpers (`write_be32`/`write_be64`/`write_f32_le`) with golden byte-vector unit tests; prefer `PackageType = 4` (`PICODynamicExtensionPacket`) where `TimeStatics` (`2`) carries unambiguous `be64` nanoseconds.

### PIT-WIRE-04: macOS vs Linux `errno`, Socket Option & `SCM_RIGHTS` Constant Drift (`WP-2`)
- **Symptom:** TCP3 transparent `PRC1` reconnect never triggers on Linux network glitches, TCP keepalive fails `setsockopt(EINVAL)`, or Domain FD passing fails `sendmsg`.
- **Root Cause:** macOS binary hardcodes macOS numeric `errno` values (`ENETDOWN=50..ECANCELED=89` vs Linux `100..125`), macOS `TCP_KEEPALIVE=0x10` (Linux `TCP_KEEPIDLE=4`, `TCP_KEEPINTVL=5`, `TCP_KEEPCNT=6`), macOS `IP_TOS=3`/`IPV6_TCLASS=36` (Linux `1`/`67`), and macOS `MSG_NOSIGNAL=0x80000`/`SOL_SOCKET=0xFFFF` (Linux `0x4000`/`1`). Also note `TransportSession::Config` puts `packet_flag` (`+0x08`) **before** `channel_flag` (`+0x09`), and TCP3/LocalStream watchdogs synthesize literal `error_code(123, generic_category())` which MUST stay non-transient!
- **Mitigation:** Always use symbolic POSIX/Linux `<cerrno>` / `<netinet/tcp.h>` / `<sys/socket.h>` constants (never copy raw macOS integer literals).

### PIT-WIRE-05: Upstream `SharedSingleBufferImpl` & `Domain` Recv Bugs (`WP-2`)
- **Root Cause:** `SharedSingleBufferImpl` (`Write`/`Read`) indexes `data[i]`/`buf[i]` instead of `[i - offset]` when `offset > 0`, and `ResetPrivate` calls `shm_unlink` instead of `sem_unlink` on `<name>_mtx` (unused on macOS). `TransportSessionDomain::ThreadMsgDataRecvProcess` never calls `recvmsg`.
- **Mitigation:** Do not replicate upstream bugs in Linux clean-room code; fix indexing, use `sem_unlink` (or POSIX `memfd`/Unix sockets), and implement `recvmsg` + `MSG_CMSG_CLOEXEC` if FD passing is used.

### PIT-WIRE-06: Upstream Frontend Renderer Quirks & Linux `platform()` Gaps (`WP-9`)
- **Root Cause:** In `v20.6.7` renderer JS: (1) `gU("video")` compares `codec == "hevc"` vs default `"avc"` (Reset stuck enabled); (2) `gU("audio")` hardcodes `volume: 50` vs macOS `80`; (3) `feedback-result` expects `"freqency"` (typo); (4) `update-desktop-streaming-statistics` matches display IDs via `atob(stat.description).replace(/\0+$/g, "")` (base64 + NUL trim!); (5) `platform() === "linux"` hides Export Local Logs (`darwin || win32`), hides Game Perf Panel (`win32`), and crashes if `manifest.linux` is missing.
- **Mitigation:** Fix all 5 UI bugs in OpenPICOConnect Linux UI and explicitly handle `platform === "linux"` across all feature gates ([kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md)).

### PIT-WIRE-07: Asymmetric Discovery/Handshake — Outbound TCP3, HMD-Only `ConnectToPeerService` & USB Keep-Alive (`WP-3`)
- **Symptom:** Linux host waits forever for HMD to connect over Wi-Fi; sending `ConnectToPeerService` (`0x65`) from PC breaks handshake; disconnecting USB forces physical replug.
- **Root Cause (`VERIFIED_BINARY`):**
  1. `ServiceDetectorImpl::CheckInTcpClient` (`0x10017bd18`) uses tie-breaker `remote_id < local_id`. Because HMD IDs start with `"hmd_"` and PC IDs start with **`"xre_"`** (`"hmd_" < "xre_"`), the **PC host MUST initiate outbound Wi-Fi TCP3** to the HMD (`DnssdServiceMac` is browse-only on `_picoxrss2._tcp`, ignoring TXT; UDP `61537` broadcasts raw `BroadcastMessage` with password `"PicoStreamingServiceDiscoveryBroadcast000"`).
  2. `PeerServiceConnection::SendConnectRequest` (`0x10003e0d8`) gates on `service_type == 0` (**HMD ONLY**). PC (`service_type == 1`) MUST stay passive in `kStarted`, send `KeepAliveReq` (`0xBB9`) with non-empty `service_version`, and reply when HMD sends `ConnectPeerServiceReq` (`0x65`).
  3. On USB (`type == 3`), `ApplyConnectPermissionRequest` **bypasses `connect.verification`**, active PC disconnect **keeps the USB transport alive** (unlike Wi-Fi `StopByLocalUser`), and `kUsbSessionOffline` triggers a **5,000 ms cumulative grace recovery** rebinding channels without restarting encoders.
- **Mitigation:** Implement exact `"xre_<8>"` ID prefix, passive PC handshake responder, USB auth bypass + keep-alive + 5 s grace timer ([kb/04-discovery-pairing-clocksync.md](kb/04-discovery-pairing-clocksync.md)).

### PIT-WIRE-08: `ClockSync` Uses Monotonic `CLOCK_MONOTONIC` Microseconds, NOT Unix Epoch (`WP-3`)
- **Symptom:** Huge negative/garbage frame latency or rejected `ClockSync` samples.
- **Root Cause (`VERIFIED_BINARY`):** `ps_base::TimeUtil::TimestampUs()` reads `std::chrono::steady_clock` (`CLOCK_MONOTONIC` us), NOT `system_clock` / Unix epoch; `ToRemoteTimeUs` uses raw `latest_sample_.offset_us` (`trunc_div2((t2-t1)+(t3-t4))`).
- **Mitigation:** Use `std::chrono::steady_clock` microseconds exclusively for `ClockSync` (`cmd_id = 3002`, `100 ms` start / `1000 ms` period / `500 ms` timeout).

### PIT-WIRE-09: Keycode Layout Overrides (German Y<->Z / Japanese JIS), Anti-Echo `0x91c0` & Outgoing Numpad Remap (`WP-7`)
- **Symptom:** German QWERTZ users get swapped Y/Z keys, Japanese JIS keys break, remote input triggers infinite HMD<->PC echo loops, or PC->HMD numpad keys send wrong digits.
- **Root Cause (`VERIFIED_BINARY`):**
  1. `Keyboard::GermanPhysicalVk` (`0x65b84`) maps **`53 -> 0x06` (Y->Z)** and **`54 -> 0x10` (Z->Y)** (note index `0` = `53` returns before the jump table in BOTH German and Japanese `0x65a40`!).
  2. All HMD->PC synthetic events MUST carry anti-echo tag (`0x91c0` on macOS; portal/seat separation on Linux) so `EventTap`/`InputCapture` never echoes them back.
  3. Outgoing PC->HMD `InputDeviceEvent{type=4}` remaps evdev numpad `71..82` via `g_6e088 = {8, 9, 10, 74, 5, 6, 7, 78, 2, 3, 4, 11}`.
- **Mitigation:** Reuse the verified 119+144+10+JP(14)/DE(6)/UK(1) tables and `g_6e088` remap in [kb/08-capture-display-input-clipboard.md](kb/08-capture-display-input-clipboard.md), composing Android->evdev in a single hop on Linux.

### PIT-WIRE-10: Upstream `addon_arm64.node` & `libpico_connect_core` Bugs (Do Not Replicate!) (`WP-7`)
- **Root Cause (`VERIFIED_BINARY`):**
  1. `ConnSDK_SetOriginForDisplay` (`0x7ca0`) discards the core return value and **always returns `false`** (and throws a copy-paste `"SetPrivacyForDisplay"` error when null).
  2. `OverlaySDK_InitOverlaySDK` (`0x8af4`) checks `connect_core_dll == 0` instead of `overlay_bridge_dll == 0`.
  3. `CheckIfSupportSuchCodecType` unconditionally returns `true` on macOS.
  4. `SystemInfo::GetSystemNetType` (`0xdb60`) returns `1` (not `-1`) when IP is not found, throwing `-1` ONLY on `getifaddrs()` failure; `GetSystemPowerType` always throws `-1` on macOS.
- **Mitigation:** Fix all 4 defects cleanly in Linux `openpico_capture_core` and desktop shell ([kb/08-capture-display-input-clipboard.md](kb/08-capture-display-input-clipboard.md)).

### PIT-WIRE-11: Main-Process Wire Transforms, Config Defaults & Upstream Main Bugs (`WP-8`)
- **Symptom:** HMD rejects Wi-Fi pairing despite Guest Mode; video sharpening explodes (`75.0` instead of `0.75`); non-DPVR gamma looks washed out; `AddVirtualDisplay` floods HMD with conflicting topology events; `save-rate-info` silently does nothing.
- **Root Cause (`VERIFIED_JS` / `VERIFIED_BINARY` — WP-8 cross-verified with WP-3/6/9):**
  1. `ChangeConfigEvent` / `InitializePICOConnectInfoEvent` expect **flat** `connect: { autoConnect, verification: boolean, token: string, confirmWirelessConnect?, autoKmReverseControl? }` (matches WP-3 `0x1000bbdd8` — NEVER nest `verification` as an object!).
  2. BOTH `game.sharpenRate` and `desktop.sharpenRate` (`0..100` in UI/`settings.json`) MUST normalize via **`val < 95 ? val / 100 : 0.95`** (capped at `0.95`) before sending to `ps_server`. Non-DPVR `gamma` scales by **`0.9 * game.gamma`**; `controllerSensitivity = Math.round(0.5 * val)`; `audio.volume` maps to `micVolume`.
  3. Main default `T` (`SFI#82249`) sets `general.closeToTray: true` whereas renderer `zN` initializes `false`; `q()` (`SFI#82551`) has an upstream bug calling `P()` (`discovery.json`) instead of `G()` (`security.json`) when `security.json` is missing; `save-rate-info` has `0` main handlers (dead preload stub); `Info.plist` declares `picoconnectpcswan` while main registers `pico-connect-sw`.
  4. `AddVirtualDisplay` triggers OS display-topology storms unless buffered/compacted (`SFI#84419`) so `AddVirtualDisplayResponse` arrives before compacted `UpdateDisplay*` events.
- **Mitigation:** Implement exact flat `connect`, `sharpenRate <= 0.95`, `0.9 * gamma`, `micVolume`, and `AddVirtualDisplay` event coalescing in the Linux orchestrator; fix the `security.json` and `closeToTray` defaults ([kb/09-app-orchestration-and-ui-ipc.md](kb/09-app-orchestration-and-ui-ipc.md)).

---

## 5. Phase 4–5 Implementation, Concurrency & UI Pitfalls (`VERIFIED_PHASE_4..5`)

### PIT-IMPL-01: `libusb_cancel_transfer` Async Close UB & `dlopen` Handle Lifetime (`#84/#89`)
- **Symptom:** Closing a USB2 session while bulk IN transfers are active triggers use-after-free/UB inside `libusb`, leaks `bulk_in_transfer_`, or crashes if a `TransportSessionUsb2` outlives `TransportServerUsb2` and `dlclose("libusb-1.0.so.0")` runs prematurely.
- **Root Cause:** `libusb_cancel_transfer()` completes asynchronously on the event-handling thread; calling `libusb_clear_halt()`/`libusb_release_interface()`/`libusb_close()` while `inflight_transfers_ > 0` violates libusb's teardown contract, and non-owning function-pointer views dangle after `dlclose`.
- **Mitigation:** Enforce strict `Transfer -> DeviceHandle -> LibusbContext -> dlopen` ownership via a shared `LibusbBundle` (`std::shared_ptr` aliasing `const LibusbApi`), free cancelled transfers inside their completion callback, and defer `clear_halt`/`release_interface`/`close` until `inflight_transfers_ == 0`.

### PIT-IMPL-02: Boost.Asio Destructor `shared_from_this()` Crash & `TaskQueue` Shutdown Ordering (`#84/#89`)
- **Symptom:** Destroying a running `TransportServer*` or `TransportClient*` without calling `Stop()` first throws `std::bad_weak_ptr`, or races closing a socket while worker threads are executing async handlers; calling `SendData` during TCP3 reconnect sends payload before `PRC1` hello.
- **Root Cause:** Calling `Stop()` -> `shared_from_this()` inside `~T()` is undefined (`std::bad_weak_ptr`) once the refcount hits `0`; closing sockets before joining the owned `TaskQueue` races with in-flight Asio completions; capturing raw `this` in long-lived recv loops (e.g. `FdRecvLoop`) can self-destroy mid-callback.
- **Mitigation:** Never call `shared_from_this()` in destructors; always stop/join owned `TaskQueue` threads **before** closing sockets/acceptors; capture `weak_from_this()` in long-lived loops and lock a `shared_ptr` around callbacks; gate TCP3 sends behind `socket_connected_` set only after `PRC1` hello enqueue.

### PIT-IMPL-03: Protobuf `ToProto` Non-Idempotency on Reused Messages & `NaN` Float-Cast-Overflow UB (`#77/#78`)
- **Symptom:** Reusing a pooled `ps_rpc::SessionParam`/`VideoFrame`/`VideoFrameExtension`/`GraphicsImage`/`DevicePose` across frames appends duplicate repeated entries or leaves stale `oneof`/optional fields; passing `quiet_NaN()` to `CalculateCutVal(compression)` triggers UBSan `float-cast-overflow`.
- **Root Cause:** Protobuf setters overwrite scalar fields but `add_*()` appends to repeated fields and omitted optional/`oneof` branches retain prior values; IEEE-754 `NaN` evaluates both `x < 0` and `x >= 1` as `false`, bypassing naive range guards.
- **Mitigation:** Always clear repeated/optional/`oneof` fields (`Clear()` or `clear_*()`) at the start of every `ToProto(...)` converter and test reused-object idempotency; guard float bounds using negated inclusive form **`if (!(x >= 0.0F && x < 1.0F)) return 0;`** so `NaN`/`Inf` are always rejected.

### PIT-IMPL-04: React 18 `<StrictMode>` Impure Updaters, Debounce Clobbering & WebKitGTK `openpico:` CSP (`#85/#86`)
- **Symptom:** Under React 18 `<StrictMode>`, countdown timers invoke callbacks twice or emit cross-component `setState` warnings; rapidly editing two debounced settings (or two Swift bone toggles) within `500 ms` drops the first IPC update; WebKitGTK-4.1 blocks bundled JS/CSS served on `openpico://app/`.
- **Root Cause:** Calling parent callbacks inside `setState(prev => ...)` violates React 18 updater purity; storing one shared `timerRef` cancels unrelated pending IPC updates; default `'self'` CSP directives can reject custom URI schemes in WebKitGTK-4.1.
- **Mitigation:** Keep state updaters strictly pure (track countdown in local closure and fire side-effect outside `setState`); key debounce timers in per-field `Map<string, number>` cleared on unmount (syncing `settingsRef.current` synchronously); include explicit `openpico:` in `script-src` and `style-src` CSP directives in both `index.html` and `offscreen.html`.

### PIT-IMPL-05: Boost.Asio `Close()`/`Stop()` Worker-Thread `~Transport*()` UAF & `owns_task_queue_` Move Bug (`#130/#135/#140`)
- **Symptom:** Under `-O3` Release stress, synchronous `Close()`/`Stop()` triggers a segfault (`~Transport*()` running inside its own `TaskQueue` worker thread after `done.set_value()` unblocks the caller), or transports constructed with a caller-supplied `TaskQueue` steal ownership and call `Stop()` on the caller's queue.
- **Root Cause:** Capturing a strong `shared_ptr<Self>` inside a barrier lambda posted to `TaskQueue` lets the worker drop the final reference right after `done.set_value()` (causing self-join/UAF); declaring `task_queue_` before `owns_task_queue_` initialized `owns_task_queue_` from a moved-from `task_queue_ == nullptr`!
- **Mitigation:** Pin `self` on the **caller** stack across `try { fut.get(); } catch (const std::future_error&) {}` and capture raw `this` (never strong `self`) in synchronous barrier lambdas; use `weak_from_this()` in all async posts; declare `owns_task_queue_` **before** `task_queue_` in every transport class and guard destructors with `!IsCurrentThread()`.

### PIT-IMPL-06: VA-API `uint32_t` RC Overflow (`>=43 Mbps`), Mid-Stream IDR POC Reset, AMD VCN CBR Stuffing & NVENC CUDA TLS (`#116/#118`)
- **Symptom:** VA-API encoding breaks or produces corrupt bitrates at `>= 43 Mbps`; AMD VCN emits corrupt CBR filler at `60–100 Mbps`; mid-stream IDRs desync decoder POC/frame numbering; cross-thread NVENC `Encode()` fails CUDA context checks.
- **Root Cause:** `target_kbps * 100U` overflows `uint32_t` near `42.95 Mbps` (`UINT32_MAX / 100`); AMD VCN CBR bit-stuffing pads frames aggressively unless `disable_bit_stuffing = 1`; reusing monotonic `frame_num`/POC across IDRs violates H.264/HEVC closed-GOP rules; leaving the CUDA context bound to the `Initialize()` thread breaks calls from a separate capture/encode thread.
- **Mitigation:** Perform VA-API RC math in `uint64_t` (clamped to `UINT32_MAX`), set `disable_bit_stuffing = 1` & `disable_frame_skip = 1`, reset per-GOP `gop_frame_num_` / POC / `CurrPic.frame_idx` to `0` on every IDR, always `vaTerminate()` on failed `vaInitialize()`, and pop the CUDA context with `cuCtxPopCurrent_v2` at the end of `NvencEncoder::Initialize()` (pushing/popping cleanly per encode call).

### PIT-IMPL-07: PipeWire `PW_STREAM_FLAG_RT_PROCESS` Real-Time Safety & Arbitrary-Quantum 10 ms Repacketizer (`#104/#108`)
- **Symptom:** PipeWire RT audio callbacks stall/xrun or trip TSan/ASan under varying graph quanta (`1024`/`512`/`256`/`37` frames), or produce false underruns when PipeWire quantum != `480` frames (`10 ms`).
- **Root Cause:** Any heap allocation, mutex lock, or logger string formatting inside `PW_STREAM_FLAG_RT_PROCESS` violates hard RT constraints; pulling variable quanta directly from `AudioJitterBufferSimple` breaks PICO's `1,920 B` (`480` stereo S16LE frames) 10 ms framing.
- **Mitigation:** Pre-allocate all DSP/jitter scratch buffers (`SmoothMuteWorkspace`, `4096`-frame scratch) in `Init()`, swap `AudioSink` via `std::atomic<std::shared_ptr<AudioSink>>`, emit atomic counters only (zero logging) on RT threads, call `pw_stream_disconnect()` before `pw_stream_destroy()`, guard `SPA_CHUNK_FLAG_CORRUPTED`/bounds/4-byte alignment, and run a lock-free `AudioRenderRepacketizer` pulling exact `1,920 B` chunks regardless of PipeWire quantum.

### PIT-IMPL-08: `CaptureSessionController` AB-BA Thread-Join Deadlock & `RealConnectCoreAdapter` Lock-Free Trampoline (`#120/#141`)
- **Symptom:** Calling `StopCapture`/`StopAll`/`Finalize` hangs permanently on threaded capture backends (`X11ShmCapture`/`PortalPipeWireCapture`); incoming `AddVirtualDisplayRequest`/`SetPrivacyModeRequest` deadlocks `openpico-connect` immediately on the first call.
- **Root Cause:** Holding `CaptureSessionController::mutex_` across `backend_->StopCapture()` (`thread.join()` / `pw_thread_loop_stop`) deadlocks when the capture thread invokes `on_error_stopped`/`on_size_change` acquiring `mutex_`; holding a non-recursive `g_callback_mutex` across C ABI trampolines deadlocks when the orchestrator synchronously calls back into `CoreHandler` on the same thread.
- **Mitigation:** Split `CaptureSessionController` locking into `backend_op_mutex_` (serializing blocking `backend_->*` ops, never acquired by callbacks) + leaf `mutex_` (state maps only, never held across backend calls) with owning `shared_ptr` backend references; use `std::atomic<IConnectCoreCallbacks*>` in `RealConnectCoreAdapter` (clearing atomically before `::Finalize()` joins `CoreHandler` threads).

### PIT-IMPL-09: Authoritative `ConnectionType()` Auth Check & Pre-Handshake Empty `KeepAlive` `connection_id` (`#126/#129`)
- **Symptom:** A malicious Wi-Fi TCP peer spoofing `req.connection_type() == kConnectionUsb` could bypass token verification; valid HMDs sending pre-handshake `KeepAliveReq` (`0xBB9`) with empty `connection_id` get falsely rejected.
- **Root Cause:** Trusting client-supplied `ApplyConnectPermissionRequest.connection_type` instead of the server's actual transport channel type opens a Wi-Fi auth bypass; upstream `ps_server` (`0x10003d128`) explicitly tolerates empty `connection_id` before `ConnectPeerServiceReq` (`0x65`) completes.
- **Mitigation:** Always check the server session's authoritative `ConnectionType()` when deciding USB auth bypass, and accept empty `connection_id` in pre-handshake `KeepAliveReq`/`KeepAliveResp`.

### PIT-IMPL-10: Cross-Layer Wire JSON Parity Traps (`micVolume`, `ChangeConfigEvent.contents`, Enums, `bitrateMbps`, `bodyTracker`) (`#141/#144/#150/#156/#157`)
- **Symptom:** `PICOConnectExternal::JsonToProto` rejects outgoing events (`kParseJsonToMessageFailed` / `kInvalidEventType`), `openpico-server` aborts `ChangeAudioConfig` when `micVolume` is `80`, partial `ChangeConfigEvent` patches wipe `connect.token`, or CLI bitrate / overlay bone updates are ignored.
- **Root Cause:** Five subtle upstream wire rules caught during cross-layer audit:
  1. `ps_server` (`0x10015c524..0x10015c530`) expects wire JSON `audio.micVolume` in **`[0..100]`** and divides by **`100.0f`** before `SetMicrophoneVolume(0..1)`.
  2. `ChangeConfigEvent.contents` is a Protobuf **`string`** (JSON-encoded string, NOT a nested JSON object), and partial patches MUST recursively merge onto cached config so `connect.{verification,token}` and `abr` keys are never erased.
  3. `PICOConnectExternal::ProtoToJson` uses `always_print_enums_as_ints = false`, so incoming `connection_type` / `display_type` / `state` arrive as **string enum names** (`"kConnectionUsb"`, `"kConnectionTcp"`), and all `result` fields are `ps_rpc.Result` objects `{result_code, description}`.
  4. Wire `ChangeConfigEvent.contents.game` uses **`"bitrateMbps"`** (not local `settings.json`'s `"bitrate"` map), and nests **`"bodyTracker"`** under `"game"`.
- **Mitigation:** Enforce an automated `AllOutgoingJsonEventsPassClientSdkJsonToProto` test in `apps/desktop_shell`, divide JSON `micVolume` by `100.0f` in `AudioDeviceManager`, emit `0..100` `micVolume` and `game.bitrateMbps` in `apps/cli`, and recursively merge partial `ChangeConfigEvent` payloads in `daemons/server`.

### PIT-IMPL-11: Async-Signal-Safe `fork()`, Double-Fork Daemon Spawn, `tar --force-local` & Symlink-Skip Traversal (`#144/#146`)
- **Symptom:** Calling `fork()` inside multi-threaded C++ libraries deadlocks allocator locks; spawning `openpico-server` leaves zombie children; `logs export` fails on filenames containing `:` (ISO timestamps) or exfiltrates symlinked host files.
- **Root Cause:** Building `std::vector`/`std::string` `argv` after `fork()` is async-signal-unsafe; single-`fork()` without reaping leaks zombies; GNU `tar` interprets `:` in archive paths as `host:file` without `--force-local`; `fs::is_regular_file()` follows symlinks and range-for `recursive_directory_iterator` throws on unreadable subdirs.
- **Mitigation:** Build the entire `char* argv[]` array before `::fork()`, redirect child stdio to `/dev/null`, loop `waitpid` on `EINTR`, use double-fork for detached daemon launches, pass `--force-local` to `tar` with `0700` staging dirs, and traverse logs with `directory_options::skip_permission_denied`, explicit `entry.is_symlink(ec)` skips, and non-throwing `it.increment(ec)`.

### PIT-IMPL-12: Live Physical HMD Discovery Trigger, TUN/VPN Broadcast Blackhole & Primary IPC Eviction (`#180/#184/#185/#186`)
- **Symptom:** Against a real physical PICO headset (`hmd_q4W63LI9` / `PB3210MGLC070181B` / `swan` v`2.5.6.7`) over live Wi-Fi: (1) TCP3, KeepAlive, ClockSync, and Switch channel allocation all succeed, yet the PC never appears in the headset's "Available Computers" list and HMD never sends `ApplyConnectPermissionRequest`; (2) zero outgoing UDP `61537` broadcasts ever hit `wlp7s0` when a TUN VPN (`FlClash`) is active; (3) a transient 2nd `PICOConnectExternal` IPC client (e.g. probe/CLI) evicts the live GUI client and leaves the daemon with no primary client once it exits.
- **Root Cause (proven via live `tcpdump`, A/B wire probe & `zword` on `ps_server`):**
  1. **Missing peer-prepared trigger (`SwitchPicoConnectExternal::AllocateRemoteChannel @ 0x10007c184`):** When the desktop UI initializes *before* an HMD connects, the HMD waits indefinitely for `ResetConnectPermissionEvent { reason = kConnectPermissionInited (0x100003fd), state_type = connect_state_ }` on its `"PICOConnect"` Switch channel (`ch=S`) **strictly after** the PC replies on `ch=0` to `AllocateSwitchChannelEvent` (with empty `event_type = ""`, per `0x1000723fc`). Live A/B proof on `192.168.1.9:32913`: without it -> 5+ s silence; with it -> real HMD emitted `ApplyConnectPermissionRequest` **62 ms** later!
  2. **Linux TUN policy-routing blackhole:** Policy rule `lookup 2022 -> dev FlClash` routes `255.255.255.255:61537` exclusively out the TUN interface (`198.18.0.1`), never reaching physical Wi-Fi (`wlp7s0`); `TransportSessionUdp2::SendTo` also rewrote explicit destination IPs to `255.255.255.255` whenever `broadcast_flag == true`.
  3. **Primary client eviction (`SwitchPicoConnectExternal::AddConnectClient @ 0x10007ed18`):** Replacing an active `PICOConnectExternal` client unregisters the live GUI's `kProcessNotifyEvent` handler; upstream refuses a 2nd concurrent primary client with `kClientExisted` without disturbing the live client.
- **Mitigation:**
  1. Wire `SetPeerPreparedCallback` on the `"PICOConnect"` Switch manager and send `ch=0` `AllocateSwitchChannelEvent` `Result(kOk)` (`event_type = ""`) **strictly before** invoking the callback to emit `ResetConnectPermissionEvent(kConnectPermissionInited = 0x100003fd)` (reserving `kConnectPermissionReset = 0x100003fe` for config changes), with a 1-shot `500 ms` retry on `AllocateLocalChannel` timeout and populated `device_info`/`connection_type` on all `ApplyConnectPermissionResponse` paths.
  2. Enumerate active non-loopback `IFF_UP | IFF_BROADCAST` (`!IFF_POINTOPOINT`, case-insensitive virtual-interface filter) IPv4 interfaces via `GetLocalBroadcastAddresses()`, preserve explicit directed broadcast IPs in `TransportSessionUdp2::SendTo(..., broadcast_flag=true)`, and transmit `BroadcastMessage` to every physical subnet broadcast (e.g. `192.168.1.255:61537`) alongside `255.255.255.255:61537`.
  3. Reject a 2nd live primary IPC client (`PICOConnectExternal` / `StreamingControl`) with `kClientExisted` without touching the active client, and match upstream host identity (`service_name = hostname`, `device_version = "n/a"`, stable `/etc/machine-id` UUID).

### PIT-IMPL-13: Real-HMD Black-Screen Resolution — NVENC Flags ABI, Desktop Wire Order & Zero-Copy Wayland `DesktopFrameIpc` (`#196/#197/#200/#203/#204/#205/#210/#211`)
- **Symptom:** Real physical PICO headset (`hmd_q4W63LI9` / `swan` v`2.5.6.7`) connects over Wi-Fi, passes pairing, and enters desktop streaming, yet displays a permanent **black screen**.
- **Root Causes (proven across live GNOME Wayland `DP-6 3840x2160`, RTX 3060 NVENC & `zword` on `ps_server`):**
  1. **NVENC `NV_ENC_PIC_FLAGS` ABI bit-shift bug & unpadded surface rejection (`#200/#204`):** `NV_ENC_PIC_FLAG_FORCEIDR` is **`0x02` (`1 << 1`)** and `NV_ENC_PIC_FLAG_OUTPUT_SPSPPS` is **`0x04` (`1 << 2`)** — wrong shifts (`0x04`/`0x20`) silently emitted P-frames on mid-stream IDR requests (`0xBD 0x01`), deadlocking `VideoSendStream`'s ABR IDR gate forever! Additionally, `NvencEncoder` silently encoded gray on unsupported `kDmaBufFd`, and strict `(input.width == params_.width && input.height == params_.height)` checks rejected active `1280×720`/`1920×1080` frames fed into 64-px aligned `1280×768`/`1920×1088` encoder surfaces.
  2. **Desktop streaming wire order & `VideoStream` params (`ps_server 0x1000943c4`, `0x100096e38`, `0x10013c2a8`, `0x10014ed5c` — `#197/#211`):** Desktop streams MUST use **`PackageType::kDynamic (3)`** (NOT VR `kDynamicExtension = 4`), populate raw `render_width/height` & `effective_width/height` alongside 64-px aligned `video_codec_config.width/height`, isolate `config_json = cached["desktop"]` & `audio_config = cached["audio"]`, and transmit `SetStreamingSessionParamRequest` **STRICTLY BEFORE** forwarding `StartDisplayStreamingResponse` / `ChangeDisplayStreamingParamResponse`.
  3. **Wayland ScreenCast stub & cross-process frame drop (`#196/#203/#205/#210`):** `PortalPipeWireCapture` previously stopped after `CreateSession`; `ICoreServiceBridge::SubmitVideoFrame` dropped CPU BGRA pixels & process-local DMA-BUF FDs and truncated 64-bit `display_id`; and `openpico-server` ignored `SubmitVideoFramesEvent`.
- **Mitigation:**
  1. Fix NVENC ABI constants (`0x02`/`0x04`), return `kNotSupported` on `NvencEncoder` `kDmaBufFd`, implement top-left active CPU upload + black-pad margins (`FillNv12Padding`/`FillP010Padding`) in both `NvencEncoder` and `VaapiEncoder`, and clamp unset/negative `capture_start_timestamp_ns` in `VideoPacketizer`.
  2. Enforce desktop `PackageType::kDynamic (3)`, 64-px aligned codec dims + raw `render/effective` dims, H.264 8-bit hardware fallback (`0x100139474`), and `SetStreamingSessionParamRequest`-before-response ordering in `StreamingServiceDaemon` (plus empty/updated session param on `StopDisplayStreamingRequest`).
  3. Implement full async DBus `org.freedesktop.portal.ScreenCast` v5 (`CreateSession -> SelectSources (MONITOR=1 vs VIRTUAL=4, persist_mode=2 + atomic 0600 portal_tokens.json, cursor_mode=4) -> Start -> OpenPipeWireRemote -> SPA_PARAM_Buffers (MemFd|MemPtr)`) + single-pass `RGBA`/`RGBx`/`BGRx` -> `BGRA` swizzle & fixed-point resize + dedicated **`AF_UNIX SOCK_SEQPACKET`** zero-copy cross-process `DesktopFrameIpc` side-channel (`$XDG_RUNTIME_DIR/openpicoconnect/frames.sock`, triple-buffered `memfd` pool via `SCM_RIGHTS` + **64 B/frame** non-blocking `kShmSlotReady` + `kDmaBufFrame`, preserving full 64-bit `display_id`).

### PIT-IMPL-14: Wayland XTest Hijack & GNOME/libinput Dual `/dev/uinput` Device Split (`#242/#259`)
- **Symptom:** Under GNOME Wayland, PICO Smart Type keyboard & pointer input silently fail on native Wayland apps, or absolute pointer positioning breaks when injected via `/dev/uinput`.
- **Root Cause:** (1) Selecting `XTestInputBackend` when `WAYLAND_DISPLAY` is set only injects into XWayland clients, never GNOME Shell or native Wayland windows; (2) `libinput` / Mutter refuse to classify a single combined `/dev/uinput` device exposing both `EV_ABS` (`ABS_X/Y`) and `EV_REL` (`REL_X/Y`) as a clean `POINTER_MOTION_ABSOLUTE` device.
- **Mitigation:** Never select `XTest` when `WAYLAND_DISPLAY` is set (`libei` if `LIBEI_SOCKET` present -> `UinputInputBackend` primary); split `/dev/uinput` into two clean devices — `"OpenPICOConnect Virtual Keyboard"` (`EV_KEY` only) and `"OpenPICOConnect Virtual Pointer"` (`EV_ABS` `ABS_X/Y [0..65535]` + `BTN_*` + `REL_WHEEL/HWHEEL/_HI_RES`, **no `REL_X/Y`**); ship `/dev/uinput` udev rule (`MODE="0660", GROUP="input", TAG+="uaccess"`); prefer `cursor_mode = 2` (`Embedded`) so cursor is visible in capture; wire `ToggleVirtualKeyboardEvent` and multi-monitor `DisplayGeometry`.

### PIT-IMPL-15: NVENC v12 `NV_ENC_BUFFER_FORMAT_YUV420_10BIT` vs `ARGB` ABI Constant Swap SIGSEGV (`#265`)
- **Symptom:** Initializing 4K HEVC 10-bit Main10 NVENC immediately crashes with `SIGSEGV` inside `libnvidia-encode.so.1`.
- **Root Cause:** Hand-written `NV_ENC_BUFFER_FORMAT` header constants had `kBufFmtYuv42010Bit` set to `0x01000000U` (which is actually `NV_ENC_BUFFER_FORMAT_ARGB`!) instead of NVENC v12's true `0x00010000U`.
- **Mitigation:** Lock exact NVENC v12 constants (`kBufFmtYuv42010Bit = 0x00010000U`, `kBufFmtArgb = 0x01000000U`) and validate live across H.264 8-bit, HEVC 8-bit, AND HEVC 10-bit Main10 using native CUDA `NV_ENC_BUFFER_FORMAT_ARGB` GPU CSC (`cuMemAllocPitch_v2` + `nvEncRegisterResource`, dropping 4K HEVC from `34 ms` live -> `7.69 ms` p50) plus real `/usr/bin/ffmpeg` RGB pixel decode (`QG-2`).

### PIT-IMPL-16: GTK / `libayatana-appindicator3` `app_indicator_set_menu()` Floating-Ref Sink UAF (`#260`)
- **Symptom:** Sending `SIGTERM` to `openpico-connect` triggers `GLib-GObject-CRITICAL` / `GTK_IS_WIDGET` use-after-free warnings during `TrayIcon::Dispose()`.
- **Root Cause:** `app_indicator_set_menu()` sinks `GtkMenu`'s initial floating reference (and rejects `NULL` via `GTK_IS_MENU(menu)`). Without calling `g_object_ref_sink(menu_)` in `TrayIcon::Initialize()`, dropping `indicator_` frees `menu_` first, making the subsequent `gtk_widget_destroy(menu_)` a UAF.
- **Mitigation:** Call `g_object_ref_sink(menu_)` before `app_indicator_set_menu()`, disconnect item signal handlers and clear secondary activate target in `Dispose()`, call `g_object_unref(indicator_)`, then `gtk_widget_destroy(menu_)` + `g_object_unref(menu_)`.

### PIT-IMPL-17: PipeWire/WirePlumber Active `default.audio.sink` vs Stale `default.configured.audio.sink` & Tmpfs Reboot Orphans (`#255`)
- **Symptom:** `"both"` audio mode stays silent when a previously configured output (e.g. `HiFi__Speaker__sink`) is unplugged while audio actively plays on `HiFi__SPDIF__sink`; after an unclean reboot clears `$XDG_RUNTIME_DIR`, WirePlumber retains a dangling `default.configured.audio.source = pico_virtual_microphone`.
- **Root Cause:** `default.configured.audio.*` persists stale unplugged node names while `default.audio.*` holds the live active node (and `default.audio.source` can fall back to an `Audio/Sink` monitor); `$XDG_RUNTIME_DIR` is tmpfs, so `audio_restore.json` disappears across reboot while WirePlumber state persists in `~/.local/state/wireplumber/`.
- **Mitigation:** Always resolve live physical output via `ResolveEffectiveDefaultDevice` (preferring active non-PICO `default.audio.sink` for `"both"` `.monitor` tap + dynamic `target.object` hot-retargeting); decouple `PW_STREAM_FLAG_RT_PROCESS` capture from network I/O via lock-free SPSC + non-RT dispatch thread; restore defaults before destroying virtual nodes AND recover orphaned `pico_virtual_*` metadata on `AudioDeviceManager::Init()` even when `audio_restore.json` is absent.

### PIT-IMPL-18: Cross-Layer Audio Gain `vol^2` Double-Attenuation (`#255/#262`)
- **Symptom:** Setting mic volume to `50%` attenuates HMD microphone audio to `25%` (`0.5 * 0.5`) after mid-stream volume updates.
- **Root Cause:** `StreamingSessionRuntime` applied `mic_volume` to BOTH `AudioDeviceManager` (PipeWire backend `OnMicProcess`) AND `AudioReceiveStream::PullRenderedSamples`, squaring the gain factor.
- **Mitigation:** Apply mic gain in **one** stage only (`AudioDeviceManager` -> backend, calling `ApplyCachedMicrophoneVolumeAndMute()` after `StartVirtualMicrophone()`), keeping `AudioReceiveStream::SetMicVolume(1.0F)` at unity.

### PIT-IMPL-19: Unsealed `memfd` `SIGBUS` Truncation & SHM Tearing Without `F_SEAL_SHRINK` + 4-Slot Atomic State (`#257`)
- **Symptom:** A buggy or hostile client truncating a shared `memfd` crashes `openpico-server` with `SIGBUS`; under slow encoder drain, a 3-slot ring allows producer overwrite while server is still reading pixel memory (frame tearing).
- **Root Cause:** `fstat()` alone does not prevent post-`mmap` `ftruncate(0)` (`SIGBUS` on read), and modulo-3 slot rotation has no reader lock-out state.
- **Mitigation:** Create pools with `MFD_CLOEXEC | MFD_ALLOW_SEALING` and seal `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` after sizing; verify `F_GET_SEALS & F_SEAL_SHRINK` **before** `fstat()` on the server and `mprotect()` pixel pages `PROT_READ`; use a **4-slot** 4 KiB header with lock-free `std::atomic_ref<uint64_t>` `[gen:62 | state:2]` (`kFree`/`kWriting`/`kReady`/`kReading`) and RAII `SlotReleaseGuard` so producers never overwrite `kReading` slots; enforce `S_ISSOCK`, pre-bind `fchmod(0600)`, and `SO_PEERCRED` UID checks on Unix sockets.

### PIT-IMPL-20: Async WebKitGTK `gtk_window_begin_move_drag` Event Timestamp on Wayland (`#305/#318`)
- **Symptom:** Dragging the frameless custom titlebar (`.app-topbar`) works inconsistently or is silently ignored by Wayland compositors (Mutter/KWin).
- **Root Cause:** WebKitGTK delivers JS `pointerdown` -> `window-start-drag` asynchronously after the GTK input event has finished; calling `gtk_get_current_event_time()` inside the async IPC handler yields `GDK_CURRENT_TIME` (`0`) or a stale timestamp, which Wayland `xdg_toplevel.move` rejects without a valid input serial/timestamp.
- **Mitigation:** Connect a passive `button-press-event` handler (returning `FALSE`) directly on the `WebKitWebView` widget to cache the authentic GTK `guint32` event timestamp and `(x_root, y_root)` coordinates, and pass those cached values into `gtk_window_begin_move_drag()`.

### PIT-IMPL-21: `SPA_META_Cursor` `meta->size` Bounds Validation Against PipeWire OOB Reads (`#273/#312`)
- **Symptom:** Compositing cursor bitmaps from `SPA_META_Cursor` can read out of bounds (`SIGSEGV`) if a compositor sends a truncated metadata block, invalid `bitmap_offset`, or oversized `stride * height`.
- **Root Cause:** `spa_buffer_find_meta_data()` returns only the raw `void*` payload without exposing the outer `spa_meta::size` byte bound.
- **Mitigation:** Always query `spa_buffer_find_meta(spa_buf, SPA_META_Cursor)` and enforce `ValidateCursorBitmapMetaBounds`: `meta->size >= sizeof(spa_meta_cursor)`, `bitmap_offset` within `meta->size`, `bmp->offset >= sizeof(spa_meta_bitmap)`, `stride >= width * 4`, dimensions `<= 256×256`, and overflow-safe `bitmap_offset + bmp->offset + stride * height <= meta->size`.

### PIT-IMPL-22: USB2 Bulk-OUT `usbfs ENOMEM` Backpressure & Authoritative Transport `connection_type` (`#316/#317`)
- **Symptom:** On slow/stalled USB links, unbounded async `libusb_submit_transfer` writes exhaust kernel `usbfs` memory (`ENOMEM`) or hang forever with `timeout = 0`; trusting peer-supplied `ConnectToExternalDeviceRequest.connection_type` can misclassify USB-C sessions (triggering wireless confirmation dialogs) or allow Wi-Fi peers to spoof USB.
- **Root Cause:** `TransportSessionUsb2` previously lacked an in-flight byte cap, defaulted `usb_send_timeout_ms` to `0` (infinite), and did not override `QueuedBytes()`; `HandleConnectToExternalDeviceRequest` forwarded the peer-supplied enum rather than the server session's actual transport type.
- **Mitigation:** Track per-transfer byte lengths in `active_bulk_out_transfers_` + atomic `queued_out_bytes_`, override `QueuedBytes()`, enforce an **`8 MiB`** in-flight cap (dropping excess writes with rate-limited `WARN`) and a finite **`2000 ms`** bulk-OUT timeout, and authoritatively overwrite `ConnectToExternalDeviceRequest.connection_type` from `conn->ConnectionType()` in `PeerServiceManager`.

### PIT-IMPL-23: NVENC `ARGB` Missing BT.709 Full-Range VUI -> Green Tint on Snapdragon XR2 (`#343/#349`)
- **Symptom:** Desktop streaming to a real PICO 4 Ultra (Snapdragon XR2 Gen 2) shows a pervasive **green color cast** across neutral gray and white desktop UI surfaces, and `ffprobe` reports unspecified VUI colorimetry (`ParseVideoFullRange() == -1`).
- **Root Cause:** Leaving `NV_ENC_CONFIG_H264_VUI_PARAMETERS` / `NV_ENC_CONFIG_HEVC_VUI_PARAMETERS` zeroed causes NVENC's CUDA `NV_ENC_BUFFER_FORMAT_ARGB` hardware CSC to convert RGB->YUV using **limited-range BT.601** without VUI metadata, whereas the headset's 4K decoder interprets untagged HD/4K HEVC as **BT.709** (BT.601-in-BT.709 matrix mismatch shifts neutral luma toward green).
- **Mitigation:** Populate NVENC v12 `h264VUIParameters` (`+0x0f8..+0x110`) and `hevcVUIParameters` (`+0x0f0..+0x108`) with `videoSignalTypePresentFlag=1, videoFormat=5, videoFullRangeFlag=1, colourDescriptionPresentFlag=1, colourPrimaries=1, transferCharacteristics=1, colourMatrix=1`, align VA-API/SPS builders (`transfer_characteristics=1`), default `VideoEncoderParams::full_range = true`, explicitly set `full_range = true` on desktop streams, and verify via `ffprobe` (`color_range=pc`, `bt709`) + `ffmpeg` neutral-gray zero-green-cast (`|G-R| <= 2, |G-B| <= 2`) on `BGRx` (`alpha=0x00`).

### PIT-IMPL-24: Stale Pre-Reconfigure Queue, Duplicate KeepAlive RTT Sampling & Tiny 2-Frame VBV -> Sudden 4K Blur (`#343/#349/#350`)
- **Symptom:** 4K Wi-Fi desktop streaming starts sharp, then abruptly collapses into unreadable blurry text (`46 KB` IDRs at `15 Mbps`) right after stream start/reconfigure or during a single brief Wi-Fi jitter spike.
- **Root Cause:** (1) `vbv_bits = target_bps / fps * 2` yielded only a `41 KB` VBV buffer at `15 Mbps @ 90 fps` with no Spatial AQ; (2) leftover queued bytes from prior streams triggered ABR backoff on millisecond 1 after `StartSession`/`ReconfigureVideoStreams`; (3) `RunAbrTick()` (`50 ms` cadence) re-read the same stale `1000 ms`-cadence KeepAlive RTT sample multiple times, firing consecutive `250 ms` backoffs down to a 15 Mbps floor too low for 4K text.
- **Mitigation:** Upgrade NVENC VBV to **`250 ms` (`max(target_bps / 4, 2'000'000)` >= `250 KB` floor)** + Spatial AQ (`enableAQ=1, aqStrength=8`, yielding `280–503 KB` 4K IDRs — 6×–11× richer); flush stale queued video (`DropQueuedMedia`) before arming ABR and guard Start/Reconfigure with a **`1500 ms` settle grace window**; deduplicate KeepAlive RTT via `LastKeepAliveMs()`; raise 4K desktop ABR floor to **`>= 30–32 Mbps`** (`40%` of `80 Mbps` ceiling) with smoother Wi-Fi thresholds (`queue_congested=80ms`, `hard_limit=160ms`, `70%/80%` backoff, `2s` hold).

### PIT-IMPL-25: Double-Cursor Mouse Ghosting on GNOME Wayland (`cursor_mode=2` vs `cursor_mode=4` Metadata) (`#359/#367`)
- **Symptom:** Moving the pointer from a real PICO 4 Ultra produces visible **double-cursor ghosting ("鼠标残影")** with a lagging host OS cursor trailing behind PICO's native 90 Hz cursor; holding a Smart Type key while pointer stays idle `> 1 s` unexpectedly drops the held key.
- **Root Cause:** Selecting `kPortalCursorEmbedded (2)` permanently bakes the OS cursor into captured PipeWire frames, ignoring `CoreHandler`/`InputProcessor`'s `SetShowCursor(false)` calls during HMD control; calling `ReleaseAllRemoteInputsLocked()` inside `TickMouseLostCheck()` released active keyboard keys on pointer-only idle.
- **Mitigation:** Prefer **`kPortalCursorMetadata (4)` > `Embedded (2)` > `Hidden (1)`** in `SelectPortalCursorMode()`, size `SPA_PARAM_Meta` cursor payload for HiDPI (`128×128×4`), overwrite `reusable_frame` with cursor-free desktop pixels before conditionally compositing `SPA_META_Cursor` only when `show_cursor_ == true`, fire `on_show_cursor_(false)` immediately on frame #1 HMD `MotionEvent`, and remove `ReleaseAllRemoteInputsLocked()` from `TickMouseLostCheck()` (keeping release on disconnect/reset/finalize).

### PIT-IMPL-26: TCP3 Kernel Bufferbloat Freeze (`SO_SNDBUF` / `3842 ms` RTT) & Dual-Wi-Fi Airtime Collapse (`#358/#360/#361/#363/#372/#373`)
- **Symptom:** On dual-hop Wi-Fi (PC on Wi-Fi + HMD on Wi-Fi), streaming runs smoothly for ~20 s, then suddenly stutters -> KeepAlive RTT spikes to `3842 ms` -> `Transport Inactive Timeout (0x10000442)` freeze while userspace ABR logs `queue=0B/0ms`.
- **Root Cause:** (1) Multi-MB Linux TCP `SO_SNDBUF` absorbed seconds of 4K video invisible to userspace `QueuedBytes()`, starving `KeepAlive`, `RPC`, `Input`, and `Audio` behind backlogged video frames on the shared TCP3 socket; (2) climbing to `80 Mbps` saturated half-duplex shared 802.11 airtime on dual-Wi-Fi hosts.
- **Mitigation:** Set **`TCP_NOTSENT_LOWAT = 64 KiB`** and bound TCP3 **`SO_SNDBUF` to `256 KiB`** (`[64 KiB, 512 KiB]`, keeping `SO_RCVBUF = 2 MiB`); split TCP3 into a frame-atomic **2-lane priority queue** (`control_send_queue_` preempts `video_send_queue_`; `DropQueuedMedia` purges only `video_send_queue_`); add Linux **`ioctl(fd, TIOCOUTQ, &unsent)`** into `QueuedBytes()` so ABR sees real userspace+kernel backlog; detect wireless-PC routes (`IsPcWiredLan`) to apply a **`50 Mbps` dual-Wi-Fi ceiling** (`22 Mbps` 4K floor, `hard_limit_ms = 120`, aligned with `hardware_auto_tune` `wifi_wireless_pc`).

### PIT-IMPL-27: GNOME Wayland `wl-paste` 1 Hz Focus-Stealing Popup Breaks IBus/Fcitx5 IME Typing (`v1.0.0`)
- **Symptom:** Whenever clipboard sync is enabled on GNOME Wayland, typing Chinese/CJK pinyin via IBus-Rime (on EITHER PICO Smart Type OR the PC's own physical keyboard!) involuntarily auto-commits raw uncommitted pinyin (e.g. `jianpanyehui`) every ~1 second, while `gnome-shell` spams `meta_window_set_stack_position_no_sync: assertion 'window->stack_position >= 0' failed` at 1 Hz.
- **Root Cause (proven via `WAYLAND_DEBUG=client wl-paste`):** GNOME Mutter lacks `zwlr_data_control_manager_v1` (and `wl-clipboard 2.2.1` only supports `zwlr_data_control_manager_v1`). To read the Wayland selection, `wl-paste` creates a transient `1×1` `xdg_toplevel` window (`set_title("wl-clipboard")`) that steals Wayland keyboard focus (`wl_keyboard.enter` -> `wl_keyboard.leave` / `zwp_text_input_v3.leave` on the active app) once every `1,000 ms`, forcing IBus/Fcitx5 `focus_out` preedit commits on every poll tick.
- **Mitigation:** Probe `wl_registry` once via `libwayland-client` for `zwlr_data_control_manager_v1`. Only invoke `wl-paste`/`wl-copy` when `zwlr_data_control_manager_v1` is advertised (KDE Plasma 6, Hyprland, Sway, wlroots); on GNOME Wayland without `data_control`, route clipboard reads/writes through Mutter's zero-focus XWayland selection bridge (`xclip -t UTF8_STRING` -> `xclip` -> `xsel`, `1.7 ms`, zero `xdg_toplevel` windows), and if XWayland `DISPLAY` is absent, safely skip background polling instead of stealing focus; also suppress duplicate software key repeats in `UinputInputBackend::InjectKey()`.

### PIT-IMPL-28: XDG ScreenCast Portal `restore_token` Re-Prompting Across Launch Contexts (`app_id` Mismatch)
- **Symptom:** Even with `persist_mode = 2` and `portal_tokens.json` saved, GNOME / KDE re-prompts the "Share Screen" consent dialog whenever `openpico-connect` alternates between desktop-icon launch (`.desktop` scope), autostart, systemd service, or terminal launch.
- **Root Cause (proven via `org.freedesktop.impl.portal.PermissionStore.Lookup screencast`):** `xdg-desktop-portal` binds every `restore_token` strictly to the caller's `app_id`. Launching via GNOME App Grid places the process in `app-gnome-openpico\x2dconnect-<pid>.scope` (`app_id = "openpico-connect"`), whereas launching via terminal or a non-`app-` systemd unit yields `app_id = ""`. Worse, GTK3 touches `org.freedesktop.portal.Desktop` on the shared GLib session bus during startup, locking `app_id = ""` before ScreenCast runs, and an unscoped `portal_tokens.json` key caused the two contexts to overwrite and invalidate each other's tokens.
- **Mitigation:** Maintain a dedicated long-lived private `GDBusConnection` in `PortalPipeWireCapture` (closed only after `StopAll()` closes sessions) and invoke `org.freedesktop.host.portal.Registry.Register("openpico-connect", {})` BEFORE any ScreenCast call so all launch methods (desktop icon, autostart, systemd, terminal) unify under `app_id = "openpico-connect"` (verified `11.2 ms` zero-prompt restore from a raw terminal shell on GNOME 50 / `xdg-desktop-portal 1.21.1`). Additionally scope `portal_tokens.json` keys by effective portal `app_id` (`<app_id>::monitor_<id>` + `<app_id>::monitor`, with legacy fallback) for older distros (`xdg-desktop-portal < 1.18`).

### PIT-IMPL-29: ITU-T H.265 VUI `vui_hrd_parameters_present_flag` Spec Bit & AMD Mesa VA-API HEVC Main10 (`v2.0.0`)
- **Symptom:** Encoding 10-bit HDR10 HEVC Main10 on AMD Mesa `radeonsi` VCN (`/dev/dri/renderD129`) produced valid `ffprobe` VUI headers (`yuv420p10le`, `bt2020`, `smpte2084`), yet `ffmpeg` decoded clipped luma `Y = 1023` instead of `769`/`723` after CTU 0, and `ffmpeg -bsf:v trace_headers` reported `rbsp_stop_one_bit out of range: 0`.
- **Root Cause:** (1) Under ITU-T H.265 Table E.1, `vui_hrd_parameters_present_flag` ONLY exists inside `if (vui_timing_info_present_flag)`; emitting an unconditional `0` bit when `vui_timing_info_present_flag == 0` shifted `sps_extension_present_flag` and corrupted `rbsp_stop_one_bit`; (2) Mesa VCN CBR Main10 expects `VAEncSequenceParameterBufferHEVC` before `VAEncMiscParameterRateControl` (`initial_qp = 0`) + `VAEncMiscParameterHRD`, `VA_PICTURE_HEVC_INVALID` on unused reference slots, `collocated_ref_pic_index = 0xFF`, and `cu_qp_delta_enabled_flag = 1` matching PPS CABAC syntax.
- **Mitigation:** Removed the spurious `vui_hrd_parameters_present_flag` bit in both `BuildHevcSpsNal()` and `RewriteHevcSpsVui()`, aligned VA-API HEVC sequence-first buffer submission + HRD + `cu_qp_delta_enabled_flag = 1`, and locked both RTX 3060 NVENC and AMD Mesa VA-API under automated `ffprobe` + `ffmpeg -nostdin -bsf:v trace_headers` + 10-bit `yuv420p10le` pixel decode GTests.

### PIT-IMPL-30: Wayland `wp_drm_lease_device_v1_release()` Non-Destructor `wl_proxy` Leak (`v2.0.0`)
- **Symptom:** Running live Wayland `WaylandDrmLeaseManager::EnumerateLeasableConnectors()` under ASan/LSan reported a 192-byte leak originating from `wl_registry_bind` (`OnRegistryGlobal`).
- **Root Cause:** In `drm-lease-v1.xml`, `wp_drm_lease_device_v1::release` is NOT a protocol `type="destructor"` request — calling `wp_drm_lease_device_v1_release(proxy)` notifies the compositor without freeing the client-side `wl_proxy` allocation.
- **Mitigation:** Call `wp_drm_lease_device_v1_release(proxy)`, flush with `wl_display_roundtrip(display)`, destroy any late-arriving connector proxies/FDs, call `wp_drm_lease_device_v1_destroy(proxy)`, and clear `wl_proxy_set_user_data(..., nullptr)` before local state structs leave scope (`0` bytes leaked under live Wayland LSan).

### PIT-IMPL-31: Shared Library Visibility Leak & Linker Version Script Discipline (`v2.0.0`)
- **Symptom:** `nm -D --defined-only libopenpico_connect_core.so` exposed `20,651` internal C++, Protobuf, Boost, and spdlog symbols alongside the 44 C ABI functions.
- **Root Cause:** Static dependencies compiled into a shared library retain default ELF symbol visibility unless constrained by a linker version script (`-Wl,--version-script=...`).
- **Mitigation:** Added `libs/capture/openpico_connect_core.version` (strictly **44** `OPENPICO_CAPTURE_API` symbols) alongside `steamvr_driver/driver_openpico_linux.version` (strictly **1** `HmdDriverFactory` symbol), verified in CI via `nm -D --defined-only`.
