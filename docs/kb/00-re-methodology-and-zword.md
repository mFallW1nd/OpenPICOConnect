# KB-00: Reusable Reverse-Engineering Methodology & `zword` Runbook

- **Status:** `VERIFIED` (`VERIFIED_BINARY`, `VERIFIED_ENV`)
- **Validated Against:** `PICOConnect-v20.6.7.8-darwin-universal-CN.dmg` (434,537,053 B) · `zword 0.2.3` (`41a9c7fbc4d7`) · `7z 26.00` · Ubuntu 26.04.1 LTS
- **See Also:** [Upgrade Playbook (ROADMAP.md)](../ROADMAP.md) · [RE & `zword` Pitfalls (PITFALLS_AND_GOTCHAS.md)](../PITFALLS_AND_GOTCHAS.md)

---

## 1. Golden Rules & Workspace Isolation

1. **NEVER extract DMG contents or create `.zword/` inside the git repository.**
   - `zword 0.2.3` defaults to `--store ./.zword` and does **not** read a `ZWORD_STORE` environment variable.
   - Always pass `--store "$ZSTORE"` explicitly to an isolated scratch directory outside `OpenPICOConnect/`.
2. **Always create scratch/output dirs with mode `0700`.**
   - Default Ubuntu `umask 0002` creates group-writable dirs (`0775`), which causes `zword materialize-slice` to reject output paths.
3. **One store per writing worker:** Up to 6 concurrent read-only CLI readers against a prepared store are verified safe, but concurrent `sweep-run` or `annotate` writers should use per-worker stores (`$SCRATCH/zword_stores/<worker>`).

```bash
export SCRATCH_DIR="/tmp/openpico_re"
export EXTRACTED_DMG="$SCRATCH_DIR/extracted_dmg"
export ZSTORE="$SCRATCH_DIR/zword_store"
mkdir -p -m 0700 "$EXTRACTED_DMG" "$ZSTORE"
```

---

## 2. Rootless DMG, APFS, ASAR & PKG Extraction Pipeline

Validated end-to-end on Linux without `sudo` or kernel APFS drivers (`VERIFIED_ENV`):

### 2.1 Outer UDIF DMG -> APFS Volume
- **Observed Format (`v20.6.7.8`):** Apple UDIF (`Copy`/`Zero2`/`ZLIB`, 1,008 blocks, 1 MiB cluster) containing Protective MBR + GPT + `4.apfs` (`Apple_APFS`, `CASE_INSENSITIVE`, 4096 B blocks, formatted by `newfs_apfs 2332.140.13`).
- **Extraction Command (`7z 26.00`):**
  ```bash
  7z x -y -snl -o"$EXTRACTED_DMG" "/path/to/PICOConnect-v20.6.7.8-darwin-universal-CN.dmg"
  ```
- **Verification Baseline (`v20.6.7.8`):** 201 files (+1 xattr stream `.VolumeIcon.icns:com.apple.FinderInfo`), 191 directories, 31 symlinks, 1,039,344,021 bytes, **0 errors** (1 benign APFS tail-padding warning; `/Applications` drop-link safely neutralized by `7z`).

### 2.2 Electron `app.asar` Extraction + Per-File SHA-256 Verification
- **Location:** `PICO Connect.app/Contents/Resources/app.asar` (373,548,361 B in `v20.6.7.8`).
- **Format:** Chromium Pickle header (`uint32` pickle sizes + UTF-8 JSON TOC of `9,168,577 B`) followed by concatenated file payloads; header carries per-file SHA-256 integrity blocks matching `Info.plist` `ElectronAsarIntegrity`.
- **Verification Requirement:** Unpack into `$EXTRACTED_DMG/_unpacked_asar/`, save the TOC JSON (`_asar_header.json`), and verify every file's SHA-256 hash against the ASAR integrity header (**34,899 / 34,899 verified, `integrity_fail = 0`** on `v20.6.7.8`).
- **Renderer De-Bloating Note:** `pages/app/index.*.js` (17.64 MB, 3 lines) is **98.0% (17.28 MB) inline base64 PNG/SVG data URIs** — strip/replace `data:image/*` literals into an asset index before analyzing the remaining `~352 KB` of actual React/app JS.

### 2.3 Inner macOS Installer `PICOStreamingService.pkg` (XAR + Gzip CPIO)
- **Location:** `PICO Connect.app/Contents/Resources/PICOStreamingService.pkg` (9,901,909 B).
- **Extraction Commands:**
  ```bash
  mkdir -p -m 0700 "$EXTRACTED_DMG/_unpacked_pkg"/{xar,payload,scripts}
  7z x -y -o"$EXTRACTED_DMG/_unpacked_pkg/xar" \
    "$EXTRACTED_DMG/PICO Connect.app/Contents/Resources/PICOStreamingService.pkg"

  # Unpack Payload (31.1 MB uncompressed) and Scripts (preinstall/postinstall)
  (cd "$EXTRACTED_DMG/_unpacked_pkg/payload" && \
    gzip -dc ../xar/cn.component.pkg/Payload | cpio -idmu --no-absolute-filenames)
  (cd "$EXTRACTED_DMG/_unpacked_pkg/scripts" && \
    gzip -dc ../xar/cn.component.pkg/Scripts | cpio -idmu --no-absolute-filenames)
  ```
- **Verification Baseline (`v20.6.7.8`):** Confirm unpacked count matches `cn.component.pkg/PackageInfo` (`numberOfFiles="80"` -> **80 / 80 verified**).

### 2.4 Universal (FAT) Mach-O Slicing
- `zword 0.2.3` reads universal Mach-O binaries **zero-copy** (`--image arm64` / `--image x86_64`) without requiring extraction.
- For external tools (`strings`, `aarch64-linux-gnu-objdump`, Python `FileDescriptorProto` extractors, Binary Ninja fallback), split universal binaries (`0xcafebabe` FAT magic) via Python parsing `fat_header`/`fat_arch` into `$EXTRACTED_DMG/_slices/{arm64,x86_64}/` and verify `0xfeedfacf` (`MH_MAGIC_64`) on every thin slice.
- **Note Duplicate Dylibs:** Slice `PICO Connect.app/Contents/Resources/PICO/libps_{base,common}.dylib` (`*.app.dylib`) separately from `PICOStreamingService.pkg` (`*.svc.dylib`) because they have distinct `LC_UUID`s and slightly different sizes.

---

## 3. Primary RE Tool: `zword` CLI Workflow (`v0.2.3`)

`zword` is a fast, self-contained Rust RE engine with first-class Mach-O universal/thin support (chained fixups, export trie, symtab, ObjC/Swift metadata, C++ Itanium RTTI/vtables, typed C pseudocode, IR emulation).

### 3.1 Measured Performance (`VERIFIED_ENV`)
Benchmarked on `devbox` against a 33 MB stripped binary (23,435 functions):
- `zword inspect`: `0.00 s`
- `zword prepare --wait`: `1.01 s` (builds function, xref, and string indices)
- Warm `find-string` / `find-function` / `decompile`: `0.06 – 0.20 s`
- Store footprint: `~2.2×` imported binary size (content-addressed).

### 3.2 Importing & Selecting Universal Mach-O Slices
Universal Mach-O auto-selection order is deterministic: `arm64e` -> `arm64` -> `x86_64` -> `x86_64h` (default `arm64`).

```bash
# Inspect FAT architectures & binary format (read-only; no --store flag)
zword inspect "$EXTRACTED_DMG/_unpacked_pkg/payload/Library/Application Support/PICO Streaming Service.app/Contents/MacOS/ps_server"

# Import + index once and capture the zero-copy slice binary_id (reuse BID for all subsequent queries!)
BID=$(zword prepare "$TARGET_BIN" --image arm64 --wait --store "$ZSTORE" | jq -r '.binary_id')

# Cross-check identical function on x86_64 if arm64 shows __opaque(...) or partial SIMD lifting
BID_X64=$(zword prepare "$TARGET_BIN" --image x86_64 --wait --store "$ZSTORE" | jq -r '.binary_id')
```

### 3.3 Core Query Recipes (Copy-Paste Ready)

```bash
# --- Symbol, Function & String Discovery ---
zword find-function "$BID" "TransportSessionTcp3" --contains --ignore-case --limit 50 --store "$ZSTORE"
zword function-at   "$BID" 0x100012340 --store "$ZSTORE"
zword symbols       "$BID" --view exports --limit 100 --store "$ZSTORE"
zword symbols       "$BID" --view imports --limit 100 --store "$ZSTORE"
zword symbols       "$BID" --view all --query "AbrController" --ignore-case --limit 50 --store "$ZSTORE"
zword find-string   "$BID" "_picoxrss2._tcp" --ignore-case --limit 32 --store "$ZSTORE"
zword strings       "$BID" --query "PICO" --ignore-case --min-length 4 --limit 50 --store "$ZSTORE"

# --- Decompilation, Disassembly & Raw Bytes ---
# Readable C pseudocode (NOTE: --text and --evidence are mutually exclusive in v0.2.3!)
zword decompile "$BID" 0x100012340 --text --store "$ZSTORE"
zword decompile "$BID" "_ZN7ps_base20TransportSessionTcp3..." --text --store "$ZSTORE"
# Full JSON with status, pins, assumptions & instruction byte provenance
zword decompile "$BID" 0x100012340 --detail full --evidence --store "$ZSTORE"
# Large pseudocode paging (>32 KiB)
zword decompile "$BID" 0x100012340 --max-bytes 262144 --offset 0 --text --store "$ZSTORE"
# Raw instructions (up to 64) & raw file-backed bytes at VA (critical for descriptor tables / lookup tables)
zword instructions-at   "$BID" 0x100012340 --count 64 --store "$ZSTORE"
zword read-native-bytes "$BID" 0x100080000 --length 128 --store "$ZSTORE"

# --- Cross-References & Data Flow ---
zword callers      "$BID" 0x100012340 --limit 50 --store "$ZSTORE"
zword callees      "$BID" 0x100012340 --limit 50 --store "$ZSTORE"
zword xrefs        "$BID" 0x100080000 --limit 50 --store "$ZSTORE"
zword caller-args  "$BID" 0x100012340 --arg 2 --limit 32 --store "$ZSTORE"
zword value-origin "$BID" 0x100012340 --what x0 --store "$ZSTORE"
zword value-uses   "$BID" 0x100012340 --what x0 --store "$ZSTORE"

# --- C++ RTTI / Vtables & Objective-C Metadata ---
zword classes  "$BID" --query "Video" --limit 50 --store "$ZSTORE"
zword class    "$BID" "VideoToolboxEncoder" --store "$ZSTORE"
zword metadata "$BID" --kind summary --store "$ZSTORE"
zword metadata "$BID" --kind classes --filter "Pico" --limit 50 --methods 8 --store "$ZSTORE"
zword metadata "$BID" --kind class --name "CaptureClientMac" --store "$ZSTORE"
zword metadata "$BID" --kind imp --name "-[ClassName selector:]" --store "$ZSTORE"

# --- Constants, Byte Wildcards & Sandboxed IR Emulation ---
zword search-const "$BID" 0x18D1 --store "$ZSTORE"
zword search-const "$BID" --name crc32 --store "$ZSTORE"
zword search-bytes "$BID" "50 49 43 4f ?? ??" --limit 32 --store "$ZSTORE"
zword emulate      "$BID" 0x100012340 --arg 128 --arg 0x1234 --store "$ZSTORE"

# --- Typed Structs & Persistent Annotations ---
zword types-define "$BID" --c "typedef struct Tcp3Hdr { uint32_t magic; uint32_t len; } Tcp3Hdr;" --store "$ZSTORE"
zword types-apply  "$BID" --address 0x100012340 --signature "int parse(const struct Tcp3Hdr *hdr)" --store "$ZSTORE"
```

### 3.4 Output Interpretation & Fallback Escalation
- **Always check `.status` even when exit code is `0`:** `preparing` means index exceeded `--budget-ms 2000` (run `prepare --wait` first); `partial` means rows are valid but incomplete.
- **Indirect / Virtual Calls:** An empty `callers` result does **not** prove dead code when invoked via C++ vtables (`Class::slot_N`) or ObjC `objc_msgSend`. Check `zword class` vtables and `zword metadata --kind senders`.
- **Huge-Function Fallback (`>2048` blocks / `>8192` insns):** Use `find-string` / `xrefs` -> exact `sites` VA -> `instructions-at`, or escalate to Binary Ninja CLI (`bn`, v0.15.0) / `aarch64-linux-gnu-objdump` / Python `capstone` only when needed.

---

## 4. Lossless Protobuf `FileDescriptorProto` Extraction Methodology

Every PICO server/SDK binary (`ps_server`, `libps_pico_connect_external_sdk.dylib`) is compiled with Google Protobuf full descriptor reflection enabled (`VERIFIED_BINARY`). This allows **100% lossless `.proto` recovery** without guessing a single field number or type:

1. **Locate Descriptor Table Symbols:**
   Query `zword symbols "$BID" --view all --query "descriptor_table_" --store "$ZSTORE"` (or inspect `Mach-O` `__DATA_CONST`/`__TEXT,__const` symbols matching `descriptor_table_protodef_*` and `descriptor_table_*`).
2. **Read Serialized `FileDescriptorProto` Bytes:**
   Each `descriptor_table_protodef_<mangled_name>` symbol points directly to the raw serialized `google.protobuf.FileDescriptorProto` byte array; its exact byte length sits in the companion `::google::protobuf::internal::DescriptorTable` struct (`size` field adjacent to the `raw_desc` pointer).
3. **Decode & Reconstruct `.proto` Source:**
   Parse each byte blob with `google.protobuf.descriptor_pb2.FileDescriptorProto.FromString(blob)` in Python, then emit exact `.proto` files preserving:
   - `syntax` (`proto2` vs `proto3`), `package`, `dependency` / `public_dependency` imports, file/message/field `options`
   - Nested messages, enums, `oneof` groups, `map<K,V>` synthetic entry resolution, `reserved` ranges, `optional`/`repeated`/`required` labels, explicit `default_value`s, and `service` RPC definitions.
4. **Round-Trip Equivalence Verification Gate:**
   - Compile the entire reconstructed tree with `protoc -I "$PROTO_DIR" --descriptor_set_out="$OUT_DS" ...` (must exit `0` with 0 errors).
   - Diff normalized `FileDescriptorProto` fields (message names, field numbers, wire types, labels, enum numbers, oneof indices, RPC signatures) between the `protoc`-generated descriptor set and the original binary-extracted descriptors to prove **100% lossless wire fidelity**.
