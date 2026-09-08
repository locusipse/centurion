# ------------------------------------------------------------------------------
# centurion::client — a protocol client with no execution dependency (ADR-0042,
# task 6471).
#
# This target intentionally links no daemon execution component: not
# centurion::store, centurion::workflow, centurion::model, centurion::activity,
# nor centurion::extension. `centurion_assert_target_architecture`'s
# CLIENT_LIBRARY_DIRECTORY rule (cmake/architecture.cmake) enforces that
# structurally at every configure, not merely by inspection of this file.
# ------------------------------------------------------------------------------
set(_client_grpc_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_client_proto_root "${PROJECT_SOURCE_DIR}/protos")
set(_client_grpc_sources)
foreach(_service IN ITEMS run interaction)
  add_custom_command(
    OUTPUT "${_client_grpc_generated}/centurion/v1/${_service}.grpc.pb.cc"
           "${_client_grpc_generated}/centurion/v1/${_service}.grpc.pb.h"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_client_grpc_generated}"
    COMMAND
      "$<TARGET_FILE:protobuf::protoc>"
      "--proto_path=${_client_proto_root}"
      "--proto_path=${protobuf_SOURCE_DIR}/src"
      "--grpc_out=${_client_grpc_generated}"
      "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
      "centurion/v1/${_service}.proto"
    WORKING_DIRECTORY "${_client_proto_root}"
    DEPENDS protobuf::protoc grpc_cpp_plugin
            "${_client_proto_root}/centurion/v1/${_service}.proto"
    COMMENT "Generating Centurion v1 ${_service} gRPC client stub (centurion::client)"
    VERBATIM)
  list(APPEND _client_grpc_sources
       "${_client_grpc_generated}/centurion/v1/${_service}.grpc.pb.cc")
endforeach()

add_library(centurion_client_grpc_generated STATIC ${_client_grpc_sources})
target_include_directories(centurion_client_grpc_generated SYSTEM
                           PUBLIC "${_client_grpc_generated}")
target_link_libraries(centurion_client_grpc_generated
                      PUBLIC grpc++ centurion_protocol_generated)

add_library(centurion_client STATIC)
add_library(centurion::client ALIAS centurion_client)

target_sources(centurion_client PUBLIC FILE_SET CXX_MODULES FILES client.cppm)
target_sources(centurion_client PRIVATE client.cpp client_bridge.cpp)

set_target_properties(centurion_client PROPERTIES CXX_MODULE_STD ON)

# client_bridge.cpp reaches generated Protobuf/gRPC headers directly (they do
# not compile inside a C++ module unit on the pinned toolchain), so it stays
# off `import std;`, matching every other plain-translation-unit transport
# adapter in the repository. It is a plain (non-module) translation unit that
# `import`s `centurion.client` for its Protobuf-free declarations and defines
# them out of line, so it needs no `module;`/`module centurion.client;`
# framing of its own.
set_source_files_properties(client_bridge.cpp PROPERTIES CXX_MODULE_STD OFF)

target_link_libraries(
  centurion_client
  PRIVATE centurion_protocol_generated centurion_client_grpc_generated grpc++
          centurion::config
          centurion::crypto
          centurion::identity
          centurion::options
          centurion::warnings)
