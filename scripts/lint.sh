#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect repository lint, proto, style, markdown & license gate.
# Aligned with docs/CODING_STANDARDS_AND_LINT.md.

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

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
# 1. Protobuf compile gate (zero-warning protoc compile of all 26 schemas)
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

# ------------------------------------------------------------------------------
# 2. C++ formatting check (clang-format)
# ------------------------------------------------------------------------------
mapfile -t CPP_FILES < <(
  find "${REPO_ROOT}/libs" "${REPO_ROOT}/daemons" "${REPO_ROOT}/apps" "${REPO_ROOT}/tests" \
    -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cc' -o -name '*.cpp' \) 2>/dev/null | sort
)

if command -v clang-format >/dev/null 2>&1; then
  if [[ "${#CPP_FILES[@]}" -gt 0 ]]; then
    if clang-format --dry-run --Werror "${CPP_FILES[@]}"; then
      log_pass "clang-format (${#CPP_FILES[@]} first-party C++ files)"
    else
      log_fail "clang-format found style violations (run clang-format -i)"
    fi
  else
    log_pass "clang-format (0 C++ files)"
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
# 4. Shell scripts syntax & shellcheck gate
# ------------------------------------------------------------------------------
mapfile -t SH_FILES < <(find "${REPO_ROOT}/scripts" -name '*.sh' -type f | sort)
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

# ------------------------------------------------------------------------------
# 5. First-party C++/CMake hygiene, proprietary-blob & OSS license gate
# ------------------------------------------------------------------------------
if python3 - "${REPO_ROOT}" <<'PYEOF'
import os
import re
import sys

repo = sys.argv[1]
errors = []

# 5a. Forbidden proprietary / RE binary blobs anywhere outside build/
forbidden_exts = (".dmg", ".pkg", ".asar", ".dylib", ".node", ".zword", ".bndb", ".i64", ".idb")
for dp, dns, fns in os.walk(repo):
    dns[:] = [d for d in dns if d not in (".git", "build", "node_modules")]
    for fn in fns:
        if fn.lower().endswith(forbidden_exts):
            errors.append(f"Forbidden binary/RE artifact in repo: {os.path.relpath(os.path.join(dp, fn), repo)}")

# 5b. C++ source & header hygiene
cpp_roots = ["libs", "daemons", "apps", "tests"]
checked_cpp = 0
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
                has_guard = ("#pragma once" in text) or bool(re.search(r"#ifndef\s+\w+\s*\n#define\s+\w+", text))
                if not has_guard:
                    errors.append(f"{rel}: header missing #pragma once or include guard")
                if re.search(r"^\s*using\s+namespace\s+", text, re.MULTILINE):
                    errors.append(f"{rel}: forbidden 'using namespace' in header")

# 5c. CMake hygiene & OSS License Compliance Gate (no static GPL/LGPL linkage)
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

if errors:
    for e in errors:
        print(f"  ERROR: {e}", file=sys.stderr)
    sys.exit(1)

print(f"  Verified {checked_cpp} C++ files, {len(cmake_files)} CMake files, 0 forbidden blobs")
PYEOF
then
  log_pass "C++/CMake hygiene, header guards, no-proprietary-blob & OSS license gate"
else
  log_fail "C++/CMake hygiene or license gate failed"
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
readme = os.path.join(repo, "README.md")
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

printf '\n=== Lint Summary: %d passed, %d skipped, %d failed ===\n' \
  "${PASS_COUNT}" "${SKIP_COUNT}" "${FAIL_COUNT}"

if [[ "${FAIL_COUNT}" -gt 0 ]]; then
  exit 1
fi
