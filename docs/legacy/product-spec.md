# Centurion Product Specification

## Status

**Superseded 2026-12-05 by [direction.md](../direction.md). Historical; not authoritative.**

Draft. This document captures the intended product direction for Centurion's
durable, Lua-driven agent harness; the authoritative implementation status lives
in [roadmap.md](roadmap.md). As of 2026-08-02 the durable kernel, authenticated
loopback run and console services, versioned bounded interactive-chat turns,
authorized artifact transfer, and daemon-backed `centurion repl` and
`centurion tui` clients are implemented.
The clients share one durable console contract and never execute workflows or
models locally. The interactive path now has a reviewed exact multi-provider
registry, durable per-console Auto or exact-pin selection, frozen turn routing,
availability-only Auto fallback, four daemon-owned model commands, and a
floating TUI model picker. Additional tool classes, skills, typed
context/capsules, `ListAgentTurns`, `WatchAgentTurn`, gRPC clients beyond the
run slice, transport-capability advertisement, and the complete workflow-command
surface remain roadmap work.

[ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md)
and
[ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
now accept the closing product boundaries for generalized agent work and the
complete service plane. A generalized logical turn is daemon-owned, may span
repeated bounded model/tool continuations, resumes only from provider-neutral
accepted checkpoints, and may hand an `Auto` route to a compatible frozen
candidate only at a proven safe boundary under one frozen global budget. The
same daemon application authority supplies canonical errors, deadlines,
cancellation, bounded replay-to-live streams, authorized artifact transfer,
owner-only local gRPC, and default-off mutually authenticated remote gRPC.
The additive common, generalized-turn inspection, and artifact service Protobuf
schema and golden compatibility fixtures are delivered. Generalized-turn
persistence, repository operations, and atomic conversational/workflow admission
are delivered through new immutable chat version 3 and workflow-agent version 2
definitions. Each new session freezes its context, empty or exact tool authority,
routing candidates, global budget, deadline, logical turn, and provider-neutral
input checkpoint before model I/O. Legacy chat versions 1/2 and workflow-agent
version 1 retain their exact definitions and acquire no synthesized children.
Generalized execution, owner-authorized bounded `GetAgentTurn` inspection, and
fail-closed generalized-runtime capability readiness are implemented; the
declared `ListAgentTurns` and `WatchAgentTurn` surfaces are not. The shared
bounded stream infrastructure and owner-authorized `ArtifactService` are
implemented through daemon handlers and the loopback listener, including
resumable downloads and generation-fenced staging/publication. The secure
restart-bound service configuration, vendored gRPC runtime, completion
ownership, and composed in-process, owner-only Unix, and default-off mutual-TLS
listeners are also implemented. The authenticated TLS listener serves
`StartRun`, `GetRun`, artifact operations, and the `WatchRun`, `WatchConsole`,
and `WatchModels` streams through the same daemon application authority. The
in-process and Unix adapters remain the narrower
`StartRun`/`GetRun`/`WatchRun` slice;
the protocol-only run client now supports configured Unix and mutual-TLS gRPC
with deadlines, cancellation, and durable-cursor reconnect. Artifact transfer is
a daemon-served surface only; the client carries no artifact or capability-
negotiation adapter of its own. REPL/TUI fail closed because the listeners do
not yet expose their required unary ConsoleService operations. The supported in-process, Unix, and TLS operation
sets now have a shared negative/replay/reconnect parity corpus, and the artifact
service has boundary, cancellation/resume, digest, and non-leaking authorization
fault coverage. Missing gRPC service methods, transport-capability
advertisement, and generalized-turn list/watch remain explicit roadmap
follow-ons outside this closing slice. Aggregate release evidence is the
final GAP-009/GAP-013 closure gate; that matrix has passed, so both gaps are
closed. Those broader follow-ons remain roadmap work and are not implied by the
closure.

[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) now accepts
the product boundary for the first workspace-backed tool, and the additive
`centurion.v1` workspace registration/selection messages are defined. The
canonical schema/store, authorized daemon registry and explicit-selection
service, CLI/TUI workspace client, and installed owner-only mapping lifecycle
are implemented. Durable request replay, loopback dispatch, revision-fenced
selection, exact Compose projection, resumable recreation, and compensation are
part of that slice. The daemon now reconciles the exact compiled
`workspace.read_file.v1` metadata and atomically admits workflow-owned agent
sessions with an immutable empty or exact read-tool snapshot derived from the
selected console's current owner grant and bounded limits. A daemon-owned
synchronous filesystem primitive now normalizes relative paths, retains the
registered root handle, rejects symlink traversal and non-regular targets, and
returns byte- and result-bounded canonical UTF-8/base64 results with raw-byte
SHA-256 digests. Daemon-owned blocking-pool dispatch, cancellation, generation
fencing, and redacted telemetry are also implemented. Provider tool rendering,
single-call stream validation, bounded canonical argument normalization, and
provider-neutral accepted-call/result continuation rendering are implemented as
daemon-owned codec seams. The bounded sequential daemon loop now admits one
logical call at a time, dispatches it through the fenced read runtime, commits
one exact terminal result, reconstructs continuation from durable history, and
enforces frozen model/tool budgets. Terminal completed calls are reused without
another filesystem dispatch. Real process-loss tests now reopen SQLite at every
admission, dispatch, result-commit, and continuation boundary: accepted and
pending calls resume, ambiguous dispatched calls fail closed, and terminal
results continue byte-for-byte without another filesystem read. Isolated
host-native and installed-distribution scenarios now prove a grounded answer,
exact read/write Compose mapping lifecycle, read-only model authority,
restart/reconnect continuation reuse, retained result bytes, and unchanged
workflow/run inspection. The credential-free final release matrix is green.
Startup configuration parsing for the workspace tool surface has landed; any
stronger launcher provenance remains unimplemented, and health does not
advertise the read-tool capability.

[ADR-0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0022-versioned-builtin-workflow-evolution.md) preserves the
shipped zero-tool `interactive.chat.turn` version 1 as an exact replay contract
and assigns the read-tool policy to version 2 under a distinct stable definition
ID. Startup verifies both definitions, existing runs retain their recorded
version, and only newly admitted interactive turns select version 2. Agent
input compatibility and tool presentation are selected from that durable
owning definition, never a caller-supplied version field. Original version-1
inputs that predate the duration field recover with the frozen 120-second
default and remain zero-tool even when their console has a selected workspace.

## Product summary

Centurion is a local-first workflow agent runner. It combines a deterministic,
durable workflow engine implemented in C++ with sandboxed Lua workflow
definitions and model-backed agent activities. A workflow may run for minutes,
hours, or days; survive daemon restarts and provider failures; use different
models for planning, coding, testing, and review; and retain a complete audit
trail in SQLite.

Lua controls the workflow. Models make bounded decisions and produce artifacts.
The C++ runtime enforces state transitions, permissions, budgets, durability,
retries, isolation, and recovery.

## Problem

Contemporary coding-agent harnesses often place too much orchestration logic in
one model conversation. This creates several problems:

- Long runs depend on an increasingly large and lossy conversation context.
- Restarts, dropped connections, and provider rate limits interrupt the entire
  orchestration.
- A model is asked to remember counters, retries, leases, and pipeline state
  that should be enforced by software.
- Planning, implementation, and review are frequently forced through the same
  model even when different models are better suited to each role.
- Tool effects can be repeated after an interruption because their completion
  was not durably recorded.
- It is difficult to reconstruct which prompt, skill, model, tool call, or
  decision caused an outcome.

Planar demonstrates the value of explicit orchestrator, coder, test-coder, and
reviewer roles; claims and heartbeats; bounded review loops; durable context
capsules; and deterministic workflow seams. Centurion turns those ideas into a
general-purpose harness whose workflow runtime can invoke models directly.

## Goals

### G1. Deterministic orchestration

Express sequencing, branching, bounded loops, fan-out, fan-in, retries, gates,
and escalation in sandboxed Lua. The engine, rather than an LLM prompt, must
enforce the legal transitions.

### G2. Durable long-running workflows

Persist every workflow command and result before advancing. A daemon restart
must not lose workflow position, rerun a completed side effect, or require the
original client connection.

### G3. Role-specific model selection

Allow planning and orchestration to use one model profile, implementation to use
another, and review or test authoring to use a third. Resolve profiles to the
models available through CLIProxyAPI.

### G4. Automatic recovery and model failover

Support configurable automatic resume after daemon or worker interruption.
When a preferred model is unavailable or rate limited beyond policy, continue
the same logical agent session with a compatible fallback model using a
provider-neutral checkpoint.

### G5. Bounded, auditable agent contexts

Give each agent activity a freshly compiled context containing only the
instructions, skills, task state, artifacts, and recent history it needs. Keep
raw history for audit while using typed summaries and capsules downstream.

### G6. Safe dynamic workflows

Permit an LLM to author or propose Lua workflows, but treat generated source as
untrusted. Validate capabilities and budgets, preview its execution shape, and
freeze a versioned source hash before execution.

### G7. Complete local observability

Keep workflow state, sessions, prompts, messages, model attempts, tool calls,
context records, usage, events, and structured logs in SQLite. Provide live
client events without making a connected client part of the durability model.

### G8. One contract for embedded, local, and remote operation

Define the daemon API with versioned Protocol Buffers. Use the same generated
request, response, event, and error types for embedded in-process calls, local
IPC, and authenticated remote access. A CLI connected to a remotely deployed
daemon must have the same workflow and session controls as a local client.

## Non-goals

- Reimplementing Imperium, centurion-iteration0, Planar, or Temporal one-to-one.
- Making arbitrary Lua code or arbitrary shell execution trusted.
- Serializing a live Lua VM or C++ coroutine frame for recovery.
- Storing Git object databases or complete worktrees inside SQLite.
- Moving CLIProxyAPI credential files into the Centurion database.
- Automatically switching providers to evade a safety refusal.
- Supporting distributed multi-host scheduling in the first release.
- Allowing an orchestrator agent to edit code or approve its own work.

## Users

### Operator

Defines a goal, selects or approves a workflow, observes progress, responds to
questions and approvals, and can pause, resume, or cancel a run.

### Workflow author

Writes version-controlled Lua workflows or asks an agent to propose them. Uses a
small typed host API rather than implementing persistence or process management.

### Agent-role author

Defines prompts, allowed tools, skill policy, response schema, context policy,
and model profile for roles such as planner, orchestrator, coder, test-coder,
reviewer, or janitor.

## Product principles

1. **The database is the truth.** In-memory state is a cache or projection.
2. **Side effects are activities.** Lua cannot perform unrecorded external work.
3. **Judgment belongs to models; control flow belongs to the workflow.**
4. **Recovery is expected behavior.** Interruption is not exceptional corruption.
5. **Fresh contexts beat inherited transcripts.** Pass artifacts and capsules,
   not entire conversations.
6. **Generated workflows are untrusted programs.** Validate and freeze them.
7. **Every limit has an operator-owned ceiling.** Generated Lua may lower a
   budget but may not raise the configured maximum.
8. **Terminal transitions are atomic.** Task state and ownership cannot diverge
   because a process stopped between two writes.

## Core capabilities

### Workflow lifecycle

- Create a run from a named and versioned Lua workflow.
- Validate the workflow against its requested capability manifest.
- Preview the workflow and its maximum declared resource envelope.
- Start, observe, pause, resume, cancel, and inspect a run.
- Run named child workflows sequentially or in bounded parallel waves.
- Wait durably for timers, activities, model availability, or user input.
- Detect nondeterministic replay and halt without performing a new effect.

### Agent activities

- Invoke planner, orchestrator, coder, test-coder, reviewer, and custom roles.
- Validate every agent result against a role-specific response schema.
- Give each role a scoped tool set and workspace mode.
- Keep implementation and approval responsibilities separate.
- Enforce closed reviewer outcomes: `approve`, `request-changes`,
  `open-question`, and `abort`.
- Enforce workflow-level iteration caps independently of model output.

### Model routing

- Discover currently available models through CLIProxyAPI.
- Map logical role profiles to ordered compatible model candidates.
- Select models using availability, cooldown, required capabilities, and policy.
- Record the concrete provider and model used for every attempt.
- Honor short `Retry-After` intervals when policy permits.
- Fail over after quota exhaustion, a long rate limit, repeated transient
  failures, or an invalid structured response beyond its repair allowance.
- Prefer a reviewer model family different from the implementing model when
  configured.

### Resume behavior

- Automatically replay eligible non-terminal runs on daemon startup.
- Recover abandoned activity leases without duplicating completed tool calls.
- Restore durable retry timers.
- Keep `waiting_user` runs paused until a response arrives.
- Resume a provider-native session when safe and available.
- Otherwise compile a provider-neutral handoff capsule and start a fallback
  attempt under the same logical agent session.
- Refuse automatic replay if the frozen workflow cannot reproduce its history.

### Context and skills

- Resolve repository instructions for the active workspace.
- Keep a metadata-only skill catalog available for matching.
- Load the complete instructions for a triggered skill, followed only by the
  references required for the current task.
- Snapshot loaded skill content and hashes for reproducibility.
- Assemble prompts from policy, role, repository instructions, skills, task
  brief, context records, artifacts, recent messages, and tool schemas.
- Compact completed stages into typed context capsules with provenance.
- Retain raw messages and logs for audit without automatically forwarding them.

### Workspaces and tools

- Associate an activity with the current checkout or an isolated Git worktree.
- Record base revision, branch, head revisions, and dirty-state observations.
- Assign stable IDs and idempotency keys to tool calls.
- Apply an authorization policy before dispatching each tool.
- Run deterministic build and test gates independently of agent claims.
- Support bounded parallel lanes and deterministic fan-in order.

The accepted first workspace slice is deliberately narrower. An operator must
register and explicitly select one stable workspace identity; neither client nor
daemon cwd is authority. The installed stack owns each exact read/write host
bind and its compensated add/remove lifecycle, but mount and process visibility
do not grant a model capability. The only initial definition is
`workspace.read_file.v1`, authorized by `filesystem.workspace.read` and
executed in the daemon. Interactive chat and workflow-started activities share
that same frozen definition, grant, ledger, executor, and recovery contract.
The CLI/TUI remains a protocol client: it selects and renders state but never
opens a workspace file or executes a workflow tool. See
[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md).

### Observability

- Stream progress events to connected CLI clients.
- Allow a client to disconnect and later attach to the same run.
- Query workflow, activity, session, model-attempt, and tool-call trees.
- Search structured logs, messages, and context records.
- Explain model-routing and failover decisions.
- Report token, call, time, retry, and failover budget consumption.

### Protobuf control plane

- Publish a versioned Protobuf service contract for workflows, runs, sessions,
  interactions, artifacts, logs, health, and administration.
- Support an embedded in-process adapter without opening a socket.
- Support local RPC over a Unix domain socket.
- Support remote gRPC over TLS with authenticated principals and authorization.
- Stream ordered run events and allow reconnect from a durable event sequence.
- Make mutating calls idempotent through client-generated request IDs.
- Preserve forward and backward wire compatibility within a versioned API.

## Primary user journeys

### Run a predefined coding workflow

1. The operator supplies a goal or Planar plan identifier.
2. Centurion resolves a workflow and shows its source hash, capabilities,
   budgets, model profiles, and likely execution shape.
3. The operator starts the run.
4. An orchestrator agent proposes task grouping and waves.
5. The workflow validates the proposal and dispatches isolated coder activities.
6. Deterministic gates and optional test-coder activities run.
7. Independent reviewers return structured verdicts.
8. The workflow loops, escalates, aborts, or merges according to code-defined
   rules.
9. Final gates and closeout run, and the complete audit record remains queryable.

### Recover from a Claude rate limit

1. A logical planner session begins with its preferred Claude profile.
2. CLIProxyAPI exhausts eligible credentials and returns a rate-limit response.
3. Centurion classifies the failure and compares `Retry-After` with policy.
4. When the delay exceeds the allowed wait, it records the failed model attempt.
5. Centurion compiles a portable checkpoint and selects a compatible Codex
   fallback.
6. The new attempt receives the same objective, applicable instructions,
   completed effects, artifacts, decisions, and next action.
7. The logical agent session completes without restarting the workflow activity.

### Resume after a daemon restart

1. The daemon stops after a coder edit was recorded but before the next build.
2. On startup, Centurion verifies the SQLx migration state, applies pending
   migrations when configured to own that step, and scans non-terminal runs.
3. It reconciles the activity lease and replays the frozen Lua source.
4. Completed commands return their recorded results.
5. The first new command is the build gate; the edit is not repeated.
6. Clients may reattach and see both the interruption and recovery events.

### Inspect an explicitly selected workspace

This journey describes the accepted target contract; it is not implemented.

1. An installed operator asks `centurion-stack workspace add` to expose one
   canonical project root. The stack records an owner-only mapping, renders one
   exact read/write bind, recreates the daemon, waits for readiness, and
   registers the stable workspace identity. A host-native operator instead
   registers the root through the daemon service without changing mounts.
2. The operator explicitly selects that identity for an idle console. No cwd is
   inferred, and a console with no selection receives no workspace tool.
3. An eligible model session freezes the selected revision, owner grant,
   lowered limits, and exactly `workspace.read_file.v1`.
4. The daemon validates and durably admits a bounded relative-path request,
   performs the read, commits the exact canonical result, and only then
   continues the model turn.
5. Restart or reconnect rebuilds the continuation from the frozen snapshot,
   accepted call, and committed result without reopening the file.
6. Installed removal rejects active dependencies and otherwise uses the inverse
   compensated lifecycle. A failure restores the prior healthy mapping and
   registration rather than leaving a half-mapped workspace.

### Operate a remote daemon

1. The operator deploys `centuriond` near the repositories, build resources, or
   model gateway it will use.
2. The daemon exposes the versioned gRPC API over TLS and authenticates the
   connecting principal.
3. A local `centurion` CLI starts a run and follows its ordered event stream.
4. The client disconnects without affecting execution.
5. The client reconnects with its last observed event sequence and receives the
   missed committed events before returning to live streaming.
6. The same CLI can use an embedded adapter in tests or an in-process host
   application with no network transport.

### Generate a dynamic workflow

1. A workflow-author agent receives an operator goal and the allowed capabilities.
2. It produces Lua source plus a declared budget and capability manifest.
3. Centurion parses and validates the source, rejects denied APIs and unbounded
   resources, and generates a graph preview.
4. Policy determines whether operator approval is required.
5. On adoption, Centurion stores the exact source and hash as a new definition.
6. The run uses that immutable version. Later changes create another version.

## Client experience

The daemon should expose a request/response control surface and an event stream.
The terminal CLI should support at least the following target capabilities. The
spellings in this target sketch are not shipped command help; the exact current
surface is the smaller walking-skeleton list immediately below and in the
top-level [README](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/README.md#cli).

```text
centurion workflow validate <file>
centurion workflow graph <file>
centurion run start <workflow> --args <json>
centurion run list
centurion run show <run-id>
centurion run logs <run-id> --follow
centurion run pause <run-id>
centurion run resume <run-id>
centurion run cancel <run-id>
centurion run answer <interaction-id> --response <json>
centurion session show <session-id>
```

The current walking skeleton exposes direct `run start`, `run show`, and
`run watch` commands plus `repl` and `tui`. A bare invocation on an interactive
terminal defaults to the TUI; `centurion tui` remains a compatibility spelling,
while redirected bare invocations retain the noninteractive usage contract. A REPL or TUI may create a durable
console or attach with `--session <uuidv7>`; ordinary text starts the builtin
chat workflow when chat readiness is available, and slash-prefixed input is
classified by daemon command catalog version 9. That catalog implements
session list/show, workflow list/show/run, model list/explain/select/refresh, linked-run
list/show/follow/pause/resume/cancel, and durable interaction list/answer.
Catalog entries remain visible with their required capability when degraded;
the older singular `/model explain` reservation and daemon-catalog session
close remain unavailable. Exact `/quit` and `/exit` plus compatibility `:quit` detach
locally, while `:close` durably closes the selected console before detaching.
Protocol Buffers are the canonical contract. The shipped CLI still uses the
authenticated loopback TCP compatibility adapter. The daemon also hosts the
implemented in-process gRPC, owner-only Unix-socket gRPC, and default-off
mutual-TLS/TCP listeners; migrating clients to those transports remains a later
slice.

The implemented TUI starts in a focused Chat tab modeled as a conversation and
composer rather than an operations dashboard. A sibling Runs tab divides the
selected console's linked workflows into active and historical groups. Both are
client-local projections of daemon state: switching tabs neither starts work nor
changes durable workflow state.

The TUI also owns a local, floating theme picker. It ships Darkened and the
complete named variation sets from Catppuccin, Kanagawa, Rosé Pine, and Tokyo
Night, including their light variants. Selection previews immediately; apply
persists a CLI-only preference under the Centurion configuration directory,
while cancel restores the prior theme. Theme selection never crosses the daemon
wire contract and never changes console or workflow state.

Ctrl-P opens the floating model picker over the daemon-authoritative catalog
and current console selection. Typing searches exact provider/model variants;
Ctrl-V and Ctrl-N cycle provider and row-state filters, Right Arrow opens the
selected row's explanation, and Ctrl-D invokes authenticated refresh. Auto and
eligible exact pins apply through the same revision-fenced selection service as
`/models select`; unsupported or inventory-only rows remain visible for
explanation but cannot be selected. Catalog watch revisions reload an open
picker from durable daemon state. Escape cancels without changing selection,
and reconnect rehydrates the committed choice rather than trusting client
memory.

## Success criteria

- A workflow interrupted at every activity boundary resumes without duplicating
  a completed effect.
- An ambiguous non-idempotent effect enters a durable reconciliation or operator
  state and is never retried as if it were known to be absent.
- A rate-limited preferred model can fail over to a compatible model while
  preserving one logical agent session and a complete routing audit.
- A workflow can deliberately use different model profiles for orchestration,
  coding, testing, and review.
- A coder/reviewer loop cannot exceed its configured iteration cap.
- A reviewer cannot receive write-capable workspace tools under the default
  policy.
- A running client can disconnect and a new client can reconstruct its state
  entirely from SQLite.
- Embedded, local-socket, and remote clients exercise the same Protobuf service
  semantics and authorization checks.
- A remote event subscriber can resume from an event sequence without gaps or
  observing an uncommitted transition.
- Prompt snapshots identify the instructions, skills, context, tool schemas,
  and concrete model used for each attempt.
- Generated Lua cannot access undeclared processes, network, environment, time,
  randomness, or filesystem paths.
- The daemon can explain every terminal workflow outcome from durable events.
- A committed workspace-read result is attributable to the session, activity,
  selected workspace revision, grant, tool definition, logical call, and
  attempt, and recovery never repeats that completed read.
- An installed read/write workspace mount grants no model write authority; the
  first workspace tool surface contains only `filesystem.workspace.read`.

## Initial operating targets

Phase 0 must assign measurable development targets for concurrent runs and
activities, queue capacities, maximum history before `continue_as_new`, restart
recovery time, event-stream reconnect latency, prompt/message/log/artifact sizes,
SQLite database and WAL warning thresholds, graceful shutdown, and model retry,
failover, token, and wall-time budgets. The first values are engineering
envelopes rather than promises, but every later performance or reliability claim
is evaluated against a recorded target.

## Risks

- Deterministic replay is subtle; unstable command identity can corrupt recovery.
- Tool calls that reach non-idempotent external systems need explicit safeguards.
- Model capability discovery is incomplete without a Centurion-maintained
  capability registry layered over CLIProxyAPI's model list.
- Persisted prompts and logs may contain sensitive data and require redaction,
  strict file permissions, and retention controls.
- SQLite is appropriate for a local daemon but not an implicit distributed
  consensus mechanism.
- LLM-authored Lua can still create expensive or nonsensical workflows even
  when technically sandboxed; dry-run graphs and hard budgets remain necessary.

## Open product questions

- Which workflow classes require operator approval before first execution?
- Should workflow evolution during a run be disabled initially or supported only
  through approved child-workflow adoption?
- Which role profiles ship as defaults, and which are project configuration?
- What transcript and log retention defaults balance auditability and privacy?
- How should Planar integration be packaged: built-in adapter, plugin, or a
  project-owned workflow library?
- Which interactions should be answerable non-interactively through policy?
- Which remote authentication mechanisms ship first: mutual TLS, bearer-token
  authentication, or both?
