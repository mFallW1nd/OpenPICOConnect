# openpico_vr: Clean-room VR tracking filters (One Euro), 31-bone hand gesture engine,
# eye tracking processor, built-in VRCFaceTracking OSC/OSCQuery server,
# PICO Space Pro DP-VR EDID/DRM-lease/AADT/457-bit metadata codec, and SteamVR IPC/Manager.

set(_openpico_vr_extra_srcs "")
set(_openpico_vr_has_drm_lease OFF)

if(OPENPICO_HAS_WAYLAND)
  find_program(OPENPICO_WAYLAND_SCANNER wayland-scanner)
  set(_drm_lease_xml "")
  if(PkgConfig_FOUND)
    pkg_check_modules(_WP_PROTOCOLS QUIET wayland-protocols)
    if(_WP_PROTOCOLS_FOUND)
      pkg_get_variable(_wp_pkgdatadir wayland-protocols pkgdatadir)
      if(_wp_pkgdatadir AND EXISTS "${_wp_pkgdatadir}/staging/drm-lease/drm-lease-v1.xml")
        set(_drm_lease_xml "${_wp_pkgdatadir}/staging/drm-lease/drm-lease-v1.xml")
      endif()
    endif()
  endif()
  if(NOT _drm_lease_xml AND EXISTS "/usr/share/wayland-protocols/staging/drm-lease/drm-lease-v1.xml")
    set(_drm_lease_xml "/usr/share/wayland-protocols/staging/drm-lease/drm-lease-v1.xml")
  endif()

  if(OPENPICO_WAYLAND_SCANNER AND _drm_lease_xml)
    set(_wl_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(_wl_hdr "${_wl_gen_dir}/drm-lease-v1-client-protocol.h")
    set(_wl_src "${_wl_gen_dir}/drm-lease-v1-protocol.c")

    add_custom_command(
      OUTPUT "${_wl_hdr}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_wl_gen_dir}"
      COMMAND "${OPENPICO_WAYLAND_SCANNER}" client-header "${_drm_lease_xml}" "${_wl_hdr}"
      DEPENDS "${_drm_lease_xml}"
      COMMENT "Generating Wayland client header for wp_drm_lease_v1"
      VERBATIM
    )
    add_custom_command(
      OUTPUT "${_wl_src}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_wl_gen_dir}"
      COMMAND "${OPENPICO_WAYLAND_SCANNER}" private-code "${_drm_lease_xml}" "${_wl_src}"
      DEPENDS "${_drm_lease_xml}"
      COMMENT "Generating Wayland private-code for wp_drm_lease_v1"
      VERBATIM
    )

    list(APPEND _openpico_vr_extra_srcs "${_wl_src}" "${_wl_hdr}")
    set(_openpico_vr_has_drm_lease ON)
    message(STATUS "OpenPICOConnect: Wayland wp_drm_lease_v1 protocol enabled (${_drm_lease_xml})")
  endif()
endif()

add_library(openpico_vr STATIC
  src/dp_vr_display.cc
  src/dp_vr_packing.cc
  src/eye_tracking_processor.cc
  src/hand_gesture_engine.cc
  src/steamvr_ipc.cc
  src/steamvr_manager.cc
  src/vrcft_osc_server.cc
  ${_openpico_vr_extra_srcs}
)
add_library(openpico::vr ALIAS openpico_vr)

target_include_directories(openpico_vr
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

if(_openpico_vr_has_drm_lease)
  target_include_directories(openpico_vr SYSTEM PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
  target_link_libraries(openpico_vr PRIVATE PkgConfig::WAYLAND)
  target_compile_definitions(openpico_vr PRIVATE OPENPICO_HAS_WAYLAND_DRM_LEASE=1)
endif()

if(OPENPICO_HAS_VULKAN)
  get_target_property(_vk_inc PkgConfig::VULKAN INTERFACE_INCLUDE_DIRECTORIES)
  if(_vk_inc)
    target_include_directories(openpico_vr SYSTEM PRIVATE ${_vk_inc})
  endif()
  target_compile_definitions(openpico_vr PRIVATE OPENPICO_HAS_VULKAN=1)
endif()

target_link_libraries(openpico_vr
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
  PRIVATE
    nlohmann_json::nlohmann_json
    ${CMAKE_DL_LIBS}
)

openpico_configure_target(openpico_vr)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_vr_test
    tests/dp_vr_test.cc
    tests/steamvr_ipc_and_manager_test.cc
    tests/tracking_and_filters_test.cc
    tests/vrcft_osc_test.cc
  )

  target_link_libraries(openpico_vr_test
    PRIVATE
      openpico::vr
      nlohmann_json::nlohmann_json
      GTest::gtest_main
  )

  openpico_configure_target(openpico_vr_test)

  openpico_discover_tests(openpico_vr_test
    TEST_PREFIX "vr."
  )
endif()
