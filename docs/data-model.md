# Centurion Data Model

## Status

Draft logical schema for Centurion's SQLite database. Names and columns may
change during implementation, but the entity boundaries, provenance, and
transaction invariants are architectural requirements.

Implemented so far (see `migrations/`): `workflow_definitions`,
`workflow_runs`, and `workflow_events` (0001); `activities` and
`activity_attempts` (0002); `durable_timers` (0003); and the authenticated
`rpc_requests` ledger (0004); `console_sessions`, `console_entries`,
`console_run_links`, and `console_turns` (0005) — with the immutability
triggers, sequence enforcement, active-turn admission, lease/generation fields,
and indexes described below; immutable `agent_context_snapshots` plus ordered
`agent_context_snapshot_entries` authority lineage (0006); and the redacted
`agent_sessions`, `model_attempts`, `model_effects`, and `model_usage` chat
lineage ledger (0007); and the trusted model registry, discovery snapshots,
qualification generations, and frozen attempt route provenance (0008); and
durable run-control intent, cancellation fencing, and exact control outcomes
(0009); normalized durable interactions plus their event lineage (0010); and
the canonical workspace registry, console selection, tool definitions,
immutable agent tool snapshots, and logical tool-call ledgers (0011). The 0012
migration narrows terminal-row updates to forward retention and audit
hold changes while retaining the 0011 lifecycle and result immutability rules.
The 0013 migration independently binds every tool-bearing snapshot's grant
principal to the owner of its immutable context console.
The 0014 migration distinguishes interactive-turn and console-linked workflow
agent-context authority. Migration 0015 adds reviewed registry classification,
durable console model selections, frozen turn-route candidates, catalog
revision cursors, and interactive-attempt candidate provenance. Migration 0016
adds generalized model turns, checkpoints, attempt adapter snapshots, artifact
and upload authority, and RPC audit classifications. Migration 0017 advances
the workflow-context lineage trigger to accept the exact immutable generalized
workflow-agent version 2 while preserving legacy version-1 admission.
Migration 0018 strengthens checkpoint reference admission with owning
console/run, accepted-entry, terminal-tool, and run/session artifact authority.
Migration 0022 corrects accepted assistant history to remain bound to the
owning console and a completed source turn without incorrectly requiring the
source turn to share the newly admitted run.
Migration 0019 versions immutable attempt-adapter snapshots and persists the
bounded canonical response-schema JSON required to recompute and verify its
digest after restart; digest-only existing rows remain explicitly version 1.
Migration 0020 preserves immutable migration-0016 bytes while adding
workflow-profile routing authority and the canonical adapter-manifest,
tool-presentation, and identity-digest sources required for complete restart
reconstruction.
Migration 0023 adds the ADR-0043 `run_resource_budgets` root-run projection
and fenced `activity_attempt_resource_reservations` rows. New admitted runs
freeze a non-secret policy fingerprint and complete canonical byte/slot
ceilings; preexisting roots are explicitly legacy-unbounded rather than being
assigned a contemporary default. A lease loss retains its reservation as
`uncertain` until authoritative settlement.
The shared store layer now compiles a handoff from an existing checkpoint's
committed references without adding schema authority: it revalidates context,
accepted entries, terminal generalized tool results, authorized artifact
metadata, adapter response-schema provenance, and remaining-budget JSON before
producing the next canonical checkpoint and both existing digests.
The turn repository validates exact kind-specific canonical JSON structure and
forbidden provider-private fields, compares every mutation with the live owning
run-control and cancellation generations, and resolves `response_complete`
only from digest-matching accepted assistant entries or accepted checkpointed
owning activity results. The daemon-private shared supervisor now consumes
those writers to advance every legal state under live fences, enforce the frozen
global ceilings, and single-assign terminal authority before publication.
Generalized ordered tool batches now use atomic admission plus stable
turn/checkpoint/batch/position lineage and exact terminal-result reuse. Restart
continuation reconstruction and safe `Auto` provider fallback now apply to both
interactive and workflow-profile generalized turns. Workflow adapter snapshots
use an explicit `console_turn` or `workflow_profile` authority kind; the latter
validates its exact candidate ordinal and route provenance against the immutable
input checkpoint while leaving console-routing columns null.
Owner-authorized bounded `GetAgentTurn` inspection and fail-closed
generalized-runtime capability/readiness publication are implemented;
the deterministic continuation/fallback corpus now covers fragmented tool
calls, repeated batches, partial/ambiguous responses, and stalled deadlines.
List/watch inspection remains a planned non-blocking extension. The aggregate
release matrix has passed, so GAP-009 is closed without claiming that extension.
All other domains (signals, prompts, messages, skills, context,
integration sagas, configuration, budgets, logs,
schedules) are design only.

[ADR-0031](adr/0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md)
and
[ADR-0032](adr/0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
fix the generalized-turn, adapter-snapshot, artifact-upload, and RPC-audit
invariants described below. Migration 0016 provides their reversible schema
substrate, migration 0018 closes the checkpoint-reference guard defect, and the
typed turn repository and admission compiler are implemented. Supervisor
execution, provider fallback, and bounded `GetAgentTurn` inspection/readiness
are implemented, as are the redacted RPC-audit write surface, artifact transfer
I/O, startup reconciliation, and artifact health/readiness projections. The
artifact fault matrix covers zero/boundary/binary publication,
cancellation/resume, digest enforcement, and non-leaking authorization.
List/watch inspection and broader service capabilities remain later extensions;
the aggregate release proof has passed and closes GAP-009 and GAP-013 without
claiming those extensions.

[ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md) governs the
workspace/tool evolution implemented by `0011_workspace_registry_tools`. Its
schema and typed workspace and tool-call repositories have landed. The daemon
workspace service uses `rpc_requests` to retain exact bounded mutation responses and stable
failures for principal-scoped replay. Compiled registry reconciliation,
daemon-owned read execution, canonical call/result persistence, and the bounded
sequential model/tool loop have also landed, and the frozen limits are now
resolved from validated `workspace.tools.*` startup configuration rather than
from the struct defaults; broader tool classes remain later slices.

## Scope

SQLite stores all orchestration state and audit data:

- frozen workflow definitions and runs;
- append-only workflow history;
- activities, attempts, leases, retries, and timers;
- logical agent sessions and concrete model attempts;
- prompt snapshots, messages, and model usage;
- tool calls and authorization decisions;
- skill snapshots, context records, and capsules;
- artifacts and Git/workspace references;
- user questions and approvals;
- structured operational logs and client event cursors;
- idempotent Protobuf RPC requests and authenticated principal audit records;
- budget reservations and consumption.

Repository files, Git object databases, worktrees, and CLIProxyAPI credential
files remain outside SQLite. The database stores their paths, identifiers,
hashes, and lifecycle observations.

C++ coroutine frames and executor queues are also intentionally absent. After a
restart, durable run, activity, lease, timer, and event records are used to
launch new coroutines; an in-memory suspension is never the recovery artifact.

## Database requirements

On every connection:

```sql
pragma foreign_keys = on;
pragma busy_timeout = 5000;
```

At initialization:

```sql
pragma journal_mode = wal;
```

The durability setting should be configurable, with `synchronous = normal` as a
reasonable local-development default and `full` available for operators who
prefer stronger fsync behavior.

Additional rules:

- Use checked, reversible sequential SQLx-style migration pairs with stored
  checksums.
- Store UTC timestamps as signed 64-bit Unix epoch milliseconds. C++ repository
  APIs expose `std::chrono::sys_time<std::chrono::milliseconds>` and Protobuf
  adapters convert at the service boundary.
- Store sortable UUIDv7 identifiers as canonical lowercase text. Identifier
  generation belongs above the repository in the command-neutral
  `centurion.identity` substrate; do not mix text and blob forms. The same
  substrate owns stable identifiers, such as the builtin workflow definition
  ID, that must be consumed consistently by client and store code.
- Canonical request hashing recursively sorts Protobuf `Struct` object keys,
  preserves list order and typed scalar values, and excludes map insertion
  order from semantic identity.
- Validate JSON before insertion and use `check(json_valid(...))` where useful.
- Keep write transactions short and never span model, tool, Git, process, or
  network execution.
- Models, Lua, tools, and clients never receive a raw database handle.
- Delete durable history only through an explicit retention/archive operation.

## Entity graph

```mermaid
erDiagram
    WORKFLOW_DEFINITIONS ||--o{ WORKFLOW_RUNS : instantiates
    WORKFLOW_RUNS ||--o{ WORKFLOW_RUNS : parent_of
    WORKFLOW_RUNS ||--o{ WORKFLOW_EVENTS : records
    WORKFLOW_RUNS ||--o{ ACTIVITIES : schedules
    WORKFLOW_RUNS ||--o{ CONTEXT_RECORDS : retains
    WORKFLOW_RUNS ||--o{ ARTIFACTS : references
    WORKFLOW_RUNS ||--o{ INTERACTIONS : waits_for
    WORKFLOW_RUNS ||--o{ LOG_ENTRIES : emits
    WORKFLOW_RUNS ||--o{ WORKFLOW_SIGNALS : receives
    WORKFLOW_RUNS ||--o{ INTEGRATION_OPERATIONS : coordinates

    CONSOLE_SESSIONS ||--o{ CONSOLE_ENTRIES : contains
    CONSOLE_SESSIONS ||--o{ CONSOLE_TURNS : admits
    CONSOLE_SESSIONS ||--o{ CONSOLE_RUN_LINKS : links
    CONSOLE_SESSIONS ||--o| CONSOLE_SESSION_WORKSPACES : selects
    CONSOLE_ENTRIES ||--o| CONSOLE_TURNS : accepts_input_for
    CONSOLE_ENTRIES ||--o| CONSOLE_TURNS : commits_response_for
    WORKFLOW_RUNS ||--o| CONSOLE_RUN_LINKS : referenced_by
    CONSOLE_RUN_LINKS ||--o| CONSOLE_TURNS : executes_as

    ACTIVITIES ||--o{ ACTIVITY_ATTEMPTS : attempts
    ACTIVITIES ||--o{ ACTIVITY_RECONCILIATIONS : reconciles
    ACTIVITIES ||--o| AGENT_SESSIONS : may_execute_as
    ACTIVITIES ||--o| DURABLE_TIMERS : may_wait_as

    AGENT_SESSIONS ||--o{ MODEL_ATTEMPTS : routes_through
    MODEL_REGISTRY_ENTRIES ||--o{ MODEL_QUALIFIED_ROUTES : authorizes
    MODEL_DISCOVERY_SNAPSHOTS ||--o{ MODEL_DISCOVERY_ENTRIES : contains
    MODEL_DISCOVERY_SNAPSHOTS ||--o| MODEL_ROUTE_GENERATIONS : activates
    MODEL_ROUTE_GENERATIONS ||--o{ MODEL_QUALIFIED_ROUTES : contains
    MODEL_QUALIFIED_ROUTES ||--o{ MODEL_ATTEMPTS : frozen_into
    AGENT_SESSIONS ||--o{ PROMPT_SNAPSHOTS : compiles
    AGENT_SESSIONS ||--o{ MESSAGES : contains
    AGENT_SESSIONS ||--o{ TOOL_CALLS : invokes
    AGENT_SESSIONS ||--o| AGENT_TOOL_SNAPSHOTS : freezes
    AGENT_SESSIONS ||--o{ SKILL_SNAPSHOTS : loads

    MODEL_ATTEMPTS ||--o{ MESSAGES : produces
    MODEL_ATTEMPTS ||--o{ MODEL_TURNS : contains
    MODEL_ATTEMPTS ||--o{ MODEL_USAGE : consumes
    TOOL_CALLS ||--o{ TOOL_CALL_ATTEMPTS : retries
    AGENT_TOOL_SNAPSHOTS ||--o{ AGENT_TOOL_SNAPSHOT_ENTRIES : orders
    TOOL_DEFINITIONS ||--o{ AGENT_TOOL_SNAPSHOT_ENTRIES : freezes
    WORKSPACES ||--o{ CONSOLE_SESSION_WORKSPACES : selected_by
    WORKSPACES ||--o{ AGENT_TOOL_SNAPSHOTS : authorizes
    WORKSPACES ||--o{ TOOL_CALLS : bounds

    CONTEXT_RECORDS ||--o{ CONTEXT_RECORD_SOURCES : capsule
    CONTEXT_RECORDS ||--o{ CONTEXT_RECORD_SOURCES : source
    ARTIFACTS ||--o{ CONTEXT_RECORD_ARTIFACTS : cited_by
    CONTEXT_RECORDS ||--o{ CONTEXT_RECORD_ARTIFACTS : cites

    RPC_REQUESTS ||--o{ RPC_AUDIT_ENTRIES : audited_by
    INTEGRATION_OPERATIONS ||--o{ INTEGRATION_ATTEMPTS : attempts
    WORKSPACES ||--o{ WORKSPACE_GRANTS : authorizes
```

## Schema domains

### Migrations

Migration files use paired `NNNN_name.up.sql` and `NNNN_name.down.sql` names,
created with `sqlx migrate add --reversible --sequential`. SQLx-compatible
migration metadata lives in the tool-owned `_sqlx_migrations` table and records
version, description, installation time, success, checksum, and execution time.
It is migration-tool state rather than a Centurion domain entity.

Up migrations apply in ascending order. Revert applies the matching down file
for the latest applied version. Startup or explicit deployment migration fails
on a checksum mismatch, missing applied file, missing pair, failed prior
migration, or sequence gap.
Each apply and revert transaction also requires a clean final
`pragma_foreign_key_check` result before the runner clears SQLite's transient
deferred table-drop counter and commits. Foreign keys remain enabled throughout,
and any real violation rolls back schema, data, and migration metadata together.

### Workflow definitions

#### `workflow_definitions`

| Column | Meaning |
|---|---|
| `id` | Definition-version identifier |
| `name` | Human-readable workflow name |
| `version` | Monotonic version within `name` |
| `source` | Exact Lua source used for replay |
| `source_sha256` | Hash of `source` |
| `lua_version` | Lua compatibility version |
| `engine_version` | Centurion replay compatibility version |
| `capabilities_json` | Declared host capabilities |
| `default_policy_json` | Definition-owned defaults below operator ceilings |
| `origin` | `builtin`, `file`, `generated`, or `imported` |
| `created_by_session_id` | Optional authoring agent session |
| `created_at` | Creation time |
| `capability_grants_json` | Capabilities this definition is granted: a sorted, unique JSON array of registered capability strings, written only by bundle installation, `[]` otherwise (migration 0033, ADR-0068) |

Constraints:

- Unique `(name, version)`.
- `source_sha256` must match the stored source before execution.
- A run references a definition version, never merely a mutable name.

#### `workflow_bundles` (migration 0026 schema)

Migration 0026 implements [ADR-0047](adr/0047-host-installed-bundle-admission.md).
`workflow_bundles` holds one immutable row per host-installed workflow admission
contract: bundle name, bundle version, the `name@version` qualified selector, the
frozen definition it starts, its bounded declared input contract and that
contract's SHA-256, the canonical sorted JSON array of principals authorized to
start it, and the installation time. Update and delete triggers make an installed
row immutable.

Installation is a host-process capability: `store::bundle_repository::install` is
the only writer, and no `centurion.v1` operation installs, edits, or removes a
bundle. A caller selects a bundle by name and version, so unlike migration 0024's
contract rows the identity is `(bundle_name, bundle_version)` rather than the whole
frozen tuple — selection has to be unambiguous. Reinstalling an identical bundle
returns the existing row and writes nothing; reinstalling one whose contract,
authorized principals, or definition *content* differs is refused as a
redefinition, so changing anything about a bundle means installing a new version.
Identity uses definition content rather than the definition's minted identifier
because a host that restarts mints a fresh identifier for unchanged source.

An empty `authorized_principals_json` array is not a wildcard — there is no
wildcard. A bundle installed without principals is inert.

Constraints and indexes:

- `id` is a UUIDv7 enforced by CHECK: 36 lowercase characters, hyphens at the
  canonical offsets, version nibble `7`, variant nibble in `[89ab]`, and 32
  hexadecimal digits once the hyphens are removed.
- `bundle_name` is non-empty and `bundle_version > 0`, so version zero is not a
  representable bundle.
- `qualified_name` is CHECK-pinned to `bundle_name || '@' || bundle_version`, and
  carries its own `unique (qualified_name)` alongside
  `unique (bundle_name, bundle_version)` — the selector a caller types and the
  pair it decomposes to are each unambiguous on their own.
- `input_contract_json` must satisfy `json_valid` and be a JSON *object*;
  `input_contract_sha256` must be 64 lowercase hexadecimal characters.
- `authorized_principals_json` must satisfy `json_valid` and be a JSON *array*.
  The CHECK enforces only validity and array-ness: sorting and de-duplication
  are the repository's job (`canonical_principals_json` in `store.cpp`), not the
  schema's, so a row written by any other path could be unsorted while still
  satisfying the constraint. Membership queries use `json_each` and do not depend
  on the ordering.
- `workflow_bundles_definition_idx` on `(definition_id)` supports the
  `on delete restrict` reference back to `workflow_definitions`.

#### `bundle_run_admissions` (migration 0026 schema)

| Column | Meaning |
|---|---|
| `run_id` | Admitted workflow run, and the row's primary key |
| `bundle_id` | Frozen bundle that admitted the run |
| `principal` | Authenticated principal the start was made under |
| `rpc_request_id` | Owning durable request-ledger row |
| `admitted_at` | Admission commit time |

Constraints:

- The row is written in the same transaction as the run, its first
  `workflow.started` event, and the `rpc_requests` row, so an acknowledged
  non-console start is never visible without its admission.
- An insert trigger *compares* `principal` against the referenced `rpc_requests`
  row and aborts on mismatch. It does not re-derive or rewrite the value: a
  mismatched insert fails rather than being silently corrected, so an admission
  can never claim an identity the authenticated request was not made under.
- A migration 0027 insert trigger additionally requires `principal` to appear in
  the referenced bundle's `authorized_principals_json`, using the same `json_each`
  membership test the authorized-bundle page query uses. Identity and
  authorization are separate claims and both are now structural: a direct store
  call cannot durably record an admission the frozen bundle does not authorize,
  and that matters because the admission row is the read-authorization target for
  the run.
- A bundle admission is refused on a run that already carries a console link, and
  a console link is refused on a bundle-admitted run. The two admission paths are
  mutually exclusive at the schema in both directions, so "admitted without a
  console session" is a durable property of the run rather than a property of the
  code path that created it.
- Rows are immutable and are never deleted: the admission is the authorization
  target for every later read of that run. `run_service::authorize_run_lineage`
  projects a run whose admission names another principal as the same non-leaking
  not-found an absent run gives.
- `bundle_run_admissions_principal_idx` on `(principal, admitted_at, run_id)`
  serves owner-scoped listing; `bundle_run_admissions_bundle_idx` on
  `(bundle_id)` serves the `on delete restrict` reference to `workflow_bundles`.
- Migration 0027's downgrade drops only the authorization trigger and discards no
  row, so it is unconditionally reversible; the durable-evidence guard lives in
  0026's downgrade below.
- Migration 0026's downgrade aborts while any bundle or admission row exists,
  because a run admitted by a named principal cannot be re-expressed as an unowned
  baseline run without widening who may inspect it. A database that never
  installed a bundle downgrades, reapplies, and keeps every identity it had.
- A migration 0028 insert trigger requires the named bundle to have a lifecycle
  row in `installed` or `published`, so a withdrawn version cannot admit a new
  run through any call site. It fails closed on a *missing* lifecycle row too.

#### `workflow_bundle_lifecycle` (migration 0028 schema)

Migration 0028 implements [ADR-0048](adr/0048-bundle-admission-lifecycle.md).
`workflow_bundles` rows are immutable, so everything a host decides *after*
installation lives here instead: one mutable row per installed bundle version.

| Column | Meaning |
|---|---|
| `bundle_id` | Installed bundle this state describes, and the row's primary key |
| `bundle_name` | Denormalized selector name, pinned to the bundle row by trigger |
| `bundle_version` | Denormalized selector version, pinned the same way |
| `admission_state` | `installed`, `published`, or `retired` |
| `updated_at` | Time of the last lifecycle decision |

`installed` is startable by `name@version` but is not the name's selection;
`published` is additionally the single version a start naming no version resolves
to; `retired` admits no new run under any selector and is retained forever.
Installation writes the row in the installing transaction as `installed` —
installing a version never silently reroutes a name's existing selection to it,
and migration 0028's backfill publishes nothing for the same reason.

`publish`, `retire`, and `uninstall` on `store::bundle_repository` are the only
writers, and like installation they are host-process capabilities: no
`centurion.v1` operation reaches them.

Constraints and indexes:

- A partial unique index `workflow_bundle_lifecycle_published_idx` on
  `(bundle_name) where admission_state = 'published'` makes "at most one
  published version per name" structural. `publish` demotes the current
  selection and promotes the new one in one transaction, demote strictly first
  because SQLite checks a unique index per statement — so a reader sees the old
  selection or the new one, never two and never none. An invalid publication is
  refused before anything is written, leaving the previous selection intact.
- Insert and update triggers pin `bundle_name`/`bundle_version` to the immutable
  row `bundle_id` names, and refuse repointing a lifecycle row at another bundle.
  Without them a lifecycle row could publish a selector no installed bundle has.
- An update trigger makes retirement terminal: no transition out of `retired`.
  The withdrawal reason is not recorded, so un-retiring would be a decision made
  without the information that motivated the original one. Rolling forward means
  publishing a version that was never withdrawn.
- A delete trigger refuses removal of a lifecycle row. Retirement is a state,
  never a deletion, and deleting a row would silently return its version to
  admitting new runs.
- `workflow_bundle_lifecycle_name_idx` on `(bundle_name, bundle_version)` serves
  per-name lifecycle sweeps, which is what `uninstall` is: a single set-based
  update retiring every version of a name, so there is no window in which one
  version of an uninstalled workflow is still startable. It deletes nothing —
  the bundle rows, definitions, admissions, runs, and events all remain.
- `bundle_repository::authorized_bundles` joins this table and excludes `retired`
  inside the query rather than as a post-filter, exactly as it does for
  authorization, so a withdrawn bundle is never read into memory.
- Migration 0028's downgrade aborts while any version is `retired`, because
  discarding the table would return every withdrawn version to service.
  Publication is deliberately unguarded: it selects a version only for a start
  that names none, and no such start exists before 0028, so losing the selection
  withdraws nothing that was previously reachable.

### Workflow runs

#### `workflow_runs`

| Column | Meaning |
|---|---|
| `id` | Run identifier |
| `definition_id` | Frozen workflow definition |
| `parent_run_id` | Parent child-workflow run, if any |
| `root_run_id` | Root run for efficient tree queries |
| `continued_from_run_id` | Predecessor when created by `continue_as_new` |
| `history_generation` | Generation within the continued root-run lineage |
| `parent_command_key` | Command in the parent that created this child |
| `status` | Durable run state |
| `input_json` | Validated workflow input |
| `result_json` | Terminal result, when completed |
| `error_json` | Classified terminal or suspension error |
| `policy_snapshot_json` | Immutable effective policy for this run |
| `budget_snapshot_json` | Immutable ceilings and routing budgets |
| `auto_resume` | Whether eligible startup recovery is automatic |
| `control_intent` | Nullable operator intent: `pause` or `cancel` |
| `control_generation` | Monotonic accepted-control generation |
| `control_origin_run_id` | Directly controlled run whose operation propagated the current intent |
| `control_requested_at` | UTC time at which the current intent was accepted |
| `cancellation_generation` | Monotonic fence incremented by authoritative cancellation |
| `replay_count` | Number of replay evaluations |
| `resume_count` | Number of interruption recoveries |
| `last_event_sequence` | Cached committed event sequence |
| `started_at` | Start time |
| `suspended_at` | Most recent suspension time |
| `completed_at` | Terminal time |
| `created_at`, `updated_at` | Audit timestamps |

Allowed status values:

```text
pending
runnable
running
waiting_activity
waiting_retry
waiting_user
paused
suspended
completed
failed
cancelled
nondeterministic
```

Terminal states are `completed`, `failed`, `cancelled`, and
`nondeterministic`. A terminal run cannot transition to another state.

The control columns above implement the schema fixed by
[ADR-0018](adr/0018-durable-run-control-and-safe-quiescence.md) in migration
0009. The three nullable intent fields are all null or all present.
`paused` requires pause intent, `cancelled` requires cancel intent, resume clears
pause intent, and no generation decreases. Control intent is distinct from
observable run status: a run remains in its execution state after
`workflow.pause_requested` until the durable safe-point predicate permits
`workflow.paused`. The quiescence transaction requires an explicit per-run
acknowledgement that the live evaluator coroutine has drained; absence of
activity or child rows is not accepted as a substitute for that proof.

Recommended indexes:

- `(status, updated_at)` for supervisor recovery;
- `(root_run_id, created_at)` for trees;
- `(parent_run_id, created_at)` for direct children.

### Workflow event history

#### `workflow_events`

| Column | Meaning |
|---|---|
| `id` | Event identifier |
| `run_id` | Owning workflow run |
| `sequence` | Strictly increasing sequence within the run |
| `event_type` | Stable event discriminator |
| `command_key` | Related deterministic command, if any |
| `activity_id` | Related activity, if any |
| `interaction_id` | Related durable interaction, if any |
| `causation_event_id` | Event directly causing this event |
| `correlation_id` | Cross-run/session correlation identifier |
| `payload_json` | Versioned event payload |
| `created_at` | Commit time |

Constraints:

- Unique `(run_id, sequence)`.
- Event rows are append-only.
- An event payload includes a schema version when its shape can evolve.
- `workflow_runs.last_event_sequence` advances in the same transaction as the
  inserted event.

Representative event types:

```text
workflow.started                 workflow.completed
workflow.failed                  workflow.cancelled
workflow.pause_requested         workflow.paused
workflow.cancel_requested        workflow.resumed
workflow.nondeterministic
workflow.signalled               workflow.continued_as_new
activity.scheduled               activity.claimed
activity.heartbeat               activity.completed
activity.failed                  activity.retry_scheduled
activity.reconciliation_required activity.reconciled
activity.cancelled
agent.session_started            agent.session_checkpointed
model.attempt_started            model.rate_limited
model.failover_selected          model.attempt_completed
tool.requested                   tool.completed
context.recorded                 context.capsule_compiled
interaction.requested            interaction.answered
interaction.expired              interaction.cancelled
budget.reserved                  budget.consumed
liveness.decided
```

`liveness.decided` carries one evaluation's new Lua liveness-hold decisions as
`{"decisions":[{"acquire":<bool>,"label":"<label>"}],"schema_version":1}`. It is
appended by `workflow_repository::append_run_event`, which commits one immutable
event under the same optimistic status/sequence discipline `transition_run`
applies but **without** changing the run's status — the only durable decision in
this schema that is not itself a state transition. Labels are bounded at 64 bytes
and restricted to `A-Z a-z 0-9 . : _ -` before they are journaled, which is what
makes the payload safe to emit without escaping. The run's live holds are derived
by folding these events in commit order; see
[adr/0054](adr/0054-journaled-lua-liveness-holds.md).

#### `workflow_signals`

| Column | Meaning |
|---|---|
| `id` | Signal record identifier |
| `run_id` | Target workflow run |
| `signal_id` | Client/integration idempotency identifier |
| `signal_type` | Registered signal name |
| `payload_json` | Validated signal payload |
| `status` | `pending`, `consumed`, `rejected`, or `cancelled` |
| `event_sequence` | Workflow event sequence assigned on acceptance |
| `created_at`, `consumed_at` | Timing |

Unique `(run_id, signal_id)`. Signal consumption follows event ordering, not
network arrival order.

### Operator console

The console schema is an operator-facing durable transcript, not an alias for
an agent session or a workflow run. Migration `0005_console_sessions` implements
the four normalized entities below. Closing or deleting a client connection has
no effect on linked runs.

#### `console_sessions`

| Column | Meaning |
|---|---|
| `id` | Canonical UUIDv7 console-session identifier |
| `owner_principal` | Opaque authenticated principal authorized to mutate the session |
| `title` | Optional non-empty operator-visible title |
| `status` | `open` or `closed` |
| `last_entry_sequence` | Latest committed transcript sequence; zero means no entry has committed |
| `created_at`, `updated_at`, `closed_at` | Lifecycle timestamps |

`closed_at` is present exactly when the session is `closed`. Once closed, the
authorization target, title, creation time, close time, and close state are
immutable. A close does not cancel or delete linked runs. It rejects new
`user_input` and `command_request` entries and new run links, while permitting
an already accepted turn to append its eventual `assistant_output` or
`daemon_notice`.

`owner_principal` is the durable mutation-authorization scope. An identifier is
never a bearer capability: every get, list, watch, and mutation still performs
an invocation-time authorization decision. A future explicit read policy may
grant additional viewers without changing ownership. Authentication secrets
and unredacted secret-bearing diagnostics are not stored in this table or its
entries.

Index `(owner_principal, status, updated_at)` supports authorized session lists
and lifecycle queries.

#### `console_entries`

| Column | Meaning |
|---|---|
| `id` | Canonical UUIDv7 entry identifier |
| `console_session_id` | Owning console session |
| `sequence` | Positive, strictly increasing, gap-free session-local cursor |
| `kind` | `user_input`, `assistant_output`, `command_request`, `command_result`, or `daemon_notice` |
| `rpc_request_id` | Optional internal reference to the principal-scoped mutation ledger row |
| `commit_key` | Optional stable response/notice activity idempotency key |
| `content_json` | Validated normalized structured content without terminal formatting; at most 128 KiB encoded |
| `created_at` | Commit timestamp |

Entries are append-only. A before-insert trigger requires
`sequence = console_sessions.last_entry_sequence + 1`; an after-insert trigger
advances the session cursor and update timestamp in the same writer
transaction. Unique `(console_session_id, sequence)` is both the replay order
and the index for `sequence > after_sequence` reads. The unique
`(console_session_id, id)` key supports same-session composite foreign keys.

`rpc_request_id` preserves provenance without copying a bare request ID out of
its authorization namespace. External mutation idempotency remains uniquely
defined by `rpc_requests(principal, request_id)`, and the ledger's normalized
outcome reconstructs the committed entry, turn, and run identities. A trigger
requires a referenced ledger principal to equal the session owner; it is an
integrity backstop in addition to invocation-time authorization. A partial
unique index on `(console_session_id, commit_key)` makes an internal response or
terminal-notice commitment independently idempotent. A different payload found
under an existing key is an invariant conflict resolved by repository code; it
never replaces the append-only row. An index on non-null `rpc_request_id`
supports operation audits.

Only committed entries advance this cursor. Transient model bytes,
notifications, keepalives, and linked-run progress do not. `after_sequence = 0`
means the client has reduced no entry. A cursor is valid only for its named
authorized session and when it does not exceed `last_entry_sequence`; no
server-side watcher cursor is persisted by this schema.

#### `console_run_links`

| Column | Meaning |
|---|---|
| `console_session_id` | Console in which the run was created or referenced |
| `run_id` | Ordinary durable workflow run, unique across console links |
| `source_entry_id` | Same-session input or command entry that created the link |
| `relationship` | `chat_turn` or `workflow_command` |
| `created_at` | Link commit time |

Links are append-only and use primary key `(console_session_id, run_id)` plus a
unique `run_id`, so one workflow run cannot acquire conflicting console
ownership. Composite foreign keys require the source entry and link to name the
same console. A trigger requires `chat_turn` links to originate from a
`user_input` and `workflow_command` links from a `command_request`. Index
`(console_session_id, created_at)` supports linked-run reconstruction.

Deleting or closing a console never cascades into `workflow_runs`. Link
admission still performs operation and target authorization in the same writer
transaction; a foreign key is lineage integrity, not an authorization check.

#### `console_turns`

| Column | Meaning |
|---|---|
| `id` | Canonical UUIDv7 chat-turn identifier |
| `console_session_id` | Owning console session |
| `input_entry_id` | Unique same-session accepted `user_input` entry |
| `run_id` | Unique linked `chat_turn` workflow run |
| `response_entry_id` | Optional unique committed `assistant_output` entry |
| `terminal_notice_entry_id` | Optional unique idempotent `daemon_notice` for a failed/cancelled run |
| `response_commit_key` | Stable non-empty key derived for response commitment |
| `terminal_notice_commit_key` | Distinct stable non-empty key derived for terminal-notice commitment |
| `status` | `accepted`, `running`, `waiting`, `completed`, `failed`, or `cancelled` |
| `created_at`, `updated_at`, `completed_at` | Projection lifecycle timestamps |

Input, run, commitment keys, and creation identity are immutable. A partial
unique index on `console_session_id` for `accepted`, `running`, and `waiting`
rows is the durable active-turn admission arbiter. It is exercised inside the
serialized writer transaction rather than preceded by a check in client or
process memory. Independently linked `workflow_command` runs do not participate
in that index.

Composite foreign keys and triggers require the input entry, run link, response
entry, and notice entry to belong to the same console. The input must be a
`user_input` and the linked run relationship must be `chat_turn` sourced by
that input. A response must be `assistant_output` carrying the turn's
`response_commit_key`; a notice must be `daemon_notice` carrying its
`terminal_notice_commit_key`. The two keys are distinct and each is unique per
session.

Active turns have no response, notice, or completion time. A `completed` turn
has exactly one response and a completion time. A `failed` or `cancelled` turn
has no response, has a completion time, and may have at most one terminal
notice. Terminal rows are immutable. The authoritative workflow and committed
entries cause projection transitions in the same repository transaction; the
schema does not infer run state asynchronously.

#### `agent_context_snapshots`

| Column | Meaning |
|---|---|
| `id` | Canonical UUIDv7 snapshot identifier |
| `context_kind` | `interactive_turn` or console-linked `workflow_run` |
| `console_session_id`, `turn_id`, `run_id`, `activity_id` | Authorized console-to-`agent.run` lineage; turn is present only for interactive context and activity is unique |
| `workflow_input_sha256` | Exact authoritative activity-input digest for workflow context; null for interactive context |
| `model_profile` | Frozen logical model-routing profile |
| `compiler_name`, `compiler_version`, `tokenizer_version` | Frozen deterministic compiler and estimator contract |
| `maximum_entries`, `maximum_bytes`, `maximum_tokens` | Per-turn selection ceilings |
| `selected_entry_count`, `selected_bytes`, `selected_tokens` | Exact bounded selection usage |
| `truncated` | Whether older eligible history was omitted |
| `snapshot_sha256` | SHA-256 of the canonical metadata and ordered authority-reference manifest |
| `created_at` | First successful compilation time |

One immutable row is recorded per durable `agent.run` activity. Interactive
authorization proves that the principal owns `console_session_id`, that
`turn_id` belongs to it, and that `activity_id` is the frozen chat agent command
for the turn's `run_id`. The interactive compiler selects a contiguous newest suffix of
committed `user_input` and `assistant_output` entries no later than the turn's
input, always includes that current input, and renders the result in increasing
session sequence. Byte limits count the exact canonical rendered JSON and the
version-1 token estimate is `ceil(bytes / 4)`.

Workflow context instead requires an exact `workflow_command` run link whose
source is a same-session `command_request`, the authenticated console owner,
and the reserved builtin definition identity, version, exact Lua source bytes,
source digest, plus `workflow.agent.run` activity on that linked run. It freezes
the activity input's SHA-256 and canonical `context` array, has no turn or
snapshot-entry children, and re-verifies the definition, source, input, and
lowered limits on every replay. A stored official source digest paired with
different Lua bytes is not authoritative.

#### `agent_context_snapshot_entries`

| Column | Meaning |
|---|---|
| `snapshot_id`, `ordinal` | Owning snapshot and stable prompt order |
| `entry_id`, `sequence`, `kind` | Authoritative committed console-entry identity and ordering evidence |
| `content_sha256` | Digest of the exact authoritative `content_json` bytes |

These immutable rows deliberately do not copy transcript content. Replay reads
content from authorized `console_entries`, verifies identity, sequence, kind,
per-entry hash, aggregate usage, and `snapshot_sha256`, and fails closed if any
source is missing or changed. This context preparation seam feeds the
implemented chat-owned `agent_sessions` and bounded provider loop. Generalized
`prompt_snapshots` remain design-only.

The shipped REPL and TUI persist no client cursor, draft input, focus, scroll,
completion, or terminal-layout rows. On attach they reconstruct the authorized
projection from `console_sessions.last_entry_sequence`, ordered
`console_entries`, `console_turns`, and `console_run_links`; run status remains
authoritative in ordinary workflow rows and events. Consequently detaching
either client cannot close a session, cancel a run, or discard a committed
entry. `centurion repl --session <id>` and `centurion tui --session <id>`
exercise the same repository and request-ledger invariants; their presentation
state is ephemeral by design.

### Activities

#### `activities`

| Column | Meaning |
|---|---|
| `id` | Activity identifier |
| `run_id` | Scheduling workflow run |
| `command_key` | Stable replay identity |
| `activity_type` | Registered activity type |
| `effect_class` | `pure`, `idempotent`, `reconcilable`, `at_most_once`, or `unsafe` |
| `idempotency_key` | Key propagated to the external effect when supported |
| `reconciliation_policy_json` | Frozen reconciler and ambiguous-result policy |
| `late_result_policy_json` | Rules for results from expired lease generations |
| `status` | Activity lifecycle state |
| `input_json` | Canonical activity input |
| `input_sha256` | Replay comparison hash |
| `result_json` | Successful result |
| `error_json` | Latest classified error |
| `retry_policy_json` | Frozen retry policy |
| `timeout_at` | Overall activity deadline |
| `next_attempt_at` | Durable retry time |
| `lease_owner` | Current worker identity |
| `lease_expires_at` | Worker lease deadline |
| `heartbeat_at` | Latest heartbeat |
| `lease_generation` | Incremented for every worker ownership generation |
| `cancellation_generation` | Owning run cancellation fence captured at schedule time |
| `attempt_count` | Attempts started |
| `created_at`, `started_at`, `completed_at` | Lifecycle timestamps |
| `contract_id` | Pinned immutable implementation contract; null is the legacy builtin contract |

Constraints:

- Unique `(run_id, command_key)`.
- A completed activity result is immutable.
- `input_sha256` mismatch during replay is nondeterminism.
- Only conditional, atomic claims may move `pending` or retry-ready work to
  `running`.
- Claim, completion, retry, timer, and late-result mutations must match both
  the activity lease generation and the owning run cancellation generation.

The activity contract-reference column is implemented by migration 0024 and is
described with `activity_contracts` below. The activity cancellation-generation
column is implemented by migration 0009.
Existing lease generation continues to identify worker ownership; an activity
late-result policy cannot override a run cancellation-generation mismatch.

Activity status values:

```text
pending
running
waiting_retry
waiting_user
completed
failed
cancelled
abandoned
reconciliation_required
```

#### `activity_attempts`

| Column | Meaning |
|---|---|
| `id` | Attempt identifier |
| `activity_id` | Parent activity |
| `ordinal` | Monotonic attempt number |
| `worker_id` | Executing worker |
| `lease_generation` | Activity generation this worker claimed |
| `dispatch_state` | Whether external dispatch was attempted or acknowledged |
| `status` | Attempt outcome |
| `error_class`, `error_message` | Classified failure |
| `retry_after_at` | Provider or engine retry time |
| `started_at`, `heartbeat_at`, `completed_at` | Timing |

Unique `(activity_id, ordinal)`.

#### `run_resource_budgets` and `activity_attempt_resource_reservations`

Migration 0023 implements [ADR-0043](adr/0043-durable-run-resource-reservations.md). `run_resource_budgets` has one row per root run and owns the frozen non-secret policy fingerprint, legacy-unbounded marker, canonical input/result/evidence byte ceilings, activity-concurrency and attempt ceilings, absolute deadline, and settled usage counters. The root row is the only aggregate authority: child and continuation runs use its capacity and cannot create a second budget.

`activity_attempt_resource_reservations` is keyed by concrete `attempt_id` and records that attempt's root-run ID, reserved input/result/evidence bytes, status, actual usage, canonical completion evidence, and settlement time. `reserved` moves once to `settled` on fenced completion or classified safe failure; `uncertain` is retained after cancellation, lease loss, or ambiguous dispatch and only a reconciler may settle it. A settled row, its requested vector, and its evidence are immutable. The same-root trigger prevents an attempt from charging a different root.

The activity repository owns atomic claim-plus-reservation, fenced completion, failure settlement, uncertainty retention, and reconciliation. Activity input, result, and completion evidence must each be exact SQLite `json(...)` minified JSON before their UTF-8 BLOB lengths are charged; alternate whitespace spellings are refused rather than creating a different durable byte charge or idempotency identity. SQLite's canonicalization contract preserves object member order and numeric spellings, so callers must supply those bytes consistently. It keeps `used + reserved + uncertain + request` within every frozen ceiling and rejects a claim whose explicit or fallback result/evidence reservation is zero, so no effect is dispatched with capacity that cannot represent canonical terminal evidence. It reconstructs the aggregate from durable rows after restart. Extensions receive only the resulting projection and cannot widen it.

A root run that cannot reserve (its deadline passed, its attempt ceiling is spent, or its capacity is held) is that run's condition, not the host's. The claim excludes that root and moves on to the next eligible activity, and the refused activity stays `pending`. Only when every pending activity belongs to a run out of budget does the claim report `error_code::exhausted`. The activity worker reads that as nothing to dispatch rather than a fault, so one run's budget can never stop the supervisor (task 6938). A completion whose result or evidence exceeds its unsettled reservation is refused, and the worker records it as the activity's `result_exceeds_reservation` failure (task 6941).

#### `command_executions.model` and `transcript_staged_key` (migration 0037)

Migration 0037 (decision 1157, task 6605) adds what run inspection reads that the ledger did not yet hold:
- `model`: the model a provider launch ran with, when one was named;
- `transcript_staged_key`: the staged transcript's key. `transcript_artifact_id` stays reserved for a published artifact.

Process identity is deliberately not added. It lives in `activity_effect_records` (ADR-0045/0046), and `command_execution_repository::list_for_run` reads a launch's process group from its attempt's identity checkpoint, so recovery never has two answers.

#### `activity_attempt_resource_reservations.overran` (migration 0036)

Migration 0036 (decision 1154, task 6942) marks a byte reservation settled above what it reserved. A worker completion must still fit its reservation (task 6941 refuses one that does not). A proven outcome accepted by recovery describes an effect that already happened, so `accept_reconciled_outcome` settles its actual result and evidence size, charges the run budget in full, and sets `overran`, rather than refusing it or leaving the reservation `uncertain`. The default 0 describes every earlier settlement.

#### `command_executions.termination_unconfirmed` (migration 0035)

Migration 0035 implements [ADR-0072](adr/0072-unconfirmed-termination-keeps-lease.md). The flag (default 0) marks an ending whose force termination could not confirm the process group gone. The row keeps its real `terminal_class`, and `finish` records it without deleting the workspace lease; only `release_unconfirmed`, called by the survivor check, gives the lease back. A command that never started cannot carry it.

#### Token ceiling and `activity_attempt_token_reservations` (migration 0034)

Migration 0034 implements [ADR-0070](adr/0070-run-token-budget.md). `run_resource_budgets` gains `token_ceiling` (the frozen budget snapshot's optional `tokens` key, which is runtime policy's `token_limit`; NULL is unbounded, as for every earlier run) and `tokens_used`. The snapshot carries `tokens` only when a ceiling is set, so a run without one is frozen with the same six keys and fingerprint as before; the store accepts six keys, or seven with `tokens`, and fingerprints the real `token_limit`.

`activity_attempt_token_reservations` is keyed by `attempt_id` and records the root run, `tokens_reserved` (positive), `status` (`reserved`, `uncertain`, `settled`), and, once settled, `tokens_used`, `basis` (`reported`: the vendor's usage from a trusted terminal object; `reserved_maximum`: no usage and the process group known gone), `overran` (a reported total above the reservation, charged in full), canonical settlement evidence, and `settled_at`. It is separate from the byte reservations because tokens settle when the provider handler reads the terminal object and may stay uncertain after the byte row settles, which that table's fence forbids touching. The same-root and settlement-fence triggers mirror 0023's.

The provider handler reserves `limits.token_limit`, or the ceiling divided by the activity-concurrency ceiling, only while `tokens_used` plus every unsettled reservation plus the request fits the ceiling; a refusal writes nothing. Settlement happens exactly once and adds `tokens_used` to the root budget; an identical repeat is a no-op.

#### `activity_contracts` (migration 0024 schema)

Migration 0024 implements [ADR-0044](adr/0044-persisted-activity-contract-references.md).
`activity_contracts` holds one immutable row per distinct frozen implementation
contract: owning namespace, activity name, contract version, the
`namespace.name@version` qualified name, input and result schema digests, result
nullability, effect class, the canonical sorted JSON array of required
capabilities, the live-instance ceiling, and the first admission time. The whole
tuple is unique, so recording an unchanged descriptor is idempotent and a
descriptor that changed any field becomes a separate contract row instead of
redefining the one an already-scheduled activity resolved. An update trigger
makes a recorded row immutable.

`activities.contract_id` references that table and is nullable by construction.
Null is the legacy builtin contract, which is exactly what every row written
before migration 0024 means; it is never a missing or unknown value. Insert
triggers require a pinned activity's `activity_type` to equal its contract's
qualified name and its `effect_class` to equal the contract's, and an update
trigger makes the reference itself immutable, so replay cannot silently adopt a
different contract.

Resolution is admission, not failure. A worker declares the contract rows it can
resolve exactly and the claim query skips every pinned activity outside that set,
so an activity whose implementation is absent is never claimed, leased,
dispatched, or failed — it waits for a host that has the implementation while
unrelated compatible runs proceed. `activity_repository::unavailable_contracts`
reports blocked contracts with their activity and run counts as a pure read.
Dispatch re-checks the recorded tuple after the claim and refuses before any
dispatch record or handler instance exists when it differs, when the contract row
is absent, or when a contract-bearing registration faces a legacy row.

The migration-0024 downgrade aborts while any contract row or pinned activity
exists, because an activity that resolved an extension contract cannot be
re-expressed as a legacy builtin row. A database whose activity history is
entirely legacy downgrades, reapplies, and retains every identity, reference, and
effect.

#### `activity_effect_records` (migration 0025 schema)

Migration 0025 implements [ADR-0045](adr/0045-fenced-durable-extension-evidence.md),
as superseded by [ADR-0046](adr/0046-effect-evidence-admission-and-outcome-identity.md).
`activity_effect_records` holds one immutable row per published effect
operation.

| Column | Meaning |
|---|---|
| `id` | Effect record identifier |
| `activity_id` | Owning logical activity |
| `attempt_id` | Concrete publishing attempt |
| `operation_key` | Caller-chosen key, unique within the attempt |
| `record_kind` | `intent`, `checkpoint`, or `evidence` |
| `content_json` | Canonical non-secret record content |
| `content_sha256` | Digest of the canonical content |
| `cancellation_generation` | Run cancellation fence observed at publication |
| `lease_generation` | Ownership fence observed at publication |
| `disposition` | `admitted`, or `documentary` for evidence on an obsolete fence |
| `terminal` | Whether this evidence proves the effect's final outcome |
| `process_pid`, `process_start_token`, `process_group` | Typed process identity, on a process-start checkpoint |
| `staged_object_key` | Runtime-owned staging this record references and retains |
| `published_at` | Durable commit time |

Identity is unique on `(attempt_id, operation_key)`. Publication is idempotent
on identity *and* content: republishing a key with the same kind, content, and
staging reference returns the committed row, and republishing it with any
different field is a conflict. Keys are attempt-scoped rather than
activity-scoped so a retry reusing the same logical key never inherits an
earlier attempt's intent.

**An attempt admits at most one operation.** A second admitted `intent` under a
different operation key in the same attempt is a conflict. Per-attempt
classification folds an admitted intent, any checkpoint, and any terminal row
across that attempt's rows, which describes a single operation only while this
rule holds; without it, one operation's terminal evidence would classify the
attempt `resolved` while another operation's effect stayed unaccounted for. A
handler needing two effects uses two attempts, or admits one composite
operation and describes its parts in `content_json`.

**No effect may start before its intent record commits.** That ordering rule is
what gives recovery negative knowledge: with no admitted `intent` for an
attempt, the effect provably never started. Every other durable signal here is
one-sided, so the intent record is the only construct that lets the runtime say
"nothing happened" and be right. The store enforces its observable half — a
`checkpoint` or `evidence` row is refused unless an admitted `intent` already
exists for that attempt.

The generation fence admits effects without suppressing evidence. A current
fence commits the row as `admitted`. An obsolete fence refuses an `intent` or
`checkpoint`, because an expired generation must not admit a new effect and a
checkpoint would assert ownership the publisher no longer holds. An obsolete
fence still commits `evidence`, as `documentary`: a worker whose lease expired
may hold the only knowledge of an effect that really ran, and discarding it
would make an executed effect look retryable. A `documentary` row changes no
activity status and creates no eligibility. Terminal acceptance stays separately
fenced on `lease_generation` in the completion transaction.

A terminal activity status — `completed`, `failed`, `cancelled`, or
`abandoned` — is obsolete for admission whatever the generations say, and
refuses an `intent` or `checkpoint` on the same grounds. `cancel` moves neither
generation, so without this a handler that outlived a direct activity cancel
would be told a brand-new effect is authorized on an activity nobody will accept
a result for. `evidence` still commits, because an effect that ran before the
cancel must stay visible. Row `disposition` remains derived from the generations
alone: it records whether the publisher still held the fence it believed it
held, while whether a row can change anything is decided by the acceptance path,
which admits only `reconciliation_required`.

**A `terminal` row's `content_json` is the activity result, bare.**
`accept_reconciled_outcome` stores it verbatim as `activities.result_json`, so a
workflow resuming from a reconciled acceptance observes exactly what a live
`complete` would have committed. A producer of terminal evidence never wraps the
result in an envelope; non-terminal evidence proves nothing about the effect and
is never read as a result.

`terminal` and the process columns are typed and constrained rather than
conventions inside `content_json`, because recovery must answer "is this outcome
proven?" and "is that process ours?" without interpreting caller-defined
content. `terminal` is valid only on `evidence`; the three process columns are
valid only on a `checkpoint` and are wholly present or wholly absent. Ownership
compares the pid, start token, process group, and operation key together: a bare
pid match is a reused identifier, and observing nothing at the recorded pid is
unknown rather than absent.

Recovery classifies each attempt as `no_effect_admitted` (retry is safe),
`ambiguous_start` (an intent committed and nothing followed — report ambiguity,
never absence), `unresolved` (checkpointed, outcome unproven), or `resolved`
(terminal evidence). An activity takes its most blocking attempt's
classification. Reconciliation reads these rows to discover an outcome and never
reruns the original effect to find one. The row it presents as proof is scoped
to an attempt classified `resolved` and prefers an `admitted` row over a
`documentary` one, matching what the durable acceptance path will accept: an
earlier documentary row must not mask genuine proof published later.

An unresolved failure — a real classified failure whose effect's outcome nobody
observed — parks the activity in `reconciliation_required` only where repeating
the effect is unsafe. `pure` and `idempotent` keep their frozen contract that
repetition is safe and are routed by the ordinary retry rules, exactly as
`recover_expired` returns one to `pending` on the identical durable shape; the
store re-derives the class from the activity row rather than trusting the
caller's flag. `not_dispatched` does not qualify as safe here, because an
admitted intent contradicts it.

Staging reclamation is reference-aware, not age-based:
`activity_repository::reclaimable_staged_objects` returns only candidates that
no record references, so output backing committed evidence stays readable long
after its attempt ended. Rows are immutable and are not deleted.

The migration-0025 downgrade aborts while any effect record exists, because an
attempt whose effect was durably recorded cannot be re-expressed as one that
recorded nothing. A database that never published a record downgrades,
reapplies, and keeps every row it had.

#### `durable_timers`

| Column | Meaning |
|---|---|
| `id` | Timer identifier |
| `activity_id` | Owning timer activity |
| `timer_type` | Registered timer behavior; initially `activity_retry` |
| `fire_at` | UTC deadline |
| `status` | `pending`, `fired`, or `cancelled` |
| `created_at`, `fired_at` | Creation and actual durable fire times |

Timers are restored by querying pending rows on startup; no sleeping process is
the durable representation. Firing a retry timer and returning its
`waiting_retry` activity to `pending` occur in one transaction. Cancellation
marks a pending timer `cancelled` in the same transaction as its activity and
workflow event.

#### `activity_reconciliations`

| Column | Meaning |
|---|---|
| `id` | Reconciliation identifier |
| `activity_id`, `attempt_id` | Ambiguous activity and attempt |
| `ordinal` | Reconciliation attempt number |
| `reconciler_version` | Frozen activity reconciler implementation version |
| `status` | `running`, `effect_confirmed`, `effect_absent`, or `still_unknown` |
| `evidence_json` | Redacted external evidence and observed identifiers |
| `result_json` | Discovered activity result when confirmed |
| `started_at`, `completed_at` | Timing |

Only `effect_absent` permits a new activity dispatch. `still_unknown` preserves
the safe waiting state.

#### `schedules` (post-MVP compatibility model)

Schedules are first-class trigger definitions, separate from the runs they
create. Fields include stable name, workflow definition, input, trigger type and
configuration, enabled state, overlap policy, missed-run policy, coalescing
policy, last/next fire time, and timestamps. Initial trigger types may include
`once`, `cron`, and `interval`; webhook, repository, Planar, and filesystem
events can follow without changing workflow-run identity.

### Model registry and discovery

[ADR-0017](adr/0017-sqlite-model-registry-and-discovery-readiness.md) makes
SQLite the live authority for Centurion-owned capability trust, CLIProxyAPI
inventory evidence, and qualified route generations. Migration 0008 implements
these entities and adds all-or-none qualified provenance to model attempts.

#### `model_registry_entries`

| Column | Meaning |
|---|---|
| `id` | Stable registry-entry identifier |
| `provider`, `model` | Exact trusted route identity |
| `registry_generation`, `entry_version` | Versioned Centurion seed provenance |
| `endpoint_adapter` | Name from the daemon's compiled adapter allowlist |
| `streaming_chat`, `tool_calls`, `structured_output` | Executable feature booleans derived only from reviewed facts |
| `streaming_review`, `tool_calls_review`, `structured_output_review` | Immutable `not_reviewed`, `supported`, or `unsupported` evidence; false booleans never collapse the first and third states |
| `context_limit`, `output_limit` | Optional bounded trusted limits |
| `priority` | Stable fallback priority |
| `status` | `active` or `retired` |
| `chat_support_status` | Reviewed `supported` or `unsupported` classification |
| `interaction_mode` | Reviewed `text_chat` or `image` modality |
| `model_family` | Bounded stable display and compatibility family |
| `support_reason` | Stable redacted reviewed-classification reason |
| `seed_digest` | Canonical digest used for idempotent reconciliation |
| `created_at`, `retired_at` | Lifecycle timestamps |

Active entries are unique by `(registry_generation, provider, model)`. Seed
reconciliation may add a generation or retire an entry but cannot rewrite
provenance frozen into admitted work. Adapter names must resolve through the
compiled allowlist. Rows never contain URLs, credentials, executable code, or
operator-supplied adapters. The initial generation includes exact
`openai/gpt-5.4-mini`, adapter `openai-chat-completions-v1`, with streaming chat
enabled and an explicit stable priority.

Migration 0015 adds the reviewed support, modality, and three capability-review
columns with immutable seed triggers. The canonical seed digest binds both the
executable booleans and their tri-state reviewed evidence, so a fixed-generation
`not_reviewed` to `unsupported` change cannot replay as the same seed. At most
one active row exists for an exact `(provider, model)`;
the daemon derives a generation digest from the complete canonical reviewed
manifest and derives immutable entry UUIDs from that generation plus exact
identity/version. Reconciliation validates one complete, non-conflicting
generation and retires every previously active row omitted or superseded before
inserting its immutable replacement. Unsupported and image rows remain trusted
classifications but cannot enter a qualified route. The migration reconstructs
the table under deferred foreign-key checking so populated
`model_qualified_routes` children retain the same registry IDs in both
directions.

The command-neutral catalog repository projects the exact registry/discovery
union without collapsing related model names. List rows include reviewed
family, support/modality, capability tri-states, limits, priority, registry
generation/version, pin eligibility and reason, discovery identity and
qualification lineage, and current route-generation proof. Continuations bind
the complete catalog/refresh/registry/discovery boundary plus normalized
filters and ordering. Explain may additionally receive an authenticated console
scope; only its owner can receive current selection relevance and a bounded
history of frozen turn candidates. That history contains stable IDs, versions,
generations, and qualification hashes—not endpoint URLs, credentials, raw
provider failures, prompts, or response content. Unauthorized and missing
console scopes share the same not-found projection. List pages and exact-model
explanations both carry one shared snapshot envelope read under a single SQLite
snapshot transaction: current catalog revision/source and discovery lineage,
reviewed generation, latest refresh revision/outcome and attempt lineage,
last-successful inventory snapshot, and current readiness state/reason. Explain
therefore cannot discard or recompute the authority boundary of its projected
entry, including after a failed refresh or a later manifest-only revision.

#### `model_discovery_snapshots`

| Column | Meaning |
|---|---|
| `id` | Discovery-attempt identifier |
| `source` | `startup` or `manual` |
| `principal`, `request_id` | Authenticated idempotency lineage when manual |
| `status` | `running`, `succeeded`, or `failed` |
| `failure_class` | Stable redacted failure, when failed |
| `catalog_digest` | Canonical digest of an accepted bounded identity set |
| `discovered_count`, `qualified_count`, `unqualified_count` | Stable result counts |
| `started_at`, `completed_at` | Attempt timing |

Every attempt is retained. Raw provider errors, credentials, endpoint URLs,
and raw catalog documents are not stored. A failed snapshot has no discovery
entries or route generation and cannot be active.

#### `model_discovery_entries`

| Column | Meaning |
|---|---|
| `snapshot_id`, `ordinal` | Owning successful snapshot and stable catalog order |
| `provider`, `model` | Exact bounded discovered identity |
| `qualification_status` | `qualified` or `unqualified` |
| `qualification_reason` | Stable bounded reason such as `unknown_model` |

Unique `(snapshot_id, provider, model)` rejects duplicate identity state.
Unknown models are persisted as unqualified inventory evidence and never
provide trusted capabilities.

#### `model_route_generations`

| Column | Meaning |
|---|---|
| `id` | Qualified-generation identifier |
| `snapshot_id` | Unique successful discovery snapshot |
| `registry_generation` | Exact registry generation intersected |
| `qualification_version` | Canonical algorithm/version |
| `qualification_set_digest` | Digest of the complete ordered route set |
| `active` | Whether this is the single admission generation |
| `created_at`, `activated_at` | Lifecycle timestamps |

Activation and deactivation occur in the same writer transaction as the
successful snapshot, entries, and qualification rows. At most one generation
is active. Admission reads that generation in one transaction. A later failed
refresh atomically clears the active admission marker without activating a
partial generation; the previous successful generation remains stored for
audit, not stale readiness.

#### `model_qualified_routes`

| Column | Meaning |
|---|---|
| `generation_id`, `ordinal` | Owning generation and deterministic route order |
| `registry_entry_id` | Exact trusted capability entry |
| `discovery_entry_ordinal` | Exact inventory evidence within the snapshot |
| `provider`, `model`, `endpoint_adapter` | Denormalized frozen route identity |
| `qualification_hash` | Canonical digest of identity and trusted provenance |

Unique `(generation_id, provider, model)` and `(generation_id, ordinal)` make
the set deterministic. `interactive.chat.default` orders qualified exact
`openai/gpt-5.4-mini` first, then registry priority, provider, and model. Tool
capability does not grant per-turn authority. `interactive.chat.turn` version 1
freezes an empty tool set and zero tool-call budget, while version 2 may freeze
only ADR-0020's exact selected read-tool snapshot within its eight-call ceiling.
Runtime compatibility is derived from the activity's owning run and immutable
definition row. The original version-1 activity shape without
`budget.max_duration_ms` uses its frozen 120-second default; no input field can
select a newer definition contract.

#### `console_model_selections`

Migration 0015 gives every durable console an append-only selection history.
The columns are UUIDv7 `id`, `console_session_id`, positive gap-free `revision`,
`mode` (`auto` or `pinned`), optional exact `provider`/`model`, optional
`selected_registry_entry_id`, the authorized `principal`, optional
`rpc_request_id`, and `created_at`. Auto rows require all pin columns to be
null; pinned rows require an active, reviewed, supported text-chat entry.
Unique `(console_session_id, revision)` plus the next-revision trigger fences
concurrent writers. Owner and request-ledger triggers prove the console,
principal, and mutation lineage. Existing and newly created consoles receive
revision 1 Auto atomically. Rows are never updated or deleted; a pin preserves
exact provider/model intent even after its mutation-time entry is superseded.

#### `console_turn_routing_snapshots` and `console_turn_route_candidates`

One immutable snapshot is unique beneath a `console_turn`. It freezes the exact
selection ID/revision/mode, active `route_generation_id`, routing-policy
version, candidate-set digest/count, and admission time. Auto requires at least
one candidate; pinned requires exactly one. Same-console selection lineage is
proved before insertion.

Candidates are keyed by `(routing_snapshot_id, ordinal)` with a canonical,
gap-free `1..N` order and copy the exact
qualified route, active supported text-chat registry
entry/version/generation, provider/model/adapter,
discovery snapshot, and qualification hash. Triggers prove that every copied
field agrees with the selected active generation and that a pinned candidate
matches its exact selected identity. Unique snapshot/provider/model prevents
identity duplication. The repository inserts the snapshot and complete ordered
set in one writer transaction. That transaction rechecks the active route
generation and candidate registry authority, derives and compares the canonical
digest, and rejects reordered or gapped ordinals before commit; no later
selection or refresh can reinterpret
them.

#### `model_catalog_revisions`

The integer `sequence` is the durable monotonic watch cursor. Each row records
`source_kind` (`manifest_reconciled`, `refresh_succeeded`, or
`refresh_failed`), trusted registry generation, nullable discovery and route
generation lineage, stable readiness/reason codes, and commit time.
Manifest-only rows require null discovery and route lineage; successful refresh
rows require both; failed refresh rows require discovery lineage and no active
route. Each manifest change or terminal refresh appends its revision in the
same transaction as authority state. Notifications are post-commit wake-up
hints: readers replay `where sequence > :cursor order by sequence` before
crossing to live delivery. Failed refreshes leave the last successful inventory
queryable as stale evidence while clearing executable readiness. Catalog pages
bind the current catalog revision/source/discovery lineage, current refresh
outcome/revision/attempt lineage, reviewed generation, last-success inventory
snapshot, readiness state/reason, normalized provider/state filters, and
provider/model ordering into length-prefixed continuation tokens. A later
manifest-only revision does not clear a prior failed-refresh stale marker;
retired identities remain projected for audit.

Selection failures whose result is deterministic after ledger admission
(authorization/not-found, closed console, stale revision, and nonselectable
identity) complete the `rpc_requests` row as a stable redacted failure in the
same transaction. Exact retries, including after restart, return that stored
classification and message before reevaluating mutable console or registry
state; incompatible reuse of the principal-scoped request ID remains a conflict.

The routing candidate digest is SHA-256 over the candidate count followed by
every candidate in ordinal order. Each decimal numeric value and each text field
is serialized as `<byte-length>:<value>` in schema-column order. The repository
computes and compares this digest inside the snapshot writer transaction and
verifies it again when reading the complete ordered set.

Selections, routing snapshots/candidates, and catalog revisions have no
automatic pruning in this slice. Recovery inspection uses:

```sql
select * from console_model_selections
where console_session_id = :console order by revision;
select * from console_turn_route_candidates
where routing_snapshot_id = :snapshot order by ordinal;
select * from model_catalog_revisions
where sequence > :cursor order by sequence limit :bounded_limit;
pragma foreign_key_check;
```

### Agent sessions

#### `agent_sessions`

| Column | Meaning |
|---|---|
| `id` | Logical agent-session identifier |
| `run_id` | Owning workflow run |
| `activity_id` | Owning `agent.run` activity; unique |
| `parent_session_id` | Orchestrator or previous related session |
| `role` | Planner, orchestrator, coder, reviewer, or custom role |
| `model_profile` | Requested logical routing profile |
| `status` | Logical session state |
| `objective` | Human-readable assignment |
| `response_schema_json` | Required structured terminal response |
| `checkpoint_json` | Latest provider-neutral checkpoint |
| `next_action` | Concise resume instruction |
| `workspace_id` | Optional workspace association |
| `started_at`, `checkpointed_at`, `completed_at` | Lifecycle timestamps |

Migration 0007 implements the chat-owned subset now justified by the durable
`agent.run` and context-compilation seams: `id`, `run_id`, unique `activity_id`,
unique `context_snapshot_id`, `model_profile`, status, frozen maximum attempt
and token budgets, a stable redacted terminal code, and lifecycle timestamps.
The activity, run, context snapshot, and profile must agree. Terminal sessions
are immutable. Session identity, activity/run/context lineage, model profile,
frozen attempt/token ceilings, and start time cannot change while the session
is running; only the documented lifecycle fields may advance. Objective,
response-schema, checkpoint, workspace, and parent session fields remain
design-only until their runtime owners land.

Model failover does not create a new `agent_sessions` row. It creates another
`model_attempts` row under the same logical session.

For `interactive.chat.turn` version 1, the authoritative workflow input also
freezes the sorted capability-qualified route list, logical profile, empty
authorized tool-capability list, and zero tool-call ceiling before admission.
Recovery therefore continues the recorded candidate order rather than
re-reading a changed provider catalog. The concrete chosen route remains in
`model_attempts` as execution evidence.

Version 2 uses distinct definition ID
`00000000-0000-7000-8000-0000000000c3`, retains the same Lua command sequence,
and freezes `filesystem.workspace.read` with an eight-call ceiling before
admission. Version 1 remains under ID
`00000000-0000-7000-8000-0000000000c1`; existing runs retain that definition
and cannot acquire version-2 authority during replay. Startup verifies both
exact immutable definition rows and fails closed on either mismatch.

Generalized new chat runs select immutable version 3 under definition ID
`00000000-0000-7000-8000-0000000000c4`; console-bound workflow agents select
immutable version 2 under ID `00000000-0000-7000-8000-0000000000c5`. Their
policies and daemon-owned inputs carry `agent_turn_record_version = 2`.
Admission commits the agent session, exact empty/read-tool snapshot, one
`agent_turns` row, and its input checkpoint in the same writer transaction.
The checkpoint cites the context snapshot and accepted entry references and
binds definition/version plus policy digest, exact frozen route candidates and
adapter requirements, and tool-snapshot identity/digest. Its remaining budget
equals the turn's attempt, token, tool-call, wall-time, and fallback budget.
Workflow-agent version 2 owns the distinct `workflow.agent.default` model
profile. Its daemon-owned command admission freezes ordered candidates directly
from that profile and qualified generation, independently of the console's
current Auto/pinned selection. Legacy chat versions 1/2 and workflow-agent
version 1 never synthesize these children, including during recovery after
upgrade.

#### `model_attempts`

| Column | Meaning |
|---|---|
| `id` | Concrete model-attempt identifier |
| `session_id` | Logical agent session |
| `ordinal` | Attempt ordering |
| `provider` | Resolved provider |
| `model` | Resolved concrete model |
| `model_family` | Family used for diversity constraints |
| `endpoint_adapter` | Protocol adapter used |
| `registry_entry_version` | Frozen trusted entry version |
| `registry_generation` | Frozen trusted registry generation |
| `discovery_snapshot_id` | Frozen successful inventory snapshot |
| `qualification_hash` | Canonical qualified-route provenance digest |
| `prompt_adapter_version` | Provider prompt adapter version |
| `tokenizer_version` | Token counting implementation/version |
| `tool_schema_version` | Tool representation version |
| `routing_reason_json` | Candidate scoring and failover reason |
| `provider_request_id` | Provider/CLIProxy request correlation |
| `provider_session_id` | Optional resumable provider session |
| `status` | Attempt state/outcome |
| `error_class`, `error_message` | Classified failure |
| `retry_after_at` | Rate-limit retry time |
| `started_at`, `completed_at` | Timing |

Unique `(session_id, ordinal)`.

Migration 0007 implements the concrete identity, gap-free ordinal, provider,
model, endpoint adapter, controlled initial/retry/failover/repair reason,
status, stable failure class, provider request correlation, and timestamps.
Attempt identity, owning session, ordinal, route, routing reason, and start time
are frozen from insertion even before the attempt becomes terminal; only
provider correlation and terminal lifecycle fields may advance.
Migration 0008 freezes the ADR-0017 provenance columns at insertion with the
existing route identity. Rows created before migration 0008 retain null
provenance, while registry-admitted rows supply all four fields and must match a
persisted qualified route. Richer scoring evidence remains design-only.

Migration 0015 adds nullable `turn_routing_snapshot_id` and
`turn_route_candidate_ordinal`. Existing and workflow-owned attempts may leave
both null. Interactive attempts supply both or neither, and the insert trigger
requires their route and all registry/discovery/qualification provenance to
equal the frozen candidate.

Migration 0016 adds `record_version` plus nullable `turn_id`, continuation
ordinal, input-checkpoint ID, and immutable adapter-snapshot ID. Version-1 rows
retain the legacy shape and leave all four fields null. Version-2 rows supply
the complete tuple; triggers bind the checkpoint to the same turn and freeze
every generalized lineage field.

All primary identifiers introduced by migration 0007 (`agent_sessions`,
`model_attempts`, `model_effects`, and `model_usage`) are canonical lowercase
UUIDv7 text enforced by SQLite, consistently with the database-wide identifier
rule. Foreign-key lineage therefore cannot introduce an alternate identifier
representation.

Attempt states include `running`, `completed`, `rate_limited`, `unavailable`,
`invalid_response`, `failed`, and `cancelled`.

#### `agent_turns` (migration 0016 schema)

| Column | Meaning |
|---|---|
| `id`, `session_id`, `ordinal` | Logical turn identity and gap-free order within its session |
| Owning activity/console lineage | Authoritative input and publication boundary |
| `status`, `generation` | Generation-fenced lifecycle state |
| Initial/current checkpoint IDs | Append-only provider-neutral recovery boundary |
| Frozen budget JSON/hash | One global attempt, token, tool, wall-time, and fallback authority |
| Accepted response digest/reference | Present only for the authoritative complete response |
| Failure class and cancellation/deadline evidence | Classified terminal outcome |
| `created_at`, `updated_at`, `completed_at` | Lifecycle timestamps |

Unique `(session_id, ordinal)`. States are `prepared`, `model_pending`,
`model_streaming`, `tool_calls_pending`, `tool_results_recorded`,
`response_complete`, `response_partial`, `response_ambiguous`, `failed`,
`cancelled`, and `deadline_exceeded`. Terminal states are immutable; only
`response_complete` can publish assistant content. Every transition is
conditional on the current turn, run-control, and cancellation generations.

#### `agent_turn_checkpoints` (migration 0016 schema)

| Column | Meaning |
|---|---|
| `id`, `turn_id`, `ordinal` | Immutable checkpoint identity and gap-free per-turn order |
| `kind` | `input`, `tool_results`, `handoff`, or `response` |
| Canonical checkpoint JSON | Provider-neutral accepted authority only |
| Content/source digests | Stable canonical content and cited-authority bindings |
| Context, entry, tool, and artifact references | Exact accepted source lineage |
| Remaining-budget JSON | Projection of the same frozen global ceiling |
| `created_at` | Append time |

Checkpoints are append-only and gap-free. Migration triggers reject malformed
reference arrays, nonterminal or foreign generalized tool calls, artifacts from
another run, and context lineage outside the owning session. Canonical digest
recomputation, accepted-entry classification, and higher-level content
exclusions remain repository validation rather than SQLite string inference.

Checkpoint JSON uses one closed record-version-2 schema per kind. Every kind
contains the exact `references` object (`artifacts`, `context`, `entries`, and
`tool_calls`) and `remaining_budget`; those arrays and their order must equal
the normalized reference columns, and the budget value must equal
`remaining_budget_json`. The kind-specific closed members are:

| Kind | Required payload members and bindings |
|---|---|
| `input` | Context, immutable definition, routing, and tool-snapshot authority; embedded context identity equals the sole context reference |
| `tool_results` | Current predecessor plus ordered accepted call identity, batch/position, canonical arguments and digest, exact terminal bytes/status and digest equal to the durable generalized calls; the embedded source-reference digest and remaining global-budget projection equal their normalized columns |
| `handoff` | Current predecessor, context capsule, ordinal-bound accepted entries/decisions, ordered terminal calls, ordered artifacts, and optional exact response-schema provenance |
| `response` | Current predecessor plus one accepted owning console-entry or activity-result reference and exact content digest |

Objects defined by these schemas are closed recursively; opaque canonical
objects such as context payload, routing authority, and remaining-budget values
retain their separately owned schemas. Append validation binds predecessor ID
and digest to the turn's current checkpoint before advancing it. Content SHA-256
covers the complete bound payload, while source-reference SHA-256 covers the
same canonical reference manifest embedded in that payload. Reopen and handoff
compilation revalidate these bytes and durable authorities rather than trusting
either representation independently.

#### `model_attempt_adapter_snapshots` (migrations 0016, 0019, and 0020 schema)

One immutable row per generalized attempt freezes the exact provider/model,
compiled adapter profile/version plus exact canonical manifest/hash, capability
JSON/hash, prompt compiler and tokenizer versions, exact canonical
tool-presentation JSON/hash, exact canonical bounded response-schema JSON/hash,
identity rules/hash, routing authority kind,
lineage/candidate ordinal, and input-checkpoint digest. `console_turn` authority
binds the migration-0015 routing snapshot; `workflow_profile` authority binds
the owning turn's immutable input-checkpoint candidates and leaves the
console-routing attempt columns null. Insert validation binds the row to the
attempt's exact version-2 turn, route candidate, provider/model and complete
registry/discovery/qualification provenance, adapter-snapshot ID, and
checkpoint digest; update and delete are rejected. Migration-0019 record
version 2 is required for every new generalized freeze. Migration 0020 moves
workflow-profile routing out of immutable migration 0016 and requires every new
version-2 source representation; the repository recomputes adapter,
capability, tool-presentation, response-schema, and identity SHA-256 values at
freeze and reopen. Existing rows preserve their record version, but any row
without all reconstructable sources cannot be reopened or handed off.
Provider-native session IDs remain optional same-route hints rather than
recovery authority.

#### `model_usage`

| Column | Meaning |
|---|---|
| `id` | Usage record identifier |
| `model_attempt_id` | Owning attempt |
| `request_ordinal` | Model request within the attempt |
| `input_tokens`, `output_tokens`, `cached_tokens` | Token accounting |
| `estimated_cost` | Optional configured cost estimate |
| `latency_ms` | Request latency |
| `created_at` | Record time |

Usage is append-only and drives budget consumption.

Authorized `GetAgentTurn` inspection projects each durable usage row under its
attempt and derives one checked aggregate over those rows. The aggregate uses
request ordinal zero, carries no provider payload or cost metadata, and is
available through the allowlisted `aggregate_usage` field-mask path after a
fresh database open.

Migration 0007 records one usage row for each terminal model effect, including
non-negative input, output, cached-token, and latency counters. Inspection sums
input plus output across ordered attempts and fails closed when the session's
frozen attempt or token ceiling is exceeded.

#### `model_effects` (implemented chat lineage seam)

| Column | Meaning |
|---|---|
| `id`, `attempt_id`, `ordinal` | Stable identity and gap-free request-effect order |
| `kind` | `request_dispatched`, `request_failed`, `response_complete`, or `response_ambiguous` |
| `provider_request_id` | Optional provider/proxy correlation identifier |
| `content_sha256` | Digest required only for a complete accepted response |
| `finish_reason`, `failure_class` | Mutually applicable provider-neutral terminal facts |
| `created_at` | Durable observation time |

Effects are append-only and deliberately exclude prompt text, response text,
reasoning, tool arguments/results, credentials, and raw provider errors.
Transcript content remains authoritative in `console_entries`; an activity
result remains authoritative at its activity boundary. These records explain
ordering and correlation without creating another content authority. A frozen
attempt rejected before dispatch may close with `request_failed` as its first
and only effect; dispatched attempts retain `request_dispatched` first and one
terminal effect second.

ADR-0015 permits a completed model-effect transaction to checkpoint the exact
final `agent.run` result in the owning activity's existing `result_json` before
the fenced activity completion advances its status and workflow. Thus a
`running` agent activity may have non-null `result_json`; recovery returns
those exact bytes without another provider dispatch. The generic fenced
activity-completion transaction preserves a non-null checkpoint and succeeds
only when the worker supplies byte-identical result bytes; a mismatch rolls
back without closing the activity attempt or advancing the workflow. A running
attempt with `request_dispatched` but no terminal effect is instead closed as
`response_ambiguous` and never replayed automatically.

### Prompt and conversation records

#### `prompt_snapshots`

| Column | Meaning |
|---|---|
| `id` | Snapshot identifier |
| `session_id` | Logical session |
| `ordinal` | Compilation order |
| `policy_text` | Effective runtime policy |
| `role_text` | Role instructions |
| `repository_instructions_json` | Paths, hashes, and content |
| `task_brief` | Workflow-authored assignment |
| `context_json` | Selected context records and artifacts |
| `tool_schema_json` | Tools exposed in this prompt |
| `response_schema_json` | Required response contract |
| `rendered_prompt` | Exact normalized prompt sent through the adapter |
| `token_estimate` | Preflight estimate |
| `content_sha256` | Reproducibility hash |
| `created_at` | Compilation time |

Unique `(session_id, ordinal)`.

#### `messages`

| Column | Meaning |
|---|---|
| `id` | Message identifier |
| `session_id` | Logical session |
| `model_attempt_id` | Producing/consuming attempt, if applicable |
| `sequence` | Logical session ordering |
| `role` | `system`, `developer`, `user`, `assistant`, or `tool` |
| `content_json` | Normalized multipart content |
| `finish_reason` | Provider-neutral completion reason |
| `content_sha256` | Deduplication/audit hash |
| `created_at` | Record time |

Unique `(session_id, sequence)`. Stream deltas are buffered; do not create one
row per token.

### Skills

#### `skill_snapshots`

| Column | Meaning |
|---|---|
| `id` | Snapshot identifier |
| `session_id` | Agent session using the skill |
| `skill_name` | Stable skill name |
| `source_path` | Source locator |
| `source_sha256` | Full instruction hash |
| `instructions` | Complete selected instruction content |
| `references_json` | Loaded reference locators and hashes |
| `trigger_reason` | Explicit or semantic trigger evidence |
| `loaded_at` | Load time |

Unique `(session_id, skill_name, source_sha256)`.

### Context plane

#### `context_records`

| Column | Meaning |
|---|---|
| `id` | Context record identifier |
| `run_id` | Owning run |
| `session_id` | Producing session, if any |
| `activity_id` | Producing activity, if any |
| `stage` | Workflow-defined stage |
| `kind` | Typed record kind |
| `status` | `active`, `consumed`, or `superseded` |
| `authority` | Instruction/data authority classification |
| `trust` | Trusted, project, retrieved, model-generated, or untrusted |
| `sensitivity` | Data-handling classification |
| `source_uri`, `source_revision` | Provenance and revision |
| `valid_from`, `valid_until` | Optional validity interval |
| `required` | Whether selection may omit the record |
| `body_json` | Structured record content |
| `token_estimate` | Context budgeting estimate |
| `tokenizer_version` | Model tokenizer used for the estimate |
| `content_sha256` | Integrity/deduplication hash |
| `created_at`, `consumed_at` | Lifecycle timestamps |

Kinds include `decision`, `finding`, `risk`, `artifact`, `followup`, `question`,
`summary`, and `capsule`.

#### `context_record_sources`

| Column | Meaning |
|---|---|
| `capsule_id` | A `context_records` row with kind `capsule` |
| `source_record_id` | Source record compiled into the capsule |
| `relationship` | `compiled`, `superseded`, or another controlled value |

Unique `(capsule_id, source_record_id)`. Source records are retained for audit.

### Tools and authorization

Migrations `0011_workspace_registry_tools`,
`0012_tool_call_retention_invariants`, and
`0013_agent_tool_snapshot_authority` create these canonical tables and their
SQLite invariants. Runtime reconciliation of the one compiled definition,
immutable snapshot persistence, exact snapshot admission, and typed logical
call/attempt operations are implemented.

#### `tool_definitions`

| Column | Meaning |
|---|---|
| `id`, `name`, `version` | Immutable compiled definition identity; version 1 names `workspace.read_file.v1` |
| `effect_class`, `capability` | `idempotent_read` and `filesystem.workspace.read` |
| `arguments_schema_json`, `result_schema_json` | Canonical bounded JSON schemas |
| `implementation_version`, `definition_sha256` | Executable/schema provenance verified at startup |
| `limits_json` | Startup-configured path, byte, result, call, continuation, deadline, and queue-admission ceilings |
| `created_at` | Reconciliation time |

Definition identity and hash are immutable. The initial registry contains no
second tool and no write-capable definition.

#### `agent_tool_snapshots`

| Column | Meaning |
|---|---|
| `id` | Immutable per-agent snapshot identity |
| `session_id` | Owning agent session; unique |
| `workspace_id`, `workspace_revision` | Explicit selected registered root and frozen revision |
| `workspace_grant_id`, `grant_revision` | Exact owner authorization evidence |
| `limits_json` | Effective limits, each no greater than the definition/operator ceiling |
| `snapshot_sha256` | Digest of ordered entries and authority evidence |
| `created_at` | Admission time |

Ordered snapshot entries freeze definition ID/version/hash and ordinal. An
eligible session receives exactly `workspace.read_file.v1`; a session without
the selected grant receives an empty snapshot. Interactive and workflow-started
agents use the same daemon-owned admission transaction: it resolves authority
from the immutable context snapshot's console, verifies the authenticated owner
and current active selection/grant revisions, re-verifies the owning run's
immutable definition and policy, and creates the logical session
and tool snapshot atomically. Interactive admission preserves its fail-closed
conflict on stale or mismatched selected authority. Workflow admission instead
freezes an empty immutable snapshot when a formerly selected authority was
released, revoked, expired, removed, or revision-drifted before admission;
later workspace changes cannot mutate an admitted snapshot. The registry exposes
snapshots read-only; no public repository API can attach caller-supplied grant
identity to an existing session. The insertion trigger independently requires
the session's immutable context-console owner to match the frozen grant
principal. Migration 0013 also prevents an empty snapshot from later gaining a
child and restricts a tool-bearing snapshot to the exact ordinal-one compiled
read definition beneath complete active authority, without changing the applied
0011 migration. Typed reads recompute the canonical aggregate digest and reject
any empty/exact shape, definition, principal lineage, or digest mismatch.
Retained `interactive.chat.turn` version 1 always takes the empty-snapshot path,
even when its console currently has valid selected workspace authority.

#### `agent_tool_snapshot_entries`

| Column | Meaning |
|---|---|
| `snapshot_id`, `ordinal` | Owning snapshot and stable presentation order |
| `tool_definition_id` | Exact immutable compiled definition |
| `definition_sha256` | Frozen definition/schema/implementation evidence |

Unique `(snapshot_id, ordinal)` and `(snapshot_id, tool_definition_id)` prevent
ordering drift and duplicate presentation. The 0013 insertion guard additionally
requires the only permitted child to belong to an authorized non-empty parent;
the immutable update/delete triggers remain the mutation fence afterward.

#### `tool_calls`

| Column | Meaning |
|---|---|
| `id` | Stable call identifier |
| `session_id` | Requesting agent session |
| `model_attempt_id` | Attempt that requested the call |
| `call_key` | Stable idempotency key within the session |
| `tool_definition_id`, `tool_snapshot_id` | Exact compiled definition and frozen presentation lineage |
| `tool_name` | Normalized registered name |
| `workspace_id`, `workspace_revision`, `workspace_grant_id`, `grant_revision` | Selected root and exact authorization lineage |
| `effect_class` | Tool effect/idempotency classification |
| `capability` | Authorized granular capability |
| `status` | Call lifecycle state |
| `arguments_json` | Validated canonical arguments |
| `arguments_sha256` | Replay/idempotency hash |
| `generation` | Cancellation/completion fence |
| `provider_call_id` | Optional provider provenance, never logical identity |
| `dispatch_evidence_json` | Bounded dispatch generation and timing facts |
| `result_json` | Completed normalized result |
| `result_sha256` | Digest of the exact terminal result |
| `error_json` | Classified failure |
| `authorization_json` | Policy decision and approval reference |
| `reconciliation_policy_json` | Ambiguous-effect policy |
| `started_at`, `completed_at` | Timing |
| `retention_status`, `audit_hold` | Forward-only replay retention and explicit audit protection |

Unique `(session_id, call_key)`.

Migration 0016 adds `record_version`, `turn_id`, input-checkpoint ID, batch
ordinal, and stable batch position. Version-1 calls retain their current shape
with null generalized lineage. Version-2 calls require the complete tuple, the
same turn as their version-2 model attempt, and a checkpoint owned by that turn;
the tuple is immutable and `(turn_id, batch_ordinal, batch_position)` is unique.
The repository atomically admits a non-empty bounded batch only after validating
one turn/checkpoint/batch lineage, contiguous unique positions and call keys,
frozen definitions, live grants and run generations, and canonical arguments.
The runtime dispatches under the frozen bounded concurrency policy, records each
terminal result under live fences, waits for every member, and reconstructs the
continuation in stable position order. Exact terminal calls are reused without
repeating effects; any pre-admission member failure inserts no calls.

The accepted version-1 states are `tool_call_accepted`, `tool_pending`,
`tool_dispatched`, `tool_succeeded`, and `tool_failed`. Legal-transition
triggers, generation fencing, and terminal single-assignment prevent a provider
retry or late worker from creating or overwriting a logical result.
Migration 0012 permits same-state updates only so terminal calls can advance
`retained` → `archive_eligible` → `archived` or change an audit hold. Retention
cannot advance for a live agent session or owning/root workflow run or while
held, cannot move backward, and the hold cannot change after archival.

#### `tool_call_attempts`

Tracks bounded dispatch/reconciliation attempts separately from the logical
tool call. It contains ordinal, captured call generation, dispatch state,
worker, bounded redacted evidence, stable outcome/error, and start/completion
times. Version 1 does not automatically create a second attempt after recorded
dispatch without terminal commitment; that state is ambiguous and fails
closed.

### Workspaces and artifacts

Migration `0011_workspace_registry_tools` creates these workspace, grant, and
selection rows. Typed repository operations use short writer transactions for
exact registration replay, owner-filtered reads, selection/release, and legal
lifecycle transitions.

#### `workspaces`

| Column | Meaning |
|---|---|
| `id` | Workspace identifier |
| `run_id` | Optional owning root or child run for checkout/worktree compatibility |
| `kind` | `registered_root`, `checkout`, or `worktree` |
| `workspace_key` | Stable server-side selector used by remote clients |
| `canonical_host_path` | Operator-approved host root; sensitive and omitted from safe projections |
| `canonical_daemon_path` | Opened daemon-visible root; sensitive and omitted from safe projections |
| `mount_mode`, `registration_mode` | Process visibility and host-native/installed ownership; not model authority |
| `revision` | Monotonic selection and active-turn fence |
| `repository_origin` | Registered repository identity/origin |
| `checkout_policy_json` | Clone/fetch/branch/worktree policy |
| `credential_refs_json` | Secret references, never resolved values |
| `artifact_policy_json` | Remote transfer and size policy |
| `branch` | Branch name, if applicable |
| `base_sha` | Starting revision |
| `head_sha` | Latest observed revision |
| `dirty` | Latest observed dirty state |
| `status` | `registering`, `active`, `unavailable`, `disabling`, or `disabled` for a registered root; checkout/worktree states remain compatible |
| `created_at`, `updated_at`, `released_at` | Lifecycle timestamps |

#### `workspace_grants`

| Column | Meaning |
|---|---|
| `id` | Grant identity used by selections and snapshots |
| `workspace_id` | Registered workspace |
| `principal` | Authenticated principal or group |
| `scopes_json` | Allowed operations; the initial model scope is exactly `filesystem.workspace.read` |
| `revision`, `status` | Frozen authorization generation and active/revoked lifecycle |
| `created_at`, `expires_at` | Grant lifetime |

Unique `(workspace_id, principal)` for active grants. Version 1 stores exactly
the canonical `filesystem.workspace.read` scope. Revocation advances the grant
revision. The stack's bounded removal compensation may reactivate the same
matching workspace/grant identity and advances both revisions again; ordinary
registration and client operations cannot rewrite its authority or scope.

#### `console_session_workspaces`

| Column | Meaning |
|---|---|
| `console_session_id` | Selected console; unique |
| `workspace_id`, `workspace_revision` | Explicit selected identity and exact revision |
| `workspace_grant_id`, `grant_revision` | Principal authorization proven at selection |
| `selected_at`, `released_at` | Selection lifecycle |

Selection never derives from cwd and cannot change while a console turn is
active. Insert/update triggers re-prove the console owner, active workspace and
grant, exact revisions, and unexpired grant. Removal rejects before registry or
mount mutation while an active selection depends on the workspace; releasing
that selection is itself fenced by an active turn. Closing an idle console
releases its current selection atomically with the session close so a completed
interactive lifecycle cannot permanently fence workspace removal.

#### `artifacts`

| Column | Meaning |
|---|---|
| `id` | Artifact identifier |
| `run_id` | Owning run |
| `session_id` | Producing session, if any |
| `workspace_id` | Related workspace, if any |
| `kind` | Diff, report, test result, document, log bundle, etc. |
| `title` | Human-readable title |
| `uri` | Confined path or external identifier |
| `git_sha` | Relevant Git revision |
| `content_sha256` | Integrity hash |
| `byte_size`, `media_type`, `storage_class`, `chunk_size` | Planned immutable published transfer contract under ADR-0032 |
| `inline_content` | Optional size-limited textual content |
| `metadata_json` | Typed metadata |
| `created_at` | Record time |

Large or binary artifact bodies remain on disk. Inline content has an explicit
size ceiling. Under ADR-0032, sensitive storage URIs remain daemon-private and
published size, chunk, and verified digest fields are immutable.

#### `artifact_uploads` (migration 0016 schema; `commit_object_key` added in migration 0021)

| Column | Meaning |
|---|---|
| `id`, principal, begin-request identity | Upload identity and authenticated replay lineage |
| Console/run and optional workspace lineage | Complete authorization authority |
| Declared kind, media type, size, and digest | Immutable admission declaration |
| Confined opaque temp-object key | Daemon-owned staging object, never a client path |
| `status`, `generation`, committed offset | Fenced staging and exact resume position |
| Fixed chunk size, terminal artifact ID | Transfer bounds and published result |
| `commit_object_key` | Pre-allocated published-object identity recorded at `committing`; the durable rename target reconciliation resolves |
| `created_at`, `updated_at`, `expires_at` | Staging lifecycle and bounded TTL |

States are `staging`, `committing`, `committed`, `aborted`, `expired`, and
`failed`. Authority and declaration fields are immutable; offsets advance only
after bytes are flushed and only under the current generation. Terminal state
is single-assignment, and only `committed` references exactly one immutable
artifact. Entering `committing` durably records `commit_object_key`, the
pre-allocated published-artifact identity the commit path renames the confined
staging object to outside the writer transaction; it is null in every other
state and equals `artifact_id` once committed. Startup reconciliation uses it to
finish an interrupted publication: it completes a rename that already occurred
(the published object verifies) or a rename that had not yet occurred (the fully
staged object still verifies), truncates uncommitted trailing bytes on a
`staging` object longer than its committed offset, and fails closed — never
guessing past missing evidence — on missing, short, symlinked, or replaced
staging/published evidence. Abort and expiry win a conditional generation fence
and then remove only the upload's owned temp object. Staging has no audit-hold
column and cannot receive one; reconciliation and expiry act only on
`staging`/`committing` rows and never delete a published (`committed`) artifact,
which stays governed by the `artifacts` retention and audit-hold policy.

Migration 0016 also creates the immutable published `artifacts` authority with
version, byte-size, media-type, storage-class, chunk-size, verified digest,
retention, and audit-hold fields. Upload declaration fields are immutable;
generation and committed offset cannot move backward, and a terminal upload
cannot be reassigned. The `artifact_repository` and `ArtifactService` handlers
implement authorized metadata reads, confined-staging flushing, generation-fenced
offset advance, digest/size verification, the out-of-transaction rename plus the
one-transaction metadata-and-terminal-outcome publication, and bounded download.
Startup reconciliation of the rename/transaction crash window (via
`artifact_repository::pending_uploads`/`fail_upload` and the service reconciler),
committed-offset resume across a daemon restart (a reconnecting client continues
exactly at the durable committed offset), and generation-fenced TTL expiry (via
`expire_staging`) are implemented; a published artifact stays governed by the
committed retention and audit-hold policy and is never deleted by staging cleanup.

#### `context_record_artifacts`

Many-to-many citation link between context records and artifacts.

#### `command_executions` (migration 0029 schema)

Migration 0029 records every command the supervisor of
[ADR-0058](adr/0058-workspace-execution-supervisor.md) ran, long after the
process itself is gone. It answers *what did this host run, under whose policy,
and how did it end* — a question about the past, which is why it is a durable
append-only ledger rather than runtime state.

| Column | Meaning |
|---|---|
| `id` | Execution identifier |
| `activity_id`, `attempt_id` | Owning activity and the concrete attempt that ran it |
| `workspace_id` | Workspace the command ran in, when it ran in one |
| `kind` | `command` or `provider_agent`; ceilings and network posture are chosen per kind |
| `policy_entry_name`, `policy_digest` | The `command_policies` revision this command was admitted under (migration 0031) |
| `executable_path` | Absolute executable, never a searched name |
| `argument_digest` | Digest of the canonical argument vector — never the arguments |
| `intent_operation_key` | The `activity_effect_records` intent this execution was admitted under |
| `terminal_class` | `completed`, `failed`, `timed_out`, `spawn_failed`, `workspace_busy`, or `cancelled`; NULL while the command is still running |
| `exit_status`, `termination_signal` | How a child that actually ran ended |
| `transcript_artifact_id` | Staged transcript, when output was captured |
| `usage_json` | Provider-reported usage, for `provider_agent` rows |
| `network_access` | `none` or `outbound`: the posture this command was ADMITTED under (migration 0030) |
| `standard_output_bytes`, `standard_error_bytes` | Bytes KEPT per stream (migration 0032) |
| `output_truncated`, `error_truncated` | Whether each stream hit its ceiling (migration 0032) |
| `recovery_resolution`, `recovery_resolved_at` | What a reconciler concluded, and when; NULL until one looks (migration 0032) |
| `started_at`, `completed_at` | Epoch-millisecond lifecycle timestamps |

**Arguments are never stored, only their digest.** An argument tail can carry a
secret, which is the same reason the telemetry surface redacts it; a digest
still proves two executions ran the same vector without keeping the vector.

**Process identity is not duplicated here.** Whether an effect provably started,
and the typed process claim that proves it, live in `activity_effect_records`
(ADR-0045/0046). A second copy in this ledger would give recovery two answers
and no rule for choosing between them.

`spawn_failed` and `workspace_busy` mean no child ever existed, so a CHECK
refuses an exit status or signal beside either. The pairing is a constraint
rather than a convention so reconciliation can classify an outcome without
parsing, and so no reader ever meets a row whose two halves disagree.

**A running execution has no terminal class yet.** The row must exist before
its outcome does, because `workspace_execution_leases` references it, and
`terminal_class` is NULL until the outcome arrives rather than carrying a
placeholder — an execution interrupted by a crash and never finished must not
read as an ending somebody observed. `completed_at` is what separates the two
states, and a CHECK ties them together: a row carrying an outcome without a
completion time, or a completion time without an outcome, is neither running
nor over and is refused. A running row also carries no exit status and no
signal.

**`network_access` records authorization, not containment.** Host-native the
child runs as the daemon's uid in the daemon's network namespace, so `none`
means no network capability was declared or granted — NOT that the kernel would
stop the command opening a socket. Enforcement is policy-level here, exactly as
ADR-0058's pinned working directory is explicitly not a filesystem boundary.
The column answers "was this command supposed to reach the network", which is
what an audit needs; see [ADR-0062](adr/0062-command-network-posture.md).

`command` is network-off by default (Planar plan 983 task 5801) and
`provider_agent` declares `outbound`, naming the existing `network.outbound`
capability. The column defaults to `none` and is not nullable: a row written
without an explicit posture is one nobody authorized for the network, and NULL
would create an "unknown" third state that every reader would have to guess
about.

#### `command_policies` (migration 0031 schema)

Migration 0031 projects the validated startup command policy durably, so an
execution can say what the rules WERE when it ran rather than what they are
now. See [ADR-0065](adr/0065-projected-command-policy.md).

| Column | Meaning |
|---|---|
| `id` | Revision identifier |
| `entry_name` | Policy entry this is a revision of |
| `revision` | Monotonic within the entry; for humans, not identity |
| `digest` | Lowercase SHA-256 of the frozen content — this IS the identity |
| `content_json` | The frozen entry, readable without the configuration that produced it |
| `recorded_at` | When the revision was first projected |

A row is one revision, **immutable** once written: editing one in place would
rewrite the rules past executions were admitted under, which is the single
thing this table exists to prevent. Content decides identity, so re-projecting
an unchanged policy recovers the same row — a daemon restarting with unchanged
configuration must not invent revisions, or the number would count restarts
rather than changes. A changed policy under the same name becomes a new
revision and the earlier one stays readable.

**The reference migration 0029 promised is enforced by trigger.** SQLite cannot
add a foreign key to an existing table, so
`command_executions_require_a_projected_policy` refuses an execution naming a
revision nobody projected, and `command_policies_stay_while_referenced` refuses
to delete a revision that executions point at. The effect is what a REFERENCES
clause would have given.

**Truncation is recorded, not inferred.** A byte count sitting exactly at the
ceiling cannot be told from a command that happened to stop there, and one
stream can be cut while the other is whole — "the transcript is short" reads
very differently depending on which. Neither is answerable from the transcript,
which can be absent, expired, or truncated leaving no trace in the ledger.

**`recovery_resolution` uses reconciliation's own vocabulary**
(`effect_disposition`, ADR-0045/0046) rather than a second one. NULL means no
reconciler has looked yet, which is NOT `no_effect_admitted` — silence and a
proof that nothing started are different facts, and a reader conflating them
would act on a proof nobody made. `resolved` and `no_effect_admitted` are both
proofs and a trigger refuses to replace either; `unresolved` and
`ambiguous_start` are states of not knowing, so a later reconciler may improve
on them.

### Writing the ledger

`command_execution_repository` (`centurion.store`) owns both tables.

`begin` records the execution and takes the workspace lease in ONE
transaction, so a crash can never leave a lease without its execution row, or
an execution row that silently never took the lease it claims. When the
workspace lease is already held the command is not queued: it is recorded
terminal as `workspace_busy` and refused, and that refusal is durable rather
than something the caller must remember to write. A command with no workspace
takes no lease and is always admitted.

`finish` records the outcome and deletes the lease in ONE transaction. Release
is therefore structural rather than a discipline: there is a single terminal
path, and it cannot record an ending without giving the workspace back —
which is what makes "released on completion, deadline, cancellation and spawn
failure" true by construction. An outcome is recorded once; finishing an
already-terminal execution is refused with `invalid_state`.

Neither call waits. A caller wanting the frozen bounded wait retries `begin`
itself, because a store repository must not sleep while holding a connection.

#### `workspace_execution_leases` (migration 0029 schema)

Where the ledger above is about the past, this table is about the present: *is a
workspace busy right now*. `workspace_id` is the PRIMARY KEY, so exclusivity is
a property of the schema — a second holder cannot be inserted at all, and no
counter or advisory convention can drift out of agreement with it.

| Column | Meaning |
|---|---|
| `workspace_id` | Leased workspace; primary key, so one holder at most |
| `execution_id` | The execution holding it |
| `owning_attempt_id` | The attempt that owns the lease |
| `acquired_at` | When it was taken |
| `expires_at` | Advisory bound on a waiter, never an authorization to steal |

A command that cannot take the lease ends `workspace_busy`, which is terminal
and not retried by the supervisor: queueing it would turn a bounded wait into an
unbounded one. A daemon that dies holding a lease is resolved through the
`opaque_effect` reconciliation path keyed on `owning_attempt_id`, not by
inferring abandonment from `expires_at` — an expiry cannot distinguish a crashed
holder from a slow command, so it bounds how long a reader waits and nothing
more. The owner is an attempt rather than a `tool_calls` row because that table
admits exactly one `tool_name`, and a lease taken for a command could never name
a row in it.

### External integration sagas

#### `integration_operations`

| Column | Meaning |
|---|---|
| `id` | Durable integration operation identifier |
| `run_id`, `activity_id` | Owning workflow and activity |
| `system` | Registered external system, for example `planar` |
| `operation` | Typed external verb |
| `idempotency_key` | Stable external-operation key |
| `expected_state_json` | Preconditions observed before dispatch |
| `request_json`, `request_sha256` | Canonical external mutation |
| `status` | `pending_sync`, `synchronized`, `conflict`, or `reconciliation_required` |
| `external_ref` | External entity/operation identifier |
| `observed_state_json` | Latest reconciled external state |
| `result_json`, `error_json` | Terminal or diagnostic result |
| `attempt_count`, `next_attempt_at` | Retry scheduling |
| `created_at`, `completed_at` | Timing |

Unique `(system, idempotency_key)`. An integration worker never infers that a
timed-out mutation failed; it reconciles the external state first.

#### `integration_attempts`

Stores ordinal, dispatch acknowledgement, external request ID, error class,
response, reconciliation evidence, and lifecycle timestamps for each operation
attempt.

### User interactions

#### `interactions`

| Column | Meaning |
|---|---|
| `id` | Interaction identifier |
| `run_id` | Waiting run |
| `command_key` | Stable replay identity within the run |
| `activity_id` | Waiting activity, if any |
| `session_id` | Requesting agent session, if any |
| `interaction_version` | Versioned specification contract; initially `1` |
| `interaction_type` | `question`, `approval`, or `choice` |
| `status` | `pending`, `answered`, `expired`, or `cancelled` |
| `prompt` | User-facing prompt |
| `options_json` | Optional canonical choice array |
| `spec_json`, `spec_sha256` | Immutable canonical command input and integrity hash |
| `response_json`, `response_sha256` | Immutable canonical answered string and integrity hash |
| `requested_event_sequence` | Owning run's `interaction.requested` sequence |
| `terminal_event_sequence` | Owning run's answered/expired/cancelled sequence |
| `requested_at`, `resolved_at`, `expires_at` | Creation, terminal, and optional deadline timing |

The schema is fixed by
[ADR-0019](adr/0019-durable-workflow-interactions.md) and implemented by
migration 0010. It enforces unique `(run_id, command_key)`, one pending interaction per
run, unique request/terminal event sequences within a run, immutable
specification fields, and exact status-dependent response/timestamp presence.
Indexes on `(run_id, status, requested_at, id)`,
`(status, requested_at, id, run_id)`, and pending `(expires_at, id)` support
bounded console/run pages and expiry recovery. `workflow_events.interaction_id`
provides the same-run normalized event link.

`interaction_version = 1` bounds and canonicalizes question, approval, or
choice specifications. Answers are JSON string values: question accepts a
bounded non-empty string, approval accepts `approve` or `reject`, and choice
accepts exactly one frozen option. Answering, appending
`interaction.answered`, advancing the run cursor, making an eligible
`waiting_user` run `runnable`, and completing the authenticated request-ledger
outcome occur in one writer transaction. Expiry uses a conditional transaction;
ADR-0018 cancellation atomically cancels pending owned interactions.

### Protobuf RPC control plane

Protocol Buffers define the application and wire contract but do not replace the
normalized durable schema. RPC handlers map database entities to versioned
Protobuf messages. Opaque serialized messages are stored only when a feature
specifically requires preserving an unknown payload.

#### `rpc_requests`

| Column | Meaning |
|---|---|
| `id` | Internal integer request record identifier |
| `request_id` | Client-generated idempotency identifier |
| `principal` | Authenticated embedded, local, or remote principal |
| `api_version` | Protobuf package/API version |
| `service`, `method` | Fully qualified RPC operation |
| `request_sha256` | Canonical semantic request hash |
| `status` | `running`, `completed`, or `failed` |
| `response_type` | Protobuf response type name or durable entity reference kind |
| `response_ref` | Created/updated durable entity identifier, when applicable |
| `error_code`, `error_message` | Stable redacted error result |
| `created_at`, `completed_at` | Timing |

Unique `(principal, request_id)`. An identical retry returns the prior durable
result. A different API version, service, method, or request hash using the same
key is rejected. For the current unary `StartRun` operation, insertion of the
ledger decision, workflow run, initial event, and normalized completed outcome
(`response_type = centurion.v1.StartRunResponse`, `response_ref = run id`) is
one `begin immediate` transaction on the serialized SQLite writer path. A
matching replay reads that durable run reference without applying the mutation.
The request ID is not reused as a workflow-run or event identifier: the service
generates independent canonical UUIDv7 domain IDs, allowing different
principals to use the same idempotency key without colliding in domain tables.
Canonical validation, definition-lookup, and redacted repository failures are
stored as terminal `failed` rows on that same serialized writer path; matching
retries reconstruct the stored error and do not repeat definition lookup or
domain mutation. Malformed and non-canonical request UUIDs are included in
those durable deterministic failures. `google.protobuf.Struct` inputs containing
`NaN`, positive infinity, or negative infinity at any nesting depth are likewise
deterministic `invalid_argument` failures: the semantic request hash is computed
without Protobuf JSON conversion, one failed ledger row commits, and no run or
event row is created. Read-only inspection and event replay use scoped read
connections and never decide ledger admission.

#### `run_control_outcomes`

| Column | Meaning |
|---|---|
| `rpc_request_id` | Primary key and owning authenticated ledger row |
| `run_id`, `operation` | Controlled run and `pause`, `resume`, or `cancel` operation |
| Definition, lineage, input, policy, and budget columns | Exact immutable identity and request projection returned on first delivery |
| `run_status`, `event_sequence` | Exact first-delivery projection status and cursor |
| `result_json`, `error_json`, `auto_resume` | Exact first-delivery result and execution policy flags |
| `control_intent`, `control_generation` | First-delivery intent and monotonic generation |
| `control_origin_run_id`, `control_requested_at` | Propagation lineage at the decision boundary |
| `cancellation_generation` | First-delivery authoritative cancellation fence |
| `replay_count`, `resume_count` | First-delivery recovery counters |
| `achieved_state`, `quiesced` | Stable response classification flags |
| `started_at`, `suspended_at`, `completed_at`, `created_at`, `updated_at` | Complete first-delivery timestamp projection |

Migration 0009 stores this normalized snapshot in the same transaction as the
control mutation and completed `rpc_requests` row. An identical retry therefore
reconstructs the complete original normalized projection from this table alone,
even if later quiescence, resume, cancellation, or terminal completion has
changed the live run row.

#### `rpc_audit_entries`

| Column | Meaning |
|---|---|
| `id` | Audit entry identifier |
| `rpc_request_id` | Related idempotent request, if present |
| `principal` | Authenticated identity |
| `transport` | `embedded`, `grpc_in_process`, `unix`, or `tls` |
| `service`, `method` | Invoked operation |
| `target_kind`, `target_id` | Authorized resource |
| `authorization` | `allowed` or `denied` |
| `peer` | Redacted local or remote peer metadata |
| Canonical status and termination class | Bounded error, deadline/cancellation, or stream outcome |
| `created_at` | Decision time |

Read-only streaming calls may produce audit entries without `rpc_requests` rows.
Client event cursors are normally supplied on reconnect rather than persisted as
server-side session state. An optional named subscription feature can later add
a durable cursor table without changing event ordering.

ADR-0032 keeps connection-local stream queues and keepalives outside SQLite.
Run, console, and model sequences plus artifact offsets remain the sole durable
resume authority. The append-only write surface (`rpc_audit_repository`) and its
redacting recorder are implemented: the recorder reduces the principal to a
stable `sha256:`-prefixed reference and records only durable entity references,
so the persisted entry stores no payload, secret, certificate, credential,
canonical host path, or artifact bytes. Migration 0016 creates this append-only
table with a `record_version`, bounded canonical status code,
deadline/cancellation classes, and stream termination classification.

### Configuration and runtime ownership

#### `configuration_snapshots`

| Column | Meaning |
|---|---|
| `id` | Snapshot identifier |
| `scope_kind`, `scope_id` | Run, activity, session, or daemon scope |
| `effective_json` | Redacted effective non-secret configuration |
| `sources_json` | Source and precedence metadata |
| `secret_refs_json` | Secret references and versions, never values |
| `content_sha256` | Integrity/reproducibility hash |
| `created_at` | Snapshot time |

#### `daemon_instances`

| Column | Meaning |
|---|---|
| `id` | Daemon-instance identifier |
| `pid`, `host` | Local process identity |
| `version` | Engine/build version |
| `started_at`, `heartbeat_at`, `stopped_at` | Lifecycle timestamps |
| `status` | `starting`, `ready`, `draining`, `stopped`, or `abandoned` |

The database directory also uses an operating-system lock. This table is audit
and stale-instance evidence, not a substitute for the lock.

### Budgets

#### `budget_accounts`

Represents run-, child-workflow-, activity-, or session-level ceilings for model
calls, tokens, retries, failovers, wall time, and parallelism.

#### `budget_ledger`

Append-only reservations, consumptions, releases, and adjustments. Each entry
includes account, resource kind, amount, related activity/session/attempt, and
timestamp. Scheduling work reserves budget atomically; completion converts the
reservation to actual consumption or releases the unused amount.

Generated workflows may create narrower child accounts but cannot increase the
effective root ceiling.

### Structured logs

#### `log_entries`

| Column | Meaning |
|---|---|
| `id` | Log identifier |
| `run_id`, `activity_id`, `session_id`, `model_attempt_id` | Correlation keys |
| `level` | Controlled log level |
| `component` | Emitting subsystem |
| `message` | Redacted human-readable message |
| `fields_json` | Redacted structured fields |
| `created_at` | Log time |

Workflow events are state transitions; logs are diagnostics. A log entry must
not be required to reconstruct workflow state.

FTS5 indexes may be added for redacted log messages, normalized messages, and
context records. Search indexes are rebuildable projections, not authoritative
state.

## Transaction invariants

### Schedule a new workflow command

In one transaction:

1. Confirm the run is `running` and still owned by the evaluator.
2. Compare the expected next event sequence.
3. Insert the command event.
4. Insert the activity with unique `(run_id, command_key)`.
5. Reserve budget.
6. Move the run to the matching waiting state.
7. Commit before dispatch.

### Complete an activity

In one transaction:

1. Verify the active lease or accepted late-result policy.
2. Store the immutable result and terminal activity status.
3. Close the attempt and convert budget reservation to consumption.
4. Append the completion event.
5. Move the waiting run to `runnable` unless paused or cancelled.
6. Commit before waking the supervisor.

### Retry or fail over

In one transaction:

1. Close the failed attempt with a classified reason.
2. Append the failure/rate-limit event.
3. Consume the retry or failover budget.
4. Either create a durable timer, start the next model attempt, or terminally
   fail the activity.
5. Record the complete routing rationale.

### Reconcile an ambiguous activity

In one transaction, close the reconciliation attempt and apply exactly one
verdict. `effect_confirmed` commits the discovered result and wakes the run;
`effect_absent` moves the activity to retry-ready with a new lease generation;
`still_unknown` preserves `reconciliation_required` and records the evidence.
`effect_absent` is only reachable when `activity_effect_records` holds no
admitted intent for the attempt, or an authority proves absence independently; a
missing process-identity record is `still_unknown`, never `effect_absent`.
A late worker result is compared with the current generation and policy before
it can alter state.

### Tool execution

For `workspace.read_file.v1`, admission transactionally proves the session,
selected workspace/grant revisions, immutable tool snapshot, definition,
schema, limits, call key, and current generation before inserting the logical
call. A later short transaction records dispatch evidence. No transaction or
borrowed row crosses the filesystem operation.

Terminal commitment conditionally matches the captured generation and assigns
exactly one canonical result or deterministic error. It closes the attempt and
advances the call terminally in the same transaction before the result is
returned to the model. A crash before dispatch may resume pending work; a crash
after recorded dispatch without a terminal result is ambiguous and fails
closed in version 1. A committed terminal result is always reused byte-for-byte
and never replaced by a reread.

### User response

Under ADR-0019, one authenticated writer transaction admits or replays the
request ledger, reauthorizes selected-console lineage, verifies the optional
expected run sequence, requires a pending interaction and eligible
`waiting_user` run, validates the answer against the immutable specification,
stores the response and answered status, appends `interaction.answered`,
advances the run cursor, makes the run runnable, and completes the normalized
ledger outcome. Duplicate submissions return the recorded response when
identical and conflict when different. Delivery of a recorded failure first
reauthorizes the original principal against the selected console's current run
lineage; lost authorization returns the same non-leaking not-found projection
without changing the ledger. A fault before commit rolls back every part;
notification and supervisor wake occur only after commit.

### Idempotent RPC mutation

In one transaction:

1. Insert or read `(principal, request_id)`.
2. Reject a hash mismatch or return the prior completed result.
3. Apply the domain mutation through the same store operation used in-process.
4. Store the durable response reference and completed request status.
5. Commit before returning a successful Protobuf response.

### Admit a conversational console turn

In one non-suspending serialized writer transaction:

1. Insert or replay the authenticated `(principal, request_id)` ledger row.
2. Authorize the principal against the target `console_session` and require it
   to be `open`.
3. Insert the next `user_input` entry; its trigger advances the session cursor.
4. Create the ordinary workflow run and initial workflow history.
5. Insert the `chat_turn` run link and `console_turn`; the partial unique index
   atomically wins or rejects active-turn admission.
6. Complete the ledger row with the normalized entry, turn, and run outcome.
7. Commit before dispatching workflow execution or publishing a notification.

A uniqueness conflict from a different active turn rolls back the entry, run,
history, link, and ledger mutation together. A matching ledger replay creates
nothing and returns the existing identities. Blank input is a successful ledger
outcome with no console entry, turn, run, link, or cursor advance.

### Commit a console response

In one writer transaction, verify the turn/run relationship and stable response
commit key, insert the next `assistant_output` entry if the key is absent, set
the turn's `response_entry_id`, and move the turn to `completed`. A matching
replay returns the existing entry. Existing content under the same key with a
different semantic result is an invariant conflict. A failed or cancelled run
uses the distinct terminal-notice key to append at most one `daemon_notice` and
converge the terminal projection. That projection transaction reads the
authoritative workflow-run status itself and rejects a caller-declared terminal
outcome that does not match it; partial model output is never inserted. This is
the response-side seam used by startup repair and continuous daemon execution.

The builtin `console.response.commit` activity additionally proves in that same
transaction that its own durable input is the exact result of the completed
`interactive.chat.turn.agent`/`agent.run` activity on the authoritative run.
Its version-1 input names the turn, console, run, agent activity, response commit
key, agent session, concrete model attempt, and final model-effect record. The
model terminal transaction validates before checkpointing that the result JSON
cites the exact owning session, activity, attempt, and newly inserted effect,
and that both its cited digest and the SHA-256 of its canonical content equal
the effect's `content_sha256`. The response transaction re-proves those joins
through the completed logical session and upstream `agent.run`, requires the
attempt to be completed and the effect kind to be `response_complete`, and
requires its digest to equal the SHA-256 of the exact canonical assistant
content being appended. Before the first response insertion it also reads the
authoritative `workflow_runs.status` in the same writer transaction and
rejects terminal runs even when the console-turn projection has not caught up.
Streaming, partial, intermediate, cross-attempt, cross-session, ambiguous, and
late-after-terminal model effects fail before any entry is inserted. Worker
loss after this domain commit is safe: redelivery returns the exact committed
entry identity and sequence.

### Continue a workflow as new

In one transaction, validate a safe command boundary, create the successor run
with canonical continuation input and incremented history generation, append the
predecessor's `workflow.continued_as_new` event, link both rows, transfer or
reserve the remaining budget lineage, and mark the predecessor completed. Child
ownership and pending interactions must be resolved by the workflow's rollover
policy before this transaction.

### Dispatch an integration operation

Commit the `pending_sync` operation before calling the external system. On an
ambiguous response, transition to `reconciliation_required`; never create a new
mutation attempt until reconciliation proves absence. External acknowledgement
and the workflow wake-up commit together.

## Recovery queries

Startup begins with non-terminal workflow runs:

```sql
select id, status, auto_resume
from workflow_runs
where status not in ('completed', 'failed', 'cancelled', 'nondeterministic');
```

Normal evaluation admission selects runnable runs in stable order. The worker
claims a selected row with the existing optimistic transition operation, so a
concurrent or stale dispatcher cannot evaluate it twice:

```sql
select id, definition_id, last_event_sequence
from workflow_runs
where status = 'runnable'
order by created_at, id;
```

An evaluator does not insert command rows directly. It returns a typed command
decision containing the stable command key and frozen activity contract. The
workflow worker validates that decision and invokes the activity repository's
single scheduling transaction. Once committed, the run is
`waiting_activity`; therefore a crash after commit cannot cause evaluation to
emit a second command. Completion appends the result event and makes the run
`runnable`, at which point a new evaluator instance replays the recorded
command boundary. Scheduling a command and committing a terminal evaluator
decision each increment `replay_count`; interrupted coroutine frames do not.

The replay trace is compared against both ordered `activity.scheduled` events
and the referenced immutable activity projections. Event order establishes the
command sequence; the activity row supplies the complete frozen effect
contract. Any cardinality, ordering, identity, input, policy, effect-class, or
timeout mismatch commits `workflow.nondeterministic` and a terminal
`nondeterministic` run state without inserting another activity.

Expired activity leases:

```sql
select id, run_id, activity_type
from activities
where status = 'running'
  and lease_expires_at < :now;
```

Activities requiring effect reconciliation:

```sql
select id, run_id, activity_type, effect_class, lease_generation
from activities
where status = 'reconciliation_required';
```

Due timers and retries:

```sql
select id, activity_id
from durable_timers
where status = 'pending' and fire_at <= :now;

select id, run_id
from activities
where status = 'waiting_retry' and next_attempt_at <= :now;
```

Recovery modifies state through the same store operations used during normal
execution and appends explicit reconciliation events.

Before normal runnable admission, interaction recovery joins every pending row
to its owning run and `interaction.requested` event. Future/no-deadline rows
remain waiting. Due rows conditionally become `expired`, append exactly one
`interaction.expired`, and make an eligible `waiting_user` run runnable in the
same transaction. ADR-0018-controlled runs retain their control-owned release
behavior. Missing, duplicate, cross-run, or projection-conflicting interaction
lineage fails closed; terminal interactions are never reopened.

An interrupted `running` workflow is recovered through two ordinary optimistic
transitions: `running -> suspended` appends `workflow.suspended`, followed by
`suspended -> runnable` and `workflow.resumed` only when `auto_resume` is true.
The latter transition increments `resume_count`. A crash between the two leaves
a durable `suspended` row that the next startup can safely reconsider. Paused,
user-waiting, activity-waiting, retry-waiting, and terminal rows are never
promoted by this scan.

Before console service readiness, scan active `console_turns` and join their
same-session `console_run_links`, `workflow_runs`, response entries, and notice
entries. A committed response converges to `completed`; a non-terminal linked
run restores the derived active projection; and a terminal linked run without a
response converges to `failed` or `cancelled` with at most one entry under its
terminal-notice commitment key. Missing, cross-session, or conflicting lineage
is an invariant error. Recovery never reconstructs client connections,
notification buffers, coroutine frames, or partial model output.

For `agent.run`, lease recovery additionally inspects the redacted session
lineage. An authoritative rejection may consume the next frozen retry or
failover candidate. A completed effect with an activity-result checkpoint
resumes at activity completion without provider I/O. A dispatched attempt with
no terminal effect becomes an ambiguous terminal session; availability never
overrides the at-most-once dispatch decision.

Workspace/tool recovery must additionally scan
non-terminal `tool_calls`. Admitted pre-dispatch calls may become dispatchable;
recorded dispatch without a terminal result becomes an ambiguous failed-closed
outcome; and terminal calls supply their exact stored `result_json` to model
continuation. Recovery revalidates workspace and grant revisions for new work
without reopening or reauthorizing an already committed result.

## Retention and privacy

- Default database file permissions are user-only.
- Redaction occurs before persistence, not only when rendering CLI output.
- Prompt and transcript retention is independently configurable from workflow
  state and aggregate usage retention.
- Terminal runs may be archived into a versioned export before pruning.
- Pruning never removes rows required by a live run, a context capsule's
  provenance, or an audit-retention hold.
- Large stream chunks and verbose tool output may have shorter retention than
  final normalized messages and results.
- Successful workspace-read results are final normalized results containing
  workspace bytes. They remain byte-identical while referenced by a live
  run/session, replay lineage, export, or audit hold; no implicit pruning or
  reread may substitute for them. Logs, failures, and projections retain only
  the permitted redacted lineage.
- WAL checkpointing, incremental vacuum, backup, and integrity-check operations
  are explicit maintenance tasks with observable results.
- Disk-full, corruption, lock-timeout, WAL-limit, and partial-migration failures
  have classified errors and stop new effects before unrecorded progress.
- A `continue_as_new` predecessor cannot be pruned while its successor or root
  run remains under an applicable audit-retention policy.

## Schema evolution

Events and JSON payloads carry versioned shapes. Database migrations change
storage structure; event upcasters or compatibility readers handle older event
payloads. A workflow definition declares its minimum compatible engine version.

The project should prefer additive migrations early. State-machine changes need
explicit migration plans for existing non-terminal rows and replay fixtures from
older versions.
