# ------------------------------------------------------------------------------
# centurion::workflow — durable workflow evaluation workers and supervision.
# ------------------------------------------------------------------------------
add_library(centurion_workflow STATIC)
add_library(centurion::workflow ALIAS centurion_workflow)

target_sources(
  centurion_workflow
  PRIVATE workflow.cpp
  PUBLIC FILE_SET CXX_MODULES FILES workflow.cppm)

set_target_properties(centurion_workflow PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_workflow
  PUBLIC centurion::async centurion::error centurion::notify centurion::store
  PRIVATE centurion::log centurion::options centurion::warnings)
