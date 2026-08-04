# ------------------------------------------------------------------------------
# centuriond — the workflow agent runner daemon.
#
# model/ owns the `centurion.daemon.model` module. service/ owns the
# `centurion::service` handlers and the transport adapter, and
# is the documented modules-first exception (generated Protobuf headers cannot
# compile in a module unit; see service/CMakeLists.txt). engine/ owns the
# `centurion.daemon` module: the composition root and lifecycle API. main.cpp is
# the process entry point and the only daemon translation unit outside a module.
# ------------------------------------------------------------------------------
add_subdirectory(config)
add_subdirectory(service)
add_subdirectory(model)
add_subdirectory(engine)

add_library(centurion_daemon_healthcheck STATIC)
add_library(centurion::daemon_healthcheck ALIAS centurion_daemon_healthcheck)

target_sources(
  centurion_daemon_healthcheck
  PUBLIC FILE_SET CXX_MODULES FILES healthcheck.cppm)

set_target_properties(centurion_daemon_healthcheck PROPERTIES CXX_MODULE_STD ON)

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
  PRIVATE centurion::daemon_app centurion::daemon_healthcheck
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
