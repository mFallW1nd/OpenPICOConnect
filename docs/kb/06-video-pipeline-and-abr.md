# KB-06: Video Media Pipeline, Packetization, Frame Extensions & ABR (`ps_engine`)

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_PROTO`, `VERIFIED_ENV`)
- **Source Work-Package:** `WP-5` (Author: `re-video` · Independent Verifier: `re-verifier-core` — **PASS**)
- **Verified Binaries (`v20.6.7.8` arm64 slices):** `ps_server`, `libps_common.svc.dylib`, `libps_base.svc.dylib`

---

## 1. MediaSession Binding, QoS & Feedback Channels (`VERIFIED_BINARY`)

- **Channel Multiplexing (`PeerServiceConnection::ApplyForChannel @0x10003f8ec`):** 1-based `uint8_t` channels (`0` reserved for RPC, `0xFF` invalid). Every outbound video `DataBuffer` carries a 10-byte internal `TransportMediaMetadata` (`media_type = 2`, `frame_index`, `has_frame_info = 1`, `is_closed_rap = IsClosedRandomAccessPoint(...)`).
- **Transport Capabilities & ABR Gate:**
  - **TCP3 (`ConnectionInfo::type == 2`):** Sets DSCP **AF41 (`0x88`)** (`TcpQosFlow::Impl::Apply @libps_base+0x9f39c`), supports `DropQueuedMedia` (skips active in-flight front write; drops only `media_type == 2 && has_frame_info && !is_closed_rap`, preserving audio/RPC/IDR), and is the **ONLY transport where ABR activates**.
  - **USB2 (`type == 3`) & UDP2:** ABR is forced OFF.
- **No Standard RTP/RTCP:** `PackageType::kRtp (1)` is unsupported (`nullptr`). Feedback uses:
  1. **In-band 2-B Keyframe Request (`0xBD 0x01`)** in reverse direction on the same video channel.
  2. **KeepAlive RPC RTT** (`ch = 0`, `cmd_id = 0xBB9`).
  3. **Out-of-band `"PUPB"` UDP Probe** (ephemeral UDP socket negotiated via `SessionParam.udp_probe_param`).
  4. **Client QoS Sample (`DynamicCommandEvent "streaming_qos_sample"`)** & server `SendAutoRatePanelState`.

---

## 2. Video Packetizers & Bitstream Invariants (`VERIFIED_BINARY`)

> [!IMPORTANT]
> **Zero Application-Layer MTU Fragmentation:** Every `SendEncodedImage` serializes **one complete encoded frame** (header + extensions + entire compressed frame) into a single `DataBuffer`. Stream framing lives strictly below `ps_engine` (`libps_base`).
> **Mixed Endianness Across ALL Video Headers & Extensions (`PIT-WIRE-03`):** All integer fields (`u16`/`u32`/`i64`/`u64`) are **BIG-ENDIAN**, whereas all `float` fields are raw **IEEE-754 LITTLE-ENDIAN**!

### 2.1 Reverse Control Packet (`PicoDynamicControlPacket`, `0x1001c9054`)
- **2 bytes:** `[0xBD][0x01]` (`0xBD` magic, `0x01` = Request Keyframe / IDR). Shared by `Raw`, `Dynamic`, and `Extension`.

### 2.2 `PackageType` Wire Formats

1. **`Raw` (`PackageType = 2`):** `[be32 frame_index][bitstream...]`
2. **`Dynamic` (`PackageType = 3`, `PicoDynamicPacket` 60-B fixed header, `0x1001c8e98`):**
   - `+0x00 be32 frame_index`
   - `+0x04..+0x1F` `float[7]` LE: `pose.orientation.{x,y,z,w}`, `pose.position.{x,y,z}` (from `LayerInfo`, else `0.0f`)
   - `+0x20..+0x27` `float[2]` LE: `gaze_point_2d.{x,y}` (from `GazePoint2D`, else `0.0f`)
   - `+0x28 be64 pose_generated_tm_ns` (ns; written iff both `TimeStatics` & `CodecInfo` exist)
   - `+0x30 be32 pre_encode_ms` (`codec.start_ms - capture_start_ns / 1_000_000`)
   - `+0x34 be32 encode_duration_ms` (`codec.finish_ms - codec.start_ms`)
   - **`+0x38 be32 gpu_render_time` (VERIFIED UPSTREAM UNIT QUIRK):** `VideoSenderDynamic` (`0x1001b04a0`) writes raw `(uint32_t)gpu_render_time_ns` **without dividing by `1,000,000`**, whereas `VideoReceiverDynamic` (`0x1001c78fc`) interprets `+0x38` as **milliseconds** (`* 1_000_000`)!
   - `+0x3C` raw bitstream (receiver rejects total size `<= 60`).
3. **`Extension` (`PackageType = 4`, `PICODynamicExtensionPacket`, `0x1001dfa88`):**
   ```text
   [be32 frame_index][u8 extension_count][ExtensionTLV * count][raw bitstream...]
   where ExtensionTLV = [be16 extension_type][be32 payload_len][payload_bytes...]
   ```
   - Receiver (`0x1001b4f84`) computes latency stats when `TimeStatics` (`2`) + `CodecInfo` (`3`) exist, then **strips `CodecInfo` (`3`)** before forwarding to decoder.

### 2.3 Serialized Frame Extension TLV Payloads (`0x1001df8fc`, `0x1001dd644..0x1001df084`)

Only 7 of the 10 `VideoFrameExtensionType` IDs serialize onto the wire (types `4=View`, `5=DisplayInfo`, `10=ExternalOffscreenFrameMetadata` are skipped without incrementing `extension_count`):

| Type | Name | Bytes | Binary Payload (Integers **BE**, Floats **IEEE-754 LE**) |
|---:|---|---:|---|
| `1` | `LayerInfo` | `28` | `float[4] orientation.{x,y,z,w}` + `float[3] position.{x,y,z}` (all LE) |
| `2` | `TimeStatics` | `24` | `be64 pose_generated_tm_ns`, `be64 capture_start_tm_ns`, `be64 gpu_render_time_ns` |
| `3` | `CodecInfo` | `16` | `be64 start_timestamp_ms`, `be64 finish_timestamp_ms` |
| `6` | `AlphaBlend` | `17` | `be64 environment_blend_mode`, `be64 composition_layer_flags`, `u8 use_alpha_blend_fb_extension` |
| `7` | `PassthroughLayers` | `4 + 8N` | `be32 layer_count (N)`, `be64 layer_id[N]` |
| `8` | `Depth` | `20 + L` | `float[4] LE (near_z, far_z, minz, maxz)`, `be32 rawdata_len (L)`, `u8 rawdata[L]` |
| `9` | `GazePoint2D` | `8` | `float[2] LE (x, y)` |

### 2.4 Bitstream Framing, Strict Closed-RAP & `Av1Parser` (`VERIFIED_BINARY`)
- **H.264 (`1`) & H.265 (`2`):** **4-byte Annex-B `00 00 00 01` start codes** (never AVCC/HVCC length prefixes) with **inline parameter sets prepended to every keyframe** (`SPS+PPS+IDR` for H.264; `VPS+SPS+PPS+IDR` for H.265).
- **AV1 (`3`):** Low-overhead OBU stream (`obu_has_size_field = 1`, LEB128 sizes). `Av1Parser` (`0x1001d6a98..0x1001d71ec`) scans at most **32 OBUs** per frame.
- **`IsClosedRandomAccessPoint` (`0x1001a5308`):** Controls both ABR IDR gate release and `DropQueuedMedia` protection:
  - **H.264:** Must contain `SPS (7)` + `PPS (8)` + `IDR (5)`.
  - **H.265:** Must contain `VPS (32)` + `SPS (33)` + `PPS (34)` + `IDR_W_RADL (19)` or `IDR_N_LP (20)` — **CRA (`21`) does NOT qualify!**
  - **AV1:** Must contain `OBU_SEQUENCE_HEADER (1)` **AND** strict `KEY_FRAME` (`obu_type ∈ {3,6,7}`, first header byte `<= 0x1F`, i.e., `show_existing_frame == 0 && frame_type == 0`).
- **Bitstream Inspection:** `ParseH265SpsInfo` (`0x10019e8e0`) detects Main10 (`general_profile_idc == 2` + 10-bit luma/chroma); `ParseVideoFullRange` (`0x100199a50`) reads H.264/HEVC VUI `video_full_range_flag` and AV1 `color_config.color_range` (`1` full, `0` limited, `-1` unknown).

---

## 3. Capture Ingress, AADT Foveated Warp & Encoder Config (`VERIFIED_BINARY`)

- **Ingress Routing (`SubmitVideoFrames @0x100148f28`):**
  - Desktop (`content_type = 1`): routes via `VideoFrameExtensionDisplayInfo` (oneof `103`/`0x67`) to `video_sources_[display_id]`; aligns width/height to **`64` px** (`AlignValue = ceilf(v/64)*64`); `use_aadt_compression = false`. If `SetLocalParam` fails (e.g., HEVC/AV1 init failure), automatically falls back all desktop streams to **H.264 (`1`)**.
  - SteamVR (`content_type = 2`): routes via `VideoFrameExtensionLayerInfo::layer_frame_type` (oneof `102`/`0x66`, field 3): `0 -> "left_eye"`, `1 -> "right_eye"`.
- **`VideoSourceMac` & `MeshUtils` AADT Warp:** Skips incoming frames if `pending >= 2`; uses `32BGRA` pool (min 3 buffers); CPU `vImageScale_ARGB8888` when AADT off, or Metal `VideoProcessMacOS` (`MTLPixelFormatBGRA8Unorm`, viewport `floor(w*2/3) × floor(h*2/3)`, `FragmentShaderArguments { bright, saturation, contrast, gamma }`) with `32 × 32` `MeshUtils` grid (`border_cut` trims 1 column, scale `0.85f`):
  - Curve 1: `2t^2` (`t < 0.25`), `1.5(t - 0.25) + 0.125` (`0.25 <= t <= 0.75`), `1 - 2(1 - t)^2` (`t > 0.75`).
  - Curve 2 (`k*t^2` / `m(t-a)+c` / `1-k(1-t)^2`) presets `(a, b, k, m, c)` (`0x1003f2f70..0x1003f2fd8`): `(0.375, 0.625, 16/9, 2.0, 0.25)`, `(0.325, 0.675, 1.7213556, 20/11, 2/11)`, `(0.300, 0.700, 1.8518518, 5/3, 1/6)`.
- **`VideoStreamEncoder` (`0x1001a2000`):** Sets `min_bitrate = 0.95x`, `max_bitrate = 1.20x` target; runs a **3-state ABR IDR gate** (`0=NORMAL`, `1=AWAITING_IDR`, `2=IDR_IN_FLIGHT` dropping frames up to **500 ms** retry until closed RAP confirmed); throttles external keyframe requests to **1,000 ms**; rebuilds failed encoders with `1,000 ms` backoff.
- **`VideoToolboxEncoder` (`0x1001eb920`):** `'avc1'`/`'hvc1'` (AV1 unsupported on macOS), timescale `60000`, `RealTime = true`, **`AllowFrameReordering = false` (0 B-frames)**, **`AllowOpenGOP = false` (closed GOP)**, `AverageBitRate = target_bps`, `DataRateLimits = [max_kbps * 125 B, 1 s]`, Colorimetry `P3_D65 (12)` / `sRGB (13)` / `BT.709 (1)`, max **2 frames in flight**, hot-reconfigures bitrate via `UpdateBitrate` without session teardown.

---

## 4. ABR State Machine, `"PUPB"` UDP Probe & Stats (`VERIFIED_BINARY`)

### 4.1 Core ABR Formulas & Thresholds (`AbrController @0x1001a8bf4`, 52 `AbrConfig` keys `@0x1003ef950`)
- **Tick Period:** `abrSampleMs = 50 ms` (`TCP_INFO` polled every `20 ms`).
- **Floor Bitrate:** `base = clamp(round(ceiling * 10%), 15000, 30000)` kbps; multiplied by `150%` when `ceiling >= 150000` kbps; capped at `ceiling`.
- **Hard Queue Byte Limit (`HardLimitBytes @0x1001aa0d4`):** `(target_kbps * 50 ms) / 8` bytes. `TryEnqueueMedia` drops non-RAP video frames when `queued >= hard_limit_bytes` and requests IDR. Stale queue purge triggers when `oldest_age >= 50 ms` (cooldown `250 ms`).
- **Skip-Encode Hysteresis:** Enables at `sojourn >= 50 ms`, clears at `< 20 ms` (immediately requesting IDR).
- **Congestion Triggers & Backoffs (States: `0=NORMAL`, `2=HOLD`, `3=RECOVERING`):**
  - Hard queue (`sojourn >= 50 ms`): `target * 35%` (cooldown `600 ms`).
  - Soft queue (`>= 20 ms`, healthy `<= 5 ms`) or Keepalive RTT (`>= max(10, round(base*150%), base+5)` ms) or QoS (`final_rx < target`, healthy `> 115%`, grace `1000 ms`, stale `25000 ms`): `target * 60%` (merge `250 ms`).
  - UDP probe (stale `1000 ms`): `loss >= 8%` (healthy `<= 2%`) OR `3` consecutive ticks with `rtt >= trigger && jitter >= 12 ms` (healthy `<= 8 ms`) -> `target * 85%` (cooldown `1000 ms`).
  - `TCP_INFO` (stale `200 ms`, 40-B `TcpInfoSnapshot` matching [KB-03](03-transport-and-usb-aoa.md)): `timeout_delta > 0`, OR `retrans_delta >= 2920 B && retrans_ratio >= 1%`, OR `rtt >= trigger && flight >= 90% * min(cwnd, snd_wnd)` -> `60%` initial / `80%` repeat within `2000 ms`.
- **Recovery (`HOLD -> RECOVERING`):** Requires `>= 2000 ms` hold + `>= 1000 ms` continuous healthy. Steps up every `1000 ms` by `max(10000 kbps, round(target * 50%))` capped by gap tiers (`50M->5M`, `20M->2M`, `5M->1M` kbps), validating each step for `1000 ms`. Probe failure drops at most `5000 kbps` and exponentially doubles hold (`2000 ms << fail_count`, max `12000 ms`).
- **Multi-Stream Share & Kill Switch:** Allocates proportional integer shares across streams (`stream.max_bps = min(ref, target * 1.4) * 1000`); permanently disables ABR after `5` consecutive `UpdateBitrate` failures.

### 4.2 40-Byte Big-Endian `"PUPB"` UDP Probe (`UdpProbeSession @0x1000594d4`)
- Header (all multi-byte fields **BE**): `+0x00 "PUPB"`, `+0x04 u8 ver=1`, `+0x05 u8 type (1=PROBE, 2=ACK)`, `+0x06 u8 flags (0=light 64B / ACK 40B, 1=burst 1200B)`, `+0x07 u8 0`, `+0x08 be64 session_nonce`, `+0x10 be32 seq (starts at 1)`, `+0x14 be64 send_ts_ms`, `+0x1C be64 rx_total_bytes`, `+0x24 be32 rx_total_packets`, `+0x28` zero padding (`24 B` light / `1160 B` burst / `0 B` ACK).
- Light probes every `100 ms` (lost after `500 ms`); burst probes ONLY in `RECOVERING` (`200 ms` burst / `1000 ms`, `clamp(target/20, 250, 5000)` kbps); RFC 3550 `1/16` EWMA jitter; 64-packet circular loss window.

### 4.3 Stats & Auto-Rate Panel State
- `VideoStreamStatsCalculator`: 1000 ms window, bitrate `scale = 7.8125f` (`8000 / 1024` -> Kibps, single-frame clamp `1 MiB`), FPS `scale = 1000.0f`, 5 latency means.
- `SendAutoRatePanelState` (`0x100159428`): emits `ChangeConfigEvent` JSON `{"autoRatePanel":{"active":bool,"targetKbps":int,"qosRatio":float}}`.

---

## 5. Linux Multi-Vendor Encoder & `TCP_INFO` Mapping (`VERIFIED_ENV`)

| Parameter | NVENC (`nv-codec-headers` + `dlopen`) | VA-API (`libva-drm`) | Vulkan Video (`VK_KHR_video_encode_*`) | FFmpeg SW (`libx264`/`265`/`svtav1`) |
|---|---|---|---|---|
| **Low-Latency** | `ULTRA_LOW_LATENCY`, `enableLookahead=0`, `zeroReorderDelay=1` | `VA_RC_CBR`/`VBR`, `low_power=1` | `ULTRA_LOW_LATENCY_KHR` | `-preset ultrafast -tune zerolatency` |
| **0 B-Frames / Closed IDR** | `frameIntervalP=1`, `disableCRA=1`, `repeatSPSPPS=1` | `ip_period=1`, `intra_idr_period=gop`, packed VPS/SPS/PPS | `consecutiveBFrameCount=0`, `IDR_W_RADL (19)`, prepend param sets | `-bf 0`, `open-gop=0:repeat-headers=1` |
| **Hot Bitrate Reconfig** | `nvEncReconfigureEncoder(forceIDR=0)` | Submit new `VAEncMiscParameterRateControl` + HRD | `vkCmdControlVideoCodingKHR` rate control | `x264_encoder_reconfig` / `avctx` |
| **Force IDR (`0xBD 0x01`)** | `FORCEIDR \| OUTPUT_SPSPPS` | `VA_PICTURE_*_IDR` + packed headers | `STD_VIDEO_*_PICTURE_TYPE_IDR` | `AV_PICTURE_TYPE_I` |
| **Pixel Format (8b / 10b)** | NV12 / `YUV420_10BIT` (P010) | NV12 / `VA_FOURCC_P010` | NV12 / `G10X6_B10X6R10X6_2PLANE_420` | `yuv420p` / `yuv420p10le` |

- **Linux `TCP_INFO` Advantage:** Unlike macOS's stubbed `PollTcpInfo`, Linux natively populates the full 40-B `TcpInfoSnapshot` via `getsockopt(IPPROTO_TCP, TCP_INFO)` (`tcpi_rtt`, `tcpi_unacked * tcpi_snd_mss`, `tcpi_bytes_sent`, `tcpi_snd_cwnd * tcpi_snd_mss`, `tcpi_snd_wnd`, `tcpi_bytes_retrans`, `tcpi_retransmits`).
- **Capture & AADT GPU Pass:** PipeWire DMA-BUF (`VK_EXT_external_memory_dma_buf`) -> single Vulkan compute/graphics pass for 64-px alignment, color adjust (`bright/sat/contrast/gamma`), optional `32×32` AADT warp, and RGB -> NV12/P010 conversion directly into encoder surfaces (eliminating macOS's CPU `vImageScale` path).
