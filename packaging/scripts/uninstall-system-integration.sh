#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect Linux system integration uninstaller.
# Disables/removes user systemd unit, desktop launcher, icon, and udev rules.

DRY_RUN=0
REMOVE_UDEV=1
REMOVE_USER_FILES=1

usage() {
  cat <<'EOF'
Usage: uninstall-system-integration.sh [OPTIONS]

Remove OpenPICOConnect Linux integration (udev rules, systemd --user unit,
desktop launcher, and application icon).

Options:
  --dry-run      Print planned commands without modifying the system
  --no-udev      Keep /etc/udev/rules.d/99-pico-vr.rules
  --no-user      Keep user systemd unit, .desktop file, and icon
  -h, --help     Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --no-udev)
      REMOVE_UDEV=0
      shift
      ;;
    --no-user)
      REMOVE_USER_FILES=0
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

# ------------------------------------------------------------------------------
# 1. Disable & remove user systemd unit, desktop entry & icon
# ------------------------------------------------------------------------------
if [[ "${REMOVE_USER_FILES}" -eq 1 ]]; then
  XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"
  XDG_DATA_HOME="${XDG_DATA_HOME:-${HOME}/.local/share}"

  USER_UNIT_DST="${XDG_CONFIG_HOME}/systemd/user/openpico-server.service"
  USER_AUTOSTART_DST="${XDG_CONFIG_HOME}/autostart/openpico-connect.desktop"
  USER_APPS_DIR="${XDG_DATA_HOME}/applications"
  USER_DESKTOP_DST="${USER_APPS_DIR}/openpico-connect.desktop"
  USER_ICON_DST="${XDG_DATA_HOME}/icons/hicolor/scalable/apps/openpico-connect.svg"

  if command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
    run_cmd systemctl --user disable --now openpico-server.service || true
  fi

  run_cmd rm -f -- "${USER_UNIT_DST}" "${USER_AUTOSTART_DST}" "${USER_DESKTOP_DST}" "${USER_ICON_DST}"

  if command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]; then
    run_cmd systemctl --user daemon-reload || true
  fi
  if command -v update-desktop-database >/dev/null 2>&1 && [[ -d "${USER_APPS_DIR}" ]]; then
    run_cmd update-desktop-database "${USER_APPS_DIR}" || true
  fi
  if command -v gtk-update-icon-cache >/dev/null 2>&1 && [[ -d "${XDG_DATA_HOME}/icons/hicolor" ]]; then
    run_cmd gtk-update-icon-cache -f -t "${XDG_DATA_HOME}/icons/hicolor" || true
  fi
fi

# ------------------------------------------------------------------------------
# 2. Remove system udev rules & modules-load.d config
# ------------------------------------------------------------------------------
if [[ "${REMOVE_UDEV}" -eq 1 ]]; then
  UDEV_DST="/etc/udev/rules.d/99-pico-vr.rules"
  MODULES_LOAD_DST="/etc/modules-load.d/openpico-uinput.conf"
  if [[ "${EUID}" -eq 0 ]]; then
    run_cmd rm -f -- "${UDEV_DST}" "${MODULES_LOAD_DST}"
    if command -v udevadm >/dev/null 2>&1; then
      run_cmd udevadm control --reload-rules
      run_cmd udevadm trigger --subsystem-match=usb
      run_cmd udevadm trigger --subsystem-match=misc --sysname-match=uinput
    fi
  elif command -v sudo >/dev/null 2>&1; then
    run_cmd sudo rm -f -- "${UDEV_DST}" "${MODULES_LOAD_DST}"
    if command -v udevadm >/dev/null 2>&1; then
      run_cmd sudo udevadm control --reload-rules
      run_cmd sudo udevadm trigger --subsystem-match=usb
      run_cmd sudo udevadm trigger --subsystem-match=misc --sysname-match=uinput
    fi
  else
    echo "Warning: neither root nor sudo available; remove udev/modules-load files manually:" >&2
    echo "  rm -f '${UDEV_DST}' '${MODULES_LOAD_DST}' && udevadm control --reload-rules" >&2
  fi
fi

echo "OpenPICOConnect system integration removed."
