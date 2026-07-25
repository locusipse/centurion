# Optional remote TLS/TCP gRPC RunService listener tests (task 5293, scenario 1968,
# ADR-0032 "Transport parity, identity, and secure configuration" + "gRPC
# completion and shutdown ownership").
#
# Proves the fail-closed negatives the TLS listener owns — default-off admission,
# exact leaf-fingerprint→principal mapping (and every near-miss rejection), and
# redacted audit material — at the transport-free identity seam plus the listener's
# default-off gate. The seam is gRPC-free, so these are deterministic and need no
# live TLS handshake or test PKI.

add_executable(centurion_grpc_tls_listener_tests grpc_tls_listener_tests.cpp)

# No CXX_MODULE_STD here: this target consumes modules (centurion.async/config/
# crypto) but authors no module unit of its own, matching the sibling grpc_unix /
# grpc_inprocess test targets.

target_link_libraries(
  centurion_grpc_tls_listener_tests
  PRIVATE centurion::daemon_grpc_tls centurion::daemon_service centurion_run_grpc_generated
          centurion::config centurion::crypto centurion::store centurion::async centurion::notify
          grpc++ centurion::options centurion::warnings Catch2::Catch2WithMain centurion_catch2_compat)

catch_discover_tests(
  centurion_grpc_tls_listener_tests
  TEST_PREFIX "centurion.grpc_tls."
  PROPERTIES LABELS "grpc;tls;listener;integration")
