# Independent-consumer acceptance (scenario 2687, task 6477).
#
# This scenario is deliberately hostile to a fixture that would pass for the
# wrong reason. It stages a *copy* of the Centurion sources into a build tree
# this project does not own, configures a separate consumer superproject against
# that copy, and then deletes the staged copy before either consumer process
# runs. Nothing at runtime may reach this checkout: the migrations come from an
# installed prefix, and success cannot be produced by the compiled fallback
# path or by an internal include directory leaking in.
#
# Coverage split: the happy path -- a fresh build on public targets, a
# consumer-owned abstract-interface implementation, and a fixture executed
# through a separate host and protocol client -- belongs to task 6477. Reconnect,
# cancellation, crash recovery, and liveness holds belong to task 6478.

foreach(required IN ITEMS CENTURION_SOURCE_DIR CONSUMER_SOURCE_DIR CONSUMER_BINARY_DIR RESOURCE_PREFIX
                          CENTURION_BUILD_DIR INSTALL_DATADIR GENERATOR FIXTURE_VENDOR)
  if(NOT DEFINED ${required})
    message(FATAL_ERROR "${required} is required")
  endif()
endforeach()

set(toolchain_arguments
    "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
    "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
    "-DCMAKE_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
    "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")

file(REMOVE_RECURSE "${CONSUMER_BINARY_DIR}" "${RESOURCE_PREFIX}")
set(staged_centurion_source "${CONSUMER_BINARY_DIR}/centurion-source")
file(MAKE_DIRECTORY "${staged_centurion_source}")
file(COPY "${CENTURION_SOURCE_DIR}/CMakeLists.txt" "${CENTURION_SOURCE_DIR}/cmake" "${CENTURION_SOURCE_DIR}/migrations"
     "${CENTURION_SOURCE_DIR}/protos" "${CENTURION_SOURCE_DIR}/src" DESTINATION "${staged_centurion_source}")
# Vendor archives are a configure/build input only; a link keeps the fixture cheap.
file(CREATE_LINK "${CENTURION_SOURCE_DIR}/vendor" "${staged_centurion_source}/vendor" SYMBOLIC)

# ------------------------------------------------------------------------------
# Resources: the host bundle's own installed migration directory.
# ------------------------------------------------------------------------------
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${CENTURION_BUILD_DIR}" --prefix "${RESOURCE_PREFIX}"
  RESULT_VARIABLE install_result OUTPUT_VARIABLE install_output ERROR_VARIABLE install_error)
if(NOT install_result EQUAL 0)
  message(FATAL_ERROR "Consumer resource installation failed.\n${install_output}${install_error}")
endif()
set(migrations_path "${RESOURCE_PREFIX}/${INSTALL_DATADIR}/centurion/migrations")

# ------------------------------------------------------------------------------
# Configure and build the independent consumer against the staged copy.
# ------------------------------------------------------------------------------
execute_process(
  COMMAND "${CMAKE_COMMAND}" -G "${GENERATOR}" -S "${CONSUMER_SOURCE_DIR}" -B "${CONSUMER_BINARY_DIR}"
          "-DCENTURION_SOURCE_DIR=${staged_centurion_source}"
          "-DCENTURION_MIGRATIONS_PATH=${staged_centurion_source}/migrations" ${toolchain_arguments}
  RESULT_VARIABLE configure_result OUTPUT_VARIABLE configure_output ERROR_VARIABLE configure_error)
if(NOT configure_result EQUAL 0)
  message(FATAL_ERROR "Extension consumer configure failed.\n${configure_output}${configure_error}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${CONSUMER_BINARY_DIR}" --target centurion-consumer-host
          --target centurion-consumer-client
  RESULT_VARIABLE build_result OUTPUT_VARIABLE build_output ERROR_VARIABLE build_error)
if(NOT build_result EQUAL 0)
  message(FATAL_ERROR "Extension consumer build failed.\n${build_output}${build_error}")
endif()

if(EXISTS "${CONSUMER_BINARY_DIR}/bin/centuriond" OR EXISTS "${CONSUMER_BINARY_DIR}/bin/centurion")
  message(FATAL_ERROR "Extension consumer unexpectedly built a stock command executable")
endif()

# ------------------------------------------------------------------------------
# Negative case: command-application-private policy must be unreachable.
#
# Built against the same module graph the two consumers above just compiled
# against, so a pass here means the module is genuinely absent from a library
# consumer's reach rather than merely absent from a differently configured tree.
# ------------------------------------------------------------------------------
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${CONSUMER_BINARY_DIR}" --target centurion-consumer-private-module
  RESULT_VARIABLE private_build_result OUTPUT_VARIABLE private_build_output ERROR_VARIABLE private_build_error)
if(private_build_result EQUAL 0)
  message(FATAL_ERROR "A library consumer built against centurion.daemon.config, which is command-application private")
endif()
# Assert *why* it failed. Any build can fail; only a diagnostic naming the module
# proves it was genuinely out of reach rather than, say, a typo in this fixture.
#
# The name must be matched with a right boundary rather than as a bare substring:
# a mistyped `centurion.daemon.configX` in the fixture source would produce a
# diagnostic that *contains* `centurion.daemon.config`, so a plain `string(FIND)`
# would report success for exactly the fixture bug this check exists to exclude.
# The boundary is a character class rather than a quoting convention because the
# diagnostic may come from clang or from CMake's module collator, which quote
# differently.
if(NOT "${private_build_output}${private_build_error}" MATCHES "centurion\\.daemon\\.config($|[^A-Za-z0-9_.])")
  message(FATAL_ERROR
          "The private-module target failed for an unrelated reason; it proves nothing.\n${private_build_output}${private_build_error}")
endif()
message(STATUS "Command-application-private centurion.daemon.config is unreachable from a library consumer")

# ------------------------------------------------------------------------------
# Remove every trace of the Centurion checkout, then run.
# ------------------------------------------------------------------------------
file(REMOVE_RECURSE "${staged_centurion_source}")
if(EXISTS "${staged_centurion_source}")
  message(FATAL_ERROR "Staged Centurion source remained available at runtime")
endif()

# The owner-only Unix socket must be short enough for `sun_path` and must sit
# under an owner-only 0700 directory the listener will accept. A build tree in
# a deep path cannot satisfy the first, so this uses a short private root.
string(RANDOM LENGTH 8 ALPHABET "abcdefghijklmnopqrstuvwxyz0123456789" run_suffix)
set(run_root "/tmp/cx-consumer-${run_suffix}")
file(REMOVE_RECURSE "${run_root}")
file(MAKE_DIRECTORY "${run_root}")
execute_process(COMMAND chmod 700 "${run_root}" RESULT_VARIABLE chmod_result)
if(NOT chmod_result EQUAL 0)
  message(FATAL_ERROR "Could not make ${run_root} owner-only")
endif()

execute_process(
  COMMAND "${CONSUMER_BINARY_DIR}/centurion-consumer-host" "${migrations_path}" "${run_root}/consumer.db"
          "${run_root}/centuriond-v1.sock" "${CONSUMER_BINARY_DIR}/centurion-consumer-client" "${FIXTURE_VENDOR}"
  TIMEOUT 300
  RESULT_VARIABLE run_result OUTPUT_VARIABLE run_output ERROR_VARIABLE run_error)
file(REMOVE_RECURSE "${run_root}")
if(NOT run_result EQUAL 0)
  message(FATAL_ERROR "Independent consumer acceptance failed (${run_result}).\n${run_output}${run_error}")
endif()
# The host prints this only after its own in-process counter proves the
# consumer's handler executed; a run that "completed" without it is a fixture
# that proved nothing.
string(FIND "${run_output}" "consumer-implemented contract executed" executed_offset)
if(executed_offset EQUAL -1)
  message(FATAL_ERROR "The consumer host exited zero without reporting an executed contract.\n${run_output}${run_error}")
endif()

# The client prints this only after the provider bundle read back the file the
# fixture vendor wrote in the registered workspace and ListRunExecutions
# reported exactly that one launch (task 6603).
string(FIND "${run_output}" "read back the vendor's file through one recorded provider launch" agent_offset)
if(agent_offset EQUAL -1)
  message(FATAL_ERROR "The consumer host exited zero without the provider leg reporting success.\n${run_output}${run_error}")
endif()

message(STATUS "${run_output}")
message(STATUS "An independent consumer registered its own contract and ran a bundle through a separate host/client")
