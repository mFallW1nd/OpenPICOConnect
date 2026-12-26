# Compiler warnings & sanitizers aligned with docs/CODING_STANDARDS_AND_LINT.md

if(OPENPICO_ENABLE_ASAN_UBSAN AND OPENPICO_ENABLE_TSAN)
  message(FATAL_ERROR "OPENPICO_ENABLE_ASAN_UBSAN and OPENPICO_ENABLE_TSAN are mutually exclusive.")
endif()

add_library(openpico_warnings INTERFACE)
add_library(openpico::warnings ALIAS openpico_warnings)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  set(_openpico_warn_flags
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wformat=2
    -Wnull-dereference
    -Wdouble-promotion
    -fno-omit-frame-pointer
  )
  if(OPENPICO_WARNINGS_AS_ERRORS)
    list(APPEND _openpico_warn_flags -Werror)
  endif()
  target_compile_options(openpico_warnings INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:${_openpico_warn_flags}>
    # GCC 15 -O2/-O3 triggers a false-positive -Wnull-dereference inside system header
    # boost/asio/detail/impl/scheduler.ipp:339 when inlining epoll_reactor cleanup.
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:GNU>,$<NOT:$<CONFIG:Debug>>>:-Wno-null-dereference>
  )
endif()

add_library(openpico_sanitizers INTERFACE)
add_library(openpico::sanitizers ALIAS openpico_sanitizers)

if(OPENPICO_ENABLE_ASAN_UBSAN)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(_asan_flags -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_compile_options(openpico_sanitizers INTERFACE ${_asan_flags})
    target_link_options(openpico_sanitizers INTERFACE -fsanitize=address,undefined)
    message(STATUS "OpenPICOConnect: ASan + UBSan enabled")
  endif()
elseif(OPENPICO_ENABLE_TSAN)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(_tsan_flags -fsanitize=thread -fno-omit-frame-pointer)
    target_compile_options(openpico_sanitizers INTERFACE ${_tsan_flags})
    target_link_options(openpico_sanitizers INTERFACE -fsanitize=thread)
    message(STATUS "OpenPICOConnect: TSan enabled")
  endif()
endif()

function(openpico_configure_target target_name)
  target_link_libraries(${target_name} PRIVATE openpico::warnings openpico::sanitizers)
endfunction()

# Standardized GoogleTest discovery helper for Phase 4+ tests.
# Uses PRE_TEST discovery and suppresses false-positive ASan container-overflow
# caused by linking prebuilt non-ASan static libprotobuf.a into ASan test binaries.
function(openpico_discover_tests target_name)
  set(_discover_args DISCOVERY_MODE PRE_TEST ${ARGN})
  if(OPENPICO_ENABLE_ASAN_UBSAN)
    list(APPEND _discover_args PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0")
  endif()
  gtest_discover_tests(${target_name} ${_discover_args})
endfunction()
