# 0095 — Workspace snapshots in Centurion's store

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece e
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[ADR-0089](0089-gates-steering-and-the-workspace-snapshot.md) section 7
(proposed) added the native capability `workspace.changes`, which reports what
a run changed in its worktree: the base commit, the head, the files and a
bounded diff. Its result sits in the effect log, and section 8 makes
`run.effects` the place Explorer reads it from.

That makes the effect log the record of application data. The owner's rule of
2026-12-09 puts that record in Centurion's store, and has readers read the
store ([ADR-0093](0093-centurions-store-and-the-plan-table.md),
[ADR-0094](0094-gates-answers-and-steering-in-the-store.md) sections 0 and 1).
This ADR records the snapshot there. The rules of ADR-0094 section 0 (identity,
no reader migration) and section 1 (keys, idempotency, ids only) apply.

No engine change is needed. The engine already supports a recorded value
that differs from the returned value (`recorded_` and `value_`,
`capability.cpp` lines 333 to 340 and ADR-0032 section 4 of the engine).

## Decision

### 1. Migration `0005_workspace_snapshots`

`workspace_snapshots(run_id, writer_run_id, call_key, label, base_commit, head,
files_json, diff, truncated, sha256, recorded_at_ms, PRIMARY KEY (run_id,
writer_run_id, call_key))`.

- `run_id` is the root run, `writer_run_id` the calling run, both from the call
  context. `call_key` is at most 64 characters and comes from the input.
- `files_json` lists at most 256 files. `diff` is at most 32 KiB. `truncated`
  says whether either bound cut the snapshot.
- `sha256` is the digest of the canonical form of the snapshot.

### 2. The capability

- The input of `workspace.changes` becomes one of two shapes, a new input digest:
  a snapshot, `{label, key}`, and a branch probe, `{label, branch}` (ADR-0091
  section 5). A call with both or neither is refused (`workspace_input_refused`).
  The `key` is 1 to 64 characters of letters, digits and `._-`. `wf.changes`
  passes the key of its call, `phase-N.changes-M`.
- The capability upserts on a successful snapshot only. The replies
  `no_worktree`, `git_failed` and a branch probe write nothing.
- **First write wins.** A re-call under the same key returns the stored
  snapshot, not a new one, so a replay or a retry cannot change what was
  recorded. The capability looks for the row first, with a reader that never
  creates or migrates the store, and reads git only when there is none; a row
  that exists is the answer even when the worktree is gone. The insert checks
  again inside its transaction, so two racing calls record one snapshot.
- A store that cannot be opened or written, or that is not configured, is
  `store_unavailable`, and a store of another engine database is `store_mismatch`
  (ADR-0094 section 0). A call that finds no snapshot to record, `no_worktree` or
  `git_failed`, needs no store. The call opens the store with `open_writer`, as the
  host does, so it migrates it.
- `recorded_` is `{record: "workspace_snapshot", key, sha256}`, a reference. The
  activity result keeps the full snapshot as a by-product, as `value_`.
- The writer is the capability alone. `store.put` refuses the kind
  ([ADR-0094](0094-gates-answers-and-steering-in-the-store.md) section 1), and
  a stage bundle holds no store grant.

### 3. Reader

`centurion workspace history ROOT [--run R] [--json]`, format
`centurion.workspace.v1`: the snapshots recorded under the root run, optionally
those of one writer run, oldest first. The JSON is
`{format, root_run_id, snapshots: [{writer_run_id, key, label, base_commit, head,
files: [{path, status, added, removed, path_truncated?}], diff, truncated, sha256,
recorded_at_ms}]}`, and its shape is a contract. It reads the store alone. It has
an ownership check when the engine is reachable (a daemon serves the database, or
the engine database file exists): it asks whether the principal owns `ROOT` and
answers "not found" when not, and it creates no engine file. Exit codes follow
ADR-0094 section 7: 0 found; 1 none recorded, no store configured or a run that is
not the principal's; 2 for a store written by a newer Centurion or a bad option. A
store of another engine database is read with a warning.

Explorer reads this command, never `run.effects` and never SQL.

> **Amended, if accepted:** Explorer's snapshot section reads
> `centurion workspace history ROOT --json` as a child process, strictly parsed
> against the bounds of this ADR, grouped by `writer_run_id` and oldest first
> ([ADR-0092](0092-spec-annotations-and-the-revision-loop.md) section 9). The
> kinds of snapshot state it derived from `run.effects` (an error, a withheld
> output, an unfinished call, a malformed value) are no longer shown: a call that
> failed or was withheld recorded no snapshot, so the store holds no row for it,
> and Explorer shows only what the store holds. A refused output, a store of a
> newer version or a permission failure is an error of the section, and an
> unconfigured program is the not-configured state. Whether the product document
> of Explorer (EX19) should still ask for the failed-call states is the owner's
> call (open point 7).

## Alternatives rejected

- **The effect log as the record** (ADR-0089 section 8). It is the by-product
  the owner's rule says not to read.
- **A workflow writes the snapshot through `store.put`.** A workflow could then
  record a snapshot that no git state produced. The capability that reads git
  is the one that writes.
- **Last write wins.** A replay would overwrite the record a person saw.

## Consequences

- After `wf.changes`, the store holds the snapshot and `run.effects` holds a
  reference next to the by-product value.
- Piece d's Explorer branch reads `run.effects` for snapshots, so it breaks
  until it reads `workspace history --json`.
- The input digest of `workspace.changes` changes, so recorded runs of the old
  digest do not replay against the new one.

## Open points

For the owner to decide before this ADR is accepted:

1. The activity result still carries the full snapshot (a by-product, in
   history). Whether that is acceptable for a first merge.
2. Principal scoping of `workspace history` when no engine is reachable
   (ADR-0094 open point 3).
3. Retention of snapshots, with that of the other tables (ADR-0093 open
   point 5).
4. A store that cannot record a snapshot ends the stage that called it, because
   every delivery stage calls `wf.changes`, and the conductor then ends the run
   `store_unavailable` with the stage's failure as its message instead of
   "recording gate spec". A snapshot is the record of what a person saw at a
   gate, so the build does not go on without one. Whether a stage should instead
   go on, with a logged gap, is the owner's call.
5. `ROOT` is the root run's identifier. A run id of a child is not resolved to
   its root, so `workspace history CHILD` finds nothing. The reader could walk to
   the root with the engine when it is reachable, as `gate list` does.
6. The boundary check finds no application word in the capability's registration
   (`workspace.changes`, `centurion.workspace@1`). The snapshot's `label` and the
   call `key` are opaque inputs in history (ADR-0094 open point 9).
7. Explorer no longer shows failed or withheld snapshot calls, because the store
   records successful snapshots only (section 2) and Explorer reads no effect log.
   The alternative is to record the failures too, which needs a table and an ADR
   change.
