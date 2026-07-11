# ------------------------------------------------------------------------------
# centurion::notify — in-process commit-hint notifier with coalescing delivery.
# ------------------------------------------------------------------------------
add_library(centurion_notify STATIC)
add_library(centurion::notify ALIAS centurion_notify)

target_sources(
  centurion_notify
  PRIVATE notify.cpp
  PUBLIC FILE_SET CXX_MODULES FILES notify.cppm)

set_target_properties(centurion_notify PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_notify
  PRIVATE centurion::options centurion::warnings)
