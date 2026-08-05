if(NOT DEFINED CENTURION_EXECUTABLE OR NOT DEFINED TEST_ROOT)
  message(FATAL_ERROR "CENTURION_EXECUTABLE and TEST_ROOT are required")
endif()

file(REMOVE_RECURSE "${TEST_ROOT}")
file(MAKE_DIRECTORY "${TEST_ROOT}")
set(input_path "${TEST_ROOT}/stdin.txt")
file(WRITE "${input_path}" "input-that-must-not-be-consumed\n")

# The first execution of a freshly linked image pays a one-time platform cost
# unrelated to the CLI's own work: macOS validates the whole code signature on
# first exec and caches the result per file, and the sanitizer-instrumented
# centurion-cli binary is several hundred megabytes. That first exec takes six
# to eight seconds while every later one takes about 0.1, so the measured
# invocation below would spend its entire budget on image validation. Pay it
# here, outside the measured invocation, under a budget generous enough that
# only a genuinely wedged image can reach it. The output and status are
# deliberately discarded: exec alone pays the validation, and every behavioral
# claim about the binary belongs to the measured invocation.
# The warm-up runs under its own sandboxed HOME for the same reason the
# measured invocation below does: no invocation in this script may reach the
# operator's real daemon configuration. `warmup-home` is a sibling of the
# ${TEST_ROOT}/.centurion path the assertion below inspects, so sandboxing the
# warm-up cannot mask or manufacture that assertion's outcome.
file(MAKE_DIRECTORY "${TEST_ROOT}/warmup-home")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "HOME=${TEST_ROOT}/warmup-home"
          "${CENTURION_EXECUTABLE}" --help
  OUTPUT_QUIET
  ERROR_QUIET
  RESULT_VARIABLE warmup_result
  TIMEOUT 60)
# Overrunning the budget, or exiting non-zero, means the warm-up itself is
# wedged. Without this the failure surfaces sixty seconds later as the measured
# invocation's `TIMEOUT 2` and reports a misleading exit-status mismatch, so say
# what actually happened here — matching the WARN the C++ warm-up already emits
# in tests/support/process_warmup.cppm. RESULT_VARIABLE holds a non-numeric
# description on timeout, so this compares as a string rather than with EQUAL.
if(NOT warmup_result STREQUAL "0")
  message(WARNING
          "warm-up exec of ${CENTURION_EXECUTABLE} did not succeed within 60s: ${warmup_result}; "
          "the measured invocation below may still pay first-exec image validation")
endif()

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
