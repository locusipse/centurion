# ------------------------------------------------------------------------------
# The fixture vendor: a stand-in for `claude` / `codex` that provider-activity
# tests launch instead of a real vendor CLI (plan 1045 task 6595). Test-only;
# never installed.
# ------------------------------------------------------------------------------
add_executable(centurion_fixture_vendor fixture_vendor.cpp)

set_target_properties(centurion_fixture_vendor PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_fixture_vendor PRIVATE centurion::options centurion::warnings)

add_executable(centurion_fixture_vendor_tests fixture_vendor_tests.cpp)

add_dependencies(centurion_fixture_vendor_tests centurion_fixture_vendor)

set_target_properties(centurion_fixture_vendor_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(centurion_fixture_vendor_tests
                           PRIVATE CENTURION_FIXTURE_VENDOR="$<TARGET_FILE:centurion_fixture_vendor>"
                                   CENTURION_PROVIDER_CAPTURES="${PROJECT_SOURCE_DIR}/tests/provider/captures")

target_link_libraries(
  centurion_fixture_vendor_tests
  PRIVATE centurion::exec centurion::options centurion::warnings etc::json Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_fixture_vendor_tests
  TEST_PREFIX "centurion.fixture_vendor."
  PROPERTIES LABELS "fixture_vendor;exec;unit")
