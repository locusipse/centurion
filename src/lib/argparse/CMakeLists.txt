# ------------------------------------------------------------------------------
# centurion::argparse — command-line grammar facade (subcommands, options,
# validation, env fallback) over the vendored CLI11. Consumers depend only on
# this module so the backing parser library remains swappable; no other target
# may include CLI11 directly.
# ------------------------------------------------------------------------------
add_library(centurion_argparse STATIC)
add_library(centurion::argparse ALIAS centurion_argparse)

target_sources(centurion_argparse PUBLIC FILE_SET CXX_MODULES FILES argparse.cppm)
target_sources(centurion_argparse PRIVATE argparse.cpp)

set_target_properties(centurion_argparse PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_argparse
  PRIVATE centurion::options centurion::warnings CLI11::CLI11)
