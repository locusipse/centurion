if(NOT DEFINED BUILD_DIR OR NOT DEFINED INSTALL_DATADIR OR NOT DEFINED STAGING_DIR)
  message(FATAL_ERROR "BUILD_DIR, INSTALL_DATADIR, and STAGING_DIR are required")
endif()

file(REMOVE_RECURSE "${STAGING_DIR}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${STAGING_DIR}"
  RESULT_VARIABLE install_result
  OUTPUT_VARIABLE install_output
  ERROR_VARIABLE install_error)
if(NOT install_result EQUAL 0)
  message(FATAL_ERROR
          "Isolated native install failed.\n${install_output}${install_error}")
endif()

set(expected_migrations
    0001_workflow_core.down.sql
    0001_workflow_core.up.sql
    0002_activities.down.sql
    0002_activities.up.sql
    0003_durable_timers.down.sql
    0003_durable_timers.up.sql
    0004_rpc_requests.down.sql
    0004_rpc_requests.up.sql
    0005_console_sessions.down.sql
    0005_console_sessions.up.sql
    0006_agent_context_snapshots.down.sql
    0006_agent_context_snapshots.up.sql
    0007_chat_agent_lineage.down.sql
    0007_chat_agent_lineage.up.sql
    0008_model_registry_discovery.down.sql
    0008_model_registry_discovery.up.sql
    0009_run_control.down.sql
    0009_run_control.up.sql
    0010_interactions.down.sql
    0010_interactions.up.sql
    0011_workspace_registry_tools.down.sql
    0011_workspace_registry_tools.up.sql
    0012_tool_call_retention_invariants.down.sql
    0012_tool_call_retention_invariants.up.sql
    0013_agent_tool_snapshot_authority.down.sql
    0013_agent_tool_snapshot_authority.up.sql
    0014_workflow_agent_context.down.sql
    0014_workflow_agent_context.up.sql
    0015_trusted_model_console_selection.down.sql
    0015_trusted_model_console_selection.up.sql
    0016_generalized_agent_turns.down.sql
    0016_generalized_agent_turns.up.sql
    0017_generalized_agent_admission_lineage.down.sql
    0017_generalized_agent_admission_lineage.up.sql
    0018_generalized_checkpoint_authority.down.sql
    0018_generalized_checkpoint_authority.up.sql
    0019_adapter_response_schema_snapshot.down.sql
    0019_adapter_response_schema_snapshot.up.sql
    0020_reconstructable_adapter_authority.down.sql
    0020_reconstructable_adapter_authority.up.sql
    0021_artifact_upload_commit_object_key.down.sql
    0021_artifact_upload_commit_object_key.up.sql
    0022_checkpoint_history_authority.down.sql
    0022_checkpoint_history_authority.up.sql
    0023_run_resource_reservations.down.sql
    0023_run_resource_reservations.up.sql
    0024_activity_contract_references.down.sql
    0024_activity_contract_references.up.sql
    0025_durable_extension_evidence.down.sql
    0025_durable_extension_evidence.up.sql
    0026_workflow_bundles.down.sql
    0026_workflow_bundles.up.sql
    0027_bundle_admission_authorization.down.sql
    0027_bundle_admission_authorization.up.sql
    0028_bundle_admission_lifecycle.down.sql
    0028_bundle_admission_lifecycle.up.sql
    0029_command_execution_ledger.down.sql
    0029_command_execution_ledger.up.sql
    0030_command_network_access.down.sql
    0030_command_network_access.up.sql
    0031_command_policies.down.sql
    0031_command_policies.up.sql
    0032_command_execution_observations.down.sql
    0032_command_execution_observations.up.sql)

function(has_exact_migration_set migration_dir result)
  file(GLOB installed_migrations RELATIVE "${migration_dir}"
       "${migration_dir}/*.down.sql" "${migration_dir}/*.up.sql")
  list(SORT installed_migrations)
  if(installed_migrations STREQUAL expected_migrations)
    set("${result}" TRUE PARENT_SCOPE)
  else()
    set("${result}" FALSE PARENT_SCOPE)
  endif()
endfunction()

set(migration_dir "${STAGING_DIR}/${INSTALL_DATADIR}/centurion/migrations")
has_exact_migration_set("${migration_dir}" installed_set_is_exact)
if(NOT installed_set_is_exact)
  file(GLOB installed_migrations RELATIVE "${migration_dir}"
       "${migration_dir}/*.down.sql" "${migration_dir}/*.up.sql")
  list(SORT installed_migrations)
  message(FATAL_ERROR
          "Installed reversible migration set is incomplete or contains unexpected files.\n"
          "Expected: ${expected_migrations}\nActual: ${installed_migrations}")
endif()

set(damaged_dir "${STAGING_DIR}/damaged-migrations")
file(COPY "${migration_dir}/" DESTINATION "${damaged_dir}")
file(REMOVE "${damaged_dir}/0011_workspace_registry_tools.down.sql")
has_exact_migration_set("${damaged_dir}" damaged_set_is_exact)
if(damaged_set_is_exact)
  message(FATAL_ERROR "Deleting one installed migration was not detected")
endif()
file(REMOVE_RECURSE "${damaged_dir}")

message(STATUS
        "Verified 32 reversible migrations and rejected a deleted file at ${INSTALL_DATADIR}/centurion/migrations")
