if(NOT DEFINED BUILD_DIR OR NOT DEFINED INSTALL_DATADIR OR NOT DEFINED STAGING_DIR OR NOT DEFINED MIGRATION_SOURCE_DIR)
  message(FATAL_ERROR "BUILD_DIR, INSTALL_DATADIR, STAGING_DIR, and MIGRATION_SOURCE_DIR are required")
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

# The expected set is the source tree's, not a list kept by hand: the install
# must ship every migration the repository has and nothing else, and a new
# migration should not need an edit here to be covered (task 6928).
file(GLOB expected_migrations RELATIVE "${MIGRATION_SOURCE_DIR}"
     "${MIGRATION_SOURCE_DIR}/*.down.sql" "${MIGRATION_SOURCE_DIR}/*.up.sql")
list(SORT expected_migrations)
list(LENGTH expected_migrations expected_file_count)
math(EXPR expected_pair_count "${expected_file_count} / 2")
if(expected_pair_count LESS 1)
  message(FATAL_ERROR "No migrations found under ${MIGRATION_SOURCE_DIR}")
endif()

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
        "Verified ${expected_pair_count} reversible migrations and rejected a deleted file at ${INSTALL_DATADIR}/centurion/migrations")
