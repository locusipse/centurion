# ------------------------------------------------------------------------------
# centurion::identity — command-neutral identifier contracts and generation.
# ------------------------------------------------------------------------------
add_library(centurion_identity STATIC)
add_library(centurion::identity ALIAS centurion_identity)

target_sources(centurion_identity PUBLIC FILE_SET CXX_MODULES FILES identity.cppm)
target_sources(centurion_identity PRIVATE identity.cpp)

set_target_properties(centurion_identity PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_identity
  PRIVATE centurion::options centurion::warnings)
