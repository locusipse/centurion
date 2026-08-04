add_executable(centurion_cli_tests cli_tests.cpp)

set_target_properties(centurion_cli_tests PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_cli_tests
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations"
          CENTURION_CLI_BINARY="$<TARGET_FILE:centurion-cli>")

target_link_libraries(
  centurion_cli_tests
  PRIVATE centurion::cli_app centurion_cli_grpc_generated grpc++
          centurion::daemon_service centurion::daemon_model centurion::async
          centurion::notify centurion::store
          centurion::options centurion::warnings centurion::test_support SQLite::SQLite3
          Catch2::Catch2WithMain centurion_catch2_compat)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(centurion_cli_tests PRIVATE util)
endif()

catch_discover_tests(
  centurion_cli_tests
  TEST_PREFIX "centurion.cli."
  PROPERTIES LABELS "cli;integration")

add_test(
  NAME centurion.cli.noninteractive-black-box
  COMMAND
    "${CMAKE_COMMAND}" -DCENTURION_EXECUTABLE=$<TARGET_FILE:centurion-cli>
    -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/noninteractive-black-box
    -P ${CMAKE_CURRENT_SOURCE_DIR}/noninteractive_black_box.cmake)
# The ctest-level TIMEOUT is a backstop, not the assertion: the script's own
# `TIMEOUT 2` on the measured invocation is what holds the CLI to a
# non-interactive fast exit, and that budget is unchanged. This one has to also
# cover the script's cold-exec warm-up, which absorbs the platform's one-time
# code-signature validation of a freshly linked sanitizer image (six to eight
# seconds measured, budgeted at sixty) before anything is measured.
set_tests_properties(centurion.cli.noninteractive-black-box
                     PROPERTIES LABELS "cli;black-box;compatibility" TIMEOUT 90)
