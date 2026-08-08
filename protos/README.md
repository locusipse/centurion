# Protocol Buffers

Canonical Protocol Buffer contracts for Centurion's embedded, local, and remote
APIs live here.

## Layout

```text
protos/
  centurion/
    v1/
      common.proto
      activity.proto
      workflow.proto
      run.proto
      interaction.proto
      workspace.proto
      model.proto
      agent.proto
      artifact.proto
      console.proto
      health.proto
```

The package for the initial API is `centurion.v1`. Generated C++ sources are
build artifacts and do not belong in this source directory unless a later ADR
explicitly changes the generation policy.

## Compatibility rules

- Every enum begins with an `UNSPECIFIED = 0` value.
- Removed field numbers, field names, enum values, and enum names are reserved.
- Existing field meanings do not change within a versioned package.
- Breaking changes use a new versioned package.
- Mutating requests carry a client-generated idempotency key.
- Stream ordering is defined by durable event sequence, not delivery timing.

The first implementation slices include the common run, workflow, activity
event, health, and durable operator-console contracts required by the
durable-kernel walking skeleton.

## Workspace registration and selection contract

`WorkspaceService` additively defines register, unregister, list, show, and
explicit console-selection operations, plus the capability grant and revoke
operations described below. Mutations put a client-generated
`request_id` at field 1 and return stable replay/achieved-state results.
Unregister and selection carry the expected workspace revision so a client
cannot silently change the root beneath an active turn.

Registration input contains the canonical host and daemon-visible roots needed
for host-native or installed-stack validation. Those sensitive values are
deliberately absent from `Workspace`, list/show results, selection results, and
typed failures. Safe projections contain only authorized identity, revision,
optional display name, lifecycle, registration and mount modes, and timestamps.
The mount mode reports process visibility only; in particular, a read/write
mount does not grant a model any write capability.

Workspace failures remain transport failures carrying the canonical bounded
`ErrorDetail`. Its additive `details` field may contain a
`WorkspaceErrorDetail` with a stable failure reason, safe identifiers/revision,
and the required capability. Neither error metadata nor typed details may
contain canonical roots, file bytes, raw tool arguments, or another principal's
identity. Missing and unauthorized workspaces use the same not-found policy.

## Workspace capability grant contract

`GrantWorkspaceCapabilities` and `RevokeWorkspaceCapabilities` append at method
indices 5 and 6 and carry a principal's model authority for one workspace.
`WorkspaceCapability` is a closed enum whose values mirror the durable capability
vocabulary validated by migration `0023`; it is an enum rather than free text so
an unrecognized capability is refused at the contract boundary instead of
reaching the store's set validator. Declaring a value confers nothing — a
capability is authority only while a principal holds a grant carrying it, and
`WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE` exists on the wire with no
daemon code path that acts on it.

The two operations are asymmetric, and the durable shape is why. A grant row
carries a whole validated set and is immutable in place, so changing a
principal's authority is a new grant identity rather than an edit.
`GrantWorkspaceCapabilities` therefore states the **complete** set the principal
should end with — replacing, not accumulating — and narrowing a set is the same
operation with fewer capabilities. `RevokeWorkspaceCapabilities` names no
capabilities at all, because it expresses the one end state a grant request
cannot: the principal holding no grant. A principal with no active grant is
already in that state and is reported as achieved rather than failed.

Both fence on `expected_grant_revision`, which is the **grant's** revision and
not the workspace's. Zero asserts that the principal holds no active grant,
which the durable revision floor of one makes unambiguous. A mismatch is
`WORKSPACE_FAILURE_REASON_REVISION_MISMATCH` with the observed revision in
`WorkspaceErrorDetail.current_revision`; the existing reason and field are
reused rather than duplicated. Two reasons are added: a capability outside the
closed vocabulary is `WORKSPACE_FAILURE_REASON_UNKNOWN_CAPABILITY`, and a set
carrying a filesystem or process capability without
`filesystem.workspace.read` is `WORKSPACE_FAILURE_REASON_CAPABILITY_ELEVATION_REQUIRED`.
An empty capability
list is an ordinary invalid-argument field violation. An unauthorized principal
is not a new refusal: missing and unauthorized workspaces use the same
not-found policy stated above.
`WORKSPACE_FAILURE_REASON_CAPABILITY_UNAVAILABLE` is not that refusal — it
belongs to the dispatch capability gate, which reports a deployment fact rather
than an authorization one. Both operations are bound to
`centurion.workspace.registry`, so a daemon not advertising that key refuses
them ahead of the handler. Keeping the two apart is deliberate: a refusal reason
must not disclose per-principal authorization to the caller it just refused.

`current_revision` is reused across four operations and its subject differs by
method, which is how a client tells the two apart. `UnregisterWorkspace` and
`SelectWorkspace` fence a workspace revision and report a workspace revision;
`GrantWorkspaceCapabilities` and `RevokeWorkspaceCapabilities` fence a grant
revision and report a grant revision. The two are never mixed in one response,
and `workspace_id` names the workspace in both cases without ever being the
subject of the number. On the grant methods zero is a real reported value — the
subject holds no active grant — rather than an absent one.
Duplicate and
unsorted input is canonicalized rather than refused: the repeated field is a
set, and `WorkspaceGrant.capabilities` is reported sorted and unique.

`agent.proto` projects mutation evidence as `AgentToolCall.mutation`, an
`AgentMutationEvidence` carrying the path digest, operation and resolution
classifications, preimage and postimage digests, and the postimage byte count.
It carries no relative path, no file content, and no temporary-file identity:
the daemon's temporary basename exists so restart recovery can name what it
created, not so a client can observe it, and a basename is a path fragment this
projection does not carry. Recovery order for two mutations to one path is the
containing call's `batch_ordinal` and `batch_position`, which are already on the
wire, so the ledger's ordinal is not mirrored here.

Both operations are served. They are bound to `centurion.workspace.registry` in
the RPC policy table, the store writes the validated set as a bound parameter,
and a grant carrying `filesystem.workspace.write` is now producible and durable.
`GrantWorkspaceCapabilities` is `request_ledger` — repeating a set replacement is
not naturally idempotent, so exactly-once comes from the durable ledger — and
`RevokeWorkspaceCapabilities` is `achieved_state`, converging on the one end
state a subject with no grant is in. `achieved_state` describes repeating the
*operation* under a re-read expectation, not repeating a *request*: both methods
run under the durable ledger, as `UnregisterWorkspace` does, so retrying one
request identity replays its recorded outcome and sets `replayed`. Authorization
and the `expected_grant_revision` fence are therefore decided inside the ledger
transaction; a fence proved ahead of it would refuse the retry of a call that had
already succeeded and moved the revision, which is the one case the ledger exists
to answer. A freshly decided revision mismatch reports `current_revision`; a
replayed one does not, because that number described a state that no longer
holds.

A widened grant still confers nothing executable. The write capability is
authority no code path consumes: no compiled tool definition declares it, so no
agent tool snapshot can present one and no tool call can freeze one. The
provider-visible tool, its advertisement, and its executor are later deliveries.

`WorkspaceGrant.capabilities` is the only place the wire reports a principal's
set. `Workspace` and `ConsoleWorkspaceSelection` deliberately do not carry one,
even though the grant path could now populate it: a proto3 repeated field has no
presence, so an unpopulated `capabilities` would read as "this principal holds
nothing", which is false for every registered workspace. Adding it would oblige
every projection site — register, unregister, list, show, and the selection
embed — to populate it correctly, including a per-row grant read on
`ListWorkspaces`, and no operation needs it there today. A dedicated grant read
is the additive change to make when one does.

Health negotiation keeps executable layers independent. Version 1 of
`centurion.workspace.registry` covers register/unregister/list/show and the
grant/revoke administration bound to the same key, version 1
of `centurion.workspace.selection` covers explicit console selection, and
version 1 of `workspace.read_file.v1` means the workspace registry schema is
queryable and the daemon's compiled read-tool definition is reconciled at its
exact frozen digest — nothing more. It is not a statement that a workspace is
selected, that a grant exists, or that an installed mapping resolves; those are
per-turn conditions the tool's own authorization resolves at call time, and a
turn is refused there when they do not hold. The only model capability
associated with that tool is `filesystem.workspace.read`. Contract or mount presence is insufficient, and
the two layers publish their unreadiness differently. The console-plane
`centurion.workspace.registry` and `centurion.workspace.selection` keys are
always present and carry their readiness in the value. The model-facing
`workspace.read_file.v1` and `filesystem.workspace.read` keys are instead absent
until advertised and are never emitted as `0`, because dispatch authorization
rejects only on an *absent* value — a zero would pass the gate rather than close
it.

`workspace.write_file.v1` and its model capability `filesystem.workspace.write`
are two further model-facing keys on exactly those terms, and they are a
**separate** operational axis: version 1 of `workspace.write_file.v1` means the
registry schema is queryable and the daemon's compiled *mutation* definition is
reconciled at its own exact frozen digest. A daemon whose read definition is
current while its mutation definition drifted advertises read and withholds
write. They additionally require their own startup opt-in,
`workspace.tools.write.enabled`, which defaults to `false` and is conjoined with
`workspace.tools.enabled` rather than replacing it, so no deployment begins
advertising write authority merely by upgrading. Advertising them is not consent
to mutate: the per-console-session approval gate still stands between the
capability and any write, and no daemon reconciles the mutation definition yet,
so neither key is advertised by a shipped build.

The additive contract, generated C++ integration, canonical workspace store,
daemon service, durable request replay, loopback dispatch, CLI/TUI workspace
client, and installed mapping lifecycle are implemented. Health advertises
`centurion.workspace.registry = 1` and `centurion.workspace.selection = 1`.
The exact compiled `workspace.read_file.v1` registry metadata, startup
reconciliation, and daemon-owned empty-or-read-tool agent snapshot admission are
implemented. Provider tool rendering, the bounded filesystem executor, durable
single-call model/tool execution, crash recovery, and isolated installed proof
have also landed, and the credential-free final release matrix is green.
Startup configuration parsing has landed as the validated `workspace.tools.*`
keys, and capability advertisement has landed with them. Both model-facing keys
are resolved from three axes: the `workspace.tools.enabled` opt-in, which
defaults to `false`; an operational probe of the registry schema plus
the compiled definition's name, capability, and digest against the binary's
frozen constants; and the authorization axis described below. The selection
schema is probed for its own key but is not a
precondition of the tool keys — whether it should be is open task 5850. They are
advertised at `1` only when the daemon is
configured, operational, **and** authorized for the requesting caller, and are
absent otherwise — so a default deployment still advertises neither.

The authorization axis is the requesting principal and the ingress transport,
threaded into advertisement by the composition root that serves the call. It
admits a model-facing tool key only for a non-empty authenticated principal
arriving on a same-host owner transport (in-process, loopback, or the owner-only
Unix socket); a mutual-TLS principal is not authorized for it, matching the
service-plane rule that a certificate principal can never be granted the
owner-only `centurion.local.v1` scope. Because the axis is a conjunct it can
only withhold a key, never introduce one.

**What this axis does not yet do.** The loopback listener derives every principal
from one shared bearer token, so every authenticated caller of that listener
presents the *same* principal and the axis evaluates identically for all of
them: it is enforced, but it **cannot currently be observed to differentiate one
authenticated operator from another**. What it does narrow today is a
composition that threads no caller and a caller on a remote transport. Real
per-principal differentiation needs per-principal credentials and remains
GAP-007 work. The TLS listener composes no workspace probe at all today (so
these keys are absent there regardless); wiring one is separate open work.

The `workspace.tools.enabled` opt-in governs only the
model-facing keys; it does not gate the registry and selection keys, and
therefore never withholds `RegisterWorkspace`, `List`, `Show`, or `Select` from
an operator. Remaining M3+ runtime and any stronger launcher provenance remain
later slices.

## Operational query and control contracts

The additive operational contract keeps the original `RunService` methods and
field numbers intact. `WorkflowService` adds selected-console-scoped frozen
definition get/list queries. Existing run get/list/watch requests accept an
optional selected `console_session_id` for console-lineage authorization, while
`PrepareRunFollow` validates a durable cursor before a client attaches to the
existing bounded `WatchRun` stream.

`PauseRun`, `ResumeRun`, and `CancelRun` carry `request_id`, selected console,
run identity, and expected event sequence. Their stable result reports replay
and achieved-state disposition, durable intent and generations, and whether the
ADR-0018 safe quiescence boundary has been reached. Additive run fields and
events expose intent, pause/resume/cancel ordering, and cancellation fencing
without exposing worker identity or widening authorization.

`InteractionService` provides bounded selected-console pages and one
idempotent answer mutation. Interaction projections contain only authorized
operator metadata: identity, owning run, version, type, status, prompt,
options, optional response, event sequences, and timestamps. Internal activity
or agent-session lineage, hashes, request-ledger state, and diagnostics are not
list content. Events carry only bounded identity/hash metadata rather than
prompt, option, or answer text.

All collection requests reuse `PageRequest`/`PageInfo`; implementations cap
pages at the normative limits and reject invalid opaque continuation tokens.
Durable cursors are unsigned event sequences. Successful mutations use typed
result envelopes, while failures remain canonical transport statuses carrying
bounded redacted `ErrorDetail`; missing and unauthorized console-linked targets
share the same not-found class.

Health capability keys negotiate executable backing layers independently:
`centurion.console.workflow_list`, `centurion.console.run_query`,
`centurion.console.run_control`, and `centurion.interactions`. Contract presence
does not imply runtime support. Version `0` or absence is unavailable. That rule
binds **clients**; the daemon's own capability gate does not implement it.
`authorize_rpc_capability` refuses on an *absent* key and never inspects the
version, so a key present at `0` passes the gate exactly as a key present at `1`
does. These four keys are always present and carry their readiness in the value,
so the value is the only signal separating a backed layer from an unbacked one,
and a client that negotiates on presence alone gets no protection from the gate.
The command catalog remains unavailable until the corresponding migration,
repository, application service, recovery/supervision path, adapter, and safe
client rendering are all executable. The operational wire contract initially
advanced the catalog schema to version 3 without enabling these commands.

These additive messages and field numbers, their generated C++ schema
integration, and golden compatibility coverage are implemented. Workflow
definition summary paging and daemon-owned `/workflow list [page-token]` are
also implemented under the same selected-console authorization used by
`/workflow show`. Pages contain at most 100 summaries ordered by name, version,
and identifier; `wf1` continuation tokens identify an immutable boundary, and
malformed, missing-boundary, or exhausted tokens fail explicitly. List never
selects or returns source, policy, capability, or authoring-session columns.
The command catalog is now version 9 (version 7 introduced this operational
slice), and health advertises
`centurion.console.workflow_list = 1`. Console-linked run query execution is
also implemented: `/run list [page-token]` returns at most 100 safe durable
projections ordered by link creation time and run identifier, and `/run show
<run-id>` returns the same metadata-only projection. Opaque `run1` cursors are
resolved only inside the authenticated principal's selected console lineage;
missing runs, foreign-console runs, foreign-principal runs, and missing links do
not reveal run content. Health therefore advertises
`centurion.console.run_query = 1` only when the query and follow commands have
executable repository backing. `/run follow <run-id> <after-sequence>` commits
the daemon-authorized explicit cursor; `PrepareRunFollow` validates the same
selected-console lineage and cursor before each bounded `WatchRun` attachment.
Clients resume only from the last safely delivered sequence and retain the
existing bounded reconnect policy.

Run-control migration, repository, application services, pre-admission runtime
reconciliation, transport dispatch, and console execution are implemented.
`/run pause <run-id>`, `/run resume <run-id>`, and `/run cancel <run-id>` prove
the selected console lineage, take the current durable event cursor for
lost-update protection, and invoke the same typed `RunService` operations used
by direct callers. Console request replay returns the already-admitted bounded
result before invoking the typed boundary again. Health advertises
`centurion.console.run_control = 1` only when that complete composition is
executable. `RunEvent` field 28
also exposes authoritative pending-retry `timer.cancelled` facts so every event
produced by cancellation remains replayable through the typed stream.
Interaction production, recovery, typed application-service execution,
loopback dispatch, catalog-v8 console commands, and safe REPL/TUI rendering are
implemented. Health advertises `centurion.interactions = 1` only when that
complete composition is executable.

`centurion::protocol::schema_files()` exposes generated schemas in stable
compatibility order. The original six positions remain `common`, `workflow`,
`activity`, `run`, `console`, and `health`; additive schemas append, so
`interaction` occupies position 6. This order is an API compatibility contract,
not a dependency-topological ordering. The workspace schema appends at position
7 and the model schema appends at position 8 without renumbering any earlier
entry.

## Generalized agent and artifact contracts

`agent.proto` additively freezes authorized get/list/watch inspection for
logical turns, accepted checkpoints, frozen model-attempt provenance, logical
tool calls, fallback decisions, remaining budgets, per-attempt durable usage,
checked aggregate usage, and durable event cursors. `AgentAttempt.usage` uses
field 22 and `AgentTurnSnapshot.aggregate_usage` uses field 6; aggregate usage
is derived from the same redacted rows and uses request ordinal zero.
Every request is scoped by `console_session_id`; the get projection uses an
allowlisted field mask, and the watch carries either a committed event or a
non-advancing keepalive. The capability key is
`centurion.agent.generalized_turns`; schema presence alone does not make that
capability available. The daemon publishes version 1 only while the complete
generalized chat runtime's executable prerequisite probes succeed. This key
currently covers the bounded `GetAgentTurn` projection only; `ListAgentTurns`
and `WatchAgentTurn` remain unavailable. It does not claim artifact,
bounded-stream, gRPC transport, packaging, or release readiness.

`artifact.proto` additively freezes metadata get/list, aligned-offset download,
idempotent staging admission, generation-fenced ordered upload, committed-offset
query, verified commit, and idempotent abort. Every operation carries selected
console lineage. Mutations put a client-generated request ID at field 1;
uploads carry exact generation and offset, downloads finish with immutable
size/digest evidence, and metadata exposes no storage path or credential
reference. The capability keys are `centurion.artifacts.metadata`,
`centurion.artifacts.download`, and `centurion.artifacts.upload`. The daemon and
authenticated loopback adapter advertise each key only while its authorized
runtime and confined storage prerequisites are executable. The TLS adapter
serves the artifact operations, but a configured gRPC client still cannot
negotiate these keys because HealthService is not registered on that listener;
it fails closed rather than inferring support from descriptor presence.

`common.proto` additively supplies canonical unauthenticated,
permission-denied, aborted, and deadline-exceeded codes plus bounded typed field,
resource, and resumable-stream details. Deadlines and cancellation are call
context, not caller-authoritative message fields. Operations without a field
mask reject one rather than interpreting unknown fields as partial-update
authority.

The original nine schema positions remain unchanged. `agent.proto` appends at
position 9 and `artifact.proto` at position 10. The descriptor manifests under
`tests/protocol/` freeze every previously shipped enum value, field descriptor,
service method path, and streaming bit, then separately freeze this additive
surface.

## ConsoleService v1 contract

`centurion/v1/console.proto` adds `ConsoleService`. The original console slice
landed without changing `RunService`; the operational contract above now
additively expands `RunService` while preserving its original methods and field
numbers. Console unary lifecycle methods create, get, list, and idempotently
close an authorized console. `SubmitConsoleInput` accepts opaque UTF-8; the
daemon alone classifies it as a blank no-op, conversational turn, or daemon
command. `WatchConsole` replays committed entries strictly after the supplied
session-local sequence and then follows live commits unless `replay_only` is
set. Run, console, and model watches carry cursor-stable keepalives while idle
only when the request explicitly sets `include_keepalives`; its default false
preserves event-only delivery for clients generated from an older schema. A
keepalive never advances durable authority or represents a domain mutation.

`GetConsoleCommandCatalog` is an additive read-only extension to the initial
six-method surface fixed by ADR-0012. It returns renderer-neutral command keys,
paths, usage, argument completions, mutation flags, and explicit availability
requirements from the same versioned daemon catalog used to parse submissions.
Clients render this metadata; they do not infer or execute command semantics.

`RefreshModels` is the additive authenticated mutation behind the catalog's
exact `/models refresh` command. Both surfaces invoke the daemon's shared
startup/manual refresh application service. The response reports one stable
snapshot identity, discovered/qualified/unqualified counts, completion time,
replay and admission readiness, the exact committed catalog revision and
source, current-versus-stale availability evidence, and stable readiness state
and reason, plus only bounded redacted error category and detail. Exact request
replay returns that original committed evidence rather than a later catalog
snapshot.

`ConsoleService` also adds bounded model list and exact explain queries,
current-selection read, revision-fenced idempotent selection mutation, and
durable catalog-revision watch operations from `model.proto`. Capability keys
independently negotiate refresh, catalog, selection, and watch readiness;
clients only transport and render daemon-authoritative outcomes. The daemon
catalog-v9 commands and REPL rendering are implemented. The floating TUI picker
uses the same operations and controller: it loads bounded catalog pages and the
current selection, watches durable catalog revisions while open, requests
authenticated refresh, and submits revision-fenced Auto or exact-pin changes.
Its search, filters, details, and cancel state remain client-private and confer
no wire authority.

Both shipped terminal adapters consume this contract through the same
CLI-private controller. For example:

```sh
centurion repl                    # create and attach to a durable console
centurion repl --session <uuidv7> # reconstruct and follow an existing console
centurion tui --session <uuidv7>  # same durable projection, full-screen view
```

The clients negotiate `centurion.console = 1` and the catalog version before
using the service. They reduce only committed `ConsoleEntry.sequence` values,
follow linked workflow progress with `RunService`, and submit every mutation
with a principal-scoped request ID. REPL/TUI focus, scroll, completion, input,
and terminal-mode state are deliberately absent from this wire contract.

Create, close, and submit put the client-generated UUIDv7 `request_id` at field
1. Request identity is scoped by the authenticated principal in the durable RPC
ledger. Authentication and principal identity are supplied by the transport or
embedded invocation context, never by a caller-controlled Protobuf field.
Console identifiers are not bearer capabilities: adapters authorize every get,
list, mutation, retry, and watch attachment, and list returns only visible
sessions.

`HealthService.Check` advertises negotiated feature versions in its additive
`capabilities` map. Console-aware daemons publish `centurion.console = 1` and
the supported `centurion.console.command_catalog` version. Absence means the
capability is unavailable; clients do not infer support from daemon version
text or from an unknown capability key.

Transcript content is a `google.protobuf.Struct` with no terminal styling.
Every watched entry carries its session and durable sequence. Optional turn and
repeated run-link projections associate an entry with its chat workflow or
daemon-command workflows; detailed workflow progress remains on
`RunService.WatchRun`. Blank input returns `NO_OP` with no entry. Accepted
submissions return committed input and, for commands that produce one, result
entries; those entries carry any created turn and run links. Unknown enum values
must never be interpreted as success, authority, or a known input
classification.

Adapters apply configured bounds to request and response bytes, title and input
UTF-8 bytes, page size, entry content, replay batches, and each watcher buffer
before persistence or unbounded allocation. Invalid identifiers, pages, input,
or cursors use `ERROR_CODE_INVALID_ARGUMENT`; unauthorized missing targets are
indistinguishable under the adapter's not-found policy; closed consoles use
`ERROR_CODE_FAILED_PRECONDITION`; active-turn and idempotency mismatches use
`ERROR_CODE_CONFLICT`; and exhausted size, page, replay, or watcher bounds use
`ERROR_CODE_RESOURCE_EXHAUSTED`. Cancellation, readiness, and unexpected
failures retain the common `CANCELLED`, `UNAVAILABLE`, and `INTERNAL` mappings.
Errors are returned through the transport's canonical status plus redacted
`ErrorDetail`; they are not successful response variants and never contain
credentials or uncommitted transcript content.

Field numbering groups stable identity and ordering before extensible
projections: session identity is field 1, entry identity/session/sequence are
fields 1–3, structured entry content is field 5, and optional turn and run-link
projections begin at fields 7–8. Future removals reserve both name and number.

## Validation

Format, lint, and compile the complete module descriptor with Buf:

```sh
buf format -w
buf lint
buf build
```

CI should also run `buf breaking` against the repository's main branch once the
initial contract is committed.

For a local additive-compatibility check against the tracked main branch:

```sh
buf breaking --against '.git#branch=origin/main'
```
