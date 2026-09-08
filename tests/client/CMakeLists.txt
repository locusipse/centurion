# Protocol client tests (task 6471, ADR-0042/0047). Drives `centurion::client`
# against a real owner-only Unix gRPC listener; the fixture side needs
# `centurion::store` to seed the database, but `centurion::client` itself never
# links it -- that structural guarantee is proven independently by
# tests/architecture's CLIENT_LIBRARY_DIRECTORY cases.

add_executable(centurion_client_tests client_tests.cpp)

target_compile_definitions(
  centurion_client_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_client_tests
  PRIVATE centurion::client centurion::daemon_grpc_unix centurion::daemon_service centurion::store centurion::async
          centurion::identity centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_client_tests
  TEST_PREFIX "centurion.client."
  PROPERTIES LABELS "client;grpc;unix;integration")
