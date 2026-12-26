# ADR-0001: Tech Stack, C++23 Standards & Clean-Room OSS Reuse

- **Status:** `Accepted`
- **Date:** `2026-12-26`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@unpacker`, `@docs-architect`
- **Related Docs:**
  - KB Specification: [../kb/10-sca-oss-bom.md](../kb/10-sca-oss-bom.md), [../kb/01-system-topology-and-linux-map.md](../kb/01-system-topology-and-linux-map.md)
  - Engineering Design Doc: [../design/0001-openpicoconnect-architecture.md](../design/0001-openpicoconnect-architecture.md)
  - Coding Standards: [../CODING_STANDARDS_AND_LINT.md](../CODING_STANDARDS_AND_LINT.md)
  - Roadmap Phase / Risk: [../ROADMAP.md](../ROADMAP.md) (`Phase 3`, `R-02`, `R-07`)

---

## 1. Context & Problem Statement

Deep static Software Composition Analysis (`WP-10` / [KB-10](../kb/10-sca-oss-bom.md)) of `PICO Connect v20.6.7.8` revealed that PICO's entire native streaming daemon and SDK stack (`ps_server`, `libps_base`, `libps_common`, `libps_pico_connect_external_sdk`, `libpico_connect_core`) depends on **only five runtime C/C++ open-source libraries**:
1. **Boost `1.81.0`** (`BSL-1.0`) — Asio networking/IPC, Interprocess SHM
2. **Google Protobuf `3.21.12`** (`BSD-3-Clause`) — wire serialization of all 26 `.proto` schemas (337 messages, 35 enums)
3. **nlohmann/json `3.11.3`** (`MIT`) — JSON IPC, `remote_config.json`, ABR config, USB fault telemetry
4. **spdlog `1.11.x` + fmt `9.x`** (`MIT`) — async rotating logging
5. **libusb-1.0 `1.0.26`** (`LGPL-2.1-or-later`, dynamically linked) — USB bulk transport

Simultaneously, the verified Linux host audit (`LINUX_ENV.md`, Ubuntu 26.04.1 LTS `devbox`) established critical toolchain facts:
- **C++23 Ready Immediately:** `g++ 15.2.0` (`-std=c++23`), `cmake 4.2.3`, `ninja 1.13.2`, `libboost1.90-dev`, local static **Protobuf 29.3 + Abseil** (`~/.local/share/protobuf-29.3`), plus **all** Linux multimedia/desktop system `-dev` headers pre-installed (`libpipewire-0.3-dev` 1.6.2, `libvulkan-dev` 1.4.341 with `vk_video` encode headers, `libva-dev` 2.23, `libdrm-dev`, `libgbm-dev`, `libwayland-dev`, `libei-dev` 1.5.0, `libevdev-dev`, full X11 dev stack, `libdbus-1-dev`, `gio-2.0`, `libsystemd-dev`, `libgtk-3-dev`, `libwebkit2gtk-4.1-dev`, `libayatana-appindicator3-dev`).
- **Rust C-FFI Friction (`PIT-BUILD-01`):** `rustc`/`cargo 1.93.1` are installed, **but** `clang`/`libclang-dev` are absent, breaking any `bindgen`-based Rust crates (`pipewire-rs`, `libva`, `nvenc`, `libei` bindings) without `sudo apt install`.
- **Frontend Ready Immediately:** `node 24.20.0`, `pnpm 11.22.0`, and ByteDance's primary UI kit **`@douyinfe/semi-ui@2.73.0`** (plus 8 `@douyinfe/semi-*` companions) are publicly open-sourced under `MIT` on `npmjs.org`, while all 40 proprietary ByteDance packages and `>525 MB` of Electron/Lynx/Flutter/Parfait baggage have zero streaming role.

We must lock the primary implementation language, build system, C++ naming convention (resolving the open item in `CODING_STANDARDS_AND_LINT.md` §2.1), license policy, and third-party dependency rules before Phase 4 begins.

---

## 2. Decision Drivers

- **D1 — Zero-Sudo Buildability on `devbox` & Mainstream Linux:** Build, link, and run full test suites immediately with `cmake --preset debug` and zero mandatory `sudo apt` blockers (`PIT-BUILD-01..03`).
- **D2 — First-Class Native Linux Media & Desktop FFI:** Seamless, zero-overhead access to C APIs (`libpipewire-0.3`, `libva`, `vulkan/vk_video`, `nv-codec-headers`, `libei-1.0`, `gio-2.0`/D-Bus, `GTK3`/`WebKitGTK-4.1`) without brittle unsafe bindings or `libclang` failures.
- **D3 — 1:1 Mental & Structural Alignment with Verified Upstream Specs:** Keep wire-model structures, 26 Protobuf schemas, and C ABI boundaries cleanly aligned with `WP-1`–`WP-10` so future upstream DMG `v20.7.x+` diffs (`ROADMAP.md` §4) translate directly into small, auditable commits.
- **D4 — Clean Permissive Licensing (`Apache-2.0`, Zero Copyleft Contamination):** Ensure 0 GPL/AGPL dependencies anywhere in the build, and strictly isolate LGPL libraries via dynamic linking / `dlopen`.
- **D5 — Single Cohesive Build & Sanitizer Pipeline:** Uniform `-Werror`, ASan/UBSan/TSan, and GoogleTest execution across every core module.

---

## 3. Considered Options

1. **Option A — Clean Modular C++23 Monorepo (`CMake + Ninja`) + Lightweight Vite/React/Semi-UI Frontend**
   - All native libraries (`openpico_{proto,base,common,protocol,media,client_sdk,capture_core}`), daemon (`openpico-server`), CLI (`openpico-cli`), and GTK3/WebKitGTK desktop shell (`openpico-connect`) in modern **C++23** (`g++ 15.2+` / `clang++ 21+`, Google C++ Style Guide).
   - Frontend UI in strict **TypeScript 5 + React 18 + `@douyinfe/semi-ui@2.73.0` + `react-i18next`** built via Vite (`pnpm`).
2. **Option B — Pure Rust Workspace (`Cargo`) + Tauri 2.x**
   - Rewrite protocol, transport (`tokio`, `prost`, `nusb`, `mdns-sd`), media, capture, and UI shell in Rust.
3. **Option C — Hybrid: C++23 Media/Capture Libraries + Rust Control Daemon & Tauri Shell**
   - Split control plane / UI shell in Rust and PipeWire/NVENC/VA-API/Vulkan/libei media/capture in C++23 bridged across a C ABI.

---

## 4. Decision Outcome

**Chosen Option:** **Option A — Clean Modular C++23 Monorepo (`CMake 4.2 + Ninja`) + Vite/React/Semi-UI Frontend**, licensed under **`Apache-2.0`**.

**Rationale:**
- Every single Linux multimedia and desktop subsystem (`PipeWire`, `Vulkan Video`, `VA-API`, `DRM/GBM`, `Wayland`, `libei`, `libevdev`, `X11`, `DBus/GIO`, `GTK3`, `WebKitGTK-4.1`, `AppIndicator3`) exposes a native C API whose `-dev` headers are **already installed on `devbox`** (`LINUX_ENV.md` §5). C++23 consumes them natively with zero `bindgen`/`libclang` friction.
- C++23 mirrors PICO's ultra-lean 5-library OSS footprint directly (`Boost 1.90`, `Protobuf 29.3 + Abseil`, `nlohmann/json`, `spdlog`/`fmt`, `dlopen` `libusb-1.0.so.0`), letting us compile the exact 26 recovered `.proto` files with `protoc 29.3` (already verified `0` mismatches in `WP-1`), expose the exact 44-export C ABI of `libopenpico_connect_core.so`, and load it directly in-process in `openpico-connect` with zero FFI glue.
- GCC 15.2's C++23 support (`std::expected`, `std::span`, `std::jthread`, `std::format`, `std::byteswap`) eliminates legacy C++ boilerplate while maintaining full ASan, UBSan, and TSan coverage across wire parsers and lock-free media rings.

### Locked Engineering Standards & Dependency Rules
1. **Project License:** **`Apache-2.0`** (top-level `LICENSE`).
2. **C++23 Style Lock (resolving `CODING_STANDARDS_AND_LINT.md` §2.1):**
   - Baseline: **Google C++ Style Guide** (`ColumnLimit: 100`, `Standard: c++23`).
   - **Functions & Methods:** **`PascalCase`** (trivial inline accessors may use `snake_case()`); Types `PascalCase`; Constants/Enumerators `kConstantName`; Variables `snake_case`; Private fields `trailing_underscore_`; Namespaces `openpico::<subsystem>`.
   - **Error Handling:** `std::expected<T, openpico::common::Result>` across internal APIs; **no C++ exceptions crossing library boundaries**.
   - **Resource Safety:** RAII wrappers (`UniqueFd`, `UniqueDlHandle`, `UniquePwStream`, etc.) for 100% of C/OS handles; zero raw owning `new`/`delete`.
3. **Core OSS Dependency Pinning & Upgrade Rules:**
   - **Boost `1.90.0`** (`BSL-1.0`, system `libboost1.90-dev`): Use modern Asio (`boost::asio::io_context`, `ip::make_address`, `tcp::resolver::resolve`) — never use APIs removed after Boost 1.81 (`io_service`, `from_string`).
   - **Protobuf `29.3` + static Abseil** (`BSD-3-Clause` / `Apache-2.0`, local `~/.local/share/protobuf-29.3` via `CMAKE_PREFIX_PATH`, fallback to `find_package(Protobuf)`): 100% proto3 wire-compatible with upstream `3.21.12`. Never mix `protoc 29.3` generated sources with Ubuntu's `libprotobuf-dev 3.21` (`PIT-BUILD-03`).
   - **`nlohmann/json` (`3.11.3+`, `MIT`), `spdlog` (`1.14+`, `MIT`), `fmt` (`10+`/`11+`, `MIT`), `googletest` (`1.15+`/`1.17+`, `BSD-3-Clause`):** Managed via pinned CMake `FetchContent` (with cache-friendly `FETCHCONTENT_BASE_DIR` / offline override support).
   - **Runtime-Only Libraries via `dlopen` + Vendored Permissive Headers (`PIT-BUILD-02`):**
     - `libusb-1.0.so.0` (`LGPL-2.1-or-later`): loaded dynamically via `dlopen` (satisfies LGPL-2.1 §6 user-replaceability AND avoids missing `libusb-1.0-0-dev` headers!).
     - `libnvidia-encode.so.1` & `libcuda.so.1` (NVIDIA proprietary driver): driven via header-only MIT `FFmpeg/nv-codec-headers` (`ffnvcodec`) + `dlopen` (zero CUDA toolkit install!).
     - `libnvidia-ml.so.1` (NVML GPU monitor): loaded via `dlopen` with minimal ABI struct declarations.
   - **Strictly Zero-GPL Encoder Rule (`KB-10` §5.1):** Hardware encoding uses NVENC / VA-API / Vulkan Video. Headless CI software fallback uses **OpenH264 (`BSD-2-Clause`)**, **SVT-AV1 (`BSD-3-Clause-Clear`)**, or a minimal Annex-B synthetic/dummy test encoder — **never** statically linked GPL `libx264`/`libx265`.
   - **Confirmed Omissions (`OMIT_PROPRIETARY`):** Zero OpenSSL/TLS on PICO wire (cleartext confirmed), zero FFmpeg in core daemon, zero Opus (raw PCM only), zero WebRTC/gRPC, zero Electron/Lynx/Renderkit/Parfait/MetaSec/TeaSDK/Starling/Okee.

### Positive Consequences
- Builds and tests out of the box on `devbox` with zero `sudo` and single-command `cmake --preset debug`.
- Single language across all 7 native libraries, daemon, CLI, and desktop shell — uniform debugging (`gdb`, `perf`, `renderdoc`) and sanitizer coverage (`ASan`/`UBSan`/`TSan`).
- Direct MIT reuse of React 18 + `@douyinfe/semi-ui@2.73.0` + `lottie-web` achieves near-1:1 visual parity at `<5%` of Electron's footprint.

### Negative Consequences / Trade-Offs
- C++23 requires strict discipline against memory/lifetime bugs compared to Rust's borrow checker.
- CMake `FetchContent` requires network access on first configure unless a local dependency cache or system apt packages are present.

### Mitigations & Pitfalls to Track
- Enforce `-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow` + mandatory ASan/UBSan and TSan CI presets on all wire parsers and ring buffers ([ADR-0005](0005-testing-conformance-lint-and-packaging.md)).
- Track `PIT-BUILD-01..05` and Boost 1.81->1.90 removed APIs in [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md).

---

## 5. Detailed Option Comparison

| Criterion | Option A: C++23 Monorepo + React/Semi-UI | Option B: Pure Rust + Tauri 2.x | Option C: Hybrid C++23 + Rust |
|---|---|---|---|
| **Wire Compatibility** | **100%** (official `protoc 29.3` C++ codegen, exact C structs & 44 C ABI exports) | High (`prost` works, but must maintain custom C ABI & struct layouts) | High (extra serialization/FFI layer between daemons) |
| **Latency / Performance** | **Optimal** (zero-copy DMA-BUF, lock-free PipeWire RT, direct `nvEnc`/`libva`/`vk_video`) | High where safe bindings exist; awkward `unsafe` wrappers for `vk_video`/NVENC | Good, with minor FFI boundary overhead |
| **Linux Distro / GPU Portability** | **Excellent** (all C multimedia headers standard across Ubuntu/Fedora/Arch) | Medium (`pipewire-rs` / `ffmpeg-sys` / `libva` crates lag behind upstream headers) | Medium (requires both C++23 & Rust toolchains) |
| **Host Build Friction (`LINUX_ENV`)** | **Zero** (`g++ 15.2`, `cmake 4.2`, `ninja`, Boost 1.90, Protobuf 29.3, PipeWire/Vulkan/VA/libei/GTK3/WebKitGTK all ready) | **Blocked** (`libclang-dev`, `clippy`, `rustfmt` missing on host -> `bindgen` fails) | Medium-High (two build systems, two test runners, two sanitizer stacks) |
| **Testability (Headless / Mock HMD)** | **Excellent** (GoogleTest + ASan/UBSan/TSan + CTest) | Excellent (`cargo test` + Miri for pure Rust) | Split across `ctest` and `cargo test` |
| **Maintenance Cost** | **Low** (1:1 structural match to upstream DMG `v20.7.x+` diffs) | Medium (divergent architecture from upstream C++ symbols) | High (dual-language cognitive & FFI burden) |

---

## 6. Verification & Rollback Plan

- **Verification Criteria:**
  1. `cmake --preset debug && cmake --build --preset debug && ctest --preset debug --output-on-failure` builds all 26 `.proto` files and passes smoke/unit tests with `0` warnings under `-Werror` and `0` `sudo` commands.
  2. `cmake --preset asan-ubsan` and `tsan` pass with 0 sanitizer findings.
  3. License audit confirms 0 GPL/AGPL static or dynamic links and verifies `libusb-1.0.so.0` is loaded dynamically only.
- **Reversibility:** Every module hides behind clean abstract C++ interfaces (`ITransportSession`, `IVideoEncoder`, `IAudioBackend`, `ICaptureBackend`, `IInputBackend`) and a 44-symbol C ABI (`libopenpico_connect_core.so`). Any individual backend or even the desktop shell can be swapped (e.g., to Tauri or Qt) without touching `libs/base..media`.
