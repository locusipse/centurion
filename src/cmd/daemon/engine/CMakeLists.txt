# ------------------------------------------------------------------------------
# centurion::daemon_app — the daemon application as one C++ module,
# `centurion.daemon`: the lifecycle API in engine.cppm, the composition root and
# its classified error in the `:core` and `:error` partitions, and engine.cpp as
# the single implementation unit. Every file in this directory is part of the
# module; ../main.cpp is the only daemon translation unit that is not.
#
# All three interface units share one file set because CMake forbids a public
# module source from requiring a private one. That costs no encapsulation: a
# partition is importable only from inside its own module, so `:core` and
# `:error` are unreachable to consumers by the language rules rather than by
# build-system convention, which is what the former private file set bought.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_app STATIC)
add_library(centurion::daemon_app ALIAS centurion_daemon_app)

target_sources(
  centurion_daemon_app
  PRIVATE engine.cpp engine-endpoint.cpp
  PUBLIC FILE_SET
         CXX_MODULES
         FILES
         engine.cppm
         engine-core.cppm
         engine-endpoint.cppm
         engine-error.cppm
         engine-support.cppm
         engine-supervision.cppm)

set_target_properties(centurion_daemon_app PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_daemon_app
  PRIVATE CENTURION_MIGRATIONS="${PROJECT_SOURCE_DIR}/migrations")

target_link_libraries(
  centurion_daemon_app
  PUBLIC centurion::activity centurion::async centurion::config centurion::daemon_model centurion::protocol
         centurion::store centurion::workflow centurion::lua
  PRIVATE centurion::daemon_service centurion::daemon_grpc_inprocess centurion::daemon_grpc_unix
          centurion::daemon_grpc_tls centurion::crypto etc::error centurion::identity
          etc::json etc::log centurion::options centurion::http centurion::model centurion::warnings)
