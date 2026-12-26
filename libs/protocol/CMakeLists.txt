# Umbrella target `openpico_protocol` aggregating non-overlapping Wave-2 sub-modules.

add_subdirectory(rpc)
add_subdirectory(discovery)

add_library(openpico_protocol INTERFACE)
add_library(openpico::protocol ALIAS openpico_protocol)

target_include_directories(openpico_protocol
  INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(openpico_protocol
  INTERFACE
    openpico::protocol_rpc
    openpico::protocol_discovery
)
