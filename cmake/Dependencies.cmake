# Core OSS dependency discovery (Protobuf 29.3 + Abseil, Boost 1.90, FetchContent)

include(FetchContent)

# Keep per-preset FetchContent build artifacts isolated under ${CMAKE_BINARY_DIR}/_deps
# (required so Debug, Release, ASan+UBSan, and TSan builds never mix object files).
# For offline builds, override individual source dirs via -DFETCHCONTENT_SOURCE_DIR_<NAME>=...
set(FETCHCONTENT_UPDATES_DISCONNECTED ON CACHE BOOL
    "Avoid redundant network checks once FetchContent sources exist")

# ------------------------------------------------------------------------------
# 1. Threads
# ------------------------------------------------------------------------------
find_package(Threads REQUIRED)

# ------------------------------------------------------------------------------
# 2. Protobuf + Abseil (prefer local ~/.local/share/protobuf-29.3 if present)
# ------------------------------------------------------------------------------
set(_default_protobuf_prefix "")
if(EXISTS "$ENV{HOME}/.local/share/protobuf-29.3/lib/cmake/protobuf/protobuf-config.cmake")
  set(_default_protobuf_prefix "$ENV{HOME}/.local/share/protobuf-29.3")
endif()

set(OPENPICO_PROTOBUF_PREFIX "${_default_protobuf_prefix}" CACHE PATH
    "Optional prefix path for local Protobuf + Abseil installation (e.g. ~/.local/share/protobuf-29.3)")

if(OPENPICO_PROTOBUF_PREFIX AND EXISTS "${OPENPICO_PROTOBUF_PREFIX}")
  list(PREPEND CMAKE_PREFIX_PATH "${OPENPICO_PROTOBUF_PREFIX}")
endif()

find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
  find_package(Protobuf REQUIRED)
endif()

if(NOT TARGET protobuf::protoc)
  message(FATAL_ERROR "protobuf::protoc target not found. Set -DOPENPICO_PROTOBUF_PREFIX=<path>.")
endif()

get_target_property(_protoc_exe protobuf::protoc IMPORTED_LOCATION_RELEASE)
if(NOT _protoc_exe)
  get_target_property(_protoc_exe protobuf::protoc IMPORTED_LOCATION)
endif()
message(STATUS "OpenPICOConnect: Protobuf ${Protobuf_VERSION} (protoc: ${_protoc_exe})")

# Ensure protobuf & absl headers are treated as SYSTEM headers for downstream targets
if(TARGET protobuf::libprotobuf)
  get_target_property(_pb_inc protobuf::libprotobuf INTERFACE_INCLUDE_DIRECTORIES)
  if(_pb_inc)
    set_target_properties(protobuf::libprotobuf PROPERTIES
      INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_pb_inc}"
    )
  endif()
endif()

# ------------------------------------------------------------------------------
# 3. Boost (>= 1.81; Ubuntu 26.04 provides Boost 1.90)
# ------------------------------------------------------------------------------
find_package(Boost 1.81 CONFIG REQUIRED)
message(STATUS "OpenPICOConnect: Boost ${Boost_VERSION}")

if(TARGET Boost::headers)
  get_target_property(_boost_inc Boost::headers INTERFACE_INCLUDE_DIRECTORIES)
  if(_boost_inc)
    set_target_properties(Boost::headers PROPERTIES
      INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_boost_inc}"
    )
  endif()
endif()

# ------------------------------------------------------------------------------
# 4. Pinned permissive OSS dependencies (system packages or FetchContent)
# ------------------------------------------------------------------------------
option(OPENPICO_USE_SYSTEM_DEPS
  "Use system-installed nlohmann_json, fmt, spdlog, and GTest instead of FetchContent" OFF)

if(OPENPICO_USE_SYSTEM_DEPS)
  find_package(nlohmann_json CONFIG REQUIRED)
  find_package(fmt CONFIG REQUIRED)
  find_package(spdlog CONFIG REQUIRED)

  foreach(_sys_tgt nlohmann_json::nlohmann_json fmt::fmt spdlog::spdlog)
    if(TARGET ${_sys_tgt})
      get_target_property(_sys_inc ${_sys_tgt} INTERFACE_INCLUDE_DIRECTORIES)
      if(_sys_inc)
        set_target_properties(${_sys_tgt} PROPERTIES
          INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_sys_inc}"
        )
      endif()
    endif()
  endforeach()

  if(OPENPICO_BUILD_TESTS)
    find_package(GTest CONFIG REQUIRED)
  endif()
  message(STATUS "OpenPICOConnect: Using system nlohmann_json, fmt, spdlog (offline/distro mode)")
else()
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

  # nlohmann/json (MIT) — v3.12.0 supports CMake 4.x & GCC 15 cleanly (wire-identical JSON)
  set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
  set(JSON_Install OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM
  )

  # fmt (MIT) — v12.1.0 (GCC 15 & C++23 clean)
  set(FMT_TEST OFF CACHE BOOL "" FORCE)
  set(FMT_DOC OFF CACHE BOOL "" FORCE)
  set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    fmt
    URL https://github.com/fmtlib/fmt/archive/refs/tags/12.1.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM
  )

  # spdlog (MIT) — v1.17.0 using external pinned fmt
  set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
  set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
  set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    spdlog
    URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SYSTEM
  )

  FetchContent_MakeAvailable(nlohmann_json fmt spdlog)

  if(OPENPICO_BUILD_TESTS)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
      googletest
      URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
      SYSTEM
    )
    FetchContent_MakeAvailable(googletest)
  endif()
endif()
