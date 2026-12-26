# KB-10: Software Composition Analysis (SCA), OSS BOM & Linux Reuse Matrix

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_JS`, `VERIFIED_ENV`)
- **Source Work-Package:** `WP-10` (Author: `unpacker` · Machine-Readable SBOM: `scratch/re_specs/sca_sbom.json`)
- **Target Artifact:** `PICOConnect-v20.6.7.8-darwin-universal-CN.dmg` (`PICO Connect.app` v20.6.7 + `PICO Streaming Service.app` v2.5.6.7 + Virtual Audio HAL v3.2)

---

## 1. Executive Summary (`VERIFIED_BINARY` / `VERIFIED_JS`)

1. **Ultra-Lean Core Streaming Stack (Only 5 Runtime C++ OSS Libraries):** Across all 12 core binaries (`ps_server`, `libps_base`, `libps_common`, `libps_pico_connect_external_sdk`, `libpico_connect_core`, `PicoVirtual{Speaker,Microphone}`, `ps_service_launcher`, `permcli`), PICO Connect uses **only 5 runtime third-party C/C++ OSS libraries**: `Boost 1.81.0`, `Google Protobuf 3.21.12` (pre-Abseil), `nlohmann/json 3.11.3`, `spdlog 1.11.x` + `fmt 9.x`, and dynamically linked `libusb 1.0.26.11742`.
2. **Confirmed Absences Dramatically Simplify Linux Porting:** Verified **zero** hits across all 12 core binaries for OpenSSL/TLS/BoringSSL, FFmpeg, Opus (wire audio is raw 48 kHz/2ch/S16LE PCM), WebRTC/SRTP/SCTP, Abseil, gRPC, libcurl, zlib/zstd, libyuv, x264/x265, and **zero** third-party OSS inside `PicoVirtual{Speaker,Microphone}`.
3. **>525 MB Electron & ByteDance Wrapper Baggage (`OMIT_PROPRIETARY`):** Custom Electron `36.4.0` (`368 MB`) plus closed-source ByteDance frameworks (`lynx 62.6 MB`, `RenderkitMacOS 33.0 MB`, `libsscronet 16.6 MB`, `Parfait 9.6 MB`, `libMetaSecML 9.6 MB`, `libcapture_service_client 6.6 MB`), unused `libffmpeg` (`7.2 MB`), `40` ByteDance internal npm packages, and `~69 MB` of dev bloat accidentally shipped in production `dependencies` (`typescript@4.9.5` = `63.46 MB` alone) have **zero** role in the PICO wire protocol.
4. **Clean Permissive License Verdict (`MIT` / `Apache-2.0`):** Zero GPL/AGPL anywhere (and **0 GPL/AGPL/LGPL** across all 740 upstream npm packages). While upstream uses MIT `@douyinfe/semi-ui@2.73.0`, OpenPICOConnect Linux replaced it completely during the UI visual overhaul (`#283`) with pure React 18 + 4 zero-dependency clean-room primitives (`-153` packages, CSS `602 KiB → 34.86 KiB`, `7.31 KiB` gzipped, `-94%`).

---

## 2. Core Native C++ OSS Bill of Materials (`VERIFIED_BINARY`)

| Library | Exact Version | SPDX License | Linkage | Present In | Binary Evidence | Linux Verdict |
|---|---|---|---|---|---|---|
| **Boost** | `1.81.0` | `BSL-1.0` | Static / Header | `ps_server`, `libps_base`, `ps_service_launcher` | `_deps/boost-src/boost-1.81.0` (`asio`, `interprocess`, `system`, `tokenizer`, `trim`) | **`REUSE_DIRECT`** (`libboost1.90-dev` DEV READY; migrate removed `io_service`/`from_string` per `PIT-BUILD-06`) |
| **Google Protobuf** | `3.21.12` | `BSD-3-Clause` | Static (`libprotobuf.a`) | `ps_server`, `external_sdk` | `VerifyVersion` `0x2e18d4` (`3021012`); **0 Abseil symbols** | **`REUSE_DIRECT`** (host local `protobuf-29.3` + Abseil 100% proto3 wire-compatible; 26/26 `.proto` verified) |
| **nlohmann/json** | `3.11.3` | `MIT` | Header-only | `ps_server`, `libps_common`, `libpico_connect_core` | `nlohmann::json_abi_v3_11_3` | **`REUSE_DIRECT`** (CMake `FetchContent` pinned tag) |
| **spdlog + fmt** | `1.11.x` (`1.11.0`) + `fmt 9.x` (`9.1.0`) | `MIT` | Static / Header | `libps_base` | `spdlog::file_event_handlers` + `fmt::v9` | **`REUSE_DIRECT`** (`FetchContent` or GCC 15 `std::format`) |
| **libusb-1.0** | `1.0.26.11742` | `LGPL-2.1-or-later` | **Dynamic** (`@rpath`) | `libusb-1.0.0.dylib` (used by `libps_base`) | `_libusb_version_internal @0x102f8` | **`REUSE_DIRECT` (Dynamic ONLY)** via `dlopen("libusb-1.0.so.0")` + `auto_detach_kernel_driver`, OR pure-permissive `usbfs` / Rust `nusb` |
| **node-addon-api** | `4.3.0` | `MIT` | Header-only | `addon_{arm64,x64}.node` | `Napi::*` + `node_modules` | **`REUSE_DIRECT`** (only if building Node addon; unneeded for native GTK3/WebKitGTK shell) |
| `bzip2 1.0.6` + `bspatch` + `nlohmann <=3.10.5` | `1.0.6` | `bzip2-1.0.6` / `BSD-2` / `MIT` | Static | `darwin*.node` ONLY | `BZ2_*`, `bspatchdata` | **`OMIT_PROPRIETARY`** (DRM JS unpacker only) |

---

## 3. Secondary Wrapper Frameworks (`OMIT_PROPRIETARY` / `REPLACE_LINUX_NATIVE`)

None of the following participate in the PICO streaming protocol (combined `>525 MB`):
- **Custom ByteDance Electron `36.4.0-rs.29`** (`368.23 MB`, Chrome `136.0.7103.59`, Node `22.15.1`, V8 `13.6`, ICU 74, SQLite `3.49.1`), `libffmpeg.dylib` (`Lavf61.9.106` LGPL, `7.18 MB`, unused by `ps_server`), ANGLE (`15.41 MB`), SwiftShader (`21.61 MB`), Crashpad (`2.53 MB`), Squirrel/Mantle/ReactiveObjC `3.1.0` (`2.88 MB`).
- **Closed-Source ByteDance SDKs (`OMIT_PROPRIETARY`):** `lynx.framework` (`62.60 MB`), `RenderkitMacOS.framework` (`32.99 MB`, Flutter/Skia), `libsscronet.dylib` (`16.57 MB`, Chrome 73 Cronet + Protobuf `3.24.1`), `Parfait.framework` (`9.63 MB`, embeds `zlib 1.2.11` & `zstd 1.4.4`), `libMetaSecML.dylib` (`9.56 MB`), `libcapture_service_client.dylib` (`6.62 MB`).

---

## 4. Frontend & Node.js SCA (`740` Top-Level Packages, `283.93 MB`, `VERIFIED_JS`)

- **License Distribution:** **`0` GPL / `0` AGPL / `0` LGPL** (`542 MIT`, `115 Apache-2.0`, `46 ISC`, `21 BSD`, `10` other permissive, `6 UNSPECIFIED` [5 ByteDance internal + 1 MIT on GitHub]).
- **OpenPICOConnect Linux Frontend BOM Verdict (`REPLACE_CLEAN_ROOM`, `#283`):**
  - **Adopted (`MIT`):** `react@18.3.1`, `react-dom@18.3.1`, `react-i18next` + local CN/EN dictionaries (`0` GPL/AGPL/LGPL packages).
  - **Removed (`-153` packages, `-94%` CSS):** `@douyinfe/semi-ui` and `@douyinfe/semi-icons` (originally MIT upstream, `~602 KiB` bundled CSS) were **completely removed** in favor of **4 zero-dependency accessible clean-room primitives** (`PicoSwitch`, `PicoDropdown`, `PicoSlider`, `PicoModal`), slashing production CSS to **`34.86 KiB`** (`31.45 kB` main + `4.25 kB` offscreen; **`7.31 KiB` gzipped**) with zero raw `<select>`/`<input type="range">` controls.
- **40 ByteDance Internal/Cloud Packages (`OMIT_PROPRIETARY` / `REPLACE_LINUX_NATIVE`):**
  - `@okee-uikit/*` (7) -> replaced by clean-room primitives (`PicoSwitch`/`Dropdown`/`Slider`/`Modal`).
  - `@ies/starling_*` (6) -> replace with `react-i18next` (`MIT`) + local CN/EN JSON dicts.
  - `@dp/tea-sdk-*`, `@slardar/*`, `@logsdk/*` (7), `@byted-service/tos` + `@volcengine/tos-sdk` (3), `@byted-sdk/account-api`, `@byted-overpass/ngcc_im_session_rpc`, `@ies/tron-client`, `@byted/sec_sdk_build` (4), and 13 internal microservice transitives -> **omit completely**.
- **Native npm `.node` Addons Replaced:** `node-unix-socket@0.2.7` (use native sockets), `images@3.2.4` (use native web/canvas/image libs), `@byted-service/fnv` (omit).
- **Upstream Bloat Catch:** `11` dev-only packages (`typescript@4.9.5` = `63.46 MB` + loaders) were shipped in production `dependencies` (~69 MB bloat) — keep strictly in `devDependencies` with Vite + TypeScript 5.x.

---

## 5. Clean-Room License & ABI Compliance Rules

1. **Permissive Project License (`Apache-2.0` or `MIT`):** Achievable with **zero** copyleft contamination.
2. **`libusb-1.0` (`LGPL-2.1-or-later`) Rule:** Link **dynamically** (`dlopen("libusb-1.0.so.0")` or system shared `.so`, never static `libusb.a`) OR use a pure-permissive Linux `usbfs` (`/usr/include/linux/usbdevice_fs.h`) / Rust `nusb` wrapper.
3. **Software Video Encoder Rule:** Never statically link GPL `libx264` or `libx265`. Prioritize hardware NVENC (`nv-codec-headers` MIT + runtime `dlopen`), VA-API (`MIT`), and Vulkan Video (`Apache-2.0`), using permissive **`OpenH264` (`BSD-2-Clause`)** or **`SVT-AV1` (`BSD-3-Clause-Clear`)** if a built-in software CI fallback is needed.
4. **ABI / Version Parity:** Protobuf `3.21.12` <-> host `29.3` is 100% proto3 wire-identical. Boost `1.81.0` <-> host `1.90.0` requires modern Asio APIs (`io_context`, `ip::make_address`, `resolver::resolve(host, port)` — see `PIT-BUILD-06`).
