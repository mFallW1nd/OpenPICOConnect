# openpico_client_sdk: StreamingClient (/tmp/pico_connect_pipe & 127.0.0.1:54000)
# and PICOConnectExternal JSON/binary bridge (100% wire fidelity to WP-4 & DESIGN-0001 §4.5).

add_library(openpico_client_sdk STATIC
  src/pico_connect_external.cc
  src/streaming_client.cc
  src/stub.cc
)
add_library(openpico::client_sdk ALIAS openpico_client_sdk)

target_include_directories(openpico_client_sdk
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_client_sdk
  PUBLIC
    openpico::base
    openpico::common
    openpico::protocol
    openpico::proto
)

openpico_configure_target(openpico_client_sdk)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_client_sdk_test
    tests/client_sdk_test.cc
  )

  target_link_libraries(openpico_client_sdk_test
    PRIVATE
      openpico::client_sdk
      nlohmann_json::nlohmann_json
      GTest::gtest_main
  )

  openpico_configure_target(openpico_client_sdk_test)
  openpico_discover_tests(openpico_client_sdk_test TEST_PREFIX "client_sdk.")
endif()
