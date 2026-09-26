# ------------------------------------------------------------------------------
# centurion::provider — the `provider.agent.<vendor>` activity family's shared
# contract: the frozen descriptor and request validation (plan 1045 task 6591).
# Vendor adapters and the launch path build on it.
# ------------------------------------------------------------------------------
add_library(centurion_provider STATIC)
add_library(centurion::provider ALIAS centurion_provider)

target_sources(centurion_provider PUBLIC FILE_SET CXX_MODULES FILES provider.cppm stream.cppm)
target_sources(centurion_provider PRIVATE claude.cpp codex.cpp environment.cpp host.cpp launch.cpp provider.cpp readiness.cpp)

set_target_properties(centurion_provider PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_provider
  PUBLIC centurion::activity centurion::async centurion::config centurion::exec centurion::extension centurion::store
         centurion::recorded_launch
  PRIVATE centurion::crypto centurion::options centurion::warnings etc::json)
