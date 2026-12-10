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

- The input of `workspace.changes` becomes `{label, key}`, a new input digest.
  `wf.changes` passes the key of its call.
- The capability upserts on a successful snapshot only. The replies
  `no_worktree`, `git_failed` and a branch probe write nothing.
- **First write wins.** A re-call under the same key returns the stored
  snapshot, not a new one, so a replay or a retry cannot change what was
  recorded.
- A store that cannot be opened or written is `store_unavailable`.
- `recorded_` is `{record: "workspace_snapshot", key, sha256}`, a reference. The
  activity result keeps the full snapshot as a by-product, as `value_`.
- The writer is the capability alone. `store.put` refuses the kind
  ([ADR-0094](0094-gates-answers-and-steering-in-the-store.md) section 1), and
  a stage bundle holds no store grant.

### 3. Reader

`centurion workspace history ROOT [--run R] [--json]`, format
`centurion.workspace.v1`: the snapshots recorded under the root run, optionally
those of one writer run, each with its label, base commit, head, files, diff
and whether it was truncated. It has an ownership check when the engine is
reachable. Exit codes follow ADR-0094 section 7.

Explorer reads this command, never `run.effects` and never SQL.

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
