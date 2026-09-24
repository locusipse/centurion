add_executable(centurion_exec_tests exec_tests.cpp encoding_tests.cpp limits_tests.cpp telemetry_tests.cpp launch_evidence_tests.cpp classification_tests.cpp transcript_tests.cpp scratch_tests.cpp policy_tests.cpp)

set_target_properties(centurion_exec_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_exec_tests
  PRIVATE centurion::crypto centurion::exec centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_exec_tests
  TEST_PREFIX "centurion.exec."
  PROPERTIES LABELS "exec;unit")
