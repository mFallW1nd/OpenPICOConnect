# Umbrella target `openpico_media` aggregating non-overlapping Wave-2 sub-modules.

add_subdirectory(video)
add_subdirectory(audio)

add_library(openpico_media INTERFACE)
add_library(openpico::media ALIAS openpico_media)

target_include_directories(openpico_media
  INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_media
  INTERFACE
    openpico::media_video
    openpico::media_audio
)
