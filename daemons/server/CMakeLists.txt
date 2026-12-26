# openpico-server: Wire-compatible Linux replacement for PICO ps_server

add_library(openpico_server_core STATIC
  src/control_shim_server.cc
  src/server_cli.cc
  src/streaming_service_daemon.cc
  src/streaming_session_runtime.cc
)
add_library(openpico::server_core ALIAS openpico_server_core)

target_include_directories(openpico_server_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_server_core
  PUBLIC
    openpico::base
    openpico::common
    openpico::protocol
    openpico::media
    openpico::vr
    openpico::proto
    nlohmann_json::nlohmann_json
)

openpico_configure_target(openpico_server_core)

add_executable(openpico-server
  src/main.cc
)

target_link_libraries(openpico-server
  PRIVATE
    openpico::server_core
)

openpico_configure_target(openpico-server)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_server_test
    tests/server_unit_test.cc
  )

  target_link_libraries(openpico_server_test
    PRIVATE
      openpico::server_core
      openpico::client_sdk
      nlohmann_json::nlohmann_json
      GTest::gtest_main
  )

  openpico_configure_target(openpico_server_test)
  openpico_discover_tests(openpico_server_test TEST_PREFIX "server.")
endif()
