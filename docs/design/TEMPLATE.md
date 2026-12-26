# Engineering Design Doc: [Subsystem / Feature Name]

- **Doc ID:** `DESIGN-NNNN`
- **Status:** `Draft` | `In Review` | `Approved` | `Implemented` | `Obsolete`
- **Author(s):** `@handle`
- **Reviewers:** `@handle`
- **Last Updated:** `YYYY-MM-DD`
- **Related ADRs:** [../adr/0000-template.md](../adr/0000-template.md)
- **Protocol Ground Truth:** `../kb/XX-topic.md` (`VERIFIED_BINARY` / `VERIFIED_PROTO`)

---

## 1. Context & Scope

Briefly describe what this subsystem replaces in the macOS `PICO Connect v20.6.7.8` architecture, why it exists, and which upstream binaries/classes it achieves wire or behavioral parity with.

## 2. Goals & Non-Goals

### Goals
- G1: Exact wire / behavioral parity with verified KB spec `docs/kb/XX-...`
- G2: Quantitative latency, throughput, or reliability target (e.g., `< 5 ms` encode latency at 1440p@90Hz)
- G3: Clean abstract interfaces enabling 100% deterministic unit & loopback tests without physical HMD

### Non-Goals
- NG1: Proprietary telemetry, crash upload, or anti-abuse SDK parity
- NG2: Explicitly deferred features (e.g., SteamVR/OpenXR driver runtime in initial desktop milestone)

---

## 3. High-Level Architecture

Provide a Mermaid component/dataflow diagram showing ownership boundaries, threads, IPC/SHM queues, and external Linux subsystem interfaces.

```mermaid
flowchart LR
    IN["Upstream Input / Wire"] --> CORE["Core Module (Pure Logic)"]
    CORE --> PORT["Linux Platform Backend Interface"]
    PORT --> REAL["Real Linux Backend (PipeWire / NVENC / libusb / libei)"]
    PORT --> MOCK["Deterministic Mock Backend (Unit / Loopback Tests)"]
```

---

## 4. Detailed Design

### 4.1 Public Interfaces & Module Boundaries
Define exact C++/Rust/TS abstract interfaces, ownership semantics (RAII), and threading/locking invariants.

### 4.2 Wire Formats, Schemas & State Machines
Reference verified binary structs/protos in `docs/kb/` (never duplicate unverified guesses). Include Mermaid `stateDiagram-v2` or `sequenceDiagram` for connection, error recovery, and teardown paths.

### 4.3 Data Flow, Memory & Concurrency Model
- Thread topology (I/O loop, capture thread, encode thread, packetizer thread).
- Backpressure, bounded queues, ring-buffer overflow/drop policy, zero-copy DMA-BUF/SHM lifetimes.

### 4.4 Failure Modes & Cleanup Guarantees
Enumerate every failure path (socket reset, USB AOA disconnect, portal permission revoked, GPU device lost, daemon `SIGTERM`) and specify exact resource cleanup (e.g., restoring default PipeWire audio sink, removing virtual displays).

---

## 5. Alternatives Considered

Summarize at least 2 realistic alternatives and explain why they were rejected (or link to the governing ADR).

| Alternative | Pros | Cons | Reason Rejected |
|---|---|---|---|
| Alt 1 | ... | ... | ... |
| Alt 2 | ... | ... | ... |

---

## 6. Cross-Cutting Concerns

- **Security & Privileges:** Minimal privileges (no root daemon; `udev` `uaccess`, XDG portals, bounded wire parsers rejecting malformed lengths).
- **Performance & Resource Budget:** Expected CPU %, VRAM, memory footprint, wakeups/sec.
- **Observability & Diagnostics:** Structured logging fields, perf-panel counters, log export redaction.
- **Linux Portability:** Wayland (GNOME/KDE/wlroots) vs X11 behavior; NVIDIA vs AMD vs Intel GPU matrix.
- **Compliance with Coding Standards:** Confirm adherence to [../CODING_STANDARDS_AND_LINT.md](../CODING_STANDARDS_AND_LINT.md) and mitigations for relevant entries in [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md).

---

## 7. Testing & Verification Plan

| Test Layer | Scope | Environment | Pass Criterion |
|---|---|---|---|
| **Unit Tests** | Wire parsers, framing, state machines, keycode/config tables | Headless CI (ASan + UBSan + TSan) | 100% golden-vector pass, 0 leaks/races |
| **Component / GPU Integration** | Live NVENC/VA-API/Vulkan Video encode, PipeWire virtual nodes, Portal capture | Linux dev host (`devbox`) | Valid Annex-B bitstream / audio loopback / DMA-BUF frame |
| **Loopback E2E** | Host daemon <-> mock PICO HMD over `127.0.0.1` | Headless CI / dev host | Full connect -> stream -> input -> disconnect cycle |
| **Hardware Interop** | Real PICO headset over Wi-Fi + USB AOA | Phase 5 hardware lab | 60-min soak test, 0 desyncs, clean reconnect |

---

## 8. Rollout & Open Questions

- [ ] Open question 1 (owner, blocking phase)
- [ ] Open question 2 (owner, blocking phase)
