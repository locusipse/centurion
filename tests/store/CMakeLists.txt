add_executable(centurion_store_tests activity_contract_tests.cpp activity_effect_record_tests.cpp activity_repository_tests.cpp generalized_turn_migration_tests.cpp
                                     command_execution_ledger_tests.cpp
                                     command_network_access_tests.cpp
                                     command_observation_tests.cpp
                                     command_policy_tests.cpp
                                     workspace_execution_lease_tests.cpp
                                     console_repository_tests.cpp interaction_repository_tests.cpp
                                     console_schema_tests.cpp model_registry_repository_tests.cpp run_control_repository_tests.cpp store_tests.cpp
                                     turn_repository_tests.cpp workflow_bundle_tests.cpp workflow_repository_tests.cpp workspace_repository_tests.cpp)

set_target_properties(centurion_store_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_store_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_STORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

target_link_libraries(
  centurion_store_tests
  PRIVATE centurion::crypto centurion::runtime_policy centurion::store centurion::test_migration_ladder centurion::options centurion::warnings SQLite::SQLite3
          Catch2::Catch2 centurion_catch2_compat)

catch_discover_tests(
  centurion_store_tests
  TEST_PREFIX "centurion.store."
  PROPERTIES LABELS "store;unit")
