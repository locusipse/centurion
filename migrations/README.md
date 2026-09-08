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

The closing generalized-turn and service-plane release does not add another
schema revision. Generalized turn/checkpoint authority remains migrations
0016–0020 and 0022; resumable artifact publication remains migrations 0016 and
0021. Release validation must therefore apply, downgrade, and reapply these
tracked pairs without rewriting their published checksums.

`0026_workflow_bundles` adds immutable host-installed workflow bundles and the
non-console run admissions they authorize, implementing
[ADR-0047](../docs/adr/0047-host-installed-bundle-admission.md). A bundle freezes
its name, version, `name@version` selector, definition, declared input contract
and digest, and the canonical sorted array of authorized principals; update and
delete triggers make an installed row immutable, and `(bundle_name,
bundle_version)` is unique because a caller selects a bundle by that pair.
`bundle_run_admissions` records the run, bundle, admitting principal, and owning
request-ledger row in the transaction that creates the run. Its triggers *compare*
the recorded principal against that ledger row and abort on mismatch — they never
rewrite it — and refuse a bundle admission on a console-linked run and a console
link on a bundle-admitted run, so the two admission paths are mutually exclusive
in both directions. The downgrade is
refused while any bundle or admission row exists, because a run admitted by a
named principal cannot be re-expressed as an unowned baseline run without widening
who may inspect it; a database that never installed a bundle downgrades and
reapplies cleanly.

`0027_bundle_admission_authorization` completes the same ADR-0047 fence on the
authorization axis: an insert into `bundle_run_admissions` must name a principal
that appears in the referenced bundle's `authorized_principals_json`, tested with
the same `json_each` membership shape `bundle_repository::authorized_bundles`
uses. 0026 made the admission's *identity* structural but left its
*authorization* to one call site, and the admission row is what later reads of
the run authorize against. The downgrade drops the trigger only — it discards no
row and is unconditionally reversible, since the durable-evidence guard belongs
to 0026.

(Migrations 0023-0025 predate this note and are described in
[../docs/data-model.md](../docs/data-model.md) and their ADRs.)
