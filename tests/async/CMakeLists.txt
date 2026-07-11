add_executable(centurion_async_tests async_tests.cpp)

set_target_properties(centurion_async_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_async_tests
  PRIVATE centurion::async centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_async_tests
  TEST_PREFIX "centurion.async."
  PROPERTIES LABELS "async;unit")
