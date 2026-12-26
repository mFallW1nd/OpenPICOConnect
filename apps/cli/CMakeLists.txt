# openpico-cli: First-class Linux CLI for daemon control, diagnostics, pairing, streaming & logs

add_library(openpico_cli_lib STATIC
  src/arg_parser.cc
  src/cli_app.cc
  src/control_shim_client.cc
  src/doctor.cc
  src/ipc_commands.cc
  src/logs_export.cc
  src/optimize.cc
  src/vr_commands.cc
)
add_library(openpico::cli_lib ALIAS openpico_cli_lib)

target_include_directories(openpico_cli_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_cli_lib
  PUBLIC
    openpico::base
    openpico::common
    openpico::protocol
    openpico::client_sdk
    openpico::capture_core
    openpico::media_video
    openpico::media_audio
    openpico::vr
    openpico::proto
    nlohmann_json::nlohmann_json
)

target_compile_definitions(openpico_cli_lib
  PRIVATE
    OPENPICO_PROJECT_VERSION="${PROJECT_VERSION}"
)

if(OPENPICO_HAS_LIBVA AND OPENPICO_HAS_LIBVA_DRM)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_VAAPI=1)
endif()
if(OPENPICO_HAS_VULKAN)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_VULKAN=1)
endif()
if(OPENPICO_HAS_LIBDRM)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_DRM=1)
endif()
if(OPENPICO_HAS_PIPEWIRE)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_PIPEWIRE=1)
endif()
if(OPENPICO_HAS_WAYLAND)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_WAYLAND=1)
endif()
if(OPENPICO_HAS_GIO)
  target_link_libraries(openpico_cli_lib PRIVATE PkgConfig::GIO)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_GIO=1)
endif()
if(OPENPICO_HAS_LIBEI)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_LIBEI=1)
endif()
if(OPENPICO_HAS_X11 AND OPENPICO_HAS_XEXT AND OPENPICO_HAS_XRANDR AND OPENPICO_HAS_XDAMAGE AND OPENPICO_HAS_XTST)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_X11=1)
endif()
if(OPENPICO_BUILD_DESKTOP_SHELL AND OPENPICO_HAS_DESKTOP_SHELL_DEPS)
  target_compile_definitions(openpico_cli_lib PRIVATE OPENPICO_CLI_HAS_DESKTOP_SHELL=1)
endif()

openpico_configure_target(openpico_cli_lib)

add_executable(openpico-cli
  src/main.cc
)

target_link_libraries(openpico-cli
  PRIVATE
    openpico::cli_lib
    spdlog::spdlog
)

openpico_configure_target(openpico-cli)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)
  enable_testing()

  add_executable(openpico_cli_test
    tests/cli_test.cc
  )

  target_link_libraries(openpico_cli_test
    PRIVATE
      openpico::cli_lib
      GTest::gtest_main
  )

  target_compile_definitions(openpico_cli_test
    PRIVATE
      OPENPICO_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
  )

  openpico_configure_target(openpico_cli_test)

  openpico_discover_tests(openpico_cli_test
    TEST_PREFIX "cli."
  )
endif()
