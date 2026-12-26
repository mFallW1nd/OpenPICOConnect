#!/bin/sh
set -e

if command -v ldconfig >/dev/null 2>&1; then
  ldconfig >/dev/null 2>&1 || true
fi

if [ "${1:-0}" -eq 0 ] 2>/dev/null; then
  if command -v udevadm >/dev/null 2>&1; then
    udevadm control --reload-rules >/dev/null 2>&1 || true
    udevadm trigger --subsystem-match=usb >/dev/null 2>&1 || true
    udevadm trigger --subsystem-match=misc --sysname-match=uinput >/dev/null 2>&1 || true
  fi
  if command -v update-desktop-database >/dev/null 2>&1; then
    for d in /usr/share/applications /usr/local/share/applications; do
      [ -d "$d" ] && update-desktop-database -q "$d" >/dev/null 2>&1 || true
    done
  fi
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    for d in /usr/share/icons/hicolor /usr/local/share/icons/hicolor; do
      [ -d "$d" ] && gtk-update-icon-cache -q -f -t "$d" >/dev/null 2>&1 || true
    done
  fi
  if [ -d /run/systemd/system ]; then
    echo "OpenPICOConnect removed. If openpico-server.service was enabled for your user, run:"
    echo "  systemctl --user disable --now openpico-server.service && systemctl --user daemon-reload"
  fi
fi

exit 0
