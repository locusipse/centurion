# Owner-only Unix-socket gRPC RunService listener tests (task 5292, scenario 1967,
# ADR-0032 "Transport parity, identity, and secure configuration" + "gRPC
# completion and shutdown ownership" + decision 835).
#
# Drives a real gRPC client stub over an owner-only Unix-domain socket against the
# async `unix_listener`: the happy path (owner-only socket, explicit mapped
# principal, canonical StartRun/GetRun/WatchRun), bind-time stale-socket recovery,
# reject-second-daemon, and owner-only enforcement. gRPC/Protobuf headers are
# SYSTEM includes, so the project -Werror policy still applies to the harness's
# own code.

add_executable(centurion_grpc_unix_listener_tests grpc_unix_listener_tests.cpp)

# No CXX_MODULE_STD here: this target consumes modules (centurion.async/store)
# but authors no module unit of its own, matching the sibling grpc_inprocess /
# run_service test targets.

target_compile_definitions(
  centurion_grpc_unix_listener_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_grpc_unix_listener_tests
  PRIVATE centurion::daemon_grpc_unix centurion::daemon_service centurion::daemon_model centurion_run_grpc_generated
          centurion_console_grpc_generated centurion::runtime_policy centurion::store centurion::async centurion::notify grpc++ centurion::options
          centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_grpc_unix_listener_tests
  TEST_PREFIX "centurion.grpc_unix."
  PROPERTIES LABELS "grpc;unix;listener;integration")
