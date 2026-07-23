add_executable(centurion_protocol_tests protocol_contract_tests.cpp)

target_link_libraries(
  centurion_protocol_tests
  PRIVATE centurion_protocol_generated centurion::options centurion::warnings
          Catch2::Catch2WithMain centurion_catch2_compat)

target_compile_definitions(centurion_protocol_tests PRIVATE CENTURION_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

catch_discover_tests(centurion_protocol_tests PROPERTIES LABELS "protocol;contract")
