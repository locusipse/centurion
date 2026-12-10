# 0096 — Delivery records in Centurion's store

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece e
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[ADR-0091](0091-the-delivery-chain.md) (proposed) has the conductor keep the
pull request title and body, each review's findings and verdict, and each
decide result in the stages' results and its own state, which is the engine's
history. [ADR-0093](0093-centurions-store-and-the-plan-table.md) section 6
listed them as data that is still only in the engine, and ADR-0091 open
point 21 asked whether a first merge may ship that way. The request that
started the run (its task, specification path, branch and limits) was in the
same position: the run's input was its only record.

The owner's rule of 2026-12-09 says no: application data is recorded in
Centurion's store. This ADR records the delivery chain's request, pull request,
reviews and decisions there. The rules of
[ADR-0094](0094-gates-answers-and-steering-in-the-store.md) sections 0 and 1
apply: the conductor writes through `store.put` with the record kinds
`delivery_request`, `pull_request`, `review` and `decision`, keyed by root run,
writer run and a stable key.

No engine change is needed.

## Decision

### 1. Migration `0006_delivery_records`

Every primary key includes `writer_run_id`, so two conductors under one root
do not collide. Each text has a byte bound in the table and in the store module
(`centurion.store`), and the module checks it before the row is written.

- `pull_requests(run_id, writer_run_id, verdict, reason, title, body, branch,
  head, sha256, recorded_at_ms, PRIMARY KEY (run_id, writer_run_id))`. One row
  per conductor run. `verdict` is `done` or `escalated`; `reason` is at most
  2048 bytes and may be empty; `title` is one line of at most 200 bytes; `body`
  is at most 16384 bytes; `head` is null when no worktree was ever read. It is
  written between `render_pr` and the `pr` gate, under the key `pr`.
- `reviews(run_id, writer_run_id, round, actor, summary, lenses_json,
  truncated, files_changed, sha256, recorded_at_ms, PRIMARY KEY (run_id,
  writer_run_id, round))`, with the child `review_findings(run_id,
  writer_run_id, round, position, severity, scope, title, detail, path, line,
  lens, PRIMARY KEY (run_id, writer_run_id, round, position), FOREIGN KEY
  (run_id, writer_run_id, round) REFERENCES reviews ON DELETE CASCADE)`, whose
  columns are the fields of the findings schema of ADR-0091 section 5. A review
  is written after the review stage, under the key `<round>`, the synthesized
  verdict included (the one the conductor gives when a step failed and no
  review ran: `files_changed` is then null). The row is the verdict: the
  draft's separate `verdict` column is dropped.
- `decisions(run_id, writer_run_id, round, action, reason, blocking,
  acceptance_json, steps_json, rework_json, sha256, recorded_at_ms, PRIMARY KEY
  (run_id, writer_run_id, round))`. `action` is `done`, `rework_build`,
  `rework_plan` or `escalate`. `blocking` is how many findings of the round's
  verdict stop the work (the findings are in `review_findings`).
  `acceptance_json` holds every check as `{name, passed}`, `steps_json` every
  step as `{id, passed, commit?, failure?}` and `rework_json` the findings sent
  back (`{summary, findings}`), null when the round was not sent back. A
  decision is written after `decide`, under the key `<round>`. When the
  conductor escalates before `decide`, it writes a decision with action
  `escalate` and the bound's reason, under the round that did not complete
  (the number after the last decided round), so every round the run reached has
  one. The acceptance and step outcomes of that decision are those the round
  had produced, possibly none.

The rounds are 1 to 99. The digest of a record is the SHA-256 of its canonical
serialization (compact JSON, fixed key order).

### 2. The conductor

`store.put` accepts the four kinds (ADR-0094 section 1 lists the writers). The
value of each is a closed object of the columns above; the key is `request` for
the delivery request, `pr` for a pull request and the round's number for a
review and a decision. The input digest of `centurion.store@1` changes.

The conductor writes with `store.put` on the pattern of `record_plan`: one
attempt reserved for each review, each decision and the pull request, a
`record_conflict` or a `store_unavailable` ends the run, and a bundle holds
`store.put` for the kinds it writes. The `pr` gate text names
`centurion pr show RUN`.

Each write is `delivery.RECORD_ATTEMPTS` (1) attempt. The review and decide
stages' bounds include their record (`stage_bounds` gives 11 for a review of
three lenses and 7 for decide), and the spec stage's includes the request's
(`stage_bounds` gives 12). A round whose step failed has no review stage:
the conductor then checks and reserves the one attempt of the synthesized
review's record itself, before it writes, and escalates when it does not fit
like any stage. The last stretch's two writes (an
escalation's decision and the pull request) join the two gates and the two path
reads in `HELD_ATTEMPTS`, which is 12. The conductor reads nothing back from the
store.

The build stage's step-review findings and fix passes stay in the build child's
result, a by-product (open point 2).

### 3. Readers

- `centurion pr show RUN [--writer W] --json`, format
  `centurion.pull_request.v1`.
- `centurion review show RUN [--writer W] [--round N] --json`, format
  `centurion.review.v1`, which includes the round's decision.
- `centurion request show RUN [--writer W] --json`, format
  `centurion.delivery_request.v1` (section 4).
- When a root has more than one writer and none is chosen, the command lists
  the writers and exits 2. Other exit codes follow ADR-0094 section 7.

All three read the store only: no daemon, no engine database.

### 4. The delivery request (migration `0007_delivery_requests`)

What a person asked the run to do is application data, and until now the run's
input was its only record. The conductor records it first (before it reads the
repository or spends anything), so a run that ends at once still has its request
on record, and the row stays when the run is gone.

`delivery_requests(run_id, writer_run_id, prompt, spec_path, branch,
shape_name, max_rounds, fix_rounds, max_revisions, attempt_budget,
budget_micro_usd, max_call_micro_usd, lenses_json, block_on_major, sha256,
recorded_at_ms, PRIMARY KEY (run_id, writer_run_id))`. One row per conductor run, written under
the key `request`. `prompt` is 1 to 40960 bytes (newlines and tabs allowed),
`spec_path` and `branch` are at most 256 and 255 bytes, `shape_name` is one line of
at most 64 bytes, `max_rounds` is 1 to 5, `fix_rounds` 0 to 3, `max_revisions` (the
spec gate's limit, [ADR-0092](0092-spec-annotations-and-the-revision-loop.md)
section 7) 0 to 8, `attempt_budget` 1 to 4096. Money is whole micro-USD (`budget_micro_usd` at most 100000000,
`max_call_micro_usd` at most 20000000), converted by the conductor from the
input's decimal numbers, so the row holds no fraction. `lenses_json` is the list
of 1 to 3 review lens names. The shape's instructions and template, the
acceptance checks, the check programs, the repository note and the model and
effort choices are not recorded: they configure the run, and the task and the
limits are what a reader asks about.

- The conductor writes it as its first call of `centurion.store@1`, under the key
  `request.store`, with `delivery.RECORD_ATTEMPTS` (1) attempt. The spec stage's
  bound includes it. A refusal of other content under the key ends the run
  `record_conflict`, and any other failure `store_unavailable`, with the message
  "the delivery request could not be recorded" and "Nothing was spent".
- `centurion request show RUN [--writer W] [--json]` reads it from the store
  alone, whether or not the run produced a pull request. Its JSON,
  `centurion.delivery_request.v1`, has the columns above as keys (the lenses as
  a list) with `format`, `run_id`, `writer_run_id`, `sha256` and
  `recorded_at_ms`. Exit codes follow section 3.
- The run's input stays in the engine as the by-product: the stages need it, and
  the conductor reads the values it just recorded from it in memory. The pull
  request text and the gate texts are built from those values; no Centurion
  reader reads the input. `pr show` shows the pull request and does not repeat
  the request.

**Amended 2026-12-10.** `max_revisions`, the conductor input piece f adds
(ADR-0092 section 7, default 3), was recorded only in the engine run's input,
so the row and `request show` had no revisions limit while the spec gate said
"N of 3 revisions left". It is a limit of the request like `max_rounds`, and
the row now holds it: ADR-0092's migration `0008_spec` adds the column
(`not null default 3`, `check (max_revisions between 0 and 8)`), the conductor
records the resolved value, it is part of the record's canonical form and
digest (a replay with the same value changes nothing, another value under the
key is `record_conflict`), and `request show` prints it (text `spec revisions
N`, JSON key `max_revisions`). The column is not null because every delivery
run resolves the limit, a value of 0 already means no revision, and no writer
produces a request without one; the default fills only a row written by a
store from before the migration, with the value the conductor resolves when the
input omits it. Nothing is released, so the `centurion.delivery_request.v1`
format keeps its name.

## Alternatives rejected

- **The run's input as the record of the request.** It is the engine's history,
  which no reader of Centurion reads, and it holds the whole shape and the
  acceptance programs. A row with the task and the limits is what `request
  show` and Explorer read.
- **`delivery start` writes the row.** The command could write it before the run
  exists, but a run started another way (`run start` of the conductor bundle, a
  restart under `serve`) would have no row, and the writer would not be the run
  the other rows name. The conductor writes it, as it writes every other record.
- **Money as REAL.** A float is a different digest on another platform. Whole
  micro-USD is exact.

- **PK without `writer_run_id`.** Two conductors under one root would conflict
  on `record_conflict` for unrelated content.
- **A decision only after `decide`.** An escalation before it would leave a
  round with no outcome in the store.
- **One generic delivery table.** It gives up the foreign key from findings to
  their review and the typed columns the readers need.

## Consequences

- A delivery run leaves its request, a pull request, its reviews and findings
  and a decision per round in the store, and a person reads them with `request
  show`, `pr show` and `review show` without the daemon.
- Each round reserves more attempts, so the documented sizing may escalate
  earlier; the quickstart's `attempt_budget` is rechecked.
- The end codes and the completion result do not change. The failure message of a rejected gate holds the gate's key and
  `centurion gate list RUN` and no reason, and the run's log lines hold the decision's action and not its reason: both go into
  the engine's failure and completion record, and the store is the record of the reason (ADR-0094 section 4).

## Open points

For the owner to decide before this ADR is accepted:

1. The `pr_title` and `pr_body` copies in the conductor's completion result are
   a by-product of the record.
2. The build stage's step-review findings and fix passes stay in the engine as
   a by-product.
3. Principal scoping of `pr show` and `review show` when no engine is
   reachable (ADR-0094 open point 3).
4. Closes [ADR-0091](0091-the-delivery-chain.md) open point 21, if accepted.
5. The boundary check finds no application word in the registrations these
   records add (they are `store.put` kinds, carried as opaque input). The kinds
   `pull_request`, `review` and `decision` appear in the conductor's grant as
   opaque JSON (ADR-0094 open point 9).
6. The delivery stage bundles keep the names `centurion-delivery-spec` and
   `centurion-delivery-plan` (ADR-0094 open point 10).
7. The request keeps the task and the limits and leaves the shape's text, the
   acceptance checks and the model choices in the run's input (section 4).
   Whether the checks, which a person wrote and may want back, belong in the
   record is the owner's call; adding them is a new migration.
8. The key of the request's activity is `request.store` and its record kind is
   `delivery_request`; both are Centurion's words in opaque inputs, outside the
   boundary check (ADR-0094 open point 9).
