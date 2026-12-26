cmake_minimum_required(VERSION 3.28)

project(
  OpenPICOConnect
  VERSION 1.0.0
  DESCRIPTION "Open-source, wire-compatible Linux host for PICO Connect"
  LANGUAGES C CXX
)

# ------------------------------------------------------------------------------
# Global build options
# ------------------------------------------------------------------------------
option(OPENPICO_BUILD_TESTS "Build unit and protocol conformance tests" ON)
option(OPENPICO_BUILD_DESKTOP_SHELL "Build GTK3/WebKitGTK desktop shell if system deps exist" ON)
option(OPENPICO_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on first-party targets" ON)
option(OPENPICO_ENABLE_ASAN_UBSAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(OPENPICO_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan/UBSan)" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(CompilerWarnings)
include(LinuxPlatform)
include(Dependencies)

if(OPENPICO_BUILD_TESTS)
  enable_testing()
endif()

# ------------------------------------------------------------------------------
# Subdirectories (dependency DAG order)
# ------------------------------------------------------------------------------
add_subdirectory(proto)

add_subdirectory(libs/base)
add_subdirectory(libs/common)
add_subdirectory(libs/protocol)
add_subdirectory(libs/media)
add_subdirectory(libs/client_sdk)
add_subdirectory(libs/capture)
add_subdirectory(libs/vr)
add_subdirectory(steamvr_driver)

add_subdirectory(daemons/server)
add_subdirectory(apps/cli)
add_subdirectory(apps/desktop_shell)
add_subdirectory(packaging)

if(OPENPICO_BUILD_TESTS)
  add_subdirectory(tests)
endif()
