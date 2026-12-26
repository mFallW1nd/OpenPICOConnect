# openpico_base: Transport (TCP3/UDP2/USB2/LocalStream/Domain/SHM), framing, logging

add_library(openpico_base STATIC
  src/stub.cc
  src/log.cc
  src/data_buffer.cc
  src/rate_statistics.cc
  src/net_utils.cc
  src/task_queue.cc
  src/framing.cc
  src/transport.cc
  src/shm_ring.cc
  src/tcp3_transport.cc
  src/udp2_transport.cc
  src/usb2_transport.cc
  src/local_stream_transport.cc
  src/domain_transport.cc
  src/transport_factory.cc
)
add_library(openpico::base ALIAS openpico_base)

target_include_directories(openpico_base
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_base
  PUBLIC
    Boost::headers
    fmt::fmt
    spdlog::spdlog
    Threads::Threads
  PRIVATE
    ${CMAKE_DL_LIBS}
)

openpico_configure_target(openpico_base)

if(OPENPICO_ENABLE_TSAN)
  # Boost 1.90 Asio system headers (std_fenced_block.hpp & atomic_count.hpp:52) call
  # std::atomic_thread_fence, which GCC 15 flags with -Werror=tsan when inlined.
  target_compile_definitions(openpico_base PUBLIC BOOST_ASIO_DISABLE_FENCED_BLOCK)
  target_compile_options(openpico_base PUBLIC $<$<CXX_COMPILER_ID:GNU>:-Wno-tsan>)
endif()

if(OPENPICO_BUILD_TESTS)
  enable_testing()
  include(GoogleTest)

  add_executable(openpico_base_test
    tests/framing_and_primitives_test.cc
    tests/transports_loopback_test.cc
  )

  target_link_libraries(openpico_base_test
    PRIVATE
      openpico::base
      GTest::gtest_main
  )

  openpico_configure_target(openpico_base_test)
  if(OPENPICO_ENABLE_ASAN_UBSAN)
    gtest_discover_tests(openpico_base_test
      TEST_PREFIX "base."
      DISCOVERY_MODE PRE_TEST
      PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0"
    )
  else()
    gtest_discover_tests(openpico_base_test
      TEST_PREFIX "base."
      DISCOVERY_MODE PRE_TEST
    )
  endif()
endif()
