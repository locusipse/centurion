# Compile a single source with the bare compiler and require failure containing
# ETC_MARKER. Used as a harness self-check (sentinel) so a broken marker grep
# cannot silently pass every compile-fail fixture.
foreach(_required ETC_CXX_COMPILER ETC_SOURCE ETC_MARKER)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "RunCompileFail.cmake requires ${_required}")
  endif()
endforeach()

execute_process(
  COMMAND "${ETC_CXX_COMPILER}" -std=c++23 -fsyntax-only "${ETC_SOURCE}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _stdout
  ERROR_VARIABLE _stderr)

if(_result EQUAL 0)
  message(FATAL_ERROR "Expected ${ETC_SOURCE} to fail compilation")
endif()

set(_diagnostic "${_stdout}\n${_stderr}")
string(FIND "${_diagnostic}" "${ETC_MARKER}" _marker_position)
if(_marker_position EQUAL -1)
  message(FATAL_ERROR
          "Compile failure did not contain marker '${ETC_MARKER}':\n${_diagnostic}")
endif()

message(STATUS "Observed expected compile failure: ${ETC_MARKER}")
