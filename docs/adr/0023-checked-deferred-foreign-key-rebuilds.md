# 0023 — Checked deferred foreign-key rebuilds

- Status: accepted
- Date: 2026-07-16

## Context

SQLite table-rebuild migrations run transactionally with foreign keys enabled.
Migration 0014 replaces `agent_context_snapshots`, a parent referenced by
durable `agent_sessions`, under `defer_foreign_keys`. With populated child rows,
SQLite increments an internal deferred violation counter when the old parent is
dropped. Recreating the parent and copying every key makes
`pragma_foreign_key_check` clean, but does not clear that transient counter, so
commit fails despite a valid final graph.

Changing migration 0014 after publication would break its recorded SHA-384
checksum for databases that already applied it successfully. Disabling foreign
keys around migrations would also weaken validation and require transaction
semantics outside the checked runner.

## Decision

Preserve published migration bytes and checksums. After executing every up or
down migration inside its existing immediate transaction, the checked runner
executes `pragma_foreign_key_check`. Any returned row aborts and rolls back the
migration. Only after that complete graph check succeeds does the runner set
`defer_foreign_keys` off, clearing SQLite's transient drop counter, perform the
migration-metadata mutation, and commit.

Foreign keys remain enabled for the connection. Migration SQL remains atomic;
the graph check and deferred-counter reset occur inside the same transaction.
This behavior is symmetric for apply and revert and is idempotent for migrations
that did not enable deferred checking.

## Alternatives considered

- **Edit migration 0014.** Rejected because applied SQLx-compatible checksums
  are immutable and existing successful installations would refuse startup.
- **Disable foreign keys before migration transactions.** Rejected because it
  weakens statement-time validation and expands the unsafe window.
- **Ignore the commit failure for migration 0014.** Rejected because commit
  errors cannot distinguish transient counters from real integrity violations.
- **Rebuild every transitive child table.** Rejected because the dependency
  graph is large, creates the same problem at each parent boundary, and adds
  unnecessary data-copy risk.

## Consequences

Every migration direction receives a final full foreign-key graph scan. A real
violation fails before metadata or commit, while valid parent-table rebuilds can
commit without changing published migration bytes. Regression tests must cover
populated child lineage, apply/revert/reapply, deliberate invalid graphs, and
the unchanged migration checksum path.
