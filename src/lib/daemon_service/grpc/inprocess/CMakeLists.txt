# ------------------------------------------------------------------------------
# centurion::daemon_grpc_inprocess — the in-process gRPC RunService adapter
# (ADR-0032 "Transport parity …" + "gRPC completion and shutdown ownership",
# task 5291).
#
# This is a narrow transport target: with `centurion::daemon_grpc` it is one of
# the only targets that link gRPC (ADR-0032's "only the narrow transport targets
# link gRPC" rule). It has two halves:
#
#   * the generated RunService gRPC service/stub (grpc_cpp_plugin output),
#     compiled without the project -Werror policy — generated code is not held to
#     it, matching src/lib/protocol and tests/grpc_vendor. Only the *service*
#     stub is generated here; the message types are reused from
#     `centurion_protocol_generated` (protoc --cpp_out already produced them), so
#     nothing is compiled twice and there is no ODR duplication.
#   * inprocess_server.hpp/.cpp — the plain header-boundary pair that owns the
#     async server, its completion queue, and the routing through the shared
#     `centurion::service::dispatch_*` boundary onto the one `run_service`.
#
# The Unix-socket (5292) and TLS/TCP (5293) listeners will build on the same
# completion runtime and the same shared dispatch boundary.
# ------------------------------------------------------------------------------

set(_inprocess_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_run_proto_root "${CENTURION_SOURCE_ROOT}/protos")

# Generate ONLY the gRPC service stub for run.proto; the message .pb.{h,cc} are
# owned by centurion_protocol_generated and reused via its public include dir.
add_custom_command(
  OUTPUT "${_inprocess_generated}/centurion/v1/run.grpc.pb.cc"
         "${_inprocess_generated}/centurion/v1/run.grpc.pb.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_inprocess_generated}"
  COMMAND
    "$<TARGET_FILE:protobuf::protoc>"
    "--proto_path=${_run_proto_root}"
    "--proto_path=${protobuf_SOURCE_DIR}/src"
    "--grpc_out=${_inprocess_generated}"
    "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
    "centurion/v1/run.proto"
  WORKING_DIRECTORY "${_run_proto_root}"
  DEPENDS protobuf::protoc grpc_cpp_plugin "${_run_proto_root}/centurion/v1/run.proto"
  COMMENT "Generating Centurion v1 RunService gRPC stubs (in-process adapter)"
  VERBATIM)

# The generated service stub: reuses the message types + generated include dir
# from centurion_protocol_generated (PUBLIC), and links the gRPC C++ surface.
add_library(centurion_run_grpc_generated STATIC
            "${_inprocess_generated}/centurion/v1/run.grpc.pb.cc")
target_include_directories(centurion_run_grpc_generated SYSTEM
                           PUBLIC "${_inprocess_generated}")
target_link_libraries(centurion_run_grpc_generated
                      PUBLIC grpc++ centurion_protocol_generated)

# ConsoleService is a sibling application surface, so its generated service
# stub follows the same single-owner pattern as RunService.  The TLS adapter
# consumes it for the authenticated WatchConsole and WatchModels streams.
add_custom_command(
  OUTPUT "${_inprocess_generated}/centurion/v1/console.grpc.pb.cc"
         "${_inprocess_generated}/centurion/v1/console.grpc.pb.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_inprocess_generated}"
  COMMAND
    "$<TARGET_FILE:protobuf::protoc>"
    "--proto_path=${_run_proto_root}"
    "--proto_path=${protobuf_SOURCE_DIR}/src"
    "--grpc_out=${_inprocess_generated}"
    "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
    "centurion/v1/console.proto"
  WORKING_DIRECTORY "${_run_proto_root}"
  DEPENDS protobuf::protoc grpc_cpp_plugin "${_run_proto_root}/centurion/v1/console.proto"
  COMMENT "Generating Centurion v1 ConsoleService gRPC stubs"
  VERBATIM)

add_library(centurion_console_grpc_generated STATIC
            "${_inprocess_generated}/centurion/v1/console.grpc.pb.cc")
target_include_directories(centurion_console_grpc_generated SYSTEM
                           PUBLIC "${_inprocess_generated}")
target_link_libraries(centurion_console_grpc_generated
                      PUBLIC grpc++ centurion_protocol_generated)

# ArtifactService is another application surface consumed by the TLS adapter.
# Its generated service stub follows the same single-owner pattern as RunService
# and ConsoleService, while the message types remain owned by
# centurion_protocol_generated.
add_custom_command(
  OUTPUT "${_inprocess_generated}/centurion/v1/artifact.grpc.pb.cc"
         "${_inprocess_generated}/centurion/v1/artifact.grpc.pb.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_inprocess_generated}"
  COMMAND
    "$<TARGET_FILE:protobuf::protoc>"
    "--proto_path=${_run_proto_root}"
    "--proto_path=${protobuf_SOURCE_DIR}/src"
    "--grpc_out=${_inprocess_generated}"
    "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
    "centurion/v1/artifact.proto"
  WORKING_DIRECTORY "${_run_proto_root}"
  DEPENDS protobuf::protoc grpc_cpp_plugin "${_run_proto_root}/centurion/v1/artifact.proto"
  COMMENT "Generating Centurion v1 ArtifactService gRPC stubs"
  VERBATIM)

add_library(centurion_artifact_grpc_generated STATIC
            "${_inprocess_generated}/centurion/v1/artifact.grpc.pb.cc")
target_include_directories(centurion_artifact_grpc_generated SYSTEM
                           PUBLIC "${_inprocess_generated}")
target_link_libraries(centurion_artifact_grpc_generated
                      PUBLIC grpc++ centurion_protocol_generated)

# The adapter proper — held to the project warning policy.
add_library(centurion_daemon_grpc_inprocess STATIC)
add_library(centurion::daemon_grpc_inprocess ALIAS centurion_daemon_grpc_inprocess)

target_sources(
  centurion_daemon_grpc_inprocess
  PRIVATE inprocess_server.cpp
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         inprocess_server.hpp)

set_target_properties(centurion_daemon_grpc_inprocess PROPERTIES CXX_MODULE_STD ON)

# The generated header is reached as "run.grpc.pb.h"; its own nested include of
# "centurion/v1/run.pb.h" resolves through centurion_protocol_generated.
target_include_directories(centurion_daemon_grpc_inprocess SYSTEM
                           PRIVATE "${_inprocess_generated}/centurion/v1")

target_link_libraries(
  centurion_daemon_grpc_inprocess
  PUBLIC centurion::async
  PRIVATE centurion_run_grpc_generated centurion::daemon_grpc centurion::daemon_service
          grpc++ centurion::options centurion::warnings)
