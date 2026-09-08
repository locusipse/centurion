add_executable(centurion_extension_tests contract_diagnostic_tests.cpp extension_registry_tests.cpp)

set_target_properties(centurion_extension_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_extension_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_extension_tests
  PRIVATE centurion::activity centurion::async centurion::extension centurion::store
          centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_extension_tests
  TEST_PREFIX "centurion.extension."
  PROPERTIES LABELS "extension;unit")
