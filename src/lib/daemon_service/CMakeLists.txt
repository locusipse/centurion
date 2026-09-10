# ------------------------------------------------------------------------------
# centurion::daemon_service — the daemon's service layer: `centurion::service`
# handlers, their console/workspace collaborators, and the transport adapter
# that currently fronts them.
#
# This directory is the project's one documented exception to the modules-first
# rule in docs/coding_style_guide.md. Generated Protocol Buffer headers do not compile
# inside a C++ module unit on the pinned toolchain — neither an interface unit
# nor an implementation unit — because protobuf declares `VarintParseSlowArm`
# with internal linkage in `parse_context.h` and Clang prunes internal-linkage
# declarations from the global module fragment, leaving the `VarintParse`
# template with no viable overload. Only a plain translation unit compiles. The
# handlers therefore stay header + .cpp pairs, and the invariant to preserve is:
#
#     no generated Protobuf header is included outside this directory.
#
# That constraint is a property of Protobuf, not of the transport, so it
# outlives the planned move to gRPC (see docs/adr/0032, which supersedes the
# original 0027 proposal). The clean C++ modules
# in this directory are ordinary module units and are here because they belong
# to this library, not because of the exception.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_service STATIC)
add_library(centurion::daemon_service ALIAS centurion_daemon_service)

target_sources(
  centurion_daemon_service
  PRIVATE agent_service.cpp artifact_readiness.cpp artifact_service.cpp bundle_readiness.cpp chat_prerequisites.cpp console_command.cpp console_engine.cpp console_service.cpp embedded_reference.cpp evidence_staging.cpp ingress.cpp interaction_console_bridge.cpp interaction_service.cpp local_reference.cpp rpc_audit.cpp rpc_dispatch.cpp rpc_semantics.cpp run_control_console_bridge.cpp run_service.cpp tcp_listener.cpp workspace_read.cpp workspace_readiness.cpp workspace_service.cpp
  PUBLIC FILE_SET CXX_MODULES FILES bounded_stream.cppm workspace_read.cppm replay_follow.cppm
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         admission.hpp
         agent_service.hpp
         artifact_readiness.hpp
         artifact_reconcile.hpp
         artifact_service.hpp
         bundle_readiness.hpp
         chat_prerequisites.hpp
         console_command.hpp
         console_engine.hpp
         console_service.hpp
         embedded_reference.hpp
         ingress.hpp
         interaction_console_bridge.hpp
         interaction_service.hpp
         local_reference.hpp
         rpc_audit.hpp
         rpc_dispatch.hpp
         rpc_semantics.hpp
         run_control_console_bridge.hpp
         run_service.hpp
         tcp_listener.hpp
         workspace_readiness.hpp
         workspace_service.hpp)

set_target_properties(centurion_daemon_service PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_service
  PUBLIC centurion_protocol_generated
  PRIVATE centurion::crypto centurion::identity centurion::model centurion::options centurion::warnings
          centurion::store centurion::notify centurion::async centurion::runtime_policy etc::json uv_a)

# grpc/ owns the narrow gRPC transport targets (ADR-0032); they are the only
# targets that link gRPC. It is added last so its in-process listener subtarget
# can link `centurion::daemon_service` (defined above) for the shared
# `rpc_dispatch` application boundary and `run_service`.
#
#   * grpc/          — `centurion::daemon_grpc`, the completion-op runtime
#                      adapter (task 5290); names no gRPC service type.
#   * grpc/inprocess — `centurion::daemon_grpc_inprocess`, the in-process gRPC
#                      RunService adapter (task 5291) that routes through the
#                      shared `rpc_dispatch` boundary and the completion runtime.
#   * grpc/unix      — `centurion::daemon_grpc_unix`, the owner-only Unix-socket
#                      gRPC RunService listener (task 5292): same completion
#                      runtime and shared `rpc_dispatch` boundary, with owner-only
#                      stale-recovering bind and an explicit local-principal map.
add_subdirectory(grpc)
