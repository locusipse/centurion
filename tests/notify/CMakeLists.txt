# ------------------------------------------------------------------------------
# centurion.notify unit tests.
# ------------------------------------------------------------------------------
add_executable(centurion_notify_tests notify_tests.cpp)

set_target_properties(centurion_notify_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_notify_tests
  PRIVATE centurion::notify centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_notify_tests
  TEST_PREFIX "centurion.notify."
  PROPERTIES LABELS "notify;unit")
