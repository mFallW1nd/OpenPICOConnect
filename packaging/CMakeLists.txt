# OpenPICOConnect Linux packaging, install rules & CPack configuration (.deb, .rpm, .tar.gz)

include(GNUInstallDirs)

# Multiarch-independent standard Linux systemd/udev/modules-load paths (avoid lib/x86_64-linux-gnu)
set(OPENPICO_INSTALL_SYSTEMD_USER_UNITDIR "lib/systemd/user"
    CACHE STRING "Install directory for systemd user units (relative to prefix)")
set(OPENPICO_INSTALL_UDEV_RULESDIR "lib/udev/rules.d"
    CACHE STRING "Install directory for udev rules (relative to prefix)")
set(OPENPICO_INSTALL_MODULES_LOAD_DIR "lib/modules-load.d"
    CACHE STRING "Install directory for kernel modules-load.d configs (relative to prefix)")

# ------------------------------------------------------------------------------
# 1. Configure templated systemd user unit & desktop launcher
# ------------------------------------------------------------------------------
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/systemd/openpico-server.service.in"
  "${CMAKE_CURRENT_BINARY_DIR}/openpico-server.service"
  @ONLY
)

configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/desktop/openpico-connect.desktop.in"
  "${CMAKE_CURRENT_BINARY_DIR}/openpico-connect.desktop"
  @ONLY
)

# ------------------------------------------------------------------------------
# 2. Install executables & shared libraries
# ------------------------------------------------------------------------------
set(_openpico_runtime_bins)
foreach(_bin openpico-server openpico-cli openpico-connect)
  if(TARGET ${_bin})
    list(APPEND _openpico_runtime_bins ${_bin})
  endif()
endforeach()

if(_openpico_runtime_bins)
  install(TARGETS ${_openpico_runtime_bins}
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
endif()

# Install shared runtime libraries (automatically ships libopenpico_connect_core.so
# once built as SHARED, without shipping internal static archives in runtime packages).
foreach(_lib
  openpico_connect_core
  openpico_capture_core
  openpico_base
  openpico_common
  openpico_protocol
  openpico_media
  openpico_client_sdk
)
  if(TARGET ${_lib})
    get_target_property(_lib_type ${_lib} TYPE)
    if(_lib_type STREQUAL "SHARED_LIBRARY")
      install(TARGETS ${_lib}
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
      )
    endif()
  endif()
endforeach()

# ------------------------------------------------------------------------------
# 3. Install Linux system integration assets (systemd, udev, modules-load, .desktop, icon)
# ------------------------------------------------------------------------------
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/openpico-server.service"
  DESTINATION "${OPENPICO_INSTALL_SYSTEMD_USER_UNITDIR}"
)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/udev/99-pico-vr.rules"
  DESTINATION "${OPENPICO_INSTALL_UDEV_RULESDIR}"
)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/modules-load/openpico-uinput.conf"
  DESTINATION "${OPENPICO_INSTALL_MODULES_LOAD_DIR}"
)

install(FILES "${CMAKE_CURRENT_BINARY_DIR}/openpico-connect.desktop"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/icons/openpico-connect.svg"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
)

install(PROGRAMS
  "${CMAKE_CURRENT_SOURCE_DIR}/scripts/install-deps.sh"
  "${CMAKE_CURRENT_SOURCE_DIR}/scripts/install-system-integration.sh"
  "${CMAKE_CURRENT_SOURCE_DIR}/scripts/uninstall-system-integration.sh"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/openpicoconnect/scripts"
)

if(EXISTS "${PROJECT_SOURCE_DIR}/LICENSE")
  install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/openpicoconnect"
  )
endif()

# Install native Linux SteamVR Direct-Mode driver bundle (`driver_openpico_linux`)
if(TARGET driver_openpico_linux)
  install(TARGETS driver_openpico_linux
    LIBRARY DESTINATION "${CMAKE_INSTALL_DATADIR}/openpicoconnect/steamvr/driver_openpico_linux/bin/linux64"
  )
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/steamvr_driver/resources/driver.vrdrivermanifest")
  install(FILES "${PROJECT_SOURCE_DIR}/steamvr_driver/resources/driver.vrdrivermanifest"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/openpicoconnect/steamvr/driver_openpico_linux"
  )
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/steamvr_driver/resources/input/pico_controller_profile.json")
  install(FILES "${PROJECT_SOURCE_DIR}/steamvr_driver/resources/input/pico_controller_profile.json"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/openpicoconnect/steamvr/driver_openpico_linux/resources/input"
  )
endif()

# Install built static frontend UI assets when ui/dist is present
install(DIRECTORY "${PROJECT_SOURCE_DIR}/ui/dist/"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/openpicoconnect/ui"
  OPTIONAL
)

# ------------------------------------------------------------------------------
# 4. CPack packaging (.deb, .rpm via `cpack -G RPM`, and .tar.gz portable archive)
# ------------------------------------------------------------------------------
set(CPACK_PACKAGE_NAME "openpicoconnect")
set(CPACK_PACKAGE_VENDOR "OpenPICOConnect Contributors")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
set(CPACK_PACKAGE_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
set(CPACK_PACKAGE_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
set(CPACK_PACKAGE_CONTACT "OpenPICOConnect Maintainers <maintainers@openpicoconnect.org>")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/mFallW1nd/OpenPICOConnect")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
  "Native Linux host for PICO Space Pro (PICO 4 Ultra / PICO 4 wire-compatible)"
)
string(CONCAT CPACK_PACKAGE_DESCRIPTION
  "OpenPICOConnect is an open-source (Apache-2.0), wire-compatible Linux host\n"
  "for PICO Space Pro (and PICO 4 Ultra / PICO 4 / PICO Neo3, PICO Connect\n"
  "v20.6.7) featuring Wayland/PipeWire/X11 desktop streaming, Wayland virtual\n"
  "displays & PCH (InputCapture + libei), HDR10 HEVC Main10 and AV1 hardware\n"
  "encoding (NVENC, VA-API), native SteamVR Linux direct-mode driver, VRCFT\n"
  "OSC/OSCQuery face & eye tracking, DP-VR direct mode (wp_drm_lease_v1 /\n"
  "VK_KHR_display), virtual PipeWire audio, uinput Smart Type input, and\n"
  "Wi-Fi/USB headsets."
)
if(EXISTS "${PROJECT_SOURCE_DIR}/LICENSE")
  set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")
endif()

set(CPACK_GENERATOR "DEB;TGZ")
# Keep package install prefix aligned with @CMAKE_INSTALL_FULL_BINDIR@ in configured
# .service/.desktop files. For distro .deb builds, pass -DCMAKE_INSTALL_PREFIX=/usr.
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_STRIP_FILES ON)

# Debian / Ubuntu (.deb) metadata
set(CPACK_DEBIAN_PACKAGE_NAME "openpicoconnect")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
set(CPACK_DEBIAN_PACKAGE_SECTION "net")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS
  "pipewire, wireplumber, avahi-daemon, xdg-desktop-portal, libusb-1.0-0, wl-clipboard, xclip"
)
set(CPACK_DEBIAN_PACKAGE_SUGGESTS
  "libva-drm2, mesa-vulkan-drivers, xsel, ffmpeg"
)
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
  "${CMAKE_CURRENT_SOURCE_DIR}/debian/postinst;${CMAKE_CURRENT_SOURCE_DIR}/debian/postrm"
)

# RPM (.rpm for Fedora / RHEL / openSUSE) metadata — generate with `cpack -G RPM`
set(CPACK_RPM_PACKAGE_NAME "openpicoconnect")
set(CPACK_RPM_PACKAGE_LICENSE "Apache-2.0")
set(CPACK_RPM_PACKAGE_GROUP "Applications/Internet")
set(CPACK_RPM_PACKAGE_SUMMARY "${CPACK_PACKAGE_DESCRIPTION_SUMMARY}")
set(CPACK_RPM_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
set(CPACK_RPM_PACKAGE_URL "${CPACK_PACKAGE_HOMEPAGE_URL}")
set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_RPM_PACKAGE_AUTOREQ ON)
set(CPACK_RPM_PACKAGE_RECOMMENDS
  "pipewire, wireplumber, avahi, xdg-desktop-portal, libusb1, wl-clipboard, xclip"
)
set(CPACK_RPM_PACKAGE_SUGGESTS
  "libva, mesa-va-drivers, xsel, ffmpeg-free"
)
set(CPACK_RPM_POST_INSTALL_SCRIPT_FILE
  "${CMAKE_CURRENT_SOURCE_DIR}/rpm/postinst.sh"
)
set(CPACK_RPM_POST_UNINSTALL_SCRIPT_FILE
  "${CMAKE_CURRENT_SOURCE_DIR}/rpm/postrm.sh"
)
# Exclude standard system directories from RPM ownership to prevent Fedora/openSUSE conflicts
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
  "/usr"
  "/usr/bin"
  "/usr/lib"
  "/usr/lib64"
  "${CMAKE_INSTALL_FULL_LIBDIR}"
  "/usr/lib/udev"
  "/usr/lib/udev/rules.d"
  "/usr/lib/systemd"
  "/usr/lib/systemd/user"
  "/usr/lib/modules-load.d"
  "/usr/share"
  "/usr/share/applications"
  "/usr/share/doc"
  "/usr/share/icons"
  "/usr/share/icons/hicolor"
  "/usr/share/icons/hicolor/scalable"
  "/usr/share/icons/hicolor/scalable/apps"
)

include(CPack)
