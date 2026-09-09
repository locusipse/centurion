# On-demand shared-host bootstrap tests (task 6474, ADR-0049). The suite drives
# real `flock` contention, real live processes, and real `AF_UNIX` listeners: the
# two properties it exists to prove -- that exactly one caller owns an identity,
# and that a live owner survives reused-pid evidence -- cannot be established
# against mocks, and each carries a control that fails when the mechanism is
# removed.
add_executable(centurion_host_tests host_bootstrap_tests.cpp)

set_target_properties(centurion_host_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_host_tests
  PRIVATE centurion::config centurion::crypto centurion::extension centurion::host centurion::store
          centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_host_tests
  TEST_PREFIX "centurion.host."
  PROPERTIES LABELS "host;bootstrap;concurrency;unit")
