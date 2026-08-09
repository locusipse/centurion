# SQLite Migrations

Reversible, sequential SQLite schema migrations for Centurion's durable state
live here. The layout follows the SQLx convention used by Pensum.

## Naming

Use zero-padded, monotonic versions with a descriptive name:

```text
migrations/
  0001_initial_schema.up.sql
  0001_initial_schema.down.sql
  0002_activity_reconciliation.up.sql
  0002_activity_reconciliation.down.sql
```

Create a pair with SQLx CLI:

```sh
sqlx migrate add --source migrations --reversible --sequential <name>
```

Apply, inspect, or revert migrations with:

```sh
sqlx migrate run --source migrations
sqlx migrate info --source migrations
sqlx migrate revert --source migrations
```

The database URL must select SQLite when invoking SQLx CLI.

## Rules

- Every version has exactly one `.up.sql` and one `.down.sql` file with the same
  zero-padded version and description.
- Up migrations apply in ascending version order.
- Revert applies the matching down migration for the latest applied version.
- The down migration reverses only its paired up migration and must work when it
  is the latest applied version.
- Each direction runs inside a transaction unless SQLite requires a documented
  exception.
- Applied migration contents are immutable. Correcting an applied schema uses a
  new reversible migration pair.
- Sequence gaps, checksum mismatches, missing pairs, and a missing applied file
  are errors.
- Both directions must be exercised by migration tests.
- A rebuild that renames under `pragma legacy_alter_table` (first used by
  `0023_grant_capability_sets`) renames without rewriting, so the stored DDL
  keeps the table name quoted — `CREATE TABLE "workspace_grants"` — where a
  table created directly under that name stores it unquoted. The difference is
  textual only; do not chase it as a phantom diff when comparing a rebuilt
  database against a freshly built reference.
- SQL uses the repository-root `.sqlfluff` policy: SQLite syntax, lowercase
  keywords and names, two-space indentation, and a 130-column maximum.
- End-of-line comments align within their statement. Prefer standalone `--`
  comments for schema intent, invariants, rollback constraints, or non-obvious
  SQLite behavior; do not narrate self-explanatory SQL.

Lint every migration from the repository root:

```sh
sqlfluff lint migrations/
```

At runtime, `centuriond --migrations <directory>` selects the directory to
load. When omitted, host and test builds use this source-tree directory; the
container image passes its packaged `/usr/share/centuriond/migrations` path.
SQLx-compatible migration metadata lives in the tool-owned `_sqlx_migrations`
table and records applied version, description, SHA-384 checksum, success, and
execution time. The daemon's built-in `centurion.store` runner owns startup
migration and uses the same files, metadata schema, and checksum bytes as SQLx
CLI. Operators may still use `sqlx migrate info`, `run`, and `revert` directly
for inspection and deployment workflows.

## Current schema

`0001_workflow_core` introduces immutable workflow definitions, durable run
projections, and append-only ordered workflow events. Identifiers are canonical
UUIDv7 text, timestamps are Unix epoch milliseconds, and JSON columns are
validated by SQLite constraints.

`0002_activities` adds logical activities, concrete attempts, retry timestamps,
worker leases, heartbeats, monotonic lease generations, dispatch state, and the
indexes required for ready-work and expired-lease scans.

`0003_durable_timers` adds restart-safe activity retry timers, a due-work index,
one-pending-timer enforcement per activity, and immutable fired/cancelled timer
outcomes.

`0004_rpc_requests` adds the durable authenticated request ledger, with one
idempotency namespace per opaque principal and normalized terminal outcomes.

`0005_console_sessions` adds durable operator console sessions, append-only
gap-free transcript entries, workflow-run links, single-active-turn admission,
and stable response/notice commitment keys. Its downgrade intentionally removes
all console transcript and projection data while preserving workflow runs and
the RPC request ledger.

`0006_agent_context_snapshots` adds immutable per-activity prompt-context
selection metadata and ordered content-hash lineage. Transcript content remains
authoritative only in `console_entries`; replay rehydrates and verifies it.

`0007_chat_agent_lineage` adds logical chat agent sessions, gap-free concrete
model-attempt ordering, append-only redacted model effects, and append-only
usage/latency accounting. It stores hashes and stable classifications rather
than prompt, response, reasoning, tool, credential, or raw-error content. Its
primary identifiers are canonical lowercase UUIDv7 text, and triggers freeze
session lineage/profile/budgets plus attempt lineage/route/ordinal/reason from
insertion while permitting only their documented lifecycle transitions.

`0008_model_registry_discovery` adds Centurion-owned trusted capability seeds,
bounded discovery attempts and catalog evidence, immutable qualification
generations, single-active-generation enforcement, and all-or-none frozen
registry/discovery provenance on new model attempts. Its downgrade removes only
that registry state and the additive attempt columns, preserving migration-0007
chat lineage.

`0009_run_control` adds durable pause/cancel intent and monotonic control and
cancellation generations to workflow runs, captures the owning cancellation
fence on activities (including backfill from legacy cancelled runs), and stores
the complete normalized first-delivery run-control projection keyed
to the authenticated RPC request ledger. Its indexes support stable owned-tree
propagation and startup recovery scans; its downgrade removes only these
additive control fields and outcomes.

`0010_interactions` adds the normalized version-1 question, approval, and choice
ledger, exact terminal-state checks, deterministic command and event-sequence
identity, one-pending-per-run enforcement, selected-console and expiry indexes,
and the same-run `workflow_events.interaction_id` link. Its downgrade removes
only the additive event link and interaction schema.

`0011_workspace_registry_tools` creates the canonical `workspaces` and
`workspace_grants` registry, explicit revision-fenced console selection,
compiled tool definitions, immutable ordered per-agent snapshots, and the
provider-neutral `tool_calls` / `tool_call_attempts` ledger. SQLite triggers
enforce owner authorization at selection, active-turn and active-selection
removal fences, monotonic revisions, legal lifecycle and call transitions,
terminal result single-assignment, and explicit retention/archive eligibility.
The installed stack compensation path may revision-advance a matching disabled
workspace and its revoked owner grant back to active after restoring its exact
mapping; identity, root, mount semantics, principal, and scope remain immutable.
Its downgrade removes only this new schema and preserves all 0010 and earlier
data. Schema presence alone does not advertise workspace-tool capability;
service, registry reconciliation, executor, and model-loop readiness remain
separate gates.

`0012_tool_call_retention_invariants` corrects the canonical tool-call
transition boundary so terminal calls can advance only their explicit
retention/audit lineage while result, identity, generation, and status remain
immutable. Retention advances forward from retained to archive-eligible to
archived only after the agent session and owning/root run are terminal, audit
holds fence advancement, and archived calls cannot acquire a new hold. Its
downgrade restores the original 0011 transition trigger without changing any
tool-call data.

`0013_agent_tool_snapshot_authority` adds an independent insertion guard that
requires a tool-bearing snapshot's workspace grant principal to match the owner
of the console session frozen through the agent context snapshot. A second guard
permits only the exact ordinal-one compiled read tool and only beneath a parent
with complete active workspace, grant, and context-owner authority; an empty
snapshot cannot gain a child row later. Its downgrade removes only these
auxiliary guards and restores the exact 0012 schema.

`0014_workflow_agent_context` makes the agent context kind explicit and adds
console-linked workflow context without weakening interactive lineage. Workflow
rows have no turn or entry children; they freeze the exact `agent.run` activity
input digest and require the owning run's authenticated `workflow_command`
console link. The checked runner validates the completed foreign-key graph and
clears SQLite's transient deferred-drop counter before committing its table
rebuild, preserving preexisting agent sessions and their descendants across
upgrade and downgrade. Its downgrade is deliberately refused while
workflow-context rows exist, avoiding silent loss of the new authority source.

`0015_trusted_model_console_selection` reconstructs the trusted registry with
reviewed chat-support, modality, family, stable-reason metadata, and immutable
`not_reviewed`/`supported`/`unsupported` facts for streaming, tool calls, and
structured output; adds
append-only per-console Auto/pinned selection revisions, immutable turn routing
snapshots and ordered candidates, durable model-catalog revision cursors, and
nullable interactive-attempt candidate provenance. Existing consoles backfill
revision 1 Auto. Console creation inserts the same default in its transaction;
explicit selection uses the authenticated request ledger and an expected
revision fence. Deterministic selection rejections complete and replay that
ledger row rather than rolling it back for later reevaluation. Manifest
reconciliation validates a complete generation and retires all omitted active
rows. Every committed refresh outcome appends a catalog revision in its
authority transaction. Failed refreshes
retain last-successful inventory for stale inspection but clear executable
readiness; manifest-only changes preserve that stale refresh outcome. Catalog
continuations bind revision, refresh, generation, inventory, normalized filters,
and ordering. Turn-route candidate digests use canonical length-prefixed fields
in canonical gap-free `1..N` ordinal order and are computed and verified inside
the repository writer transaction, which also fences the active route
generation and active supported text-chat registry rows.

Both directions use the checked deferred-foreign-key rebuild pattern for
`model_registry_entries`, preserving populated `model_qualified_routes` and
attempt descendants. The down migration removes only migration-0015 tables and
attempt columns, rebuilds the prior registry shape without changing stable
entry IDs, and preserves consoles, turns, attempts, discovery, qualification,
and earlier request-ledger history. Feature selection/routing/catalog audit rows
are intentionally unavailable after downgrade. Before commit the migration
runner requires `pragma_foreign_key_check` to be empty and clears SQLite's
transient deferred-drop counter. This slice never prunes selections, routing
snapshots/candidates, or catalog revisions automatically.

The prior schema has only capability booleans, so downgrade necessarily removes
the tri-state distinction. This mapping applies independently to
`streaming_review`, `tool_calls_review`, and `structured_output_review`: each
`supported` fact downgrades to legacy true and re-upgrades to `supported`, while
both `not_reviewed` and `unsupported` downgrade to legacy false and re-upgrade
to `not_reviewed`. Re-upgrade never invents `unsupported` review evidence. Immutable
entry IDs and the prior boolean execution behavior remain intact, while the
daemon's compiled reconciliation must append the reviewed generation again to
restore any explicit `unsupported` facts.

The migration-0015 runtime composition is implemented beyond schema presence:
the daemon exposes bounded catalog/explain, current-selection, mutation, and
watch services; interactive admission freezes Auto or one exact pin; attempts
consume only frozen candidates under the accepted fallback rules; and the REPL
and TUI picker use those same authorities. Credential-free host-native and
installed scenarios cover refresh, selection, fallback, pin blocking,
reconnect, and workflow-selection isolation. Those runtime gates do not change
the downgrade contract and do not close generalized workflow routing or
multi-tool turn work.

`0016_generalized_agent_turns` adds reversible logical-turn and append-only
checkpoint authority, immutable per-attempt adapter snapshots, and explicit
version-1/version-2 compatibility fields on model attempts and tool calls. It
binds adapter route authority to migration-0015 console snapshot/candidate
lineage. It also creates immutable artifact metadata, generation-fenced upload staging, and
append-only redacted RPC audit classifications. Legacy attempt/tool rows are
not backfilled or reinterpreted. Downgrade is refused while any generalized,
artifact, upload, or RPC-audit row exists; an empty migration can be reverted
and reapplied without changing the migration-0015 schema or data.

`0017_generalized_agent_admission_lineage` advances the workflow-context
insertion guard to accept either the exact legacy workflow-agent version 1 or
the exact generalized version 2 definition identity while preserving their
shared immutable source contract. Its downgrade restores the version-1-only
guard without rewriting existing context rows.

`0018_generalized_checkpoint_authority` replaces the checkpoint-reference
guard with owning console/run and accepted-entry classification checks, requires
completed generalized tool results, and restricts artifacts to the owning run
and optional agent session. Its downgrade restores the exact migration-0016
reference guard without changing checkpoint data.

`0019_adapter_response_schema_snapshot` versions immutable attempt-adapter
snapshots and adds bounded response-schema JSON. Existing digest-only rows are
recorded as legacy snapshot version 1 without invented schema authority; new
version-2 rows require schema JSON. The repository requires canonical JSON and
binds its exact SHA-256 at freeze and reopen. Downgrade preserves populated
version-1 rows but refuses while any version-2 snapshot would lose its
reconstructable schema state.

`0020_reconstructable_adapter_authority` preserves the published migration-0016
bytes and evolves adapter authority in a new checked rebuild. It discriminates
`console_turn` from `workflow_profile` routing and adds exact canonical adapter
manifest and tool-presentation JSON plus an identity-rules digest. New
version-2 rows require those sources together with migration-0019's response
schema, and freeze/reopen recompute every digest. Existing rows preserve their
record version; rows predating these source columns remain non-reconstructable
and fail closed on reopen. Downgrade restores the exact migration-0019 schema
for console-authority rows and refuses when workflow or newly reconstructable
authority would be lost.

`0021_artifact_upload_commit_object_key` adds a nullable `commit_object_key`
column to `artifact_uploads`, holding a pre-allocated published-artifact
identity recorded when an upload enters the `committing` state. The commit path
renames the confined staging object to the published root under this key
outside the writer transaction (ADR-0032), so a crash after the rename but
before the publication transaction leaves no other durable link to the renamed
object; persisting the key lets startup reconciliation deterministically find
that rename target and finish the interrupted publication rather than guessing.
The column is null in every non-committing state and equals `artifact_id` once
committed, and a CHECK constraint enforces that any present value is a
lowercase UUIDv7-shaped 36-character string. Its downgrade drops only this
additive reconciliation column, preserving every migration-0016 upload row.

`0022_checkpoint_history_authority` corrects the checkpoint-entry guard so an
assistant transcript entry selected into an immutable context snapshot is
accepted when it is the completed response of any turn in that same console.
It retains the exact console-session, completed-turn, user-input citation,
terminal-tool, and artifact/session constraints. Its downgrade restores the
preceding migration-0018 predicate.

`0023_grant_capability_sets` widens `workspace_grants.scopes_json` from the
single migration-0011 literal `["filesystem.workspace.read"]` to a validated
capability set on the one active grant row per `(workspace_id, principal)`. A
column CHECK decides shape — well-formed JSON, an array of one to six elements,
minified canonical rendering — and the `workspace_grants_validate_capability_set`
insert trigger decides set semantics that require `json_each`: membership in the
closed vocabulary, sorting, uniqueness, and the rule that any filesystem or
process capability implies `filesystem.workspace.read`. Widening a CHECK needs a
table rebuild, so this uses the checked deferred-foreign-key pattern of
migrations 0015 and 0020, with one difference: `workspace_grants` is named by
triggers on other tables, so the rename runs under `legacy_alter_table` to avoid
a schema reparse against the table it is in the middle of replacing. Its
downgrade fails closed, refusing while any grant row — active or revoked —
carries a widened set rather than narrowing it and losing authority without an
audit record; because `scopes_json` is immutable in place, revoking such a grant
does not clear the obstruction. The grant/revoke handlers now write validated sets
through this schema and the read-side predicates test membership rather than
equality; see [data-model.md](../docs/data-model.md) for the replacement,
relifecycle, and authorization semantics that ride on these constraints.

`0024_multi_tool_effect_classes` widens `tool_definitions.effect_class` and
`tool_calls.effect_class` from the single migration-0011 literal
`idempotent_read` to the closed three-value vocabulary ADR-0040 records, widens
`tool_calls.tool_name` from one literal to a 1–128 byte bound, and drops the
three literal pins — ordinal, definition ID, definition digest — from
`agent_tool_snapshot_entries_validate_exact_authority` while keeping its
authority half verbatim. Both tables are rebuilt under the same deferred
foreign-key and `legacy_alter_table` pattern as 0023, for the same reason:
triggers on other tables name them. The `capability` columns are deliberately
**not** widened, which is what keeps the wider effect vocabulary from making
write authority reachable. Its downgrade fails closed on four pins with four
diagnostics, counting all rows rather than only live ones, and checks the two
`tool_calls` pins first because a historical tool call is audit evidence that no
operator action can clear.

`0025_console_mutation_approvals` adds `console_workspace_mutation_approvals`,
the durable record of human consent to file mutation that ADR-0040's
session-level default requires. It adds one table and three triggers and rebuilds
nothing, so it needs neither the deferred foreign-key pattern nor a fail-closed
downgrade: consent is permission rather than authority, and dropping the table
leaves every grant intact while admitting no mutation. See
[data-model.md](../docs/data-model.md) for the key that makes consent
per-session and per-workspace, and for why this is not an `interactions` row.

`0027_conditional_mutation_evidence` adds `workspace_mutations`, the preimage
and postimage digests that make a `conditional_mutation`'s completion provable
after process loss. It is an extension of a `tool_calls` row rather than a
second ledger: no status, no retention, keyed by `(tool_call_id,
dispatch_generation)`, cascading from the call, and pinned by trigger to the
call's frozen lineage and live generation. The row must be durable before the
write, so inserts are admitted only while the owning call is pending or
dispatched. CHECK constraints make ADR-0040's four recovery outcomes
representable and the contradictory ones not — including the benign equal-digest
case, which may never be recorded as a proven completion — and the re-dispatch
fence is expressed as "a strictly newer generation after a proven non-effect"
rather than as an attempt ceiling ADR-0040 leaves open. Its downgrade fails
closed on two guards, in-flight evidence first; unlike 0024's and 0026's pins the
second guard is clearable, but only by archiving and deleting the owning calls.
See [data-model.md](../docs/data-model.md) for why no raw path is stored.

The closing generalized-turn and service-plane release does not add another
schema revision. Generalized turn/checkpoint authority remains migrations
0016–0020 and 0022; resumable artifact publication remains migrations 0016 and
0021. Release validation must therefore apply, downgrade, and reapply these
tracked pairs without rewriting their published checksums.
