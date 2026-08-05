add_executable(centurion_protocol_tests protocol_contract_tests.cpp)

target_link_libraries(
  centurion_protocol_tests
  PRIVATE centurion_protocol_generated centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

target_compile_definitions(centurion_protocol_tests PRIVATE CENTURION_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

# TEST_PREFIX is load-bearing, not cosmetic: without it this suite's cases are
# registered under their bare Catch2 names, so `ctest -R protocol` matches
# unrelated cases in other suites and reports green while never running a single
# wire-golden assertion — a false pass for exactly the spot check a Protobuf
# compatibility change invites. The prefix makes the suite selectable by a
# stable, unambiguous regex, as every other suite already is.
catch_discover_tests(
  centurion_protocol_tests
  TEST_PREFIX "centurion.protocol."
  PROPERTIES LABELS "protocol;contract")
