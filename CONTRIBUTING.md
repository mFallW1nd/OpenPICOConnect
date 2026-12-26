# Contributing to OpenPICOConnect

Thank you for your interest in contributing to **OpenPICOConnect**! We welcome bug reports, distro/GPU/compositor compatibility testing, protocol conformance tests, documentation improvements, and clean-room code contributions.

---

## 1. Clean-Room & Licensing Policy (Mandatory)

OpenPICOConnect is licensed under the **Apache License 2.0** ([LICENSE](LICENSE)).

1. **Zero Proprietary Artifacts in Git:** Never commit extracted macOS/Windows DMG/EXE/PKG installers, `app.asar` bundles, proprietary `.dylib`/`.dll`/`.node` binaries, copyrighted fonts/raster images, or reverse-engineering databases (`.zword`, `.bndb`, `.idb`, `.i64`). `./scripts/lint.sh` automatically rejects forbidden binary artifacts.
2. **Permissive OSS Dependencies Only:** Do **not** statically link GPL, AGPL, or LGPL libraries (`libx264.a`, `libx265.a`, `libusb-1.0.a`, etc.) or add copyleft npm packages. See [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) §9 and [docs/kb/10-sca-oss-bom.md](docs/kb/10-sca-oss-bom.md).
3. **Zero Wire Guesswork:** Any protocol constant, enum value, wire struct layout, or RPC sequence change must align with our verified specifications in [docs/kb/README.md](docs/kb/README.md) and include golden wire regression tests.

---

## 2. Development Setup

### Prerequisites (Ubuntu 24.04 / 26.04)
- **C++23 toolchain:** `g++` >= 14 (or `clang++` >= 19), `cmake` >= 3.28, `ninja-build`, `pkg-config`
- **Core C++ libraries:** `libboost-dev` (>= 1.81), `libprotobuf-dev` + `protobuf-compiler`, `libpipewire-0.3-dev`, `libva-dev`, `libdrm-dev`, `libevdev-dev`, `libglib2.0-dev`, `libdbus-1-dev`, `libsystemd-dev`, `libudev-dev`, `libssl-dev`, `libx11-dev`, `libxtst-dev`, `libxext-dev`, `libxrandr-dev`, `libxdamage-dev`
- **Desktop shell (optional, enabled by default):** `libgtk-3-dev`, `libwebkit2gtk-4.1-dev`, `libayatana-appindicator3-dev`
- **Frontend UI:** Node.js >= 20 and `pnpm` >= 9
- **Runtime diagnostics / packaging:** `ffmpeg`, `wl-clipboard` (Wayland) or `xclip` (X11), `desktop-file-utils`, `udev`

### Local Build & Verification Workflow
```bash
# 1. Fast repository lint (7 checks: protos, shell syntax, C++/CMake/UI hygiene,
#    zero-stub, zero-raw-new, OSS license gate, markdown links, desktop & udev validation)
./scripts/lint.sh

# 2. Quick CI gate (lint + Debug C++ build/tests + UI typecheck/lint/test/build)
./scripts/ci.sh --quick

# 3. Full CI gate (lint + Debug, Release, ASan+UBSan, TSan C++ builds/tests + UI + smoke + CPack)
./scripts/ci.sh --full
```

For iterative module development, run targeted presets directly:
```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug --output-on-failure

cd ui && pnpm install && pnpm typecheck && pnpm lint && pnpm format:check && pnpm test && pnpm build
```

---

## 3. Coding Standards & 6 Permanent Quality Gates

All pull requests must adhere to [docs/CODING_STANDARDS_AND_LINT.md](docs/CODING_STANDARDS_AND_LINT.md) and pass all **6 Permanent Structural Quality Gates**:

1. **QG-1 — Zero Silent Production Stubs:** Never silently `return;` or emit fake gray/black frames on unsupported paths; return typed error codes and log `WARN`/`ERROR`.
2. **QG-2 — Strict Binary-Oracle & Real-Decoder Verification:** Wire sequences and external C ABIs (`NVENC`, `VA-API`, `libusb`, `PipeWire`, `Portal`) must be verified against real decoders (`ffmpeg` RGB decode on mid-stream forced IDRs) and strict protocol harnesses.
3. **QG-3 — Single-Source Shared Contracts in `libs/common`:** Never duplicate wire unit normalizers, desktop resolution clampers, auto-tune rules, or IPC PODs across `daemons/` and `apps/`.
4. **QG-4 — Mandatory Pipeline Observability:** Log streaming lifecycle transitions, active GPU encoder backend/dims/fps, and rate-limited drop/error counters at `INFO`/`WARN` (never buried at `DEBUG`).
5. **QG-5 — Real Cross-Process & OS-Reality Testing:** Exercise real Unix sockets (`LocalStream`, `frames.sock` sealed `memfd`) and real Linux host realities (`openpico-cli doctor --deep`, VPN/TUN broadcast routing).
6. **QG-6 — Visual Screenshot & Anti-Slop UI Gate:** Any change under `ui/**` or `apps/desktop_shell` window chrome must inspect `990×600@2x` Headless Chrome screenshots (light & dark), enforce `0` raw `<select>`/`<input type="range">` controls, guarantee single-titlebar `hasCustomTitlebar` negotiation, and keep CSS lean (`< 35 KiB`).

---

## 4. Commit & Pull Request Guidelines

- Use **Conventional Commits** (`<= 72` chars subject):
  - `feat(video): add BT.709 full-range VUI parameters for NVENC`
  - `fix(capture): validate SPA_META_Cursor bounds before compositing`
  - `docs(kb): update audio micVolume wire scaling`
- Keep PRs focused and single-concern.
- Log any newly discovered platform, GPU, Wayland, PipeWire, USB, or protocol quirk in [docs/PITFALLS_AND_GOTCHAS.md](docs/PITFALLS_AND_GOTCHAS.md).
- Ensure `./scripts/lint.sh` exits `0` with **0 failures** and all C++ (`-Werror`) and UI tests pass before requesting review.
