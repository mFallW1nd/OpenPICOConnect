# openpico_protocol_rpc: ps_rpc::Rpc envelope, ChannelMultiplexer, SwitchConnectionManager,
# EventStream (100% wire fidelity to WP-4).

add_library(openpico_protocol_rpc STATIC
  src/event_stream.cc
  src/media_channel.cc
  src/rpc_endpoint.cc
  src/rpc_framing.cc
  src/stub.cc
  src/switch_manager.cc
)
add_library(openpico::protocol_rpc ALIAS openpico_protocol_rpc)

target_include_directories(openpico_protocol_rpc
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_protocol_rpc
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
)

openpico_configure_target(openpico_protocol_rpc)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_protocol_rpc_test
    tests/rpc_protocol_test.cc
  )

  target_link_libraries(openpico_protocol_rpc_test
    PRIVATE
      openpico::protocol_rpc
      GTest::gtest_main
  )

  openpico_configure_target(openpico_protocol_rpc_test)
  openpico_discover_tests(openpico_protocol_rpc_test TEST_PREFIX "rpc.")
endif()
