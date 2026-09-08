# Owner-only Unix-socket gRPC RunService listener

`centurion::daemon_grpc_unix` is the **Unix-socket** transport in
[ADR-0032](../../../../../../docs/adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)'s
parity set (embedded · in-process gRPC · **Unix-socket gRPC** · TLS/TCP gRPC). It
hosts a real asynchronous gRPC `RunService` server bound to an instance-fixed
socket beneath the persistent owner-only runtime directory, for the trusted local
owner.

## The invariants this directory exists to protect

- **One application authority.** Every admitted RPC routes through the shared
  `centurion::service::dispatch_*` boundary (`../../rpc_dispatch.hpp`) onto the one
  owning `run_service`, via the `local_reference` adapter in
  `centurion::daemon_service`. The listener owns no workflow transition,
  request-ledger decision, or persistence projection — it is a compatibility
  adapter over the one authority, never a second one.
- **Explicit local-principal mapping.** The configured local identity from the
  frozen `config::unix_service_listener` policy maps to exactly one authenticated
  principal (with at least one declared scope); that principal is carried into the
  shared boundary. Filesystem access to the socket is **not** identity and **not**
  broader authorization — the mapping is a fixed configuration value, and
  authorization stays per method/target inside `run_service` after authentication.
  An empty principal or scope set fails before readiness.
- **Owner-only, safe startup.** The socket's parent directory and the socket
  itself are owner-only (mode 0700 dir, owner-owned; socket restricted to owner
  access and verified). Unsafe ownership, permissions, a foreign or non-socket
  path, or a bad path shape fails before readiness — the listener never replaces a
  path it does not own.
- **Bind-time stale-socket recovery (decision 835).** The socket name is fixed per
  daemon version, not unique per run, so an unclean exit leaves a stale file.
  Config load deliberately no longer rejects an existing socket path; the listener
  recovers at bind time by probing the path: `connect()` refused (or the path
  vanished) ⇒ **stale ⇒ unlink then bind**; a live listener answering ⇒ **another
  instance ⇒ fail startup** (do not stomp it); absent ⇒ **bind fresh**. A restart
  after an unclean exit binds cleanly with no operator intervention; two concurrent
  daemons on one path — the second fails.

## How it is wired

- **Toolchain boundary.** gRPC and Protobuf headers cannot compile inside a C++
  module unit on the pinned toolchain, so the adapter is a plain header
  (`unix_listener.hpp`, gRPC-free) plus a plain `.cpp` that owns the gRPC and
  generated-stub include boundary — the same pattern as `../inprocess` and
  `../tls`.
- **Codegen reuse.** The generated `RunService` gRPC service stub
  (`centurion_run_grpc_generated`) is produced once by the sibling `../inprocess`
  subdir and reused here, so nothing is compiled twice and there is no ODR
  duplication of the message types.
- **Completion + shutdown ownership.** Identical to the in-process adapter: the
  completion-queue drain thread owns no application state and only forwards
  `(tag, ok)` into the task-5290 `completion_adapter`, which resumes RPC coroutines
  exclusively through the daemon's libuv I/O executor; synchronous
  `run_service`/SQLite work is offloaded to the bounded blocking executor.
  `shutdown` performs the ADR-0032 ordering — stop admission → cancel → drain
  within the deadline → fence → join the completion-queue thread — before the
  executors or repositories are destroyed, then unlinks the owned socket.

## Scope

Task 5292 serves `StartRun`, `GetRun`, and `WatchRun` (replay) — the same surface
as the in-process adapter — over the owner-only socket. Task 6470 added the
non-console host-installed bundle surface (`StartBundleRun`,
`ListWorkflowBundles`). Task 6471 added `CancelRun`, the console surface's
existing selected-console-lineage operation, and the `ConsoleService`
registration above serves the rest of the console surface. `InteractionService`
is not registered on this listener; a client that calls `AnswerInteraction`
against this socket receives `UNIMPLEMENTED` rather than a hang, because no
service belonging to that name is registered here at all (see the invariant
this pattern relies on, documented at the arming site in `unix_listener.cpp`).
The listener harness is `tests/grpc_unix/` (scenario 1967).
