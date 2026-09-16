file(REMOVE_RECURSE "${BINARY_DIR}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -G "${GENERATOR}" -S "${SOURCE_DIR}" -B "${BINARY_DIR}"
          "-DARCHITECTURE_CASE=${CASE}"
          "-DARCHITECTURE_MODULE=${CMAKE_CURRENT_LIST_DIR}/../../cmake/architecture.cmake"
  RESULT_VARIABLE configure_result
  OUTPUT_VARIABLE configure_output
  ERROR_VARIABLE configure_error)

set(configure_log "${configure_output}${configure_error}")
if(configure_result EQUAL 0)
  message(FATAL_ERROR
          "Architecture fixture '${CASE}' unexpectedly configured successfully")
endif()

if(CASE STREQUAL "shared-to-command")
  set(expected_diagnostic
      "shared-library target depends on command-owned target: shared_root -> shared_bridge -> cli_private")
elseif(CASE STREQUAL "cli-to-daemon")
  set(expected_diagnostic
      "CLI target depends on daemon-private target: cli_client -> cli_bridge -> daemon_private")
elseif(CASE MATCHES "^cli-to-(store|workflow|model|activity)$")
  set(execution_target "centurion_${CMAKE_MATCH_1}")
  set(expected_diagnostic
      "CLI target depends on daemon execution component: cli_client -> cli_bridge -> ${execution_target}")
elseif(CASE STREQUAL "liveness-to-host")
  set(expected_diagnostic
      "integration-facing target depends on the host retirement library: liveness_surface_tests -> liveness_bridge -> centurion_host")
elseif(CASE STREQUAL "client-to-host")
  set(expected_diagnostic
      "protocol-client target depends on the host lifecycle library: centurion_client -> client_bridge -> centurion_host")
elseif(CASE STREQUAL "cli-to-host")
  set(expected_diagnostic
      "CLI target depends on the host lifecycle library: centurion-cli -> cli_bridge -> centurion_host")
elseif(CASE MATCHES "^client-to-(store|workflow|model|activity)$")
  set(execution_target "centurion_${CMAKE_MATCH_1}")
  set(expected_diagnostic
      "protocol-client target depends on daemon execution component: client_root -> client_bridge -> ${execution_target}")
else()
  message(FATAL_ERROR "Unknown architecture fixture '${CASE}'")
endif()

string(FIND "${configure_log}" "${expected_diagnostic}" diagnostic_position)
if(diagnostic_position EQUAL -1)
  message(FATAL_ERROR
          "Architecture fixture '${CASE}' failed without its actionable diagnostic.\n"
          "Expected: ${expected_diagnostic}\nConfigure output:\n${configure_log}")
endif()

message(STATUS "Rejected ${CASE}: ${expected_diagnostic}")
