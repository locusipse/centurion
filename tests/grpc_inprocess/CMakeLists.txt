# In-process gRPC RunService parity harness (task 5291, scenario 1966,
# ADR-0032 "Transport parity …" + "One application authority and one semantic
# contract").
#
# Drives real gRPC in-process calls (a synchronous client stub over the server's
# in-process channel) against the async in-process adapter, and compares every
# normalized outcome to the embedded application adapter reached through the same
# shared dispatch boundary. gRPC/Protobuf headers are SYSTEM includes, so the
# project -Werror policy still applies to the harness's own code.

add_executable(centurion_grpc_inprocess_parity_tests grpc_inprocess_parity_tests.cpp)

# No CXX_MODULE_STD here: this target consumes modules (centurion.async/store)
# but authors no module unit of its own, matching the sibling run_service /
# tcp_listener test targets. Their shared attachment of the header-forward-
# declared store types with `run_service`'s definition is what lets a plain TU
# that also `import centurion.store` construct a `run_service` and link.

target_compile_definitions(
  centurion_grpc_inprocess_parity_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_grpc_inprocess_parity_tests
  PRIVATE centurion::daemon_grpc_inprocess centurion::daemon_service centurion_run_grpc_generated
          centurion::store centurion::async centurion::notify grpc++ centurion::options centurion::warnings
          SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_grpc_inprocess_parity_tests
  TEST_PREFIX "centurion.grpc_inprocess."
  PROPERTIES LABELS "grpc;inprocess;parity;integration")
