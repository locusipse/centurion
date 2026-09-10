# ------------------------------------------------------------------------------
# centurion::host — on-demand shared-host coordination (ADR-0049, task 6474):
# exclusive startup, ownership lifetime, bounded readiness, profile/catalog
# compatibility, and stale-endpoint recovery; and host retirement (ADR-0050,
# task 6475): admission serialized against draining, integration liveness holds,
# and the idle-retirement decision, in the `:retirement` partition; and bounded shutdown
# (ADR-0051, task 6476): a graceful drain deadline, an independent force-deadline
# watchdog, and a report that claims nothing the sequence did not achieve.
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

target_sources(centurion_host PUBLIC FILE_SET CXX_MODULES FILES host.cppm retirement.cppm)
target_sources(centurion_host PRIVATE host.cpp retirement.cpp shutdown.cpp)

set_target_properties(centurion_host PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_host
  PUBLIC centurion::config centurion::extension centurion::store
  PRIVATE centurion::crypto centurion::options centurion::warnings etc::json)
