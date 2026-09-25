# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon.
#
# The reusable runtime, model, services, and transports live under `src/lib/`.
# This directory owns only stock-host process policy: invocation configuration,
# signal handling, health checks, and exit policy.
# ------------------------------------------------------------------------------
add_subdirectory(config)

add_library(centurion_daemon_healthcheck STATIC)
add_library(centurion::daemon_healthcheck ALIAS centurion_daemon_healthcheck)

target_sources(
  centurion_daemon_healthcheck
  PUBLIC FILE_SET CXX_MODULES FILES healthcheck.cppm)

set_target_properties(centurion_daemon_healthcheck PROPERTIES CXX_MODULE_STD ON)

# ------------------------------------------------------------------------------
# centurion::daemon_lifecycle — the composed host lifecycle (ADR-0053, task 6740).
#
# This is the FIRST production link edge to centurion::host. ADR-0053 places it
# here rather than on centurion::runtime because the force-deadline watchdog
# ends the *process* and `acquire_host` takes a kernel flock naming this pid:
# both are authorities a library may not seize from the consumer that linked it,
# and docs/library-consumption.md assigns process supervision to the host.
# centurion::runtime therefore keeps a link closure free of centurion::host,
# which tests/runtime's `centurion_assert_link_closure_excludes` enforces.
#
# It is a library rather than code in main.cpp because nothing can link an
# executable's translation unit, so a composition written there could only ever
# be evidenced by spawning a process. The target still sits beneath
# src/cmd/daemon, so ADR-0010's directory rule treats it exactly as it treats
# centuriond and the CLI may not reach it.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_lifecycle STATIC)
add_library(centurion::daemon_lifecycle ALIAS centurion_daemon_lifecycle)

target_sources(
  centurion_daemon_lifecycle
  PUBLIC FILE_SET CXX_MODULES FILES lifecycle.cppm
  PRIVATE lifecycle.cpp)

set_target_properties(centurion_daemon_lifecycle PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_lifecycle
  PUBLIC centurion::host centurion::runtime centurion::config centurion::store
  PRIVATE etc::log centurion::options centurion::warnings)

# centurion::daemon_bundles -- the host step that installs workflow bundles from
# the configured directory at startup (ADR-0055). Separate from the executable
# so its manifest validation is unit-testable without running a daemon.
add_library(centurion_daemon_bundles STATIC)
add_library(centurion::daemon_bundles ALIAS centurion_daemon_bundles)

target_sources(
  centurion_daemon_bundles
  PUBLIC FILE_SET CXX_MODULES FILES bundles.cppm
  PRIVATE bundles.cpp)

set_target_properties(centurion_daemon_bundles PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_bundles
  PUBLIC centurion::store
  PRIVATE etc::json centurion::crypto centurion::options centurion::warnings)

add_executable(centuriond main.cpp)

# The daemon's configuration policy (schema + invocation assembly) is a module
# owned by the entry point, not by the engine library: it is composition-root
# policy, and nothing links against it but centuriond itself.
target_sources(
  centuriond
  PRIVATE FILE_SET CXX_MODULES FILES config.cppm)

# Opt this target into `import std;` (experimental gate set in the top-level
# CMakeLists.txt). Scoped here rather than globally so third-party libs aren't
# forced to consume the std module.
set_target_properties(centuriond PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centuriond
  PRIVATE centurion::runtime centurion::daemon_lifecycle centurion::daemon_healthcheck
          centurion::daemon_bundles centurion::crypto
          # ADR-0056: the daemon composes an empty extension registry when it
          # serves bundles, which is what turns on the lua-5.5-v3/v4 evaluators.
          centurion::extension
          centurion::runtime_policy
          centurion::host
          centurion::daemon_workspace_tool_config
          etc::argpcli
          centurion::config
          etc::config
          etc::log
          centurion::protocol
          centurion::options
          centurion::warnings)

set_target_properties(centuriond PROPERTIES OUTPUT_NAME centuriond)

install(TARGETS centuriond RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
