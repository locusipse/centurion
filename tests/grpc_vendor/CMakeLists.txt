# gRPC vendor build-smoke (task 5289, ADR-0032).
#
# Proves the vendored gRPC C++ runtime, the grpc_cpp_plugin code generator, and
# the reused Protobuf all configure offline and link. This is NOT the transport
# adapter (tasks 5290+): it opens no listener and registers no service handler.
#
# Generated .pb/.grpc.pb sources compile in this plain (non-module) target;
# gRPC/proto headers cannot live in a C++ module unit on the pinned toolchain
# (ADR-0027). The target intentionally omits centurion::warnings so generated
# code is not held to the project's -Werror policy.

set(_smoke_generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${_smoke_generated}")

add_custom_command(
  OUTPUT
    "${_smoke_generated}/smoke.pb.cc" "${_smoke_generated}/smoke.pb.h"
    "${_smoke_generated}/smoke.grpc.pb.cc" "${_smoke_generated}/smoke.grpc.pb.h"
  COMMAND
    "$<TARGET_FILE:protobuf::protoc>"
    "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}"
    "--cpp_out=${_smoke_generated}"
    "--grpc_out=${_smoke_generated}"
    "--plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>"
    "smoke.proto"
  DEPENDS protobuf::protoc grpc_cpp_plugin
          "${CMAKE_CURRENT_SOURCE_DIR}/smoke.proto"
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
  COMMENT "Generating gRPC vendor smoke stubs"
  VERBATIM)

add_executable(
  centurion_grpc_vendor_smoke_tests
  "${_smoke_generated}/smoke.pb.cc"
  "${_smoke_generated}/smoke.grpc.pb.cc"
  grpc_vendor_smoke_tests.cpp)

target_include_directories(centurion_grpc_vendor_smoke_tests SYSTEM
                           PRIVATE "${_smoke_generated}")

target_link_libraries(
  centurion_grpc_vendor_smoke_tests
  PRIVATE grpc++ protobuf::libprotobuf centurion::options
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_grpc_vendor_smoke_tests
  TEST_PREFIX "centurion.grpc_vendor."
  PROPERTIES LABELS "grpc;vendor;smoke")
