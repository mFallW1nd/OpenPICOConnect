#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect Linux system integration installer.
# Installs udev rules (rootless USB access for all 30 PICO VID/PIDs),
# systemd --user daemon unit, desktop entry, and SVG icon.

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PACKAGING_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

DRY_RUN=0
INSTALL_UDEV=1
INSTALL_USER_FILES=1
ENABLE_SYSTEMD=1
if [[ "${SCRIPT_DIR}" == */share/openpicoconnect/scripts ]]; then
  PREFIX="$(cd -- "${SCRIPT_DIR}/../../.." && pwd)"
else
  PREFIX="/usr/local"
fi
BUILD_DIR=""

usage() {
  cat <<'EOF'
Usage: install-system-integration.sh [OPTIONS]

Install OpenPICOConnect Linux integration (udev rules, systemd --user unit,
desktop launcher, and application icon).

Options:
  --prefix <dir>      Binary install prefix used in unit/desktop files (default: /usr/local)
  --build-dir <dir>   Optional CMake build directory containing pre-configured .service/.desktop
  --dry-run           Print planned commands without modifying the system
  --no-udev           Skip installing /etc/udev/rules.d/99-pico-vr.rules
  --no-user           Skip installing user systemd unit, .desktop file, and icon
  --no-enable         Install systemd unit without running `systemctl --user enable --now`
  -h, --help          Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      [[ $# -ge 2 ]] || { echo "Error: --prefix requires a value" >&2; exit 2; }
      PREFIX="$2"
      shift 2
      ;;
    --build-dir)
      [[ $# -ge 2 ]] || { echo "Error: --build-dir requires a value" >&2; exit 2; }
      BUILD_DIR="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --no-udev)
      INSTALL_UDEV=0
      shift
      ;;
    --no-user)
      INSTALL_USER_FILES=0
      shift
      ;;
    --no-enable)
      ENABLE_SYSTEMD=0
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Error: unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '[dry-run]'
    printf ' %q' "$@"
    printf '\n'
  else
    "$@"
  fi
}

render_template() {
  local src="$1"
  local dst="$2"
  local bindir="${PREFIX%/}/bin"
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '[dry-run] render %q -> %q (@CMAKE_INSTALL_FULL_BINDIR@=%q)\n' "${src}" "${dst}" "${bindir}"
    return 0
  fi
  mkdir -p -- "$(dirname -- "${dst}")"
  sed "s|@CMAKE_INSTALL_FULL_BINDIR@|${bindir}|g" "${src}" > "${dst}"
}

UDEV_SRC="${PACKAGING_DIR}/udev/99-pico-vr.rules"
MODULES_LOAD_SRC="${PACKAGING_DIR}/modules-load/openpico-uinput.conf"
SERVICE_TMPL="${PACKAGING_DIR}/systemd/openpico-server.service.in"
DESKTOP_TMPL="${PACKAGING_DIR}/desktop/openpico-connect.desktop.in"
ICON_SRC="${PACKAGING_DIR}/icons/openpico-connect.svg"

# Fallback paths when run from an installed datadir layout
if [[ ! -f "${UDEV_SRC}" && -f "${PREFIX%/}/lib/udev/rules.d/99-pico-vr.rules" ]]; then
  UDEV_SRC="${PREFIX%/}/lib/udev/rules.d/99-pico-vr.rules"
fi
if [[ ! -f "${MODULES_LOAD_SRC}" && -f "${PREFIX%/}/lib/modules-load.d/openpico-uinput.conf" ]]; then
  MODULES_LOAD_SRC="${PREFIX%/}/lib/modules-load.d/openpico-uinput.conf"
fi
if [[ ! -f "${ICON_SRC}" && -f "${PREFIX%/}/share/icons/hicolor/scalable/apps/openpico-connect.svg" ]]; then
  ICON_SRC="${PREFIX%/}/share/icons/hicolor/scalable/apps/openpico-connect.svg"
fi

# ------------------------------------------------------------------------------
# 1. System udev rules (/etc/udev/rules.d/99-pico-vr.rules) & uinput autoload
# ------------------------------------------------------------------------------
if [[ "${INSTALL_UDEV}" -eq 1 ]]; then
  if [[ ! -f "${UDEV_SRC}" ]]; then
    echo "Error: udev rules not found at ${UDEV_SRC}" >&2
    exit 1
  fi
  UDEV_DST="/etc/udev/rules.d/99-pico-vr.rules"
  SYSTEM_PKG_UDEV="/usr/lib/udev/rules.d/99-pico-vr.rules"
  MODULES_LOAD_DST="/etc/modules-load.d/openpico-uinput.conf"
  SYSTEM_PKG_MODULES_LOAD="/usr/lib/modules-load.d/openpico-uinput.conf"

  if [[ "${EUID}" -eq 0 ]]; then
    if [[ -f "${SYSTEM_PKG_UDEV}" && ! -f "${UDEV_DST}" ]]; then
      echo "Note: ${SYSTEM_PKG_UDEV} already installed by package; skipping duplicate ${UDEV_DST}."
    else
      run_cmd install -Dm644 "${UDEV_SRC}" "${UDEV_DST}"
    fi
    if [[ -f "${MODULES_LOAD_SRC}" ]]; then
      if [[ -f "${SYSTEM_PKG_MODULES_LOAD}" && ! -f "${MODULES_LOAD_DST}" ]]; then
        echo "Note: ${SYSTEM_PKG_MODULES_LOAD} already installed by package; skipping duplicate ${MODULES_LOAD_DST}."
      else
        run_cmd install -Dm644 "${MODULES_LOAD_SRC}" "${MODULES_LOAD_DST}"
      fi
    fi
    if command -v modprobe >/dev/null 2>&1; then
      run_cmd modprobe uinput || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
      run_cmd udevadm control --reload-rules
      run_cmd udevadm trigger --subsystem-match=usb
      run_cmd udevadm trigger --subsystem-match=misc --sysname-match=uinput
    fi
  elif command -v sudo >/dev/null 2>&1; then
    if [[ -f "${SYSTEM_PKG_UDEV}" && ! -f "${UDEV_DST}" ]]; then
      echo "Note: ${SYSTEM_PKG_UDEV} already installed by package; skipping duplicate ${UDEV_DST}."
    else
      run_cmd sudo install -Dm644 "${UDEV_SRC}" "${UDEV_DST}"
    fi
    if [[ -f "${MODULES_LOAD_SRC}" ]]; then
      if [[ -f "${SYSTEM_PKG_MODULES_LOAD}" && ! -f "${MODULES_LOAD_DST}" ]]; then
        echo "Note: ${SYSTEM_PKG_MODULES_LOAD} already installed by package; skipping duplicate ${MODULES_LOAD_DST}."
      else
        run_cmd sudo install -Dm644 "${MODULES_LOAD_SRC}" "${MODULES_LOAD_DST}"
      fi
    fi
    if command -v modprobe >/dev/null 2>&1; then
      run_cmd sudo modprobe uinput || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
      run_cmd sudo udevadm control --reload-rules
      run_cmd sudo udevadm trigger --subsystem-match=usb
      run_cmd sudo udevadm trigger --subsystem-match=misc --sysname-match=uinput
    fi
  else
    echo "Warning: neither root nor sudo available; install udev/modules-load rules manually:" >&2
    echo "  install -Dm644 '${UDEV_SRC}' '${UDEV_DST}'" >&2
    if [[ -f "${MODULES_LOAD_SRC}" ]]; then
      echo "  install -Dm644 '${MODULES_LOAD_SRC}' '${MODULES_LOAD_DST}'" >&2
    fi
    echo "  modprobe uinput && udevadm control --reload-rules && udevadm trigger --subsystem-match=usb" >&2
  fi
fi

# ------------------------------------------------------------------------------
# 2. User-session systemd unit, desktop entry & SVG icon
# ------------------------------------------------------------------------------
if [[ "${INSTALL_USER_FILES}" -eq 1 ]]; then
  XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"
  XDG_DATA_HOME="${XDG_DATA_HOME:-${HOME}/.local/share}"

  USER_UNIT_DIR="${XDG_CONFIG_HOME}/systemd/user"
  USER_APPS_DIR="${XDG_DATA_HOME}/applications"
  USER_ICON_DIR="${XDG_DATA_HOME}/icons/hicolor/scalable/apps"

  USER_UNIT_DST="${USER_UNIT_DIR}/openpico-server.service"
  USER_DESKTOP_DST="${USER_APPS_DIR}/openpico-connect.desktop"
  USER_ICON_DST="${USER_ICON_DIR}/openpico-connect.svg"

  if [[ "${PREFIX%/}" == "/usr" && -f "/usr/lib/systemd/user/openpico-server.service" ]]; then
    echo "Note: /usr/lib/systemd/user/openpico-server.service already installed; skipping user shadow copy."
  elif [[ -n "${BUILD_DIR}" && -f "${BUILD_DIR}/packaging/openpico-server.service" ]]; then
    run_cmd install -Dm644 "${BUILD_DIR}/packaging/openpico-server.service" "${USER_UNIT_DST}"
  elif [[ -f "${SERVICE_TMPL}" ]]; then
    render_template "${SERVICE_TMPL}" "${USER_UNIT_DST}"
    run_cmd chmod 0644 "${USER_UNIT_DST}"
  elif [[ -f "${PREFIX%/}/lib/systemd/user/openpico-server.service" ]]; then
    run_cmd install -Dm644 "${PREFIX%/}/lib/systemd/user/openpico-server.service" "${USER_UNIT_DST}"
  else
    echo "Error: openpico-server.service template not found" >&2
    exit 1
  fi

  if [[ "${PREFIX%/}" == "/usr" && -f "/usr/share/applications/openpico-connect.desktop" ]]; then
    echo "Note: /usr/share/applications/openpico-connect.desktop already installed; skipping user shadow copy."
  elif [[ -n "${BUILD_DIR}" && -f "${BUILD_DIR}/packaging/openpico-connect.desktop" ]]; then
    run_cmd install -Dm644 "${BUILD_DIR}/packaging/openpico-connect.desktop" "${USER_DESKTOP_DST}"
  elif [[ -f "${DESKTOP_TMPL}" ]]; then
    render_template "${DESKTOP_TMPL}" "${USER_DESKTOP_DST}"
    run_cmd chmod 0644 "${USER_DESKTOP_DST}"
  elif [[ -f "${PREFIX%/}/share/applications/openpico-connect.desktop" ]]; then
    run_cmd install -Dm644 "${PREFIX%/}/share/applications/openpico-connect.desktop" "${USER_DESKTOP_DST}"
  else
    echo "Error: openpico-connect.desktop template not found" >&2
    exit 1
  fi

  if [[ "${PREFIX%/}" == "/usr" && -f "/usr/share/icons/hicolor/scalable/apps/openpico-connect.svg" ]]; then
    echo "Note: system icon already installed; skipping user shadow copy."
  elif [[ -f "${ICON_SRC}" ]]; then
    run_cmd install -Dm644 "${ICON_SRC}" "${USER_ICON_DST}"
  fi

  if command -v update-desktop-database >/dev/null 2>&1; then
    run_cmd update-desktop-database "${USER_APPS_DIR}"
  fi
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    run_cmd gtk-update-icon-cache -f -t "${XDG_DATA_HOME}/icons/hicolor"
  fi

  if command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
    run_cmd systemctl --user daemon-reload
    if [[ "${ENABLE_SYSTEMD}" -eq 1 ]]; then
      run_cmd systemctl --user enable --now openpico-server.service
    fi
  elif command -v systemctl >/dev/null 2>&1; then
    echo "Note: systemd is not active (/run/systemd/system missing); skipping systemctl --user."
  fi
fi

echo "OpenPICOConnect system integration complete."
