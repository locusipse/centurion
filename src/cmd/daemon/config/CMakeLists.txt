# ------------------------------------------------------------------------------
# centurion::daemon_workspace_tool_config — the workspace-tool half of the
# daemon's configuration policy as the module
# `centurion.daemon.workspace_tool_config`.
#
# Split out of ../config.cppm, which is compiled into `centuriond` itself and so
# cannot be linked by a test target. This library carries the entries, the
# GAP-011 reload classification, the typed projection, the reload gate, and the
# redacted diagnostic; ../config.cppm layers its entries into the daemon schema
# and does the tiered assembly.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_workspace_tool_config STATIC)
add_library(centurion::daemon_workspace_tool_config ALIAS centurion_daemon_workspace_tool_config)

target_sources(
  centurion_daemon_workspace_tool_config
  PUBLIC FILE_SET CXX_MODULES FILES workspace_tools.cppm)

set_target_properties(centurion_daemon_workspace_tool_config PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_workspace_tool_config
  PUBLIC centurion::store etc::config
  PRIVATE centurion::options centurion::warnings)
