# OpenPICOConnect Coding Standards, Static Analysis & Lint Gates

> **Purpose:** Define uniform Google-grade engineering standards, formatting, static analysis, sanitizers, and review gates across all languages used in OpenPICOConnect.
> **Applies to:** Phase 3+ build/CI configuration and all Phase 4–5 implementation PRs.
> **Host Toolchain Context:** See [kb/01-system-topology-and-linux-map.md](kb/01-system-topology-and-linux-map.md) and [PITFALLS_AND_GOTCHAS.md](PITFALLS_AND_GOTCHAS.md).

---

## 1. Universal Engineering Principles

1. **Zero Warning Policy:** All first-party code compiles cleanly with warnings treated as errors (`-Werror` in C++, `-D warnings` in Rust, strict TypeScript). Third-party headers are included as `SYSTEM` to avoid warning pollution.
2. **Explicit Error Handling:** Never silently swallow errors on I/O, GPU encoding, USB transfers, or wire parsing. Prefer typed error returns (`std::expected` / `absl::StatusOr` in C++23, `Result<T, E>` in Rust); reserve exceptions/panics for unrecoverable invariants.
3. **Byte-Exact Wire Boundary Discipline:** Every network, USB, IPC, and SHM decoder MUST validate buffer lengths, endianness, alignment, and enum ranges before dereferencing. Never cast raw byte pointers directly to C++ structs across untrusted wire boundaries without explicit deserialization or verified `static_assert(sizeof(...))` + endianness conversion.
4. **Deterministic Hardware-Free Testability:** Platform subsystems (GPU encode, Wayland portal capture, PipeWire audio, USB AOA, input injection) MUST hide behind pure abstract interfaces so unit tests and loopback protocol tests run without a physical PICO headset or display session.
5. **No Secrets or Proprietary Blobs in Git:** Never commit extracted DMG binaries, proprietary byte blobs, `.zword` databases, or user credentials/tokens.
6. **Permissive OSS License Hygiene:** Keep OpenPICOConnect cleanly `Apache-2.0` / `MIT` with **zero static GPL/AGPL/LGPL contamination** (see §9 and [kb/10-sca-oss-bom.md](kb/10-sca-oss-bom.md)).

---

## 2. C++20 / C++23 Standards (Core Daemon, Media, Capture, Audio)

### 2.1 Style & Idioms
- **Baseline:** [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html) adapted for C++23 (`g++` 15.2+ / `clang++` 21+).
- **Naming Conventions:**
  - Files: `snake_case.h` / `snake_case.cc` (tests: `*_test.cc`).
  - Types / Classes / Structs / Enums: `PascalCase`.
  - Functions / Methods: `PascalCase` (Google style) or `snake_case` consistently per crate/library boundary — **lock one convention in ADR-0001**; wire-model structs mirroring upstream `ps_common` should document upstream names in comments.
  - Variables: `snake_case`; private class members: `trailing_underscore_`; constants & enumerators: `kConstantName`.
  - Namespaces: `openpico::<subsystem>` (no `using namespace` in headers).
- **Modern C++23 Guardrails:**
  - Use `std::span<const std::byte>` for wire buffers, `std::expected` for fallible operations, `std::jthread` + `std::stop_token` for managed worker threads, `std::format` for formatting.
  - RAII wrappers for all C handles (`libusb_device_handle`, PipeWire `pw_stream`, VA-API `VADisplay`, Vulkan `VkDevice`, POSIX fds, `mmap` regions). No raw owning `new`/`delete`.
  - `#pragma once` (or full-path include guards) + strict include ordering (own header -> C system -> C++ std -> third-party -> project headers).

### 2.2 Compiler Flags & Sanitizers
- **Mandatory Warning Flags (GCC 15 / Clang 21):**
  ```text
  -Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion
  -Wshadow -Wnon-virtual-dtor -Woverloaded-virtual -Wformat=2
  -Wnull-dereference -Wdouble-promotion -fno-omit-frame-pointer
  ```
- **Mandatory Sanitizer CI Matrix (Zero-Tolerance on Wire Parsers & Media Ring Buffers):**
  - **ASan + UBSan:** `-fsanitize=address,undefined -fno-sanitize-recover=all` (runs on all unit & loopback tests).
  - **TSan:** `-fsanitize=thread` (runs on transport, SHM ring-buffer, ABR, and audio/video threading tests; mutually exclusive with ASan).
  - **Fuzzing (Phase 4/5):** LibFuzzer / AFL++ harnesses for `TCP3`, `UDP2`, `USB2`, `BroadcastMessage`, and `VideoFrameExtension` decoders.

### 2.3 Formatter & Linters
- **`clang-format`:** `BasedOnStyle: Google`, `ColumnLimit: 100`, `Standard: c++23`, `SortIncludes: CaseSensitive`.
- **`clang-tidy`:** Enable `bugprone-*`, `cert-*`, `clang-analyzer-*`, `concurrency-*`, `cppcoreguidelines-*` (excluding overly noisy magic-number rules in wire tables), `modernize-*`, `performance-*`, `readability-*`; treat checks as errors in CI (`WarningsAsErrors: '*'`).
- **`cpplint`:** Optional header/comment hygiene check aligned with Google style.

---

## 3. Rust Standards (If Used for Control Plane / USB / Tauri UI)

- **Edition:** Rust 2024 (`rustc` 1.93.1+).
- **Formatting (`rustfmt.toml`):** Standard `rustfmt` (`max_width = 100`, `imports_granularity = "Crate"`, `group_imports = "StdExternalCrate"`).
- **Lints (`Cargo.toml` workspace lints + `clippy`):**
  - Enforce `cargo clippy --all-targets --all-features -- -D warnings`.
  - Enable `clippy::pedantic`, `clippy::nursery` (selectively), `clippy::unwrap_used`, `clippy::expect_used` (disallowed in non-test production code), and `unsafe_op_in_unsafe_fn`.
  - Every `unsafe` block MUST carry a `// SAFETY: ...` comment justifying invariants (especially for DMA-BUF/FFI/SHM).
- **Concurrency & Testing:** `cargo test --workspace` + Miri (where FFI-free) for lock-free ring buffers and byte parsers.

---

## 4. Protobuf Standards (`proto/`)

- **Wire Compatibility First:** Recovered upstream `.proto` schemas (`ps_rpc.*`, `service_detector.*`) MUST preserve **exact** upstream package names, syntax (`proto2`/`proto3`), field numbers, field types, enum numeric values, `oneof`s, and map encodings. **Do not apply style renames that alter JSON/reflection names or wire format on upstream schemas!**
- **First-Party OpenPICOConnect Schemas (Local UI/Daemon IPC, if Protobuf):**
  - Follow [Google API / Protobuf Style Guide](https://protobuf.dev/programming-guides/style/): `snake_case` filenames/fields, `PascalCase` messages/services/RPCs, `UPPER_SNAKE_CASE` enum values prefixed with enum name, explicit `*_UNSPECIFIED = 0` sentinel.
- **Lint & Breaking Checks:**
  - `protoc --descriptor_set_out=/dev/null` zero-warning compile gate on all `.proto` files.
  - `buf lint` (first-party schemas only; upstream interop schemas exempted from naming rules) + `buf breaking` when diffing against newer upstream DMG releases (`v20.7.x+`).

---

## 5. TypeScript / React Frontend Standards (Desktop UI)

- **TypeScript:** `"strict": true`, `"noUncheckedIndexedAccess": true`, `"exactOptionalPropertyTypes": true`, zero `any` (use `unknown` + runtime schema validation at IPC boundaries).
- **IPC Contract Typing:** Share a single typed contract definition between preload/bridge and renderer mirroring the verified WP-9 channel catalog.
- **Formatting & Linting:**
  - **Prettier:** 2-space indent, single quotes, trailing commas, `printWidth: 100`.
  - **ESLint:** `@eslint/js` recommended + `typescript-eslint` strictTypeChecked + `eslint-plugin-react-hooks` + `eslint-plugin-jsx-a11y`.
  - Zero `console.log` in production builds; route logs through structured logger.

---

## 6. Shell Scripts & Packaging Files

- **Shell (`bash`):** Start every script with `#!/usr/bin/env bash` and `set -euo pipefail`. Quote all variable expansions (`"$VAR"`).
- **Lint:** `shellcheck -S warning` + `shfmt -i 2 -ci` on all scripts in `scripts/` and packaging hooks.
- **Systemd & udev:** Validate systemd user units via `systemd-analyze verify` and udev rules via `udevadm verify` (where supported).

---

## 7. Git Commit & Code Review Checklist

### Commit Hygiene (Conventional Commits)
- Format: `<type>(<scope>): <imperative summary>` (<= 72 chars), e.g.:
  - `docs(kb): ingest verified WP-2 TCP3 and USB AOA transport spec`
  - `feat(video): add NVENC H.264/HEVC encoder backend with dynamic IDR`
  - `fix(audio): restore default PipeWire sink on unexpected HMD disconnect`
- Types: `feat`, `fix`, `docs`, `refactor`, `test`, `perf`, `build`, `ci`, `chore`.
- Keep PRs small and single-concern (<500 lines of logic excluding generated code/tests).

### PR Review Gate (Author + Reviewer)
- [ ] Matches an accepted ADR / Design Doc and cites verified `docs/kb/` sections for any wire constant or behavior.
- [ ] All formatters, linters, unit tests, and sanitizer checks pass with zero warnings.
- [ ] Bounds checking and endianness conversion verified on all wire/IPC/SHM parsing paths.
- [ ] Resource cleanup verified on error and disconnect paths (sockets, USB handles, PipeWire nodes, GPU surfaces, virtual displays).
- [ ] Any newly discovered platform quirk or protocol edge case logged in [PITFALLS_AND_GOTCHAS.md](PITFALLS_AND_GOTCHAS.md).
- [ ] Passes all **6 Permanent Structural Quality Gates** (§10: Zero Silent Stubs, Binary-Oracle/Real-Decoder Verification, Single-Source `libs/common` Contracts, Mandatory Pipeline Observability, Real Cross-Process + OS-Reality Testing, Visual Screenshot & Anti-Slop UI Gate).

---

## 8. Host Tooling Gaps & Local/CI Enforcement Strategy

Based on the verified host environment audit (`LINUX_ENV.md`, Ubuntu 26.04.1 LTS on `devbox`):

| Tool | Host Status (`devbox`) | Local Zero-Sudo Fallback | Recommended CI / Apt Enforcement |
|---|---|---|---|
| `g++` 15.2.0 (`-Wall -Wextra -Werror`, ASan/UBSan/TSan) | **Installed** | Primary local C++23 compiler + sanitizer gate | Keep GCC 15 + add Clang 21 matrix in CI |
| `clang` / `clang-format` / `clang-tidy` / `lld` | **Missing** | Enforce compiler warnings (`-Werror`) + manual Google-style review locally; optional prebuilt LLVM/container check | `sudo apt install -y clang clang-format clang-tidy lld` + mandatory CI job |
| `rustc` / `cargo` 1.93.1 | **Installed** | `cargo check` / `cargo test` with `#![deny(warnings)]` in crate roots | Keep `rustc` + add `clippy`/`rustfmt` in CI |
| `rust-clippy` / `rustfmt` / `libclang-dev` | **Missing** | Avoid `bindgen`-based Rust crates until `libclang-dev` is installed | `sudo apt install -y rust-clippy rustfmt libclang-dev` + mandatory CI job |
| `protoc` 29.3 | **Installed** (`~/.local/bin/protoc`) | Direct `protoc --descriptor_set_out=/dev/null` compile verification | Add `buf lint` / `buf breaking` in CI |
| `node` 24.20 / `pnpm` 11.22 / `bun` 1.4.3 | **Installed** | Install ESLint + Prettier + `tsc --noEmit` inside frontend `devDependencies` (zero sudo) | Mandatory `pnpm lint && pnpm typecheck && pnpm test` in CI |
| `python3` 3.14 / `uv` 0.12.5 | **Installed** | Run `uvx ruff check` / `uvx mypy` / `uvx pytest` with zero system install | Mandatory CI check for RE/tooling scripts |
| `shellcheck` | **Verify / Apt** | `bash -n` syntax check locally | `shellcheck -S warning` in CI |

---

## 9. OSS License Compliance Gate (Derived from WP-10 SCA)

OpenPICOConnect is licensed under **`Apache-2.0`** (permissive, zero copyleft contamination). Every new C++, Rust, or npm dependency MUST pass this gate before merge (full BOM in [kb/10-sca-oss-bom.md](kb/10-sca-oss-bom.md)):

1. **Allowed Static / Header-Only Licenses:** `Apache-2.0`, `MIT`, `BSD-2-Clause`, `BSD-3-Clause`, `BSD-3-Clause-Clear`, `BSL-1.0` (Boost), `ISC`, `Zlib`, `0BSD`, `Unlicense`, `BlueOak-1.0.0`.
2. **Zero Static GPL / AGPL / LGPL Linkage:**
   - **Never** statically link GPL (`libx264`, `libx265`) or LGPL (`libusb.a`, `libavcodec.a`) libraries into OpenPICOConnect binaries.
   - **`libusb-1.0` (`LGPL-2.1-or-later`) Rule:** Link **dynamically** only (`dlopen("libusb-1.0.so.0")` or shared system `.so`, preserving LGPL-2.1 §6 relinkability), OR use pure-permissive Linux `usbfs` (`/usr/include/linux/usbdevice_fs.h`) / Rust `nusb` (`MIT OR Apache-2.0`).
   - **Video Software Fallback Rule:** Prefer hardware NVENC (`nv-codec-headers` MIT + `dlopen`), VA-API (`MIT`), and Vulkan Video (`Apache-2.0`). For headless CI software encode, use permissive **`OpenH264` (`BSD-2-Clause`)** or **`SVT-AV1` (`BSD-3-Clause-Clear`)** rather than static GPL `libx264`/`libx265`.
3. **Frontend / npm Hygiene:** Enforce 0 GPL/AGPL/LGPL packages in `ui/package.json`; keep runtime dependencies lean (pure MIT `react` + `react-dom` + `react-i18next` + zero-dependency clean-room UI primitives — `@douyinfe/semi-ui` was removed in `#283`, dropping 153 packages and reducing CSS by `-94%` to `34.86 KiB`); keep `typescript`, `vite`, and linters strictly in `devDependencies`.
4. **Automated Gate:** `scripts/lint.sh` and CI verify license headers/SPDX identifiers and reject unapproved copyleft dependencies.

---

## 10. Permanent Structural Quality Gates (RSI-1 + Visual Parity Mandate)

Derived from the `v0.1.0 -> v0.1.1` real physical PICO headset postmortem and UI visual overhaul ([RSI_LOG.md](RSI_LOG.md)), the following **6 non-negotiable engineering gates** govern every PR, refactor, and future upstream DMG upgrade (`v20.7.x+`):

1. **QG-1 — Zero Silent Production Stubs:**
   - Production backends and protocol handlers MUST NEVER silently `return;`, `return false;`, or emit fake black/gray video frames for unimplemented paths.
   - Unsupported code paths MUST explicitly return a typed error (`kNotSupported` / `kInvalidParam`) AND emit a `WARN`/`ERROR` log. Delete dead scaffold `stub.cc` files once a module is implemented.
2. **QG-2 — Strict Binary-Oracle & Real-Decoder Verification:**
   - Never rely solely on self-authored mocks that share the implementation's assumptions. Every wire sequence, enum/unit rule, and hand-written external C ABI struct (`NVENC`, `VA-API`, `libusb`, `PipeWire`, `Portal` D-Bus) MUST cite verified binary addresses or upstream headers AND enforce strict protocol ordering in `MockPICOHeadset`.
   - Hardware video encoders MUST test **mid-stream forced IDRs (`frame >= 2`, `0xBD 0x01`)** AND verify actual encoded bitstreams through an independent real decoder (**`ffmpeg`**) confirming non-black RGB pixel fidelity.
3. **QG-3 — Single-Source Shared Contracts in `libs/common`:**
   - Cross-process wire contracts — unit normalizers (`Hz` vs `mHz`, `micVolume 0..100`, `sharpenRate <= 0.95`), hardware-safe desktop resolution clamping, 64-bit `display_id` helpers, `DesktopFrameIpc` POD headers, and canonical JSON/proto constants — MUST live in a **single shared header** under `libs/common/include/openpico/common/`. Duplicate clamping or wire-conversion helpers across `daemons/` and `apps/` are forbidden.
4. **QG-4 — Mandatory Pipeline Observability:**
   - Every streaming lifecycle milestone (`Start/Change/StopDisplayStreaming`, active encoder backend/device/codec/render-vs-aligned dims/fps, loud `WARN` on `SoftwareFallbackEncoder` fallback, first N `DesktopFrameIpc` frames & `Video TX` packets, rate-limited drop/error counters, and real encode latency ms) MUST be logged at `INFO`/`WARN` (never buried at `DEBUG`) and exposed to UI stats / CLI diagnostics.
5. **QG-5 — Real Cross-Process & OS-Reality Testing:**
   - Beyond in-process unit tests, the CI gate MUST exercise real multi-process boundaries (`openpico-server` <-> `openpico-connect` / `openpico-cli` over real `/tmp/pico_connect_pipe` + `frames.sock` `memfd`/`SCM_RIGHTS`) and verify real Linux host realities (active TUN/VPN directed subnet broadcasts, Wayland `ScreenCast` portal tokens, PipeWire arbitrary quanta, `openpico-cli doctor` live encode-decode & route checks) via a single-command `scripts/ci.sh`.
6. **QG-6 — Visual Screenshot & Anti-Slop UI Gate:**
   - Any change to `ui/**` or `apps/desktop_shell` window chrome MUST capture and visually inspect **`990×600@2x` Headless Chrome screenshots** across all affected views (Connect, Connected light/dark, Settings & popovers, Support, Diagnostics, modals), verifying: (a) zero double titlebars (`hasCustomTitlebar` negotiation + native `gtk_window_begin_move_drag`), (b) zero raw browser `<select>` or `<input type="range">` controls (use the 4 clean-room primitives `PicoSwitch`, `PicoDropdown`, `PicoSlider`, `PicoModal`), (c) authentic borderless pearl tonal elevation (no SaaS `1px` card borders, static card drop shadows, badge spam, or cartoon clip-art), and (d) concise consumer-grade CN/EN microcopy with zero unexpected scrollbars.
