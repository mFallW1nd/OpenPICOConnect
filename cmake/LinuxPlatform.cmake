# Optional / feature-gated Linux platform capability discovery via pkg-config

find_package(PkgConfig QUIET)

function(_openpico_probe_pkg var_name pkg_name)
  if(PkgConfig_FOUND)
    pkg_check_modules(${var_name} QUIET IMPORTED_TARGET ${pkg_name})
  endif()
  if(${var_name}_FOUND)
    set(OPENPICO_HAS_${var_name} ON PARENT_SCOPE)
    set(OPENPICO_${var_name}_VERSION "${${var_name}_VERSION}" PARENT_SCOPE)
  else()
    set(OPENPICO_HAS_${var_name} OFF PARENT_SCOPE)
    set(OPENPICO_${var_name}_VERSION "not found" PARENT_SCOPE)
  endif()
endfunction()

# Media / GPU
_openpico_probe_pkg(VULKAN vulkan)
_openpico_probe_pkg(LIBVA libva)
_openpico_probe_pkg(LIBVA_DRM libva-drm)
_openpico_probe_pkg(LIBDRM libdrm)
_openpico_probe_pkg(GBM gbm)

# Audio
_openpico_probe_pkg(PIPEWIRE libpipewire-0.3)
_openpico_probe_pkg(PULSEAUDIO libpulse)
_openpico_probe_pkg(ALSA alsa)

# Display Capture & Input
_openpico_probe_pkg(WAYLAND wayland-client)
_openpico_probe_pkg(LIBEI libei-1.0)
_openpico_probe_pkg(LIBEVDEV libevdev)
_openpico_probe_pkg(X11 x11)
_openpico_probe_pkg(XTST xtst)
_openpico_probe_pkg(XEXT xext)
_openpico_probe_pkg(XRANDR xrandr)
_openpico_probe_pkg(XDAMAGE xdamage)

# IPC / System / Discovery / Crypto / USB
_openpico_probe_pkg(DBUS dbus-1)
_openpico_probe_pkg(GIO gio-2.0)
_openpico_probe_pkg(SYSTEMD libsystemd)
_openpico_probe_pkg(UDEV libudev)
_openpico_probe_pkg(OPENSSL openssl)
_openpico_probe_pkg(AVAHI avahi-client)
_openpico_probe_pkg(LIBUSB libusb-1.0)

# Desktop Shell (GTK3 + WebKitGTK-4.1 + Ayatana AppIndicator3)
_openpico_probe_pkg(GTK3 gtk+-3.0)
_openpico_probe_pkg(WEBKITGTK webkit2gtk-4.1)
_openpico_probe_pkg(APPINDICATOR ayatana-appindicator3-0.1)

if(OPENPICO_HAS_GTK3 AND OPENPICO_HAS_WEBKITGTK AND OPENPICO_HAS_APPINDICATOR)
  set(OPENPICO_HAS_DESKTOP_SHELL_DEPS ON)
else()
  set(OPENPICO_HAS_DESKTOP_SHELL_DEPS OFF)
endif()

message(STATUS "=== OpenPICOConnect Linux Platform Capabilities ===")
message(STATUS "  GPU / Media : Vulkan=${OPENPICO_VULKAN_VERSION} | VA-API=${OPENPICO_LIBVA_VERSION} | DRM=${OPENPICO_LIBDRM_VERSION} | GBM=${OPENPICO_GBM_VERSION}")
message(STATUS "  Audio       : PipeWire=${OPENPICO_PIPEWIRE_VERSION} | Pulse=${OPENPICO_PULSEAUDIO_VERSION} | ALSA=${OPENPICO_ALSA_VERSION}")
message(STATUS "  Wayland/X11 : Wayland=${OPENPICO_WAYLAND_VERSION} | libei=${OPENPICO_LIBEI_VERSION} | libevdev=${OPENPICO_LIBEVDEV_VERSION} | X11=${OPENPICO_X11_VERSION} (XTest=${OPENPICO_XTST_VERSION}, XRandR=${OPENPICO_XRANDR_VERSION}, XDamage=${OPENPICO_XDAMAGE_VERSION})")
message(STATUS "  System/Net  : DBus=${OPENPICO_DBUS_VERSION} | GIO=${OPENPICO_GIO_VERSION} | systemd=${OPENPICO_SYSTEMD_VERSION} | udev=${OPENPICO_UDEV_VERSION} | OpenSSL=${OPENPICO_OPENSSL_VERSION}")
message(STATUS "  Optional    : libusb-1.0=${OPENPICO_LIBUSB_VERSION} (runtime dlopen supported) | Avahi=${OPENPICO_AVAHI_VERSION} (D-Bus supported)")
message(STATUS "  Desktop UI  : GTK3=${OPENPICO_GTK3_VERSION} | WebKitGTK-4.1=${OPENPICO_WEBKITGTK_VERSION} | AppIndicator3=${OPENPICO_APPINDICATOR_VERSION}")
