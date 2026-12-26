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
    -Wdouble-promotion
    -fno-omit-frame-pointer
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Preserve strict C++ diagnostics (-Wall -Wextra -Wpedantic -Wconversion -Wshadow
    # -Wformat=2 -Wnull-dereference -Werror), while silencing Clang+ccache arg pass-through
    # noise and C99/GNU macro-expansion pedantry from system GLib/PipeWire headers.
    list(APPEND _openpico_warn_flags
      -Wno-unused-command-line-argument
      -Wno-gnu-statement-expression-from-macro-expansion
      -Wno-gnu-zero-variadic-macro-arguments
      -Wno-c99-extensions
      -Wno-c99-designator
    )
  endif()
  if(OPENPICO_WARNINGS_AS_ERRORS)
    list(APPEND _openpico_warn_flags -Werror)
  endif()
  target_compile_options(openpico_warnings INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:${_openpico_warn_flags}>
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

# GCC 14/15 -O2/-O3 triggers false-positive -Wnull-dereference inside third-party/libstdc++ headers:
#   - Boost 1.90 Asio (boost/asio/io_context.hpp:872, detail/impl/scheduler.ipp:339)
#   - nlohmann::json (nlohmann/json.hpp:1400,1475 basic_json::is_string/get_ptr)
#   - libstdc++ <streambuf> std::istreambuf_iterator & std::vector copy-ctor in GCC 14 -O3
# Scope omission strictly to those targets on non-Debug GCC so all other libraries (common,
# media_audio, media_video, cli/connect/server executables) keep strict -Wnull-dereference.
function(openpico_apply_null_deref_warning target_name omit_on_gcc_opt)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    if(omit_on_gcc_opt)
      target_compile_options(${target_name} PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<OR:$<NOT:$<CXX_COMPILER_ID:GNU>>,$<CONFIG:Debug>>>:-Wnull-dereference>
      )
    else()
      target_compile_options(${target_name} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wnull-dereference>
      )
    endif()
  endif()
endfunction()

function(openpico_configure_target target_name)
  target_link_libraries(${target_name} PRIVATE openpico::warnings openpico::sanitizers)
  set(_gcc_opt_null_deref_exempt_targets
    openpico_base
    openpico_base_test
    openpico_protocol_rpc
    openpico_protocol_rpc_test
    openpico_protocol_discovery
    openpico_protocol_discovery_test
    openpico_client_sdk
    openpico_client_sdk_test
    openpico_server_core
    openpico_server_test
    openpico_e2e_test
    proto_smoke_test
    openpico_media_video_test
    openpico_capture_objs
    openpico_capture_core_test
    openpico_desktop_orchestrator
    openpico_desktop_shell_test
    openpico_cli_lib
    openpico_cli_test
  )
  if(target_name IN_LIST _gcc_opt_null_deref_exempt_targets)
    openpico_apply_null_deref_warning(${target_name} TRUE)
  else()
    openpico_apply_null_deref_warning(${target_name} FALSE)
  endif()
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
