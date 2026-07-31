# gRPC completion-op runtime adapter harness (task 5290, scenario 1963,
# ADR-0032 "gRPC completion and shutdown ownership").
#
# Unlike the vendor smoke target this compiles no generated Protobuf code, so
# it keeps the project's warnings/-Werror policy; gRPC's own headers are
# SYSTEM includes. Real completion-queue events are produced with grpc::Alarm,
# so the adapter is exercised against gRPC's actual delivery machinery without
# opening any listener (listeners are tasks 5291+).

add_executable(centurion_grpc_runtime_tests grpc_runtime_tests.cpp)

set_target_properties(centurion_grpc_runtime_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_grpc_runtime_tests
  PRIVATE centurion::daemon_grpc centurion::async grpc++ centurion::options
          centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_grpc_runtime_tests
  TEST_PREFIX "centurion.grpc_runtime."
  PROPERTIES LABELS "grpc;runtime;unit")
