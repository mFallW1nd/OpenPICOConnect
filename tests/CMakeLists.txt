include(GoogleTest)

add_executable(proto_smoke_test
  proto_smoke_test.cc
)

target_link_libraries(proto_smoke_test
  PRIVATE
    openpico::proto
    openpico::base
    openpico::common
    GTest::gtest_main
)

openpico_configure_target(proto_smoke_test)

openpico_discover_tests(proto_smoke_test)

add_executable(openpico_e2e_test
  e2e/mock_pico_headset.cc
  e2e/mock_pico_headset_e2e_test.cc
)

target_link_libraries(openpico_e2e_test
  PRIVATE
    openpico::server_core
    openpico::client_sdk
    openpico::protocol
    openpico::media
    openpico::common
    openpico::base
    openpico::proto
    GTest::gtest_main
)

openpico_configure_target(openpico_e2e_test)
openpico_discover_tests(openpico_e2e_test TEST_PREFIX "e2e.")

add_executable(openpico_perf_bench
  bench/perf_bench.cc
)

target_include_directories(openpico_perf_bench
  PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/media/video/src
)

target_link_libraries(openpico_perf_bench
  PRIVATE
    openpico::desktop_orchestrator
    openpico::capture_core
    openpico::vr
    openpico::media
    openpico::common
    openpico::base
)

openpico_configure_target(openpico_perf_bench)

add_test(NAME perf.bench_smoke COMMAND openpico_perf_bench --smoke --no-gpu)
