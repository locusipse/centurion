# Terminal client architecture

## Status and scope

This document owns the internal architecture of the `centurion` terminal client
(`src/cmd/cli/`): its layer boundaries, the CLI engine's contract, how the
project's coroutine/executor topology applies to a client, and what each
presentation layer owns.

It defers to its siblings, and does not restate them:

| For | Read |
|-----|------|
| The wire contract and per-service semantics | [../protos/README.md](../protos/README.md) |
| Transport framing, auth, and streaming | [transport.md](transport.md) |
| Daemon internals | [../src/cmd/daemon/README.md](../src/cmd/daemon/README.md) |
| The decision to inject an executor rather than own threads | [ADR-0041](adr/0041-cli-client-concurrency-topology.md) |
| Command-owned application layers and dependency direction | [ADR-0010](adr/0010-command-owned-application-layers.md) |
| Delivery sequence and exit gates for the work below | [roadmap.md](roadmap.md) |

The terminal client performs no workflow execution. Every durable effect
happens behind the daemon service boundary.

## Implementation status

Slice numbers below refer to the terminal client architecture sequence in
[roadmap.md](roadmap.md).

| Capability | Status | Reference |
|------------|--------|-----------|
| Daemon-derived state held below the front ends | Partial | `console_controller`, CLI-private and flat |
| Layered layout (`engine/`, `repl/`, `tui/`, `command/`) | Built | slice 1 |
| One-shot run and workspace verbs behind an engine API | Built | slice 1 |
| Presentation targets free of Protobuf/gRPC | Built | slice 1 |
| Engine tests free of daemon-private headers and PTY | Planned | slice 2 |
| Executor injection and single-executor affinity | Planned | slice 3; ADR-0041 |
| Coroutine operations (`task<T>`) | Planned | slice 3; ADR-0041 |
| `task_scope`-owned run observers | Planned | slice 3; today `linked_run_observers` runs a 16-thread pool |
| Presentation/daemon state ownership split | Partial | slice 4; `tui_state` splits it, the REPL does not |
| Per-facet projections with generation counters | Planned | slice 4 |
| Served-surface negotiation via `HealthService` | Partial | slice 5; workspace controls only |
| Console, workspace, and model operations over gRPC | Planned | slice 6; extends [ADR-0032](adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md) |

## The architecture

The client is one engine with three presentation layers over it. The engine
holds everything derived from the daemon; each front end holds only what is
ephemeral to its own rendering.

### Layout

| Path | Target | Owns |
|------|--------|------|
| `main.cpp` | `centurion-cli` exe | Process entry: argv, terminal detection, exit code. Nothing else. |
| `command/` | `centurion::cli_command` | The `etc::argpcli` command tree, argument parsing, one-shot verb dispatch, stream formatting, and the exit-code table. |
| `repl/` | `centurion::cli_repl` | Line editor, ANSI prompt renderer, stream-backed loop. |
| `tui/` | `centurion::cli_tui` | FTXUI rendering ([ADR-0016](adr/0016-ftxui-cli-terminal-renderer.md)), presentation state, key-to-intent reduction. |
| `engine/` | `centurion::cli_engine` | Daemon-derived state, per-facet projections, coroutine operations, structured observers. |
| `engine/transport/` | (private to `cli_engine`) | Loopback TCP and gRPC adapters, Protobuf record translation. The modules-first exception. |
| `local_controls.cppm` | shared presentation | Client-local detach aliases and their completion; needed by both interactive front ends. |

### Dependency direction

```text
main.cpp ──▶ command ──┐
                       ├──▶ engine ──▶ engine/transport ──▶ centurion.v1 (PRIVATE)
            repl ──────┤
            tui  ──────┘

engine ──▶ centurion::async, centurion::config, centurion::crypto, centurion::identity
```

No presentation layer reaches `engine/transport/`. Protobuf and gRPC are
`PRIVATE` dependencies of `cli_engine`, so the boundary is enforced by the
target graph rather than by convention.

### The engine

The engine owns daemon-derived state and the selection that determines what it
subscribes to. Front ends own what is ephemeral to rendering.

| Engine | Front end |
|--------|-----------|
| Connection lifecycle; transcript and cursors; sessions; linked runs and statuses; workspaces; model catalog and durable selection; command catalog | Input buffer and cursor; scroll offset and viewport; theme; picker open state; search text; filters and sort order |
| Active session, selected run, selected interaction — these drive subscriptions | Row highlight and focus within a rendered list |

State is exposed as **per-facet projections** — connection, session and
transcript, linked runs, workspaces, model catalog and selection, command
catalog — each carrying its own monotonic generation. A front end observes a
facet's generation and re-reads only what changed, rather than re-rendering on
any state transition.

Durable mutation flows through `SubmitConsoleInput`, preserving the single
durable transcript, single idempotency key, and single classifier established
by [ADR-0011](adr/0011-durable-console-transaction-boundaries.md),
[ADR-0012](adr/0012-console-service-v1-contract.md), and
[ADR-0013](adr/0013-authority-preserving-console-context-snapshots.md). Typed
helpers are client-side façades that build catalog-derived command text and
correlate the result entry; they are not a second write path.

### Concurrency

Per [ADR-0041](adr/0041-cli-client-concurrency-topology.md), the engine owns no
threads. It is constructed with a `centurion::async::executor&`; all state
mutation and all callbacks occur there, so front ends read engine state
synchronously without locking or copying.

Operations are `task<std::expected<T, ingress_error>>`. Streaming follows take
a sink, posted to the engine executor. Per-run observers are `task<void>`
children of a `task_scope` that cancels and joins them on destruction, with
backoff via `sleep_for` on the scope's stop token. Synchronous socket and gRPC
calls are offloaded to a `blocking_executor` and rescheduled back before
touching state.

Each host supplies its own executor: the REPL and TUI a `thread_executor`
drained in step with their loops, tests a `manual_executor` whose `advance_by`
exercises reconnect backoff without sleeping.

### Presentation layers

All three front ends are peers over the same engine. `command/` is a
presentation layer too: it formats one-shot verbs (`run start`, `run show`,
`run watch`, and the `workspace` verbs) to streams and maps classified failures
to process exit codes. Transport selection, endpoint discovery, request-identity
generation, and daemon capability gating are the engine's, so no front end
chooses a wire adapter.

The exit-code table is engine vocabulary rather than `command/` policy, because
`run_repl` also returns a process exit code as its own contract, and siting the
table in `command/` would invert the dependency between two presentation
layers. Moving the mapping to `command/` requires the REPL to return a
classified `ingress_error` instead, which is a signature change deferred to the
executor slice that reshapes the engine surface anyway.

### Served surface

The `centurion.v1` schema is a superset of what any transport routes. A
generated stub does not imply a live endpoint. The client negotiates the served
surface at runtime through `HealthService.Check` and treats an unadvertised
capability as absent — never rendering an affordance the connected daemon
cannot execute.

## Invariants

1. `src/cmd/cli` links no Protobuf or gRPC target outside `engine/`.
2. Presentation layers never include a transport header; they see engine
   projections and `ingress_error` only.
3. The engine is single-executor affine. All state mutation and all callbacks
   occur on the injected executor; it acquires no internal locks.
4. The engine opens no store, executes no workflow, and imports nothing from
   `src/cmd/daemon` (ADR-0010).
5. Durable mutation flows through `SubmitConsoleInput`. Typed helpers are
   client-side façades over it, never a parallel write path.
6. The engine owns daemon-derived and subscription-driving state; front ends
   own ephemeral presentation state and never persist a second projection of a
   durable one.
7. The engine is CLI-private and is not promoted to `src/lib`. A non-CLI client
   consumes `centurion.v1`, not this code.
8. Capability is negotiated from `HealthService`, never inferred from the
   compiled schema. Unadvertised means unavailable, and unavailable affordances
   are withheld rather than shown as failing.

## Cross-references

- [ADR-0041](adr/0041-cli-client-concurrency-topology.md) — the client's
  executor topology, and the alternatives rejected.
- [ADR-0010](adr/0010-command-owned-application-layers.md) — command-owned
  layers and dependency direction.
- [ADR-0016](adr/0016-ftxui-cli-terminal-renderer.md) — FTXUI as the
  full-screen renderer.
- [ADR-0011](adr/0011-durable-console-transaction-boundaries.md),
  [ADR-0012](adr/0012-console-service-v1-contract.md),
  [ADR-0013](adr/0013-authority-preserving-console-context-snapshots.md) — the
  durable console chain the engine must not bypass.
- [ADR-0032](adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
  — cross-transport RPC semantics; its protocol-only-client and cross-adapter
  parity items gate remote console support.
- [../protos/README.md](../protos/README.md) — the wire contract.
- [transport.md](transport.md) — framing, auth, and streaming.
