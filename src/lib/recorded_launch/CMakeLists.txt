# ------------------------------------------------------------------------------
# centurion::recorded_launch — a supervised launch under the workspace lease
# that leaves ledger evidence (ADR-0059). Shared by command.exec and the
# provider family so both record the same evidence the same way.
# ------------------------------------------------------------------------------
add_library(centurion_recorded_launch STATIC)
add_library(centurion::recorded_launch ALIAS centurion_recorded_launch)

target_sources(centurion_recorded_launch PUBLIC FILE_SET CXX_MODULES FILES recorded_launch.cppm)
target_sources(centurion_recorded_launch PRIVATE recorded_launch.cpp)

set_target_properties(centurion_recorded_launch PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_recorded_launch
  PUBLIC centurion::async centurion::exec centurion::store
  PRIVATE centurion::crypto centurion::options centurion::warnings)
