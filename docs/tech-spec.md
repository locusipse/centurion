# Centurion Technical Specification

## Status and scope

Draft architecture for the durable Lua workflow and agent runtime. The current
codebase does not yet implement these subsystems. This specification defines the
target boundaries and invariants so they can be implemented incrementally.

Detailed SQLite entities are defined in [data-model.md](data-model.md). Product
intent and user journeys are defined in [product-spec.md](product-spec.md).

## Architectural principle

Lua controls the workflow. Models make bounded decisions and produce artifacts.
C++ enforces durability, state transitions, permissions, budgets, isolation,
recovery, model routing, and tool execution.

The SQLite database is the authoritative state. A Lua VM, worker coroutine,
provider session, client connection, or in-memory object may be destroyed and
recreated without losing committed progress.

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

    Daemon --> Engine["Workflow supervisor"]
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

The public `centurion::engine` module owns initialization and shutdown order and
exposes higher-level workflow and session operations. It should not contain all
runtime logic directly. Expected internal modules include:

```text
centurion.engine
centurion.store
centurion.workflow
centurion.workflow.lua
centurion.activity
centurion.agent
centurion.context
centurion.skills
centurion.model
centurion.tools
centurion.protocol
centurion.rpc
centurion.observability
```

Public APIs use typed handles and values. Do not revive iteration0's untyped
`void* user_data` boundary. Extensibility should use explicit interfaces,
registries, capability objects, or type-erased values with runtime type checks.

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
timeouts, cancellation, and atomic completion. It must not hold a database
transaction while an activity is executing.

### Lua runtime

Lua is embedded as a vendored dependency according to the repository dependency
convention: pinned release archive, SHA-256 verified, declared in
`cmake/dependencies.cmake`, cached under `vendor/`, and linked only to the
relevant targets.

Each workflow evaluation uses a fresh sandbox. The runtime loads the frozen
source associated with the run, exposes an allowlisted host surface, replays
history, and stops when the workflow completes, fails, waits, or emits its first
new durable command.

The runtime does not serialize live Lua stacks.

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

The router obtains the available model set from CLIProxyAPI and overlays a
Centurion capability registry. The raw `/v1/models` response is discovery, not a
complete capability contract.

The registry tracks at least:

- provider and model identity;
- wire protocol and endpoint adapter;
- tool-call and structured-output support;
- context and output limits;
- supported reasoning controls;
- streaming behavior;
- role suitability;
- current health, cooldown, and circuit-breaker state.

Role profiles contain ordered candidates and requirements. The concrete model
selection is frozen when an attempt begins and recorded in SQLite.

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

Startup recovery applies schema migrations, scans non-terminal runs, reconciles
activity leases, restores timers, leaves user interactions paused, and replays
eligible runs. Recovery decisions and outcomes are appended to history.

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

## Persistence and concurrency

SQLite runs in WAL mode with foreign keys enabled and short transactions. The
daemon owns writes through a controlled store API; Lua, models, and external
clients never receive a database handle. Read-only connections may serve status
and log queries concurrently.

The scheduler claims work using atomic conditional updates and expiring leases.
The first release is single-daemon, but activity records include ownership and
heartbeat fields so recovery does not depend on in-memory worker state.

## Protobuf RPC and client events

Protocol Buffers are the canonical control-plane and event contract. Protobuf
defines the messages and services; gRPC supplies the initial local and remote
socket transports. The workflow, agent, and store layers depend on neither gRPC
channels nor socket types.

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
  rpc StartRun(StartRunRequest) returns (Run);
  rpc GetRun(GetRunRequest) returns (Run);
  rpc ListRuns(ListRunsRequest) returns (ListRunsResponse);
  rpc PauseRun(PauseRunRequest) returns (Run);
  rpc ResumeRun(ResumeRunRequest) returns (Run);
  rpc CancelRun(CancelRunRequest) returns (Run);
  rpc WatchRun(WatchRunRequest) returns (stream RunEvent);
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

service HealthService {
  rpc Check(HealthCheckRequest) returns (HealthCheckResponse);
}
```

Log, artifact, configuration, and administrative services can be added without
placing their operations on the core `RunService` surface.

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

### Streaming and reconnection

`WatchRunRequest` contains the run ID and an `after_sequence` cursor. The server
first reads committed events with a greater sequence from SQLite, then switches
to live notification without allowing a gap between replay and subscription.
Slow consumers receive bounded buffering or a resumable stream error; they do
not impose backpressure on workflow execution.

Every `RunEvent` includes run ID, sequence, timestamp, event kind, correlation
identifiers, and a typed payload. The sequence, not stream delivery, defines
ordering. A client never observes an event before its transaction commits.

### Idempotency and concurrency

Every mutating request carries a client-generated `request_id`. The daemon stores
the authenticated principal, method, canonical request hash, status, and
response reference. Repeating an identical request returns the original result;
reusing the ID with a different request is a conflict.

Update requests may also carry an expected run revision or event sequence when
lost-update protection is required. Cancellation, pause, resume, and interaction
answers must define their idempotent terminal behavior.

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

The Protobuf wire contract does not require SQLite to store opaque Protobuf
blobs. Normalized relational columns and queryable JSON remain appropriate for
durable state. The RPC adapter maps those records to versioned messages.

### Remote security

Remote listeners default off. Enabling one requires TLS configuration and an
authentication policy. The initial design should support mutual TLS and/or a
short-lived bearer credential, map credentials to a principal, and authorize
each method plus its target workspace/run. Transport identity, request ID, and
authorization outcome are logged with secret values redacted.

TLS private keys and bearer secrets are configuration secrets, not database log
fields. Remote artifact transfer must obey explicit size, path, and capability
limits; large artifacts should normally be referenced or streamed rather than
embedded in ordinary response messages.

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

## Observability

Workflow events represent durable state transitions. Structured logs explain
runtime behavior. They are separate tables with shared run, activity, session,
and model-attempt correlation identifiers.

Do not persist one database row per streamed token. Buffer deltas into bounded
chunks and retain the normalized final message. Record routing decisions,
provider request IDs, retry delays, token usage, budgets, tool duration, and
gate outcomes.

## Security

- Database and local RPC endpoints default to user-only permissions.
- Remote RPC listeners default off and require authenticated TLS when enabled.
- Redact known secrets before persisting prompts, messages, tool results, or
  logs.
- CLIProxyAPI credentials remain in its Docker volume.
- Workflow source and loaded skill content are hashed.
- Generated workflows cannot expand their configured capability or budget
  ceiling.
- Workspace paths are canonicalized and confined before access.
- Tool authorization is checked at execution time, not only prompt assembly.
- Destructive operations require an explicit policy and may require an operator
  interaction.
- Provider safety refusals are not treated as availability failures.

## Testing strategy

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

## Open technical decisions

- Lua release and whether source or bytecode is the compatibility artifact.
- Remote authentication choice and certificate/token provisioning UX.
- Whether generated Protobuf C++ sources are checked in or generated during a
  hermetic build.
- Exact JSON-schema implementation used for host and model validation.
- Whether the initial scheduler uses an event-loop library or project-owned
  coroutine primitives.
- Database encryption strategy beyond filesystem permissions and redaction.
- Retention policy and optional export/archive format.
- Capability-registry ownership and refresh behavior for CLIProxyAPI models.
- Whether in-run workflow evolution is postponed until after the initial
  deterministic engine is proven.
