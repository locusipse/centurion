# 0027 — gRPC as the daemon transport

- Status: superseded by 0032
- Date: 2026-07-19
- Superseded by: [ADR-0032](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md),
  which settles the gRPC transport question inside the broader canonical
  RPC-semantics, artifact-stream, and authenticated-transport contract.

## Context

Protocol Buffers are the canonical control-plane contract, and the tech spec has
always named gRPC as the transport that carries it: "Protobuf defines the
messages and services; gRPC supplies the initial local and remote socket
transports" (tech-spec, *Protobuf RPC and client events*). The roadmap records
the same intent in Phase 0's contract list and in Phase 2's deliverable "gRPC
server adapters for Unix-domain-socket and optional TLS/TCP listeners."

That transport was never built. Walking skeleton 3 needed an authenticated
socket to prove the durable tool-turn path end to end, and Phase 2's exit gate
is purely durability — "a multi-step fake workflow survives process termination
at every persistence boundary" — so it could close without the transport
deliverable. What shipped instead (M4) is a hand-rolled framing: a five-byte
header of one method tag plus a big-endian length, a 64-byte bearer token
prefixing every request payload, and response tags `1=message`, `2=end`,
`3=error` for server streaming. It is implemented twice on purpose —
`src/cmd/daemon/service/tcp_listener.cpp` and `src/cmd/cli/tcp_ingress.cpp` —
so a framing divergence surfaces as a failing round-trip test.

Three forces now make that interim transport the wrong thing to keep extending.

**The duplication compounds.** The `.proto` files declare 31 RPCs across seven
services, three of them server-streaming, in gRPC's own vocabulary. Twenty-eight
are hand-transcribed into a parallel registry of integer method tags maintained
in two files that must stay in sync. Every RPC added from here costs two
implementations plus a tag, and all of it is deleted when gRPC lands.

**Skeleton 5 requires what gRPC provides.** "Remote control plane: authenticated
TLS client → registered remote workspace → reconnectable event stream" cannot be
reached without hand-rolling TLS, reconnection, and stream resumption on top of
the current framing.

**The integration cost is lower than the tech spec assumes.** The spec describes
wrapping gRPC completion-queue operations as `centurion.async` awaiters, which
is substantial work. But the service layer is already transport-independent and
already synchronous: `run_service`, `console_service`, `interaction_service`,
and `workspace_service` contain zero socket or framing references, and
`tcp_listener` already runs socket readiness on the libuv loop while dispatching
synchronous service and store calls to the bounded blocking executor. gRPC's
synchronous server API maps onto that existing shape directly.

## Decision

### gRPC becomes the daemon transport, ahead of its Phase 2 position

Vendor gRPC under the existing CPM convention (release archive, `URL_HASH`,
committed under `vendor/`, declared in `cmake/dependencies.cmake`) and generate
server and client stubs from the existing `centurion.v1` service definitions.
The `.proto` files do not change: they already declare every service and method,
so this ADR adopts a transport for an unchanged contract rather than altering
the wire contract itself.

### The synchronous server API first, completion-queue awaiters later

The initial adapter uses gRPC's synchronous server API, dispatching to the
existing synchronous handlers on the daemon's bounded blocking executor. This
preserves the concurrency topology fixed by ADR-0002 rather than changing it:
libuv remains the event backend, and handler execution remains on the bounded
pool. The tech spec's completion-queue-awaiter design is deferred to a later
ADR, to be justified by measured need rather than adopted speculatively.

### Migration runs both transports in parallel

The gRPC listener is introduced beside the existing framed listener on a
separate port, not in place of it. Methods port across in three stages —
health first, then the 28 unary methods, then the three streaming methods — and
the framed listener and its CLI counterpart are deleted only after the last
method has moved and the black-box CLI tests pass against gRPC alone. Those
tests exercise the shipped binaries rather than the framing, so they remain the
regression gate throughout.

### The authorization seam moves; durability does not

Bearer-token validation moves from `authenticate_frame` at the frame boundary to
a gRPC interceptor reading call metadata. The principal derivation, the
ADR-0005 durable request ledger, idempotent replay of successes and canonical
redacted failures, and ordered `WatchRun` replay from an event sequence all live
in the service layer and are unchanged by this decision. The security boundary —
loopback-only bind except under ADR-0004's container opt-in — is preserved
exactly; TLS and remote listeners remain out of scope until skeleton 5 and will
require their own ADR.

### A spike gates the commitment

Before the port begins, a spike vendors gRPC and serves `HealthService` (one
method, no streaming) over a second port. It must demonstrate hermetic
configuration with no network access after vendoring, and a clean composition of
the synchronous server with the libuv loop and blocking executor. If either
fails, this ADR is revisited rather than worked around.

## Alternatives considered

**Keep the hand-rolled framing.** Rejected because the cost is not flat. Each new
RPC is implemented twice and discarded later, and the framing cannot reach
skeleton 5's TLS and reconnectable-stream requirements without becoming a
private reimplementation of gRPC.

**Adopt gRPC but build completion-queue awaiters immediately, as the tech spec
describes.** Rejected as premature. It changes the concurrency topology fixed by
ADR-0002 at the same time as the transport, doubling the risk of the migration,
and the synchronous API already matches how the service layer executes today.
The awaiter design remains available as a later, separately justified step.

**Replace the framing with a different RPC stack (Cap'n Proto, custom HTTP/2).**
Rejected because the contract is already Protobuf service definitions. Any
non-gRPC stack discards the generated stubs that make this migration mostly
deletion.

**Defer until skeleton 5, as currently scheduled.** Rejected because the RPC
surface grows between now and then, and every method added in the interim is
paid for twice.

## Consequences

The generated stubs become the single source of truth for the method registry:
the hand-maintained integer tags disappear from both the daemon and the CLI, and
adding an RPC becomes a `.proto` change plus one handler. The three streaming
methods lose their most bespoke code — the `WatchRun` read-watcher lifetime
juggling becomes a `ServerWriter`. Skeleton 5's TLS and reconnection stop being
bespoke work. Standard tooling (`grpcurl`, reflection, interceptors) becomes
available against a running daemon.

The costs are a materially larger vendored tree — gRPC pulls c-ares, re2, zlib,
and a TLS stack, though Abseil and Protobuf, its two heaviest dependencies, are
already vendored — and a longer build. `src/cmd/daemon/service/` remains the
documented modules-first exception, and this decision deepens rather than
relieves it: generated `.grpc.pb.h` headers join the `.pb.h` headers that
already cannot compile inside a C++ module unit on the pinned toolchain.

The commitment is that `centurion.v1` service definitions, not a private framing
document, define the daemon's callable surface, and that the daemon's transport
is a generated adapter over handlers that remain transport-independent and
synchronous. Until the migration completes, the daemon carries two listeners and
the maintenance of both.

This ADR does not change the wire contract, the durability model, the SQLite
schema, or the Lua host surface. It changes the transport that carries an
unchanged contract, and it defers the concurrency-topology question that the
tech spec's awaiter design would otherwise raise.
