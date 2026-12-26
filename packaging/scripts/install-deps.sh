#!/usr/bin/env bash
set -euo pipefail

# OpenPICOConnect universal Linux dependency installer.
# Supports Debian/Ubuntu/Mint/Pop!_OS (apt), Fedora/RHEL (dnf),
# Arch/CachyOS/EndeavourOS/SteamOS (pacman), and openSUSE (zypper).

MODE="build"
DISTRO="auto"
DRY_RUN=0
ASSUME_YES=0

usage() {
  cat <<'EOF'
Usage: install-deps.sh [OPTIONS]

Install OpenPICOConnect Linux build or runtime dependencies across
Debian/Ubuntu (apt), Fedora/RHEL (dnf), Arch/CachyOS (pacman), and
openSUSE (zypper).

Options:
  --mode <build|runtime>                 Dependency set to install (default: build)
  --distro <auto|apt|dnf|pacman|zypper>  Override package manager detection (default: auto)
  --dry-run                              Print planned package commands without executing
  -y, --yes                              Run package manager non-interactively
  -h, --help                             Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      [[ $# -ge 2 ]] || { echo "Error: --mode requires a value (build or runtime)" >&2; exit 2; }
      MODE="$2"
      shift 2
      ;;
    --distro)
      [[ $# -ge 2 ]] || { echo "Error: --distro requires a value" >&2; exit 2; }
      DISTRO="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -y|--yes)
      ASSUME_YES=1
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

case "${MODE}" in
  build|runtime) ;;
  *)
    echo "Error: unsupported --mode '${MODE}' (expected: build or runtime)" >&2
    exit 2
    ;;
esac

if [[ "${DISTRO}" == "auto" ]]; then
  if command -v apt-get >/dev/null 2>&1; then
    DISTRO="apt"
  elif command -v dnf >/dev/null 2>&1; then
    DISTRO="dnf"
  elif command -v pacman >/dev/null 2>&1; then
    DISTRO="pacman"
  elif command -v zypper >/dev/null 2>&1; then
    DISTRO="zypper"
  else
    echo "Error: unsupported Linux package manager (expected apt-get, dnf, pacman, or zypper)." >&2
    echo "Pass --distro <apt|dnf|pacman|zypper> --dry-run to view equivalent package names." >&2
    exit 1
  fi
fi

SUDO_PREFIX=()
if [[ "${EUID}" -ne 0 ]]; then
  if command -v sudo >/dev/null 2>&1; then
    SUDO_PREFIX=(sudo)
  elif [[ "${DRY_RUN}" -eq 0 ]]; then
    echo "Error: installing system packages requires root privileges (sudo not found)." >&2
    exit 1
  else
    SUDO_PREFIX=(sudo)
  fi
fi

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '[dry-run]'
    printf ' %q' "$@"
    printf '\n'
  else
    "$@"
  fi
}

PKGS=()
case "${DISTRO}" in
  apt)
    if [[ "${MODE}" == "runtime" ]]; then
      PKGS=(
        pipewire
        wireplumber
        avahi-daemon
        xdg-desktop-portal
        libusb-1.0-0
        wl-clipboard
        xclip
        xsel
        libva-drm2
        libgtk-3-0
        libwebkit2gtk-4.1-0
        libayatana-appindicator3-1
        libei1
        libevdev2
        ffmpeg
      )
    else
      PKGS=(
        build-essential
        cmake
        ninja-build
        pkg-config
        ccache
        dpkg-dev
        file
        xvfb
        xauth
        desktop-file-utils
        udev
        zlib1g-dev
        libboost-dev
        libprotobuf-dev
        protobuf-compiler
        libpipewire-0.3-dev
        libpulse-dev
        libasound2-dev
        libvulkan-dev
        libva-dev
        libdrm-dev
        libgbm-dev
        libwayland-dev
        wayland-protocols
        libei-dev
        libevdev-dev
        libx11-dev
        libxtst-dev
        libxext-dev
        libxrandr-dev
        libxdamage-dev
        libglib2.0-dev
        libdbus-1-dev
        libsystemd-dev
        libudev-dev
        libssl-dev
        libgtk-3-dev
        libwebkit2gtk-4.1-dev
        libayatana-appindicator3-dev
        libusb-1.0-0-dev
        libavahi-client-dev
        wl-clipboard
        xclip
        xsel
        ffmpeg
      )
      if command -v apt-cache >/dev/null 2>&1 && apt-cache show g++-14 >/dev/null 2>&1; then
        PKGS=(gcc-14 g++-14 "${PKGS[@]}")
      fi
    fi
    run_cmd "${SUDO_PREFIX[@]}" apt-get update
    APT_FLAGS=(install --no-install-recommends)
    if [[ "${ASSUME_YES}" -eq 1 ]]; then
      APT_FLAGS+=(-y)
    fi
    run_cmd "${SUDO_PREFIX[@]}" apt-get "${APT_FLAGS[@]}" "${PKGS[@]}"
    ;;

  dnf)
    if [[ "${MODE}" == "runtime" ]]; then
      PKGS=(
        pipewire
        wireplumber
        avahi
        xdg-desktop-portal
        libusb1
        wl-clipboard
        xclip
        xsel
        libva
        gtk3
        webkit2gtk4.1
        libayatana-appindicator-gtk3
        libei
        libevdev
        ffmpeg-free
      )
    else
      PKGS=(
        gcc-c++
        cmake
        ninja-build
        pkgconf-pkg-config
        ccache
        rpm-build
        file
        desktop-file-utils
        zlib-devel
        boost-devel
        protobuf-devel
        protobuf-compiler
        abseil-cpp-devel
        pipewire-devel
        pulseaudio-libs-devel
        alsa-lib-devel
        vulkan-headers
        vulkan-loader-devel
        libva-devel
        libdrm-devel
        mesa-libgbm-devel
        wayland-devel
        wayland-protocols-devel
        libei-devel
        libevdev-devel
        libX11-devel
        libXtst-devel
        libXext-devel
        libXrandr-devel
        libXdamage-devel
        glib2-devel
        dbus-devel
        systemd-devel
        openssl-devel
        gtk3-devel
        webkit2gtk4.1-devel
        libayatana-appindicator-gtk3-devel
        libusb1-devel
        avahi-devel
        xorg-x11-server-Xvfb
        xorg-x11-xauth
        wl-clipboard
        xclip
        xsel
        ffmpeg-free
      )
    fi
    DNF_FLAGS=(install)
    if [[ "${ASSUME_YES}" -eq 1 ]]; then
      DNF_FLAGS+=(-y)
    fi
    run_cmd "${SUDO_PREFIX[@]}" dnf "${DNF_FLAGS[@]}" "${PKGS[@]}"
    ;;

  pacman)
    if [[ "${MODE}" == "runtime" ]]; then
      PKGS=(
        pipewire
        wireplumber
        avahi
        xdg-desktop-portal
        libusb
        wl-clipboard
        xclip
        xsel
        libva
        libdrm
        gtk3
        webkit2gtk-4.1
        libayatana-appindicator
        libei
        libevdev
        ffmpeg
      )
    else
      PKGS=(
        base-devel
        cmake
        ninja
        pkgconf
        ccache
        desktop-file-utils
        zlib
        boost
        protobuf
        abseil-cpp
        pipewire
        libpulse
        alsa-lib
        vulkan-headers
        vulkan-icd-loader
        libva
        libdrm
        mesa
        wayland
        wayland-protocols
        libei
        libevdev
        libx11
        libxtst
        libxext
        libxrandr
        libxdamage
        glib2
        dbus
        systemd-libs
        openssl
        gtk3
        webkit2gtk-4.1
        libayatana-appindicator
        libusb
        avahi
        xorg-server-xvfb
        xorg-xauth
        wl-clipboard
        xclip
        xsel
        ffmpeg
      )
    fi
    PACMAN_FLAGS=(-S --needed)
    if [[ "${ASSUME_YES}" -eq 1 ]]; then
      PACMAN_FLAGS+=(--noconfirm)
    fi
    run_cmd "${SUDO_PREFIX[@]}" pacman "${PACMAN_FLAGS[@]}" "${PKGS[@]}"
    ;;

  zypper)
    if [[ "${MODE}" == "runtime" ]]; then
      PKGS=(
        pipewire
        wireplumber
        avahi
        xdg-desktop-portal
        libusb-1_0-0
        wl-clipboard
        xclip
        xsel
        libva2
        gtk3
        webkit2gtk3
        libayatana-appindicator3-1
        libei1
        libevdev2
      )
    else
      PKGS=(
        gcc-c++
        cmake
        ninja
        pkg-config
        ccache
        rpm-build
        desktop-file-utils
        zlib-devel
        boost-devel
        protobuf-devel
        abseil-cpp-devel
        pipewire-devel
        libpulse-devel
        alsa-devel
        vulkan-headers
        vulkan-devel
        libva-devel
        libdrm-devel
        Mesa-libGBM-devel
        wayland-devel
        wayland-protocols-devel
        libei-devel
        libevdev-devel
        libX11-devel
        libXtst-devel
        libXext-devel
        libXrandr-devel
        libXdamage-devel
        glib2-devel
        dbus-1-devel
        systemd-devel
        libopenssl-devel
        gtk3-devel
        webkit2gtk3-devel
        libayatana-appindicator3-devel
        libusb-1_0-devel
        libavahi-devel
        xorg-x11-server-extra
        wl-clipboard
        xclip
        xsel
      )
    fi
    ZYPPER_FLAGS=()
    if [[ "${ASSUME_YES}" -eq 1 ]]; then
      ZYPPER_FLAGS+=(--non-interactive)
    fi
    ZYPPER_FLAGS+=(install)
    run_cmd "${SUDO_PREFIX[@]}" zypper "${ZYPPER_FLAGS[@]}" "${PKGS[@]}"
    ;;

  *)
    echo "Error: unsupported --distro '${DISTRO}' (expected: auto, apt, dnf, pacman, or zypper)" >&2
    exit 2
    ;;
esac

echo "OpenPICOConnect dependencies (${DISTRO}, mode=${MODE}) ready."
