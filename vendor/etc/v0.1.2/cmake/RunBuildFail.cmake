# Build a pre-declared (EXCLUDE_FROM_ALL) target through the real build system
# and require failure containing ETC_MARKER. Fixtures import the real modules,
# so they must compile through CMake's module machinery, not a bare compiler.
foreach(_required ETC_BINARY_DIR ETC_TARGET ETC_MARKER)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "RunBuildFail.cmake requires ${_required}")
  endif()
endforeach()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${ETC_BINARY_DIR}" --target "${ETC_TARGET}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _stdout
  ERROR_VARIABLE _stderr)

if(_result EQUAL 0)
  message(FATAL_ERROR "Expected target ${ETC_TARGET} to fail compilation")
endif()

set(_diagnostic "${_stdout}\n${_stderr}")
string(FIND "${_diagnostic}" "${ETC_MARKER}" _marker_position)
if(_marker_position EQUAL -1)
  message(FATAL_ERROR
          "Compile failure did not contain marker '${ETC_MARKER}':\n${_diagnostic}")
endif()

message(STATUS "Observed expected compile failure: ${ETC_MARKER}")
