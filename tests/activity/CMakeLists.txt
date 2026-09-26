add_executable(centurion_activity_tests activity_contract_dispatch_tests.cpp activity_worker_tests.cpp)

set_target_properties(centurion_activity_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_activity_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_activity_tests
  PRIVATE centurion::activity centurion::async centurion::runtime_policy centurion::store
          centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_activity_tests
  TEST_PREFIX "centurion.activity."
  PROPERTIES LABELS "activity;unit")
