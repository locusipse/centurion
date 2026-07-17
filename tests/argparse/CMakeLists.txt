add_executable(centurion_argparse_tests argparse_tests.cpp)

set_target_properties(centurion_argparse_tests PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_argparse_tests
  PRIVATE centurion::argparse centurion::options centurion::warnings Catch2::Catch2WithMain
          centurion_catch2_compat)

catch_discover_tests(
  centurion_argparse_tests
  TEST_PREFIX "centurion.argparse."
  PROPERTIES LABELS "argparse")
