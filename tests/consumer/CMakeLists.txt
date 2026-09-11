# Consumer acceptance (task 6478, scenarios 2687/2688/2689/2690). Drives
# `centurion::client` against a real owner-only Unix listener and a real
# `centurion::daemon::runtime` composed with a consumer-owned extension
# registry, proving reconnect, cancellation, crash recovery, liveness holds and
# validated result evidence.
#
# These are deliberately in-tree. `tests/source_consumer`'s independent-
# acceptance scenario costs a second full Centurion build (1800 s ctest
# timeout), so it keeps only the claim that needs a second build -- that a
# consumer links and runs against public targets alone with the staged source
# deleted. Everything that is a property of the client's cursor arithmetic, the
# runtime's result validation, or the host's retirement evidence is proven here
# instead, at a fraction of the cost. `tests/runtime/extension_composition_tests.cpp`
# established that split for ADR-0052's composition seam; this extends it.
#
# The target links `centurion::client` alongside execution components only
# because the *harness* needs them to stand a host up and seed durable state.
# `cmake/architecture.cmake`'s CLIENT_LIBRARY_DIRECTORY rule is what constrains
# `src/lib/client/` itself, and `tests/architecture/` exercises that rule
# directly; nothing here weakens it.
# The out-of-process consumer host the crash and restart cases drive. A separate
# executable rather than a fork() from the test binary: by the time those cases
# run the test process already holds gRPC's threads and locks, and a fork copies
# that state into a child where those threads do not exist. See the file's own
# header for the symptom that produced.
add_executable(centurion_consumer_host_fixture consumer_host_main.cpp)

set_target_properties(centurion_consumer_host_fixture PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_consumer_host_fixture
  PRIVATE centurion::runtime centurion::extension centurion::activity centurion::async centurion::config centurion::store
          centurion::warnings)

add_executable(centurion_consumer_acceptance_tests consumer_reconnect_tests.cpp consumer_recovery_tests.cpp)

add_dependencies(centurion_consumer_acceptance_tests centurion_consumer_host_fixture)

set_target_properties(centurion_consumer_acceptance_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_consumer_acceptance_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_CONSUMER_HOST_BINARY="$<TARGET_FILE:centurion_consumer_host_fixture>")

target_link_libraries(
  centurion_consumer_acceptance_tests
  PRIVATE centurion::client
          centurion::daemon_grpc_unix
          centurion::daemon_service
          centurion::runtime
          centurion::host
          centurion::extension
          centurion::activity
          centurion::store
          centurion::async
          centurion::config
          centurion::identity
          centurion::notify
          centurion::options
          centurion::warnings
          SQLite::SQLite3
          Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_consumer_acceptance_tests
  TEST_PREFIX "centurion.consumer."
  PROPERTIES LABELS "consumer;client;runtime;acceptance;integration")
