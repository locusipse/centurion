# 0093 — Centurion's store and the plan table

- Status: proposed
- Date: 2026-12-09
- Author: Claude, at the owner's request
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[ADR-0084](0084-centurion-keeps-its-own-store.md) decided that Centurion's
durable data lives in a SQLite file of its own, with its own migration series
and version table, opened through its own connection. Its rules, in short:

1. The store is separate from the engine's database file.
2. Its location is its own setting, beside the engine's file by default.
3. Rows refer to engine objects by identifier only: no foreign key, no join, no
   `ATTACH`.
4. Centurion reads engine state through engine operations, never SQL.
5. No transaction spans the two stores, so every write is an upsert keyed by
   the run identifier and a stable key, written before the activity reports
   completion.
6. A row may outlive or precede its run.
7. Each table needs its own ADR.

It left the first table, the plan's steps, to a later ADR. This is it.

On 2026-12-09 the owner set the rule behind it: the engine and Centurion, the
application layer, are firmly separate. Centurion's application data is
recorded in Centurion's store. The engine's run history, signal payloads and
effect log carry identifiers and opaque payloads only, and are not the record
of application data. An activity result that lands in the effect log is a
by-product. The store is the record, and every reader (the CLI, gates,
Explorer) reads the store. Nothing may make the engine learn the words plan,
spec, comment, annotation, model, prompt, token or tool.

[ADR-0091](0091-the-delivery-chain.md) (proposed) had the conductor keep the
validated plan in the plan stage's result, so "the full plan is in the
history". That makes the history the record of the plan. This ADR replaces it.

Rule 5 of ADR-0084 ends "The engine's history stays the record of what a run
did. Centurion's store holds Centurion's own view of it." This ADR reads that
as control flow and identifiers: which stage ran, with which attempts, and how
it ended. The plan is Centurion's view of the work, not what the run did, so
the store holds it. Whether that reading is a partial supersession of ADR-0084
is open point 2.

No engine change is needed. The engine already offers the SQLite layer
(`centurion_engine::store_sqlite`), a migration runner and the native
capability and activity surface.

## Decision

### 1. Layout

> **Amended, if accepted:** the last bullet's grep sentence is enforced by the boundary test `scripts/check-boundary.py` ([ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed)), run by `make test-all`.

- The module `centurion.store` lives in `src/store/`, a domain layer. Its
  dependencies are `centurion_engine::store_sqlite` and
  `centurion_engine::json`, and `centurion_engine::crypto` privately for the
  digest. It imports nothing from the runtime or from the engine's
  repository-level modules.
- Migrations are a top-level `migrations/` folder of paired
  `NNNN_name.up.sql` and `NNNN_name.down.sql` files.
- A Centurion-owned CMake generator embeds them: `file(GLOB ...
  CONFIGURE_DEPENDS)` finds the pairs, so an added or removed file rebuilds,
  and `file(WRITE)` produces the source. The raw-string delimiter is one that
  cannot occur in SQL.
- The version table is `_centurion_migrations`.
- SQLFluff (sqlite dialect) lints the migrations through `make sql-lint`,
  which `make test-all` runs and `AGENTS.md` registers.
- The module never calls `engine::migrate`, never runs `ATTACH` and never
  names an engine table. A grep for them in `src/store` and `migrations` is a
  test of this rule.

### 2. Opening

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) section 0 replaces "both run the same migrator" and "migration runs on every open" below. Readers never migrate and refuse a newer store, the host migrates at runtime start, a CLI writer migrates only when no daemon serves the database, and migration `0002_store_identity` refuses a writer for another engine database.

Every open goes through `engine::store::sqlite::database::open`: WAL, a busy
timeout of 5000 ms, and foreign keys enabled inside Centurion's file.

- **Writers** pre-create an absent file with `O_CREAT | O_EXCL` at mode 0600,
  so the `-wal` and `-shm` files inherit 0600.
- **Readers** open with `create_ = false`. A missing file means "no plan
  recorded", not an error.
- **Readers never migrate; only writers do.** A reader checks
  `migrator::status()` and does not call `run()`. A store with an applied
  version this binary does not know, or an applied script whose checksum
  changed, is `version_skew`. A store with a pending migration reads as if the
  tables it adds were empty. A reader may run beside a daemon that uses the
  store, or be an older binary than the one that wrote it, and must write
  nothing to it. The engine has no read-only open, so a reader still opens the
  file through the same function; the migrator's `run()` is the only call it
  skips.
- **A race between first opens of writers is handled by retry.** The engine's
  migrator reads the applied versions outside its transaction, so two openers
  of a fresh file can both try version 1 and one fails. A failed `run()` is retried
  once and accepted only when `status()` then shows every migration applied.
  Switching a fresh file to WAL needs a lock that the busy timeout does not
  wait for, so an open that fails with "database is locked" is retried for up
  to a second.
- **A writer migrates on every open, not once per process.** The check on an
  up-to-date file reads one small table and the digests of the shipped
  scripts. A once-per-process guard would be wrong for a process that opens
  more than one store, and for one whose file is deleted and recreated while
  it runs.
- **Version skew is its own error.** An applied version this binary does not
  know, or a checksum that does not match, fails with "store written by a newer
  centurion", for a writer and a reader alike. The binary never edits a store it
  cannot read.

### 3. Location

One pure function, `store::location(database, env)`, decides it:

1. `CENTURION_STORE`, when set and not empty.
2. Otherwise the directory of the engine's database file plus
   `<stem>-store.db`, made absolute.
3. An engine database of `:memory:` with no `CENTURION_STORE` gives a disabled
   store. A write fails with `store_unavailable`, and a reader says "no store
   configured".

`main.cpp` resolves the engine's database by the engine's own rule (the
argument `--database X` or `--database=X`, then `CENTURION_DATABASE`, then
`centurion.db`) and passes it to `host::runtime_options`. That function
derives the location and builds the store capability, so the binary and the
test fixtures share one path: a fixture that calls
`runtime_options(root / "centurion.db")` gets `root / "centurion-store.db"`
with no more wiring. A reader applies the same function to
`invocation.options_.database_.path_`, and opens the file without migrating
it (section 2).

This duplicates a little of the engine CLI's argument parsing. A probe test
runs a handler through the real application for a table of arguments and
environments and checks that the pre-resolver agrees with what `bind()`
produces. The alternative, an engine hook that exposes the resolved database
path to capabilities, is an engine change and is not taken (open point 1).

### 4. Migration 0001, the plan tables

```sql
plans(run_id TEXT, revision INTEGER, writer_run_id TEXT, summary TEXT,
      step_count INTEGER, plan_sha256 TEXT, recorded_at_ms INTEGER,
      PRIMARY KEY (run_id, revision))

plan_steps(run_id, revision, position, step_id, title, commit_message,
           paths_json, checks_json, instructions,
           PRIMARY KEY (run_id, revision, position),
           UNIQUE (run_id, revision, step_id),
           FOREIGN KEY (run_id, revision) REFERENCES plans ON DELETE CASCADE)
```

`run_id` is the engine's root run identifier, opaque text. No key crosses to
the engine's file. A conductor started as a child files its plan under its
root run. The foreign key is inside Centurion's file and is allowed by
ADR-0084. `paths_json` and `checks_json` are the step's lists as JSON text;
nothing queries into them.

### 5. Writing: `store.put` and `centurion.store@1`

The native capability `store.put` (version 1, default `run_again`,
file-origin admission like `agent.run`, a lazy pool, one connection per call
from a factory) sits behind the idempotent activity `centurion.store@1`, whose
body is `return capability.call("store.put", input)`.

- **Input** `{record, key, value}`, with closed keys. `record` is a closed
  enum, today `{plan}`. A later kind needs its own ADR and a new value.
- **Validation is in C++**: closed keys and types, the step-count and byte
  bounds of `validate_plan` ([ADR-0091](0091-the-delivery-chain.md) section 4),
  unique step identifiers and at most 256 KiB for the value. A model-shaped
  value is never trusted because the conductor already validated it.
- **Identity comes from the context.** `run_id` is `context.root_run_id_` and
  `writer_run_id` is `context.run_id_`. Neither is ever taken from the input.
- **The digest.** `plan_sha256` is computed over a canonical serialization of
  the validated rows.
- **One writer transaction.** The row is inserted when absent. An identical
  digest under the same key is a no-op: rows and `recorded_at_ms` stay as they
  were and `created` is false. A different digest under the same key is
  refused as `record_conflict`, which is not retryable. The write commits
  before the activity completes.
- **Result** `{record, run_id, key, sha256, created}`. `recorded_` has the same
  shape.
- **Grant** `{"capability": "store.put", "limits": {"records": ["plan"]}}`,
  with closed keys, checked in `runtime_options`' grant policy. A record
  outside the grant is refused with `record_not_granted`. With one kind, no
  valid grant leaves `plan` out, so the refusal first has a test when a second
  kind exists; the check is in the code from the start. A call from code that is
  not an installed bundle's, and a grant that is not valid, are refused as
  `store_admission_refused`, as `agent.run` refuses with its own code.
- **Names the engine sees** use only the words store, put and record.

An attempt that fails after the commit and is retried finds the identical
digest and succeeds with `created` false. A completed run that is replayed or
resumed does not call the capability again: the engine replays the recorded
result.

### 6. What the engine still holds

> **Amended, if accepted:** the table below is the list of by-products. [ADR-0094](0094-gates-answers-and-steering-in-the-store.md), [ADR-0095](0095-workspace-snapshots-in-the-store.md) and [ADR-0096](0096-delivery-records-in-the-store.md) (all proposed) move steering notes, gate answers, the workspace snapshot, review findings and verdicts, decide decisions and the pull request text to Centurion's store. What stays in the engine is a by-product that no reader reads.

The plan also sits in three places in the engine:

- the plan stage's child result,
- the store activity's input, in the history, and
- the call's input in the effect log, under full capture.

These are opaque by-products. No Centurion reader reads them. The store is the
record.

Read this way, ADR-0084 rule 5's "history stays the record of what a run did"
means control flow and identifiers. Whether that is a partial supersession
is open point 2. If the owner says yes, ADR-0084's status line gets
"superseded in part by 0093" and its text is otherwise unchanged.

Every kind of application data the delivery chain produces has a table in
Centurion's store, and the engine keeps a copy of each as a by-product that no
reader reads. The table lists the data, where the record is, and the copy the
engine is left with. The ADR that decides each table is named in the second
column.

| Data | Record: store table and ADR | Engine copy left as a by-product |
|---|---|---|
| The plan, by revision | `plans`, `plan_steps` (this ADR) | The plan stage's child result, the `store.put` call's input in history and in the effect log |
| What the run was asked to do: task, specification path, branch, limits | `delivery_requests` ([ADR-0096](0096-delivery-records-in-the-store.md) section 4) | The run's input, which also feeds the stages |
| A gate and its outcome | `gates`, `gate_settlements` ([ADR-0094](0094-gates-answers-and-steering-in-the-store.md)) | The `store.put` inputs in history; the interaction carries a reference and the approve or reject decision |
| Gate answers and their reasons | `gate_answers` (ADR-0094) | The interaction's answer holds the decision and the answer id; the `store.read` result in the effect log holds the reason |
| Steering notes | `steering_notes` (ADR-0094) | The `centurion.steer` signal carries the note id only; the `store.read` result in the effect log holds the text, and the conductor passes the notes it read to the build, review and decide stage children as input, so the text is also in their inputs and agent prompts |
| The workspace snapshot | `workspace_snapshots` ([ADR-0095](0095-workspace-snapshots-in-the-store.md)) | The workspace activity's result, which keeps the full snapshot as `value_` |
| Review findings and verdicts | `reviews`, `review_findings` (ADR-0096) | The review child's result and the `store.put` input |
| Decide decisions and rework findings | `decisions` (ADR-0096) | The decide child's result and the `store.put` input |
| The pull request title and body | `pull_requests` (ADR-0096) | The `store.put` input and the conductor's completion result (`pr_title`, `pr_body`) |
| Spec versions, comment batches and answers (piece f) | `spec_versions`, `spec_batches`, `spec_comments`, `spec_answers` under migration 0008 ([ADR-0092](0092-spec-annotations-and-the-revision-loop.md), proposed) | Listed in ADR-0092 section 1: comment text in the batch-read result and the revise child's input, answers in the version input |

The approve or reject decision and the identifiers are control data and stay
with the engine. A failed run's failure message holds an end code and the gate
key, never a reason (ADR-0094 section 4).

### 7. Reading

`centurion plan show RUN [--revision N] [--json]` reads only the store, in
the same way in daemon mode and local mode. It never contacts the daemon or
the engine. Without `--revision` it shows the latest. Its output is the
summary and the steps; with `--json` it is the documented shape
`{"format": "centurion.plan.v1", run_id, revision, writer_run_id, summary,
sha256, recorded_at_ms, steps: [...]}`, each step `{id, title, commit, paths,
checks: [{name, argv}], instructions}` in position order. That shape is a
contract: a change to it is a new format value and an ADR.

Exit codes: 1 with "no plan recorded for RUN" for a missing file, a missing
row or a store that has not yet applied the plan migration; 1 with "no store
configured" for a disabled store; 2 for version skew. The command never
migrates.

Explorer later reads through Centurion, by this JSON or by a `centuriond` read
operation, and never through SQL (open point 4). Rows are keyed by root run,
so the command takes the root run's identifier.

### 8. Retention and cost

Nothing here deletes rows. Retention is an open point (5): a prune has to go
through engine operations to learn which runs still exist, and a backup now
covers two files.

Each plan revision's store write is one attempt inside `stage_bounds('plan')`
of [ADR-0091](0091-the-delivery-chain.md), so it is reserved for every
revision. It costs no USD.

## Alternatives rejected

- **The plan in history only.** It needs no store and no migration. It makes
  the engine's history the record of application data, which is what the rule
  of 2026-12-09 forbids, and Explorer cannot read it without replaying.
- **The plan stage writes the rows.** The stage is a child run with the
  narrowest grants. Giving it a store grant widens a stage that reads files,
  and a retried stage would write from a different model reply. The conductor
  writes what it has validated.
- **Replace on conflict.** An upsert that overwrites makes a retry that
  produced a different plan silently change the record the person approved. A
  conflict is an error, `record_conflict`.
- **`once` as the default effect policy.** A `once` write that failed after the
  commit could not be retried, and one that failed before it could not be
  repeated safely by the engine. `run_again` with an idempotent write is safe
  both ways.
- **An engine hook that exposes the resolved database path.** It would remove
  the duplicated argument parsing. It is an engine change for a path Centurion
  can compute, and the probe test guards the duplicate.
- **A generic key-value table.** One table of `(run, key, json)` needs no
  migration per record kind. It also gives up types, indexes, a foreign key
  from steps to their plan, and the rule that each record kind is decided in
  its own ADR.

## Consequences

- A plan is recorded in Centurion's file before its gate shows it, and a
  person reads it with `centurion plan show`. The gate names the run and
  revision.
- A write that fails ends the delivery run with `store_unavailable`, a
  different plan under the same key with `record_conflict`. Both happen after
  the plan call spent; the docs say so.
- There are two database files. `~/.centurion` holds the engine's and
  Centurion's, and a backup must take both (the installer's note follows).
- A `plan show` run by an older binary than the one that wrote the store fails
  with the version-skew error instead of reading. A reader never migrates, so
  it never writes to a store a running daemon uses.
- The plan stays in three engine places as by-products, and a reader could
  mistake them for the record. The documentation says only the store is read.
- The attempts a plan stage reserves grow by one per revision. The delivery
  tests' expectations change; the bounds are not loosened.
- Follow-ups in other repositories, to be filed: the engine schema-document
  sentence ADR-0084 names, the installer's backup note, and the Centurion
  roadmap rows for R65 to R68 in products.

## Open points

For the owner to decide before this ADR is accepted:

1. The argument pre-resolution of `--database` in `main.cpp` duplicates the
   engine CLI's parsing. The alternative is an engine hook that exposes the
   resolved path to capabilities, an engine change.
2. Whether the reading of ADR-0084 rule 5 in the Context is a partial
   supersession. If yes, ADR-0084's status line is the only edit to it.
3. The inventory of section 6: each item has its own record ADR (0094 to
   0096). Piece f's data (spec versions, comment batches, answers) needs its
   own, and the owner may judge that the engine copies of the table are
   acceptable as by-products or want the largest of them (the stage results)
   narrowed.
4. How Explorer reads the store: this JSON, or a `centuriond` read operation.
5. Retention: a prune through engine operations, and the backup of two files.
6. The pull request body and the review still take `plan_summary` from the
   conductor's state, not from the store.
7. Resolved by [ADR-0092](0092-spec-annotations-and-the-revision-loop.md) as
   amended: spec versions, comment batches and answers are four tables in this
   store (migration 0008), and Explorer reads them through
   `centurion annotate history --json`, not from the effect log.
8. `plans` is keyed by the root run alone (`run_id`, `revision`). Two conductors
   under one root, as fan-out makes, would collide on the revision. The spec
   tables of ADR-0092 key by root and by the conductor run
   (`conductor_run_id`, the run that wrote the record). Whether `plans` gains the
   same column is the owner's decision; it needs the next migration pair, and a
   shipped script is never edited.
