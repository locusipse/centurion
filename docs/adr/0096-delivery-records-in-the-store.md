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
point 21 asked whether a first merge may ship that way.

The owner's rule of 2026-12-09 says no: application data is recorded in
Centurion's store. This ADR records the delivery chain's pull request, reviews
and decisions there. The rules of
[ADR-0094](0094-gates-answers-and-steering-in-the-store.md) sections 0 and 1
apply: the conductor writes through `store.put` with the record kinds
`pull_request`, `review` and `decision`, keyed by root run, writer run and a
stable key.

No engine change is needed.

## Decision

### 1. Migration `0006_delivery_records`

Every primary key includes `writer_run_id`, so two conductors under one root
do not collide.

- `pull_requests(run_id, writer_run_id, verdict, reason, title, body, branch,
  head, sha256, recorded_at_ms, PRIMARY KEY (run_id, writer_run_id))`. One row
  per conductor run. It is written between `render_pr` and the `pr` gate.
- `reviews(run_id, writer_run_id, round, actor, summary, lenses_json,
  truncated, files_changed, verdict, sha256, recorded_at_ms, PRIMARY KEY
  (run_id, writer_run_id, round))`, with the child
  `review_findings(run_id, writer_run_id, round, position, ..., PRIMARY KEY
  (run_id, writer_run_id, round, position), FOREIGN KEY ... REFERENCES reviews
  ON DELETE CASCADE)`, whose columns are the fields of the findings schema of
  ADR-0091 section 5. A review is written after the review stage, the
  synthesized verdict included.
- `decisions(run_id, writer_run_id, round, action, reason, blocking,
  acceptance_json, steps_json, rework_json, sha256, recorded_at_ms, PRIMARY KEY
  (run_id, writer_run_id, round))`. `acceptance_json` holds every check as
  `{name, passed}`, `steps_json` every step as `{id, passed, commit, failure}`
  and `rework_json` the findings sent back. A decision is written after
  `decide`. When the conductor escalates before `decide`, it writes a decision
  with action `escalate` and the bound's reason, so every round has one.

### 2. The conductor

The conductor writes with `store.put` on the pattern of `record_plan`: one
attempt reserved for each review, each decision and the pull request, a
`record_conflict` or a `store_unavailable` ends the run, and a bundle holds
`store.put` for the kinds it writes. The `pr` gate text names
`centurion pr show RUN`.

The build stage's step-review findings and fix passes stay in the build child's
result, a by-product (open point 2).

### 3. Readers

- `centurion pr show RUN [--writer W] --json`, format
  `centurion.pull_request.v1`.
- `centurion review show RUN [--writer W] [--round N] --json`, format
  `centurion.review.v1`, which includes the round's decision.
- When a root has more than one writer and none is chosen, the command lists
  the writers and exits 2. Other exit codes follow ADR-0094 section 7.

Both read the store only: no daemon, no engine database.

## Alternatives rejected

- **PK without `writer_run_id`.** Two conductors under one root would conflict
  on `record_conflict` for unrelated content.
- **A decision only after `decide`.** An escalation before it would leave a
  round with no outcome in the store.
- **One generic delivery table.** It gives up the foreign key from findings to
  their review and the typed columns the readers need.

## Consequences

- A delivery run leaves a pull request, its reviews and findings and a
  decision per round in the store, and a person reads them with `pr show` and
  `review show` without the daemon.
- Each round reserves more attempts, so the documented sizing may escalate
  earlier; the quickstart's `attempt_budget` is rechecked.
- The end codes and the completion result do not change.

## Open points

For the owner to decide before this ADR is accepted:

1. The `pr_title` and `pr_body` copies in the conductor's completion result are
   a by-product of the record.
2. The build stage's step-review findings and fix passes stay in the engine as
   a by-product.
3. Principal scoping of `pr show` and `review show` when no engine is
   reachable (ADR-0094 open point 3).
4. Closes [ADR-0091](0091-the-delivery-chain.md) open point 21, if accepted.
