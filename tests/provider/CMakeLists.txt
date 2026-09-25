add_executable(centurion_provider_tests provider_tests.cpp)

set_target_properties(centurion_provider_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_provider_tests
  PRIVATE centurion::provider centurion::activity centurion::async centurion::extension centurion::store
          centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_provider_tests
  TEST_PREFIX "centurion.provider."
  PROPERTIES LABELS "provider;unit")
