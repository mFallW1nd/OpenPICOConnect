# openpico_media_audio: Raw 48kHz/2ch/S16LE PCM wire streams, AudioJitterBufferSimple,
# Hann/50Hz-HPF DSP, AudioDeviceManager, and PipeWire virtual Audio/Sink & Audio/Source backend.

add_library(openpico_media_audio STATIC
  src/audio_backend.cc
  src/audio_device_manager.cc
  src/audio_dsp.cc
  src/audio_jitter_buffer.cc
  src/audio_ring_buffer.cc
  src/audio_statistic.cc
  src/audio_streams.cc
  src/pipewire_audio_backend.cc
  src/stub.cc
)
add_library(openpico::media_audio ALIAS openpico_media_audio)

target_include_directories(openpico_media_audio
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_media_audio
  PUBLIC
    openpico::base
    openpico::common
    openpico::proto
  PRIVATE
    nlohmann_json::nlohmann_json
)

if(OPENPICO_HAS_PIPEWIRE)
  target_link_libraries(openpico_media_audio PRIVATE PkgConfig::PIPEWIRE)
  get_target_property(_pw_inc PkgConfig::PIPEWIRE INTERFACE_INCLUDE_DIRECTORIES)
  if(_pw_inc)
    target_include_directories(openpico_media_audio SYSTEM PRIVATE ${_pw_inc})
  endif()
  target_compile_definitions(openpico_media_audio PRIVATE OPENPICO_HAS_PIPEWIRE=1)
endif()

if(OPENPICO_HAS_PULSEAUDIO)
  target_link_libraries(openpico_media_audio PRIVATE PkgConfig::PULSEAUDIO)
  target_compile_definitions(openpico_media_audio PRIVATE OPENPICO_HAS_PULSEAUDIO=1)
endif()

if(OPENPICO_HAS_ALSA)
  target_link_libraries(openpico_media_audio PRIVATE PkgConfig::ALSA)
  target_compile_definitions(openpico_media_audio PRIVATE OPENPICO_HAS_ALSA=1)
endif()

openpico_configure_target(openpico_media_audio)

if(OPENPICO_BUILD_TESTS)
  include(GoogleTest)

  add_executable(openpico_media_audio_test
    tests/audio_device_manager_and_pipewire_test.cc
    tests/audio_jitter_dsp_stats_test.cc
    tests/audio_ring_and_wire_test.cc
  )

  target_link_libraries(openpico_media_audio_test
    PRIVATE
      openpico::media_audio
      nlohmann_json::nlohmann_json
      GTest::gtest_main
  )

  if(OPENPICO_HAS_PIPEWIRE)
    target_link_libraries(openpico_media_audio_test PRIVATE PkgConfig::PIPEWIRE)
    if(_pw_inc)
      target_include_directories(openpico_media_audio_test SYSTEM PRIVATE ${_pw_inc})
    endif()
    target_compile_definitions(openpico_media_audio_test PRIVATE OPENPICO_HAS_PIPEWIRE=1)
  endif()

  openpico_configure_target(openpico_media_audio_test)

  enable_testing()
  set(_audio_discover_args DISCOVERY_MODE PRE_TEST TEST_PREFIX "audio.")
  if(OPENPICO_ENABLE_ASAN_UBSAN)
    list(APPEND _audio_discover_args
      PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_container_overflow=0"
    )
  endif()
  gtest_discover_tests(openpico_media_audio_test ${_audio_discover_args})
endif()
