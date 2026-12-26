# OpenPICOConnect Protobuf Library (`openpico_proto`)
# Compiles all 26 binary-verified upstream PICO Connect v20.6.7.8 `.proto` schemas.

set(OPENPICO_PROTO_FILES
  ps_rpc/client.proto
  ps_rpc/common.proto
  ps_rpc/event/event.proto
  ps_rpc/openxr_runtime/openxr_runtime.proto
  ps_rpc/pdc/hub_service.proto
  ps_rpc/pdc/pdc.proto
  ps_rpc/pico_connect/desktop.proto
  ps_rpc/pico_connect/pico_connect.proto
  ps_rpc/pico_connect/steamvr.proto
  ps_rpc/request_base.proto
  ps_rpc/service.proto
  ps_rpc/session.proto
  ps_rpc/streaming/body_tracking.proto
  ps_rpc/streaming/common.proto
  ps_rpc/streaming/eye_tracking.proto
  ps_rpc/streaming/face_tracking.proto
  ps_rpc/streaming/hand_tracking.proto
  ps_rpc/streaming/motion_tracking.proto
  ps_rpc/streaming/mr/mr.proto
  ps_rpc/streaming/mr/pico_scene_capture.proto
  ps_rpc/streaming/mr/pico_spatial_anchor.proto
  ps_rpc/streaming/mr/pico_spatial_mesh.proto
  ps_rpc/streaming/mr/pico_spatial_sensing.proto
  ps_rpc/streaming/passthrough/fb_passthrough.proto
  ps_rpc/streaming/streaming.proto
  service_detector/broadcast_message.proto
)

set(OPENPICO_PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}")
set(OPENPICO_PROTO_SRCS "")
set(OPENPICO_PROTO_HDRS "")

foreach(_proto_rel IN LISTS OPENPICO_PROTO_FILES)
  set(_proto_abs "${CMAKE_CURRENT_SOURCE_DIR}/${_proto_rel}")
  string(REGEX REPLACE "\\.proto$" ".pb.cc" _pb_cc_rel "${_proto_rel}")
  string(REGEX REPLACE "\\.proto$" ".pb.h" _pb_h_rel "${_proto_rel}")
  set(_pb_cc "${OPENPICO_PROTO_GEN_DIR}/${_pb_cc_rel}")
  set(_pb_h "${OPENPICO_PROTO_GEN_DIR}/${_pb_h_rel}")

  get_filename_component(_pb_dir "${_pb_cc}" DIRECTORY)

  add_custom_command(
    OUTPUT "${_pb_cc}" "${_pb_h}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_pb_dir}"
    COMMAND "$<TARGET_FILE:protobuf::protoc>"
      "--cpp_out=${OPENPICO_PROTO_GEN_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "${_proto_abs}"
    DEPENDS "${_proto_abs}" protobuf::protoc
    COMMENT "Generating C++ protobuf sources for ${_proto_rel}"
    VERBATIM
  )

  list(APPEND OPENPICO_PROTO_SRCS "${_pb_cc}")
  list(APPEND OPENPICO_PROTO_HDRS "${_pb_h}")
endforeach()

add_library(openpico_proto STATIC ${OPENPICO_PROTO_SRCS} ${OPENPICO_PROTO_HDRS})
add_library(openpico::proto ALIAS openpico_proto)

# Expose generated protobuf headers as SYSTEM so downstream first-party code keeps -Werror clean.
target_include_directories(openpico_proto SYSTEM PUBLIC "${OPENPICO_PROTO_GEN_DIR}")
target_link_libraries(openpico_proto
  PUBLIC
    protobuf::libprotobuf
  PRIVATE
    openpico::sanitizers
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(openpico_proto PRIVATE
    -Wno-unused-parameter
    -Wno-conversion
    -Wno-sign-conversion
    -Wno-shadow
    -Wno-deprecated-declarations
  )
endif()
