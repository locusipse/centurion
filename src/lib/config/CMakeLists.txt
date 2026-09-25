# ------------------------------------------------------------------------------
# centurion::config — ~/.centurion/ layout, config-file parsing, and loopback
# endpoint-port discovery shared by the daemon and CLI (GAP-011/GAP-019,
# ADR-0003). The general schema/loader machinery this module once carried now
# comes from etc.config (ADR-0028); only the layout half is centurion-owned.
# ------------------------------------------------------------------------------
add_library(centurion_config STATIC)
add_library(centurion::config ALIAS centurion_config)

target_sources(centurion_config PUBLIC FILE_SET CXX_MODULES FILES config.cppm error.cppm fields.cppm providers.cppm service_plane.cppm)
target_sources(centurion_config PRIVATE client_settings.cpp config.cpp providers.cpp service_plane.cpp)

set_target_properties(centurion_config PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_config
  PUBLIC etc::error
  PRIVATE centurion::crypto centurion::options centurion::warnings etc::json)
