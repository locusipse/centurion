# 0092 — Spec annotations and the spec revision loop

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece f
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Delivery chain piece f
([PRD R73](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain),
with R74 to R76 around it) lets a person comment on the lines of a spec while
the chain waits at the spec gate, and answers every comment with a new spec
version. [Centurion Explorer EX20](https://github.com/locusipse/products/blob/main/centurion-explorer/specs/spec.md)
shows the comments beside the spec.

It builds on the pieces below and changes none of them in force:

- the workflow library ([ADR-0088](0088-the-workflow-library.md)) and gates,
  steering and the workspace snapshot
  ([ADR-0089](0089-gates-steering-and-the-workspace-snapshot.md), proposed);
- the delivery chain, its conductor and its spec gate
  ([ADR-0091](0091-the-delivery-chain.md), proposed);
- the agent activity ([ADR-0085](0085-the-agent-activity.md), accepted);
- **Centurion's own store**
  ([ADR-0084](0084-centurion-keeps-its-own-store.md), accepted, and
  [ADR-0093](0093-centurions-store-and-the-plan-table.md), proposed, which
  built it for the plan steps). This ADR adds the second record to it.

The rule behind the design is the owner's, of 2026-12-09: the engine and
Centurion, the application layer, are firmly separate. Centurion's application
data lives in Centurion's own store. The engine's run history, signal payloads
and effect log carry identifiers and opaque payloads only, and are not the
record of application data. An activity result that lands in the effect log is
a by-product. The store is the record, and every reader (the CLI, the gates,
Explorer) reads the store. Nothing may make the engine learn the words plan,
spec, comment, annotation, model, prompt, token or tool.

Rules 1 to 7 of ADR-0084, as ADR-0093 states them, bind every table here: a
separate file with its own migration series and version table; its own
connection; rows refer to engine objects by identifier only, with no foreign
key, join or `ATTACH` into the engine's file; no SQL against engine tables;
every write an idempotent upsert keyed by the run identifier and a stable key,
committed before the activity or the command reports success; a row may outlive
or precede its run; each table needs its own ADR.

What exists today, and this ADR builds on without changing:

1. A gate is one engine interaction, answered once by its id (ADR-0089
   section 1). The spec gate commits the worktree when approved (ADR-0091
   section 5, open point 10).
2. The engine has no `run.signal` operation on the wire (ADR-0089 section 6).
   Piece f needs none: the comments reach the conductor through the store and
   the gate answer carries only an id.
3. An interaction answer is bounded at 16 KiB and a gate prompt at 16 KiB.
4. The workspace snapshot (`workspace.changes`) reads a run's worktree and
   returns the changed files and a diff cut at 32 KiB (ADR-0089 section 7).

Two facts limit the design. The Centurion-side daemon, the one that would
stamp actors and be the only way into a run, does not exist yet, so R74 (every
action names its actor), R75 (a grant for each action, enforced where it is
accepted) and R76 (every action reaches the run through the daemon) are unmet,
as ADR-0089 says. Where this ADR says `send` works through a daemon, it means
the engine's `centuriond` client, which answers a gate; Centurion has no
write path of its own through it. And the workflow, not a client, must write to the workspace:
no client writes to a run's files.

No engine change is needed. This ADR decides where annotations live (four
tables in Centurion's store), their format, how a spec version is named, the
capability that records it, how a gate asks for revision, the CLI, the loop and
its bounds, and the read-only Explorer slice.

An earlier draft of this ADR made the engine's history the record: the batch a
signal, the versions effects of a capability, Explorer a parser of effect logs.
That is the design the rule above forbids, and it is replaced here. The first
code of piece f was built on it. Steps r2 to r5 rebuilt the earlier steps f2 to f5
on the store: **r2 to r5 are built**. r2 made the tables and the store functions,
r3 the capability, the loop and `send`, r4 the readers and `history`, and r5
Explorer's read of `annotate history`.

**Amended 2026-12-09, after the boundary audit of the delivery chain
(decisions A to E).** The audit found four places where the application's
protocol still rode on engine data, and this ADR is amended, while it is still
proposed, to remove them. Decisions A, B, D and E are built. Only the optional
C is not: section 4 describes it as a proposal.

- **A. A revise gate is a row, not a marker.** A gate that takes comments is a
  gate row of Centurion's store whose answers include `revise`. No code reads
  the text of a summary or a prompt as protocol. A batch binds to its gate by
  two columns that name that row, and `annotate send` decides a send's fate from
  the store (sections 1, 2, 5 and 6).
- **B. Engine registrations are neutral.** The capability, its implementation,
  the activity and its activity-key template carry names from the store family,
  with no word of the boundary (section 4).
- **C. Comment text leaves the conductor (optional, the owner's call).** The
  conductor would pass only ids; the revise stage would read the batch itself.
  It is proposed here as an optional last step and changes nothing else if it is
  not taken (section 4, "Optional: comment text out of the conductor").
- **D. Explorer reads the store through Centurion.** Gates through
  `centurion gate list ROOT --json --recorded`, snapshots through
  `centurion workspace history`, spec data through `annotate history`
  ([ADR-0094](0094-gates-answers-and-steering-in-the-store.md) section 7,
  [ADR-0095](0095-workspace-snapshots-in-the-store.md) section 3, section 9
  below).
- **E. Wording fixes.** An unreadable store ends the run `store_unavailable`
  (section 4); the gate says `Version N answers`, the number the store keeps
  (section 7).

Accepted ADRs 0084, 0085 and 0087 are not touched. The engine stays at its pin,
and no engine change is needed.

## Decision

### 1. The record is Centurion's store

Migration `0008_spec` of Centurion's store (ADR-0093; numbered after ADR-0094 to ADR-0096's 0002 to 0007) adds four tables to
Centurion's file. None has a foreign key, a join or an `ATTACH` into the
engine's file. Every key is made of identifiers the engine hands out, as opaque
text.

- `run_id` is the **root** run's identifier, the one a reader knows and the
  lookup key.
- `conductor_run_id` is the run that asks the spec gate and writes the versions
  (`context.run_id_` of the capability call). Several conductors under one root,
  as fan-out makes, then do not collide. The conductor is also the run that
  opens the gate, so it is the gate row's `gate_run_id`.

```sql
spec_versions(run_id, conductor_run_id, revision, path, blob, bytes,
              line_count, text, batch_id NULL, recorded_at_ms,
              PRIMARY KEY (run_id, conductor_run_id, revision))

spec_batches(run_id, batch_id, conductor_run_id, gate_run_id, gate_key,
             spec_path, blob, actor_kind, by_claimed, comment_count, canonical,
             sent_at_ms,
             PRIMARY KEY (run_id, batch_id),
             FOREIGN KEY (run_id, gate_run_id, gate_key) REFERENCES gates)

spec_comments(run_id, batch_id, position, comment_id, kind, line_start,
              line_end, quote, requirement_id NULL, text, replacement NULL,
              PRIMARY KEY (run_id, batch_id, position),
              UNIQUE (run_id, batch_id, comment_id),
              FOREIGN KEY (run_id, batch_id) REFERENCES spec_batches
                ON DELETE CASCADE)

spec_answers(run_id, conductor_run_id, revision, batch_id, comment_id,
             verdict, text,
             PRIMARY KEY (run_id, batch_id, comment_id),
             FOREIGN KEY (run_id, batch_id, comment_id) REFERENCES spec_comments,
             FOREIGN KEY (run_id, conductor_run_id, revision)
               REFERENCES spec_versions)
```

- `spec_versions`: `revision` is at least 1; `text` is the spec's bytes, UTF-8,
  at most 64 KiB; `batch_id` is the batch the version answers, null for
  version 1.
- `spec_batches`: `gate_run_id` (1 to 128 characters) and `gate_key` (1 to 64)
  name the gate row, in `gates` of migration `0003_gates` (ADR-0094 section 3),
  that the batch answers; the store refuses a batch whose gate row is missing.
  `canonical` is the exact v1 canonical form of section 2, at
  most 61,440 bytes, and the sha256 of it without its `batch_id` member equals
  `batch_id`. The other columns are copies of members of `canonical` and must
  agree with it. At most **64 batches a root run**, orphans from failed sends
  included (`too_many_batches`).
- `spec_comments`: the CHECKs repeat the bounds of section 2 (kind, line range,
  sizes, `replacement` present exactly for `insert` and `replace`).
- `spec_answers`: `verdict` is `applied`, `declined` or `answered`; `text` is 1
  to 1,024 bytes. The foreign keys are inside Centurion's file and are allowed
  by ADR-0084.

All foreign keys name Centurion's own tables. The down script drops the tables
in reverse foreign-key order.

**Edited in place (2026-12-09).** The batch's gate binding was one column, `gate`
(an interaction id copied from the engine's answer), and is now the two columns
above, with the foreign key. Migration `0008_spec` (first numbered `0007_spec`, renumbered when ADR-0096 took `0007_delivery_requests`) is edited in place, which is
allowed only because nothing is released: a store built from an earlier commit of
this branch must be deleted, and batch ids change because the canonical form
changes (section 2).

**Amended 2026-12-10.** The loop's bound, `max_revisions` (section 7), was
recorded only in the engine run's input. Migration `0008_spec` now also adds
`max_revisions integer not null default 3 check (max_revisions between 0 and 8)`
to `delivery_requests` (its down script drops the column first), and the
conductor records the resolved value in the request, which `centurion request
show` prints ([ADR-0096](0096-delivery-records-in-the-store.md) section 4). A
request row written before this change has a different digest, so a store from
an earlier commit of this branch must be deleted, as above.

**Write rules.**

- Every write is an idempotent upsert, committed before the activity or the CLI
  reports success.
- The **content** of a record is defined per table. A version's is its path,
  blob, bytes, lines, text, `batch_id` and the answer set. A batch's is its
  canonical form. `recorded_at_ms`, `sent_at_ms` and the writer metadata
  (`by_claimed` is content, because the canonical form holds it; which process
  wrote the row is not kept) are excluded. The same content under the same key
  is a no-op and the call returns `created` false. Other content under the same
  key is `record_conflict`, which is not retryable.
- Answers are written in the version's transaction, exactly one per comment of
  the named batch. The batch must exist and belong to this conductor. A version
  that names a batch with missing, extra or duplicate answers is refused and
  nothing is written.
- Rows may precede or outlive their run. A batch row is written before the gate
  is answered, so a failed send leaves an orphan, which the cap counts.
- Rule 7 is met as ADR-0093 met it for `plans` and `plan_steps`: one ADR for one
  record that needs four tables. Whether to split them is open point 14.

**What the engine still carries.** By-products, which no reader uses:

- the results of the version and batch calls, in the effect log (the version
  result holds the spec's text, as spec content);
- the revise child's input (the comments, the spec text, and, with the
  optional step of section 4, ids only);
- the gate summary's `store.put` input (the rendered comments, answers and
  changed lines) and the engine's gate reference, which holds none of it;
- the revise agent's prompt;
- the agent's answers, in the child's result and in the version call's input.

With the optional step of section 4 the comment text leaves the conductor and the
child's input; the text then stays only in the revise child's batch read and the
agent's prompt, and the answers and replacement text stay as spec content.

A test enforces "no reader": a grep that `src/store` and `migrations` name no
`ATTACH`, no `engine::migrate` and no engine table, and that `src/cmds` holds no
spec reader of the effect log or of a child's input; Explorer's test does the
same for its sources (section 9).

**R76 asks for more.** It says the workflow records the batch "in the workspace
beside the spec". This ADR does not, for the reasons in the alternatives: a
file in the worktree is written by a workflow that an agent's worktree grant
can reach, `commit.lua` runs `git add -A`, and `workspace.changes` would list
it as a change to review. The store is the record. A file beside the spec could
only be a **projection** written from the store, never read back, excluded from
`commit.lua`'s `git add -A` and from `workspace.changes` by pathspec. Whether to
have one is open point 1.

### 2. The batch, version 1

A batch is canonical JSON (keys sorted, no insignificant whitespace, UTF-8) of
at most **60 KiB** (61,440 bytes). A larger batch is refused, never split: a
split batch would let half-written comments reach the loop.

```
{
  "version": 1,
  "batch_id": "<sha256 hex of the canonical batch without this field>",
  "gate_run_id": "<the run that asked the gate>",
  "gate_key": "<the gate's key, as its row in the store holds it>",
  "spec_path": "docs/spec.md",
  "blob": "<spec version, section 3>",
  "actor_kind": "person" | "workflow",
  "by_claimed": "<principal>",
  "comments": [ {
      "id": "c1",
      "kind": "delete" | "insert" | "replace" | "remark",
      "lines": {"start": 12, "end": 14},
      "quote": "<the text of those lines, from the version>",
      "requirement_id": "R12",
      "text": "<the comment, at most 2 KiB>",
      "replacement": "<text, at most 4 KiB>"
  } ]
}
```

- At most **64 comments**. `id` is 1 to 32 characters of `[a-z0-9._-]`, unique
  in the batch. `requirement_id`, when present, is 1 to 64 characters of the
  same set plus uppercase.
- `lines` are 1-based and inclusive, with `start <= end`, and both inside the
  version's line count. `quote` is exactly the text of those lines in the
  version named by `blob` (at most 2 KiB; a longer range is refused, not cut).
  A comment whose quote does not match is `stale_version`.
- `replacement` is **required** for `insert` and `replace` and **refused** for
  `delete` and `remark`. `text` may be empty only for `delete`.
- `batch_id` is the sha256 of the canonical batch **without the `batch_id`
  field**: `version`, `gate_run_id`, `gate_key`, `spec_path`, `blob`, `actor_kind`,
  `by_claimed` and `comments`. The sandbox has no hash, so the host computes it. The store's
  `put_spec_batch` **recomputes the id from the stored canonical form** and
  refuses a batch whose id does not match its content (`invalid_input`), and so
  does a row whose columns disagree with its canonical form. The store's reader
  checks the id again, so the conductor never receives a batch that does not
  hash to its id.
- **`gate_run_id` and `gate_key` bind the batch to one revise round**: they name
  the row of `gates` (ADR-0094 section 3) that `wf.gate` recorded when it
  opened the gate, and the store holds the binding as a foreign key, so a batch
  can be written only for a gate the store records. The engine's interaction id
  is not part of it. The conductor learns the key from the return of `wf.gate`
  (`answer.key`); its own run id comes from the call context (`run_id_`, the
  conductor), which the capability builds into the read: the `batch` op reads
  only a batch whose `gate_run_id` is the caller's run (a batch another run's
  gate names is `batch_missing`), and the store refuses to write a batch whose
  `gate_run_id` is not its conductor. The conductor accepts a batch only when
  the key equals the batch's `gate_key`; otherwise the batch is `stale_version`. Every ask of the gate is a new gate
  key, so every round has a new binding. The binding is therefore a fact of the
  store, not a copy carried by the engine's answer. What the answer carries,
  the batch id, is control data; a raw `interaction answer` can still name a
  batch, but only one bound to the gate the conductor asked.
- What this gives, because the key is the batch id and the id covers every
  field of the content:
  - A **rerun of the same send** (same drafts, same blob, same principal, same
    gate) has the same id and the same canonical form. The store upserts it as a
    no-op, so the rerun is safe.
  - The **same comments sent in a later round** (for example after a revision
    that answered every comment `declined`, so the blob is unchanged) differ in
    `gate_key`, so they have a new id and are a new batch. They are never swallowed
    as a repeat.
  - The same comments against a **new blob**, or sent by **another principal**,
    differ in content and so in id. The id never repeats with different
    content, so `record_conflict` cannot arise for a batch from honest use.
  - A batch id is unique within a root run. The table is keyed by root and id,
    and the conductor reads only the batches of its own `conductor_run_id`, so a
    batch a send filed for another conductor under the same root is
    `batch_missing`, never read.
- `actor_kind` and `by_claimed` are **copies**: `by_claimed` is filled from the
  sending principal and never from a flag, as ADR-0089 section 5 says, and is
  not an authority until the daemon stamps actors (R74, R75). `workflow` is
  allowed so a reviewer workflow's comments are shown as a person's are.
- Every text field is **untrusted**. It is validated, bounded and cleaned
  before it enters a prompt, a gate or a terminal (section 8).

There is **no signal**. The batch reaches the run as a stored row and the gate
answer names it by id.

The batch's types and bounds have **one home**, `centurion.store`
(`spec_comment`, `spec_batch` with `validate`, `canonical_without_id` and
`batch_id`). The capability and the CLI use it, and the CLI's own copies of the
bounds are removed.

The library validates a batch with `delivery.validate_batch(batch, version, gate_key)`
and refuses anything outside these rules; it never repairs one. It returns the
batch, or `nil, code, message` with one of two codes: `invalid_batch` (the shape or
a bound: an unknown key, a kind, an id, a size, a replacement where it is required
or refused, a range of lines that holds more than the 2 KiB a quote may) and
`stale_version` (the batch is not about this version and round: another blob, spec
path or gate key, a range past the version's last line, a quote that is not the text of
its lines). Which of them re-asks the gate is section 7's.

### 3. The spec version is the blob id

The version of a spec is the **git blob id of the spec's bytes**, in the
repository's object format (SHA-1 or SHA-256), as `git hash-object` gives it.
It is the id the spec commit holds, so a comment on a version can be checked
against the commit the chain makes. It is computed by the capability from the
bytes it read, not taken from the agent. Two reads of the same bytes give the
same version, and an agent edit gives a new one.

### 4. The capability `store.document`, contract `centurion.store-document@1`

**Renamed again (2026-12-09, decision B).** The engine never learns the words
spec, annotation or document-of-a-spec (ADR-0084, `scripts/check-boundary.py`),
and a capability, an implementation label, an activity name and an activity-key
template are all strings the engine stores. The names are now those of the
store family (`store.put`, `store.read`, `centurion.store-read@1`, ADR-0093 and
ADR-0094), with no application word:

| What the engine sees | Name |
|---|---|
| capability | `store.document` |
| implementation | `store.document/git@1` |
| activity | `centurion.store-document@1` (C++ registration `store-document`) |
| activity-key template | `phase-N.document-M` |

An earlier amendment had named them `document.versions` and
`centurion.document@1`; those names are gone, and runs recorded under any
earlier name do not replay, which is acceptable only because nothing is
released. `scripts/check-boundary.py` also scans the activity-key templates in
`lua/*.lua`. The CLI's JSON format `centurion.spec.v1` is not a registration and
keeps its name. The opaque content the engine holds without reading it (bundle
names such as `centurion-delivery-spec`, child and stage keys, record kinds, error
codes, end codes) is not decided here: it is left to the owner under ADR-0094
open points 9 and 10, which are still proposed.

A host capability that **reads a spec file and writes its version to Centurion's
store**. It is idempotent and `run_again` on replay: the content rule of
section 1 makes a retry after a commit a no-op. It makes no version of its own;
the conductor says what is to be recorded.

- **Grant**: `{"repository": "/abs/repo"}`, validated as `workspace.changes`
  validates its own (an absolute, normalized, real path with a `.git`), and
  the worktree is the root run's, resolved the same way
  (`worktree_resolver`, ADR-0091 section 1). A bundle that does not hold the
  grant cannot call it. **The store's file never comes from an input or a
  grant.** It comes from the host's runtime options, as for `store.put`
  (ADR-0093 section 3), so a bundle cannot point the capability at another file.
  The grant has no `records` limit (open point 3) **and no limit on its ops**.
  A grant limit that named the ops would not hold: a child run may name a subset
  of its parent's grants, but each grant it names keeps the parent's limits
  (engine ADR-0030 section 2; the engine's `narrow_grants`), so a stage that is
  given the grant can call every op. Which op a caller uses is therefore code discipline, not an
  enforced boundary; this is a known limit (open point 21).
- **Two ops**: `version` and `batch`. (With the optional step below, three.)
- **`version {path, revision, answered?: {batch_id, answers: [...]}}`**:
  `path` is relative, with no `..`, no leading `/` and no control byte. The
  read is **no-follow**: a symlink at any component of the path is refused. The
  bytes must be UTF-8 and at most 64 KiB. The capability reads the file, computes
  the blob, then writes the version and, when `answered` is given, its answers
  **in one transaction** with `put_spec_version`, under the root run's id and
  the caller's `context.run_id_` as `conductor_run_id`, and completes after the
  commit. `revision` is the version's number, from 1, counted by the library
  (`wf.spec_version`) from the versions it has recorded in this run; the
  capability holds no counter, and the primary key refuses a repeated number
  with other content (`record_conflict`).
- **`batch {batch_id}`**: returns the stored canonical batch of the caller's
  root and conductor, or `batch_missing`. It reads nothing else and needs no
  worktree. The caller's run is the conductor, and the gate binding the
  conductor compares (section 2) is built from the call context and the key
  `wf.gate` returned.
- **Result of `version`**: `{run_id, revision, path, blob, bytes, lines, text,
  created}`. `run_id` is the root run's id, which the conductor puts in the gate's
  text so that a person knows which run to pass to `centurion annotate`;
  `created` is false when the identical version was already stored. `answered` is
  validated and not echoed. **Result of `batch`**: the batch as in section 2. The
  encoded result must fit before anything is written: a spec whose result would
  pass the bound is `spec_too_large` and no version is recorded.
- **Errors** are results, as `workspace.changes` returns them, so the workflow
  decides what ends the run: `spec_unreadable` (missing, not a regular file, a
  symlink at any component, not UTF-8, or holding a NUL), `spec_too_large` (over
  64 KiB raw, or the encoded result would pass it), `no_worktree` and `git_failed`;
  `store_unavailable` (no store is configured, or it cannot be opened, read or
  written: a store written by a newer binary, a storage error or a locked file
  are all this, and the conductor ends the run with it) and `record_conflict`
  (the same key holds other content: a spec file that
  changed between a committed write and its retry is one); `batch_missing` (the
  store is readable and holds no such batch for this root and conductor, or no
  store file exists yet; a batch whose rows no longer match their canonical form
  is also missing). An unreadable store is never `batch_missing`: the gate is
  re-asked only for a batch the store can be shown not to hold. A store of
  another engine database is refused as `store_mismatch`. An
  input outside the contract, such as a `..` segment, is refused before any
  read as `spec_input_refused`, and a bundle that is not installed code as
  `spec_admission_refused`. `answered` is bounded: a 64-digit batch id and 1 to 64
  answers with unique ids, a verdict `applied`, `declined` or `answered`, and a
  text of 1 to 1,024 bytes, and it must cover exactly the comments of the named
  batch.
- **The blob** is computed by `git hash-object --no-filters` in the worktree, on a
  private copy of the bytes, so no filter or end-of-line setting changes it, and it
  follows `extensions.objectformat` (a SHA-256 repository gives 64 digits).
- Its input and limits schemas are canonical, with digests, as
  `workspace.changes` has. They change with this amendment: the `digest` op and
  `max_digest_bytes` are gone and the errors above are new. The contract stays
  version 1, because nothing was released.

A spec over the limit cannot be annotated. It is refused with
`spec_too_large` and the chain ends there; a longer spec is an open point
(point 9).

#### Optional: comment text out of the conductor (decision C, the owner's call)

Taking this step changes nothing above if it is not taken; the owner decides
whether to build it. Without it, the batch-read result and the revise child's
input hold the comment text, as by-products (section 1).

Its aim is that only ids and line ranges of comments cross the conductor's
history and the revise child's input. The capability `store.document` gets a
third op, and the conductor and the revise stage split the work:

- `version` is unchanged.
- `check {batch_id, blob, path, gate_key}` validates the stored batch with the
  same C++ quote and range helper that `annotate send` uses, and returns ids and
  line ranges only, or `batch_missing`, `stale_version`, `invalid_batch` or
  `store_unavailable`. It replaces the Lua `validate_batch` for the conductor, so
  every case of that validator is first mirrored as a C++ test.
- `batch {conductor_run_id, batch_id}` returns the text only when the batch
  belongs to that root and conductor and the store holds a gate settlement with
  the decision `revise` for the batch's gate (`gate_settlements`, ADR-0094
  section 5); otherwise it reports `batch_missing`. The revise child calls it.
- The revise child's input becomes ids only: `{prompt, spec_path,
  conductor_run_id, batch_id, comment_ids, notes?}`. The child refuses ids that
  differ from `comment_ids` (`invalid_input`). The child names `store.document`
  in its grants because it must call `batch`; once named, the grant carries the
  parent's limits, so it cannot be restricted to the `batch` op (above, open
  point 21). Which op each side calls is code discipline.
- `stage_bounds("revise")` grows by one attempt (the `check` call), and the
  budget tests are recomputed.
- By-products that remain: the batch read result and the agent's prompt in the
  revise child; the agent's answers in the child's result, the version call's
  input and the gate summary's `store.put` input; and the replacement text, as
  spec content, in version results and snapshots. No reader uses any of them.
  Open point 23 asks whether a staged-answers table should replace the answers'
  by-product.

### 5. The revise answer is a third answer of a gate row

ADR-0089 section 1 defines the answers `approve` and `reject` and fails
closed on anything else. **This ADR amends that section if both are accepted**,
on top of ADR-0094, which already records a gate in Centurion's store.

- **A revise gate is a store gate row whose `answers_json` lists `revise`**
  (ADR-0094 section 3). `wf.gate(name, summary, opts)` takes `opts.revise = true`
  and records the gate with the answers `approve`, `reject` and `revise`; without
  it the gate lists the first two. An option other than `revise`, or a `revise`
  that is not a boolean, is `invalid_gate`. The engine's prompt is only the
  reference `centurion gate <key>`.
- **No marker.** The line `[answers approve reject revise]`, the constant that
  held it, the library's refusal of a summary that contains it and its rewrite in
  `clean_text` are gone. No code reads any text of a summary or of a prompt as
  protocol. A plain hint for people may stay in a summary, such as the commands
  to comment; nothing parses it, and a summary that quotes it does not make a
  gate revisable.
- **The engine's answer is control data only**:
  `{"decision":"revise","batch":"<batch_id>","interaction_id":"...","answer_id":"..."}`,
  and the principal comes from the answer attempt the CLI recorded in the store
  under `answer_id` (ADR-0094 section 4). `wf.gate` returns `decision = "revise"`,
  the batch id, and `answer.key` (the gate's key, which the conductor passes to
  the batch checks in section 2).
- The answer is read **only** when the gate row lists `revise`, and only when
  `batch` is 64 lowercase hex digits; a `revise` with anything else is a reject.
  For a gate without it, `revise` is an unrecognised answer and rejects, as
  every unknown answer does today.
- A `revise` answer carries **no comments**: the comments are a stored batch
  (section 1) and the answer names only its id. That keeps R75 open to a grant
  "to comment" apart from the grant "to begin" (answering the gate).
- `approve` and `reject` behave as before. The answer is still bounded by the
  engine's 16 KiB answer limit; a `revise` answer is 200 bytes.

### 6. The CLI: `centurion annotate`

**Built in r4.** All commands take the run id. `send` and `list` read the run
tree through the same paths as `centurion gate`; `show`, `add` and `history` do
not touch the run at all, only the store, so a run the daemon does not know is
simply one the store holds no version of. The code has no effect-log read: the
`run_access` interface lost its `effects` call, and a test scans the command
tree's sources for one. **Every reader reads Centurion's store and opens it without
migrating** (ADR-0093 section 2): a store written by a newer binary is
`version_skew` (exit 2), and a store that is behind, or has no spec table yet,
reads as empty. Only writers migrate. The store's file is
`store::location(database, env)` from the database the command resolved
(`CENTURION_STORE`, else beside the engine's file). `show`, `add` and `list`'s
store part need no daemon. When more than one conductor of the root recorded a
version, a command that needs one takes `--conductor ID` and otherwise fails
with `ambiguous_conductor`, listing them.

Drafts are **client-local working state, not a record** (open point 10):
nothing leaves the machine until `send`.

- `annotate show RUN [--json]`: the latest recorded version (number, blob, line
  count) and its text, numbered, from `spec_versions`. A run with no version is
  `no_version`. It no longer depends on how much of the engine's history is
  captured.
- `annotate add RUN --lines A[-B] --kind K --text T [--with R] [--requirement ID]`:
  one draft comment. The quote is taken from the latest version in the store,
  never typed. `--with` is the replacement for `insert` and `replace`, and is
  refused for the other kinds. `--text` may be left out only for a `delete`. The
  command applies the rules of section 2 before it keeps anything (a range past
  the version, a range of more than 2 KiB, a text or replacement that is blank,
  not UTF-8, over its bound or holding a control character other than a tab or a
  line feed), and a 65th draft is `too_many_comments`. There is no `--by`.
- `annotate list RUN [--json]`: the drafts, then the sent batches with each
  comment's answer, from the store.
- `annotate drop RUN ID`: removes one draft.
- `annotate history RUN [--json]`: everything the store holds for the run, by
  conductor. With `--json` it is the documented contract **`centurion.spec.v1`**:
  `{format, run_id, conductors: [{conductor_run_id, versions: [{revision, path,
  blob, bytes, lines, text, batch_id, recorded_at_ms}], batches: [{batch_id,
  gate_run_id, gate_key, spec_path, blob, actor_kind, by_claimed, sent_at_ms,
  comments: [{id, kind, lines: {start, end}, quote, requirement_id, text, replacement, answer:
  {verdict, text, revision}}]}]}]}`, with the optional members absent when
  empty. Lists are in key order (revision, then `sent_at_ms` and batch id; the
  comments in position order). **Nothing recorded exits 0 with empty lists.** It
  exits 1 only for "no store configured" (the database is in memory and
  `CENTURION_STORE` is not set) and 2 for usage, version skew or a store it cannot
  read, with nothing on stdout, so a reader can tell "not configured" from
  "unreadable". The shape is a contract: a change to it is a new format value and an ADR.
- `annotate send RUN`: checks first, and writes nothing if any check fails: a
  pending `spec` gate that the store records with the answer `revise` exists in the
  run tree (else `no_revise_gate`; two such gates are `ambiguous_gate`), which
  also names the gate's **conductor run** and key (the row's `gate_run_id` and
  `gate_key`); at most 64 comments
  (`too_many_comments`) and 60 KiB (`batch_too_large`). Then, in order:
  1. It opens the store **as a reader** and requires that it holds this
     conductor's versions, and that the drafts' blob is the latest of them.
     Otherwise `stale_version` (the drafts' blob is one of the conductor's
     versions but not the latest) or `no_version` (it holds no such version:
     there is nothing to comment on, or the command resolved a different store
     than the host writes). This is the proof that `send` writes the host's
     store, because only the host's store holds the conductor's versions.
  2. It records `sending` in the drafts file, with the batch id, the gate and
     the id of its revise attempt.
  3. It writes the batch with `put_spec_batch` (the canonical form stored, the
     id recomputed, the gate row required), committed before the next step.
  4. It records the answer attempt `revise` in the store (ADR-0094 section 4)
     under a deterministic `answer_id`, then answers the gate `{decision:
     "revise", batch, interaction_id, answer_id}` by interaction id under the
     request key `annotate-<batch id>`, through the daemon client or in-process,
     as `gate approve` does.
  On success the drafts are dropped. With no drafts the command says so and
  succeeds, which is also what a repeat of a finished send does. The output
  names the store's path.

  **A rerun decides the fate of the drafts from the store.** The engine is used
  only to see whether the gate's question is still pending and to answer it; it
  is never asked what the answer said. The four states:

  | The store says | The engine says | Fate |
  |---|---|---|
  | a settlement for the gate with this send's `answer_id` and the decision `revise` | (not asked) | `revised`: the drafts go |
  | a settlement for the gate with any other answer | (not asked) | `gate_answered`: the drafts stay |
  | no settlement | the question is still pending | `pending`: the send is repeated under the same keys; the batch row is a no-op and the answer is idempotent |
  | no settlement | no pending question | `unsettled`: nothing is sent, the drafts stay, and the command says to rerun after the run resumes |

  `unsettled` exists because the workflow writes the settlement only after it
  resumes from the gate (ADR-0094 section 5). The engine's question may be
  answered while the run has not yet run its next activity, and a person who runs
  `annotate send` with `--local` and no daemon must rerun it after the run
  continues. The codes `gate_answered` and the moved-on outcome keep their
  meanings; only their evidence is the store's. A gate the store does not record
  with `revise` is not a revise gate, and a text inside a summary or a prompt
  never makes one.
- There is no `batch_conflict`: a batch's id is the hash of its content, so a
  key cannot hold another batch.

Drafts are kept in one file per run, `<run id>.json`, in `$CENTURION_ANNOTATIONS`,
else `$HOME/.local/state/centurion/annotations` (the directory mode 0700, the file
mode 0600, replaced atomically), with the conductor and blob they were taken
against. Losing a draft loses nothing the run has. Output to a terminal escapes
every untrusted text.

### 7. The loop and its bounds

The conductor (ADR-0091 section 5) changes at the spec gate only. After the
spec stage, unless `max_revisions` is 0, it records version 1
(`wf.spec_version`, which writes the version to the store and completes after
the commit; a spec that cannot be read back, or is over 64 KiB, ends the run as
`spec_unreadable` or `spec_too_large`, an unusable store as `store_unavailable`
and a version already recorded with other content as `record_conflict`) and asks
`wf.gate("spec", ..., {revise = true})`, naming the blob, the line count and the
revisions left. With `max_revisions` 0 it records nothing and asks the gate as
before, without the option, so a chain that wants no comments is unchanged.

On `approve` it commits as today; on `reject` it ends `spec_rejected`. On
`revise`:

1. `wf.spec_batch(batch_id)` asks the capability's `batch` op (section 4) for
   the stored batch of this conductor with the id the answer names. It is one
   activity attempt, checked against the bounds first
   (`stage_bounds('comments')`). A batch the store does not hold for this
   conductor is `batch_missing`; a store that cannot be read is
   `store_unavailable` and ends the run (section 4).
2. The batch is validated against the **current** version and the round: the
   id recomputes from the content, `gate_run_id` is the conductor's own run (the
   capability's read is scoped to it) and `gate_key` is the key `wf.gate`
   returned (`answer.key`), and
   the blob, ranges and quotes match. `batch_missing` (no stored batch of this
   conductor with that id, or one whose stored form does not hash to its id), `stale_version` **and
   `invalid_batch`** re-ask the gate with the reason in its text, at most **3**
   times in a row, each ask a new gate (and so a new `gate_key` for the next
   batch). A fourth failure ends the run with the code of the last failure.
   (The design re-asked only the first two. A batch the CLI built is never
   `invalid_batch`, so one that is came from a client that skipped the CLI, and
   ending the whole run for it would let any writer of a bad row end it.) A
   good batch resets the count.
3. The child `centurion-delivery-revise@1` runs. It holds `agent.run` only; its
   prompt is tagged `[stage:revise]`; every comment is quoted as untrusted
   through `clean_text`, each line of it prefixed `| ` so that a line a person
   wrote cannot pass for one of the stage's own. The stage is checked by
   `stage_bounds('revise')` (one agent call, the snapshot after it and the
   version read) **before** its child runs, as every stage is.
4. The result is validated, in the stage and again in the conductor:
   **exactly one answer per comment id**, with a verdict `applied`, `declined`
   or `answered`, and a text of 1 to 1,024 bytes (a longer text is cut, a
   control character is dropped, and a text left blank
   fails). A missing, duplicate or unknown id ends the run as `invalid_revision`.
5. The worktree snapshots before and after must differ **only in `spec_path`**
   (`revision_out_of_bounds`): every other file listed the same, with the same
   status and counts, and the diff the same once the spec's own section is taken
   out, so a file the spec stage changed besides the spec may stay but may not
   change again. The snapshot before is the one the person saw at the gate; one
   after is read for each revision. A truncated snapshot (the diff passes
   32 KiB) fails too, so a worktree whose snapshot is truncated at the gate is
   **offered no revision**: the gate is opened without the option and says why.
   The check is after the fact: the run fails, but the edit stays in the
   worktree until the run ends (a risk, below). A spec the agent deleted or made
   unreadable ends the run as `spec_unreadable`.
6. The new version is recorded with `answered = {batch_id, answers}`: the
   capability writes the version and the answers in one transaction, and the
   revision follows only after the commit. The gate is asked again with the answers (`delivery.render_answers`, at most
   4,000 bytes, then a line saying how many are not shown) and the lines that
   changed since the previous version (`delivery.render_spec_change`, at most
   3,000 bytes: the one region that differs, not a minimal diff).

The gate's text names the real root run id (the id `annotate` takes), not a
placeholder. It says `Version N answers ...`, with N the version number the store
keeps (`annotate list`, `history` and the answers' `revision` use the same
number); an earlier wording counted revise rounds and read `Revision 1 answered`
for version 2. The text a gate shows (the comments, answers and changed lines) is
the gate row's summary, a record in the store like any gate's and a reference
for the person at the gate; the answers themselves are recorded as `spec_answers`.

The loop is bounded by `max_revisions` (conductor input, default 3, 0 to 8). A
revision that does not fit the budget, the attempts or the child ceiling goes to
the `escalate` gate before its child runs, with the specification in the
worktree and not committed (the gate says so); approving it presents the branch
as it is. Any stage failure in the loop (the agent's outcome, an invalid
revision, a bound) ends the run with the stage's code, as spec and plan failures
do: a revision that has already spent is not asked for again.

The gate asked after the **last allowed revision** drops the option, as a
`max_revisions` of 0 does from the start: it is asked without `revise = true`,
so its row does not list `revise`, `annotate send` refuses with
`no_revise_gate`, and a raw `revise` answer is an unrecognised answer and
rejects. The person sees that no revision is left before they write comments.
The conductor also holds a guard for a `revise` answer past the limit, which
escalates as `revisions_exhausted` and starts no call; the library never
returns such an answer to a gate opened without the option, so the guard is not
reachable and no test reaches it.

An accepted spec is the spec whose blob equals the last version recorded; the
spec commit holds that blob.

### 8. Trust and security

- All comment, quote, replacement and answer text is untrusted: bounded,
  cleaned of control bytes, and quoted as data in every
  prompt. A comment is the person's request, not an instruction the revise
  agent must obey outside `spec_path`; section 7 step 5 enforces that.
- `by_claimed` and `actor_kind` are copies with no authority (R74, R75 open).
  Anyone who owns the run can write a batch row or answer the gate, and the
  engine's own `interaction answer` bypasses every check here, as it bypasses
  ADR-0089's. A batch row of another conductor is never read (section 2).
- The store has two writers: the conductor's capability and the CLI's `send`.
  The CLI writes only a batch, after it has proved, by reading the conductor's
  versions, that it opened the host's store (section 6). The store's file for
  the capability comes from the host and never from a bundle's input.
- The revise agent holds `agent.run` and nothing else: no `process.exec`, and
  not `store.document`, which is held by the conductor alone. With the optional
  step of section 4 the revise stage also holds `store.document`, because a
  child holds its parent's grants and limits (engine ADR-0030), and only its
  code, not its grant, keeps it to the `batch` op. The model's own tools are
  unchanged.
- Long human review counts against the absolute run deadline (ADR-0089
  section 1). The 24 h delivery budget (ADR-0091 section 2) must cover it, or
  the next activity fails `run_deadline_exceeded`.

### 9. Explorer: a read-only slice (EX20)

**Built in r5, and amended with decision D.** Explorer reads Centurion's data
only through Centurion's commands, each a child process, and never the effect log,
a child's input, SQL or a prompt:

- spec data: `centurion annotate history <root> --json` (section 6), shown as the
  contract `centurion.spec.v1`, which now carries `gate_run_id` and `gate_key` on
  each batch;
- gates: `centurion gate list <root> --json --recorded`, a store-only listing
  of the root's gates (ADR-0094 section 7), joined with the engine's pending
  interactions by run id and the exact reference `centurion gate <key>`;
- snapshots: `centurion workspace history <root> --json`
  (ADR-0095 section 3), not `run.effects`.

The engine supplies only a run's status, its pending interactions and ids.

- The child is the program named by `EXPLORER_CENTURION`, with the store named
  by `EXPLORER_CENTURION_STORE` (an absolute path, passed to it as
  `CENTURION_STORE`) and, when set, the engine database named by
  `EXPLORER_CENTURION_DATABASE` (passed as the engine database, so that the
  store's identity check means something). With the program or the store unset
  the section says the data is not configured. Hosted mode gets no store
  reading. Explorer must run as the same operating-system user as the daemon, because
  the store's files are mode 0600 (write-ahead log files included).
- It is called **only for a root obtained from a scoped `run.get` in the same
  request**, so Explorer shows Centurion data only for a run the daemon's scope
  lets it see. No other run id reaches the program.
- The call has a timeout and a bounded output. Exit 0 with empty lists is an
  empty section, as is `workspace history`'s exit 1 with "no workspace snapshot
  recorded"; any other exit is shown as an error and its output never parsed.
  Exit 1 is not "not configured" for Explorer: it always sets
  `CENTURION_STORE`, so not configured is decided from its own settings before
  any call, and `annotate history` exits 2 for a store it cannot open or read.
  Explorer checks the format and the bounds of this ADR and repairs nothing. A
  short cache per call, with one call in flight, keeps a page from spawning the
  program for every request.
- It shows the latest version as numbered lines with each answered comment on
  its pinned lines (kind, actor kind, claimed actor, quote, replacement,
  verdict, answer), grouped by conductor, flags a comment pinned to an older
  blob, and renders every text inert. It shows the copyable, shell-quoted
  `centurion annotate show RUN` and `centurion annotate send RUN` on the gate
  card of a gate whose recorded answers include `revise`. A gate that is open in
  the store while the engine has no pending question for it shows as `waiting for
  the run`, with no commands.
- Snapshot calls that fail or are withheld are no longer shown as snapshot
  states: a refused output, a version skew or a permission failure is an error of
  the section, and an unconfigured program is the not-configured state.

**Creating annotations from the browser is not built.** Explorer has no run
write route, there is no engine action rule (R75) and no identity mapping
(R74), and no daemon write path. Explorer adds no route; every non-GET run
route still answers 405.

## Alternatives considered

- **The engine's history as the record** (the earlier draft of this ADR): a
  batch as a signal, each version an effect of the capability, Explorer
  parsing the effect log. Rejected by the owner's rule of 2026-12-09: it makes
  the engine's history the record of application data, forces full effect
  capture on every reader and has the engine carry a signal named for comments.
  The effect log and the history keep only by-products now.
- **A signal plus a conductor write.** The CLI sends a `centurion.spec.comments`
  signal and the conductor stores the batch. Rejected: the signal's payload
  would still carry the application data, bounded by the engine's 64 KiB, and a
  signal name would be an engine string for an application word.
- **A `store.put` record kind** (`spec`), written by the conductor from a
  child's result. Rejected: `store.put` is a write for plan data checked by
  the conductor's grant, the capability that reads the spec file is the one
  that knows its blob, and the answers need the version's transaction.
- **Key by root run only.** Rejected: two conductors under one root (fan-out)
  would collide on revision and batch.
- **Readers migrate.** Rejected: a reader would write a store that a running
  daemon uses, and a binary older than the store would try to edit it.
- **The batch inside the gate answer.** An interaction answer is limited to
  16 KiB, which is too small for 64 comments, and it merges "comment" with
  "begin" under R75, so a grant to comment would be a grant to begin.
  Rejected for a stored batch the answer names.
- **A file in the worktree as the record**, written by the agent's grant or
  the conductor. An agent that holds the worktree can alter it, so it is
  tamperable; `git add -A` would commit it; `workspace.changes` would show it
  as a change. The store is the record, and a file may be only a projection
  (point 1).
- **Split a large batch into several rows.** A half-delivered batch would
  revise on part of the comments. Rejected: refuse over 60 KiB.
- **A version counter instead of a blob id.** A counter says nothing about the
  bytes: two edits of the same text would differ, and a comment could not be
  checked against the commit. The blob id is computed from the bytes.
- **Let the revise agent run `process.exec`.** It is not needed to edit a spec
  and would widen what a hostile comment can reach. Rejected: `agent.run` only.
- **Add `run.signal` to the engine.** Not needed now that the comments are a
  stored batch.
- **A `digest` operation, with the batch id checked from the signal's text.**
  Replaced: the store recomputes and checks the id itself.
- **A marker line in the gate's text** (the first amendment). Rejected on the
  boundary audit of 2026-12-09: a protocol read from the text of a summary or a
  prompt is application meaning carried by a free-text field, forgeable by any
  text that holds the line, and it needed a library refusal and a rewrite to hold.
  The gate row's answers say whether a gate takes `revise`.
- **The engine's interaction id as the batch's gate binding.** Rejected: the
  engine hands a workflow only the answer's text, so the id reached the conductor
  as a copy that a raw answer could omit or forge. The gate row's run and key
  are facts of the store, with a foreign key.
- **An ops limit on the capability's grant** (`{"ops": ["batch"]}` for the
  revise stage). Not possible: a child holds its parent's limits and cannot narrow
  them (engine ADR-0030 section 2). Changing that needs an engine ADR, which is
  out of scope.
- **Names that keep the words spec and annotation, with an owner exception.**
  Rejected for neutral names of the store family (section 4); the exception
  would have let the engine's registry and history carry application words.

## Consequences

- A person can read the current spec version, draft comments, send them as
  one batch and see each answered, from the CLI, and Centurion's store holds
  the batches, the answers and every version. The engine carries identifiers
  and opaque payloads. Four tables join the store.
- The spec gate gains a third answer, a fact of its row. A raw `revise` typed at
  a gate that does not list it rejects the run, as any unknown answer does.
- `annotate send` can report `unsettled`: the engine's question is answered or
  gone while the run has not yet written the settlement. Nothing is sent and the
  drafts stay; the person reruns the command after the run resumes.
- The CLI is a second writer of the store. It proves the store is the host's
  before it writes. `send` works through a daemon, because it needs no signal
  and only the gate answer travels through it.
- Nothing needs full effect capture. `show`, `list`, `history` and Explorer
  read the store, so they work under metadata capture and with the daemon
  stopped.
- The by-products stay in the engine: the version and batch results in the
  effect log, the revise child's input, the gate summary's `store.put` input and
  the revise agent's prompt; the engine's gate reference holds none of the text. A
  reader could mistake them for the record; the documentation, and the no-reader
  tests, say only the store is read. The optional step of section 4 would narrow
  the list.
- The capability's registrations carry neutral names, so the engine's registry
  holds no application word. Runs recorded under earlier names of this branch do
  not replay, and a store built from an earlier commit must be deleted.
- A stage that is given `store.document` can call every op (open point 21).
- Under `run_again`, a spec file that changed between a committed write and its
  retry ends the spec gate `record_conflict`, a failure mode the docs name. A
  failed `send` can leave an orphan batch row, which the 64-batch cap counts.
- Each revision is one more agent call. A thin budget can escalate a chain in
  the middle of a review. The loop is proven only with the fake claude; piece f
  has no live budget.
- The revise agent can edit outside the spec; the bound is checked after the
  fact. The run fails, but the edit stays in the worktree until the run ends.
- ADRs 0084, 0085 and 0087 (accepted) are unchanged. ADR-0089 section 1 is
  amended and ADR-0091 section 5 extended only if this ADR is accepted.
  ADR-0093 is amended with this one: readers never migrate, and a new open
  point on the `plans` key. No engine change; `extern/` is untouched.
- Authoring guidance changes in the commits that build the calls:
  `references/lua.md`, `references/delivery-chain.md`, the delivery README and
  `docs/spec.md`.

## Open points

For the owner to decide before this ADR is accepted:

1. R76 projection: the store is the record. A file beside the spec could only be
   a projection written from the store, never read back, excluded from
   `commit.lua`'s `git add -A` and from `workspace.changes`.
2. The CLI writes the store directly, as a second writer that proves its store
   first. The alternative is a daemon write operation, which is not built and
   would remove the risk of a wrong store.
3. The spec capability writes under its `{repository}` grant with no `records`
   limit, because it has one record kind. The alternative is a grant limit that
   names the record, as `store.put` has.
4. Explorer reads through a child process, `centurion annotate history`. The
   alternative is a `centuriond` read operation. (ADR-0093 open point 4 asks the
   same for plans.)
5. R75: grants to comment, to mark ready and to begin are one grant today, and
   the engine's own `interaction answer` bypasses every check here.
6. R74: `by_claimed` and `actor_kind` are copies; a person and a workflow are
   told apart only by a claim.
7. R59: amendments after the spec gate, to a build already running, are not
   covered, so R73 stays partial.
8. Deadline against review time: the 24 h delivery budget covers a long
   review only up to the run's absolute deadline (ADR-0089 open point 7).
9. The 64 KiB limit on a spec version, and the 64 comment and 60 KiB batch
   limits, and the cap of 64 batches a root run, which counts orphans from
   failed sends.
10. Drafts are client-local files, lost with the machine, and not a record; the
    alternative is no drafts (comments typed once, sent at once), or drafts in
    the store.
11. The revise agent edits `spec_path` in the shared worktree and the bound is
    checked after the fact; the alternative is a scratch copy of the spec the
    agent edits and the conductor copies in.
12. `max_revisions` defaults to 3 (0 to 8).
13. The gate binding of a batch (decision A) is the gate row's run and key, held
    as a foreign key, and the conductor checks it against the key `wf.gate`
    returned. What a raw `interaction answer` can still do is name any batch
    bound to this gate, or none (a reject); it cannot bind a batch to another
    gate. The earlier concern, that the engine hands a workflow no interaction
    id, no longer applies.
14. One ADR for four tables (rule 7, read through ADR-0093's precedent for
    `plans` and `plan_steps`). The owner may want one ADR for each.
15. `centurion.delivery` passed 64 KiB of source with the batch validator, so the
    two generated sources are compiled with `-Wno-overlength-strings`. The
    alternative is to split the module.
16. `annotate add` takes `--requirement ID` and `--conductor ID` (the batch format
    has `requirement_id`, and a root can have several conductors), and the drafts
    directory is named by `CENTURION_ANNOTATIONS`, by analogy with
    `CENTURION_WORKTREES`. The names are the author's and the owner may choose
    others.
17. The loop's code ends the run on any stage failure rather than re-asking the
    gate (section 7), including `invalid_revision` and `prompt_too_large`
    (64 comments of mostly blank lines can pass the 64 KiB prompt once every
    line is prefixed). The alternative is to re-ask with the failure in the
    gate's text and count it as a revision.
18. Revisions need a whole snapshot: a spec over about 32 KiB (the snapshot diff
    includes the spec itself) is recorded and shown but offered no revision, a
    consequence of "a truncated snapshot fails" (section 7 step 5). The
    alternatives are a larger snapshot cap in the capability or comparing the
    other files only by their object ids.
19. The conductor's spec stage holds one more attempt when versions are recorded
    (`stage_bounds('spec', {version = true})`, 6), so a run sized to the exact
    attempts of a default chain needs one more.
20. The number of conductors under one root is not capped, so the output of
    `annotate history` is bounded per conductor (at most 9 versions, with
    `max_revisions` 8) and per root (64 batches) but not in total. A reader sets
    its own ceiling and treats an overflow as an error.
21. Grants cannot isolate the batch op: a child run holds its parent's grants
    with the parent's limits (engine ADR-0030 section 2), so a stage given
    `store.document` can call every op, `version` (a write) included. Which op a
    caller uses is code discipline, recorded here as a known limit. Closing it
    needs an engine ADR that lets a child narrow limits.
22. The batch read is scoped by root, conductor and settlement: the optional step
    of section 4 returns comment text only to a caller whose root and conductor
    own the batch, and only once the store holds a `revise` settlement for the
    batch's gate. A caller that skips the settlement is not stopped by a grant
    (point 21); the owner decides whether this scope is enough.
23. The answers by-product: the agent's answers are in the revise child's result,
    the version call's input and the gate summary's `store.put` input before the
    store holds them. The alternative is a staged-answers table that the child
    writes and the conductor reads by id, at the price of one more table and ADR.
24. The optional step of section 4 (comment text out of the conductor) is the
    owner's call. Without it, the by-products of section 1 hold the comment text.
    With it, `stage_bounds("revise")` grows by one attempt and the budget tests
    change.

Closed by the 2026-12-09 amendment and removed from the list: the gate grammar
as a marker line against a polled batch (the former point 5; the gate row decides,
section 5), and the engine-visible names `document.versions` and
`centurion.document@1` (the former point 15; section 4). The points are
renumbered.
