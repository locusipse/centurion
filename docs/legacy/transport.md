# Centurion Daemon Transport Specification

## Status and scope

**Pending decision (2026-12-05).** This spec is accurate for the daemon on
`main`. Whether the daemon, its gRPC transport and the console survive the move
to an agent-facing substrate is an open question in
[direction.md](../direction.md#open-questions); the answer also decides where the
run-event stream is served.

This document is the source of truth for the **daemon transport**: how a client
request crosses the process boundary into the daemon's `centurion.v1`
application services and how results (including live streams) return. It
describes the *target* architecture in a timeless voice; whether a given piece
exists today is answered only by the [implementation
status](#implementation-status) matrix.

This spec owns:

- the **wire protocol** — framing, method routing, authentication;
- the **threading and executor model** the transport runs on;
- the **per-connection store model** and how mutations vs. reads are routed;
- **streaming / follow** semantics and backpressure;
- **bounds, failure classification, and shutdown drain**;
- the **transport boundary** — how adapters (TCP now, gRPC next) front the
  services without owning application logic.

It explicitly does **not** own, and only references at the seam:

- the **application services** themselves (`run_service`, `console_engine`,
  `workspace_service`, `interaction_service`) — their behavior is the services'
  own contract; the transport only frames, authenticates, routes, and serializes.
- the **workflow/activity runtime** — reached only through those services. See
  [workflow-engine.md](workflow-engine.md).
- **client-side** framing/rendering — see [tech-spec.md](tech-spec.md) §Engine
  facade.

Directory-level orientation is in
[`src/lib/daemon_service/README.md`](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/src/lib/daemon_service/README.md); the
line-by-line request flow is in `tcp_listener.cpp` and is deliberately not
restated here.

## Implementation status

| Capability                                              | Status  | Reference |
|---------------------------------------------------------|---------|-----------|
| Loopback TCP transport, unary + streaming               | Built   | ADR-0003, `tcp_listener.cpp` |
| Bearer-token auth + one-way principal derivation        | Built   | `authenticate_frame`, `loopback_token_principal` |
| Factory-minted per-call SQLite; writer vs. blocking routing | Built | ADR-0002, `dispatch()` |
| Bounded framing + stream-frame backpressure             | Built   | `max_frame_bytes_`, `max_stream_output_frames_` |
| Deterministic shutdown drain                            | Built   | `shutdown()` / `notify_if_drained()` |
| Container-namespace bind opt-in                         | Built   | ADR-0004, `bind_all_interfaces_` |
| Full method roster (run/console/workspace/interaction/models/health/agent/artifact) | Built | `dispatch()` ladder |
| Embedded in-process adapter (no socket)                 | Built   | `ingress.{hpp,cpp}` `start_run_embedded` |
| Durable `(principal, request_id)` ledger on mutations   | Built   | ADR-0005 |
| Fail-closed capability advertisement (health + pre-dispatch gate) | Built | `advertised_capability`, `artifact_readiness`, `workspace_readiness` — see [service README](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/src/lib/daemon_service/README.md#capability-advertisement) |
| Advertisement scoped to the requesting principal/transport | Built (not yet differentiating) | the workspace tool keys carry an authorization axis — `dispatch()` threads this listener's principal and its fixed `loopback` transport into `workspace_capability_probe`. One shared bearer token means every authenticated caller resolves to the same principal, so the axis is enforced but cannot yet differentiate one operator from another (GAP-007) |
| Distinct wire error code for unauthenticated/permission | Partial | maps to `invalid_argument` — the `centurion.v1.ErrorCode` enum has no dedicated value |
| gRPC transport adapter                                  | Planned | ADR-0032 (accepted) |
| `service_surface` port (transport-agnostic dispatch)    | Planned | arrives with the second adapter — see [Boundary](#the-transport-boundary) |

## The invariant that shapes everything

> **No generated Protobuf header is included outside `src/lib/daemon_service/`.**

Generated Protobuf headers do not compile inside a C++ module unit on the pinned
toolchain (protobuf declares `VarintParseSlowArm` with internal linkage; Clang
prunes internal-linkage declarations from a module's global fragment). So the
Protobuf-facing transport and services are **plain translation units** behind
Protobuf-free headers, consumed by the `centurion.daemon` module. This is a
property of Protobuf, not of the transport, so it **outlives the move to gRPC**
(ADR-0032). Consequence: the services are Protobuf-native — they take
`centurion::v1::*` messages directly — which is *well-suited* to a Protobuf wire
contract and to gRPC, and is a deliberate design choice rather than debt.

## Threading and executor model

The transport runs entirely on the daemon's existing ADR-0002 topology — it owns
no threads of its own. Three contexts cooperate:

```mermaid
flowchart LR
    subgraph io["I/O loop (1 libuv thread)"]
      A["accept / read"] --> C["consume: frame + auth + route"]
      W["write / close"]
    end
    C -->|mutation| WR["writer executor (1 serial thread)"]
    C -->|read| BL["blocking pool (N workers)"]
    WR --> DISP["dispatch: own SQLite conn → service"]
    BL --> DISP
    DISP -->|completion posted back| W
```

- **All libuv socket handles are confined to the I/O loop.** Accept, read,
  write, and close callbacks never block.
- Each authenticated call is **posted off the loop** to one of two executors,
  chosen by whether it mutates state:
  - **mutations** → the **writer executor** (one serialized thread), so every
    mutating SQLite transaction serializes — ADR-0002's "one serialized writer
    queue" realized as a single line of routing.
  - **reads** → the **blocking pool** (concurrent workers) — ADR-0002's
    "separate read-only connections."
- The **completion is posted back to the I/O loop** before any libuv handle is
  touched again.

## Lifecycle ownership

The invocation edge resolves listener policy into a dedicated
`transport_config`: whether transport is enabled, its concrete port and bearer
token, follow-poll policy, and the closed container-bind opt-in. The engine
consumes that policy in its final initialization phase and owns the resulting
listener. A disabled transport phase is a no-op that binds no socket; embedded
service access remains available.

Moving policy resolution to the edge does not move the transport boundary. The
listener still receives daemon-owned executors, notifier, console engine, and
database connection factory from the engine, and remains the first subsystem
stopped during reverse unwind. Enablement also does not alter the wire or
authorization contract: every socket request uses the same framing, bearer
validation, principal derivation, and application-service boundary described
below.

## Per-connection store model

Each dispatch asks the edge-injected database connection factory for its
**own** connection to the same WAL database and constructs repositories and
services over it for that call. Production transport never reopens an
advertised database path and never borrows the engine's writer connection. This
is not incidental: a live `WatchRun` follow *requires* a database handle
separate from the concurrent writer, and a factory-minted per-call handle
satisfies that by construction. Notifier hooks installed on those repositories
publish committed sequences so follows wake immediately rather than polling.

## Wire protocol

### Frame

Every request and response frame is a **5-byte header + payload**:

```
request:   [ method tag : 1 ][ length : 4 ][ payload : length ]
                                            payload = [ bearer token : 64 hex ][ centurion.v1 request ]

response:  [ frame kind : 1 ][ length : 4 ][ payload : length ]
```

- **Request** byte 0 is a **stable 1-byte method tag** (the router key — *not*
  the Protobuf type); the payload is the auth token prefix followed by the
  serialized request message.
- **Response** byte 0 is a **frame kind**: `message` (a serialized `centurion.v1`
  response), `end` (clean terminator), or `error` (a serialized `ErrorDetail`).
- A unary call answers with one `message` frame then `end`, or a single `error`
  frame. A stream answers with many `message` frames then `end`.

### Method roster

Method tags are stable, append-only 1-byte values grouped by service (numeric
assignments live in `tcp_listener.cpp`):

| Service | Operations |
|---------|------------|
| Run | `start_run`*, `get_run`, `watch_run`†, `prepare_run_follow`, `pause_run`*, `resume_run`*, `cancel_run`* |
| Console | `create_console`*, `get_console`, `list_consoles`, `close_console`*, `submit_console`*, `watch_console`†, `command_catalog` |
| Workspace | `register_workspace`*, `unregister_workspace`*, `list_workspaces`, `show_workspace`, `select_workspace`* |
| Interaction | `list_interactions`, `answer_interaction`* |
| Models | `refresh_models`*, `list_models`, `explain_model`, `get_console_model_selection`, `select_console_model`*, `watch_models`† |
| Health | `check_health` |
| Agent | `get_agent_turn` |
| Artifact | `get_artifact`, `list_artifacts`, `download_artifact`†, `begin_artifact_upload`*, `upload_artifact`*, `get_artifact_upload`, `commit_artifact_upload`*, `abort_artifact_upload`* |

`*` mutating (routed to the writer executor). `†` streaming (keeps the read
watcher active). All others are reads on the blocking pool.

The Agent loopback surface is currently `get_agent_turn` only; `ListAgentTurns`
and `WatchAgentTurn` exist in `agent.proto` but are not yet wired to the
loopback transport.

`RunService` also defines the non-console host-installed bundle surface
(`StartBundleRun`, `ListWorkflowBundles`,
[ADR-0047](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0047-host-installed-bundle-admission.md)). It is deliberately
absent from the roster above: it has no loopback method tag and is armed only on
the owner-only Unix gRPC listener. Both operations declare the
capability key `centurion.workflow.bundles`, resolved by a probe over the live
bundle schema, so a transport that does not compose that probe — this loopback
listener, the in-process adapter, and the remote TLS listener — resolves the key
to `nullopt` and refuses the operation. A client therefore learns that support is
absent from the advertised capability set rather than inferring it from the
Protobuf declaration. The probe covers both the immutable bundle tables and the
mutable admission lifecycle migration 0028 adds
([ADR-0048](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0048-bundle-admission-lifecycle.md)): a start consults the
lifecycle, so a database migrated to 0027 but not 0028 reports the surface
unsupported instead of advertising it and refusing every call.

Two appended fields carry that lifecycle on the wire, neither renumbering nor
redefining anything: `WorkflowBundle.published` says whether a listed version is
the one a start naming no version resolves to, and
`StartBundleRunRequest.use_published_version` selects it. A request setting the
flag must leave `bundle_version` unset — a start states one selection. The
canonical request digest appends its published marker only when the flag is set,
so a request written before the selector existed keeps the digest it already
committed under and a retry across an upgrade replays instead of surfacing as an
idempotency conflict. A retired version refuses new admission with the
byte-identical `not_found` an unknown bundle gives and is absent from
`ListWorkflowBundles`, while every run it already admitted stays readable through
`GetRun`, `WatchRun`, and `FollowRun`. That refusal applies only to a `request_id`
that has not already succeeded: a completed start replays ahead of the lifecycle
check, so withdrawing or re-selecting a version narrows *new* admission without
stranding a caller that lost its acknowledgement and no longer knows its run id.
The replayed response carries the bundle that **admitted** the run, not the one
published when the retry arrived, so `run` and `bundle` in one message always name
the same admission.

**Not arming that surface is not the same as not enforcing bundle ownership**,
and the two must not be read as one statement. Runs admitted through the Unix
listener live in the same database this listener reads, so a loopback caller
holding the shared token could otherwise retrieve another principal's
bundle-admitted run — its durable input and its complete event history — through
`GetRun`, `WatchRun`, or `FollowRun`, none of which are bundle methods. The
ownership check in `run_service::authorize_run_lineage` is armed by
*composition*: it fails open when the service is built with a null
`bundle_repository`, and a bundle-admitted run is console-unlinked by schema
fence, so console lineage does not cover it. This listener therefore constructs a
`bundle_repository` for every dispatch even though it routes no bundle method,
and a listener-composition test pins that, mirroring the existing console-axis
guard.

### The Unix listener's own surface (task 6471)

The owner-only Unix gRPC listener (`src/lib/daemon_service/grpc/unix/`) is a
separate `RunService` + partial `ConsoleService` server, not the loopback
listener the roster above describes; its served surface is documented in
[its own README](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/src/lib/daemon_service/grpc/unix/README.md) rather than
restated here. It now also arms `CancelRun` — transport exposure only, reusing
`CancelRun`'s existing selected-console-lineage semantics unchanged, exactly the
class of change the console-surface commit made for `ConsoleService`. It does
**not** register `InteractionService` at all. gRPC synthesizes `UNIMPLEMENTED`
immediately for a method belonging to no registered service, as opposed to the
registered-but-unarmed case documented at the arming site in
`unix_listener.cpp` (a call queues with no consumer and hangs until the client's
deadline) — so a caller who tries `AnswerInteraction` against this listener gets
a fast, clean, classified refusal rather than a hang, and rather than inferring
support from the Protobuf declaration.

`centurion::client` (`src/lib/client/`, [library-consumption.md](library-consumption.md))
is the public protocol client built against this listener: typed
`resolve_endpoint`/`start_run`/`start_bundle_run`/`list_workflow_bundles`/
`probe_bundle_capability`/`get_run`/`watch_run`/`cancel_run`/`answer_interaction`
operations reusing the canonical service semantics above unchanged, with no
daemon execution dependency. Because `CancelRun` and `AnswerInteraction` both
still require a selected console session, a bundle-admitted (console-less) run
cannot be cancelled or answered through this client, or through any other
transport, today.

### Authentication

The payload's **64-character lowercase-hex bearer token** is validated by
`authenticate_frame` *before* the remaining bytes are parsed as Protobuf
(`config::ensure_bearer_token`, `~/.centurion/token`). A valid call receives an
**opaque principal** derived from the token by one-way SHA-256
(`loopback_token_principal`); the raw credential never reaches a service.
Mutations dispatch through the same durable `(principal, request_id)` ledger as
embedded mode (ADR-0005). A missing/invalid token is rejected as
`invalid_argument` before the service is reached — the wire `ErrorCode` enum has
no dedicated unauthenticated value (see the `Partial` status row).

## Request lifecycle (unary)

1. **accept** → a new connection, `uv_read_start`.
2. **read** appends bytes; `consume` runs once a full frame is buffered.
3. **consume**: enforce the frame-size bound, split the frame, authenticate, set
   the connection single-flight (`busy_`), `uv_read_stop` (unary calls pause
   reads until the reply is written), classify mutating → pick the executor, and
   `try_post` the dispatch. A saturated executor → `resource_exhausted`.
4. **dispatch** (off-loop): open a per-connection SQLite handle, build the
   repositories/services, parse the request, call the service, and build the
   output frames (`message` + `end`, or `error`).
5. **completion** (posted back to the I/O loop): clear `busy_`, queue the frames,
   then either close (if `close_after`) or resume reads and consume pipelined
   bytes.
6. **write**: frames drain one at a time via `uv_write`; the next starts on
   write-completion; empty + stop-requested closes the connection.

## Streaming and backpressure

Streaming methods (`watch_run`, `watch_console`, `watch_models`) differ in
`dispatch`: instead of accumulating a frame vector, the service receives a
**sink callback** and the read watcher stays **active** so a client EOF/reset
trips the connection stop-token and cancels the follow — no helper thread.

Backpressure is explicit and bounded: `post_output` increments a
per-connection `pending_stream_frames_` counter and **refuses** once it reaches
`max_stream_output_frames_`; that refusal propagates out of the sink and stops
the follow. The counter is decremented as each stream frame flushes. A stream
terminates with `end` (clean) or an `error` frame carrying the
`after_sequence` cursor a client should resume from. Non-live replay
(`replay_only`) is served as a bounded batch on the blocking pool instead.

Liveness comes from the notifier: committed events publish `(run_id, sequence)`
hints that wake the follow; absent a notifier the follow falls back to
`poll_interval_`.

## Bounds and failure classification

Everything is bounded and fails closed:

- `max_frame_bytes_` (8 MiB) — oversized frames rejected as `resource_exhausted`
  before parse.
- `max_stream_output_frames_` (32) — the streaming backpressure gate.
- executor admission saturation → `resource_exhausted`.
- malformed payload → `invalid_argument`; unknown method tag →
  `invalid_argument` + close.
- service failures are mapped to the classified `error` frame with a bounded
  `ErrorDetail`.

## Shutdown

`shutdown()` is idempotent (a single `stopping_` exchange): it posts a
loop-confined stop that `uv_close`s the listener and every connection, then
blocks on a condition variable until the listener is closed, all connections are
gone, and no dispatch job is in flight (`notify_if_drained`). No socket handle
and no in-flight job outlives the call — which is why the engine can destroy the
executors immediately afterward. This ordering is the transport's half of the
engine's "listener created last, destroyed first" lifecycle contract.

## Container bind

The public API has **no address parameter**. `bind_all_interfaces_` is a closed
boolean, set only by `centuriond` inside a container from one environment opt-in
(`CENTURION_CONTAINER_BIND=1`) and by nothing else — no CLI flag or config key
can widen it. Left at its default the socket binds `127.0.0.1`; set, it binds
every interface **within the container's own network namespace** so a Compose
host-published port can reach it. `loopback_only()` reports the *real* bound
address (`getsockname`), not the requested config. See ADR-0004.

## The transport boundary

The transport frames and routes; it does not own application logic. The services
are transport-agnostic — they know nothing about TCP — which is exactly what
lets gRPC become a **sibling adapter** over the same services (ADR-0032,
accepted). gRPC will *not* ride the libuv I/O loop (it brings its own
completion-queue threads); the transport-agnostic dependency core is therefore
`{ writer executor, blocking pool, notifier, services, database connection
factory }`, with the I/O executor being TCP-specific.

A `service_surface` port — an interface the transport dispatches through instead
of naming `console_engine` and the workers concretely — is the natural
extraction point when the second adapter lands. Introducing it *before* a second
consumer would shape it around TCP's assumptions; it is therefore deferred to the
gRPC work and is itself an architecture decision (ADR territory, related to
ADR-0010).

## Invariants

1. **No generated Protobuf header outside `service/`.**
2. **All libuv handles are confined to the I/O loop**; nothing blocks on it.
3. **Mutations serialize on the writer executor; reads run on the blocking pool.**
4. **Each call gets a factory-minted SQLite connection** — neither the engine's
   writer connection nor path-based reopening crosses the production transport.
5. **Auth precedes parse**; the raw token never reaches a service; the principal
   is a one-way derivation.
6. **Every frame, stream depth, and queue is bounded**; overload is a retryable
   `resource_exhausted`, never unbounded buffering.
7. **Shutdown drains every handle and job** before returning.

## Cross-references

- [tech-spec.md](tech-spec.md) — runtime topology (ADR-0002), engine facade,
  client side.
- [workflow-engine.md](workflow-engine.md) — the runtime the services drive.
- [`src/lib/daemon_service/README.md`](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/src/lib/daemon_service/README.md) —
  directory orientation and the module-boundary rationale.
- ADR-0002 — libuv/libcurl runtime topology.
- ADR-0003 — containerized development-stack topology (selects the loopback TCP
  slice).
- ADR-0004 — container-namespace bind.
- ADR-0005 — durable authenticated request ledger.
- ADR-0010 — command-owned application layers.
- ADR-0027 — gRPC as the daemon transport (superseded by ADR-0032).
- ADR-0032 — canonical RPC semantics, artifact streams, and authenticated gRPC
  transports (accepted).
