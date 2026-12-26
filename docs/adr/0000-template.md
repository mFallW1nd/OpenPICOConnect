# ADR-NNNN: [Short Imperative Decision Title]

- **Status:** `Proposed` | `Accepted` | `Deprecated` | `Superseded by ADR-XXXX`
- **Date:** `YYYY-MM-DD`
- **Author(s):** `@handle`
- **Reviewers:** `@handle`
- **Related Docs:**
  - KB Specification: `../kb/XX-topic.md`
  - Engineering Design Doc: `../design/XX-topic.md`
  - Roadmap Phase / Risk: `../ROADMAP.md` (`R-XX`)

---

## 1. Context & Problem Statement

Describe the architectural problem, constraints from the verified `PICO Connect v20.6.7.8` protocol baseline, Linux platform constraints (Wayland/X11, PipeWire, GPU drivers, USB/udev), and non-functional requirements (latency, maintainability, hardware-free testability).

## 2. Decision Drivers

- Driver 1 (e.g., byte-level wire compatibility with unmodified PICO HMD client)
- Driver 2 (e.g., zero-copy DMA-BUF encoding latency on NVIDIA/AMD/Intel)
- Driver 3 (e.g., zero-sudo buildability and CI testability without physical HMD)
- Driver 4 (e.g., maintainability across future upstream DMG `v20.7.x+` updates)

## 3. Considered Options

1. **Option A — [Recommended Option Name]**
2. **Option B — [Alternative Name]**
3. **Option C — [Alternative Name]**

## 4. Decision Outcome

**Chosen Option:** **Option A — [Name]**, because [concise rationale linking directly to decision drivers].

### Positive Consequences
- ...

### Negative Consequences / Trade-Offs
- ...

### Mitigations & Pitfalls to Track
- Record any operational traps in [../PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md).

## 5. Detailed Option Comparison

| Criterion | Option A | Option B | Option C |
|---|---|---|---|
| Wire Compatibility | ... | ... | ... |
| Latency / Performance | ... | ... | ... |
| Linux Distro / GPU Portability | ... | ... | ... |
| Host Build Friction (`LINUX_ENV`) | ... | ... | ... |
| Testability (Headless / Mock HMD) | ... | ... | ... |
| Maintenance Cost | ... | ... | ... |

## 6. Verification & Rollback Plan

- **Verification Criteria:** Concrete tests/benchmarks proving this decision holds (unit tests, live GPU encode test, loopback soak test, hardware HMD test).
- **Reversibility:** How cleanly can we swap or evolve this decision if assumptions break?
