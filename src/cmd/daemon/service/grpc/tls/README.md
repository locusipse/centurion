# Optional remote TLS/TCP gRPC listener

`centurion::daemon_grpc_tls` is the **TLS/TCP** transport in
[ADR-0032](../../../../../../docs/adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)'s
parity set (embedded · in-process gRPC · Unix-socket gRPC · **TLS/TCP gRPC**). It
is the sibling of the owner-only [Unix listener](../unix/README.md), differing by
a network bind and mutual-TLS credentials instead of an owner-only socket. It
hosts a real asynchronous gRPC server for authenticated remote callers.

## The invariants this directory exists to protect

- **Disabled by default; complete-or-off.** Remote TLS/TCP admission is off
  unless the frozen `config::remote_service_listener` policy is `enabled_` *and*
  complete: an explicit bind, TLS 1.3 mutual authentication, configured trust
  roots, a server certificate and key, and a non-empty exact fingerprint→principal
  map. If the complete policy is not present, `tls_listener::create` performs **no
  TCP bind at all** and returns the disabled result — there is no partial
  admission. Config load already validated an enabled policy's references; this
  layer re-checks completeness and fails closed defensively.
- **Identity by exact leaf fingerprint only.** Each admitted call maps the SHA-256
  of the presented leaf certificate's DER encoding to exactly one configured
  principal and its scopes. Subject names, issuer text, CA membership alone, and
  partial or normalized (case-folded/prefix) fingerprints do **not** select a
  principal — `config::find_certificate_principal` is an exact byte-for-byte
  lookup. An absent, malformed, untrusted, expired, or unmapped certificate fails
  closed — no principal, reject — before any domain mutation. Untrusted, expired,
  and absent certificates are refused by the TLS layer at handshake; a
  trusted-but-unmapped leaf is refused by the post-handshake fingerprint check
  before dispatch. Authorization stays per method/target inside `run_service`
  after authentication.
- **One application authority.** Every admitted RPC routes through the shared
  `centurion::service::dispatch_*` boundary (`../../../rpc_dispatch.hpp`) onto the
  one owning `run_service`, via the `local_reference` adapter in
  `centurion::daemon_service`, presenting the mapped principal. The listener owns
  no workflow transition, request-ledger decision, or persistence projection — it
  is a compatibility adapter over the one authority, never a second one.
- **Redacted peer material.** Certificate and key bytes are read into memory only
  to hand to gRPC's in-memory certificate provider; they never enter SQLite or
  logs. Only redacted per-reference version digests are retained for
  audit/effective-config (`describe_remote_material`), and a rejection message
  never echoes a certificate, key, subject, issuer, or fingerprint.

## How it is wired

- **Toolchain boundary.** gRPC and Protobuf headers cannot compile inside a C++
  module unit on the pinned toolchain, so the adapter is split into gRPC-free
  headers (`tls_identity.hpp`, `tls_listener.hpp`) plus plain `.cpp` files that own
  the gRPC and generated-stub include boundary — the same pattern as `../unix` and
  `../inprocess`.
- **Two halves.** `tls_identity.{hpp,cpp}` is the transport-free identity core: it
  imports `centurion.crypto` (the SHA-256 leaf DER fingerprint and PEM base64
  decode) and `centurion.config` (the frozen snapshot and the exact
  fingerprint→principal lookup). `tls_listener.{hpp,cpp}` owns the async TLS server,
  its completion queue, the default-off mutual-TLS bind, and the routing onto the
  one `run_service`. Keeping the identity core gRPC-free lets the fail-closed
  properties be tested without a live TLS handshake.
- **Codegen reuse.** The generated `RunService`, `ConsoleService`, and
  `ArtifactService` gRPC service stubs are produced once by the `../inprocess`
  subdir and reused here, so nothing is compiled twice and there is no ODR
  duplication.
- **Completion + shutdown ownership.** Identical to the Unix and in-process
  adapters: the completion-queue drain thread owns no application state and only
  forwards `(tag, ok)` into the task-5290 `completion_adapter`, which resumes RPC
  coroutines exclusively through the daemon's libuv I/O executor; synchronous
  `run_service`/SQLite work is offloaded to the bounded blocking executor.
  `shutdown` performs the ADR-0032 ordering — stop admission → cancel → drain
  within the deadline → fence → join the completion-queue thread — before the
  executors or repositories are destroyed.

## Scope

The listener serves `StartRun`, `GetRun`, the shared bounded `WatchRun`,
`WatchConsole`, and `WatchModels` streams, and every `ArtifactService` operation
over the optional mutual-TLS TCP endpoint. The Unix and in-process adapters
retain their narrower `StartRun`/`GetRun`/`WatchRun` surface. Protocol-only
clients and the rest of the declared service plane remain later parity work. The fail-closed
identity, default-off, redaction, artifact, and stream harness is
`tests/grpc_tls/`.
