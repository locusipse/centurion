add_library(centurion_activity STATIC)
add_library(centurion::activity ALIAS centurion_activity)

target_sources(centurion_activity PUBLIC FILE_SET CXX_MODULES FILES activity.cppm)
target_sources(centurion_activity PRIVATE activity.cpp)

set_target_properties(centurion_activity PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_activity
  PUBLIC centurion::async etc::error centurion::store
  PRIVATE centurion::crypto centurion::options centurion::warnings)
