add_executable(centurion_crypto_tests crypto_tests.cpp)

set_target_properties(centurion_crypto_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_crypto_tests
  PRIVATE centurion::crypto centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_crypto_tests
  TEST_PREFIX "centurion.crypto."
  PROPERTIES LABELS "crypto")
