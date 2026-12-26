# KB-07: Audio Pipeline, Virtual HAL Drivers & Linux PipeWire Architecture

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_PROTO`, `VERIFIED_ENV`)
- **Source Work-Package:** `WP-6` (Author: `re-audio` · Independent Verifier: `re-verifier-core` — **PASS**)
- **Verified Binaries (`v20.6.7.8` arm64 slices):** `PicoVirtualSpeaker`, `PicoVirtualMicrophone`, `ps_server`, `libps_common.svc.dylib`
- **Linux Audio Host Baseline (`VERIFIED_ENV`):** PipeWire `1.6.2` (`libpipewire-0.3-dev`, `libspa-0.2-dev`, `libpulse-dev`, `libsamplerate0-dev` DEV READY; default `48000 Hz`, `quantum=1024`)

---

## 1. Key Findings & End-to-End Architecture (`VERIFIED_BINARY`)

1. **Zero POSIX/Mach Shared Memory in macOS Virtual Audio Drivers:** `PicoVirtualSpeaker.driver` and `PicoVirtualMicrophone.driver` (v3.2 build 4) have **0** `shm_open`/`mmap`/Mach SHM imports. Both are in-process CoreAudio HAL `AudioServerPlugIn` bundles inside `coreaudiod` bridging a user-visible device (`Obj 2`) and a permanently hidden IO bridge (`Obj 4`, `*_IO_UID`) through a **512 KiB in-process lock-free Float32 ring buffer** (`_g_state + 0x80`).
2. **Uncompressed PCM Only, 0-Byte Audio Wire Header:** PICO Connect supports **only** uncompressed linear PCM (`AudioCodecType::kPcm = 1`; no Opus/AAC/compressed codec exists in `ps_server`). Default wire format is **48,000 Hz, 2 ch, 16-bit signed little-endian interleaved (`S16LE`)** (`1,536 kbps`), sent in raw **10.00 ms (`1,920 B` = `480` frames)** chunks with **0 bytes of audio header** on the negotiated `MediaTransport` channel.
3. **Full `"both"` Parity Advantage on Linux:** On macOS, `AudioDeviceApple` hardcodes `PicoVirtualSpeaker_IO_UID` for capture, so `"both"` (`kHMDAndComputer`) cannot capture physical speaker output. On Linux, PipeWire's native sink `.monitor` capture delivers full `"hmd"` / `"pc"` / `"both"` parity cleanly in userspace with zero kernel modules!

```mermaid
flowchart LR
    AppsOut["Host Apps Playback"] --> SpkHAL["Virtual Speaker (48k/2ch)"]
    SpkHAL -->|"10ms 1920B S16LE"| AudSrc["AudioSourceImpl -> AudioSendStream"]
    AudSrc -->|"0-byte hdr raw PCM"| MT["MediaTransport (ch=A_tx)"] --> HMDSpk["HMD Speaker"]

    HMDMic["HMD Mic"] -->|"0-byte hdr raw PCM 1920B/10ms"| MT2["MediaTransport (ch=A_rx)"]
    MT2 --> AudSink["AudioSinkImpl (1000ms holdoff)"]
    AudSink --> JB["AudioJitterBufferSimple (40..150ms + Hann/50Hz HPF PLC)"]
    JB --> MicHAL["Virtual Mic (48k/2ch)"] --> AppsIn["Host Apps Recording"]
```

---

## 2. macOS Virtual Audio HAL Drivers (`VERIFIED_BINARY`)

- **Factory UUIDs:** `PicoVirtualSpeaker` (`920D8E5F-4286-45EC-9523-E971427CBCF0`, `"PICO Virtual Speaker"` / `"PICO 虚拟扬声器"`), `PicoVirtualMicrophone` (`05CD8D24-570D-40DD-AFF9-469CF1CCEC15`, `"PICO Virtual Microphone"` / `"PICO 虚拟麦克风"`).
- **7-Object Topology (`coreaudiod`):**
  - `Obj 1`: PlugIn owning `[2, 4]`.
  - `Obj 2`: User-visible device (`PicoVirtual{Speaker,Microphone}_UID`), owns Stream `3` + Volume `6` (`[-96, 0]` dB) + Mute `7`. Starts **hidden** (`'hidn' = 1`) until `ps_server` writes custom FourCC property **`'pses'` (`0x70736573`)** (Speaker) or **`'pmes'` (`0x706d6573`)** (Mic) = `CFNumber(1)`.
  - `Obj 4`: Permanently hidden IO bridge (`PicoVirtual{Speaker,Microphone}_IO_UID`), owns Stream `5`.
- **Fixed Format & Clock:** Strictly `48000 Hz`, `'lpcm'`, 2 ch, 32-bit Float (`_GetPropertyData` advertises `mFormatFlags = 9`; `_PicoFormatMatches` checks bit 0 `mFormatFlags & 1`), `'ring'` zero-timestamp period **`512` frames**.
- **Lock-Free In-Process Ring (`_g_state @0x80c8`, `0x800a0` B):**
  - `g_state.lock` (`+0x00`) protects **control-plane calls only** (`_Initialize`, `_SetPropertyData`, `_StartIO`, `_StopIO`, `_GetZeroTimeStamp`) — `_DoIOOperation` (`0x24a8`, `'rite' = 0x72697465` / `'read' = 0x72656164`) and `_PicoRingRead` (`0x28a0`/`0x28a8`) are **strictly lock-free**.
  - `+0x00080` (`0x8148`): **`524,288 B` (`65,536` stereo Float32 frames = `1.3653 s`)** indexed directly by CoreAudio `mSampleTime & 0xFFFF`. On underrun/mute/disable, outputs zeros and lazily clears the 512 KiB ring (`ring_zeroed`).

---

## 3. Engine, Device Routing & `ChangeAudioConfig` (`VERIFIED_BINARY`)

- **`AudioDeviceApple` (`0x1001e3b44` / `0x1001e4c04`):** Opens `AudioQueue` input/output hardcoded to `*_IO_UID` with **3 buffers × 10.00 ms (`1,920 B`)** (`30 ms` queue depth) in `S16LE` (`0x0c`), letting CoreAudio handle `S16LE <-> F32`. Polls device list every **1,000 ms** (`CronTask`, transport enum `0..8`). `PauseRendering`/`PauseCapturing` and `EnableSpatializer` are unimplemented stubs on macOS.
- **`AudioDeviceManager` (`0x100129ed4`):**
  - **14-Entry Preferred PCM Table (`0x1004727f0`):** Priority #1 is `kPcm, 2ch, 16-bit, 48000 Hz` (followed by 44.1k/16k/96k/32k/8k stereo, then mono, then 192k).
  - **`[mac-history]` 3-Tier Fallback Restoration:** Records non-PICO default devices with 200 ms-throttled availability snapshots (`<= 256` devices). On disconnect, restores newest available non-PICO history entry, else falls back: **Tier 1** External/Headphone/USB/Bluetooth -> **Tier 2** Built-in -> **Tier 3** Any non-PICO device.
  - **Deferred Mic Gain/Mute:** `SetMicrophoneVolume` (`[0.0, 1.0]`) and `SetMicrophoneMute` cache values if uninitialized or muted, flushing on render init / unmute.
- **`ChangeAudioConfig` JSON (`StreamingSessionExternal::ChangeAudioConfig @0x10015c260`):**
  - Delivered via `SetStreamingSessionParamRequest.audio_config` (field `204`) or `ChangeConfigEvent`:
    - `"mic"` (`bool`): `SetMicrophoneMute(!mic)`
    - `"micVolume"` (`[0.0..100.0]` on wire -> `[0.0..1.0]` internal): `ps_server` (`StreamingSessionExternal::ChangeAudioConfig @0x10015c524..0x10015c530`, `movz w8, #0x42c8, lsl #16; fmov s1, w8; fdiv s0, s0, s1`) divides wire JSON `audio.micVolume` (`0..100`, matching WP-8 `up()` mapping `audio.volume` -> `micVolume`) by **`100.0f`** before passing `[0.0, 1.0]` to `AudioDeviceManager::SetMicrophoneVolume(s0)` (`<0` or `>100` rejected with `kAudioDeviceInvalidParam`)
    - `"changeDefaultMic"` (`bool`): if `true`, switches default mic to virtual mic
    - `"output"` (`"hmd"` -> `0`, `"pc"` -> `1`, `"both"` -> `2`, default `0`): controls speaker routing & `AudioSourceImpl` start/stop
    - `"bypass"` (`bool`): silently drops captured PCM packets before sending (`AudioSendStream::EnableBypass`) — toggled automatically when HMD sends `DynamicCommandEvent("hmd_screen_state")` with `screen_on = false`!
    - *(Note: `micDenoise` from UI is NOT consumed by macOS `ps_server`; denoising runs on HMD.)*

---

## 4. Wire Protocol, Adaptive Jitter Buffer & Click-Free PLC (`VERIFIED_BINARY`)

- **Session Negotiation (`BuildAudioStreamParam @0x10013b3f8`):** Creates 2 `ps_rpc::AudioStream`s (8-char random `stream_id`, `PackageType = kDynamic (3)`, `AudioCodecType = kPcm (1)`, `2ch / 16b / 48000 Hz`): `kSend (1)` (PC -> HMD speaker) and `kReceive (2)` (HMD mic -> PC).
- **Wire Payload (`AudioSenderDynamic @0x1001b271c`):** Only `kRaw (2)` and `kDynamic (3)` are accepted. Prepends **0 audio header bytes** — raw interleaved `S16LE` (`1,920 B` / 10 ms) rides directly in `MediaTransport` with zeroed `TransportMediaMetadata`.
- **`AudioSinkImpl` Startup Holdoff (`0x10018b4d0`):** Initialized with `max_delay_ms = 100`. Discards incoming packets and outputs silence for **`1,000 ms`** after `Start()` before enabling jitter-buffer insertion/pull.
- **`AudioJitterBufferSimple` (`0x1002d92a0`):**
  - **1 MiB (`0x100000`)** circular byte ring + dual 100-packet sliding-max `PacketJitterEstimator`s (`net_jitter_`: `min=20 ms`; `dev_jitter_`: `min=10 ms`; stall reset on `delta >= 301 ms`; warmup filter ignores `delta >= 101 ms` during first `50` packets).
  - **Adaptive Overrun Threshold (`0x1002da944`):**
    ```cpp
    int rounded_ms = ((net_jitter + dev_jitter + 9) / 10) * 10;
    int target_ms  = std::clamp(rounded_ms, 30, 140) + 10; // [40..150] ms
    ```
    Drops `req_size` chunks while `readable_bytes > MsToBufferSize(target_ms)`.
- **`ps_engine::audio_process` PLC DSP (No AGC, No AEC, No Resampler):**
  - Underrun recovery (`fade_status = 1`): Hann half-window fade-in (`0.5 - 0.5*cos(pi*i/(N-1))`) over first 50% of chunk.
  - First underrun (`fade_status = 2`): `BuildProgressiveSlopeSmoothMuteSegment` (`0.75..3.0 ms` velocity/acceleration-limited ramp to 0) + **50 Hz 1-pole high-pass filter** (`g_10040d290`: `enable_hp=1, enable_lp=0, hp=50 Hz, lp=8000 Hz`).
  - Overrun drop (`fade_status = 3`): Hann half-window crossfade between first dropped chunk and kept chunk over first 50% of frames.
  - Continuous underrun (`fade_status = 4`): silence.
- **`AudioStatistic`:** Tracks peak `|int16_t|` across 5 buckets (`0`, `1..33`, `34..328`, `329..3277`, `>=3278`, plus clipping `>=32767`); logs every `3,000` callbacks (`30 s`), jitter buffer every `1,000` pulls (`10 s`).

---

## 5. Linux PipeWire Blueprint (`VERIFIED_ENV`)

Zero kernel modules or root HAL plugins required — a single unprivileged `pw_thread_loop` inside the Linux daemon manages virtual nodes dynamically:

| Capability | Linux PipeWire Implementation (`libpipewire-0.3`) |
|---|---|
| **Virtual Speaker (`"PICO Virtual Speaker"`)** | `pw_stream` (`PW_DIRECTION_INPUT`, `media.class = "Audio/Sink"`, `node.name = "pico_virtual_speaker"`, `48000 Hz`, `2 ch`, `S16_LE`, `node.latency = "480/48000"`, `node.force-quantum = "480"`, `node.virtual = "true"`, `node.always-process = "true"`, `priority.session = "100"`). SPSC repacketizer emits exact **1,920 B (10 ms)** chunks regardless of active PipeWire graph quantum (`PIT-AUDIO-01`). |
| **Virtual Microphone (`"PICO Virtual Microphone"`)** | `pw_stream` (`PW_DIRECTION_OUTPUT`, `media.class = "Audio/Source"`, `node.name = "pico_virtual_microphone"`, `48000 Hz`, `2 ch`, `S16_LE`, `node.latency = "480/48000"`, `node.always-process = "true"`). `on_process` pulls from `AudioJitterBufferSimple` + applies `mic`/`micVolume` (syncing `SPA_PROP_channelVolumes`/`mute`). |
| **`"hmd"` / `"pc"` / `"both"` Modes** | `"hmd"`: set `default.configured.audio.sink = {"name":"pico_virtual_speaker"}`. `"pc"`: restore physical sink, stop capture. **`"both"` (Full Windows Parity):** keep physical sink as default + open capture `pw_stream` with `PW_KEY_STREAM_CAPTURE_SINK = "true"` targeting the physical sink's `.monitor` ports (guard against ever tapping `pico_virtual_speaker`!). |
| **3-Tier Fallback & 3-Layer Crash Safety** | Bind PipeWire `default` `pw_metadata` (`PW_ID_CORE`). Never record `pico_virtual_*` in history. Fallback tiers: (1) `usb`/`bluetooth`/`headphone`/`headset` -> (2) `pci`/`internal` speaker/mic -> (3) any non-PICO node. **Crash safety:** (L1) restore metadata before `pw_stream_destroy()` on clean exit/`SIGTERM`; (L2) PipeWire auto-destroys nodes instantly on `SIGKILL`; (L3) persist `$XDG_RUNTIME_DIR/openpicoconnect/audio_restore.json` to recover stale metadata on next startup. |
