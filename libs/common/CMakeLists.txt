# openpico_common: Result & 138 error codes, domain enums & +1 proto converters,
# wire/media/session/input models, 10 VideoFrameExtensions, RemoteConfigStore, DebugManager.

add_library(openpico_common STATIC
  src/debug_options.cc
  src/desktop_frame_ipc.cc
  src/desktop_stream_params.cc
  src/edge_compression.cc
  src/enums.cc
  src/error_codes.cc
  src/hardware_auto_tune.cc
  src/models.cc
  src/proto_cvt.cc
  src/remote_config_store.cc
  src/result.cc
  src/stub.cc
  src/video_frame_extensions.cc
)
add_library(openpico::common ALIAS openpico_common)

target_include_directories(openpico_common
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_common
  PUBLIC
    openpico::base
    openpico::proto
    fmt::fmt
    nlohmann_json::nlohmann_json
)

openpico_configure_target(openpico_common)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_common_test
    tests/config_and_debug_test.cc
    tests/desktop_frame_ipc_test.cc
    tests/desktop_stream_params_test.cc
    tests/enums_and_cvt_test.cc
    tests/hardware_auto_tune_test.cc
    tests/models_and_extensions_test.cc
    tests/result_and_errors_test.cc
  )

  target_link_libraries(openpico_common_test
    PRIVATE
      openpico::common
      GTest::gtest_main
  )

  openpico_configure_target(openpico_common_test)

  enable_testing()
  set(_common_discover_args DISCOVERY_MODE PRE_TEST TEST_PREFIX "common.")
  if(OPENPICO_ENABLE_ASAN_UBSAN)
    list(APPEND _common_discover_args
      PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0"
    )
  endif()
  gtest_discover_tests(openpico_common_test ${_common_discover_args})
endif()
