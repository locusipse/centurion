# TLS listener test PKI

These files are committed, test-only TLS 1.3 mutual-authentication fixtures for
`centurion_grpc_tls_listener_tests`. They contain no production identities,
trust roots, or credentials.

- `trusted-ca.pem` signs `server.pem` (SAN `localhost`) and
  `mapped-client.pem`.
- `untrusted-ca.pem` signs `untrusted-client.pem`, which the listener must
  reject.
- `expired-client.pem` is signed by the trusted root but expired on
  2021-01-01, which the listener must reject at the TLS handshake.

The associated private keys are intentionally test-only material required for
the live client and listener handshakes. The extension and CA files record the
fixture provenance and let the expiry relationship be inspected or recreated.
