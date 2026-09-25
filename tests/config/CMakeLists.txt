add_executable(centurion_config_tests config_tests.cpp schema_tests.cpp loader_tests.cpp provider_tests.cpp service_plane_tests.cpp)

set_target_properties(centurion_config_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_config_tests
  PRIVATE centurion::config etc::config centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_config_tests
  TEST_PREFIX "centurion.config."
  PROPERTIES LABELS "config")
