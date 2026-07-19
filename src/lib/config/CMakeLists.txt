# ------------------------------------------------------------------------------
# centurion::config — ~/.centurion/ layout, config-file parsing, and loopback
# endpoint-port discovery shared by the daemon and CLI (GAP-011/GAP-019,
# ADR-0003).
# ------------------------------------------------------------------------------
add_library(centurion_config STATIC)
add_library(centurion::config ALIAS centurion_config)

target_sources(centurion_config PUBLIC FILE_SET CXX_MODULES FILES config.cppm error.cppm schema.cppm loader.cppm)
target_sources(centurion_config PRIVATE config.cpp loader.cpp)

set_target_properties(centurion_config PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_config
  PUBLIC centurion::error
  PRIVATE centurion::crypto centurion::options centurion::warnings simdjson::simdjson)
