# ------------------------------------------------------------------------------
# centurion::protocol — generated Protobuf implementation behind a C++ module.
#
# protoc writes only into the build tree. Generated sources compile in their own
# target so project warning policy does not turn generated-code warnings into
# errors. The hand-authored module exposes no generated headers.
# ------------------------------------------------------------------------------

set(_centurion_proto_root "${CENTURION_SOURCE_ROOT}/protos")
set(_centurion_proto_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_centurion_proto_files
    "${_centurion_proto_root}/centurion/v1/common.proto"
    "${_centurion_proto_root}/centurion/v1/workflow.proto"
    "${_centurion_proto_root}/centurion/v1/activity.proto"
    "${_centurion_proto_root}/centurion/v1/run.proto"
    "${_centurion_proto_root}/centurion/v1/interaction.proto"
    "${_centurion_proto_root}/centurion/v1/workspace.proto"
    "${_centurion_proto_root}/centurion/v1/model.proto"
    "${_centurion_proto_root}/centurion/v1/agent.proto"
    "${_centurion_proto_root}/centurion/v1/artifact.proto"
    "${_centurion_proto_root}/centurion/v1/console.proto"
    "${_centurion_proto_root}/centurion/v1/health.proto")

set(_centurion_proto_sources
    "${_centurion_proto_generated}/centurion/v1/common.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/workflow.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/activity.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/run.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/interaction.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/workspace.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/model.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/agent.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/artifact.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/console.pb.cc"
    "${_centurion_proto_generated}/centurion/v1/health.pb.cc")
set(_centurion_proto_headers
    "${_centurion_proto_generated}/centurion/v1/common.pb.h"
    "${_centurion_proto_generated}/centurion/v1/workflow.pb.h"
    "${_centurion_proto_generated}/centurion/v1/activity.pb.h"
    "${_centurion_proto_generated}/centurion/v1/run.pb.h"
    "${_centurion_proto_generated}/centurion/v1/interaction.pb.h"
    "${_centurion_proto_generated}/centurion/v1/workspace.pb.h"
    "${_centurion_proto_generated}/centurion/v1/model.pb.h"
    "${_centurion_proto_generated}/centurion/v1/agent.pb.h"
    "${_centurion_proto_generated}/centurion/v1/artifact.pb.h"
    "${_centurion_proto_generated}/centurion/v1/console.pb.h"
    "${_centurion_proto_generated}/centurion/v1/health.pb.h")

add_custom_command(
  OUTPUT ${_centurion_proto_sources} ${_centurion_proto_headers}
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_centurion_proto_generated}"
  COMMAND
    "$<TARGET_FILE:protobuf::protoc>"
    "--proto_path=${_centurion_proto_root}"
    "--proto_path=${protobuf_SOURCE_DIR}/src"
    "--cpp_out=${_centurion_proto_generated}"
    "centurion/v1/common.proto"
    "centurion/v1/workflow.proto"
    "centurion/v1/activity.proto"
    "centurion/v1/run.proto"
    "centurion/v1/interaction.proto"
    "centurion/v1/workspace.proto"
    "centurion/v1/model.proto"
    "centurion/v1/agent.proto"
    "centurion/v1/artifact.proto"
    "centurion/v1/console.proto"
    "centurion/v1/health.proto"
  WORKING_DIRECTORY "${_centurion_proto_root}"
  DEPENDS protobuf::protoc ${_centurion_proto_files}
  COMMENT "Generating Centurion v1 Protocol Buffer sources"
  VERBATIM)

add_library(centurion_protocol_generated STATIC ${_centurion_proto_sources}
                                                ${_centurion_proto_headers}
                                                protocol_bridge.cpp)
target_include_directories(centurion_protocol_generated SYSTEM
                           PUBLIC "${_centurion_proto_generated}")
target_link_libraries(centurion_protocol_generated PUBLIC protobuf::libprotobuf)

add_library(centurion_protocol STATIC)
add_library(centurion::protocol ALIAS centurion_protocol)

target_sources(centurion_protocol PUBLIC FILE_SET CXX_MODULES FILES protocol.cppm)
target_sources(centurion_protocol PRIVATE protocol.cpp)

set_target_properties(centurion_protocol PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_protocol
  PRIVATE centurion::options centurion::warnings
          centurion_protocol_generated)
