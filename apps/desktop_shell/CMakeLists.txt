# openpico-connect: Lightweight native GTK3 + WebKitGTK-4.1 + AppIndicator3 desktop shell
# and pure C++23 headless-testable WP-8 orchestrator library.

find_package(ZLIB QUIET)

add_library(openpico_desktop_orchestrator STATIC
  src/asset_resolver.cc
  src/cli_args.cc
  src/client_sdk_service_bridge.cc
  src/connect_core_adapter.cc
  src/desktop_orchestrator.cc
  src/preload_script.cc
  src/service_supervisor.cc
  src/settings_store.cc
  src/virtual_display_queue.cc
)
add_library(openpico::desktop_orchestrator ALIAS openpico_desktop_orchestrator)

target_include_directories(openpico_desktop_orchestrator
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(openpico_desktop_orchestrator
  PUBLIC
    openpico::base
    openpico::common
    openpico::capture_core
    openpico::client_sdk
    openpico::media_video
    openpico::vr
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

if(ZLIB_FOUND)
  target_link_libraries(openpico_desktop_orchestrator PRIVATE ZLIB::ZLIB)
  target_compile_definitions(openpico_desktop_orchestrator PUBLIC OPENPICO_HAS_ZLIB=1)
endif()

openpico_configure_target(openpico_desktop_orchestrator)

if(OPENPICO_BUILD_DESKTOP_SHELL AND OPENPICO_HAS_DESKTOP_SHELL_DEPS)
  add_executable(openpico-connect
    src/main.cc
    src/shell_window.cc
    src/tray_icon.cc
    src/webkit_bridge.cc
  )

  target_link_libraries(openpico-connect
    PRIVATE
      openpico::desktop_orchestrator
      openpico::client_sdk
      PkgConfig::GTK3
      ${OPENPICO_WEBKITGTK_TARGET}
  )

  if(OPENPICO_HAS_APPINDICATOR AND OPENPICO_APPINDICATOR_TARGET)
    target_link_libraries(openpico-connect PRIVATE ${OPENPICO_APPINDICATOR_TARGET})
    target_compile_definitions(openpico-connect PRIVATE OPENPICO_HAS_APPINDICATOR=1)
    if(OPENPICO_APPINDICATOR_LEGACY)
      target_compile_definitions(openpico-connect PRIVATE OPENPICO_APPINDICATOR_LEGACY=1)
    endif()
  else()
    target_compile_definitions(openpico-connect PRIVATE OPENPICO_HAS_APPINDICATOR=0)
  endif()

  openpico_configure_target(openpico-connect)
else()
  message(STATUS "OpenPICOConnect: Skipping openpico-connect desktop shell "
                 "(OPENPICO_BUILD_DESKTOP_SHELL=${OPENPICO_BUILD_DESKTOP_SHELL}, "
                 "OPENPICO_HAS_DESKTOP_SHELL_DEPS=${OPENPICO_HAS_DESKTOP_SHELL_DEPS})")
endif()

if(OPENPICO_BUILD_TESTS)
  add_executable(openpico_desktop_shell_test
    tests/orchestrator_and_ipc_test.cc
    tests/settings_and_queue_test.cc
  )

  target_link_libraries(openpico_desktop_shell_test
    PRIVATE
      openpico::desktop_orchestrator
      GTest::gtest_main
  )

  openpico_configure_target(openpico_desktop_shell_test)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # tests/orchestrator_and_ipc_test.cc includes Boost.Asio local_stream_transport.h for
    # MiniLocalRpcServer; GCC 15 -O2/-O3 emits a false-positive -Wnull-dereference inside
    # boost/asio/io_context.hpp:872. Scope strictly to this single test TU in non-Debug builds.
    set_source_files_properties(tests/orchestrator_and_ipc_test.cc PROPERTIES
      COMPILE_OPTIONS $<$<NOT:$<CONFIG:Debug>>:-Wno-null-dereference>
    )
  endif()
  openpico_discover_tests(openpico_desktop_shell_test TEST_PREFIX "desktop_shell.")
endif()
