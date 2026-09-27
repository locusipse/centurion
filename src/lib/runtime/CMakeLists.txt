# ------------------------------------------------------------------------------
# centurion::runtime — the reusable runtime composition as one C++ module,
# `centurion.daemon`: the lifecycle API in engine.cppm, the composition root and
# its classified error in the `:core` and `:error` partitions, the consumer-facing
# liveness-hold surface in `:liveness`, and engine.cpp as the single
# implementation unit. Every file in this directory is part of the
# module; ../main.cpp is the only daemon translation unit that is not.
#
# Every interface unit shares one file set because CMake forbids a public module
# source from requiring a private one. That costs no encapsulation: a partition
# is importable only from inside its own module, so `:core` and `:error` are
# unreachable to consumers by the language rules rather than by build-system
# convention, which is what the former private file set bought. `:liveness` is
# the one partition `engine.cppm` re-exports, because the liveness-hold surface
# is consumer-facing API; it imports `std` alone, so exporting it adds no link
# edge -- see `centurion_assert_link_closure_excludes` in tests/runtime.
# ------------------------------------------------------------------------------
add_library(centurion_runtime STATIC)
add_library(centurion::runtime ALIAS centurion_runtime)

# A consumer can validate and freeze its profile before it constructs the
# heavyweight daemon composition. Keep that contract in a narrow target so it
# neither starts an engine nor pulls in command application policy.
add_library(centurion_runtime_policy STATIC)
add_library(centurion::runtime_policy ALIAS centurion_runtime_policy)

target_sources(centurion_runtime_policy PUBLIC FILE_SET CXX_MODULES FILES policy.cppm)
target_sources(centurion_runtime_policy PRIVATE policy.cpp)

set_target_properties(centurion_runtime_policy PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(centurion_runtime_policy PUBLIC centurion::crypto PRIVATE centurion::options centurion::warnings)

target_sources(
  centurion_runtime
  PRIVATE engine.cpp
  PUBLIC FILE_SET
         CXX_MODULES
         FILES
         engine.cppm
         engine-core.cppm
         engine-error.cppm
         engine-support.cppm
         engine-supervision.cppm
         engine-liveness.cppm)

set_target_properties(centurion_runtime PROPERTIES CXX_MODULE_STD ON)

target_compile_definitions(
  centurion_runtime
  PRIVATE CENTURION_MIGRATIONS="${CENTURION_MIGRATIONS_PATH}")

target_link_libraries(
  centurion_runtime
  PUBLIC centurion::activity centurion::async centurion::config centurion::daemon_model centurion::extension
         centurion::protocol centurion::store centurion::workflow centurion::lua
  PRIVATE centurion::command_exec centurion::provider centurion::workspace_activity centurion::daemon_service centurion::daemon_grpc_inprocess centurion::daemon_grpc_unix
          centurion::daemon_grpc_tls centurion::crypto etc::error centurion::identity
          etc::json etc::log centurion::options centurion::http centurion::model centurion::warnings)
