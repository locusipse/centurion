foreach(required IN ITEMS CENTURION_SOURCE_DIR CONSUMER_SOURCE_DIR CONSUMER_BINARY_DIR RESOURCE_PREFIX CENTURION_BUILD_DIR INSTALL_DATADIR GENERATOR)
  if(NOT DEFINED ${required})
    message(FATAL_ERROR "${required} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${CONSUMER_BINARY_DIR}" "${RESOURCE_PREFIX}")
set(staged_centurion_source "${CONSUMER_BINARY_DIR}/centurion-source")
file(MAKE_DIRECTORY "${staged_centurion_source}")
file(COPY "${CENTURION_SOURCE_DIR}/CMakeLists.txt" "${CENTURION_SOURCE_DIR}/cmake" "${CENTURION_SOURCE_DIR}/migrations"
     "${CENTURION_SOURCE_DIR}/protos" "${CENTURION_SOURCE_DIR}/src" DESTINATION "${staged_centurion_source}")
# Vendor source archives are a configure/build input only.  Keep the fixture
# cheap with a link, then remove the whole staged Centurion source tree before
# launching the consumer; the executable cannot use its compiled fallback.
file(CREATE_LINK "${CENTURION_SOURCE_DIR}/vendor" "${staged_centurion_source}/vendor" SYMBOLIC)

# A consumer that selects an older language mode must fail at Centurion's
# public source-consumption boundary before it can configure dependencies.
set(incompatible_consumer_binary_dir "${CONSUMER_BINARY_DIR}-cxx20")
file(REMOVE_RECURSE "${incompatible_consumer_binary_dir}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -G "${GENERATOR}"
          -S "${CONSUMER_SOURCE_DIR}/incompatible_cxx_standard"
          -B "${incompatible_consumer_binary_dir}"
          "-DCENTURION_SOURCE_DIR=${staged_centurion_source}"
          "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
          "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
          "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
          "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
          "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
          "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
  RESULT_VARIABLE incompatible_configure_result
  OUTPUT_VARIABLE incompatible_configure_output
  ERROR_VARIABLE incompatible_configure_error)
if(incompatible_configure_result EQUAL 0)
  message(FATAL_ERROR "Incompatible C++20 source consumer unexpectedly configured")
endif()
set(expected_incompatible_standard_diagnostic "Centurion requires C++23 or later (got C++20)")
string(
  FIND
  "${incompatible_configure_output}${incompatible_configure_error}"
  "${expected_incompatible_standard_diagnostic}"
  incompatible_standard_diagnostic_offset)
if(incompatible_standard_diagnostic_offset EQUAL -1)
  message(
    FATAL_ERROR
      "Incompatible C++20 source consumer did not report '${expected_incompatible_standard_diagnostic}'.\n"
      "${incompatible_configure_output}${incompatible_configure_error}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${CENTURION_BUILD_DIR}" --prefix "${RESOURCE_PREFIX}"
  RESULT_VARIABLE install_result
  OUTPUT_VARIABLE install_output
  ERROR_VARIABLE install_error)
if(NOT install_result EQUAL 0)
  message(FATAL_ERROR "Source-consumer resource installation failed.\n${install_output}${install_error}")
endif()
set(migrations_path "${RESOURCE_PREFIX}/${INSTALL_DATADIR}/centurion/migrations")
file(
  GLOB_RECURSE
  migration_resources
  RELATIVE "${CENTURION_SOURCE_DIR}/migrations"
  "${CENTURION_SOURCE_DIR}/migrations/*.up.sql"
  "${CENTURION_SOURCE_DIR}/migrations/*.down.sql")
foreach(migration_resource IN LISTS migration_resources)
  if(NOT EXISTS "${migrations_path}/${migration_resource}")
    message(
      FATAL_ERROR
        "Installed migration resource is missing: ${migrations_path}/${migration_resource}")
  endif()
endforeach()

execute_process(
  COMMAND "${CMAKE_COMMAND}" -G "${GENERATOR}" -S "${CONSUMER_SOURCE_DIR}" -B "${CONSUMER_BINARY_DIR}"
          "-DCENTURION_SOURCE_DIR=${staged_centurion_source}"
          "-DCENTURION_MIGRATIONS_PATH=${staged_centurion_source}/migrations"
          "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
          "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
          "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
          "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
          "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
          "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
  RESULT_VARIABLE configure_result
  OUTPUT_VARIABLE configure_output
  ERROR_VARIABLE configure_error)
if(NOT configure_result EQUAL 0)
  message(FATAL_ERROR "Source consumer configure failed.\n${configure_output}${configure_error}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${CONSUMER_BINARY_DIR}" --target centurion-source-consumer
  RESULT_VARIABLE build_result
  OUTPUT_VARIABLE build_output
  ERROR_VARIABLE build_error)
if(NOT build_result EQUAL 0)
  message(FATAL_ERROR "Source consumer build failed.\n${build_output}${build_error}")
endif()

# The runtime's configured fallback points into the staged Centurion checkout.
# Remove the entire fixture-owned checkout before launch: success can only
# come from the explicit, installed migration directory passed by this
# consumer. The operator's actual checkout remains untouched.
file(REMOVE_RECURSE "${staged_centurion_source}")
if(EXISTS "${staged_centurion_source}")
  message(FATAL_ERROR "Staged Centurion source remained available at runtime")
endif()
set(database_path "${RESOURCE_PREFIX}/consumer.db")
execute_process(
  COMMAND "${CONSUMER_BINARY_DIR}/centurion-source-consumer" "${migrations_path}" "${database_path}"
  RESULT_VARIABLE run_result
  OUTPUT_VARIABLE run_output
  ERROR_VARIABLE run_error)
if(NOT run_result EQUAL 0)
  message(FATAL_ERROR "Source consumer runtime smoke failed.\n${run_output}${run_error}")
endif()

if(EXISTS "${CONSUMER_BINARY_DIR}/bin/centuriond" OR EXISTS "${CONSUMER_BINARY_DIR}/bin/centurion")
  message(FATAL_ERROR "Source consumer unexpectedly built a stock command executable")
endif()

message(STATUS "Configured and ran a daemon/CLI-free source consumer against explicit installed migrations")
