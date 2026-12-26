# Native Linux SteamVR Direct-Mode Driver (`driver_openpico_linux.so`)

add_library(driver_openpico_linux SHARED
  src/driver_openpico_linux.cc
)

set_target_properties(driver_openpico_linux PROPERTIES
  PREFIX ""
  OUTPUT_NAME "driver_openpico_linux"
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(driver_openpico_linux
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(driver_openpico_linux
  PRIVATE
    openpico::vr
)

target_link_options(driver_openpico_linux PRIVATE
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/driver_openpico_linux.version"
)

openpico_configure_target(driver_openpico_linux)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_steamvr_driver_test
    tests/steamvr_driver_test.cc
  )

  target_include_directories(openpico_steamvr_driver_test
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )

  target_link_libraries(openpico_steamvr_driver_test
    PRIVATE
      openpico::vr
      nlohmann_json::nlohmann_json
      ${CMAKE_DL_LIBS}
      GTest::gtest_main
  )

  target_compile_definitions(openpico_steamvr_driver_test PRIVATE
    OPENPICO_STEAMVR_DRIVER_SO="$<TARGET_FILE:driver_openpico_linux>"
    OPENPICO_STEAMVR_RESOURCES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources"
  )

  add_dependencies(openpico_steamvr_driver_test driver_openpico_linux)
  openpico_configure_target(openpico_steamvr_driver_test)

  openpico_discover_tests(openpico_steamvr_driver_test
    TEST_PREFIX "steamvr."
  )
endif()
