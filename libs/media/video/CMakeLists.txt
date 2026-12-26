# openpico_media_video: Video packetizers (Raw/Dynamic/Extension), Annex-B closed-RAP & AV1
# parser, AADT MeshUtils, ABR controller, and pluggable Linux encoders (NVENC/VA-API/Vulkan/SW).

add_library(openpico_media_video STATIC
  src/abr_controller.cc
  src/bitstream_parser.cc
  src/encoder_probe.cc
  src/hdr_color_convert.cc
  src/mesh_utils.cc
  src/nvenc_encoder.cc
  src/software_fallback_encoder.cc
  src/stub.cc
  src/vaapi_encoder.cc
  src/video_encoder_factory.cc
  src/video_packetizer.cc
  src/video_send_stream.cc
  src/video_stats.cc
  src/vulkan_encoder.cc
)
add_library(openpico::media_video ALIAS openpico_media_video)

target_include_directories(openpico_media_video
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_media_video
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
  PRIVATE
    ${CMAKE_DL_LIBS}
)

if(OPENPICO_HAS_VULKAN)
  target_link_libraries(openpico_media_video PRIVATE PkgConfig::VULKAN)
  target_compile_definitions(openpico_media_video PRIVATE OPENPICO_HAS_VULKAN=1)
endif()

if(OPENPICO_HAS_LIBVA AND OPENPICO_HAS_LIBVA_DRM)
  target_link_libraries(openpico_media_video PRIVATE PkgConfig::LIBVA PkgConfig::LIBVA_DRM)
  target_compile_definitions(openpico_media_video PRIVATE OPENPICO_HAS_VAAPI=1)
endif()

if(OPENPICO_HAS_LIBDRM)
  target_link_libraries(openpico_media_video PRIVATE PkgConfig::LIBDRM)
  target_compile_definitions(openpico_media_video PRIVATE OPENPICO_HAS_DRM=1)
endif()

if(OPENPICO_HAS_GBM)
  target_link_libraries(openpico_media_video PRIVATE PkgConfig::GBM)
  target_compile_definitions(openpico_media_video PRIVATE OPENPICO_HAS_GBM=1)
endif()

openpico_configure_target(openpico_media_video)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_media_video_test
    tests/abr_and_stats_test.cc
    tests/encoder_and_stream_test.cc
    tests/hdr_and_av1_test.cc
    tests/packetizer_and_bitstream_test.cc
  )

  target_link_libraries(openpico_media_video_test
    PRIVATE
      openpico::media_video
      GTest::gtest_main
  )

  openpico_configure_target(openpico_media_video_test)

  enable_testing()
  set(_video_discover_args DISCOVERY_MODE PRE_TEST TEST_PREFIX "video.")
  if(OPENPICO_ENABLE_ASAN_UBSAN)
    list(APPEND _video_discover_args
      PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0"
    )
  endif()
  gtest_discover_tests(openpico_media_video_test ${_video_discover_args})
endif()
