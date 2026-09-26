add_executable(centurion_command_exec_tests command_exec_tests.cpp)

set_target_properties(centurion_command_exec_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_command_exec_tests
  PRIVATE centurion::activity centurion::async centurion::command_exec centurion::exec centurion::extension centurion::store centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_command_exec_tests
  TEST_PREFIX "centurion.command_exec."
  PROPERTIES LABELS "command_exec;unit")
