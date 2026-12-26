# Engineering Design Doc: OpenPICOConnect Linux System Architecture

- **Doc ID:** `DESIGN-0001`
- **Status:** `Approved`
- **Author(s):** `@sys-architect`
- **Reviewers:** `@coordinator`, `@docs-architect`, `@unpacker`
- **Last Updated:** `2026-12-26`
- **Related ADRs:**
  - [ADR-0001: Tech Stack, C++23 Standards & Clean-Room OSS Reuse](../adr/0001-tech-stack-and-oss-reuse.md)
  - [ADR-0002: Process Topology, Local IPC & 100% Wire Compatibility](../adr/0002-process-ipc-and-wire-compatibility.md)
  - [ADR-0003: Linux Video, Audio, Capture, Virtual Display & Input Backends](../adr/0003-linux-video-audio-capture-input-backends.md)
  - [ADR-0004: Desktop UI Shell, Orchestrator & `window.apis` IPC Contract](../adr/0004-desktop-ui-shell-and-ipc-contract.md)
  - [ADR-0005: Testing Pyramid, Wire Conformance, Lint Gates & Linux Packaging](../adr/0005-testing-conformance-lint-and-packaging.md)
- **Protocol Ground Truth:**
  - [KB-01: System Topology & Linux Map](../kb/01-system-topology-and-linux-map.md)
  - [KB-02: Protobuf Schemas & Wire Models](../kb/02-protobuf-and-wire-models.md) (`WP-1` `VERIFIED_PROTO` / `VERIFIED_BINARY`)
  - [KB-03: Transport Layer, Framing, USB2 & Local IPC](../kb/03-transport-and-usb-aoa.md) (`WP-2` `VERIFIED_BINARY`)
  - [KB-04: Discovery, Pairing, Auth & Clock Sync](../kb/04-discovery-pairing-clocksync.md) (`WP-3` `VERIFIED_BINARY`)
  - [KB-05: RPC Wire Framing, Client IPC & Switch Protocol](../kb/05-rpc-and-switch-protocol.md) (`WP-4` `VERIFIED_BINARY`)
  - [KB-06: Video Pipeline, Packetization, Extensions & ABR](../kb/06-video-pipeline-and-abr.md) (`WP-5` `VERIFIED_BINARY`)
  - [KB-07: Audio Pipeline & Linux PipeWire](../kb/07-audio-pipeline-and-pipewire.md) (`WP-6` `VERIFIED_BINARY`)
  - [KB-08: Capture, Virtual Display, Input & Clipboard](../kb/08-capture-display-input-clipboard.md) (`WP-7` `VERIFIED_BINARY`)
  - [KB-09: App Orchestration, Main Lifecycle & UI IPC](../kb/09-app-orchestration-and-ui-ipc.md) (`WP-8` / `WP-9` `VERIFIED_JS`)
  - [KB-10: SCA & Open-Source Reuse Matrix](../kb/10-sca-oss-bom.md) (`WP-10` `VERIFIED_BINARY`)

---

## 1. Context & Scope

`OpenPICOConnect` is a clean-room, open-source (`Apache-2.0`), **100% wire-compatible Linux engineering rebuild** of **PICO Connect `v20.6.7.8`** (upstream components: `PICO Streaming Service.app` v`2.5.6.7` / `ps_server`, `libps_base`, `libps_common`, `libps_pico_connect_external_sdk`, `libpico_connect_core`, `PicoVirtual{Speaker,Microphone}.driver`, and `PICO Connect.app` v`20.6.7`).

On macOS, upstream splits execution across a background service (`ps_server`), two CoreAudio HAL plugins, a C-ABI capture library (`libpico_connect_core.dylib`), a Node N-API shim (`addon_*.node`), a Nodeguard V8 bytecode-protected Electron main process (`Common.Build-*.node`), and a 525+ MB custom Electron 36.4 / Lynx / Flutter / telemetry shell.

On Linux, `OpenPICOConnect` replaces every macOS-specific subsystem with native, rootless Linux subsystems (**PipeWire 1.6+, XDG Desktop Portals, `libei-1.0` / `/dev/uinput`, NVENC / VA-API / Vulkan Video, Avahi D-Bus / RFC 6762 mDNS, `libusb-1.0` + `udev`, `systemd --user`, and a lightweight native C++23 GTK3 + WebKitGTK-4.1 + Ayatana AppIndicator3 shell hosting React 18 + `@douyinfe/semi-ui`**) while preserving **exact byte-for-byte wire compatibility** with unmodified PICO VR headsets (PICO 4, PICO 4 Ultra, PICO Space Pro / `swan`, Neo 3).

---

## 2. Goals & Non-Goals

### Goals
- **G1 — 100% Byte-Level HMD Wire Parity:** Interoperate seamlessly with stock PICO HMD firmware (`v20.6.x`) over Wi-Fi (TCP3 + `PRC1` reconnect + UDP `61537` + mDNS `_picoxrss2._tcp` + Manual TCP + `"PUPB"` UDP probe) and wired USB2 bulk (`30` VID/PIDs + `"swan"`/`"space"` `iProduct` filter) across all 26 recovered `.proto` schemas, 3-layer framing (`ch=0`, `ch=S` bare, `ch=E` `0x20C9`), video `Raw`/`Dynamic`/`Extension` packetizers, strict closed-RAP bitstreams, and 0-byte-header 48 kHz / 2ch / S16LE PCM audio.
- **G2 — Low-Latency Zero-Copy Linux Media Targets:**
  - Capture-to-wire video latency `< 10 ms` p95 at `2560×1440@90Hz` on NVIDIA (NVENC / Vulkan Video) and AMD/Intel (VA-API / Vulkan Video) with automatic per-DRM-render-node probing (`PIT-GPU-01`).
  - Bidirectional audio latency `< 20 ms` nominal over PipeWire userspace virtual `Audio/Sink` and `Audio/Source` nodes (`10 ms` / `1,920 B` chunks), delivering full `"hmd"` / `"pc"` / `"both"` parity and 3-layer crash-safe default-device restoration.
- **G3 — Clean-Room Minimal Footprint & Offline-First Operation:** Replace `>525 MB` of Electron/Lynx/Flutter/telemetry bloat with a `<25 MB` installed footprint (`openpico-server`, `openpico-cli`, `openpico-connect`, `libopenpico_connect_core.so`, static React bundle) operating 100% locally in Guest Mode with zero cloud login or telemetry.
- **G4 — Parallel Phase-4 Implementation & Hardware-Free Verification:** Freeze an acyclic module DAG and exact C++23 header contracts in §4 so 8+ implementation workers can build `libs/*`, `daemons/server`, `apps/cli`, `apps/desktop_shell`, and `ui/` concurrently with zero interface drift, verified by deterministic unit, golden-wire, live dual-GPU, and mock-HMD loopback integration tests.

### Non-Goals
- **NG1 — Proprietary ByteDance Infrastructure:** Zero parity for `Parfait`/Slardar APM, `TeaSDK` (38 `track-*` channels no-op cleanly), `libMetaSecML`, ByteDance cloud SSO (`pico-connect-sw://`), Volcengine TOS log uploads, `lynx.framework`, `RenderkitMacOS`, or Nodeguard V8 bytecode DRM (`darwin*.node`).
- **NG2 — Initial SteamVR/OpenXR Driver Implementation:** Phase 4 ships full Desktop Streaming + Virtual Displays + Audio + Input + Clipboard + Diagnostics + UI/CLI, plus the `SwitchPicoConnectExternal` / `SwitchPDCExternal` routing hooks and `GraphicsImageType::VulkanMemoryFd (20002)` / `EventStream` (`0x20C9`) primitives so a Linux Monado/WiVRn/OpenVR plugin can attach cleanly in a follow-up milestone without refactoring core libraries.
- **NG3 — Root Daemon or Custom Kernel Modules:** No `sudo` at runtime, no out-of-tree kernel audio/display drivers (rootless `udev` `uaccess` rules + userspace PipeWire + XDG portals + optional upstream kernel `vkms`).

---

## 3. High-Level Architecture

### 3.1 Process & Subsystem Topology

```mermaid
flowchart TB
    subgraph UIProc["Desktop App Process (openpico-connect) — Native C++23 GTK3 + WebKitGTK-4.1"]
        WEB["React 18 + TS + @douyinfe/semi-ui\n(openpico://app/ main 990x600 & overlay 880x600)"]
        BRIDGE["WebKitUserContentManager JS Bridge\n(exact WP-9 window.apis: 6 helpers, 20 invoke, 85 send, 45 on)"]
        ORCH["C++23 App Orchestrator (WP-8 parity)\nSettingsStore, VirtualDisplayQueue, ClipboardMonitor, Tray"]
        CORE["libopenpico_connect_core.so (44 C ABI exports)\nPortal/PipeWire Capture, Virtual Display, libei/uinput, NVML/DRM"]
        SDK["openpico_client_sdk\nStreamingClient + PICOConnectExternal"]
        WEB <-->|"postMessage / evalJS"| BRIDGE
        BRIDGE <--> ORCH
        ORCH -->|"in-process C ABI"| CORE
        CORE --> SDK
    end

    CLI["openpico-cli\n(Daemon control, probe, discover, config, loopback test)"] --> SDK

    subgraph DaemonProc["Streaming Daemon Process (openpico-server) — systemd --user"]
        IPC_SRV["PeerClientManager\n(/tmp/pico_connect_pipe + opt 127.0.0.1:54000)"]
        CTRL_SRV["ControlServer Compat Shim\n(/tmp/ps_server_control_swan)"]
        SWITCH["SwitchPicoConnectExternal & SwitchPDCExternal\n(ch=S bare EventMessage routing)"]
        DET["ServiceDetector & PeerServiceManager\n(Avahi mDNS, UDP 61537, Manual TCP, TCP3, USB2)"]
        SYNC["ClockSync (cmd=3002) & KeepAlive (cmd=3001)"]
        SESS["StreamingSessionExternal"]
        VID["Video Pipeline\nVulkan AADT Warp -> NVENC/VA-API/Vulkan/SW\nClosed-RAP -> Raw/Dynamic/Extension -> ABR + PUPB"]
        AUD["Audio Pipeline\nPipeWire Virtual Sink/Source/.monitor\n0-B PCM 1920B/10ms <-> JitterBuffer + Hann/HPF PLC"]
        IPC_SRV <--> SWITCH
        SWITCH <--> DET
        DET <--> SYNC
        SWITCH <--> SESS
        SESS <--> VID
        SESS <--> AUD
    end

    SDK <-->|"AF_UNIX /tmp/pico_connect_pipe\n[u8 ch=0][be32 len][ps_rpc::Rpc]"| IPC_SRV
    CORE -.->|"DMA-BUF FD (20002) / SHM frame ref"| SESS

    subgraph HMD["Unmodified PICO VR Headset (v20.6.x)"]
        HMD_NET["TCP3 (PRC1) / USB2 Bulk / UDP 61537 / mDNS / PUPB"]
    end

    DET <-->|"Wi-Fi TCP3 (PC->HMD) / USB2 Bulk"| HMD_NET
    VID <-->|"ch=V Video + 0xBD 0x01 IDR + PUPB UDP"| HMD_NET
    AUD <-->|"ch=A_tx / A_rx Raw S16LE PCM"| HMD_NET
    SESS <-->|"ch=E EventStream (0x20C9)"| HMD_NET
```

### 3.2 Repository Structure & Acyclic Module Dependency DAG

Every library compiles cleanly in isolation and enforces strict downward-only dependencies (verified in CI via CMake target link graph):

```mermaid
flowchart BT
    PROTO["proto/\nopenpico_proto (STATIC)\n26 verified .proto (Protobuf 29.3 + Abseil)"]
    BASE["libs/base/\nopenpico_base (STATIC)\nAsio TCP3/UDP2/Local/Domain, dlopen libusb, framing, log"]
    COMMON["libs/common/\nopenpico_common (STATIC)\n138 Result codes, models, +1 proto_cvt, VideoFrameExt, RemoteConfig"]
    PROTOCOL["libs/protocol/\nopenpico_protocol (STATIC)\nps_rpc::Rpc, ServiceDetector, PeerServiceMgr, ClockSync, Switch, EventStream, PUPB"]
    MEDIA["libs/media/\nopenpico_media (STATIC)\nVideo packetizers/RAP/ABR/AADT/Encoders + Audio PCM/JitterBuf/DSP/PipeWire"]
    CLIENT["libs/client_sdk/\nopenpico_client_sdk (STATIC)\nStreamingClient, PICOConnectExternal JSON/Binary bridge"]
    CAPTURE["libs/capture/\nopenpico_capture_core (SHARED)\n44 C ABI, Portal/X11/Synth capture, VDisplay, libei/uinput, GPU probe"]
    SERVER["daemons/server/\nopenpico-server (EXE)"]
    CLI["apps/cli/\nopenpico-cli (EXE)"]
    SHELL["apps/desktop_shell/\nopenpico-connect (EXE)\nGTK3 + WebKitGTK-4.1 + AppIndicator3 + WP-8 Orchestrator"]
    UI["ui/\nopenpico-ui (Vite + React 18 + TS + Semi UI)"]

    COMMON --> BASE
    COMMON --> PROTO
    PROTOCOL --> BASE
    PROTOCOL --> COMMON
    PROTOCOL --> PROTO
    MEDIA --> BASE
    MEDIA --> COMMON
    MEDIA --> PROTOCOL
    CLIENT --> BASE
    CLIENT --> COMMON
    CLIENT --> PROTOCOL
    CAPTURE --> BASE
    CAPTURE --> COMMON
    CAPTURE --> CLIENT
    CAPTURE --> MEDIA
    SERVER --> BASE
    SERVER --> COMMON
    SERVER --> PROTOCOL
    SERVER --> MEDIA
    CLI --> BASE
    CLI --> COMMON
    CLI --> CLIENT
    CLI --> MEDIA
    SHELL --> COMMON
    SHELL --> CAPTURE
    SHELL -.->|"embeds / loads openpico://app/"| UI
```

### 3.3 CMake Target & Namespace Matrix

| Directory | CMake Target | Type | Primary C++ Namespace | Public Include Root | Key External Deps |
|---|---|---|---|---|---|
| `proto/` | `openpico_proto` | `STATIC` | `ps_rpc`, `ps_service` *(exact wire packages)* | `${CMAKE_BINARY_DIR}/proto` | `protobuf::libprotobuf` (29.3 + Abseil) |
| `libs/base/` | `openpico_base` | `STATIC` | `openpico::base` | `libs/base/include` | `Boost::headers` (1.90), `spdlog`, `fmt`, `dl` |
| `libs/common/` | `openpico_common` | `STATIC` | `openpico::common` | `libs/common/include` | `openpico_base`, `openpico_proto`, `nlohmann_json` |
| `libs/protocol/` | `openpico_protocol` | `STATIC` | `openpico::protocol` | `libs/protocol/include` | `openpico_base`, `openpico_common`, `openpico_proto`, opt `libsystemd`/`dbus-1` |
| `libs/media/` | `openpico_media` | `STATIC` | `openpico::media::{video,audio}` | `libs/media/include` | `openpico_base`, `openpico_common`, `openpico_protocol`, opt `Vulkan`, `libva-drm`, `libdrm`, `libpipewire-0.3`, `dl` |
| `libs/client_sdk/` | `openpico_client_sdk` | `STATIC` | `openpico::client` | `libs/client_sdk/include` | `openpico_base`, `openpico_common`, `openpico_protocol` |
| `libs/capture/` | `openpico_capture_internal` / `openpico_capture_core` | `STATIC` / `SHARED` (`libopenpico_connect_core.so`) | `openpico::capture` + `extern "C"` | `libs/capture/include` | `openpico_base`, `openpico_common`, `openpico_client_sdk`, `openpico_media`, opt `gio-2.0`, `libpipewire-0.3`, `libei-1.0`, `libevdev`, `x11`/`xext`/`xrandr`/`xdamage`/`xfixes`/`xtst`, `dl` |
| `daemons/server/` | `openpico-server` | `EXECUTABLE` | `openpico::server` | — | `openpico_base`, `openpico_common`, `openpico_protocol`, `openpico_media` |
| `apps/cli/` | `openpico-cli` | `EXECUTABLE` | `openpico::cli` | — | `openpico_base`, `openpico_common`, `openpico_client_sdk`, `openpico_media` |
| `apps/desktop_shell/` | `openpico-connect` | `EXECUTABLE` | `openpico::shell` | — | `openpico_common`, `openpico_capture_core`, `gtk+-3.0`, `webkit2gtk-4.1`, `ayatana-appindicator3-0.1`, `nlohmann_json` |
| `ui/` | `openpico-ui` *(pnpm build)* | Static web bundle | TypeScript ES2023 | `ui/src` | `react@18.3`, `@douyinfe/semi-ui@2.73`, `react-i18next`, `lottie-web` |

---

## 4. Detailed Design — Frozen C++23 Public Interface Contracts

This section freezes every cross-module header, value type, abstract interface, ownership invariant, and threading contract so Phase-4 teams can implement modules independently and integrate on the first compile.

> **Style Lock (per [ADR-0001](../adr/0001-tech-stack-and-oss-reuse.md)):** C++23 (`-std=c++23`), Google C++ Style (`PascalCase` methods/types, `snake_case` variables, `kConstantName` enumerators/constants, `trailing_` private fields), `std::expected<T, common::Result>` for fallible APIs, zero exceptions across library boundaries.

### 4.1 `libs/base` (`openpico::base`) — Transports, Framing, Timers & OS Primitives

**Owned Headers (`libs/base/include/openpico/base/`):** `data_buffer.h`, `framing.h`, `transport.h`, `tcp3_transport.h`, `udp2_transport.h`, `usb2_transport.h`, `local_stream_transport.h`, `domain_transport.h`, `shm_ring.h`, `task_queue.h`, `time_util.h`, `rate_statistics.h`, `net_utils.h`, `log.h`, `unique_handle.h`.

```cpp
// openpico/base/framing.h
namespace openpico::base {

inline constexpr uint8_t kChannelControlRpc = 0x00;
inline constexpr uint8_t kChannelMaxApp     = 0xFD;  // 1..253 (254 allowed dynamically; 0xFE hello, 0xFF invalid)
inline constexpr uint8_t kChannelPrc1Hello  = 0xFE;
inline constexpr uint8_t kChannelInvalid    = 0xFF;
inline constexpr uint32_t kMinPacketPayloadBytes = 1;
inline constexpr uint32_t kMaxPacketPayloadBytes = 32u * 1024u * 1024u;  // 0x02000000

struct FramingMode {
  bool enable_packet = true;   // 4-byte BE length prefix (precedes channel flag in upstream struct)
  bool enable_channel = true;  // 1-byte channel id prefix
};

// Encodes 0/1/4/5-byte wire header + payload into out buffer.
// Fails if enable_packet && (payload.empty() || payload.size() > kMaxPacketPayloadBytes).
bool EncodeFrame(FramingMode mode, uint8_t channel_id,
                 std::span<const std::byte> payload, std::vector<std::byte>& out);

class PacketParser {
 public:
  using FrameCallback = std::function<void(uint8_t channel_id, std::span<const std::byte> payload)>;
  explicit PacketParser(FramingMode mode, size_t initial_capacity = 2u * 1024u * 1024u);
  void Reset();
  // Returns false on fatal framing error (len == 0 or len > 32 MiB).
  [[nodiscard]] bool Feed(std::span<const std::byte> chunk, const FrameCallback& on_frame);
};

// PRC1 transparent TCP3 reconnect hello helpers (17B when channel_flag, 16B otherwise).
std::vector<std::byte> BuildPrc1Hello(bool channel_flag, uint64_t reconnect_token);
enum class HelloClassification { kIncomplete, kMatched, kNotHello };
HelloClassification ClassifyHelloPrefix(std::span<const std::byte> peek_buf,
                                        uint64_t* out_token, size_t* out_prefix_len);

}  // namespace openpico::base
```

```cpp
// openpico/base/transport.h
namespace openpico::base {

enum class TransportType : uint32_t {
  kTcp = 0,
  kUdp = 1,
  kAoa = 2,          // Unsupported (matches upstream)
  kFileDescriptor = 3,
  kUsb = 4,
  kDomain = 5,
  kBinder = 6,
  kLocalStream = 7,
};

struct TransportMediaMetadata {
  uint8_t  media_type  = 0;  // 2 = video, 0 = audio/control
  uint32_t frame_index = 0;
  bool     droppable   = false;
  bool     is_closed_rap = false;  // Only true when IsClosedRandomAccessPoint() passed
};

// Byte-exact 40-byte TCP_INFO snapshot shared between TCP3 and ABR (KB-03 & KB-06).
struct TcpInfoSnapshot {
  uint8_t  valid                = 0;
  uint8_t  reserved[7]          = {};
  uint32_t rtt_us               = 0;
  uint32_t bytes_in_flight      = 0;
  uint64_t bytes_sent           = 0;
  uint32_t cwnd_bytes           = 0;
  uint32_t snd_wnd_bytes        = 0;
  uint32_t bytes_retrans        = 0;
  uint32_t retrans_timeouts     = 0;
};
static_assert(sizeof(TcpInfoSnapshot) == 40);

struct NetworkEndpoint {
  std::string host;       // IPv4 string, "broadcast", or Unix socket name/path
  uint16_t    port = 0;
};

struct TransportSessionConfig {
  TransportType type = TransportType::kTcp;
  FramingMode   framing{};
  bool          fd_sharing_flag = false;
  bool          broadcast_flag  = false;
  uint32_t      send_buffer_bytes = 2u * 1024u * 1024u;
  uint32_t      recv_buffer_bytes = 2u * 1024u * 1024u;
  uint8_t       dscp_tos          = 0x88;  // AF41 (DSCP 34) for TCP3 media
};

class ITransportSessionObserver {
 public:
  virtual ~ITransportSessionObserver() = default;
  virtual void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                             const NetworkEndpoint& peer) = 0;
  virtual void OnClosed(int32_t transport_error_code, std::string_view reason) = 0;
  virtual void OnRecovering(uint32_t remaining_budget_ms) {}
  virtual void OnRecovered() {}
};

class ITransportSession {
 public:
  virtual ~ITransportSession() = default;
  virtual TransportType Type() const = 0;
  virtual NetworkEndpoint LocalEndpoint() const = 0;
  virtual NetworkEndpoint RemoteEndpoint() const = 0;
  virtual void SetObserver(std::weak_ptr<ITransportSessionObserver> observer) = 0;
  virtual bool Start() = 0;
  virtual void Close() = 0;
  virtual bool SendData(uint8_t channel_id, std::vector<std::byte> payload,
                        const TransportMediaMetadata& meta = {}) = 0;
  virtual bool SendTo(const NetworkEndpoint& dest, std::span<const std::byte> payload) {
    return false;  // Implemented by UDP2
  }
  // ABR queue-pressure hooks (implemented by TCP3; no-op on USB2/Local/UDP2):
  virtual size_t QueuedBytes() const { return 0; }
  virtual uint64_t OldestQueuedAgeMs() const { return 0; }
  virtual size_t DropQueuedMedia(bool skip_front) { return 0; }
  virtual bool PollTcpInfo(TcpInfoSnapshot* out_snapshot) const { return false; }
  // SCM_RIGHTS fd passing (implemented by Domain):
  virtual bool SendFd(int fd, std::span<const std::byte> payload) { return false; }
};

class ITransportServerObserver {
 public:
  virtual ~ITransportServerObserver() = default;
  virtual void OnSessionAccepted(std::shared_ptr<ITransportSession> session) = 0;
  virtual void OnServerError(int32_t error_code, std::string_view reason) = 0;
};

class ITransportServer {
 public:
  virtual ~ITransportServer() = default;
  virtual bool Start(std::weak_ptr<ITransportServerObserver> observer) = 0;
  virtual void Stop() = 0;
  virtual NetworkEndpoint BoundEndpoint() const = 0;
};

// Monotonic steady_clock helpers (required by ClockSync cmd=3002 & ABR).
int64_t TimestampUs();  // steady_clock microseconds
int64_t TimestampMs();  // steady_clock milliseconds

// Linux symbolic errno classifier (replaces macOS raw numeric table; PIT-WIRE-04).
// Note: synthetic watchdog error_code(123, generic_category()) is ALWAYS non-transient.
bool IsTransientNetworkError(const std::error_code& ec);

// Filtered IPv4 local interface enumerator (skips loopback, TUN, docker/lxc bridges; PIT-NET-01).
struct LocalInterfaceInfo {
  std::string name;
  std::string ipv4;
  bool        is_wireless = false;
  bool        is_default_route = false;
};
std::vector<LocalInterfaceInfo> GetLocalInterfaces(bool include_virtual = false);

}  // namespace openpico::base
```

**USB2 Linux Contract (`openpico/base/usb2_transport.h`):**
- Exposes `struct UsbDeviceDescriptorFilter { uint16_t vid, pid; uint8_t iface, cls, subcls, proto; };` and `kDefaultUsbDeviceDescriptorInfoList` (exact **30** entries from `KB-03` §5.1, intentionally omitting `0x2d40:0x00cc`).
- Dynamically loads `libusb-1.0.so.0` via `dlopen` (zero `-dev` header requirement, strict LGPL-2.1 compliance).
- Calls `libusb_set_auto_detach_kernel_driver(handle, 1)` before `libusb_claim_interface` (`PIT-USB-01`), filters lowercased `iProduct` containing `"swan"` or `"space"`, polls every `300 ms`, submits bulk IN `4 * wMaxPacketSize` with `1000 ms` non-fatal timeout resubmit, and maps `libusb` errors to upstream `0x44e..0x46e` codes.

---

### 4.2 `libs/common` (`openpico::common`) — Results, Models, `+1` Converters & Extensions

**Owned Headers (`libs/common/include/openpico/common/`):** `result.h`, `error_codes.h`, `enums.h`, `proto_cvt.h`, `models.h`, `video_frame.h`, `video_frame_extensions.h`, `edge_compression.h`, `remote_config_store.h`, `debug_options.h`.

```cpp
// openpico/common/result.h
namespace openpico::common {

class Result {
 public:
  constexpr Result() noexcept = default;
  Result(uint8_t domain, uint32_t local_code, std::string_view description);
  explicit Result(uint32_t packed_code, std::string_view description = {});

  static constexpr uint32_t Pack(uint8_t domain, uint32_t local_code) noexcept {
    return (static_cast<uint32_t>(domain) << 24) | (local_code & 0x00FFFFFFu);
  }
  static Result Ok() { return Result(0u, "Success"); }

  [[nodiscard]] bool ok() const noexcept { return error_code_ == 0u; }
  explicit operator bool() const noexcept { return ok(); }
  [[nodiscard]] uint32_t code() const noexcept { return error_code_; }
  [[nodiscard]] uint8_t domain() const noexcept { return static_cast<uint8_t>(error_code_ >> 24); }
  [[nodiscard]] uint32_t local_code() const noexcept { return error_code_ & 0x00FFFFFFu; }
  [[nodiscard]] std::string_view description() const noexcept { return description_; }

 private:
  uint32_t    error_code_ = 0;  // Matches ps_rpc::Result.result_code verbatim
  std::string description_;     // Capped at 127 bytes (matching strnlen <= 0x7f)
};

// All 138 verified error constants across domains 0x00, 0x01, 0x10, 0x20, 0x21
// in error_codes.h (including preserved duplicate 0x1000042a documented in PIT-WIRE-01),
// plus Result TransportErrorCodeToResult(int32_t transport_err).
}  // namespace openpico::common
```

```cpp
// openpico/common/proto_cvt.h
// SINGLE SOURCE OF TRUTH for C++ <-> Protobuf conversions, quarantining PIT-WIRE-01 (+1 shifts).
namespace openpico::common::cvt {

// +1 SHIFTED ENUMS (unit-tested exhaustively):
ps_rpc::DeviceType ToProto(DeviceType v);                         // -1->0, 0->1..3->4
DeviceType FromProto(ps_rpc::DeviceType v);
ps_rpc::SideType ToProto(SideType v);                             // -1->0, 0->1..2->3
SideType FromProto(ps_rpc::SideType v);
ps_rpc::DeviceTrackingOrigin ToProto(DeviceTrackingOrigin v);     // 0->1..2->3
DeviceTrackingOrigin FromProto(ps_rpc::DeviceTrackingOrigin v);
ps_rpc::SessionState ToProto(SessionStateType v);                 // 0->1..4->5
SessionStateType FromProto(ps_rpc::SessionState v);

// 1:1 IDENTITY ENUMS:
ps_rpc::ConnectionType ToProto(ConnectionType v);
ConnectionType FromProto(ps_rpc::ConnectionType v);
ps_rpc::Direction ToProto(Direction v);
Direction FromProto(ps_rpc::Direction v);
ps_rpc::PackageType ToProto(PackageType v);
PackageType FromProto(ps_rpc::PackageType v);
ps_rpc::AudioCodecType ToProto(AudioCodecType v);
AudioCodecType FromProto(ps_rpc::AudioCodecType v);
ps_rpc::VideoCodecType ToProto(VideoCodecType v);
VideoCodecType FromProto(ps_rpc::VideoCodecType v);
ps_rpc::VideoBitDepth ToProto(VideoBitDepth v);
VideoBitDepth FromProto(ps_rpc::VideoBitDepth v);
ps_rpc::GraphicsImageType ToProto(GraphicsImageType v);
GraphicsImageType FromProto(ps_rpc::GraphicsImageType v);

// Composite converters:
void ToProto(const Result& in, ps_rpc::Result* out);
Result FromProto(const ps_rpc::Result& in);
void ToProto(const DeviceInfo& in, ps_rpc::DeviceInfo* out);
void ToProto(const ServiceInfo& in, ps_rpc::ServiceInfo* out);
void ToProto(const SessionParam& in, ps_rpc::SessionParam* out);
SessionParam FromProto(const ps_rpc::SessionParam& in);
void ToProto(const VideoFrame& in, ps_rpc::VideoFrame* out);  // Maps oneof tags 101..107
VideoFrame FromProto(const ps_rpc::VideoFrame& in);

}  // namespace openpico::common::cvt
```

- **Non-Zero Defaults Preserved (`models.h`, `video_frame_extensions.h`):** `VideoCodecConfig::bitrate_mode = 2`, `ConnectionConfig::role = 2`, `PackageConfig::rtp_payload_type = 0xFF`, `VideoStream::graphics_binding = 0xFFFFFFFF`, `VideoFrameExtensionCodecInfo::video_full_range_flag = -1`, `GraphicsImage::type = kInvalid (-1)` (with Linux native `kVulkanMemoryFd = 20002` and `kDmaBufFd` mapped to `20002`).
- **`RemoteConfigStore` (`remote_config_store.h`):** Thread-safe reader/writer lock over `|`-flattened JSON keys under `data.settings` + `CodeSwitchFlag` bool map; supports `UpdateFromFile`, `UpdateFromJsonString`, and typed getters with defaults.

---

### 4.3 `libs/protocol` (`openpico::protocol`) — RPC, Discovery, Sessions, ClockSync & Switch

**Owned Headers (`libs/protocol/include/openpico/protocol/`):** `rpc.h`, `streaming_server_rpc.h`, `streaming_client_rpc.h`, `event_server_rpc.h`, `discovery.h`, `service_detector.h`, `peer_service_connection.h`, `peer_service_manager.h`, `clock_sync.h`, `switch_connection_manager.h`, `switch_pico_connect.h`, `switch_pdc.h`, `event_stream.h`, `udp_probe_session.h`, `usb_fault_telemetry.h`.

```cpp
// openpico/protocol/rpc.h
namespace openpico::protocol {

// Exact ps_rpc::Rpc channel-0/event-stream envelope:
// 0x10 Raw | BE16(0x2000 | (cmd_id & 0x0FFF)) Notify | 0x30 Request | 0x40 Response.
enum class RpcError : int32_t {
  kOk = 0, kNotRunning = -1, kStoppedInFlight = -2, kSendFailed = -3,
  kTimeout = -5, kDuplicateRequestId = -6, kParseRequestFailed = -7, kParseResponseFailed = -8,
};

using RpcSendBytesFn = std::function<bool(std::vector<std::byte> bytes)>;
using RpcRequestHandler = std::function<void(
    uint32_t cmd_id, std::span<const std::byte> req_body,
    std::function<void(int32_t err, std::vector<std::byte> resp_body)> reply)>;
using RpcNotifyHandler = std::function<void(uint16_t cmd_id, std::span<const std::byte> body)>;
using RpcRawHandler    = std::function<void(std::span<const std::byte> body)>;

class RpcEndpoint {
 public:
  RpcEndpoint(boost::asio::any_io_executor executor, RpcSendBytesFn send_fn);
  void Start();   // Seeds request_id_ uniformly in [1, 10000]
  void Stop();    // Completes all in-flight promises with RpcError::kStoppedInFlight

  void SetRequestHandler(RpcRequestHandler handler);
  void SetNotifyHandler(RpcNotifyHandler handler);
  void SetRawHandler(RpcRawHandler handler);

  // Feed one complete outer-framed payload from channel 0 (or EventStream ch=E).
  void OnReceivePayload(std::span<const std::byte> payload);

  RpcError SendRaw(std::span<const std::byte> data);
  RpcError SendNotify(uint16_t cmd_id, const google::protobuf::MessageLite& msg);
  void SendRequest(uint32_t cmd_id, const google::protobuf::MessageLite& req,
                   std::chrono::milliseconds timeout,
                   std::function<void(RpcError err, std::span<const std::byte> resp_body)> cb);
};

// EventMessage helper guaranteeing unqualified Descriptor::name() (PIT-WIRE-02).
ps_rpc::EventMessage MakeEventMessage(const google::protobuf::Message& msg, uint64_t event_id = 0);
std::string_view UnqualifiedTypeName(const google::protobuf::Descriptor* desc);

}  // namespace openpico::protocol
```

```cpp
// openpico/protocol/discovery.h & peer_service_manager.h
namespace openpico::protocol {

struct DiscoveredPeer {
  std::string method;       // "mdns" | "broadcast" | "manual"
  std::string remote_id;    // e.g. "hmd_XXXXXXXX"
  std::string ipv4;
  uint16_t    tcp_port = 0;
  int64_t     last_seen_ms = 0;
};

class IDiscoveryBackend {
 public:
  virtual ~IDiscoveryBackend() = default;
  virtual std::string_view MethodName() const = 0;
  using PeerCallback = std::function<void(const DiscoveredPeer&, bool added)>;
  virtual bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) = 0;
  virtual void Stop() = 0;
};
// Concrete backends: AvahiMdnsBrowser ("_picoxrss2._tcp", browse-only, ignores TXT, IPv4),
// UdpBroadcastDiscovery (port 61537, 41B password, 500ms TX, >=1501ms expiry, 3-char prefix filter),
// ManualTcpDiscovery (0.0.0.0:0, "<service_id> <tcp_port>\n", 1000ms read timeout),
// MockDiscoveryBackend (for unit/loopback tests).

// MediaTransport abstraction bridging PeerServiceConnection channels 1..254 to libs/media.
class IMediaChannel {
 public:
  virtual ~IMediaChannel() = default;
  virtual uint8_t LocalChannelId() const = 0;
  virtual uint8_t RemoteChannelId() const = 0;
  virtual common::ConnectionType ConnectionType() const = 0;
  virtual bool SendMedia(std::vector<std::byte> data,
                         const base::TransportMediaMetadata& meta = {}) = 0;
  virtual size_t QueuedBytes() const = 0;
  virtual uint64_t OldestQueuedAgeMs() const = 0;
  virtual size_t DropQueuedMedia(bool skip_front) = 0;
  virtual bool PollTcpInfo(base::TcpInfoSnapshot* out) const = 0;
  virtual void SetReceiveCallback(std::function<void(std::vector<std::byte>)> cb) = 0;
};

// PeerServiceConnection enforces:
// 1. Outbound TCP3 tie-breaker: remote_id < local_id ("hmd_" < "xre_" -> PC dials HMD).
// 2. First-packet TCP guard: ch==0, Request (0x30), cmd_id in {101, 1001, 3001, 3002}.
// 3. Handshake role gate: service_type==0 (HMD) initiates 0x65; service_type==1 (PC) responds passively.
// 4. KeepAlive (0xBB9, 1000ms period / 5000ms timeout) + 5000ms TransportActivityWatchdog.
// 5. ClockSync (0xBBA, Role=0 PC initiator: 100ms initial, 1000ms interval, 500ms timeout, steady_clock us).
// 6. USB grace recovery (5000ms cumulative budget on kUsbSessionOffline 0x1000046c + channel rebind).
class PeerServiceConnection;

// SwitchConnectionManager binds dynamic channel ch=S via ch=0 cmd_id=0xC9 AllocateSwitchChannelEvent
// and transmits BARE serialized ps_rpc::EventMessage (ZERO ps_rpc::Rpc header bytes!).
class SwitchConnectionManager;

// EventStreamImpl binds SessionParam.event_streams[0] on reliable peer TCP3/USB2 ch=E
// using RpcEndpoint (0x20C9 Notify / 0x30 0x65 Request).
class EventStream;

// UdpProbeSession implements 40-byte BE "PUPB" v1 probes (seq starts at 1; 64B light / 1200B burst / 40B ACK).
class UdpProbeSession;

}  // namespace openpico::protocol
```

---

### 4.4 `libs/media` (`openpico::media::video` & `openpico::media::audio`)

**Video Owned Headers (`libs/media/include/openpico/media/video/`):** `video_packetizer.h`, `bitstream_validator.h`, `mesh_utils.h`, `abr_config.h`, `abr_controller.h`, `video_encoder.h`, `encoder_probe.h`, `video_stream_pipeline.h`, `video_stats.h`.

```cpp
// openpico/media/video/video_packetizer.h & bitstream_validator.h
namespace openpico::media::video {

inline constexpr std::array<std::byte, 2> kIdrRequestPacket{std::byte{0xBD}, std::byte{0x01}};

// Validates 4-byte Annex-B + inline SPS/PPS(/VPS) + strict closed-RAP:
// - H.264: SPS(7) + PPS(8) + IDR(5)
// - H.265: VPS(32) + SPS(33) + PPS(34) + IDR_W_RADL(19) or IDR_N_LP(20) [REJECTS CRA 21!]
// - AV1:   OBU_SEQUENCE_HEADER(1) + strict KEY_FRAME (<=0x1F) within first 32 OBUs
bool IsKeyFrame(common::VideoCodecType codec, std::span<const std::byte> bitstream);
bool IsClosedRandomAccessPoint(common::VideoCodecType codec, std::span<const std::byte> bitstream);
int32_t ParseVideoFullRange(common::VideoCodecType codec, std::span<const std::byte> bitstream);

// Serializes 1 complete frame into a single buffer (no MTU fragmentation):
// - PackageType::kRaw (2): [be32 frame_idx][bitstream]
// - PackageType::kDynamic (3): 60B PicoDynamicPacket (BE ints, IEEE-754 LE floats)
// - PackageType::kDynamicExtension (4): [be32 idx][u8 count][TLVs 1/2/3/6/7/8/9][bitstream]
//   (Types 4/5/10 skipped on wire; Receiver strips CodecInfo type 3 before decode.)
std::vector<std::byte> SerializeVideoPacket(common::PackageType pkg_type,
                                            const common::VideoFrame& frame);
std::expected<common::VideoFrame, common::Result> DeserializeVideoPacket(
    common::PackageType pkg_type, std::span<const std::byte> wire_packet);

}  // namespace openpico::media::video
```

```cpp
// openpico/media/video/video_encoder.h & encoder_probe.h
namespace openpico::media::video {

enum class EncoderBackendType { kNvenc, kVaapi, kVulkanVideo, kSoftware, kMock };

struct RawVideoSurface {
  enum class Storage { kDmaBufFd, kCpuBgra, kCpuNv12 };
  Storage  storage = Storage::kCpuBgra;
  int      dma_buf_fd = -1;       // Non-owning borrowed FD (valid during Encode() call)
  uint64_t drm_modifier = 0;
  uint32_t drm_fourcc = 0;
  const uint8_t* plane_data[2] = {};
  uint32_t stride[2] = {};
  uint32_t width = 0;
  uint32_t height = 0;
  int64_t  timestamp_ns = 0;
  uint32_t frame_index = 0;
};

struct EncodedVideoFrame {
  std::vector<std::byte> bitstream;  // Guaranteed 4-byte Annex-B (H.264/HEVC) or OBU (AV1)
  uint32_t frame_index = 0;
  int64_t  encode_start_ms = 0;
  int64_t  encode_finish_ms = 0;
  bool     is_closed_rap = false;
  int32_t  full_range_flag = -1;
};

struct VideoEncoderParams {
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  common::VideoBitDepth  bit_depth = common::VideoBitDepth::k8Bit;
  uint32_t width = 1920;         // Caller aligns to 64 px for desktop streaming
  uint32_t height = 1080;
  uint32_t fps = 60;
  uint32_t target_kbps = 60000;  // min=0.95x, max=1.20x
  uint32_t gop_frames = 0;       // 0 = infinite / IDR-on-demand
  std::string render_node;       // Preferred /dev/dri/renderD* (matches compositor GPU!)
  bool     low_latency = true;   // Enforces B-frames=0, closed GOP, disableCRA=1, repeat headers
};

class IVideoEncoder {
 public:
  virtual ~IVideoEncoder() = default;
  virtual EncoderBackendType BackendType() const = 0;
  virtual std::string DeviceName() const = 0;
  virtual common::Result Initialize(const VideoEncoderParams& params) = 0;
  virtual std::expected<EncodedVideoFrame, common::Result> Encode(
      const RawVideoSurface& input, bool force_idr) = 0;
  virtual common::Result UpdateBitrate(uint32_t target_kbps) = 0;  // Hot reconfig, no teardown
  virtual void Shutdown() = 0;
};

struct GpuEncoderCapability {
  std::string render_node;      // e.g. "/dev/dri/renderD128"
  std::string gpu_name;
  EncoderBackendType backend;
  bool supports_h264 = false;
  bool supports_hevc_8bit = false;
  bool supports_hevc_10bit = false;
  bool supports_av1 = false;
};

// Probes ALL /dev/dri/renderD* nodes at runtime (never hardcodes renderD128 for VA-API; PIT-GPU-01).
std::vector<GpuEncoderCapability> ProbeSystemEncoders();
std::unique_ptr<IVideoEncoder> CreateBestEncoder(const VideoEncoderParams& params);

}  // namespace openpico::media::video
```

**Audio Owned Headers (`libs/media/include/openpico/media/audio/`):** `audio_wire.h`, `audio_jitter_buffer.h`, `audio_dsp.h`, `audio_backend.h`, `pipewire_audio_backend.h`, `audio_device_manager.h`, `audio_stream_pipeline.h`, `audio_stats.h`.

```cpp
// openpico/media/audio/audio_backend.h
namespace openpico::media::audio {

inline constexpr uint32_t kDefaultSampleRateHz = 48000;
inline constexpr uint32_t kDefaultChannels     = 2;
inline constexpr uint32_t kChunkFrames10Ms     = 480;    // 10.00 ms @ 48 kHz
inline constexpr size_t   kChunkBytes10Ms      = 1920;   // 480 * 2ch * 2B (S16LE), 0-byte wire header

enum class AudioOutputRoute : uint32_t { kHmd = 0, kPc = 1, kBoth = 2 };

struct AudioConfigState {
  bool             mic_enabled = true;
  float            mic_volume = 0.80f;  // [0.0, 1.0]
  bool             change_default_mic = true;
  AudioOutputRoute output = AudioOutputRoute::kBoth;
  bool             bypass = false;      // Set true on hmd_screen_state screen_on=false
};

// Strictly lock-free PCM callbacks invoked from RT PipeWire thread (or test harness).
using AudioCaptureCallback = std::function<void(std::span<const int16_t> interleaved_s16_480f)>;
using AudioRenderCallback  = std::function<void(std::span<int16_t> out_interleaved_s16_480f)>;

class IAudioBackend {
 public:
  virtual ~IAudioBackend() = default;
  virtual common::Result Initialize() = 0;  // Runs crash-recovery check on audio_restore.json
  virtual void Shutdown() = 0;              // Restores prior default sink/source BEFORE destroying nodes
  virtual common::Result StartSpeakerCapture(AudioOutputRoute route, AudioCaptureCallback cb) = 0;
  virtual void StopSpeakerCapture() = 0;
  virtual common::Result StartVirtualMicrophone(bool set_as_default, AudioRenderCallback cb) = 0;
  virtual void StopVirtualMicrophone() = 0;
  virtual void SetMicMute(bool muted) = 0;
  virtual void SetMicVolume(float volume_0_to_1) = 0;
};
// Concrete backends: PipeWireAudioBackend (libpipewire-0.3 virtual Audio/Sink + Audio/Source +
// physical sink .monitor for "both" + 3-tier fallback + 3-layer crash safety), NullAudioBackend (CI).

// Exact WP-6 adaptive jitter buffer ([40..150] ms clamp, 1 MiB ring, 1000ms holdoff in sink,
// Hann fade-in/crossfade + progressive smooth mute + 50 Hz 1-pole HPF PLC).
class AudioJitterBufferSimple;

}  // namespace openpico::media::audio
```

---

### 4.5 `libs/client_sdk` (`openpico::client`) — Local IPC Client & JSON/Binary Bridge

**Owned Headers (`libs/client_sdk/include/openpico/client/`):** `streaming_client.h`, `pico_connect_external.h`.

- `StreamingClient`: connects via `LocalStream` (`/tmp/pico_connect_pipe`) or TCP (`127.0.0.1:54000`), generates 8-char random `client_id`, runs `ConnectToService` (`0x3E9`, `500 ms`, `client_version = "2.5.6.7"`, `client_description`), `DisconnectFromService` (`0x3EA`, `100 ms`), `ProcessClientRequest` (`0x7D1`), and `ProcessNotifyEvent` (`0x7D3`).
- `PICOConnectExternal`: mirrors upstream `libps_pico_connect_external_sdk`:
  - `SendJsonEvent(type, json)` -> passes `"UnConnectJsonCommandEvent"` raw; parses all others via `google::protobuf::util::JsonStringToMessage`.
  - Binary fast paths bypassing JSON: `SubmitVideoFrame(ts_ms, display_id, GraphicsImage)`, `SendInputDeviceEvent`, `SendMouseCursorStyle`, `SendClipboardUpdate`, `SendPchRequest`, `SendPchActive`.
  - Inbound callbacks: binary fast paths for `MotionEvent`, `XRShellInputButtonEvent`, `InputDeviceEvent`, `ControllerButtonEvent`, `ClipboardUpdateEvent`, `UsbFaultEvent`, `PCH*`; all others serialized via `MessageToJsonString` to `OnReceiveJsonEvent`.

---

### 4.6 `libs/capture` (`openpico::capture` + `libopenpico_connect_core.so`)

**Owned Headers (`libs/capture/include/openpico/capture/`):** `pico_connect_core_c_abi.h`, `capture_types.h`, `capture_backend.h`, `virtual_display_manager.h`, `display_layout.h`, `input_injector.h`, `keycode_tables.h`, `clipboard_backend.h`, `gpu_monitor.h`, `capture_client_linux.h`.

1. **Byte-Exact C ABI (`pico_connect_core_c_abi.h`):** Exports all **44** upstream symbols (`SetConnectToServiceCallback` .. `SendClipboardUpdate`) with exact C struct layouts verified via `static_assert`:
   - `sizeof(Resolution) == 0x20`, `sizeof(CaptureObject) == 0xB30`, `sizeof(DisplayOrigin) == 0x28`, `sizeof(GPUUtilization) == 0x18`, `sizeof(GPUInfo) == 0x220` (`offsetof(GPUInfo, name) == 1`).
   - Enforces the exact 7 required callbacks on `Initialize()` (returning `-2` if any missing, `-1` if already initialized, `0` on OK).
   - Fixes upstream bugs: `CheckIfSupportSuchCodecType(1=avc, 2=hevc, 3=av1)` calls real `media::video::ProbeSystemEncoders()` (instead of hardcoded `true`); `SetOriginForDisplay` returns its actual boolean result; `StartGPUMonitor` reports real NVML / DRM sysfs utilization on a 1 s timer.
2. **Pluggable Linux Platform Backends (pure abstract C++23 interfaces):**
   - `ICaptureBackend`: `PortalPipeWireCapture` (Wayland primary: `org.freedesktop.portal.ScreenCast` + `persist_mode=2` restore token + `libpipewire-0.3` `SPA_DATA_DmaBuf` -> `GraphicsImage{type=20002, handle=dmabuf_fd}`, `SPA_META_Cursor`), `X11ShmCapture` (X11 fallback: `XShmGetImage` + `XDamage` + `XFixesGetCursorImage`), `SyntheticTestCapture` (deterministic test pattern for headless CI).
   - `IVirtualDisplayBackend`: Mutter `DisplayConfig` / Portal `VIRTUAL` source / kernel `VKMS` / XRandR virtual CRTC; enforces max 3 virtual displays (`"PICO Streaming Display 0..2"`), 4 exact 16:9 HiDPI logical modes (`1280×720@2x`..`1920×1080@2x`), `id = did | (type << 48)`, `[50, 100, 200] ms` readiness probes, `10 s` timeout, pure-geometry `NormalizeDisplays` (`w1=1.0, w2=1.0`), and `SetPrivacyForDisplay(0|1|2)` (rejecting `2` on primary display, guaranteed restore on teardown).
   - `IInputBackend`: `LibeiInputBackend` (Wayland primary via `RemoteDesktop` + `InputCapture` portals + `libei-1.0`), `UinputInputBackend` (`/dev/uinput` + `libevdev` fallback), `XTestInputBackend` (X11 fallback), `MockInputBackend` (CI). Uses compile-time composed **Android `AKEYCODE_*` -> Linux `evdev`** tables + JP(14)/DE(6)/UK(1) layout overrides + `g_6e088` numpad normalization + anti-echo guard (`0x91c0` logical tag) + `Cmd/Super+Q` suppression + `500 ms` multi-click + `500 ms / 100 ms` key-hold repeat + `KBD_FIX` stuck-key bitsets + `8 ms / >=3 px` mouse coalescing + `60 ms / 350 ms` scroll debounce.
   - `IClipboardBackend`: Wayland `org.freedesktop.portal.Clipboard` / `ext-data-control-v1` + X11 `XFixes` selection monitor + `MockClipboardBackend`.
   - `IGpuMonitorBackend`: `NvmlGpuMonitor` (`dlopen("libnvidia-ml.so.1")`) + `DrmSysfsGpuMonitor` (`/sys/class/drm/card*/device/gpu_busy_percent`) + `MockGpuMonitor`.

---

### 4.7 Wire Formats, Protocol State Machines & End-to-End Signaling

All wire layouts are frozen strictly to verified `docs/kb/02`–`07`:

```mermaid
stateDiagram-v2
    [*] --> Idle: Daemon starts PeerClientManager (/tmp/pico_connect_pipe)
    Idle --> Discovering: First local client connects (PICOConnectExternal)
    Discovering --> Idle: Last local client disconnects (lazy stop)

    state Discovering {
        [*] --> Scanning: Avahi _picoxrss2._tcp + UDP 61537 + Manual TCP + USB2 30-VID/PID
        Scanning --> TransportUp: Outbound TCP3 (hmd_ < xre_) OR USB2 bulk matched
        TransportUp --> Handshaking: KeepAlive (0xBB9, 1s) -> HMD sends ConnectToPeerService (0x65)
        Handshaking --> PeerConnected: PC replies ConnectPeerServiceResp + starts ClockSync (0xBBA) + AllocSwitch (0xC9)
    }

    PeerConnected --> PermissionCheck: [ch=S bare] ApplyConnectPermissionRequest
    PermissionCheck --> PeerConnected: USB bypass OR (!verification) OR token match -> kOk
    PermissionCheck --> PeerConnected: Wi-Fi token mismatch -> kAccessDenied (0x10000428)

    PeerConnected --> Connecting: [ch=S bare] ConnectToExternalDeviceRequest
    Connecting --> Connected: App approves (instant USB / 30s Wi-Fi confirm) -> ConnectToExternalDeviceResponse
    Connecting --> PeerConnected: Timeout / Reject / CancelWifiConnectConfirmRequest

    Connected --> Streaming: StartDisplayStreaming -> SetStreamingSessionParam (Video ch=V, Audio ch=A, Event ch=E, PUPB)
    Streaming --> Connected: StopDisplayStreaming / Capture teardown
    Streaming --> UsbGraceRecovery: USB kUsbSessionOffline (0x1000046c) & KA <= 2s
    UsbGraceRecovery --> Streaming: USB replug within 5000ms cumulative budget (UpdatePeerConnection)
    UsbGraceRecovery --> PeerConnected: 5000ms budget exhausted
    Connected --> PeerConnected: Disconnect (USB keeps transport alive; Wi-Fi calls StopByLocalUser)
```

---

### 4.8 Data Flow, Memory & Concurrency Model

#### Thread Topology (`openpico-server`)
1. **Control & Network I/O Pool (`2` Boost.Asio `io_context` threads, serialized via per-session `boost::asio::strand`):** Runs TCP3, UDP2 (`61537` + `"PUPB"`), `ManualServer`, `LocalStream` (`/tmp/pico_connect_pipe`), `ControlServer` (`/tmp/ps_server_control_swan`), `RpcEndpoint`, `SwitchConnectionManager`, `KeepAlive`, `ClockSync`, and `AbrController` (`50 ms` tick, `20 ms` `TCP_INFO` poll).
2. **USB Event Thread (`1` `std::jthread`):** Runs `libusb_handle_events_timeout_completed` + `300 ms` scan timer; posts parsed frames onto session strand.
3. **Per-Display Video Encode Thread (`1` `std::jthread` per active stream):** Consumes bounded depth-2 input queue (drops stale pending frames when `pending >= 2` to cap latency), runs optional Vulkan compute pass (64-px align, colorimetry, 32×32 AADT warp, BGRA->NV12/P010), invokes `IVideoEncoder::Encode`, verifies `IsClosedRandomAccessPoint`, packetizes into `Raw`/`Dynamic`/`Extension`, and enqueues on TCP3/USB2 with `TransportMediaMetadata`.
4. **Audio RT Thread (`1` `pw_thread_loop`, real-time priority):** Strictly lock-free SPSC rings between PipeWire `on_process` and the network strand (`AudioSendStream` emits exact `1,920 B` chunks; `AudioSinkImpl` enforces `1,000 ms` startup holdoff -> `AudioJitterBufferSimple` `[40..150] ms` -> Hann/50 Hz HPF PLC).

#### Thread Topology (`openpico-connect`)
1. **GTK3 / WebKitGTK Main Thread:** Owns UI windows (`990×600`, `880×600`), Ayatana AppIndicator3 tray, JS bridge dispatch (`g_idle_add` marshaling from background threads), and `ClipboardMonitor`.
2. **`Center` & `BackgroundWorker` Strands (`libopenpico_connect_core.so`):** Serializes `PICOConnectExternal` IPC callbacks, HMD control state machine (`UpdateHmdControlByState`), and async `RemoteConfigStore` reloads.
3. **Capture & Input Threads (`CaptureClientLinux`):** PipeWire `pw_thread_loop` (DMA-BUF capture + `SPA_META_Cursor` + `7`-slot buffer ring) and `libei` / `evdev` poll thread (`8 ms` mouse coalescing, `100 ms` key-hold repeat).

#### Backpressure & Drop Policy
- **Video Ingress:** Queue depth `2`; newer frame supersedes unencoded older frame (`pending >= 2` drops oldest).
- **TCP3 Outbound Queue:** Bounded by ABR `HardLimitBytes = (target_kbps * 50 ms) / 8`; `DropQueuedMedia(skip_front=true)` purges strictly `media_type == 2 && droppable && !is_closed_rap`, preserving in-flight socket writes, control RPC, audio PCM, and closed-RAP IDR frames.
- **Audio:** `AudioJitterBufferSimple` drops `1,920 B` chunks with Hann crossfade when buffered audio exceeds adaptive `clamp(ceil10(net+dev), 30, 140) + 10` ms (`[40..150] ms`).

---

### 4.9 Failure Modes & Cleanup Guarantees

| Failure Mode | Detection Mechanism | Guaranteed Recovery & Resource Cleanup |
|---|---|---|
| **Wi-Fi transient drop / AP roam** | Linux symbolic `IsTransientNetworkError` (`ECONNRESET`, `ETIMEDOUT`, etc.) | TCP3 enters `5,000 ms` `PRC1` reconnect window (`500 ms` retry, `3,000 ms` anti-flap); keeps `ch=0` control frames, discards torn partial writes; server `MSG_PEEK` rebinds live session seamlessly. |
| **USB cable glitch during streaming** | `libusb` `NO_DEVICE` -> `kUsbSessionOffline (0x1000046c)` | If `IsConnected && IsStreaming && KA <= 2000 ms`, arms `5,000 ms` cumulative grace timer; replug rebinds video/audio/event channels via `UpdatePeerConnection` without tearing down encoders. |
| **Daemon `SIGTERM` or `SIGKILL` crash** | Signal handler (`SIGTERM`/`SIGINT`) or PipeWire socket EOF (`SIGKILL`) | **3-layer audio safety:** (L1) explicit PipeWire `default` metadata restore before `pw_stream_destroy()`; (L2) PipeWire auto-destroys virtual nodes on `SIGKILL`; (L3) `$XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json` recovers stale metadata on next boot. Sockets unlinked cleanly; USB interfaces released with `libusb_clear_halt`. |
| **UI crash while privacy/virtual displays active** | `openpico-server` observes `/tmp/pico_connect_pipe` EOF | Daemon stops streaming, notifies HMD, resets state to `kIdle`; `libopenpico_connect_core` `Finalize()` / `atexit` restores display gamma/DPMS and destroys virtual displays; desktop shell recovers orphaned display state on relaunch. |
| **Portal consent revoked / PipeWire stream error** | Portal `Closed` D-Bus signal or `PW_STREAM_STATE_ERROR` | Emits `CaptureErrorStoppedCallback(object_id)` -> orchestrator cleanly sends `DisconnectFromPeerDeviceRequest` and resets capture state without deadlocking threads. |
| **Encoder failure (e.g. HEVC/AV1 init error on Ampere)** | `IVideoEncoder::Initialize` returns non-Ok `Result` | Automatic fallback to H.264 (`kH264 = 1`) for desktop streams; `VideoStreamEncoder` retries failed encoders with `1,000 ms` backoff; ABR disables permanently after `5` consecutive `UpdateBitrate` failures. |
| **Malformed / hostile wire frames** | `PacketParser` (`len == 0` or `len > 32 MiB`), `CheckFirstReceiveData`, TLV bounds checks | Immediate session close before allocation; zero unchecked pointer casts; bounded 32-OBU AV1 scan; capped 127-byte error descriptions. |

---

## 5. Alternatives Considered

Detailed comparisons live in ADRs `0001`–`0005`; summary of top-level architectural pivots:

| Decision Area | Chosen Architecture | Rejected Alternatives | Governing ADR |
|---|---|---|---|
| **Core Language & Stack** | **C++23 Monorepo** (`g++ 15`, CMake 4.2, Ninja, Boost 1.90, Protobuf 29.3) matching PICO's 5-lib core footprint | Pure Rust (blocked on missing `libclang-dev` for `pipewire-rs`/`libva`/`nvenc` FFI bindgen) · Hybrid Rust+C++ (double build/FFI friction) | [ADR-0001](../adr/0001-tech-stack-and-oss-reuse.md) |
| **Process Model** | **2-Process Split** (`openpico-server` daemon + `openpico-connect` / `openpico-cli` clients over `/tmp/pico_connect_pipe`) | Monolithic single process (breaks headless CLI / `systemd --user` persistence & upstream SDK drop-in compatibility) | [ADR-0002](../adr/0002-process-ipc-and-wire-compatibility.md) |
| **Video / Audio / Input** | **NVENC(`dlopen`) + VA-API + Vulkan Video**; **PipeWire native virtual nodes**; **Portal+`libei` + `uinput`/X11** | FFmpeg-only encode (missing `-dev` headers, hides low-latency IDR/rate control); PulseAudio-only (higher latency); `uinput`-only (broken multi-monitor Wayland mapping) | [ADR-0003](../adr/0003-linux-video-audio-capture-input-backends.md) |
| **Desktop Shell & UI** | **Native C++23 GTK3 + WebKitGTK-4.1 + AppIndicator3** hosting **Vite + React 18 + `@douyinfe/semi-ui`** | Electron 36 (368–525 MB bloat) · Tauri 2.x (adds Rust toolchain + C-FFI glue just to call our C++ `libopenpico_connect_core.so`) · Native GTK/Qt rewrite (loses 1:1 Semi-UI visual parity & 629 i18n layout) | [ADR-0004](../adr/0004-desktop-ui-shell-and-ipc-contract.md) |
| **Testing & Packaging** | **GoogleTest + Golden Wire Vectors + Live GPU + Mock-HMD Loopback** + `systemd --user` + `udev` | Hardware-only testing (impossible in CI / without HMD attached) | [ADR-0005](../adr/0005-testing-conformance-lint-and-packaging.md) |

---

## 6. Cross-Cutting Concerns

- **Security & Privileges:** Zero root processes. USB device access uses rootless `udev` `TAG+="uaccess"` (`MODE="0660", GROUP="plugdev"`). Screen capture and remote input go through user-consented XDG Desktop Portals (`ScreenCast`, `RemoteDesktop`, `InputCapture`). All wire decoders validate lengths (`1 <= len <= 32 MiB`), TLV bounds, and protobuf sizes before allocation. Local IPC `/tmp/pico_connect_pipe` is created with `0700`/`0600` owner-only permissions (also supporting `$XDG_RUNTIME_DIR/openpicoconnect/pico_connect_pipe` with symlink compatibility).
- **Performance & Resource Budget:**
  - Idle daemon: `< 15 MB` RSS, `< 0.1%` CPU (discovery paused when no local client is connected!).
  - Active 1440p@90Hz streaming: `< 120 MB` total RSS (daemon + native WebKitGTK shell), `< 8%` single-core CPU overhead (GPU DMA-BUF encode), `< 300 MB` VRAM.
- **Observability & Diagnostics:** Structured `spdlog` rotating logs (`2 MiB × 14`) in `$XDG_STATE_HOME/openpicoconnect/logs/` (`openpico-server.log`, `openpico-connect.log`, `openpico-capture.log`); live perf-panel stats (`VideoStreamStatsCalculator`, `AudioStatistic`, `AutoRatePanelState`); one-click local diagnostic `.tar.gz`/`.zip` export redacting any user tokens (zero cloud upload).
- **Linux Portability Matrix:**
  - **Compositors:** GNOME Wayland (Mutter — primary verified host), KDE Plasma Wayland (KWin), wlroots/Hyprland (via `xdg-desktop-portal-wlr` + `wlr-output-management`), X11 (XShm + XDamage + XRandR + XTest/uinput), and Headless CI (`SyntheticTestCapture` + `NullAudioBackend`).
  - **GPUs:** NVIDIA proprietary (`NVENC` + `Vulkan Video` + `NVML`), AMD Mesa (`VA-API` + `Vulkan Video` + `DRM sysfs`), Intel (`VA-API` + `Vulkan Video`), and Dual-GPU hybrid systems (compositor-node affinity).
- **Compliance:** Strictly adheres to [CODING_STANDARDS_AND_LINT.md](../CODING_STANDARDS_AND_LINT.md) (`-Wall -Wextra -Wpedantic -Werror`, ASan/UBSan/TSan, Apache-2.0 OSS hygiene) and directly mitigates every logged trap in [PITFALLS_AND_GOTCHAS.md](../PITFALLS_AND_GOTCHAS.md) (`PIT-BUILD-01..06`, `PIT-GPU-01..02`, `PIT-WAYLAND-01`, `PIT-AUDIO-01`, `PIT-USB-01`, `PIT-INPUT-01`, `PIT-NET-01`, `PIT-WIRE-01..10`).

---

## 7. Testing & Verification Plan

| Test Layer | Scope | Environment | Pass Criterion |
|---|---|---|---|
| **L1 — Unit & Golden Wire Tests** | 0/1/4/5B framing, `PRC1` hello, `+1` enum converters, 138 `Result` codes, `ps_rpc::Rpc` envelope, `PicoDynamicPacket` 60B & 7 TLVs (mixed endian), strict closed-RAP & 32-OBU AV1 parser, `MeshUtils` AADT curves, 52-key ABR state machine, 40B `"PUPB"` probe, `AudioJitterBufferSimple` & Hann/50Hz HPF PLC, 119+144+JP/DE/UK keymaps, `NormalizeDisplays` | Headless CI (`g++ 15`, ASan + UBSan + TSan) | 100% golden-vector pass, 0 leaks, 0 UB, 0 data races |
| **L2 — Live Linux Hardware / Subsystem Tests** | Live RTX 3060 NVENC & Vulkan Video H.264/HEVC encode, AMD iGPU VA-API H.264/HEVC encode, `ProbeSystemEncoders()`, PipeWire virtual sink/source loopback (`1920 B` chunks + crash-restore verification), `uinput`/portal smoke tests | `devbox` (Ubuntu 26.04 dual-GPU + PipeWire 1.6.2) | Valid closed-RAP Annex-B bitstreams, `< 10 ms` encode time, clean PipeWire default restore |
| **L3 — Mock PICO HMD Loopback E2E** | Real `openpico-server` <-> `MockPICOHeadset` over `127.0.0.1` TCP3 + UDP `61537` + `"PUPB"` + `/tmp/pico_connect_pipe` + `SyntheticTestCapture`: Discovery -> Outbound TCP3 -> HMD `0x65` -> `ClockSync` -> `AllocateSwitch` -> `ApplyConnectPermission` -> `ConnectToExternalDevice` -> `StartDisplayStreaming` -> Video/Audio/EventStream -> Input -> Disconnect | Headless CI & `devbox` | Full lifecycle green, valid decoded frames + PCM loopback + clean teardown in `< 10 s` |
| **L4 — Real PICO Hardware Interop** | Stock PICO 4 / PICO 4 Ultra / Space Pro over Wi-Fi 6/7 & USB 3.x | Phase 5 hardware lab | 60-min soak test, 0 desyncs, USB 5s grace recovery pass, Wi-Fi `PRC1` reconnect pass |

---

## 8. Phase 4 Parallel Implementation Plan & Non-Overlapping Ownership

Because the module DAG (§3.2) and public header contracts (§4.1–§4.6) are frozen, Phase 4 executes in **two fast waves** across **10 non-overlapping implementation slices** with zero merge conflicts:

| Wave | Phase-4 Worker Role | Exclusive Directory / File Ownership | Depends On (Headers Only / Linked) | Exit Verification |
|---|---|---|---|---|
| **Wave 1** | `impl-base` | `libs/base/**`, `tests/base/**` | `Boost 1.90`, `spdlog`, `fmt` | Framing, `PRC1`, TCP3/UDP2/LocalStream/Domain, `dlopen` USB2 allowlist & `IsTransientNetworkError` unit tests green |
| **Wave 1** | `impl-common` | `libs/common/**`, `tests/common/**` | `openpico_proto`, `libs/base/include/**` | All 138 `Result` codes, `+1` `proto_cvt` round-trip, 10 `VideoFrameExtension*`, `EdgeCompressionConfig`, `RemoteConfigStore` green |
| **Wave 1** | `impl-ui` | `ui/**` | WP-9 `window.apis` TS contract (`ui/src/ipc/contract.ts`) | `pnpm typecheck && pnpm lint && pnpm build` green; all 8 presets, CN/EN i18n, 5 upstream bug fixes, mock-IPC dev preview |
| **Wave 1** | `impl-packaging` | `packaging/**`, `scripts/install-*.sh` | None | `systemd-analyze verify`, `udevadm verify` (`99-pico-vr.rules` for all 30 VID/PIDs), `.desktop` validation |
| **Wave 2** | `impl-protocol` | `libs/protocol/**`, `tests/protocol/**` | `openpico_base`, `openpico_common`, `openpico_proto` | `RpcEndpoint`, Avahi/UDP `61537`/Manual, `"hmd_"<"xre_"`, HMD-only `0x65`, `ClockSync`, bare Switch, `0x20C9` EventStream, `"PUPB"` tests green |
| **Wave 2** | `impl-media-video` | `libs/media/include/openpico/media/video/**`, `libs/media/src/video/**`, `tests/media/video/**` | `openpico_base`, `openpico_common`, `openpico_protocol` | Golden 60B/TLV packetizers, closed-RAP/AV1 32-OBU, AADT `MeshUtils`, 52-key ABR, live NVENC/VA-API/Vulkan/SW encode tests green |
| **Wave 2** | `impl-media-audio` | `libs/media/include/openpico/media/audio/**`, `libs/media/src/audio/**`, `tests/media/audio/**` | `openpico_base`, `openpico_common`, `openpico_protocol` | 0-B PCM wire, `AudioJitterBufferSimple` (`[40..150] ms`), Hann/50Hz HPF PLC, live PipeWire virtual sink/source + crash-restore tests green |
| **Wave 2** | `impl-client-capture` | `libs/client_sdk/**`, `libs/capture/**`, `tests/capture/**` | `openpico_base`, `openpico_common`, `openpico_protocol`, `openpico_media` | 44 C ABI layout/export tests, Portal/X11/Synth capture, VDisplay & `NormalizeDisplays`, `libei`/`uinput` + full keymaps, NVML/DRM probe green |
| **Wave 3** | `impl-server-cli` | `daemons/server/**`, `apps/cli/**`, `tests/e2e/**` | All `libs/*` | `openpico-server` + `openpico-cli` + full `MockPICOHeadset` loopback E2E test passing under ASan+UBSan |
| **Wave 3** | `impl-desktop-shell` | `apps/desktop_shell/**`, `tests/shell/**` | `openpico_capture_core`, `openpico_common`, `ui/dist` | Native GTK3 + WebKitGTK-4.1 + AppIndicator3 shell boots `openpico://app/`, passes all 111 `window.apis` contract tests, connects to `openpico-server` |

### Open Questions & Phase-5 Tracking
- [ ] **OQ-01 (`impl-media-video`, Phase 4):** Confirm on `devbox` whether NVIDIA `595.112.07` DMA-BUF import into NVENC prefers CUDA Vulkan external memory interop (`VK_KHR_external_memory_fd` -> `cuImportExternalMemory` -> `NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR`) vs Vulkan Video encode directly (`VK_KHR_video_encode_h264/h265`) for lowest capture-to-bitstream latency.
- [ ] **OQ-02 (`impl-client-capture`, Phase 5):** Validate `xdg-desktop-portal` `ScreenCast` `VIRTUAL` monitor creation behavior across GNOME 48+ (Mutter), KDE Plasma 6 (KWin), and Hyprland (`xdg-desktop-portal-hyprland`) vs kernel `VKMS` fallback.
- [ ] **OQ-03 (Phase 5 Hardware Lab):** Confirm on a physical PICO 4 Ultra / Space Pro whether Linux `usbfs` bulk endpoint transfer throughput benefits from submitting 2–4 queued async bulk IN URBs (`4 × wMaxPacketSize` each) vs upstream's single active URB (`KB-03` §5.2).
