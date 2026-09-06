# In-process gRPC RunService adapter

`centurion::daemon_grpc_inprocess` is the **in-process** transport in
[ADR-0032](../../../../../../docs/adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)'s
parity set (embedded · authenticated-loopback · **in-process gRPC** · Unix-socket
gRPC · TLS/TCP gRPC). It hosts a real asynchronous gRPC `RunService` server
reachable only through gRPC's in-process channel — no socket, no TLS — for
trusted local callers.

## The one invariant this directory exists to protect

The in-process adapter is a **compatibility adapter over the one application
authority, never a second one**. Every admitted RPC is routed through the shared
`centurion::service::dispatch_*` boundary (`../../rpc_dispatch.hpp`) onto the one
owning `centurion::service::run_service`. That boundary is the single canonical
gate sequence — call validity → capability → request validation → idempotency →
operation → response — so the in-process, loopback, and embedded transports
cannot drift in semantics, authorization context, applied limits, or canonical
errors. The adapter owns no workflow transition, request-ledger decision, or
persistence projection.

It presents the trusted `run_service::embedded_principal`, matching the embedded
adapter's authorization context, because the in-process channel is a local
trust boundary, not a network one.

## How it is wired

- **Toolchain boundary.** gRPC and Protobuf headers cannot compile inside a C++
  module unit on the pinned toolchain, so the adapter is a plain header
  (`inprocess_server.hpp`, gRPC-free) plus a plain `.cpp` that owns the gRPC and
  generated-stub include boundary — the same pattern as `../unix`, `../tls`, and
  the daemon `ingress` bridge.
- **Codegen.** Only the `RunService` gRPC *service* stub is generated here
  (`grpc_cpp_plugin`); the message types are reused from
  `centurion_protocol_generated`, so nothing is compiled twice.
- **Completion + shutdown ownership.** The server consumes the task-5290
  `centurion::daemon_grpc` runtime: the completion-queue drain thread owns no
  application state and only forwards `(tag, ok)` into the bounded
  `completion_adapter`, which resumes RPC coroutines exclusively through the
  daemon's libuv I/O executor. Synchronous `run_service`/SQLite work is offloaded
  to the bounded blocking executor. `shutdown` reuses the ADR-0032 ordering:
  stop admission → cancel → drain within the deadline → fence → join the
  completion-queue thread, all before the executors or repositories are
  destroyed.

## Scope

Task 5291 serves `StartRun`, `GetRun`, and `WatchRun` (replay) — enough to
exercise reads, mutations, canonical errors, applied limits, request-ledger
replay, and stream ordering across the transport, and to establish the seam the
Unix-socket (5292) and TLS/TCP (5293) listeners build on. The parity harness is
`tests/grpc_inprocess/` (scenario 1966).
