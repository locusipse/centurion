# On-demand shared-host bootstrap tests (task 6474, ADR-0049). The suite drives
# real `flock` contention, real live processes, and real `AF_UNIX` listeners: the
# two properties it exists to prove -- that exactly one caller owns an identity,
# and that a live owner survives reused-pid evidence -- cannot be established
# against mocks, and each carries a control that fails when the mechanism is
# removed.
#
# The retirement suite (task 6475, ADR-0050) is here for the same reason: its
# admission/drain race and its retract-before-release ordering are properties of
# real threads and a real lock file, and each likewise carries a control.
# The shutdown suite (task 6476, ADR-0051) joins them for the same reason again: a bounded drain,
# a deadline that must fire while a real thread is blocked, and a forced path that must leave a real
# `flock` held are all properties of real threads, real files, and real durable state. Each of its
# three claims carries a control that fails when the mechanism is removed.
add_executable(centurion_host_tests host_bootstrap_tests.cpp host_retirement_tests.cpp host_shutdown_tests.cpp)

set_target_properties(centurion_host_tests PROPERTIES CXX_MODULE_STD ON)

# The retirement suite reads real durable evidence, so it needs the migration set.
target_compile_definitions(centurion_host_tests PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_host_tests
  PRIVATE centurion::config centurion::crypto centurion::extension centurion::host centurion::runtime_policy
          centurion::store centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_host_tests
  TEST_PREFIX "centurion.host."
  PROPERTIES LABELS "host;bootstrap;retirement;shutdown;concurrency;unit")

# ------------------------------------------------------------------------------
# The composed host lifecycle (ADR-0053, task 6740). Separate from
# `centurion_host_tests` because it links the daemon's composition target, which
# is what carries the first production edge onto `centurion::host`. Its prefix
# contains `host` by construction rather than by the coincidence task 6789
# recorded, so `ctest --preset asan -R host` exercises it.
# ------------------------------------------------------------------------------
add_executable(centurion_host_lifecycle_tests host_lifecycle_composition_tests.cpp)

set_target_properties(centurion_host_lifecycle_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(centurion_host_lifecycle_tests
                           PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_host_lifecycle_tests
  PRIVATE centurion::daemon_lifecycle centurion::host centurion::runtime centurion::config centurion::store
          centurion::workflow centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_host_lifecycle_tests
  TEST_PREFIX "centurion.host.lifecycle-composition."
  PROPERTIES LABELS "host;lifecycle;liveness;composition;adr-0053;integration")
