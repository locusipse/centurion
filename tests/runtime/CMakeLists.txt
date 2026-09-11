add_executable(centurion_runtime_policy_tests runtime_policy_tests.cpp)

set_target_properties(centurion_runtime_policy_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_runtime_policy_tests
  PRIVATE centurion::runtime_policy centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_runtime_policy_tests
  TEST_PREFIX "centurion.runtime_policy."
  PROPERTIES LABELS "runtime;configuration;budget")

# ADR-0052's composition seam: the fast in-tree controls for what a supplied
# extension registry adds and what an unset one must leave untouched. This is
# deliberately not left to `tests/source_consumer`'s independent-acceptance
# scenario alone -- that scenario costs a second full Centurion build, so it is
# the wrong place for the regression control on a public configuration field.
add_executable(centurion_extension_composition_tests extension_composition_tests.cpp)

set_target_properties(centurion_extension_composition_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_extension_composition_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_extension_composition_tests
  PRIVATE centurion::runtime centurion::extension centurion::activity centurion::async centurion::runtime_policy
          centurion::store centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_extension_composition_tests
  TEST_PREFIX "centurion.runtime.extension-composition."
  PROPERTIES LABELS "runtime;extension;composition;adr-0052;integration")
