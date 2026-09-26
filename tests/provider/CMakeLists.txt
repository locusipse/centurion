add_executable(centurion_provider_tests claude_tests.cpp codex_tests.cpp environment_tests.cpp launch_tests.cpp provider_tests.cpp readiness_tests.cpp)

add_dependencies(centurion_provider_tests centurion_fixture_vendor)

set_target_properties(centurion_provider_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(centurion_provider_tests
                           PRIVATE CENTURION_FIXTURE_VENDOR="$<TARGET_FILE:centurion_fixture_vendor>"
                                   CENTURION_PROVIDER_CAPTURES="${PROJECT_SOURCE_DIR}/tests/provider/captures")

target_link_libraries(
  centurion_provider_tests
  PRIVATE centurion::provider centurion::config centurion::exec etc::json centurion::activity centurion::async centurion::extension centurion::store
          centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_provider_tests
  TEST_PREFIX "centurion.provider."
  PROPERTIES LABELS "provider;unit")
