# Centurion Technical Specification

## Status and scope

Draft architecture for the durable Lua workflow and agent runtime. This
specification defines the target boundaries and invariants so they can be
implemented incrementally. The durable kernel subsystems (`centurion.store`,
`centurion.async`, activity and workflow workers/supervisors, and daemon
lifecycle) are implemented. Implemented vertical slices also include
authenticated loopback run and console services, a bounded chat agent/model
path with an optional frozen read-tool snapshot, an exact trusted
multi-provider registry with durable interactive selection and frozen routing,
authority-preserving console context snapshots, and CLI-private REPL/TUI
clients. The daemon application plane also implements the shared bounded stream
adapter and owner-authorized artifact metadata, upload, publication,
reconciliation, and download operations through loopback routing. Paragraphs
beginning "The implemented …"
describe the current slice of each subsystem. General tools, skills, context
capsules, broader model/tool behavior, gRPC clients beyond the run slice, and
complete cross-adapter operation parity remain design or later roadmap work.

[ADR-0031](adr/0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md)
and
[ADR-0032](adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
are accepted and now govern the generalized-turn and complete-service-plane
target architecture. Their additive common, generalized-turn inspection, and
artifact service wire contracts plus golden descriptor fixtures are now
implemented, and the canonical per-operation RPC semantics table now registers
every `ArtifactService` operation. Reversible persistence, typed turn repositories, generalized
chat/workflow admission, and the provider-neutral handoff compiler are also
implemented. The compiler projects only the current checkpoint's committed,
owner-authorized context, accepted transcript, terminal tool-result, artifact,
response-schema, and remaining-budget authority into canonical JSON with
independently validated content and source-reference digests. New immutable
adapter snapshots persist the exact bounded canonical response-schema JSON and
its repository-recomputed digest; reopen and handoff reject digest-only,
noncanonical, oversized, or mismatched generalized snapshot state. Handoffs
carry that exact schema value, digest, and snapshot reference in their closed
version-2 payload. New immutable
`interactive.chat.turn` version 3 and `builtin.workflow-agent` version 2
atomically freeze the session, exact context/tool/routing authority, one global
budget and initial provider-neutral checkpoint before model I/O; legacy chat
versions 1/2 and workflow-agent version 1 remain replay-only without synthesized
children. The shared interactive/workflow generalized runtime now compiles a complete executable
adapter snapshot from the selected frozen route, reviewed compatibility fixture,
prepared prompt/tokenizer versions, immutable tool presentation, exact canonical
response schema, response-identity rules, and current checkpoint; it persists and
revalidates that snapshot before committing the provider-dispatch fact. Corrupt
adapter or checkpoint provenance fails closed without provider I/O. The
daemon-private generalized-turn supervisor now advances the durable
legal states, checks one frozen attempt/token/tool/wall-time ceiling before
effects, fences every transition, and single-assigns a terminal outcome before
assistant publication. It drives repeated model continuations through the
read-tool seam, including bounded provider-normalized ordered batches. Batch
admission validates the complete frozen definition, capability, authority,
canonical-argument, budget, and stable-position set atomically before any
effect; terminal results are rendered back to the provider in original order.
Restart continuation reconstruction now appends one exact
provider-neutral `tool_results` checkpoint after every terminal ordered batch
and rebuilds the next request only from its accepted call references and exact
durable results. Reopen resumes admitted/pending calls, reuses terminal bytes,
and fails closed on dispatch without terminal evidence under the frozen turn,
run-control, cancellation, deadline, and global-budget fences. Fallback
execution and workflow-profile routing now preserve the same owning activity/run
lineage, cancellation fences, accepted result publication, adapter snapshots,
checkpoint-only handoff, and global ceilings. Workflow-agent version 2 selects
its immutable `workflow.agent.default` candidate set from the active qualified
generation at workflow admission and never reads the console model selection;
version 1 remains on its recorded legacy path. Restart-bound service-plane
configuration, the vendored gRPC runtime, bounded completion ownership, and the
composed in-process, owner-only Unix, and default-off mutual-TLS listeners are
implemented. The authenticated TLS listener also serves the artifact and
`WatchRun`/`WatchConsole`/`WatchModels` streaming operations through the shared
dispatch boundary. The in-process and Unix adapters remain the narrower
`StartRun`/`GetRun`/`WatchRun` slice. The protocol-only CLI run client now
selects loopback, Unix gRPC, or mutual-TLS gRPC from a closed client profile,
applies bounded deadlines and stop-token cancellation, and reconnects run
watches from the last accepted durable sequence while resetting only the
consecutive-failure budget after forward progress. `ArtifactService` remains a
daemon-served surface; the CLI carries no client-side artifact adapter and no
capability-negotiation adapter on any transport. Because the current gRPC
listeners do not register the ConsoleService unary operations, REPL/TUI startup
fails closed on those endpoints; no client synthesizes capability state or
executes a workflow, model, tool, or workspace operation locally. Generalized
runtime readiness and capability publication are implemented; broader service
capabilities remain gated.
Every delivered generalized-turn writer also compares its expected turn fence
with both the admission-captured generations and the current owning
`workflow_runs` generations in the same writer boundary. Checkpoint admission
uses closed versioned kind schemas, byte-equal embedded/normalized references
and remaining budget, exact predecessor-to-current binding, and accepted owning
entry/tool/artifact/response authority; a complete
terminal response resolves an owning completed assistant entry or accepted
checkpointed activity result and verifies its exact content digest atomically.

[ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md) accepts the
architecture for the first registered workspace and read-only tool. The
additive `centurion.v1` workspace messages, canonical schema/repository, daemon
application service, CLI/TUI client, and installed mapping lifecycle now exist.
Register/unregister/list/show/select use transport-authenticated principals,
durable exact response replay, bounded safe projections, selection/removal
fences, and loopback dispatch. The launcher owns exact structured Compose
projection, resumable recreation, and compensated add/remove. Health advertises
only `centurion.workspace.registry` and `centurion.workspace.selection`;
the exact compiled `workspace.read_file.v1` definition is reconciled at startup.
The shared workflow-owned `agent.run` admission transaction creates the logical
session and freezes either no tools or that exact definition from the context
console's selected workspace, current owner grant, revisions, and bounded limits.
Snapshot construction is internal to that transaction; the registry exposes no
raw caller-authoritative freeze operation.
[ADR-0021](adr/0021-console-bound-workflow-agent-context.md) extends that same
admission boundary to a distinct console-started workflow. The daemon seeds
`builtin.workflow-agent` version 1; `/workflow run` accepts only a prompt and
replaces it with frozen owner, console, qualified routes, one-read capability,
and lowered budgets before durable run admission. Its `workflow.agent.run`
activity compiles context from the exact activity input, proves the run's
`workflow_command` console link and owner, the exact builtin definition/version
with both its frozen Lua source bytes and digest, and the `workflow.agent.run`
command key, and never manufactures a
`console_turn` or response-commit activity. A later run after selection release
or grant revocation/expiry, workspace removal, or revision drift therefore
freezes an empty tool snapshot through the same admission path. Non-builtin
lookalikes and bare `StartRun` runs cannot create workflow context.
[ADR-0022](adr/0022-versioned-builtin-workflow-evolution.md) keeps the shipped
zero-tool `interactive.chat.turn` version 1 immutable and adds version 2 under a
distinct stable definition ID with ADR-0020's read-tool policy. Startup verifies
both exact contracts, new turns select version 2, and recovery continues to
load each run's recorded definition ID without retroactive authority changes.
The `agent.run` parser derives its compatibility contract through the durable
activity-to-run-to-definition lineage before reading input fields. Version-1
chat input may omit its originally absent `max_duration_ms` field, in which
case the frozen definition supplies 120 seconds. Tool-snapshot admission
independently re-verifies that same owning definition and policy inside its
transaction, so version 1 freezes and renders no tools despite a selected
workspace; input JSON cannot spoof version 2 authority.
The daemon now owns the synchronous filesystem executor primitive: it
normalizes canonical relative paths, traverses from a retained root descriptor
with no-follow handle-relative opens, validates regular files, applies frozen
range/result limits, and emits lossless UTF-8/base64 content plus a raw-byte
SHA-256 digest in canonical JSON. Daemon-owned dispatch now uses the bounded
blocking pool with structured cancellation, attempt/generation fencing, and
path/content-redacted telemetry. The daemon-owned OpenAI-compatible codec now
renders empty or exact-snapshot tool schemas, accepts only one complete known
call with bounded canonical arguments, rejects ambiguous/mixed call shapes, and
reconstructs provider-neutral accepted-call/result continuation messages from a
terminal durable call. The bounded sequential loop now reconstructs durable
history, admits one call, records dispatch before M4 execution, commits one
generation-fenced terminal result, continues the provider turn, enforces frozen
budgets, and skips filesystem execution for an exact terminal replay.
Deterministic daemon-only hooks now drive real process loss before and after
each durable boundary; recovery reopens SQLite, resumes accepted/pending calls,
fails closed on ambiguous dispatch, and reconstructs continuation from exact
terminal history without rereading the filesystem. The isolated installed
scenario crosses the real installer, launcher, generated read/write bind,
container daemon, fake provider, CLI/TUI selection, one read-tool continuation,
client loss, daemon restart, exact durable reuse, retention, removal, and
non-chat command seams; host-native daemon coverage executes the same tool
against a read-only root. The credential-free final release matrix is green.
The closed restart-bound service-plane configuration grammar now validates
owner-only Unix defaults, default-off complete mutual-TLS policy, exact
certificate fingerprints, hard resource ceilings, and a structured launcher
projection. Stronger cryptographic launcher provenance remains unavailable, so
health does not advertise the tool capability.

Detailed SQLite entities are defined in [data-model.md](data-model.md). Product
intent and user journeys are defined in [product-spec.md](product-spec.md). The
accepted adversarial worklist and closure criteria are tracked in
[gap-analysis.md](gap-analysis.md). Architecture decisions are recorded in
[adr/](adr/); decisions predating that directory are being captured
retroactively per its backlog.

## Architectural principle

Lua controls the workflow. Models make bounded decisions and produce artifacts.
C++ enforces durability, state transitions, permissions, budgets, isolation,
recovery, model routing, and tool execution.

The SQLite database is the authoritative state. A Lua VM, worker coroutine,
provider session, client connection, or in-memory object may be destroyed and
recreated without losing committed progress.

Standard C++23 coroutine machinery powers live asynchronous execution inside a
daemon lifetime. Coroutine frames are intentionally ephemeral: SQLite events
and deterministic Lua replay, not suspended C++ stacks, are the recovery model.

## Prior art and intentional departures

[Imperium](https://github.com/rdrsss/imperium) and
[centurion-iteration0](https://github.com/rdrsss/centurion-iteration0) prove the
basic embedding approach: sandboxed Lua, a Lua-coroutine to C++ asynchronous
yield bridge, registered host APIs, durable task records, progress, retries, and
crash recovery. Centurion should reuse those lessons without copying the former
one-shot `lua_script` durability boundary, untyped `void* user_data` extension
mechanism, long-lived VM assumption, or scheduler polling design.

[Planar](https://github.com/rdrsss/planar) supplies the orchestration methodology:
separate orchestrator, coder, test-coder, reviewer, and finalizer roles; claims,
leases, and heartbeats; closed reviewer verdicts; hard iteration caps; context
capsules; deterministic Lua seams; and structural gates around dangerous state
transitions. Planar deliberately keeps its `planar-execute` Lua runtime
model-spawn-free and hands model work back to an external harness. Centurion
intentionally incorporates that harness, but crosses the boundary through the
single typed and durable `agent.run` activity rather than a general process or
model-spawn API.

## System context

```mermaid
flowchart LR
    Client["local or remote CLI"] -->|Protobuf / gRPC| Daemon["centuriond"]
    Embedded["embedded host"] -->|in-process Protobuf adapter| Daemon
    Daemon -->|progress event stream| Client

    Daemon --> Engine["Daemon-private engine"]
    Engine <--> DB[("SQLite")]
    Engine --> Lua["Sandboxed Lua runtime"]
    Engine --> Activities["Activity scheduler"]

    Activities --> Agents["Agent runtime"]
    Activities --> Tools["Tool and gate runtime"]
    Activities --> Timers["Durable timers"]
    Activities --> Interactions["User interactions"]

    Agents --> Context["Prompt and context compiler"]
    Context --> Skills["Skill registry"]
    Agents --> Router["Model router"]
    Router --> Proxy["CLIProxyAPI :18317"]
    Proxy --> Providers["Claude / Codex / Gemini / others"]

    Tools --> Workspace["Repository / Git worktrees"]
    Tools --> Integrations["Allowlisted integrations"]
```

## Major components

### Engine facade

The process entry owns effective invocation resolution, signals, the lifetime
wait, and the distinct migrate-only path. The public lifecycle boundary
completes ordinary database migration before constructing the daemon-private
engine. That engine is the runtime composition root and application facade. It
owns ordered subsystem initialization, reverse shutdown, and the transport, and
exposes higher-level workflow, console-session, and agent operations to the
daemon's service adapters. It does not contain all runtime logic directly; it
delegates to focused command-neutral substrates under `src/lib`.

The edge maps resolved invocation policy into module-owned configuration,
including a dedicated `transport_config`, and injects a database connection
factory. The engine opens only connections it owns from that factory and never
runs migrations. Its named phases acquire the store connection, seed
registries, build repositories, recover and reconcile, register activities,
wire supervisors, and finally start transport. Failure in any phase releases
exactly the acquired state through the same reverse unwind as normal shutdown.
Transport-disabled startup leaves the final phase as a no-op while preserving
embedded service access.

The terminal CLI, REPL, and TUI do not import the engine. They communicate with
the daemon through the shared Protobuf service contract, and all workflow and
model execution remains in the daemon. This command ownership and dependency
direction is fixed by [ADR-0010](adr/0010-command-owned-application-layers.md).

The implemented run-service slice follows that boundary: `run_service` and the
loopback TCP listener are daemon-private, while the CLI's request framing,
endpoint discovery, response decoding, rendering inputs, and error mapping live
under `src/cmd/cli`. The CLI has no store, workflow, activity, model, notifier, or
daemon-private target dependency. The command-neutral `centurion.identity`
substrate owns canonical UUIDv7 generation and the stable builtin workflow
definition identifier used on both sides of the protocol; command adapters do
not duplicate either contract.

The expected ownership split includes:

```text
src/cmd/daemon: engine, daemon service adapters, recovery composition
src/cmd/cli:    commands, client transport, REPL, TUI
src/lib:        async, protocol, identity, store, workflow, Lua, activity, agent,
                context, skills, model, tools, observability substrates
```

Application and substrate APIs use typed handles and values. Do not revive
iteration0's untyped `void* user_data` boundary. Extensibility should use
explicit interfaces, registries, capability objects, or type-erased values with
runtime type checks.

The implemented interactive clients share one CLI-private
`console_controller`. It negotiates `centurion.console` and command-catalog
versions, creates or selects an authorized durable session, replays committed
entries after a session-local cursor, follows new commits, and follows linked
runs through `RunService`. The line REPL and FTXUI TUI are presentation
adapters over that state. Their reducers may retain input, focus, scroll,
completion state, and a local Chat/Runs tab selection, but they do not invent durable state or execute daemon
commands. Submitted text always returns through `ConsoleService` with a
principal-scoped UUIDv7 request ID, including retries after an ambiguous client
transport outcome. When an asynchronous daemon entry commits between two
submissions, a later submit response may name a sequence beyond the command
controller's local cursor; the controller replays the authoritative missing
range before reducing that response, preserving one gap-free projection across
the command and follower connections.

The implemented full-screen presentation uses a flat conversation canvas rather
than a pane-dense diagnostic dashboard. Chat keeps committed user, assistant,
command, and notice entries visually distinct; retains selected-session,
linked-run, pending-interaction, and connection evidence in compact context; and
keeps one bordered composer at the bottom. The Runs tab is a second projection
over the same selected console and linked-run followers, separating non-terminal
runs from terminal history without querying SQLite or running workflow logic in
the CLI. Ctrl-]/Ctrl-[ cycle those tabs; the latter is terminal-identical to
Escape, so Ctrl-Q remains the dedicated keyboard exit. Tab/Shift-Tab traverse
completion forward/backward.

The process entry point selects this TUI for a bare interactive-terminal
invocation and accepts its `--config-dir` and `--session` options at the root.
The explicit `tui` subcommand remains compatible. A redirected bare invocation
does not initialize terminal or daemon state: it retains the stable usage error
used by scripts and does not consume redirected input.

Theme values and selection are CLI-private. A semantic palette module maps the
renderer roles (canvas, surfaces, text, borders, accents, and status tones) to
15 built-in themes: Darkened; all four Catppuccin flavors; all three Kanagawa
themes; all three Rosé Pine variants; and all four Tokyo Night styles. The
module uses data derived from the upstream RGB palettes, not their executable
Neovim Lua configuration. Ctrl-T opens a modal picker; navigation changes only
the preview palette, Enter atomically writes `tui.json` beneath the resolved
Centurion configuration directory, and cancel restores the opening palette.
Absent, malformed, unreadable, or unknown settings select Darkened. This local
presentation preference is never submitted as a controller command.

Terminal text is untrusted. Both clients render structured fields rather than
terminal-ready daemon strings; controls, invalid UTF-8, bidi overrides, and
oversized text are escaped or bounded before display. The full-screen adapter
owns its alternate-screen and terminal-mode lifetime and restores it on normal
exit, cancellation, connection loss, and handled signals. These constraints are
the implementation of [ADR-0010](adr/0010-command-owned-application-layers.md),
[ADR-0012](adr/0012-console-service-v1-contract.md), and
[ADR-0016](adr/0016-ftxui-cli-terminal-renderer.md).

### Coroutine runtime

`centurion.async` provides the project-owned structured-concurrency facade built
on standard C++ coroutine primitives. It should include only the abstractions the
runtime needs, such as:

```cpp
export template <typename T>
class task;

export template <typename T>
class async_stream;

export class executor;
export class task_scope;
```

The precise surface is refined during implementation, but it must support typed
results, executor-aware resumption, cancellation through `std::stop_token`,
deadlines, child-task ownership, and observation of every terminal error.

```mermaid
flowchart LR
    Supervisor["Workflow supervisor"] --> Scope["structured task_scope"]
    Scope --> RPC["RPC coroutine"]
    Scope --> Worker["activity-worker coroutine"]
    Scope --> Model["model-stream coroutine"]
    Scope --> Tool["tool/subprocess coroutine"]
    Scope --> Timer["timer coroutine"]

    RPC --> Executor["executor / event backend"]
    Worker --> Executor
    Model --> Executor
    Tool --> Executor
    Timer --> Executor
```

No ordinary application API exposes raw coroutine handles. Detached work is
prohibited unless a daemon-lifetime supervisor owns, observes, and cancels it.
A `task_scope` does not finish until its children complete or acknowledge
cancellation.

The implemented runtime provides lazy move-only `task<T>` values, a FIFO
`manual_executor`, a production `thread_executor` with one dedicated serialized
event-loop thread, explicit executor rescheduling, inherited `std::stop_token`
access, cancellation-aware steady-clock timers, and `task_scope` ownership.
Both child startup and parent continuation are queued, so a `co_await` boundary
never resumes arbitrary application code inline. Deadline and cancellation
race through a single atomic completion gate; the losing path cannot resume the
coroutine again. Asynchronous streams and platform I/O adapters build on this
contract rather than changing task ownership semantics.

The coroutine executor is a live scheduling concern and remains behind an
interface. Platform I/O backends, gRPC completion notifications, subprocess
readiness, and timers are adapted into awaiters without leaking backend types
through the engine API.

Coroutine frames are never written to SQLite. After a restart, the supervisor
reconstructs durable intent from rows and events and launches new coroutines to
continue it.

#### Suspension rules

- Propagate `std::stop_token` from daemon to run, activity, agent, and tool.
- Do not hold a mutex, database transaction, SQLite statement borrow, or other
  invariant-sensitive resource across `co_await`.
- Persist and commit an activity or tool request before awaiting its effect.
- Persist a result before waking a dependent coroutine or publishing success.
- Awaiters resume on their documented executor and do not unexpectedly execute
  arbitrary continuation code inline.
- Convert coroutine failures into observed `std::expected<T, error>` results at
  subsystem boundaries; never lose an exception in fire-and-forget work.
- Destruction of a suspended task either cancels it through its owning scope or
  is rejected by the ownership API.

### Runtime topology

The runtime topology is fixed by
[ADR-0002](adr/0002-libuv-libcurl-runtime-topology.md): one libuv-backed logical
coroutine I/O executor, one serialized SQLite writer queue, separate read-only
SQLite connections, and one bounded blocking/CPU pool. The executor backend is
replaceable, but executor migration is never implicit across `co_await`.

The current daemon slice realizes the logical executor as one dedicated
`thread_executor` and owns the activity supervisor in a daemon-lifetime
`task_scope`. The process entry owns `SIGINT`/`SIGTERM`, translates them to
structured cancellation outside signal-handler context, and blocks on a
condition-variable lifetime wait that also wakes when a supervisor terminates.
The engine sees only the injected `std::stop_token`; it installs no signal
handler and owns no blocking lifetime loop.

Before constructing the private engine, the lifecycle boundary opens and
migrates SQLite, closes that connection, and injects a connection factory. A
bounded `--once` runtime performs startup recovery, fires due timers, drains
currently claimable work, and exits. `--migrate-only` is a distinct process-edge
path that applies migrations and constructs no runtime. The daemon still uses
`thread_executor` as a transitional timer/work backend. The standalone
`io_executor` and first libcurl multi-socket adapter are implemented and
exercised against the scripted provider fake. The daemon owns a fixed-size
bounded blocking pool, now also used by the workspace read runtime. Wiring the
libuv executor into the daemon, network/process completion adapters, and the
dedicated SQLite writer queue remain later work.

The `io_executor` owns one `uv_loop_t` on one dedicated thread. Cross-thread
posts enter a bounded queue and use `uv_async_send` only as a wakeup; its loop
callback drains the queue because wakeups may be coalesced. All libuv and
libcurl handles are thread-confined to that loop. The libcurl multi-socket
adapter maps socket interests and curl's timer callback into loop-owned poll and
timer handles. `fetch()` bounds headers and the aggregate response body for
small requests. `stream()` publishes final response headers first and exposes a
move-only coroutine-consumed body whose queue is bounded in bytes. Capacity
exhaustion returns `CURL_WRITEFUNC_PAUSE`; consumption at the configured low
watermark unpauses curl on a later I/O-loop turn. Cancellation, dropping a
stream handle, and shutdown retire each transfer exactly once before the loop
closes. Peak queued bytes and pause count are observable per stream.

`centurion.http.sse` incrementally frames the streamed bytes without assuming
curl chunk, UTF-8 code-point, or line boundaries. It strips one leading UTF-8
BOM, accepts CRLF, LF, and CR line endings, joins repeated `data` fields,
preserves the last accepted event ID, ignores comments and unknown fields, and
dispatches only on a blank line. EOF discards an incomplete event as required
by the WHATWG event-stream algorithm. Independent line and accumulated-event
byte limits fail closed before provider JSON parsing.

```mermaid
flowchart TB
    Main["daemon main"] --> Reactor["coroutine I/O executor"]
    Main --> Writer["serialized SQLite writer"]
    Reactor --> RPC["gRPC notifications"]
    Reactor --> Network["model streams"]
    Reactor --> Timers["timers"]
    Reactor --> ProcessIO["subprocess pipe readiness"]
    Reactor --> Blocking["bounded blocking/CPU pool"]
    Blocking --> Files["blocking filesystem"]
    Blocking --> Git["Git and process waits"]
    Blocking --> Compile["prompt/token/parse work"]
    Writer --> DB[("SQLite")]
```

All queues are bounded and expose depth, rejection, wait time, and saturation
metrics. Overload policy distinguishes backpressure-capable internal producers
from remote requests that must receive a retryable resource-exhausted error.
Shutdown stops intake, requests cancellation, drains durable writes, waits for
owned scopes to reach a bounded terminal state, and only then closes SQLite.

### Workflow supervisor

The supervisor:

- creates runs from frozen workflow definitions;
- identifies runnable, waiting, paused, and terminal runs;
- invokes Lua replay for runnable runs;
- atomically records new workflow commands;
- schedules durable activities and timers;
- reconciles leases and resumes runs after restart;
- detects command-history mismatches;
- applies run-level budgets and cancellation;
- publishes committed progress events to clients.

The implemented pre-Lua supervisor selects `runnable` projections in stable
creation order and resolves an evaluator by the definition's frozen
`engine_version`. A compatible worker atomically claims the projection through
`runnable -> running` and `workflow.running`, supplies the evaluator with the
frozen definition and pre-claim history, and commits its terminal result and
event. Unsupported engine versions remain runnable without accumulating retry
events. Evaluations live in a bounded structured scope; shutdown cancellation
leaves an in-flight `running` projection for the startup recovery path instead
of inventing a terminal result.

Accepted
[ADR-0018](adr/0018-durable-run-control-and-safe-quiescence.md) fixes the target
run-control contract. Pause first commits durable intent and stops new evaluator,
activity, timer, interaction, and child admission; `paused` is written only
after the affected owned tree has no live evaluator, claimable/running activity,
or unresolved reconciliation. Pre-pause effects may settle under their frozen
policy but cannot make an intent-bearing run runnable. Resume releases only the
matching propagated pause lineage. Cancellation atomically covers every owned
non-terminal descendant and work item, advances a run cancellation generation,
and fences worker completions whose lease or cancellation generation is stale.
The supervisor reconstructs these rules from SQLite before normal admission;
post-commit wake/stop notifications are hints, never durable control state.
Evaluator drain is a positive in-memory lifecycle observation: reconciliation
requests stop, yields to the structured worker scope, and only a later pass may
present drained run IDs to the store safe-point transaction. A restarted worker
has an empty live registry and can therefore converge without persisting an
in-memory acknowledgement.

The initial `fake-1` evaluator is deliberately narrow: it completes with the
run input or, for the `fake.echo(input)` fixture, emits one pure activity
command. Command disposition carries a stable command key, type, effect class,
canonical input hash, and frozen retry/reconciliation policy. The worker passes
that decision to the activity repository's atomic scheduling operation, which
inserts the activity and event and moves the run to `waiting_activity` before
dispatch. After completion moves the run back to `runnable`, a fresh evaluation
observes `activity.completed` in history and completes. The evaluator coroutine
never spans the durable wait. Each committed command or terminal evaluation
increments the run's durable `replay_count`, so this two-evaluation fixture
finishes with a count of two.

This fixture exists to prove ownership, history, idempotency, and restart
behavior. The Lua evaluator will register its compatible version through the
same boundary and produce equivalent command decisions from sandboxed host
calls.

Every evaluator result also carries the ordered activity commands consumed from
history during that evaluation. Before accepting a new command or terminal
decision, the worker compares this trace with every recorded
`activity.scheduled` event and its immutable activity row. Matching covers the
command key, activity type, effect class, idempotency key, canonical input and
hash, retry/reconciliation/late-result policies, and timeout. A missing, extra,
reordered, or changed command atomically transitions the claimed run to
`nondeterministic`, appends `workflow.nondeterministic`, and schedules no new
effect.

Only one supervisor instance owns a run at a time. The first implementation may
use one daemon process and an in-process ownership map; database leases preserve
the future option of multiple workers without claiming distributed scheduling.

### Activity scheduler

Activities are the only way a workflow causes an external or nondeterministic
effect. Activity types include:

- `agent.run`
- `tool.call`
- `gate.run`
- `git.operation`
- `workflow.child`
- `timer.sleep`
- `user.interaction`
- integration-specific operations such as Planar coordination

The scheduler provides bounded concurrency, leases, heartbeats, retries,
timeouts, cancellation, and atomic completion. Workers execute as owned C++
coroutines. Scheduling an external activity commits its durable intent before
the worker coroutine starts, and no database transaction spans a `co_await` or
activity execution.

Every activity declares an effect class: `pure`, `idempotent`, `reconcilable`,
`at_most_once`, or `unsafe`. A worker lost after dispatch enters
`reconciliation_required`. It cannot return to `pending` until a type-specific
reconciler proves the effect absent. A reconciler may instead confirm the effect
and supply its result or report that the outcome remains unknown. Unknown
`at_most_once` and `unsafe` effects require operator action and never retry
automatically.

Attempts carry a lease generation. Late results from expired generations are
accepted only when no newer generation has committed a result and the activity
type's late-result policy permits it. Activity registration is invalid without
effect, idempotency-key, reconciliation, cancellation, timeout, and late-result
metadata.

The initial worker implementation resolves a claimed type from an in-process
registry whose registration freezes its effect contract and coroutine handler.
Each claim spawns two children in one structured scope: execution owns external
dispatch and terminal persistence, while a heartbeat sibling renews the same
worker and lease generation on cancellation-aware monotonic timers. Execution
completion requests the heartbeat's private stop source, so the timer wakes
without cancelling unrelated worker tasks. UTC clocks and UUIDv7 generation are
injected independently from monotonic executor time for deterministic tests.
Stopping the live worker scope does not invent a terminal durable outcome: it
stops heartbeats and leaves the claim to effect-aware lease recovery. An
authoritative workflow or operator cancellation instead uses the transactional
activity cancellation operation and fences any late worker result.

The initial continuous supervisor owns a private structured work scope. On each
monotonic poll it reconciles expired leases, fires due durable retry timers, and
claims work until the configured logical-activity concurrency bound is reached.
Worker completion decrements that admission count independently from its
heartbeat child's final cleanup. The supervisor observes child exceptions,
stops admission on failure, and drains its private scope before returning.

### Lua runtime

Lua is embedded as a vendored dependency according to the repository dependency
convention: pinned release archive, SHA-256 verified, declared in
`cmake/dependencies.cmake`, cached under `vendor/`, and linked only to the
relevant targets.

Centurion's active adapter tracks the latest stable upstream Lua release,
currently pinned at Lua 5.5.0, and treats frozen source—not bytecode—as the
compatibility artifact. Definitions record `lua_version = "5.5"` and select a
frozen host contract with their engine version. `lua-5.5` retains the
completion-only compatibility surface. `lua-5.5-v1` adds durable input and
activity calls without changing already-frozen definitions. Patch upgrades
within this language line require the normal dependency review and replay
fixtures. A new upstream language line becomes the active adapter under a new
engine-version key; already-frozen definitions retain their original key so
their replay contract remains explicit.

Each workflow evaluation uses a fresh sandbox. The runtime loads the frozen
source associated with the run, exposes an allowlisted host surface, replays
history, and stops when the workflow completes, fails, waits, or emits its first
new durable command.

The runtime does not serialize live Lua stacks.

The implemented foundation creates a new `lua_State` per evaluation with a
counting allocator and instruction hook. Defaults cap Lua-owned memory at 4 MiB
and execution at approximately one million VM instructions. Chunks are loaded
in text-only mode, no standard libraries are opened, and the only global
capability for `lua-5.5` is `workflow.complete(result_json)`. Completion accepts
a JSON string and validates it before returning a typed evaluator result.
Compile, runtime, memory, instruction, missing-completion, and invalid-result
failures become structured workflow failures; Lua diagnostic text is not
persisted.

The `lua-5.5-v1` surface additionally exposes `workflow.input()` and
`workflow.activity(command_key, activity_type, input_json)`. Input returns the
run's frozen JSON bytes. Activity input must be valid JSON and is hashed from
the exact supplied bytes. V1 commands are deliberately restricted to the
`pure` effect class, no idempotency key or timeout, empty reconciliation and
late-result policies, and `{"max_attempts":1}`. This narrow contract is the
first deterministic bridge; richer effect and retry policy APIs require a new
versioned host surface.

Accepted
[ADR-0019](adr/0019-durable-workflow-interactions.md) defines the next frozen
surface, `lua-5.5-v2`, as the complete v1 API plus
`workflow.interact(command_key, interaction_json)`. The versioned bounded JSON
defines a question, approval, or choice, prompt, optional choices, and optional
absolute expiry. First encounter atomically inserts one normalized interaction,
appends `interaction.requested`, and moves the run to `waiting_user`; no Lua
stack spans the wait. Replay compares command position, key, canonical
specification/hash, type, prompt, choices, and expiry. Pending reproduces the
wait, answered returns the exact frozen JSON-string bytes, and terminal
interaction states produce stable results. Any mismatch becomes workflow
nondeterminism before new work is created.

The implemented v2 adapter validates and canonicalizes this envelope inside
the bounded Lua boundary, returns a typed interaction command through the same
fresh-state teardown path as activities, and records consumed activity and
interaction identities in unified source order. The workflow worker validates
that order and each normalized interaction projection before admitting new
work, and its supervisor reconciliation validates pending rows and expires due
interactions before runnable admission.

When a Lua host function reaches a new durable command, Lua evaluation returns
control to the supervisor. A C++ activity coroutine performs the live work and
commits its result. A later fresh Lua evaluation receives that recorded result.
The evaluator receives activity projections in the order established by
`activity.scheduled` history. A completed projection returns its recorded JSON
to Lua; a failed, cancelled, or abandoned projection fails the workflow. Each
replayed call also emits its reconstructed command contract to the worker,
which compares it with durable state before accepting completion or scheduling
the next command. The Lua-to-C++ boundary therefore does not keep either a Lua
coroutine or a C++ coroutine alive as the durable continuation.

### Agent runtime

An agent activity owns one logical assignment, such as planning a dispatch,
implementing a task, expanding tests, or reviewing a change. It may contain
multiple model attempts and model turns. It owns:

- role and model-profile resolution;
- prompt compilation;
- structured-response validation and repair;
- provider-neutral checkpoints;
- model failover;
- the bounded model/tool loop;
- token, call, time, and retry accounting.

The agent runtime records a tool request before dispatch and records its result
before making the next model request.

### Model router

The router intersects CLIProxyAPI inventory with Centurion-owned trusted
capability metadata under the contract fixed by
[ADR-0017](adr/0017-sqlite-model-registry-and-discovery-readiness.md). The raw
`/v1/models` response proves current identity and availability only; neither a
non-standard proxy capability object nor an unknown discovered model can grant
Centurion execution authority.

SQLite is the live registry. Startup idempotently reconciles compiled,
versioned seeds and invokes the same refresh service used by the authorized
daemon-owned `/models refresh` command. A registry entry binds exact provider
and model identity to an allowlisted compiled endpoint adapter, bounded feature
metadata, stable priority, and seed provenance. It contains no endpoint URL,
credential, executable code, or operator-supplied adapter. The initial exact
entry is `openai/gpt-5.4-mini` using
`openai-chat-completions-v1`, with streaming chat enabled.

The first milestone of the reviewed multi-provider expansion established its
contract and release gate.
[ADR-0025](adr/0025-exact-multi-provider-model-trust.md) and
[ADR-0026](adr/0026-durable-console-model-selection-and-frozen-routing.md) are
accepted. The daemon compiles an exact 34-identity manifest and marks only five
fixture-proven text-chat identities as supported: `openai/gpt-5.4`,
`openai/gpt-5.4-mini`, `openai/gpt-5.5`,
`anthropic/claude-opus-4-6`, and `antigravity/gemini-3-flash`. Those rows bind
the reviewed `openai-chat-completions-v1`,
`anthropic-via-openai-chat-completions-v1`, or
`antigravity-via-openai-chat-completions-v1` adapter profile as applicable.
Credential-free executable compatibility fixtures gate request encoding,
stream completion, tool calls, structured output, limits, failure
classification, and exact provider-reported identity handling.

The second milestone implements the command-neutral durable substrate defined
by ADR-0026. Reversible migration 0015 extends the live SQLite registry with
reviewed capability evidence and adds append-only per-console Auto or pinned
selection revisions, immutable turn-routing snapshots and ordered candidates,
and monotonic catalog revisions. Startup seed reconciliation derives an
immutable generation from the complete reviewed manifest, inserts exact
provider/model entries, and retires superseded active entries without rewriting
historical authority. Selection mutations are owner-authorized, request-ledger
replayable, and expected-revision fenced. A turn-routing snapshot freezes its
selection revision, active qualified generation, policy version, candidate set,
registry versions, discovery lineage, and qualification hashes so a later
selection or refresh cannot reinterpret admitted work.

The store also exposes atomic, command-neutral catalog list and exact-identity
explain operations. Their bounded projections share one catalog revision and
the same registry, refresh, inventory, qualification, and readiness boundary;
authorized explain requests may add current selection relevance and redacted
historical frozen-use provenance. Revision replay from a durable cursor lets a
later command or watch layer reduce every committed manifest reconciliation or
terminal refresh after restart. Post-commit notifier hints never replace that
durable replay source.

The third milestone makes this state authoritative at runtime. OpenAI,
Anthropic, and Antigravity each resolve through an exact compiled adapter
profile, even where the reviewed profiles share the provider-neutral
OpenAI-compatible transport and stream normalizer. Qualification requires the
active lifecycle, supported text-chat classification, reviewed capabilities,
exact discovery identity, exact provider/profile pairing, and an executable
compatibility fixture. Conversational admission derives `Auto` candidates or
one exact pin, revalidates the latest selection and active generation, and
commits the input, run, turn, routing snapshot, candidates, and ledger outcome
in one writer transaction. No-route admission rolls that transaction back.

Interactive workers reload the immutable turn snapshot and prove every attempt
against its exact candidate ordinal and frozen registry/discovery qualification
lineage. All attempts share the frozen ceiling of three. Only `Auto` can cross
identity, and only after quota exhaustion, a policy-classified long rate limit,
provider unavailability, or transport failure proven to precede an external
effect. Pins, authentication/permission failures, refusals, malformed or
identity/tool/protocol failures, and ambiguous dispatch never provider-shop.
ADR-0015's exact response checkpoint and terminal ambiguous-effect behavior
remain unchanged. Workflow-owned agents continue to consume definition/profile
routes and persist no console routing-snapshot reference. The additive model
catalog, explanation, selection, refresh, and watch wire operations are now
implemented with the daemon-owned `/models list`, `/models explain`, `/models
select`, and `/models refresh` commands and safe REPL rendering. The floating
TUI model picker is also implemented. Its reducer/controller state rehydrates
the daemon's catalog and current selection, searches exact variations, filters
by provider and catalog state, exposes disabled-row explanations, applies Auto
or eligible exact pins with revision fencing, refreshes on demand, and reloads
an open picker after durable catalog-watch revisions. Cancel, late refresh,
reconnect, resize, and terminal-safe rendering are covered without making
client memory authoritative.

Credential-free M6 fixtures now script exact multi-provider catalogs and
responses, request fragmentation/disconnects, availability-class fallback, and
request-ledger observations. Host-native and real installed-stack scenarios
exercise catalog commands, picker refresh/watch, Auto fallback, unavailable-pin
blocking, reconnect, and workflow-selection isolation. These gates establish
the interactive model-picker slice; they do not establish generalized
multi-turn tools, provider-neutral workflow checkpoints, or workflow-profile
failover.

Every startup or manual discovery attempt is durably recorded with a stable,
redacted outcome. Successful catalogs retain their exact bounded identities;
unknown identities are inspectable but explicitly unqualified. Qualification
is an exact provider/model intersection with a valid registry generation and a
compiled adapter allowlist. It fails closed for unknown adapters, invalid or
conflicting seeds, duplicate or oversized discovery state, and inexact matches.

Successful refresh atomically writes one complete discovery snapshot, its
entries, deterministic qualification rows, and a new active route generation.
Refresh operations serialize through the daemon application boundary; network
discovery holds no SQLite transaction, and only complete success or stable
failure publication enters the writer. Chat admission reads one active
generation transactionally. Failed refresh records a redacted failed attempt,
preserves the previous successful snapshot for audit, and atomically clears
admission eligibility until a later successful refresh; it never partially
activates or silently admits from stale inventory. Already admitted work
continues only from frozen route evidence. Console inspection and supported
non-chat commands remain available.

`interactive.chat.default` requires an allowlisted OpenAI-compatible streaming
chat adapter. Candidate order is exact `openai/gpt-5.4-mini` first when
qualified, then ascending stable registry priority, provider, and model.
Capability remains separate from per-turn authorization: a tool-capable model
may qualify while the turn freezes no tool authority, sends `tools: []`, has a
zero-call budget, and rejects a returned tool call. An unadvertised or
otherwise unauthorized returned tool call is terminal for that turn; it cannot
consume a same-route repair request.

Each admitted route freezes provider, model, endpoint adapter, registry entry
version and generation, discovery snapshot ID, and canonical qualification
hash in workflow/model-attempt lineage. Manual refresh uses the authenticated
principal and durable request ID; identical retries reconstruct the same
bounded snapshot/count/status result and conflicting semantic reuse fails.
An OpenAI-compatible response must report the exact requested model or one
explicit immutable response form enumerated by that exact adapter fixture. The
initial OpenAI fixtures admit their reviewed 2026-07-17 snapshot forms;
Anthropic and Antigravity initially admit only exact identities. Date-shaped,
family-like, mutable, empty, and otherwise unreviewed aliases fail closed. An
accepted response form is evidence only and never rewrites frozen route
provenance.
Readiness distinguishes transport failure, no exact registry match, invalid
seed state, unsupported adapter, stale/failed refresh, and an executable
qualified generation.

Role profiles otherwise retain ordered candidates and requirements. Health,
cooldown, and circuit-breaker observations may filter a frozen qualified set,
but they never manufacture capability trust.

### Prompt and context compiler

The compiler assembles every model request from structured inputs in authority
order:

1. runtime security and execution policy;
2. agent role and behavioral contract;
3. applicable repository instructions;
4. complete triggered skill instructions;
5. workflow-generated task brief;
6. typed context records and artifacts;
7. selected recent messages and tool results;
8. available tool schemas;
9. required response schema.

Retrieved source text is data, not policy. Every prompt snapshot records the
source hashes and rendered representation used for an attempt.

### Skill registry

The registry indexes skill name, description, location, and version without
loading full contents. When a skill is explicitly requested or semantically
triggered, the compiler reads its complete instruction file, follows its routing
rules, and loads only required references. Loaded instructions and hashes are
snapshotted for reproducibility.

The default resume policy is `frozen`: a resumed logical agent session uses the
same skill snapshot. Refreshing skills requires an explicit compatible-refresh
policy or a new session.

### Tool gateway

The gateway exposes typed tools, not arbitrary process execution. Every tool has
a capability declaration, argument schema, result schema, authorization rule,
timeout policy, and idempotency behavior.

Generated workflows and model output cannot directly access a shell, sockets,
environment variables, or unrestricted filesystem paths. A scoped process tool
may exist for trusted roles, but remains a recorded activity governed by
operator policy.

Capabilities are granular, for example `filesystem.workspace.read`,
`filesystem.workspace.write`, `process.build`, `process.test`,
`process.project_script`, `git.local.write`, `git.remote.push`,
`network.github`, and `secret.use:<name>`. Process tools declare an executable
policy, environment allowlist, secret references, network policy, canonical
workspace, CPU/memory/output/time limits, and process-tree cancellation
behavior. Path confinement accounts for symlinks and paths created after
validation. Generated workflows may narrow but never expand the run's root
capability set.

The accepted first tool slice is the closed
`workspace.read_file.v1` definition with effect class `idempotent_read` and
capability `filesystem.workspace.read`. Its immutable definition records the
argument and result schemas, implementation/schema hash, and configured bounds.
An admitted agent freezes an ordered tool snapshot tied to one selected
workspace revision and owner grant. Mount/process visibility is not
authorization: an installed workspace is mounted read/write for later
capability-gated tools while this snapshot contains either the read tool or no
tool at all. Interactive and workflow-started agents use the same snapshot,
logical-call ledger, and executor. See
[ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md).
SQLite rejects child insertion beneath an empty snapshot and accepts only the
exact ordinal-one compiled read definition beneath complete context-owner and
workspace-grant authority. Typed snapshot reads recompute the canonical digest
and fail closed on malformed empty/exact shapes or principal lineage.

#### Workspace application service

The target daemon application boundary owns register, unregister, list, show,
and explicit console selection. A workspace is a stable registered-root
identity with canonical host and daemon paths, mount mode, revision, lifecycle,
and owner grant. Selection binds one authorized revision to a console and
cannot change beneath an active turn. Neither client cwd nor daemon cwd creates
or selects a workspace.

For an installed stack, only `centurion-stack workspace add/remove`
surface may change mappings. Under the stack ownership lock it stages an
owner-only mapping, renders one exact long-form read/write bind to
`/workspaces/<workspace-id>`, verifies the resolved Compose JSON, recreates the
daemon, waits for readiness, and registers or releases the same identity.
Requests are resumable. Any failure performs bounded compensation to restore
the prior mapping, healthy Compose model, and registration state, recording
both primary and compensation outcomes. The implemented launcher stores its
sorted mapping, resumable operation journal, generated JSON Compose override,
and last outcome in an owner-only `workspaces` state directory. Removal uses the
daemon unregister transition as its active-selection/turn fence before publishing
the reduced mount model; compensation may revision-advance the same disabled
workspace and owner grant back to active. Host-native registration invokes the
daemon service directly and never mutates installed mounts.

The launcher's internal client-routing environment flag is a support-surface
guard, not authentication and not proof of launcher provenance. Security remains
the daemon's authenticated owner token/principal, same-user owner-only installed
state, and service-side validation that an installed target is exactly
`/workspaces/<workspace-id>`. A stronger cryptographic launcher-provenance
credential would require a separate wire/service design.

#### Workspace file reader

The daemon-owned executor accepts only a UTF-8 relative path and optional byte
range. It rejects absolute paths, parent traversal, NUL, invalid UTF-8, and
over-limit input before dispatch. Starting at an already-open registered root,
it opens each path component relative to the prior directory handle without
following symbolic links. Only regular files are accepted. Canonical results
contain the normalized path, requested and actual range, truncation, `utf8` or
lossless `base64` encoding, content, and SHA-256.

Reads execute on the bounded blocking pool. No SQLite transaction, mutex,
borrowed request state, or coroutine-only authority crosses the filesystem
operation. Logs and status may contain stable identifiers, path hashes, sizes,
latency, and failure class, but never raw arguments, file bytes, absolute host
paths, secrets, or provider-private reasoning.

#### Durable sequential model/tool loop

The target loop advances durably through `model_pending`, `model_streaming`,
`tool_call_accepted`, `tool_pending`, `tool_dispatched`, one terminal
`tool_succeeded` or `tool_failed`, and then `model_pending` or `completed`.
Admission persists a complete known schema-valid call before dispatch.
Dispatch and terminal commitment are separate transactions; the terminal
result is generation-fenced and single-assignment.

Recovery may admit a reproduced call before admission and may dispatch admitted
pre-dispatch work. Recorded dispatch without a terminal result is ambiguous and
fails closed in version 1; it is not automatically repeated. Once a terminal
result commits, every resume rebuilds the continuation from the frozen tool
snapshot, accepted assistant call, and exact recorded result without reopening
the file. Cancellation before dispatch performs no read; authoritative
cancellation after dispatch prevents a late result from entering model context.

### Provider-process activities

Vendor agent CLIs run as the `provider.agent.<vendor>@1` activity family.
[ADR-0073](adr/0073-provider-process-contract.md) states the whole contract
as shipped, and cites where each clause was decided. The pieces:

| Piece | Where | What it does |
|---|---|---|
| Supervisor | `src/lib/exec/` | Forks the child in its own process group with a closed environment, per-launch ceilings, a deadline and grace, stop on caller request or on what the stream shows (ADR-0058, 0061, 0066, 0069), and stdout redaction before retention (ADR-0071). |
| Recorded launch | `src/lib/recorded_launch/` | Takes the workspace lease and writes the ledger row before spawn, runs the supervisor off the executor, records the outcome on every terminal path, and resolves a workspace as the run's owner. It is shared with `command.exec@2` and the workspace activities. |
| Provider adapters | `src/lib/provider/` | Parse the request, build vendor argv, parse the Claude and Codex streams, classify the attempt, scrub the credential, check the vendor's version, and hold the handler that enforces the token budget (ADR-0070). |
| Configuration | `src/lib/config/` (`providers`, `deployment`) | Holds vendor commands, credential references, version ranges and trust, plus the topology gate (tech spec D3). |
| Workspace activities | `src/lib/workspace_activity/` | `filesystem.workspace.read@1`, and `workspace.register@1` / `workspace.unregister@1`, so a workflow can create and read the workspaces its provider attempts run in. |

The daemon registers the family from its `providers` document and projects
each vendor's secret-free configuration as the policy its ledger rows name.
A vendor that fails its version check stays registered but refuses its
launches. The workflow-level recovery proof rule (task 6589) is not yet
implemented; until it lands, an interrupted attempt stays parked.

## Deterministic workflow replay

### Command history

Effectful Lua host calls emit a command with a stable command key. During replay:

1. If the next recorded command has the same key, type, and canonical input,
   return its recorded result or reproduce its waiting state.
2. If no recorded command exists, atomically append and schedule it, then stop
   evaluation.
3. If recorded history and emitted command differ, mark the run
   `nondeterministic` and perform no new effect.

```mermaid
sequenceDiagram
    participant L as Lua workflow
    participant W as Workflow supervisor
    participant D as SQLite
    participant A as Activity worker

    L->>W: agent.run(command_key, specification)
    W->>D: Read next command from run history
    alt Recorded completion exists
        D-->>W: Recorded result
        W-->>L: Return deterministic result
    else First new command
        W->>D: Transaction: event + activity + waiting state
        W->>A: Dispatch after commit
        Note over L,W: Evaluation ends
        A-->>W: Activity result
        W->>D: Transaction: completion + runnable state
        W->>L: Replay from frozen source
    else History mismatch
        W->>D: Mark run nondeterministic
        W-->>L: Stop with diagnostic
    end
```

### Command identity

User-authored workflow commands should require explicit stable IDs:

```lua
agent.run({ id = "plan-dispatch", role = "orchestrator", ... })
gate.run({ id = "iteration-" .. iteration .. "-tests", ... })
```

Child-workflow IDs include their parent command identity and stable item key.
Array position alone is insufficient for dynamic fan-out when order may change.

Canonical command inputs are normalized JSON with deterministic object-key
ordering. Inputs containing unavailable runtime values are rejected before
history comparison.

### Sandbox restrictions

Workflow Lua must not directly observe nondeterministic state. Disable or replace:

- `os`, `io`, `package`, `debug`, `require`, `dofile`, `loadfile`, and dynamic
  loading;
- wall-clock and CPU time;
- random number generation;
- process environment;
- network and raw filesystem access;
- unordered host iteration that can affect command order.

Time, randomness, filesystem reads, Git state, external commands, and model
calls are typed activities whose results enter history.

### Workflow versioning

Each run stores an immutable workflow-definition reference, exact source,
SHA-256, Lua version, engine compatibility version, declared capabilities, and
policy snapshot. Updating a file creates a new definition version.

A running workflow does not mutate its source. Dynamic evolution creates and
validates a child workflow or a new version at an explicit adoption point, with
an event recording the source hash and approval decision.

Long histories use `continue_as_new` at a safe command boundary. The successor
run receives a canonical continuation input, retains root-run and budget lineage,
and references the immutable predecessor history. Replay, command-count, and
history-size ceilings force a deterministic rollover before a run becomes
unbounded.

Compatibility versions cover the Lua host API, workflow source, command input
and result schemas, event payloads, activity implementations, role schemas, and
prompt adapters. Explicit workflow version markers preserve historical branch
behavior across compatible engine upgrades. A frozen run never silently adopts
changed semantics.

## Lua host surface

The initial surface should remain deliberately small:

```text
workflow.complete(result)
workflow.fail(error)
workflow.wait_for_user(spec)
workflow.child(spec)
workflow.parallel_children(specs)
workflow.check_budget()

agent.run(spec)
gate.run(spec)
timer.sleep(spec)
context.get(selector)
context.write(record)
artifact.reference(spec)
```

Workflow helpers may provide bounded iteration and fan-out syntax, but helpers
must compile to the same durable commands. Avoid accepting arbitrary Lua
closures for child workers if doing so makes command identity or serialization
ambiguous; named child workflows with JSON inputs are preferred.

The registered host function set should be frozen in a test. Any expansion is a
security and compatibility decision.

### Workflow semantics

Imperative deterministic replay is authoritative. Graph preview is a partial
traced projection and labels unresolved dynamic expansion points.

- Every effectful command has an explicit stable ID.
- Children are owned by the parent command; detached children are not supported
  initially.
- Parent cancellation propagates to every non-terminal child.
- Parent completion waits for all owned children to terminate.
- Parallel children require stable item keys, bounded concurrency, deterministic
  result order, and explicit `fail_fast` or `collect_all` behavior.
- Timers, interactions, and external signals are ordered durable commands or
  events and honor cancellation.
- Activity retry policy owns transient execution retry. Workflow loops represent
  new logical work and remain visible in command history.
- Compensation is explicit workflow code over recorded results; the engine does
  not imply rollback across external systems.
- Recursion, child count, command count, replay time, wall time, and parallelism
  have operator-owned ceilings.

Each Lua host function documents validation, result, suspension, replay,
cancellation, timeout, idempotency, and error behavior. Signals use stable IDs
so client retries cannot deliver the same logical signal twice.

## Agent state machine

```mermaid
stateDiagram-v2
    [*] --> Preparing
    Preparing --> CallingModel
    CallingModel --> ValidatingResponse
    CallingModel --> WaitingRetry: transient failure
    CallingModel --> FailingOver: unavailable or long rate limit
    CallingModel --> RunningTool: tool request
    RunningTool --> CallingModel: result recorded
    WaitingRetry --> CallingModel: durable timer fires
    FailingOver --> Preparing: portable checkpoint
    ValidatingResponse --> CallingModel: repair allowed
    ValidatingResponse --> Completed: valid terminal result
    Preparing --> WaitingUser: required interaction
    WaitingUser --> Preparing: response recorded
    Preparing --> Failed: policy or budget failure
    CallingModel --> Failed: candidates exhausted
    Completed --> [*]
    Failed --> [*]
```

Agent checkpoints contain the objective, role, instructions, skill snapshots,
decisions, inspected artifacts, completed tool calls, repository state,
unresolved findings, current plan, and next action. They do not contain hidden
provider reasoning.

## Model routing and failover

### Responsibility boundary

CLIProxyAPI handles credential selection, provider authentication refresh, and
cooldowns within a provider/model route. Centurion handles logical role
selection and cross-model or cross-provider failover. Retry budgets must account
for both layers to avoid multiplicative retry storms.

### Failure classification

`centurion.model` implements the provider-neutral facts beneath this policy.
It maps HTTP and in-stream OpenAI-compatible errors into stable authentication,
permission, rate-limit, quota, unavailable, missing-model, context, safety,
invalid-contract, transport, cancellation, and deadline classes. Provider type,
code, and message fields are bounded; only integer delta-seconds
`Retry-After`—the form emitted by the selected CLIProxyAPI adapter—becomes retry
metadata. Recovery hints describe the default shape below but never spend a
budget or choose a route themselves.

`centurion.model.openai_chat` is the first endpoint adapter. It incrementally
normalizes chat-completion SSE events, enforces stable response identity,
accumulates bounded text and adapter-labelled reasoning summaries, reconstructs
fragmented function calls by index, validates complete tool arguments as JSON
objects, records optional token usage, and requires both a supported finish
reason and `[DONE]`. Malformed, oversized, conflicting, post-terminal, and
incomplete streams fail closed. Reasoning summaries are excluded from portable
checkpoints.

| Classification | Default action |
|---|---|
| Short rate limit with `Retry-After` | Durable wait, then retry preferred model |
| Quota exhausted or long rate limit | Compile checkpoint and choose fallback |
| Connection failure before response | Bounded retry, then fallback |
| Provider `5xx` | Bounded retry with backoff, then fallback |
| Invalid structured result | One repair request, then fallback if configured |
| Context window exceeded | Compact, retry, then select larger-context model |
| Safety refusal | Escalate or return classified result; do not provider-shop |
| Semantically weak output | Continue coder/reviewer workflow, not infra retry |

Partial model turns require special care. A recorded completed tool call must
never be repeated because a later stream or model connection failed. The next
attempt receives the recorded call and result through the portable checkpoint.

Per [ADR-0031](adr/0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md),
a generalized logical turn advances through generation-fenced `prepared`,
`model_pending`, `model_streaming`, `tool_calls_pending`, and
`tool_results_recorded` states before exactly one terminal
`response_complete`, `response_partial`, `response_ambiguous`, `failed`,
`cancelled`, or `deadline_exceeded` state. Only `response_complete` publishes
assistant content. Append-only, gap-free checkpoints bind accepted context,
assistant content, terminal tool results, artifact references, response-schema
state, source/content digests, and remaining budgets; partial deltas, reasoning,
raw provider errors, secrets, and nonterminal effects are excluded.

Every request attempt freezes a complete executable adapter snapshot before
dispatch: exact route and candidate lineage, adapter profile/version/hash,
capabilities, prompt compiler and tokenizer, tool presentation, response schema,
identity rules, and input-checkpoint digest. Immediately after the frozen
attempt and `request_dispatched` fact commit, the logical turn advances from
`model_pending` to `model_streaming` before provider I/O; transport and provider
failure therefore cannot leave a dispatched attempt projected as pending.
Per ADR-0033, a terminal failed attempt commits `model_streaming` back to
`model_pending` before any retry, repair, continuation, or failover attempt is
frozen. Recovery therefore observes a legal pre-dispatch boundary for every
attempt while retaining one terminal turn authority.
Repeated ordered tool batches are implemented for interactive and workflow generalized
turns. Each admitted call is bound to its turn, input checkpoint, batch ordinal,
and stable position; continuation waits for the complete terminal batch and
uses exact committed-result reuse. All retries, repairs, continuations, and
compatible `Auto` handoffs consume one
frozen global attempt/token/tool/wall-time/fallback budget. Explicit pins,
authentication or permission failure, safety refusal, identity or protocol
mismatch, tool-policy failure, and ambiguous dispatch never cross identities.
Legacy chat version-1/version-2 and workflow-agent version-1 definitions retain
their recorded compatibility paths without synthesized generalized children or
authority. Chat version 3 and workflow-agent version 2 carry the explicit
generalized record-version discriminator and use the atomic admission boundary.

### Example configuration

```yaml
roles:
  planner:
    model-profile: deep-reasoning
  orchestrator:
    model-profile: deep-reasoning
  coder:
    model-profile: implementation
  reviewer:
    model-profile: independent-review

model-profiles:
  deep-reasoning:
    preferred: claude-opus
    failover: [gpt-5.4]
    requires: [tool-calling, structured-output, large-context]

  implementation:
    preferred: gpt-5.4
    failover: [claude-sonnet]
    requires: [tool-calling, structured-output, code-editing]

  independent-review:
    preferred: claude-opus
    failover: [gpt-5.4]
    prefer-different-family-from: coder
```

Concrete model identifiers remain configuration, not workflow source.

## Auto-resume

Auto-resume policy is snapshotted per run:

```yaml
resume:
  daemon-restart: automatic
  worker-lost: automatic
  transient-provider-failure: automatic
  rate-limit:
    mode: failover
    max-wait: 2m
  waiting-user: manual
  policy-violation: manual
  nondeterminism: manual
  iteration-cap: manual
  max-resume-attempts: 5
```

The invocation edge verifies migration state and applies pending migrations
before constructing the runtime. Engine startup then scans non-terminal runs,
reconciles activity leases, restores timers, leaves user interactions paused,
and replays eligible runs. Recovery decisions and outcomes are appended to
history.

The implemented startup coordinator treats a persisted `running` projection as
an interrupted evaluation and first transitions it to `suspended` with a
`workflow.suspended` event. If the run's frozen `auto_resume` policy is enabled,
the coordinator then transitions `suspended` to `runnable`, appends
`workflow.resumed`, and increments the durable `resume_count`. The two
transactions deliberately make a crash between suspension and resumption safe
to retry. Runs in `waiting_activity`, `waiting_retry`, `waiting_user`, `paused`,
or `pending` are not promoted by startup recovery; activity completion, timers,
explicit user action, or initial admission own those transitions.

## Coding and review workflow

The reference workflow should implement:

```mermaid
flowchart TD
    Goal["Goal or Planar plan"] --> Dispatch["Orchestrator structured dispatch"]
    Dispatch --> Validate["Validate dependencies, scope and budgets"]
    Validate --> Wave["Select deterministic wave"]
    Wave --> Coders["Coder child workflows in isolated worktrees"]
    Coders --> Gates["Build and test gates"]
    Gates --> Coverage{"Test expansion needed?"}
    Coverage -->|yes| TestCoder["Test-coder activity"]
    Coverage -->|no| Reviewer
    TestCoder --> Reviewer["Independent reviewer activity"]
    Reviewer --> Verdict{"approve / request-changes / open-question / abort"}
    Verdict -->|request-changes below cap| Coders
    Verdict -->|approve| Merge["Ordered fan-in"]
    Verdict -->|question| User["Durable user interaction"]
    Verdict -->|abort or cap| Stop["Preserve evidence and stop"]
    Merge --> More{"More waves?"}
    More -->|yes| Wave
    More -->|no| Final["Final gates and closeout"]
```

The orchestrator agent does not edit files. A coder does not approve its own
work. A reviewer is read-only by default. Iteration counters, claims, leases,
and legal verdict routing are runtime concerns, not prompt instructions alone.

### Planar integration boundary

Planar owns plans, tasks, claims, agent actions, and their terminal state.
Centurion owns workflow runs, activities, agent sessions, model attempts, tools,
and workspaces. Centurion does not maintain a second independently mutable copy
of Planar task status.

Planar mutations use a durable integration outbox and saga. Each operation has
an idempotency key, expected external state, dispatch attempts, observed result,
and reconciliation query. Its states are `pending_sync`, `synchronized`,
`conflict`, and `reconciliation_required`. There is no claim of atomic commit
across the two SQLite databases. An ambiguous or conflicting Planar mutation
pauses the workflow instead of overwriting external state.

## Context lifecycle

Raw transcripts, logs, and tool results remain available for audit. Downstream
agents receive typed context selected for their role:

- orchestrator: state, decisions, dependencies, risks, and summaries;
- coder: task brief, repository instructions, relevant files, prior reviewer
  findings, and workspace state;
- test-coder: test specification, task slugs, implementation diff, and gates;
- reviewer: requirements, diff, gate results, decisions, and claimed scope;
- fallback model: provider-neutral checkpoint and completed effects.

At stage close, a compaction activity writes a capsule and provenance links to
its source records. Compaction never deletes its source as part of the same
operation.

Every selected context item carries authority, trust, sensitivity, source and
source revision, validity, required/optional status, content hash, and token cost
for the target model. Repository and retrieved content remain untrusted data and
cannot acquire instruction authority through compaction.

Context selection and capsule compilation have regression fixtures that assert
required facts are retained, stale or irrelevant records are excluded, and
known prompt-injection fixtures do not cross authority boundaries. Model-written
capsules are schema-validated and retain links to every source record.

## Configuration and secrets

Configuration precedence is `built-in < system < user < project < invocation`.
Every setting declares whether it is startup-only, hot-reloadable, snapshotted
for a run, or resolved for each activity. Reloading configuration never mutates
the effective policy of a running activity unless that setting explicitly
supports compatible live refresh.

Secrets use references such as `secret://keychain/name` or
`secret://env/VARIABLE`. Run and prompt snapshots store the reference and
version, not the resolved value. Resolution occurs only at an authorized
activity boundary; values are injected into the narrowest environment and
redacted before persistence. Configuration validation reports source and
precedence without exposing secret content.

For `workspace.read_file.v1`, the following startup-configured defaults are
frozen into the immutable tool definition and each admitted agent snapshot:

| Limit | Version-1 default |
|---|---:|
| Canonical relative path | 4 KiB |
| Bytes returned by one read | 256 KiB |
| Serialized canonical result | 384 KiB |
| Sequential calls per turn | 8 |
| Model continuations per turn | 8 |
| Read deadline | 10 seconds |
| Blocking-queue admission | 1 second |

Policy may lower these values but cannot raise them for an already-admitted
session. These keys and defaults are accepted design. The workspace tool
runtime has landed, and the corresponding `~/.centurion/config` parser entries
now exist as validated `workspace.tools.*` keys resolved through the GAP-011
precedence order. Health advertisement has landed for the workspace keys: the
registry and selection keys are always present and carry live schema evidence
in their value, and the model-facing tool keys are emitted only when
configured, operational, and authorized for the requesting principal on its
ingress transport, so the default `workspace.tools.enabled = false` advertises
no tool. Why presence differs by key is owned by
[the daemon service README](../src/lib/daemon_service/README.md).
The authorization axis withholds the model-facing tool keys from a caller with
no authenticated principal and from the remote mutual-TLS surface; with one
shared loopback bearer token it is enforced but cannot yet be observed to
differentiate two authenticated operators (GAP-007). The generalized interactive and workflow paths
now execute ordered bounded multi-call batches, reconstruct committed tool
results after restart, and apply safe Auto fallback through frozen workflow or
console routing authority. Broader tool classes, per-principal advertisement differentiation,
`ListAgentTurns`/`WatchAgentTurn`, gRPC clients beyond the run slice,
service-method parity across adapters, and transport-capability advertisement
remain roadmap work. The accepted release matrix has passed, closing GAP-009
and GAP-013 without claiming those follow-ons.

## Persistence and concurrency

SQLite runs in WAL mode with foreign keys enabled and short transactions. The
daemon owns writes through a controlled store API; Lua, models, and external
clients never receive a database handle. Read-only connections may serve status
and log queries concurrently.

The invocation edge uses the built-in `centurion.store` migration runner before
runtime construction. It accepts paired sequential SQLx filenames, stores
SQLx-compatible SHA-384 checksums and metadata in `_sqlx_migrations`, and
applies or reverts each script atomically. Before either direction commits, it
requires a clean `foreign_key_check` result and only then clears SQLite's
transient deferred-drop counter, as fixed by ADR-0023. SQLx CLI remains
interoperable for deployment-time inspection, application, and rollback.

The scheduler claims work using atomic conditional updates and expiring leases.
The first release is single-daemon, but activity records include ownership and
heartbeat fields so recovery does not depend on in-memory worker state.

The database directory has a single-daemon lock. Operational policy defines
disk-full behavior, busy-timeout exhaustion, WAL warning and hard limits,
checkpointing, online backup, incremental vacuum, integrity checks, partial
migration recovery, and restore validation. A storage failure stops new effects
before it allows progress that cannot be recorded.

## Protobuf RPC and client events

Protocol Buffers are the canonical control-plane and event contract. Protobuf
defines the messages and services; gRPC supplies the implemented local and
optional remote server transports. The workflow, agent, and store layers depend on neither gRPC
channels nor socket types.

The complete target contract is fixed by
[ADR-0032](adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md).
Every public operation declares capability and principal requirements, byte
limits, canonical input handling, idempotency or achieved-state behavior,
pagination or durable cursor semantics, deadlines and cancellation boundaries,
field-mask support, and stable canonical-error/gRPC-status mapping. Embedded,
loopback compatibility, in-process gRPC, Unix-socket gRPC, and TLS/TCP gRPC are
adapters over the same daemon application operations; none owns domain state.

Run, console, model, and artifact streams use one bounded
subscribe-before-replay adapter with item and byte ceilings, durable cursors,
non-mutating keepalives, prompt cancellation, and typed resumable overflow.
The additive target `ArtifactService` provides bounded metadata, authorized
offset downloads, durable generation-fenced upload staging, committed-offset
resume, digest/size verification, atomic publication, and idempotent abort.
Artifact authority requires an owned console and a run linked through
`console_run_links`; identifiers and paths are not bearer authority.

Local gRPC uses an instance-specific owner-only Unix socket with explicit local
principal mapping. Remote TLS/TCP is disabled by default and, when enabled,
requires TLS 1.3 mutual authentication plus an exact SHA-256 leaf-certificate
fingerprint-to-principal/scope map. One restart-bound `service_plane`
projection validates transport, stream, deadline, artifact, concurrency, and
shutdown bounds before readiness. gRPC completion threads own no application
state and cross through bounded `centurion.async`/libuv adapters; shutdown joins
them before application teardown. gRPC C++ 1.82.1 is the pinned vendored archive
dependency. The additive messages and service descriptors are delivered,
and every `ArtifactService` operation is registered in the daemon's canonical
per-operation RPC semantics table with its capability key
(`centurion.artifacts.metadata`, `centurion.artifacts.download`, or
`centurion.artifacts.upload`), request/response byte ceilings, deadlines, and
idempotency class — metadata and upload-state reads are read-only,
`DownloadArtifact` resumes from a durable offset cursor, `BeginArtifactUpload`
is a request-ledger mutation, `UploadArtifact` uses committed-offset resume, and
`CommitArtifactUpload` and `AbortArtifactUpload` converge to a terminal achieved
state. The implemented daemon handlers enforce canonical request identities,
owned-console and linked-run authority, exact run or active-console workspace
authority, a 64 MiB total-object ceiling, fixed 256 KiB chunks, overflow-safe
offset arithmetic, digest verification, owner-only roots, and typed resumable
download backpressure. Loopback routing and artifact capability readiness use
those same operations. The daemon now snapshots a closed version-1
`service-plane.json` policy before readiness: an absent file creates an
owner-only runtime directory and enables only the explicit local Unix
principal; remote admission defaults off and requires complete real-file TLS
references plus an exact lowercase SHA-256 leaf-fingerprint authority map.
Transport, stream, deadline, artifact, staging, connection, concurrency,
handshake, and shutdown values have finite hard ceilings and cross-field
validation. A structured launcher-projection helper renders the validated
snapshot as literal typed environment and read-only-file records rather than
shell text for launcher integrations. The gRPC completion runtime and composed
in-process, Unix, and default-off mutual-TLS listeners are implemented. The TLS
adapter serves `StartRun`, `GetRun`, `WatchRun`, every `ArtifactService`
operation, `WatchConsole`, and `WatchModels`; the in-process and Unix adapters
remain limited to `StartRun`, `GetRun`, and `WatchRun`.
The shared parity corpus now covers malformed input, authorization ordering,
deadline/cancellation, message ceilings, request replay, reconnect, and bounded
streaming across each adapter's supported operation set; separate configuration
tests reject hostile endpoint and certificate values before listener mutation.
Protocol-only clients beyond the run slice, service-method
parity across adapters, and transport-capability advertisement remain explicit
follow-ons outside the accepted closing slice. Aggregate release evidence is
the final gap-closure gate; the accepted matrix has passed, so GAP-009 and
GAP-013 are closed without claiming those broader follow-ons.

### Service boundary

The initial package should be versioned, for example `centurion.v1`, and expose
services along these lines:

```protobuf
package centurion.v1;

service WorkflowService {
  rpc ValidateWorkflow(ValidateWorkflowRequest) returns (ValidateWorkflowResponse);
  rpc GraphWorkflow(GraphWorkflowRequest) returns (GraphWorkflowResponse);
  rpc ListWorkflows(ListWorkflowsRequest) returns (ListWorkflowsResponse);
}

service RunService {
  rpc StartRun(StartRunRequest) returns (StartRunResponse);
  rpc GetRun(GetRunRequest) returns (GetRunResponse);
  rpc ListRuns(ListRunsRequest) returns (ListRunsResponse);
  rpc PauseRun(PauseRunRequest) returns (PauseRunResponse);
  rpc ResumeRun(ResumeRunRequest) returns (ResumeRunResponse);
  rpc CancelRun(CancelRunRequest) returns (CancelRunResponse);
  rpc WatchRun(WatchRunRequest) returns (stream WatchRunResponse);
}

service SessionService {
  rpc GetSession(GetSessionRequest) returns (AgentSession);
  rpc ListSessions(ListSessionsRequest) returns (ListSessionsResponse);
  rpc ListModelAttempts(ListModelAttemptsRequest) returns (ListModelAttemptsResponse);
  rpc ListToolCalls(ListToolCallsRequest) returns (ListToolCallsResponse);
}

service InteractionService {
  rpc ListInteractions(ListInteractionsRequest) returns (ListInteractionsResponse);
  rpc AnswerInteraction(AnswerInteractionRequest) returns (Interaction);
}

service WorkspaceService {
  rpc RegisterWorkspace(RegisterWorkspaceRequest) returns (RegisterWorkspaceResponse);
  rpc UnregisterWorkspace(UnregisterWorkspaceRequest) returns (UnregisterWorkspaceResponse);
  rpc ListWorkspaces(ListWorkspacesRequest) returns (ListWorkspacesResponse);
  rpc ShowWorkspace(ShowWorkspaceRequest) returns (ShowWorkspaceResponse);
  rpc SelectWorkspace(SelectWorkspaceRequest) returns (SelectWorkspaceResponse);
}

service HealthService {
  rpc Check(CheckRequest) returns (CheckResponse);
}
```

Log, artifact, configuration, and administrative services can be added without
placing their operations on the core `RunService` surface.

The additive `WorkspaceService` schema is present and freezes idempotent
register/unregister, bounded list/show, and explicit console selection with safe
projections and typed errors. Canonical host and daemon roots appear only on
registration input and never in ordinary projections or failures. The generated
contract is now backed by the daemon-owned handler and loopback dispatch over
the canonical repository and request ledger. Registry and selection advertise
version 1 while the later read-tool and filesystem capability keys remain
absent.

### Adapters

All adapters invoke one application-service interface implemented above the
workflow supervisor:

```mermaid
flowchart LR
    Embedded["Embedded caller"] --> Direct["Direct in-process adapter"]
    Test["Parity tests"] --> InProc["gRPC in-process channel"]
    Local["Local CLI"] --> UDS["gRPC over Unix socket"]
    Remote["Remote CLI"] --> TLS["gRPC over TLS/TCP"]

    Direct --> Service["Protobuf application service"]
    InProc --> Service
    UDS --> Service
    TLS --> Auth["Authentication + authorization"]
    Auth --> Service
    Service --> Supervisor["Workflow supervisor"]
```

The direct embedded adapter accepts and returns the generated Protobuf message
types but avoids serialization and sockets. A gRPC in-process channel is also
useful for contract-parity tests. Local Unix-socket and remote TLS adapters use
the same handlers, validation, idempotency, and authorization context.

Embedded mode does not bypass policy. It supplies an explicit local principal
and passes through the same authorization checks unless a test-only policy is
deliberately injected.

The gRPC adapter wraps asynchronous accept, read, write, finish, cancellation,
and completion notifications as `centurion.async` awaiters. RPC call coroutines
belong to the server's structured scope. Shutting down a listener requests
cancellation, stops accepting new calls, and waits for active handlers to reach
a bounded terminal state.

### Streaming and reconnection

`WatchRunRequest` contains the run ID and an `after_sequence` cursor. The server
first reads committed events with a greater sequence from SQLite, then switches
to live notification without allowing a gap between replay and subscription.
Slow consumers receive bounded buffering or a resumable stream error; they do
not impose backpressure on workflow execution.

Every `RunEvent` includes run ID, sequence, timestamp, event kind, correlation
identifiers, and a typed payload. The sequence, not stream delivery, defines
ordering. A client never observes an event before its transaction commits.

The protocol defines keepalives, maximum message and buffered-event sizes,
resumable resource-exhausted errors, and deadline/cancellation behavior. Large
artifacts use bounded streaming RPCs or references rather than ordinary unary
messages.

### Idempotency and concurrency

Every mutating request carries a client-generated `request_id`. The daemon stores
the authenticated principal, method, canonical request hash, status, and
response reference. Repeating an identical request returns the original result;
reusing the ID with a different request is a conflict.
Client request IDs are principal-scoped idempotency keys, never domain entity
identifiers. `StartRun` generates independent canonical UUIDv7 identifiers for
the workflow run and initial event, then records the run identifier as the
ledger's normalized response reference. Invalid or non-canonical request UUIDs
are deterministic failed ledger outcomes and replay without domain insertion.
The request hash recursively sorts `google.protobuf.Struct` object keys while
preserving array order and typed scalar values, treating positive and negative
zero as the same finite number, so map insertion order does not change semantic
identity. `NaN` and positive or negative infinity at any nesting depth are
deterministic `invalid_argument` outcomes; hashing and ledger admission do not
depend on Protobuf JSON serialization, and the failed outcome commits without
creating domain rows. A successful retry reconstructs the immutable
creation-time `StartRunResponse` from the referenced run rather than returning
its mutable current projection.

Update requests may also carry an expected run revision or event sequence when
lost-update protection is required. Cancellation, pause, resume, and interaction
answers must define their idempotent terminal behavior.

For run control, ADR-0018 defines that behavior: exact request-ID replay returns
one recorded semantic result, different semantic reuse conflicts, an equivalent
new request succeeds without another event only when durable history proves the
state was achieved by the latest equivalent control, and stale sequences
conflict. Incompatible states or unresolved reconciliation are failed
preconditions. Typed `RunService` mutations and console commands share one
daemon application boundary and selected-console lineage authorization.
The typed request therefore carries the selected `console_session_id` in
addition to request ID, run ID, and expected event sequence; it does not create
a broader principal-owned-run administration surface.

For interactions, ADR-0019 adds a typed `InteractionService` whose console
adapter shares the same daemon application operations. Pending pages are
selected-console scoped, ordered by request time and ID, and bounded to 100
items. Answer requests carry request, console, and interaction IDs, one bounded
UTF-8 string, and an optional expected run sequence. One ADR-0005 writer
transaction reauthorizes lineage, validates the frozen interaction, stores one
response, appends `interaction.answered`, advances the run cursor, releases an
eligible `waiting_user` run, and records the replayable ledger outcome. Expiry
and ADR-0018 cancellation race that same conditional terminal boundary; startup
reconstructs interaction state before runnable admission.

The implemented `InteractionService` adapter defaults list queries to pending,
caps pages at 100, binds `ix1` continuation tokens to the selected console,
normalized status, and an exact non-terminal store boundary, and maps only the
safe normalized projection to Protobuf. A boundary at the final authorized row
is rejected rather than accepted as an empty page. Answer requests validate
bounded string input, derive a canonical semantic ledger hash, and delegate
authorization, frozen response validation, event append, and run release to the
single store transaction. Replaying either a successful or failed ledger result
reauthorizes principal plus selected-console lineage before returning the
stored outcome. Loopback tags 17 and 18 dispatch list work on the blocking
executor and answer work on the serialized writer executor; notifier
publication is post-commit and repeat-safe for released, achieved, and replayed
successes so a retry closes the commit-before-wake crash window.

### Compatibility

- Start every enum with an `UNSPECIFIED = 0` value.
- Never reuse a removed field number or enum value; reserve both name and number.
- Add fields compatibly and introduce a new versioned package for breaking
  semantics.
- Preserve unknown fields when messages are proxied or stored as opaque
  envelopes.
- Run Protobuf lint and breaking-change checks in CI.
- Keep generated code out of hand-authored public C++ APIs behind
  `centurion.protocol` module wrappers where practical.

The versioned package also defines canonical error details, pagination tokens,
field-mask update semantics, server capability/version negotiation,
authentication and trace metadata, and unknown event-payload behavior. Removed
or unsupported capabilities fail explicitly rather than being silently ignored.

The Protobuf wire contract does not require SQLite to store opaque Protobuf
blobs. Normalized relational columns and queryable JSON remain appropriate for
durable state. The RPC adapter maps those records to versioned messages.

### Remote security

Remote listeners default off. Enabling one requires TLS 1.3 mutual
authentication, configured trust roots and server key/certificate references,
and an exact SHA-256 leaf-certificate fingerprint mapping to one principal and
its scopes. Subject text, issuer text, CA membership alone, bearer credentials,
and partial fingerprint matching do not select a principal. Each method and
target is authorized after authentication; identity, request ID, and outcome
are logged with secret values redacted.

TLS private keys and bearer secrets are configuration secrets, not database log
fields. Remote artifact transfer must obey explicit size, path, and capability
limits; large artifacts should normally be referenced or streamed rather than
embedded in ordinary response messages.

Remote clients select a registered server-side workspace ID, never a path from
the client's filesystem. A workspace registration contains repository origin,
canonical server path, allowed principals, checkout policy, Git credential
references, permitted branches/remotes, and artifact-transfer policy. The RPC
API distinguishes referencing an existing checkout from requesting an
authorized clone or worktree.

Authorization scopes include at least `run.start`, `run.control`, `run.observe`,
`session.read`, `transcript.read`, `interaction.answer`, `artifact.read`,
`workspace.use:<id>`, and administrative configuration/shutdown scopes. Remote
principals also have request, concurrency, model, and artifact-transfer quotas.

An illustrative listener configuration is:

```yaml
rpc:
  local:
    enabled: true
    unix-socket: ~/.local/state/centurion/centurion.sock

  remote:
    enabled: false
    listen: 0.0.0.0:7443
    tls:
      certificate: /path/to/server.crt
      private-key: /path/to/server.key
      client-ca: /path/to/client-ca.crt
    authentication: mtls
```

The embedded adapter is constructed by the host application and therefore does
not need a listener entry.

### Dependency integration

Protocol Buffers and gRPC are application dependencies and therefore follow the
repository's vendoring rules: pinned release archives with SHA-256 hashes,
declared only in `cmake/dependencies.cmake`, cached and committed under
`vendor/`, and linked to the narrowest relevant targets. Generated `.pb` and
`.grpc.pb` sources are reproducible build outputs or checked-in generated
artifacts according to a single recorded decision; do not mix both approaches.
ADR-0032 selects gRPC C++ 1.82.1, compatible with the pinned Protobuf 35.1
contract. That archive and its integrity-checked transitive sources are vendored,
and the narrow transport targets generate their `.grpc.pb` outputs through the
repository's reproducible build path.

## Retention and workspace-tool content

A canonical successful tool result contains workspace bytes and is therefore
sensitive transcript/tool-output content. Logs, status events, and failures are
redacted, but the exact normalized result required for model continuation is
stored once with its digest and bounds. It is not implicitly pruned while
referenced by a live run or session, replay lineage, an export, or an audit
hold. Only the explicit archive/retention lifecycle may remove eligible
content; restart and continuation must never substitute a reread of a possibly
changed file for retained canonical bytes.

Canonical tool-call rows and typed forward-only retention/audit-hold operations
now enforce this boundary for terminal calls and preserve rows while their
agent session or owning/root run is live. Restart recovery and result
continuation reuse the retained canonical bytes without reopening the file.
Automated archival policy and export lineage remain roadmap work.

## Observability

Workflow events represent durable state transitions. Structured logs explain
runtime behavior. They are separate tables with shared run, activity, session,
and model-attempt correlation identifiers.

Do not persist one database row per streamed token. Buffer deltas into bounded
chunks and retain the normalized final message. Record routing decisions,
provider request IDs, retry delays, token usage, budgets, tool duration, and
gate outcomes.

SQLite is the durable audit source, not the only operational signal. Export
OpenTelemetry traces and Prometheus-compatible metrics for queue depth,
executor saturation, run/activity latency, WAL size and checkpoint age, model
health, circuit breakers, failover, stuck runs, and recovery. Health and
readiness endpoints remain useful even when detailed database queries are slow.

## Security

- Database and local RPC endpoints default to user-only permissions.
- Remote RPC listeners default off and require authenticated TLS when enabled.
- Redact known secrets before persisting prompts, messages, tool results, or
  logs.
- In the development Compose stack, CLIProxyAPI credentials remain in its
  dedicated Docker volume. The installed stack instead persists them in the
  protected `~/.centurion/cli-proxy-api/auth` host bind, which is mounted only
  into CLIProxyAPI; Centurion has no credential-content authority and receives
  only the separate `config` and `token` file binds.
- All Centurion project scopes share one Centurion-owned CLIProxyAPI and
  credential store. Its long-lived host API binds only to dedicated loopback
  port `18317`; it never persistently publishes provider callback ports.
  Authentication stops the canonical proxy writer and runs the pinned image
  once against the same protected state, temporarily publishing only the
  provider-fixed loopback callback (`1455` for Codex, `54545` for Claude, or
  `51121` for Antigravity), then restores the proxy's prior state (ADR-0009).
  The auth path rejects image overrides because those callback contracts are
  proven only for `eceasy/cli-proxy-api:v7.2.65`; name preflight plus
  project/service/one-off/per-run ownership labels constrain cleanup to the
  exact captured one-shot container ID.
- Workflow source and loaded skill content are hashed.
- Generated workflows cannot expand their configured capability or budget
  ceiling.
- Workspace paths are canonicalized and confined before access.
- Tool authorization is checked at execution time, not only prompt assembly.
- Workspace authority requires the authenticated principal, explicit console
  selection, exact workspace revision, owner grant, and frozen agent capability;
  a process-visible read/write mount proves none of those facts.
- The first tool snapshot can contain only `workspace.read_file.v1` with
  `filesystem.workspace.read`; it grants no shell, Git, process, network,
  environment, credential, secret, write, or dynamic-loading authority.
- Destructive operations require an explicit policy and may require an operator
  interaction.
- Provider safety refusals are not treated as availability failures.

## Testing strategy

Tests use a deterministic harness with virtual time, a deterministic coroutine
executor, fake activity workers, a scriptable CLIProxyAPI, and fault injection
before and after every store transaction. The test-only CLIProxyAPI binds an
ephemeral loopback port, requires an optional bearer token, serves a frozen
model catalog, consumes ordered request/response expectations, emits JSON or
SSE responses, and records provider-facing requests for assertions. It uses no
real credentials and makes no upstream network calls. Property tests generate
event and state-machine sequences; fuzz targets cover Lua inputs, Protobuf
messages, canonical JSON, and replay histories. Migration fixtures from every
released schema and workflow compatibility version remain in the repository.

The central invariant is: at every injected crash point, recovery reaches the
same terminal result or a classified safe waiting state, and no committed effect
executes twice.

### Deterministic replay

- Interrupt before and after every command-scheduling and completion commit.
- Replay identical history and verify no duplicate activity.
- Change command order, type, ID, and canonical input and verify a
  nondeterminism stop.
- Restart under the same frozen source after the on-disk workflow changes.

### Activities

- Lease acquisition, heartbeat, expiry, reconciliation, retry, cancellation,
  timeout, and atomic terminal transitions.
- Idempotent recovery after result persistence but before workflow wake-up.
- Coroutine completion, cancellation, deadline, child-error propagation,
  executor affinity, and destruction while suspended.
- Forced shutdown with active model streams, RPC streams, timers, and tools
  leaves no unobserved coroutine or live database transaction.

### Lua sandbox

- Denied libraries, environment, process, network, filesystem, random, time,
  dynamic load, memory exhaustion, CPU limits, and path escape.
- Frozen allowlist test for every registered host function.

### Models and failover

- Fake CLIProxyAPI responses for rate limits, `Retry-After`, quota exhaustion,
  malformed responses, partial streams, `5xx`, and disconnects.
- Model-profile capability filtering and deterministic candidate ordering.
- Cross-model continuation from a portable checkpoint.
- Ensure safety refusals do not trigger fallback.

### Context and prompts

- Authority ordering, repository instruction routing, full selected-skill
  loading, referenced-resource selection, budget compaction, redaction, and
  reproducible prompt snapshots.

### End-to-end

- Single coder/reviewer loop.
- Iteration-cap enforcement.
- Daemon restart during coder, gate, reviewer, retry wait, and user wait.
- Parallel child workflows and deterministic merge order.
- Client disconnect and reattach with event replay.
- Local, remote, and embedded RPC calls use the same coroutine-backed service
  handlers and produce equivalent committed results.

## Open technical decisions

- Remote authentication choice and certificate/token provisioning UX.
- Whether generated Protobuf C++ sources are checked in or generated during a
  hermetic build.
- Exact JSON-schema implementation used for host and model validation.
- Database encryption strategy beyond filesystem permissions and redaction.
- Retention policy and optional export/archive format.
- Capability-registry ownership and refresh behavior for CLIProxyAPI models.
- Whether in-run workflow evolution is postponed until after the initial
  deterministic engine is proven.
