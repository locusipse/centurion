# 0084 — Centurion keeps its own store

- Status: accepted
- Date: 2026-12-08
- Author: Claude, at the owner's request
- Accepted-by: the owner
- Accepted-on: 2026-12-08
- Ratification: independent
- Ratification-evidence: the owner's instruction of 2026-12-08 to accept it, after [Centurion PR #78](https://github.com/locusipse/centurion/pull/78) proposed it

## Context

Centurion has no tables of its own today. Everything durable lives in the
engine's database, written through engine operations.

[ADR-0058](0058-centurion-consumes-centurion-engine.md) said where
Centurion's later tables would go: "a consumer migration series in the
engine's database file, as impulsor's are". The engine allows that
([engine ADR-0005](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0005-engine-schema-ownership-and-sqlite-layer.md),
[schema, Consumers](https://github.com/locusipse/centurion-engine/blob/master/docs/schema.md#consumers)):
consumer tables may reference engine tables, and both commit in one
transaction.

The first Centurion table is now close. The delivery chain's plan stage
produces the plan as data
([PRD R67](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain)),
and its steps must be stored where Explorer can show them. Eval records and
the tool ledger follow.

Two things make the single file the wrong default for Centurion:

- **Coupling.** A foreign key into an engine table, or a join against one,
  ties Centurion's schema to the engine's. Every engine migration then has
  to be checked against Centurion's tables, and the engine's schema stops
  being private to the engine.
- **Placement.** The owner wants to be able to put Centurion's data in one
  place and the engine's in another, for example several Centurion
  instances against a shared engine daemon, or a hosted setup. Tables that
  share a file and a transaction with the engine cannot move without a
  migration and a change to every write path.

No table exists yet, so choosing now costs nothing to migrate.

## Decision

1. **Centurion's durable data lives in Centurion's own store.** It is a
   separate SQLite database file with its own migration series and its own
   version table, opened through its own connection. Centurion never puts a
   table in the engine's database file.
2. **Its location is its own setting.** By default the file sits beside the
   engine's database. It is configured independently, so the two can be
   placed apart.
3. **Centurion refers to engine objects by identifier only.** A row names a
   run, an attempt or an activity by the identifier the engine gave it. No
   foreign key crosses the boundary, no query joins across it, and
   Centurion does not `ATTACH` the engine's database.
4. **Centurion reads engine state through engine operations.** It uses the
   engine's library interface or its daemon protocol, the same surface
   Explorer uses. It runs no SQL against engine tables.
5. **No transaction spans the two stores, so every write to Centurion's
   store is safe to repeat.** A write is an upsert keyed by the run
   identifier and a stable key within the run. An activity writes its rows
   before it reports completion; a retried activity writes the same rows
   again. The engine's history stays the record of what a run did.
   Centurion's store holds Centurion's own view of it.
6. **Rows may outlive or precede their run.** A row whose run the engine
   never recorded, or has since removed, is not an error. Retention sweeps
   such rows.
7. **Each table still needs its own ADR when it is introduced**, as
   ADR-0058 said. This ADR decides only where tables go and how they refer
   to the engine.

This replaces one consequence of ADR-0058, the sentence quoted in the
context. The rest of ADR-0058 holds. Impulsor is not affected: its tables
stay in the engine's file until its refactor removes the engine.

## Alternatives rejected

- **The engine's file, as ADR-0058 said.** It gives foreign keys and one
  transaction. It also gives the coupling and the fixed placement described
  above.
- **The engine's file, with a table prefix and a rule against foreign
  keys.** Cheapest today. Nothing enforces the rule, direct reads of engine
  tables stay one query away, and moving later still needs a migration.
- **A separate file, attached to the engine's connection.** It keeps joins
  and a shared transaction on one machine, which brings back the coupling
  and fails as soon as the two are placed apart.
- **No store: keep everything in engine history and the effect log.** The
  data is recorded, but Explorer cannot query plan steps or eval results
  across runs without replaying histories.

## Consequences

- Writes that used to be atomic with engine state are not. Rule 5 is the
  price, and each table's ADR must show its writes are safe to repeat.
- Backup, retention and archiving a run cover two stores. An archived run
  that must stand alone carries its rows from both.
- Explorer reads Centurion's data through Centurion, not through SQL. That
  needs read operations on `centuriond`, decided together with the write
  interface Explorer needs for gates, steering and annotations.
- The engine's schema document describes consumers as keeping their series
  in the engine's file. That stays true for impulsor; it needs a sentence
  saying a consumer may keep its own store instead. That is an engine
  change, raised through Centurion's inbox.
- The first table under this rule is the plan's steps, in its own ADR.

## Open points

- Whether a hosted Centurion keeps SQLite for this store or uses a server
  database. The store sits behind one module, so the choice can wait.
- Whether rule 4 needs engine read operations that do not exist yet. Each
  table's ADR lists what it reads.
