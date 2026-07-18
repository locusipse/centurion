# ------------------------------------------------------------------------------
# centurion::err — shared error value type (message, source location, optional
# error code) carried through std::expected at subsystem boundaries.
# ------------------------------------------------------------------------------
add_library(centurion_err STATIC)
add_library(centurion::err ALIAS centurion_err)

target_sources(centurion_err PUBLIC FILE_SET CXX_MODULES FILES err.cppm)

set_target_properties(centurion_err PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_err
  PRIVATE centurion::options centurion::warnings)
