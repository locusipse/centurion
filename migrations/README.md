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

There is currently no workspace/tool migration. The accepted target in
[ADR-0020](../docs/adr/0020-durable-read-only-workspace-tool-boundary.md) must
arrive as a later reversible pair that evolves the canonical `workspaces`,
`workspace_grants`, `tool_calls`, and `tool_call_attempts` model and adds
`console_session_workspaces`, `tool_definitions`, and immutable
`agent_tool_snapshots` (with ordered definition entries). It must not introduce
parallel chat-only workspace or tool-result tables. Until that pair and its
down/up round-trip tests land, those entities remain documentation-only and no
workspace-tool capability may be advertised.
