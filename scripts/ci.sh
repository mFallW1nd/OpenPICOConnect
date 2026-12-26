#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect unified local & CI verification pipeline.
# Usage:
#   ./scripts/ci.sh --quick   (lint + Release C++ build/test + UI test)
#   ./scripts/ci.sh --full    (lint + Debug/Release/ASan+UBSan/TSan C++ + UI full + CPack DEB/TGZ)

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

MODE="quick"
BUILD_PREFIX="${REPO_ROOT}/build/ci"
JOBS="$(nproc 2>/dev/null || echo 4)"

usage() {
  cat <<'EOF'
Usage: scripts/ci.sh [OPTIONS]

Modes:
  --quick                Fast pre-commit gate: lint + Release build/CTest + UI Vitest (default)
  --full                 Full release gate: lint + Debug/Release/ASan+UBSan/TSan C++ +
                         UI typecheck/lint/format/test/build + CPack DEB & TGZ payload check

Options:
  --build-prefix <dir>   Isolated build directory prefix (default: build/ci)
  --jobs <N>             Parallel build jobs (default: nproc)
  -h, --help             Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --quick)
      MODE="quick"
      shift
      ;;
    --full)
      MODE="full"
      shift
      ;;
    --build-prefix)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --build-prefix requires an argument" >&2
        exit 2
      fi
      BUILD_PREFIX="$2"
      shift 2
      ;;
    --jobs)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --jobs requires an argument" >&2
        exit 2
      fi
      JOBS="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

# Resolve relative --build-prefix against REPO_ROOT.
if [[ "${BUILD_PREFIX}" != /* ]]; then
  BUILD_PREFIX="${REPO_ROOT}/${BUILD_PREFIX}"
fi

# Ensure common user-local tool locations (pnpm, protobuf-29.3) are reachable.
export PATH="${HOME}/.local/bin:${HOME}/.local/share/protobuf-29.3/bin:${PATH}"

declare -a STAGE_NAMES=()
declare -a STAGE_STATUS=()
declare -a STAGE_SECONDS=()
declare -a STAGE_NOTES=()
FAILED_STAGES=0

record_stage() {
  local name="$1"
  local status="$2"
  local secs="$3"
  local note="$4"
  STAGE_NAMES+=("${name}")
  STAGE_STATUS+=("${status}")
  STAGE_SECONDS+=("${secs}")
  STAGE_NOTES+=("${note}")
  if [[ "${status}" == "FAIL" ]]; then
    FAILED_STAGES=$((FAILED_STAGES + 1))
  fi
}

run_stage() {
  local name="$1"
  local note="$2"
  shift 2
  printf '\n========================================================================\n'
  printf '=== CI STAGE: %s (%s)\n' "${name}" "${note}"
  printf '========================================================================\n'
  local t0 t1 elapsed rc
  t0="$(date +%s)"
  set +e
  "$@"
  rc=$?
  set -e
  t1="$(date +%s)"
  elapsed=$((t1 - t0))
  if [[ "${rc}" -eq 0 ]]; then
    printf '[CI PASS] %s (%ds)\n' "${name}" "${elapsed}"
    record_stage "${name}" "PASS" "${elapsed}" "${note}"
  else
    printf '[CI FAIL] %s (exit=%d, %ds)\n' "${name}" "${rc}" "${elapsed}" >&2
    record_stage "${name}" "FAIL" "${elapsed}" "exit=${rc}"
  fi
}

# Locate an existing FetchContent _deps directory with populated *-src trees to avoid re-cloning.
find_cached_deps_dir() {
  local candidate
  for candidate in \
    "${BUILD_PREFIX}/release/_deps" \
    "${BUILD_PREFIX}/debug/_deps" \
    "${REPO_ROOT}/build/debug/_deps" \
    "${REPO_ROOT}/build/release/_deps" \
    "${REPO_ROOT}/build/w-base/_deps"; do
    if [[ -d "${candidate}/fmt-src" && -d "${candidate}/spdlog-src" && \
          -d "${candidate}/nlohmann_json-src" && -d "${candidate}/googletest-src" ]]; then
      printf '%s' "${candidate}"
      return 0
    fi
  done
  return 1
}

cmake_configure_preset() {
  local preset="$1"
  local bdir="$2"
  local -a extra_args=()
  local deps_dir=""
  if deps_dir="$(find_cached_deps_dir)"; then
    extra_args+=(
      "-DFETCHCONTENT_SOURCE_DIR_FMT=${deps_dir}/fmt-src"
      "-DFETCHCONTENT_SOURCE_DIR_SPDLOG=${deps_dir}/spdlog-src"
      "-DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=${deps_dir}/nlohmann_json-src"
      "-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=${deps_dir}/googletest-src"
    )
  fi
  cmake -S "${REPO_ROOT}" --preset "${preset}" -B "${bdir}" "${extra_args[@]}"
}

stage_cpp_build() {
  local preset="$1"
  local bdir="$2"
  cmake_configure_preset "${preset}" "${bdir}"
  cmake --build "${bdir}" -j"${JOBS}"
}

stage_cpp_test() {
  local preset="$1"
  local bdir="$2"
  if [[ "${preset}" == "asan-ubsan" ]]; then
    ASAN_OPTIONS="detect_container_overflow=0" \
      ctest --test-dir "${bdir}" --output-on-failure --parallel "${JOBS}"
  else
    ctest --test-dir "${bdir}" --output-on-failure --parallel "${JOBS}"
  fi
}

stage_cpack_verify() {
  local bdir="$1"
  local pkg_out="${bdir}/cpack-ci"
  rm -rf "${pkg_out}"
  mkdir -p "${pkg_out}"

  (
    cd "${bdir}"
    cpack -G "DEB;TGZ" -B "${pkg_out}"
  )

  local deb_file tgz_file
  deb_file="$(find "${pkg_out}" -maxdepth 1 -name 'openpicoconnect_*.deb' -type f | head -n 1)"
  tgz_file="$(find "${pkg_out}" -maxdepth 1 -name 'openpicoconnect-*.tar.gz' -type f | head -n 1)"

  if [[ -z "${deb_file}" || ! -f "${deb_file}" ]]; then
    echo "ERROR: CPack did not produce openpicoconnect_*.deb under ${pkg_out}" >&2
    return 1
  fi
  if [[ -z "${tgz_file}" || ! -f "${tgz_file}" ]]; then
    echo "ERROR: CPack did not produce openpicoconnect-*.tar.gz under ${pkg_out}" >&2
    return 1
  fi

  local -a required_entries=(
    "bin/openpico-server"
    "bin/openpico-cli"
    "bin/openpico-connect"
    "lib/systemd/user/openpico-server.service"
    "lib/udev/rules.d/99-pico-vr.rules"
    "share/applications/openpico-connect.desktop"
    "share/icons/hicolor/scalable/apps/openpico-connect.svg"
    "share/openpicoconnect/ui/index.html"
    "share/doc/openpicoconnect/LICENSE"
  )

  local deb_listing tgz_listing entry missing=0
  deb_listing="$(dpkg-deb -c "${deb_file}")"
  tgz_listing="$(tar -tzf "${tgz_file}")"

  for entry in "${required_entries[@]}"; do
    if ! grep -Fq "${entry}" <<<"${deb_listing}"; then
      echo "ERROR: Missing '${entry}' in DEB package: ${deb_file}" >&2
      missing=1
    fi
    if ! grep -Fq "${entry}" <<<"${tgz_listing}"; then
      echo "ERROR: Missing '${entry}' in TGZ archive: ${tgz_file}" >&2
      missing=1
    fi
  done

  if [[ "${missing}" -ne 0 ]]; then
    return 1
  fi

  local deb_info deb_ctrl ctrl_missing=0
  deb_info="$(LC_ALL=C dpkg-deb -I "${deb_file}")"
  deb_ctrl="$(dpkg-deb --ctrl-tarfile "${deb_file}" | tar -t)"

  local field
  for field in \
    "Package: openpicoconnect" \
    "Version:" \
    "Architecture:" \
    "Depends:" \
    "Recommends:"; do
    if ! grep -Fq "${field}" <<<"${deb_info}"; then
      echo "ERROR: DEB control metadata missing '${field}' in ${deb_file}" >&2
      ctrl_missing=1
    fi
  done

  local ctrl_file
  for ctrl_file in "control" "postinst" "postrm"; do
    if ! grep -Eq "(^|/)${ctrl_file}$" <<<"${deb_ctrl}"; then
      echo "ERROR: DEB control archive missing '${ctrl_file}' in ${deb_file}" >&2
      ctrl_missing=1
    fi
  done

  if [[ "${ctrl_missing}" -ne 0 ]]; then
    return 1
  fi

  printf 'Verified DEB (%s, %s, control+postinst+postrm ok) & TGZ (%s, %s) with %d required payload entries.\n' \
    "$(basename "${deb_file}")" "$(du -h "${deb_file}" | awk '{print $1}')" \
    "$(basename "${tgz_file}")" "$(du -h "${tgz_file}" | awk '{print $1}')" \
    "${#required_entries[@]}"
}

stage_desktop_smoke_test() {
  local bdir="$1"
  local bin="${bdir}/apps/desktop_shell/openpico-connect"
  if [[ ! -x "${bin}" ]]; then
    echo "ERROR: openpico-connect binary not found at ${bin}" >&2
    return 1
  fi
  "${bin}" --smoke-test --ui-dir "${REPO_ROOT}/ui/dist"
}

run_ui_cmd() {
  local subcmd="$1"
  if ! command -v pnpm >/dev/null 2>&1; then
    echo "ERROR: pnpm not found in PATH" >&2
    return 1
  fi
  pnpm --dir "${REPO_ROOT}/ui" "${subcmd}"
}

TOTAL_T0="$(date +%s)"

# 1. Repository lint gate (always runs first)
run_stage "lint" "scripts/lint.sh" "${REPO_ROOT}/scripts/lint.sh"

if [[ "${MODE}" == "quick" ]]; then
  REL_DIR="${BUILD_PREFIX}/release"
  run_stage "cpp-release-build" "CMake release (-O3, -Werror)" \
    stage_cpp_build "release" "${REL_DIR}"
  if [[ "${STAGE_STATUS[-1]}" == "PASS" ]]; then
    run_stage "cpp-release-test" "CTest release suite" \
      stage_cpp_test "release" "${REL_DIR}"
  else
    record_stage "cpp-release-test" "SKIP" "0" "build failed"
  fi
  run_stage "ui-test" "pnpm --dir ui test" run_ui_cmd "test"
else
  # Full mode: Debug + Release + ASan/UBSan + TSan + full UI + CPack DEB/TGZ
  for preset in debug release asan-ubsan tsan; do
    pdir="${BUILD_PREFIX}/${preset}"
    run_stage "cpp-${preset}-build" "CMake ${preset} (-Werror)" \
      stage_cpp_build "${preset}" "${pdir}"
    if [[ "${STAGE_STATUS[-1]}" == "PASS" ]]; then
      run_stage "cpp-${preset}-test" "CTest ${preset} suite" \
        stage_cpp_test "${preset}" "${pdir}"
    else
      record_stage "cpp-${preset}-test" "SKIP" "0" "build failed"
    fi
  done

  run_stage "ui-typecheck" "pnpm --dir ui typecheck" run_ui_cmd "typecheck"
  run_stage "ui-lint" "pnpm --dir ui lint" run_ui_cmd "lint"
  run_stage "ui-format" "pnpm --dir ui format:check" run_ui_cmd "format:check"
  run_stage "ui-test" "pnpm --dir ui test" run_ui_cmd "test"
  run_stage "ui-build" "pnpm --dir ui build" run_ui_cmd "build"

  REL_DIR="${BUILD_PREFIX}/release"
  if [[ -x "${REL_DIR}/apps/desktop_shell/openpico-connect" && -f "${REPO_ROOT}/ui/dist/index.html" ]]; then
    run_stage "desktop-smoke-test" "openpico-connect --smoke-test --ui-dir ui/dist" \
      stage_desktop_smoke_test "${REL_DIR}"
  else
    record_stage "desktop-smoke-test" "SKIP" "0" "openpico-connect or ui/dist missing"
  fi

  if [[ -d "${REL_DIR}" && -f "${REPO_ROOT}/ui/dist/index.html" ]]; then
    run_stage "cpack-deb-tgz" "CPack DEB/TGZ payload & dpkg-deb -I control check" \
      stage_cpack_verify "${REL_DIR}"
  else
    record_stage "cpack-deb-tgz" "SKIP" "0" "release build or ui/dist missing"
  fi
fi

TOTAL_T1="$(date +%s)"
TOTAL_ELAPSED=$((TOTAL_T1 - TOTAL_T0))

printf '\n========================================================================\n'
printf ' OpenPICOConnect CI Summary (mode=%s, total=%ds)\n' "${MODE}" "${TOTAL_ELAPSED}"
printf '========================================================================\n'
printf '%-24s %-8s %-8s %s\n' "STAGE" "STATUS" "TIME" "DETAILS"
printf '%-24s %-8s %-8s %s\n' "------------------------" "--------" "--------" "----------------------------"
for i in "${!STAGE_NAMES[@]}"; do
  printf '%-24s %-8s %6ss  %s\n' \
    "${STAGE_NAMES[$i]}" "${STAGE_STATUS[$i]}" "${STAGE_SECONDS[$i]}" "${STAGE_NOTES[$i]}"
done
printf '========================================================================\n'

if [[ "${FAILED_STAGES}" -gt 0 ]]; then
  printf 'CI RESULT: FAILED (%d stage(s) failed)\n' "${FAILED_STAGES}" >&2
  exit 1
fi
printf 'CI RESULT: PASSED (%d stage(s) checked)\n' "${#STAGE_NAMES[@]}"
exit 0
