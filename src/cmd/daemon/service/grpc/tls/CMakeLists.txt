# ------------------------------------------------------------------------------
# centurion::daemon_grpc_tls — the optional remote gRPC RunService listener over
# TLS 1.3 mutual-authentication TCP (ADR-0032 "Transport parity, identity, and
# secure configuration" + "gRPC completion and shutdown ownership", task 5293).
#
# Like `centurion::daemon_grpc`, `centurion::daemon_grpc_inprocess`, and
# `centurion::daemon_grpc_unix` this is a narrow transport target that links gRPC
# (ADR-0032's "only the narrow transport targets link gRPC" rule). It reuses:
#
#   * the generated RunService gRPC service stub `centurion_run_grpc_generated`
#     (produced once by the sibling in-process adapter subdir, added before this
#     one), so nothing is compiled twice and there is no ODR duplication of the
#     message types;
#   * the task-5290 completion runtime `centurion::daemon_grpc`; and
#   * the shared `centurion::service::dispatch_*` application boundary and the
#     `local_reference` adapter in `centurion::daemon_service`, which presents
#     the principal mapped from the presented leaf certificate's fingerprint.
#
# It has two halves:
#
#   * tls_identity.hpp/.cpp — the gRPC-/Protobuf-free identity core: it imports
#     `centurion.crypto` (SHA-256 leaf DER fingerprint + PEM base64 decode) and
#     `centurion.config` (frozen snapshot + exact fingerprint→principal lookup).
#     Keeping it transport-free lets the fail-closed identity properties be tested
#     without a live TLS handshake.
#   * tls_listener.hpp/.cpp — the plain header-boundary pair that owns the async
#     TLS server, its completion queue, the default-off mutual-TLS bind, and the
#     routing onto the one `run_service`.
# ------------------------------------------------------------------------------

add_library(centurion_daemon_grpc_tls STATIC)
add_library(centurion::daemon_grpc_tls ALIAS centurion_daemon_grpc_tls)

target_sources(
  centurion_daemon_grpc_tls
  PRIVATE tls_identity.cpp tls_listener.cpp
  PUBLIC FILE_SET
         HEADERS
         BASE_DIRS
         "${CMAKE_CURRENT_SOURCE_DIR}"
         FILES
         tls_identity.hpp tls_listener.hpp)

set_target_properties(centurion_daemon_grpc_tls PROPERTIES CXX_MODULE_STD ON)

# The generated header is reached as "centurion/v1/run.grpc.pb.h" through the
# PUBLIC include dir exported by centurion_run_grpc_generated; its own nested
# include of "centurion/v1/run.pb.h" resolves through centurion_protocol_generated.
target_link_libraries(
  centurion_daemon_grpc_tls
  PUBLIC centurion::async
  PRIVATE centurion_run_grpc_generated centurion_console_grpc_generated centurion_artifact_grpc_generated centurion::daemon_grpc centurion::daemon_service
          centurion::config centurion::crypto grpc++ centurion::options centurion::warnings)
