add_executable(centurion_recorded_launch_tests recorded_launch_tests.cpp)

set_target_properties(centurion_recorded_launch_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(centurion_recorded_launch_tests PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_recorded_launch_tests
  PRIVATE centurion::recorded_launch centurion::async centurion::exec centurion::store centurion::options
          centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_recorded_launch_tests
  TEST_PREFIX "centurion.recorded_launch."
  PROPERTIES LABELS "recorded_launch;unit")
