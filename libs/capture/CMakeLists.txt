# openpico_capture_core: Linux desktop capture (Portal/PipeWire, X11, Synthetic),
# virtual displays & layout geometry, input injection (libei, uinput, XTest),
# cursor polling, clipboard, NVML/DRM GPU monitor, SystemInfo, and 44-export C ABI.

add_library(openpico_capture_objs OBJECT
  src/c_api.cc
  src/clipboard_backend.cc
  src/core_handler.cc
  src/gpu_monitor.cc
  src/input_capture_portal.cc
  src/input_processor.cc
  src/keymap.cc
  src/libei_input_backend.cc
  src/portal_pipewire_capture.cc
  src/service_bridge.cc
  src/stub.cc
  src/synthetic_capture.cc
  src/system_info.cc
  src/uinput_input_backend.cc
  src/virtual_display_manager.cc
  src/wayland_display_probe.cc
  src/x11_shm_capture.cc
  src/xtest_input_backend.cc
)

target_include_directories(openpico_capture_objs
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_capture_objs
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
    nlohmann_json::nlohmann_json
  PRIVATE
    ${CMAKE_DL_LIBS}
)

if(OPENPICO_HAS_PIPEWIRE)
  target_link_libraries(openpico_capture_objs PRIVATE PkgConfig::PIPEWIRE)
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_PIPEWIRE=1)
endif()

if(OPENPICO_HAS_GIO)
  target_link_libraries(openpico_capture_objs PRIVATE PkgConfig::GIO)
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_GIO=1)
endif()

if(OPENPICO_HAS_LIBEI)
  target_link_libraries(openpico_capture_objs PRIVATE PkgConfig::LIBEI)
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_LIBEI=1)
endif()

if(OPENPICO_HAS_LIBEVDEV)
  target_link_libraries(openpico_capture_objs PRIVATE PkgConfig::LIBEVDEV)
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_LIBEVDEV=1)
endif()

if(OPENPICO_HAS_WAYLAND)
  target_link_libraries(openpico_capture_objs PRIVATE PkgConfig::WAYLAND)
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_WAYLAND=1)
endif()

if(OPENPICO_HAS_X11 AND OPENPICO_HAS_XEXT AND OPENPICO_HAS_XRANDR AND OPENPICO_HAS_XDAMAGE AND OPENPICO_HAS_XTST)
  target_link_libraries(openpico_capture_objs PRIVATE
    PkgConfig::X11
    PkgConfig::XEXT
    PkgConfig::XRANDR
    PkgConfig::XDAMAGE
    PkgConfig::XTST
  )
  target_compile_definitions(openpico_capture_objs PRIVATE OPENPICO_HAS_X11=1)
endif()

if(OPENPICO_HAS_LIBVA AND OPENPICO_HAS_LIBVA_DRM)
  target_link_libraries(openpico_capture_objs PRIVATE
    PkgConfig::LIBVA
    PkgConfig::LIBVA_DRM
  )
  target_compile_definitions(openpico_capture_objs PRIVATE
    OPENPICO_HAS_LIBVA=1
    OPENPICO_HAS_LIBVA_DRM=1
  )
endif()

openpico_configure_target(openpico_capture_objs)

# Static target preserving openpico::capture_core alias for apps/desktop_shell & unit tests.
add_library(openpico_capture_core STATIC
  $<TARGET_OBJECTS:openpico_capture_objs>
)
add_library(openpico::capture_core ALIAS openpico_capture_core)

target_include_directories(openpico_capture_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_capture_core
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
    nlohmann_json::nlohmann_json
  PRIVATE
    openpico_capture_objs
    ${CMAKE_DL_LIBS}
)

openpico_configure_target(openpico_capture_core)

# Shared C ABI library (libopenpico_connect_core.so) exporting all 44 verified WP-7 symbols.
add_library(openpico_connect_core SHARED
  $<TARGET_OBJECTS:openpico_capture_objs>
)
set_target_properties(openpico_connect_core PROPERTIES
  OUTPUT_NAME "openpico_connect_core"
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/openpico_connect_core.version"
)
target_include_directories(openpico_connect_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(openpico_connect_core
  PRIVATE
    openpico_capture_objs
    openpico::base
    openpico::common
    openpico::proto
    nlohmann_json::nlohmann_json
    ${CMAKE_DL_LIBS}
)
target_link_options(openpico_connect_core PRIVATE
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/openpico_connect_core.version"
)
openpico_configure_target(openpico_connect_core)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_capture_core_test
    tests/c_abi_and_handler_test.cc
    tests/capture_display_and_host_test.cc
    tests/keymap_and_input_test.cc
    tests/wayland_virtual_and_pch_test.cc
  )

  target_link_libraries(openpico_capture_core_test
    PRIVATE
      openpico::capture_core
      GTest::gtest_main
  )

  openpico_configure_target(openpico_capture_core_test)

  openpico_discover_tests(openpico_capture_core_test
    TEST_PREFIX "capture."
  )
endif()
