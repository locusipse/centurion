if(NOT DEFINED CENTURION_EXECUTABLE OR NOT DEFINED TEST_ROOT)
  message(FATAL_ERROR "CENTURION_EXECUTABLE and TEST_ROOT are required")
endif()

file(REMOVE_RECURSE "${TEST_ROOT}")
file(MAKE_DIRECTORY "${TEST_ROOT}")
set(input_path "${TEST_ROOT}/stdin.txt")
file(WRITE "${input_path}" "input-that-must-not-be-consumed\n")

execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "HOME=${TEST_ROOT}" "${CENTURION_EXECUTABLE}"
  INPUT_FILE "${input_path}"
  OUTPUT_VARIABLE stdout
  ERROR_VARIABLE stderr
  RESULT_VARIABLE result
  TIMEOUT 2)

set(expected_stderr
    "usage: centurion run <start|show|watch> [--config-dir <path>] [flags]\n")
if(NOT result EQUAL 2)
  message(FATAL_ERROR "no-argument exit status changed: expected 2, got ${result}")
endif()
if(NOT stdout STREQUAL "")
  message(FATAL_ERROR "no-argument stdout changed: [${stdout}]")
endif()
if(NOT stderr STREQUAL expected_stderr)
  message(FATAL_ERROR
          "no-argument stderr changed: expected [${expected_stderr}], got [${stderr}]")
endif()
if(EXISTS "${TEST_ROOT}/.centurion")
  message(FATAL_ERROR "non-interactive no-argument invocation touched daemon configuration")
endif()

file(READ "${input_path}" input_after)
if(NOT input_after STREQUAL "input-that-must-not-be-consumed\n")
  message(FATAL_ERROR "non-interactive no-argument invocation changed its redirected input")
endif()
