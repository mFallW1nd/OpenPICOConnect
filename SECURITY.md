# Security Policy

## Supported Versions

| Version | Supported |
|---|---|
| `0.1.x` (`master`) | Yes |

---

## Reporting a Vulnerability

Please **do not** report security vulnerabilities through public GitHub issues.

Instead, report vulnerabilities privately via **GitHub Security Advisories**:
- https://github.com/mFallW1nd/OpenPICOConnect/security/advisories/new

Please include:
- A clear description of the vulnerability and affected component(s) (`openpico-server`, `openpico-connect`, `openpico-cli`, `libs/*`, `ui/`, or `packaging/`).
- Minimal reproduction steps or proof-of-concept.
- Host environment details (Linux distro, kernel, Wayland/X11 compositor, GPU).

We aim to acknowledge reports within **72 hours** and coordinate disclosure once a verified fix is ready.

---

## Local Security & Privacy Architecture

OpenPICOConnect is designed for trusted local networks and hardens all host-side IPC, shared memory, device permissions, and diagnostics:

- **Unix Domain Socket Hardening:** Local IPC sockets (`/tmp/pico_connect_pipe`, `/tmp/ps_server_control_swan`, and `$XDG_RUNTIME_DIR/openpicoconnect/frames.sock`) enforce `lstat()` + `S_ISSOCK()` checks before unlinking stale sockets, `fchmod(0600)` before `bind()` (avoiding TOCTOU permission windows), and `SO_PEERCRED` same-UID verification on accepted connections.
- **Sealed Zero-Copy Shared Memory (`DesktopFrameIpc`):** Frame pools use `memfd_create(..., MFD_CLOEXEC | MFD_ALLOW_SEALING)` sealed with `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL`; the daemon verifies `F_GET_SEALS & F_SEAL_SHRINK` before `fstat()`, bounds-checks all slots (`<= 256 MiB`), maps pixel pages read-only via `mprotect(..., PROT_READ)`, and uses lock-free 4-slot atomic state synchronization.
- **Input & USB Least Privilege:** `packaging/udev/99-pico-vr.rules` grants unprivileged local-seat access (`TAG+="uaccess"`, `MODE="0660"`) solely to the 30 verified PICO USB VID/PID pairs and `/dev/uinput`.
- **Privacy Defaults & Redacted Logs:** Cross-device clipboard sync defaults to **OFF** (`SetClipboardSyncEnabled(false)`) until explicitly enabled; `openpico-cli logs export` and GUI log export skip symlinks explicitly, pass `tar --force-local`, and recursively redact sensitive keys (`token`, `secret`, `password`, `verify_code`, `authorization`, `cookie`, `access_token`).
- **Wireless Pairing Access Control:** Wi-Fi pairing checks authoritative server-side `ConnectionType()` (preventing TCP peers from spoofing USB bypass), supports `private` discovery mode token enforcement, and stores explicitly approved wireless devices in `general.trustedDevices` with one-click revocation.

### Out of Scope (Upstream Wire Protocol Design)
To maintain byte-accurate interoperability with unmodified stock PICO Connect headset software (`v20.6.7`), LAN `TCP3`/`UDP2` streaming channels follow the upstream cleartext protocol design. Run OpenPICOConnect only on trusted local networks or over direct USB-C.
