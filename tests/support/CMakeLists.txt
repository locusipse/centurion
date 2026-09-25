# ------------------------------------------------------------------------------
# centurion::test_support — helpers shared across test executables.
# ------------------------------------------------------------------------------
add_library(centurion_test_support STATIC)
add_library(centurion::test_support ALIAS centurion_test_support)

target_sources(centurion_test_support PUBLIC FILE_SET CXX_MODULES FILES
                                             ephemeral_port.cppm process_warmup.cppm)

set_target_properties(centurion_test_support PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_test_support
  PRIVATE centurion::options centurion::warnings Catch2::Catch2
          centurion_catch2_compat)

# ------------------------------------------------------------------------------
# centurion::test_migration_ladder — derived migration counts and revert ladders
# (task 6928). Separate from test_support so that library's consumers do not
# acquire a store dependency.
# ------------------------------------------------------------------------------
add_library(centurion_test_migration_ladder STATIC)
add_library(centurion::test_migration_ladder ALIAS centurion_test_migration_ladder)

target_sources(centurion_test_migration_ladder PUBLIC FILE_SET CXX_MODULES FILES migration_ladder.cppm)

set_target_properties(centurion_test_migration_ladder PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_test_migration_ladder
  PUBLIC centurion::store
  PRIVATE centurion::options centurion::warnings Catch2::Catch2
          centurion_catch2_compat)
