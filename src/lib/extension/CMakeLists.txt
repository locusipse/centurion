# ------------------------------------------------------------------------------
# centurion::extension — public activity descriptor/interface contract adapted
# into the existing centurion::activity registry.
# ------------------------------------------------------------------------------
add_library(centurion_extension STATIC)
add_library(centurion::extension ALIAS centurion_extension)

target_sources(centurion_extension PUBLIC FILE_SET CXX_MODULES FILES extension.cppm)
target_sources(centurion_extension PRIVATE extension.cpp)

set_target_properties(centurion_extension PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_extension
  PUBLIC centurion::activity centurion::async centurion::store etc::error
  PRIVATE centurion::crypto etc::json centurion::options centurion::warnings)
