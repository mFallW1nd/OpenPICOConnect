#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect repository lint, proto, style, stub/ownership, markdown & license gate.
# Aligned with docs/CODING_STANDARDS_AND_LINT.md.

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

STRICT_CLANG_FORMAT="${OPENPICO_STRICT_CLANG_FORMAT:-0}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --strict-format)
      STRICT_CLANG_FORMAT=1
      shift
      ;;
    -h|--help)
      cat <<'EOF'
Usage: scripts/lint.sh [--strict-format]

Options:
  --strict-format   Enforce full-repo clang-format --dry-run --Werror
                    (also enabled via OPENPICO_STRICT_CLANG_FORMAT=1)
EOF
      exit 0
      ;;
    *)
      printf 'ERROR: unknown option: %s\n' "$1" >&2
      exit 2
      ;;
  esac
done

PASS_COUNT=0
SKIP_COUNT=0
FAIL_COUNT=0

log_pass() {
  printf '[PASS] %s\n' "$1"
  PASS_COUNT=$((PASS_COUNT + 1))
}

log_skip() {
  printf '[SKIP] %s\n' "$1"
  SKIP_COUNT=$((SKIP_COUNT + 1))
}

log_fail() {
  printf '[FAIL] %s\n' "$1" >&2
  FAIL_COUNT=$((FAIL_COUNT + 1))
}

# ------------------------------------------------------------------------------
# 1. Protobuf compile & registration/freshness gate (all .proto schemas)
# ------------------------------------------------------------------------------
PROTOC_BIN=""
if [[ -x "${HOME}/.local/share/protobuf-29.3/bin/protoc" ]]; then
  PROTOC_BIN="${HOME}/.local/share/protobuf-29.3/bin/protoc"
elif command -v protoc >/dev/null 2>&1; then
  PROTOC_BIN="$(command -v protoc)"
fi

if [[ -n "${PROTOC_BIN}" ]]; then
  mapfile -t PROTO_FILES < <(find "${REPO_ROOT}/proto" -name '*.proto' -type f | sort)
  if [[ "${#PROTO_FILES[@]}" -eq 0 ]]; then
    log_fail "Protobuf check: no .proto files found under proto/"
  else
    PROTOC_VER="$("${PROTOC_BIN}" --version)"
    if "${PROTOC_BIN}" -I "${REPO_ROOT}/proto" --descriptor_set_out=/dev/null "${PROTO_FILES[@]}"; then
      log_pass "Protobuf compile gate (${#PROTO_FILES[@]} files via ${PROTOC_VER})"
    else
      log_fail "Protobuf compile gate failed"
    fi
  fi
else
  log_skip "protoc not found in ~/.local/share/protobuf-29.3/bin or PATH"
fi

if python3 - "${REPO_ROOT}" <<'PYEOF'
import os
import re
import sys

repo = sys.argv[1]
proto_dir = os.path.join(repo, "proto")
cmake_path = os.path.join(proto_dir, "CMakeLists.txt")
errors = []

if not os.path.isfile(cmake_path):
    print("  ERROR: proto/CMakeLists.txt not found", file=sys.stderr)
    sys.exit(1)

cmake_text = open(cmake_path, "r", encoding="utf-8").read()
disk_protos = set()
for dp, _, fns in os.walk(proto_dir):
    for fn in sorted(fns):
        if fn.endswith(".proto"):
            rel = os.path.relpath(os.path.join(dp, fn), proto_dir).replace(os.sep, "/")
            disk_protos.add(rel)

cmake_protos = set(re.findall(r"([A-Za-z0-9_./-]+\.proto)\b", cmake_text))
unregistered = sorted(disk_protos - cmake_protos)
missing = sorted(cmake_protos - disk_protos)

for p in unregistered:
    errors.append(f"Orphaned .proto not listed in proto/CMakeLists.txt: proto/{p}")
for p in missing:
    errors.append(f"proto/CMakeLists.txt references missing file: proto/{p}")

# Freshness check: if generated .pb.h/.pb.cc exist in build/*, ensure none predate their .proto.
stale_count = 0
build_root = os.path.join(repo, "build")
if os.path.isdir(build_root):
    for entry in sorted(os.listdir(build_root)):
        gen_root = os.path.join(build_root, entry, "proto")
        if not os.path.isdir(gen_root):
            continue
        for rel in sorted(disk_protos):
            src_fp = os.path.join(proto_dir, rel)
            src_mtime = os.path.getmtime(src_fp)
            stem = rel[:-6]
            for ext in (".pb.h", ".pb.cc"):
                gen_fp = os.path.join(gen_root, stem + ext)
                if os.path.isfile(gen_fp) and os.path.getmtime(gen_fp) + 1e-6 < src_mtime:
                    stale_count += 1
                    errors.append(
                        f"Stale generated proto ({os.path.relpath(gen_fp, repo)}) older than proto/{rel}"
                    )

if errors:
    for e in errors:
        print(f"  ERROR: {e}", file=sys.stderr)
    sys.exit(1)

print(f"  Verified {len(disk_protos)} .proto registrations in proto/CMakeLists.txt (0 stale)")
PYEOF
then
  log_pass "Protobuf registration & freshness gate"
else
  log_fail "Protobuf registration or freshness gate failed"
fi

# ------------------------------------------------------------------------------
# 2. C++ formatting check (clang-format)
# ------------------------------------------------------------------------------
mapfile -t CPP_FILES < <(
  find "${REPO_ROOT}/libs" "${REPO_ROOT}/daemons" "${REPO_ROOT}/apps" "${REPO_ROOT}/tests" \
    "${REPO_ROOT}/steamvr_driver" \
    -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cc' -o -name '*.cpp' \) 2>/dev/null | sort
)

if command -v clang-format >/dev/null 2>&1; then
  if (cd "${REPO_ROOT}" && clang-format --style=file --dump-config >/dev/null); then
    log_pass ".clang-format config parse gate ($(clang-format --version))"
  else
    log_fail ".clang-format config failed to parse (clang-format --dump-config)"
  fi

  if [[ "${STRICT_CLANG_FORMAT}" == "1" ]]; then
    if [[ "${#CPP_FILES[@]}" -gt 0 ]]; then
      if clang-format --dry-run --Werror "${CPP_FILES[@]}"; then
        log_pass "clang-format strict (${#CPP_FILES[@]} first-party C++ files)"
      else
        log_fail "clang-format found style violations (run clang-format -i)"
      fi
    else
      log_pass "clang-format strict (0 C++ files)"
    fi
  else
    log_skip "clang-format full-repo diff (opt-in via --strict-format or OPENPICO_STRICT_CLANG_FORMAT=1)"
  fi
else
  log_skip "clang-format not installed (optional: sudo apt install -y clang-format)"
fi

# ------------------------------------------------------------------------------
# 3. C++ static analysis (clang-tidy)
# ------------------------------------------------------------------------------
COMPILE_DB="${REPO_ROOT}/build/debug/compile_commands.json"
if command -v clang-tidy >/dev/null 2>&1; then
  if [[ -f "${COMPILE_DB}" && "${#CPP_FILES[@]}" -gt 0 ]]; then
    if clang-tidy -p "${REPO_ROOT}/build/debug" "${CPP_FILES[@]}"; then
      log_pass "clang-tidy (${#CPP_FILES[@]} files)"
    else
      log_fail "clang-tidy reported diagnostics"
    fi
  else
    log_skip "clang-tidy skipped (build/debug/compile_commands.json not yet generated)"
  fi
else
  log_skip "clang-tidy not installed (optional: sudo apt install -y clang-tidy)"
fi

# ------------------------------------------------------------------------------
# 4. Shell scripts syntax, hygiene & shellcheck gate (scripts/ + packaging/)
# ------------------------------------------------------------------------------
mapfile -t SH_FILES < <(
  find "${REPO_ROOT}/scripts" "${REPO_ROOT}/packaging" \
    -type f \( -name '*.sh' -o -name 'postinst' -o -name 'postrm' \) 2>/dev/null | sort
)
if [[ "${#SH_FILES[@]}" -gt 0 ]]; then
  SH_OK=1
  for sh_file in "${SH_FILES[@]}"; do
    if ! bash -n "${sh_file}"; then
      SH_OK=0
    fi
  done
  if [[ "${SH_OK}" -eq 1 ]]; then
    log_pass "bash -n syntax check (${#SH_FILES[@]} shell script(s))"
  else
    log_fail "bash -n syntax check failed"
  fi

  if command -v shellcheck >/dev/null 2>&1; then
    if shellcheck -S warning "${SH_FILES[@]}"; then
      log_pass "shellcheck (${#SH_FILES[@]} shell script(s))"
    else
      log_fail "shellcheck found warnings/errors"
    fi
  else
    log_skip "shellcheck not installed (optional: sudo apt install -y shellcheck)"
  fi
fi

if [[ -f "${REPO_ROOT}/packaging/arch/PKGBUILD" ]]; then
  if bash -n "${REPO_ROOT}/packaging/arch/PKGBUILD"; then
    log_pass "bash -n syntax check (packaging/arch/PKGBUILD)"
  else
    log_fail "bash -n syntax check failed for packaging/arch/PKGBUILD"
  fi
fi

# ------------------------------------------------------------------------------
# 5. First-party C++/CMake/UI hygiene, zero-stub, zero-raw-new & OSS license gate
# ------------------------------------------------------------------------------
if python3 - "${REPO_ROOT}" <<'PYEOF'
import os
import re
import sys

repo = sys.argv[1]
errors = []

def strip_cpp_strings_and_comments(text: str) -> str:
    """Replace C++ comments and string/char literals with spaces while preserving line numbers."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        # Raw string literal R"delim(...)delim"
        if ch == "R" and nxt == '"':
            j = i + 2
            while j < n and text[j] != "(" and text[j] != "\n":
                j += 1
            if j < n and text[j] == "(":
                delim = text[i + 2 : j]
                end_seq = ")" + delim + '"'
                end_idx = text.find(end_seq, j + 1)
                if end_idx != -1:
                    seg = text[i : end_idx + len(end_seq)]
                    out.append("".join("\n" if c == "\n" else " " for c in seg))
                    i = end_idx + len(end_seq)
                    continue
        if ch == "/" and nxt == "/":
            j = text.find("\n", i)
            if j == -1:
                j = n
            out.append(" " * (j - i))
            i = j
            continue
        if ch == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            if j == -1:
                j = n
            else:
                j += 2
            seg = text[i:j]
            out.append("".join("\n" if c == "\n" else " " for c in seg))
            i = j
            continue
        if ch in ('"', "'"):
            quote = ch
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == quote:
                    j += 1
                    break
                if text[j] == "\n":
                    break
                j += 1
            out.append(" " * (j - i))
            i = j
            continue
        out.append(ch)
        i += 1
    return "".join(out)

def is_test_path(rel_path: str) -> bool:
    norm = rel_path.replace(os.sep, "/")
    parts = norm.split("/")
    if any(p in ("tests", "__tests__", "test") for p in parts):
        return True
    base = parts[-1]
    return base.endswith(("_test.cc", "_test.cpp", ".test.ts", ".test.tsx"))

# 5a. Forbidden proprietary / RE binary blobs anywhere outside build/
forbidden_exts = (
    ".dmg",
    ".pkg",
    ".asar",
    ".dylib",
    ".node",
    ".zword",
    ".bndb",
    ".i64",
    ".idb",
    ".woff2",
)
for dp, dns, fns in os.walk(repo):
    dns[:] = [d for d in dns if d not in (".git", "build", "node_modules")]
    for fn in fns:
        if fn.lower().endswith(forbidden_exts):
            errors.append(
                f"Forbidden binary/RE artifact in repo: {os.path.relpath(os.path.join(dp, fn), repo)}"
            )

# 5b. C++ source & header hygiene + zero-stub + zero-raw-new/delete gates
todo_stub_re = re.compile(
    r"\b(TODO|FIXME|XXX|HACK|UNIMPLEMENTED|NOT_IMPLEMENTED)\b|not implemented|\bunimplemented\b",
    re.IGNORECASE,
)
raw_new_re = re.compile(r"(?<![A-Za-z0-9_>.:])new(?:\s+|\s*\[)")
raw_delete_re = re.compile(r"(?<![A-Za-z0-9_>.:])delete(?:\s*\[\s*\]\s*|\s+)")
placement_or_op_new_re = re.compile(r"\boperator\s+new\b|\bnew\s*\(")
op_or_eq_delete_re = re.compile(r"\boperator\s+delete\b|=\s*delete\b")

cpp_roots = ["libs", "daemons", "apps", "tests", "steamvr_driver"]
checked_cpp = 0
checked_prod_cpp = 0
checked_vr_cpp = 0
checked_steamvr_cpp = 0
for sub in cpp_roots:
    base = os.path.join(repo, sub)
    if not os.path.isdir(base):
        continue
    for dp, _, fns in os.walk(base):
        for fn in sorted(fns):
            if not fn.endswith((".h", ".hpp", ".cc", ".cpp")):
                continue
            checked_cpp += 1
            fp = os.path.join(dp, fn)
            rel = os.path.relpath(fp, repo)
            norm_rel = rel.replace(os.sep, "/")
            if norm_rel.startswith("libs/vr/"):
                checked_vr_cpp += 1
            elif norm_rel.startswith("steamvr_driver/"):
                checked_steamvr_cpp += 1
            raw = open(fp, "rb").read()
            if b"\r\n" in raw:
                errors.append(f"{rel}: CRLF line endings detected")
            if raw and not raw.endswith(b"\n"):
                errors.append(f"{rel}: missing final newline at EOF")
            text = raw.decode("utf-8")
            lines = text.splitlines()
            for idx, line in enumerate(lines, 1):
                if line.endswith((" ", "\t")):
                    errors.append(f"{rel}:{idx}: trailing whitespace")
                if "\t" in line:
                    errors.append(f"{rel}:{idx}: tab character in C++ source")
                if len(line) > 100 and not line.lstrip().startswith("//"):
                    errors.append(f"{rel}:{idx}: line length {len(line)} > 100")
            if fn.endswith((".h", ".hpp")):
                has_guard = ("#pragma once" in text) or bool(
                    re.search(r"#ifndef\s+\w+\s*\n#define\s+\w+", text)
                )
                if not has_guard:
                    errors.append(f"{rel}: header missing #pragma once or include guard")
                if re.search(r"^\s*using\s+namespace\s+", text, re.MULTILINE):
                    errors.append(f"{rel}: forbidden 'using namespace' in header")

            # Production-only checks (exclude tests/)
            if not is_test_path(rel):
                checked_prod_cpp += 1
                stripped_lines = strip_cpp_strings_and_comments(text).splitlines()
                for idx, orig_line in enumerate(lines, 1):
                    # Zero stray TODO/FIXME/UNIMPLEMENTED markers unless explicitly annotated.
                    if "OPENPICO_OPTIONAL_BACKEND:" not in orig_line and todo_stub_re.search(
                        orig_line
                    ):
                        # Ignore string-only matches inside non-comment code (e.g. error text).
                        code_part = stripped_lines[idx - 1] if idx - 1 < len(stripped_lines) else ""
                        if todo_stub_re.search(orig_line) and (
                            "//" in orig_line or "/*" in orig_line or todo_stub_re.search(code_part)
                        ):
                            errors.append(
                                f"{rel}:{idx}: stray TODO/unimplemented marker in production code "
                                "(fix or annotate with '// OPENPICO_OPTIONAL_BACKEND: <reason>')"
                            )

                    # Zero raw owning new/delete outside explicit C-API transfer annotations.
                    if "OPENPICO_C_API_TRANSFER:" in orig_line:
                        continue
                    code_line = stripped_lines[idx - 1] if idx - 1 < len(stripped_lines) else ""
                    if raw_new_re.search(code_line) and not placement_or_op_new_re.search(
                        code_line
                    ):
                        errors.append(
                            f"{rel}:{idx}: raw owning 'new' in production C++ "
                            "(use smart pointers or annotate '// OPENPICO_C_API_TRANSFER:')"
                        )
                    if raw_delete_re.search(code_line) and not op_or_eq_delete_re.search(code_line):
                        errors.append(
                            f"{rel}:{idx}: raw owning 'delete' in production C++ "
                            "(use RAII/smart pointers or annotate '// OPENPICO_C_API_TRANSFER:')"
                        )

# 5c. Production UI TypeScript zero-stub check (ui/src excluding tests)
ui_src = os.path.join(repo, "ui", "src")
checked_ui = 0
if os.path.isdir(ui_src):
    for dp, dns, fns in os.walk(ui_src):
        dns[:] = [d for d in dns if d not in ("__tests__", "test", "node_modules", "dist")]
        for fn in sorted(fns):
            if not fn.endswith((".ts", ".tsx")):
                continue
            fp = os.path.join(dp, fn)
            rel = os.path.relpath(fp, repo)
            if is_test_path(rel):
                continue
            checked_ui += 1
            text = open(fp, "r", encoding="utf-8").read()
            for idx, line in enumerate(text.splitlines(), 1):
                if "OPENPICO_OPTIONAL_BACKEND:" in line:
                    continue
                if ("//" in line or "/*" in line) and todo_stub_re.search(line):
                    errors.append(
                        f"{rel}:{idx}: stray TODO/unimplemented marker in UI production code"
                    )

# 5d. CMake & shell hygiene + OSS License Compliance Gate (no static GPL/LGPL linkage)
cmake_files = []
for dp, dns, fns in os.walk(repo):
    dns[:] = [d for d in dns if d not in (".git", "build", "node_modules")]
    for fn in fns:
        if fn == "CMakeLists.txt" or fn.endswith(".cmake"):
            cmake_files.append(os.path.join(dp, fn))

forbidden_static_gpl = re.compile(r"\b(libx264\.a|libx265\.a|libusb-1\.0\.a)\b")
for fp in sorted(cmake_files):
    rel = os.path.relpath(fp, repo)
    raw = open(fp, "rb").read()
    if b"\r\n" in raw:
        errors.append(f"{rel}: CRLF line endings detected")
    if raw and not raw.endswith(b"\n"):
        errors.append(f"{rel}: missing final newline at EOF")
    text = raw.decode("utf-8")
    for idx, line in enumerate(text.splitlines(), 1):
        if "\t" in line:
            errors.append(f"{rel}:{idx}: tab character in CMake file")
        if forbidden_static_gpl.search(line):
            errors.append(f"{rel}:{idx}: OSS license gate violation (static GPL/LGPL library)")

sh_files = []
for sh_root in (os.path.join(repo, "scripts"), os.path.join(repo, "packaging")):
    if not os.path.isdir(sh_root):
        continue
    for dp, _, fns in os.walk(sh_root):
        for fn in sorted(fns):
            if fn.endswith((".sh", ".conf")) or fn in ("postinst", "postrm", "PKGBUILD"):
                sh_files.append(os.path.join(dp, fn))
for fp in sorted(sh_files):
    rel = os.path.relpath(fp, repo)
    raw = open(fp, "rb").read()
    if b"\r\n" in raw:
        errors.append(f"{rel}: CRLF line endings detected")
    if raw and not raw.endswith(b"\n"):
        errors.append(f"{rel}: missing final newline at EOF")

# 5e. Nix flake & packaging clean-room hygiene gate (nix/** and flake.nix)
nix_files = []
flake_path = os.path.join(repo, "flake.nix")
if os.path.isfile(flake_path):
    nix_files.append(flake_path)
nix_dir = os.path.join(repo, "nix")
if os.path.isdir(nix_dir):
    for dp, _, fns in os.walk(nix_dir):
        for fn in sorted(fns):
            if fn.endswith(".nix"):
                nix_files.append(os.path.join(dp, fn))

forbidden_cleanroom_re = re.compile(
    r"(bytedance|@douyinfe|semi-ui|\.woff2|\.asar|\.dmg|pico_connect_private|"
    r"libx264\.a|libx265\.a|libusb-1\.0\.a)",
    re.IGNORECASE,
)
for fp in sorted(nix_files):
    rel = os.path.relpath(fp, repo)
    raw = open(fp, "rb").read()
    if b"\r\n" in raw:
        errors.append(f"{rel}: CRLF line endings detected")
    if raw and not raw.endswith(b"\n"):
        errors.append(f"{rel}: missing final newline at EOF")
    text = raw.decode("utf-8")
    if "SPDX-License-Identifier: Apache-2.0" not in text:
        errors.append(f"{rel}: missing Apache-2.0 SPDX header")
    for idx, line in enumerate(text.splitlines(), 1):
        if "\t" in line:
            errors.append(f"{rel}:{idx}: tab character in Nix file")
        if line.endswith((" ", "\t")):
            errors.append(f"{rel}:{idx}: trailing whitespace in Nix file")
        if forbidden_cleanroom_re.search(line):
            errors.append(f"{rel}:{idx}: forbidden proprietary/GPL reference in Nix file")

if errors:
    for e in errors:
        print(f"  ERROR: {e}", file=sys.stderr)
    sys.exit(1)

print(
    f"  Verified {checked_cpp} C++ files ({checked_prod_cpp} prod, {checked_vr_cpp} libs/vr, "
    f"{checked_steamvr_cpp} steamvr_driver, 0 stray TODOs, 0 raw new/delete), "
    f"{checked_ui} UI TS files, {len(cmake_files)} CMake files, {len(nix_files)} Nix files, "
    "0 forbidden blobs"
)
PYEOF
then
  log_pass "C++/CMake/UI hygiene, zero-stub, zero-raw-new, header guards & OSS license gate"
else
  log_fail "C++/CMake/UI hygiene, zero-stub, or license gate failed"
fi

# ------------------------------------------------------------------------------
# 6. Markdown relative link integrity check (README.md & docs/**/*.md)
# ------------------------------------------------------------------------------
if python3 - "${REPO_ROOT}" <<'PYEOF'
import os
import re
import sys

repo = sys.argv[1]
md_files = []
for root_md in ("README.md", "README.zh-CN.md"):
    readme = os.path.join(repo, root_md)
    if os.path.isfile(readme):
        md_files.append(readme)
docs_dir = os.path.join(repo, "docs")
if os.path.isdir(docs_dir):
    for dp, _, fns in os.walk(docs_dir):
        for fn in sorted(fns):
            if fn.endswith(".md"):
                md_files.append(os.path.join(dp, fn))

link_re = re.compile(r"(?<!!)\[[^\]]*\]\(([^)]+)\)")
broken = []
checked_links = 0

for fp in sorted(md_files):
    text = open(fp, "r", encoding="utf-8").read()
    # Strip fenced code blocks before link scanning
    text_no_code = re.sub(r"```.*?```", "", text, flags=re.DOTALL)
    for m in link_re.finditer(text_no_code):
        target = m.group(1).strip()
        if not target or target.startswith(("#", "http://", "https://", "mailto:", "file://")):
            continue
        target_path = target.split("#", 1)[0].split("?", 1)[0]
        if not target_path:
            continue
        checked_links += 1
        resolved = os.path.normpath(os.path.join(os.path.dirname(fp), target_path))
        if not os.path.exists(resolved):
            broken.append(f"{os.path.relpath(fp, repo)} -> {target}")

if broken:
    for b in broken:
        print(f"  BROKEN LINK: {b}", file=sys.stderr)
    sys.exit(1)

print(f"  Verified {checked_links} relative markdown links across {len(md_files)} files")
PYEOF
then
  log_pass "Markdown relative link check"
else
  log_fail "Markdown relative link check found broken links"
fi

# ------------------------------------------------------------------------------
# 7. Packaging validation (desktop-file-validate & udevadm verify)
# ------------------------------------------------------------------------------
mapfile -t DESKTOP_FILES < <(
  find "${REPO_ROOT}/packaging/desktop" \
    -type f \( -name '*.desktop' -o -name '*.desktop.in' \) 2>/dev/null | sort
)
if [[ "${#DESKTOP_FILES[@]}" -gt 0 ]]; then
  if command -v desktop-file-validate >/dev/null 2>&1; then
    DF_OK=1
    DF_TMPDIR="$(mktemp -d)"
    for df in "${DESKTOP_FILES[@]}"; do
      if [[ "${df}" == *.desktop.in ]]; then
        df_base="$(basename "${df}" .in)"
        sed 's|@CMAKE_INSTALL_FULL_BINDIR@|/usr/bin|g' "${df}" > "${DF_TMPDIR}/${df_base}"
        if ! desktop-file-validate "${DF_TMPDIR}/${df_base}"; then
          DF_OK=0
        fi
      else
        if ! desktop-file-validate "${df}"; then
          DF_OK=0
        fi
      fi
    done
    rm -rf "${DF_TMPDIR}"
    if [[ "${DF_OK}" -eq 1 ]]; then
      log_pass "desktop-file-validate (${#DESKTOP_FILES[@]} desktop file(s))"
    else
      log_fail "desktop-file-validate found errors in packaging/desktop/"
    fi
  else
    log_skip "desktop-file-validate not installed (optional: sudo apt install -y desktop-file-utils)"
  fi
fi

mapfile -t UDEV_FILES < <(
  find "${REPO_ROOT}/packaging/udev" -type f -name '*.rules' 2>/dev/null | sort
)
if [[ "${#UDEV_FILES[@]}" -gt 0 ]]; then
  if command -v udevadm >/dev/null 2>&1 && udevadm verify --help >/dev/null 2>&1; then
    if udevadm verify "${UDEV_FILES[@]}"; then
      log_pass "udevadm verify (${#UDEV_FILES[@]} udev rules file(s))"
    else
      log_fail "udevadm verify found errors in packaging/udev/"
    fi
  else
    log_skip "udevadm verify unavailable (systemd >= 254 required)"
  fi
fi

printf '\n=== Lint Summary: %d passed, %d skipped, %d failed ===\n' \
  "${PASS_COUNT}" "${SKIP_COUNT}" "${FAIL_COUNT}"

if [[ "${FAIL_COUNT}" -gt 0 ]]; then
  exit 1
fi
