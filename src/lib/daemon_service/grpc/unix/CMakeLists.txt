# ------------------------------------------------------------------------------
# centurion::daemon_grpc_unix — the owner-only local gRPC RunService listener
# over a Unix-domain socket (ADR-0032 "Transport parity, identity, and secure
# configuration" + "gRPC completion and shutdown ownership" + decision 835,
# task 5292).
#
# Like `centurion::daemon_grpc` and `centurion::daemon_grpc_inprocess` this is a
# narrow transport target that links gRPC (ADR-0032's "only the narrow transport
# targets link gRPC" rule). It reuses:
#
#   * the generated RunService gRPC service stub `centurion_run_grpc_generated`
#     (produced once by the sibling in-process adapter subdir, which is added
#     before this one), so nothing is compiled twice and there is no ODR
#     duplication of the message types;
#   * the task-5290 completion runtime `centurion::daemon_grpc`; and
#   * the shared `centurion::service::dispatch_*` application boundary and the
#     `local_reference` adapter in `centurion::daemon_service`, which presents
#     the explicit mapped local principal.
#
# unix_listener.hpp/.cpp are the plain header-boundary pair that owns the async
# server, its completion queue, the owner-only stale-recovering bind, and the
# routing onto the one `run_service`.
# ------------------------------------------------------------------------------

add_library(centurion_daemon_grpc_unix STATIC)
add_library(centurion::daemon_grpc_unix ALIAS centurion_daemon_grpc_unix)

target_sources(
  centurion_daemon_grpc_unix
  PRIVATE unix_listener.cpp
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         unix_listener.hpp)

set_target_properties(centurion_daemon_grpc_unix PROPERTIES CXX_MODULE_STD ON)

# The generated headers are reached as "centurion/v1/run.grpc.pb.h" and
# "centurion/v1/console.grpc.pb.h" through the PUBLIC include dirs exported by
# centurion_run_grpc_generated and centurion_console_grpc_generated; their own
# nested includes of the corresponding "*.pb.h" resolve through
# centurion_protocol_generated.
target_link_libraries(
  centurion_daemon_grpc_unix
  PUBLIC centurion::async
  PRIVATE centurion_run_grpc_generated centurion_console_grpc_generated centurion::daemon_grpc centurion::daemon_service
          grpc++ centurion::options centurion::warnings)
