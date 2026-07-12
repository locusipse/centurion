add_executable(centurion_daemon_tests daemon_tests.cpp)

set_target_properties(centurion_daemon_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_daemon_tests
  PRIVATE centurion::daemon_app centurion::service centurion::notify
          centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_daemon_tests
  TEST_PREFIX "centurion.daemon."
  PROPERTIES LABELS "daemon;integration")
