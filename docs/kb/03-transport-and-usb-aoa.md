# KB-03: Low-Level Transport Layer, Wire Framing, USB2 & Local IPC (`libps_base`)

- **Status:** `VERIFIED` (`VERIFIED_BINARY`)
- **Source Work-Package:** `WP-2` (Author: `zword-scout` · Independent Verifier: `re-verifier-core` — **PASS**)
- **Verified Binaries (`v20.6.7.8` arm64 slices):**
  - `libps_base.svc.dylib` (`1,769,408 B`, 16,266 symbols) & `libps_base.app.dylib` (`1,789,488 B`, 16,266 symbols)
  - Caller USB allowlist verified in `ps_server` (`0x1003f0820`)

---

## 1. `.svc` vs `.app` Diff & Factory Architecture (`VERIFIED_BINARY`)

- **Behavioral Identity Proof:** `zword diff` across all 2,530 matched functions shows **0** added/removed functions and **0** changed functions without a `__FILE__` string diff. The 20,080-byte size difference is solely CI checkout path length (`svc` 147 B vs `app` 184 B). Linux OpenPICOConnect needs only a single shared `ps_base` library.
- **`TransportType` (`0..7`) Support Matrix (`0x40a64`, `0x40ec4`, `0x3ffec`, `0x41a78`):**

| Value | Name | Server | Client | Session Factory |
|---:|---|---|---|---|
| `0` | `"tcp"` | `TransportServerTcp3` | `TransportClientTcp3` | `nullptr` |
| `1` | `"udp"` | `nullptr` | `nullptr` | `TransportSessionUdp2` |
| `2` | `"aoa"` | `nullptr` (`"not supported now."`) | `nullptr` | `nullptr` |
| `3` | `"file_descriptor"` | `nullptr` (Android-only) | `nullptr` | `nullptr` |
| `4` | `"usb"` | `TransportServerUsb2` | `nullptr` | `nullptr` |
| `5` | `"domain"` | `TransportServerDomain` | `TransportClientDomain` | `nullptr` |
| `6` | `"binder"` | `nullptr` (Android-only) | `nullptr` | `nullptr` |
| `7` | `"local_stream"` | `TransportServerLocalStream` | `TransportClientLocalStream` | `nullptr` |

- **Core Struct Note (`TransportSession::Config`, `sizeof = 0xB0`):** `packet_flag (+0x08)` precedes `channel_flag (+0x09)` (`fd_sharing_flag +0x0A`, `broadcast_flag +0x0B`). `TransportMediaMetadata` (`0x0C` B): `{ +0x00 u8 media_type (2=video), +0x04 u32 frame_index, +0x08 u8 droppable, +0x09 u8 is_keyframe }`.

---

## 2. Universal Stream Wire Framing (TCP3, USB2, LocalStream, Domain)

Used identically by `TransportDataSenderRaw` (`0x44184`), `TransportDataReceiverRaw` (`0x43364`, 5 MiB prealloc; USB2/Domain), and `PacketParser` (`0x42300`–`0x42950`, 2 MiB init / `1.5×` grow; TCP3/LocalStream):

```text
Mode 1 (channel=1, packet=1 -> 5 B header, used by TCP3 peer & LocalStream):
+------------+----------------------------------------+------------------------+
| u8 ch_id   | uint32_t payload_len (BIG-ENDIAN)      | payload (N bytes)      |
+------------+----------------------------------------+------------------------+
  ch_id: 0x00 = control RPC, 0x01..0xFD = app channels, 0xFE = TCP3 PRC1 hello, 0xFF = none

Mode 2 (channel=0, packet=1 -> 4 B): [be32 payload_len][payload]          (receiver ch=0xFF)
Mode 3 (channel=1, packet=0 -> 1 B): [u8 ch_id][raw chunk]
Mode 4 (channel=0, packet=0 -> 0 B): [raw pass-through]                   (receiver ch=0xFF)
```

- **Hard Bounds:** `PacketParser::Output` (`0x42414`) requires **`1 <= payload_len <= 0x2000000` (32 MiB)** — `payload_len == 0` or `> 32 MiB` sets fatal parser error state. Sender rejects `payload_len >= 0xFFFFFFFB`.

---

## 3. TCP3 (`Transport{Server,Client,Session}Tcp3`) & `PRC1` Reconnect

- **Cleartext Only:** Zero TLS/SSL/encryption anywhere in `libps_base`. Always enforces `enable_packet = true`.

### 3.1 `PRC1` Transparent Reconnect Hello (`0x5ac28`, `0x6bd58`, `0x70afc`, `0x7dfbc`)

```text
channel_flag == true  (17 B): [0xFE][00 00 00 0C]["PRC1"][uint64_t BE reconnect_token]
channel_flag == false (16 B):       [00 00 00 0C]["PRC1"][uint64_t BE reconnect_token]
```

- **Client:** Generates non-zero 64-bit `reconnect_token` (`mt19937_64` seeded by `random_device() ^ TimestampMs()`) once per client lifetime and prepends it to the **front** of `send_queue_` on **both** initial connect and every transparent reconnect. While `reconnecting_ == 1`, non-control frames are dropped (keeps only `ch == 0` if `channel_flag`, else `len <= 256`); torn partially-sent front frames (`offset != 0`) are discarded on reconnect to preserve wire alignment.
- **Server `MSG_PEEK` Classification (`ClassifyHelloPrefix(buf, len, &out_token, &out_prefix_len) @0x70afc`):**
  1. Arms **3,000 ms** peek deadline; reads up to 17 B with `MSG_PEEK` (retrying every **4 ms** on incomplete prefix).
  2. Auto-detects 17 B (`buf[0] == 0xFE`, matching `FE 00 00 00 0C "PRC1"`) vs 16 B (`00 00 00 0C "PRC1"`).
  3. On match: drains exact 16/17 bytes via `async_read`, looks up `token` in live session map -> calls `RebindSocket(socket)` (reapplies socket options, resets `PacketParser`, resumes RX/TX) or creates a new session registered under `token`.
  4. On non-match or 3,000 ms timeout: leaves peeked bytes untouched and falls back to legacy session (`token = 0`).

### 3.2 Socket Options, QoS, Timers & Linux `errno` Map

- **Buffers & Keepalive:** Acceptor `SO_REUSEADDR=1`, `listen(128)`, `SO_SNDBUF`/`SO_RCVBUF = 1 MiB`. Active sessions default **`2 MiB` send/recv**, `TCP_NODELAY = 1`, `SO_KEEPALIVE = 1` with `idle=2 s / intvl=1 s / cnt=3` (**Linux: `TCP_KEEPIDLE=4`, `TCP_KEEPINTVL=5`, `TCP_KEEPCNT=6`**).
- **DSCP QoS (`TcpQosFlow::Impl::Apply @0x9f39c`):** Sets `IP_TOS` / `IPV6_TCLASS = 0x88` (**DSCP 34 / AF41**).
- **`PollTcpInfo` (`0x591e0`/`0x75770`):** macOS stub zeroes a **40-byte (`0x28`)** `TcpInfoSnapshot` (aligned with [KB-06](06-video-pipeline-and-abr.md) §5.5); on Linux populate via `getsockopt(IPPROTO_TCP, TCP_INFO)`.
- **Timers & Watchdogs:**
  - Client initial connect timeout: **5,000 ms** · Reconnect attempt timeout: **500 ms** · Post-reconnect first-byte confirm: **2,000 ms**
  - Server initial first-byte watchdog: **3,500 ms** (injects non-transient `error_code(123, generic_category())`)
  - Recovery window: **5,000 ms** · Anti-flapping cooldown: **3,000 ms** (`<= 2999 ms` reuses remaining 5 s budget) · Server rebind poll: **50 ms**
- **`IsTransientNetworkError` (`0x5bb14` / `0x7977c`):** Matches `boost::asio::error::eof (2)`, `EPIPE`, `ENETDOWN`, `ENETUNREACH`, `ECONNABORTED`, `ECONNRESET`, `ENOTCONN`, `ETIMEDOUT`, `EHOSTDOWN`, `EHOSTUNREACH`, `ECANCELED` (plus Win32/Winsock codes). **Linux Must Use `<cerrno>` Symbols** — macOS literals (`50,51,53,54,57,60,64,65,89`) differ from Linux (`100,101,103,104,107,110,112,113,125`)! Watchdog `error_code(123)` is intentionally non-transient.
- **ABR Queue Drop (`DropQueuedMedia @0x65cfc`):** Operates on `std::deque<TcpPendingSend>` (`0x28` B entries). Skips index `0` if `async_write` is in flight, then erases every packet with `media_type == 2 && droppable != 0 && is_keyframe == 0` (drops delta video frames, preserves in-flight write, audio/RPC/control, and closed-RAP keyframes).

---

## 4. UDP2 (`TransportSessionUdp2`) (`VERIFIED_BINARY`)

- Pure raw IPv4 `boost::asio::ip::udp::socket` (`0x8c1b0`–`0x8f588`): **0-byte wire header**, no reliability/ACK/FEC/fragmentation/pacing.
- `SO_REUSEADDR = 1`; if `broadcast_flag != 0`, sets `SO_BROADCAST = 1` and overrides outbound destination IPv4 to **`255.255.255.255`** (keeping target port).
- Receive buffer size: **`1,500 B` (`0x5dc`)** per `async_receive_from`; always re-arms receive loop even on transient errors.

---

## 5. USB2 Direct Bulk Transport & AOA Status (`VERIFIED_BINARY`)

> [!IMPORTANT]
> **Critical Discovery — No AOA Switching on macOS:** `TransportServer::Create(TransportType::aoa = 2)` returns `nullptr`, and zero callers invoke `AoaIdentifyInfo::Set_` or `UsbDevice::ControlTransfer`. Wired macOS PICO Connect talks directly to the headset's dedicated streaming USB bulk interface via `TransportServerUsb2` (`TransportType::usb = 4`) using the **exact same 0/1/4/5-byte framing** as TCP3!

### 5.1 Complete 30-Entry USB VID/PID Allowlist (`ps_server:0x1003f0820`)

Supplied by `ps_server` (`ServiceDetectorImpl::StartUsbServer @0x100179bd4`, `kDefaultUsbDeviceDescriptorInfoList`):

| Group | VID | PID(s) | `bInterfaceNumber` | Count | Notes |
|---|---|---|---|---:|---|
| PICO Primary (low) | `0x2d40` | `0x00c0` .. `0x00cb` | `0` | 12 | Contiguous |
| PICO Primary (high) | `0x2d40` | `0x00cd` .. `0x00d8` | `0` | 12 | **`0x00cc` intentionally omitted** |
| PICO Legacy Alt A | `0x2d40` | `0x00b4`, `0x00b5` | `0` | 2 | Interface 0 |
| PICO Legacy Alt B | `0x2d40` | `0x00b6`, `0x00b7` | `1` | 2 | Interface 1 |
| Qualcomm Composite | `0x05c6` | `0x9101`, `0x9102` | `1` | 2 | Interface 1 |

### 5.2 Discovery, Mandatory `iProduct` Filter, Bulk Transfers & Fault Codes
- **Polling (`ScanDevices @0xae680`):** Polls `libusb_get_device_list` every **`300 ms`** (no `libusb_hotplug_register_callback`). Port key = `(bus << 8) | port`.
- **Two-Stage Filter (`CheckInDevice @0xaece4`):**
  1. `(idVendor, idProduct)` matches an entry in the 30-entry allowlist.
  2. Reads ASCII `iProduct` (`libusb_get_string_descriptor_ascii`), lowercases it, and **requires substring `"swan"` OR `"space"`** — otherwise rejects the device!
- **Bulk Endpoints (`FindBulkTransferEndpoint @0xacff0`, `Activate @0xaa208`):** Claims `interface_number`, selects first bulk OUT and first bulk IN (`(bmAttributes & 3) == 2`). Submits 1 persistent async bulk IN transfer of size **`4 × wMaxPacketSize`** (`2,048 B` USB2 / `4,096 B` USB3) with **`1,000 ms` timeout** (`LIBUSB_TRANSFER_TIMED_OUT` is non-fatal and immediately resubmits!). Bulk OUT defaults to timeout `0` (infinite). On teardown, calls `libusb_clear_halt` for stalled endpoints (unless `NO_DEVICE`), releases interface, and closes handle.
- **Fault Codes (`0xd7e8c` / `0xab64c`):** Maps `libusb_transfer_status` -> `ERROR` (`0x461` rx / `0x466` tx), `TIMED_OUT` (`0x462`), `CANCELLED` (`0x465` rx), `STALL` (`0x464`), `NO_DEVICE` (`0x46c`), `OVERFLOW` (`0x463`), explicit stop (`0x46e`); maps `libusb_submit_transfer` `-9..-1` -> `0x464, 0x463, 0x462, 0x456, 0x458, 0x46c, 0x44e, 0x450, 0x460`.
- **Mandatory Linux Porting Requirements (`PIT-USB-01`):** macOS `libps_base` does **not** import `libusb_set_auto_detach_kernel_driver`. Linux OpenPICOConnect **MUST** call `libusb_set_auto_detach_kernel_driver(handle, 1)` before `libusb_claim_interface` and ship `udev` rules (`MODE="0660", TAG+="uaccess"`) for `ATTRS{idVendor}=="2d40"` and `ATTRS{idVendor}=="05c6"`.

---

## 6. Local IPC (`LocalStream` / `Domain`), SHM & Utilities (`VERIFIED_BINARY`)

- **`LocalStream` (`TransportType = 7`, Primary IPC):** Filesystem `AF_UNIX`/`SOCK_STREAM`. Automatically prepends **`"/tmp/"`** on both server (`0x4d5b8`) and client (`0x45218`), calls `unlink()` before `bind()`, sets `SO_SNDBUF`/`SO_RCVBUF = 1 MiB`, `listen(128)`, always uses `enable_packet = true`, and runs a **2,000 ms** first-packet watchdog (`0x5452c`, fatal `error_code(123)`). Active paths: **`/tmp/pico_connect_pipe`** (`LocalEndpoint = "pico_connect_pipe"`) and **`/tmp/ps_server_control_swan`** (direct Boost.Asio acceptor in `ControlServer::Run`).
- **`Domain` (`TransportType = 5`):** Uses verbatim path (no `/tmp/` prefix, no `unlink()`), sends raw chunks in `64 KiB` synchronous pieces, supports `SCM_RIGHTS` on send (`fd_sharing_flag = 1`, note macOS `MSG_NOSIGNAL = 0x80000` / `SOL_SOCKET = 0xFFFF` -> Linux `0x4000` / `1`). **Verified macOS stub:** `ThreadMsgDataRecvProcess` never calls `recvmsg`.
- **`SharedSingleBufferImpl` (`0x92938`):** Boost.Interprocess `managed_shared_memory` (`<name>`, `size + 1024`, mode `0644`, object `"Vector"`) + `named_mutex` (`<name>_mtx`). **Zero callers in macOS PICO Connect**, and contains two verified upstream bugs (`offset > 0` indexes `data[i]`/`buf[i]` instead of `[i - offset]`; `ResetPrivate` erroneously calls `shm_unlink` instead of `sem_unlink` on `_mtx`).
- **Utilities:** `DataBuffer` (`0x20` B, `1.5×` growth), `RateStatistics` (`0x60` B, WebRTC sliding-window estimator), `PatternSearch` (Boyer-Moore-Horspool, unused), and `GetLocalIps()` (`0x2ed2c`, verified macOS stub that leaks `getifaddrs` and always returns `{}` — implement properly on Linux!).
