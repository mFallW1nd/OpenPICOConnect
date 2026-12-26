# openpico_protocol_discovery: Avahi/mDNS, UDP 61537 broadcast, ManualServer,
# PeerServiceConnection/Manager, ClockSync, UdpProbeSession, UsbFaultTelemetry.

add_library(openpico_protocol_discovery STATIC
  src/broadcast_server.cc
  src/clock_sync_estimator.cc
  src/clock_sync_session.cc
  src/discovery.cc
  src/manual_server.cc
  src/mdns_browser.cc
  src/peer_service_connection.cc
  src/peer_service_manager.cc
  src/remote_config_manager.cc
  src/service_detector.cc
  src/stub.cc
  src/udp_probe_session.cc
  src/usb_fault_telemetry.cc
)
add_library(openpico::protocol_discovery ALIAS openpico_protocol_discovery)

target_include_directories(openpico_protocol_discovery
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_protocol_discovery
  PUBLIC
    openpico::protocol_rpc
    openpico::base
    openpico::common
    openpico::proto
)

if(OPENPICO_HAS_DBUS)
  target_link_libraries(openpico_protocol_discovery PRIVATE PkgConfig::DBUS)
  target_compile_definitions(openpico_protocol_discovery PRIVATE OPENPICO_HAS_DBUS=1)
endif()

if(OPENPICO_HAS_GIO)
  target_link_libraries(openpico_protocol_discovery PRIVATE PkgConfig::GIO)
  target_compile_definitions(openpico_protocol_discovery PRIVATE OPENPICO_HAS_GIO=1)
endif()

if(OPENPICO_HAS_SYSTEMD)
  target_link_libraries(openpico_protocol_discovery PRIVATE PkgConfig::SYSTEMD)
  target_compile_definitions(openpico_protocol_discovery PRIVATE OPENPICO_HAS_SYSTEMD=1)
endif()

if(OPENPICO_HAS_AVAHI)
  target_link_libraries(openpico_protocol_discovery PRIVATE PkgConfig::AVAHI)
  target_compile_definitions(openpico_protocol_discovery PRIVATE OPENPICO_HAS_AVAHI=1)
endif()

openpico_configure_target(openpico_protocol_discovery)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_protocol_discovery_test
    tests/clock_config_telemetry_test.cc
    tests/discovery_and_probe_test.cc
    tests/peer_connection_and_manager_test.cc
  )

  target_link_libraries(openpico_protocol_discovery_test
    PRIVATE
      openpico::protocol_discovery
      GTest::gtest_main
  )

  openpico_configure_target(openpico_protocol_discovery_test)

  enable_testing()
  openpico_discover_tests(openpico_protocol_discovery_test TEST_PREFIX "discovery.")
endif()
