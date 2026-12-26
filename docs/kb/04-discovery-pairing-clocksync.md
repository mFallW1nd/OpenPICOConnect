# KB-04: Discovery, Pairing, Peer Sessions & Clock Synchronization (`ps_service`)

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_PROTO`)
- **Source Work-Package:** `WP-3` (Author: `re-discovery` · Independent Verifier: `re-verifier-core` — **PASS**, 100% cross-verified against WP-1, WP-2, WP-4, WP-5)
- **Verified Binaries (`v20.6.7.8` arm64 slices):** `ps_server` (`v2.5.6.7`, commit `73a020a1`), `libps_base.svc.dylib`

---

## 1. LAN & USB Discovery Architecture (`ServiceDetectorImpl`) (`VERIFIED_BINARY`)

`ServiceDetectorImpl` (`detector.cpp`) runs inbound TCP3 (ephemeral `0.0.0.0:0`, exported via `ps_service::GetMajorServicePort @0x10017cd28`) and USB2 bulk servers (`30`-entry VID/PID allowlist at `0x1003f0820`, see [KB-03](03-transport-and-usb-aoa.md) §5.1) alongside **3 active discovery backends** (`StartServiceDiscovery @0x10017a48c`):

### 1.1 mDNS / Bonjour (`DnssdServiceMac`, Method `4` `"mdns"`)
- **Browse-Only:** macOS `ps_server` imports `DNSServiceBrowse` / `DNSServiceResolve` only — `DNSServiceRegister` is **never** imported or called. The PICO HMD advertises `_picoxrss2._tcp`; `ps_server` discovers it.
- **Exact Parameters (`0x1001827fc`, `0x10018320c`, `0x100184b58`):**
  - `regtype = "_picoxrss2._tcp"`, `flags = 0x4000` (`kDNSServiceFlagsShareConnection`), `interfaceIndex = 0`, `domain = NULL`, GCD queue `"dnssd"`.
  - Self-filter drops `serviceName == local_service_id_`.
  - Extracts `remote_id` as substring before first `.` (e.g., `"hmd_XXXXXXXX"`).
  - **TXT records are completely ignored** (`txtLen`/`txtRecord` unused).
  - Resolves `hosttarget` via `gethostbyname` + `inet_ntoa` (**IPv4 only**); port via `ntohs(srv_port)`.

### 1.2 UDP Broadcast (`BroadcastServer`, Method `3` `"broadcast"`)
- **Port & Transport:** UDP2 (`TransportSessionFactory::CreateSession(1)`) on **`0.0.0.0:61537` (`0xf061`)** with `SO_BROADCAST = 1` (`255.255.255.255:61537`). *(Switch cases for ports `61375` and `61735` exist in code but are inactive on macOS.)*
- **Wire Framing (`0x10016d3a4`, `0x10016c488`):** **Raw serialized `ps_service.BroadcastMessage` protobuf** — **0 header bytes, no magic, no length prefix**:
  ```protobuf
  message BroadcastMessage {
    string password = 1; // Must equal "PicoStreamingServiceDiscoveryBroadcast000" (41 B @ 0x1003efdc0)
    string id       = 2; // Sender service_id ("xre_<8>" or "hmd_<8>")
    uint32 port     = 3; // Sender TCP3 server port (GetMajorServicePort())
  }
  ```
- **Cadence & Filtering:** Broadcasts every **`500 ms`** (`0x1f4`); expires silent peers at **`>= 1501 ms`** (`> 1500 ms`). Drops any packet failing proto parse, password check, `port != 0`, or **3-char prefix role filter** (`msg.id.substr(0, 3) != local_id_.substr(0, 3)` — ignores own loopback and other `"xre"` hosts).

### 1.3 Manual IP Server (`ManualServer`, Method `5` `"manual"`)
- Boost.Asio IPv4 TCP acceptor on `0.0.0.0:0` (`listen(128)`, port exported via `ps_service::GetManualDetectPort @0x10016e780` and pushed to UI via `ManualDetectInfoEvent`).
- Reads a single ASCII line terminated by `\n` within **`1,000 ms`**: **`"<service_id> <tcp_port>\n"`**, pairs with accepted socket's IPv4 address, and drains into `ServiceDetectorImpl`.

### 1.4 Outbound TCP3 Connection Tie-Breaker (`CheckInTcpClient @0x10017bd18`)
- Compares peer IDs lexicographically:
  - **If `remote_id < local_id`:** Actively initiates outbound TCP3 (`DetectorSessionTcpClient`) to `(remote_ip, remote_port)`; retries after **`500 ms`** (`TcpClientLeave @0x100178edc`) if disconnected while still discovered.
  - **If `remote_id >= local_id`:** Waits passively (`reason=id_order`).
- **Practical Result (`PIT-WIRE-07`):** Because HMDs use `"hmd_<8>"` and PC/Linux hosts use **`"xre_<8>"`**, `"hmd_..." < "xre_..."` is **always true** — the **PC host ALWAYS initiates the outbound Wi-Fi TCP3 connection to the HMD**!

---

## 2. Peer Session Handshake, Liveness & Identity (`VERIFIED_BINARY`)

### 2.1 `PeerServiceConnection` States & First-Packet Guard
- **States (`this+0x160`):** `0 = kIdle`, `1 = kStarted`, `2 = kConnecting`, `3 = kConnected`, `4 = kStopped`.
- **TCP First-Packet Guard (`CheckFirstReceiveData @0x1000372a8`):** On `kConnectionTcp`, first frame MUST be on **channel `0`**, `ps_rpc::Request` (`byte0 >> 4 == 3`; stale `Response == 4` ignored), with `cmd_id ∈ {101, 1001, 3001, 3002}` — any other frame disconnects immediately.

### 2.2 Asymmetric KeepAlive & HMD-Only Handshake Initiation (`0x10003d128`, `0x10003e0d8`)
1. On `Start()` (`kStarted`), both sides start `KeepAliveLoop` (every **`1,000 ms`**, `cmd_id = 3001 / 0xBB9`, RPC timeout **`5,000 ms`**, `service_version = "2.5.6.7"`).
2. Version detection on incoming `KeepAliveReq`: non-empty `service_version` -> **v2** (`cmd_id = 101 / 0x65`); empty `service_version` -> **v1 compat** (`cmd_id = 1001 / 0x3E9`).
3. **CRITICAL INITIATOR GATE (`SendConnectRequest @0x10003e0d8`):** Checks `if (local_service_info_.service_type != 0) return;`!
   - **`service_type == 0` (`kStreamingServiceMR` = HMD)** is the **sole initiator** of `ConnectToPeerService` (`0x65`, `100 ms` timeout, 6-char `connection_id`, 24-char `telemetry_trace_id`).
   - **`service_type == 1` (`kStreamingServiceMRExternal` = PC/Linux host)** MUST wait passively in `kStarted` sending `KeepAliveReq`, and reply with `ConnectPeerServiceResp` when the HMD sends `ConnectPeerServiceReq`!
4. **Liveness in `kConnected`:** Individual KeepAlive timeouts are ignored once connected (RTT logged if `> 150 ms`, 16-sample ring); instead, `TransportActivityWatchdogLoop` (`0x100033bc0`, every `1,000 ms`) disconnects with **`kTransportInactiveTimeout` (`0x10000442`)** if zero RX bytes arrive for **`>= 5,000 ms`**. Mismatched `service_id` or v2 `connection_id` in KeepAlive immediately terminates the connection.

### 2.3 Host Identity Fields (`_main @0x100022564`)
- `ServiceInfo`: `service_type = 1`, `service_id = "xre_" + RandomString(8, 1)`, `service_version = "2.5.6.7"`, `service_name = hostname`.
- `DeviceInfo`: `device_id = host UUID` (Linux: `/etc/machine-id` or persisted UUID), `device_name = hostname`, `device_os_type = "macOS"` (Linux: `"Linux"` or `"macOS"` if HMD checks OS string — mark `NEEDS_HARDWARE_TEST`), `device_version = "n/a"`.
- `PICO_REGION` env var (`"CN"` / `"OVERSEA"` / `"TTP"`, fallback `"UNKNOWN"`): controls remote config & Slardar endpoints only (not carried in `DeviceInfo`).

---

## 3. Pairing, Verification, Wireless Confirmation & USB Recovery (`VERIFIED_BINARY`)

### 3.1 Token Verification & USB Bypass (`ProcessPeerApplyConnectPermissionRequest @0x1000bbdd8`)
- There is **no separate PIN-code RPC** in `ps_server`. Access control uses `ApplyConnectPermissionRequest { device_info, connection_type, token }` over the `"PICOConnect"` Switch channel:
  1. If local Connect UI is not initialized -> `kConnectClientNotInited` (`0x100003fc`).
  2. **USB Verification Bypass:** If **`connection_type == 3 (kConnectionUsb)`** OR `config["connect"]["verification"] != true` -> returns **`kOk` immediately without checking `token`**!
  3. **Wi-Fi Token Check:** If `connection_type != 3 && config["connect"]["verification"] == true`, requires byte-for-byte `req.token == config["connect"]["token"]`, else returns **`kAccessDenied` (`0x10000428`)**.
  4. On `kOk`: returns `ApplyConnectPermissionResponse { result=kOk, device_info, connection_type, state_type, app_info, config_json_string }`.
- Changing `connect.verification` or active `connect.token` broadcasts `ResetConnectPermissionEvent` to all prepared v2 peers.

### 3.2 Wireless Confirmation Flow & Asymmetric USB Disconnect
- **Interactive Confirm:** HMD sends `ConnectToExternalDeviceRequest` -> `ps_server` sets `state = kConnecting (2)`, attaches detector local/peer IPs, broadcasts `UpdateDeviceStateEvent(2)`, forwards to UI. UI prompts if `config["connect"]["confirmWirelessConnect"] == true` and replies `ConnectToExternalDeviceResponse`. HMD can abort via `CancelWifiConnectConfirmRequest` (reverts to `kIdle (1)`).
- **Wired vs Wi-Fi Priority:** USB and TCP connections coexist; `ps_server` advertises `connect.autoConnect` & state, and the **HMD** chooses which transport initiates `ConnectToExternalDeviceRequest`.
- **Asymmetric User Disconnect (`ProcessClientDisconnectFromPeerDeviceRequest @0x100092474`):**
  - **USB (`connection_type == 3`):** **Keeps the USB `PeerServiceConnection` alive** (`"[disconnect-diag] keep USB transport alive after user actively disconnect"`) so the user can reconnect without replugging!
  - **Wi-Fi/TCP (`connection_type != 3`):** Tears down the transport via `PeerServiceConnection::StopByLocalUser()`.
- **5,000 ms Seamless USB Grace Recovery (`PeerServiceManager::ArmDisconnectTimer @0x100121ed8`):**
  - Triggered iff ALL 5 hold: active connection, reason == `kUsbSessionOffline (0x1000046c)`, `IsConnected()`, `IsConnectionStreaming()`, and last KeepAlive `<= 2,000 ms` ago.
  - Cumulative **`5,000 ms`** budget per `device_id` (reset after `5,000 ms` post-recovery stability). If USB reconnects within budget, restores `connection_id` & `UsbFaultTelemetry` and rebinds all video/audio/event/ABR channels seamlessly via `StreamingSessionExternal::UpdatePeerConnection` (`0x10014add8`) without restarting encoders!

---

## 4. Clock Synchronization (`ClockSynchronization*`) (`VERIFIED_BINARY`)

- **Wire Protocol:** Channel `0`, `cmd_id = 3002 (0xBBA)`, `ClockSyncReq { sequence (starts at 1), t1_us }` / `ClockSyncResp { sequence, t1_us, t2_us, t3_us }`.
- **Clock Source (`PIT-WIRE-08`):** `ps_base::TimeUtil::TimestampUs()` = **`std::chrono::steady_clock` monotonic microseconds (`CLOCK_MONOTONIC`)** — **NOT** Unix wall-clock epoch!
- **Roles & Cadence:** PC host (`Role = 0`, `ClockSynchronizationDevice`) initiates **`100 ms`** after `kConnected`, then every **`1,000 ms`** (`500 ms` RPC timeout); HMD (`Role = 1`) responds passively capturing `t2_us` on entry and `t3_us` before send.
- **Exact Math (`HandleResponse @0x1000567fc`):**
  - `rtt_us = (t4 - t1) - (t3 - t2)` (discard if `< 0`)
  - `offset_us = trunc_div2((t2 - t1) + (t3 - t4))` (signed truncating division by 2)
  - Stored in a 32-slot ring (`seq % 32`); **`ToRemoteTimeUs(local_us)` returns `local_us + latest_sample_.offset_us`** (raw latest sample — no EWMA or drift slope).

---

## 5. Daemon Lifecycle, RemoteConfig, Telemetry & Linux Mapping (`VERIFIED_BINARY`)

- **Lazy Discovery Lifecycle (`StreamingServiceExternal`):** `Start()` binds `/tmp/pico_connect_pipe` only — **`PeerServiceManager` (TCP3/USB2/mDNS/Broadcast/Manual) starts lazily on the FIRST local client connect and stops when the LAST local client disconnects!**
- **macOS-Only Control Helpers (Omit on Linux):** `/tmp/ps_server_control_swan` (`check_permission`/`request_permission microphone`), `BootRestoreForMac` (replaced by PipeWire 3-layer crash safety in [KB-07](07-audio-pipeline-and-pipewire.md)), `raise(SIGKILL)` on exit, and `SteamVrHelpers` stubs (`result_code = -1`).
- **`RemoteConfigManager` (`0x10005ccbc`):** Caches `$HOME/Library/Application Support/PICO Connect TMP/remote_config/remote_config.json` (atomic `.tmp` rename). Regional URLs: CN `https://pico-setting-cn.picovr.com/service/settings/v3/?aid=329406`, TTP `https://setting-api-us.picoxr.us/service/settings/v3/?aid=935152`, Global `https://setting-global-api.picovr.com/service/settings/v3/?aid=935152` (`publish_version` regex `^\d+\.\d+\.\d+\.\d+$` else `"0.0.0.0"`, `5 s` cooldown, `10 s` timeout, 3 retries @ `2 s`). Optional/local-defaulted in clean-room Linux builds.
- **`UsbFaultTelemetry` (`0x10004d6bc`):** 25-key JSON (`schema_version=1`, 24-char `trace_id`/`fault_id`, `10 s` dedupe, layers `0..5`, phases `0..3`) emitted via `UsbFaultEvent`.
- **Linux Clean-Room Checklist:**
  1. Browse `_picoxrss2._tcp.local.` via Avahi D-Bus / mDNS querier (IPv4, ignore TXT), bind UDP `61537` (`SO_BROADCAST`, physical LAN NICs only per `PIT-NET-01`), and bind `ManualServer` TCP `0.0.0.0:0`.
  2. Always format host `service_id` as `"xre_<8-alnum>"` so `"hmd_" < "xre_"` triggers outbound TCP3 identically to macOS, and remain passive for `ConnectToPeerService` (`0x65`).
  3. Use `CLOCK_MONOTONIC` microseconds for `ClockSync` (`cmd_id = 3002`).
