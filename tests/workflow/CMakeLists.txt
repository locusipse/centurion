add_executable(centurion_workflow_tests workflow_worker_tests.cpp lua_contract_admission_tests.cpp)

set_target_properties(centurion_workflow_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_workflow_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_workflow_tests
  PRIVATE centurion::command_exec centurion::exec centurion::workflow centurion::lua centurion::extension centurion::activity centurion::notify
          centurion::runtime_policy centurion::options centurion::warnings SQLite::SQLite3 Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(centurion_workflow_tests TEST_PREFIX "centurion.workflow."
                     PROPERTIES LABELS "workflow")
