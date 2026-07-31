# ------------------------------------------------------------------------------
# centurion::daemon_grpc — the gRPC completion-op runtime adapter (ADR-0032
# "gRPC completion and shutdown ownership", task 5290).
#
# This is the narrow transport target that links gRPC, per the ADR's "only the
# narrow protocol/transport targets link gRPC" rule. It has two halves:
#
#   * grpc_runtime.cppm/.cpp — the clean `centurion.daemon.grpc_runtime`
#     module: bounded completion records, the structured RPC scope, and the
#     stop-admission / cancel / drain / fence / join shutdown ordering. It
#     never names a gRPC type (gRPC headers cannot compile inside a module
#     unit on the pinned toolchain — see ../CMakeLists.txt).
#   * grpc_cq_pump.hpp/.cpp — the plain header-boundary pair that owns the
#     `grpc::CompletionQueue` and its drain thread and forwards opaque tags to
#     `completion_adapter::deliver`.
#
# The concrete in-process/Unix/TLS listeners (tasks 5291-5293) build on this
# target; nothing else should link gRPC.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_grpc STATIC)
add_library(centurion::daemon_grpc ALIAS centurion_daemon_grpc)

target_sources(
  centurion_daemon_grpc
  PRIVATE grpc_runtime.cpp grpc_cq_pump.cpp
  PUBLIC FILE_SET CXX_MODULES FILES grpc_runtime.cppm
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         grpc_cq_pump.hpp)

set_target_properties(centurion_daemon_grpc PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_grpc
  PUBLIC centurion::async
  PRIVATE grpc++ centurion::options centurion::warnings)

# The concrete in-process listener (task 5291) builds on this runtime target and
# on the shared `rpc_dispatch` application boundary in `centurion::daemon_service`.
add_subdirectory(inprocess)

# The owner-only Unix-socket listener (task 5292) builds on the same completion
# runtime and shared dispatch boundary, and reuses the generated RunService gRPC
# stub target defined by inprocess/ — so it is added after it.
add_subdirectory(unix)

# The optional remote TLS/TCP listener (task 5293) is the sibling of the Unix
# listener: it builds on the same completion runtime and shared dispatch boundary
# and reuses the generated RunService gRPC stub target defined by inprocess/, so
# it is added after it too.
add_subdirectory(tls)
