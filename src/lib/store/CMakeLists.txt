# ------------------------------------------------------------------------------
# centurion::store — SQLite connection lifecycle and durable migrations.
# ------------------------------------------------------------------------------
add_library(centurion_store STATIC)
add_library(centurion::store ALIAS centurion_store)

target_sources(centurion_store PUBLIC FILE_SET CXX_MODULES FILES store.cppm)
target_sources(centurion_store PRIVATE store.cpp)

set_target_properties(centurion_store PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_store
  PUBLIC centurion::error
  PRIVATE centurion::crypto centurion::identity centurion::options centurion::warnings
          SQLite::SQLite3)
