# ------------------------------------------------------------------------------
# centurion::error — shared basic_error<Code> carrier template behind each
# domain's `export using error = centurion::basic_error<error_code>;` alias.
# Header-only in spirit: the template lives entirely in the interface unit.
# ------------------------------------------------------------------------------
add_library(centurion_error STATIC)
add_library(centurion::error ALIAS centurion_error)

target_sources(centurion_error PUBLIC FILE_SET CXX_MODULES FILES error.cppm)

set_target_properties(centurion_error PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_error
  PRIVATE centurion::options centurion::warnings)
