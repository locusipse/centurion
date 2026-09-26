add_library(centurion_catch2_compat INTERFACE)
target_compile_options(
  centurion_catch2_compat
  INTERFACE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-c2y-extensions>)

list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
include(Catch)

# The fake provider is a test fixture rather than an application dependency.
# It intentionally uses only Python's standard library.
find_program(CENTURION_PYTHON_EXECUTABLE NAMES python3 REQUIRED)
execute_process(
  COMMAND "${CENTURION_PYTHON_EXECUTABLE}" -c
          "import sys; raise SystemExit(sys.version_info < (3, 9))"
  RESULT_VARIABLE CENTURION_PYTHON_TOO_OLD)
if(CENTURION_PYTHON_TOO_OLD)
  message(FATAL_ERROR "Centurion test fixtures require Python 3.9 or newer")
endif()
add_test(
  NAME centurion.fake-cliproxyapi.contract
  COMMAND "${CENTURION_PYTHON_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/fakes/cliproxyapi_contract_test.py")
set_tests_properties(
  centurion.fake-cliproxyapi.contract
  PROPERTIES LABELS "model;fake;contract"
             ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

add_test(
  NAME centurion.installed-workspace-mapping
  COMMAND sh "${CMAKE_SOURCE_DIR}/scripts/check-installed-workspace-mapping.sh")
set_tests_properties(
  centurion.installed-workspace-mapping
  PROPERTIES LABELS "installed;workspace;compose")

add_subdirectory(support)

add_subdirectory(architecture)
add_subdirectory(protocol)
add_subdirectory(exec)
add_subdirectory(command_exec)
add_subdirectory(fixture_vendor)
add_subdirectory(provider)
add_subdirectory(recorded_launch)
add_subdirectory(grpc_vendor)
add_subdirectory(grpc_runtime)

# The in-process gRPC parity harness needs the daemon service + adapter targets,
# which exist only when the daemon is built.
if(TARGET centurion_daemon_grpc_inprocess)
  add_subdirectory(grpc_inprocess)
endif()

# The owner-only Unix-socket listener harness needs the daemon service + Unix
# adapter targets, which exist only when the daemon is built.
if(TARGET centurion_daemon_grpc_unix)
  add_subdirectory(grpc_unix)
endif()

# The protocol client (task 6471) harness drives centurion::client against a
# real owner-only Unix gRPC listener, so it needs the same daemon targets.
if(TARGET centurion_daemon_grpc_unix)
  add_subdirectory(client)
endif()

# The optional remote TLS/TCP listener harness needs the daemon service + TLS
# adapter targets, which exist only when the daemon is built.
if(TARGET centurion_daemon_grpc_tls)
  add_subdirectory(grpc_tls)
endif()

add_subdirectory(config)
add_subdirectory(crypto)
add_subdirectory(store)
add_subdirectory(async)
add_subdirectory(http)
add_subdirectory(model)
add_subdirectory(notify)
add_subdirectory(activity)
add_subdirectory(extension)
add_subdirectory(host)
add_subdirectory(workflow)
add_subdirectory(lua)
add_subdirectory(runtime)

if(TARGET centurion_runtime)
  add_subdirectory(daemon)
  add_subdirectory(source_consumer)
endif()

# Consumer acceptance (task 6478) drives `centurion::client` against both a bare
# owner-only Unix listener and a real runtime composed with a consumer-owned
# extension registry, so it needs the daemon Unix adapter and the runtime.
if(TARGET centurion_runtime AND TARGET centurion_daemon_grpc_unix)
  add_subdirectory(consumer)
endif()

if(TARGET centurion_cli_app AND TARGET centurion_daemon_service)
  add_subdirectory(cli)
endif()
