add_executable(centurion_runtime_policy_tests runtime_policy_tests.cpp)

set_target_properties(centurion_runtime_policy_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_runtime_policy_tests
  PRIVATE centurion::runtime_policy centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_runtime_policy_tests
  TEST_PREFIX "centurion.runtime_policy."
  PROPERTIES LABELS "runtime;configuration;budget")
