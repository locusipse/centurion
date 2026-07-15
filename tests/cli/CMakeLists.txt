add_executable(centurion_cli_tests cli_tests.cpp)

set_target_properties(centurion_cli_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_cli_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_cli_tests
  PRIVATE centurion::cli_app centurion::daemon_service centurion::async
          centurion::notify centurion::store
          centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_cli_tests
  TEST_PREFIX "centurion.cli."
  PROPERTIES LABELS "cli;integration")
