#!/bin/sh
set -e

if command -v modprobe >/dev/null 2>&1; then
  modprobe uinput >/dev/null 2>&1 || true
fi
if command -v ldconfig >/dev/null 2>&1; then
  ldconfig >/dev/null 2>&1 || true
fi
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
  echo "OpenPICOConnect installed. To enable/start the user daemon:"
  echo "  systemctl --user daemon-reload && systemctl --user enable --now openpico-server.service"
else
  echo "OpenPICOConnect installed. Start the streaming daemon with: openpico-server"
fi

exit 0
