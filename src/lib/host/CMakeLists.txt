# ------------------------------------------------------------------------------
# centurion::host — on-demand shared-host coordination (ADR-0049, task 6474):
# exclusive startup, ownership lifetime, bounded readiness, profile/catalog
# compatibility, and stale-endpoint recovery.
#
# This target links centurion::extension deliberately: process attestation and
# ownership classification are already public there (ADR-0046), and a second
# attestation scheme would be a second place to make the placeholder-token
# mistake. That dependency is also why this library is host-side and sits below
# neither centurion::client nor src/lib/client — the dependency runs host ->
# client, never the reverse, and cmake/architecture.cmake's
# CLIENT_LIBRARY_DIRECTORY rule keeps that direction structural.
# ------------------------------------------------------------------------------
add_library(centurion_host STATIC)
add_library(centurion::host ALIAS centurion_host)

target_sources(centurion_host PUBLIC FILE_SET CXX_MODULES FILES host.cppm)
target_sources(centurion_host PRIVATE host.cpp)

set_target_properties(centurion_host PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_host
  PUBLIC centurion::config centurion::extension centurion::store
  PRIVATE centurion::crypto centurion::options centurion::warnings etc::json)
