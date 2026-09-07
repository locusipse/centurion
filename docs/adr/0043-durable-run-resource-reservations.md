# 0043 — Durable run resource reservations

- Status: accepted
- Date: 2026-09-06

## Context

The library-consumption runtime must publish a safe effective configuration and
enforce its resource ceilings across every activity descendant of one workflow
run. A process-local counter is insufficient: an activity can crash after
capacity is admitted or an effect is dispatched, and recovery must not make the
same capacity available to a retry without evidence of actual consumption.

The existing `activities` and `activity_attempts` records provide fenced lease
ownership and dispatch state, but do not record the run policy, a reservation,
actual usage, or whether consumption is still uncertain. Adding those facts
changes the durable replay model and SQLite invariants.

## Decision

Freeze a canonical, non-secret resource-policy document and its redacted
fingerprint with each admitted `workflow_runs` row. The document contains
absolute input, result, evidence, activity-concurrency, attempt, deadline and
only trustworthy adapter token/cost ceilings. Invocation settings override a
selected profile, which overrides compiled defaults before the run is admitted.
Secret values are neither stored in this document nor included in its
fingerprint or diagnostic projection.

Add a `run_resource_budgets` projection keyed by run identity and an
`activity_attempt_resource_reservations` record keyed by concrete attempt
identity. A claim transaction creates the attempt and its reservation together,
after proving the request fits the frozen ceiling, settled usage, and all live
or uncertain reservations for that run. A reservation records the requested
resource vector and is immutable except for one fenced settlement transition.

Completion or classified safe failure atomically records actual bounded usage,
settles exactly that attempt's reservation, and updates the run projection.
Repeating the same terminal transition observes the existing settlement;
different usage under the same attempt identity is a conflict. Lease expiry,
process loss, or missing usage evidence changes the reservation to `uncertain`.
It remains charged until a reconciler records authoritative actual usage or a
separately authorized terminal policy resolves it. Recovery reconstructs the
budget entirely from durable rows; it never resets a run budget or releases an
uncertain reservation merely because a worker restarted.

The activity repository remains the sole owner of these transitions. Runtime
extensions receive only remaining-budget projections and cannot widen a frozen
ceiling. A requested token or cost ceiling is refused before admission unless
the selected adapter declares trustworthy accounting for it.

The implementation adds a reversible migration pair, typed store requests and
projections, and repository tests for atomic claim/reservation, idempotent
settlement, exhaustion, restart reconstruction, and uncertainty retention.
`docs/data-model.md` records the tables and state transitions in the same
change.

## Alternatives considered

- Keep reservations only in the runtime process: rejected because a crash can
  reset capacity and permit duplicate consumption.
- Reserve at activity scheduling only: rejected because an activity may never
  dispatch, which would permanently consume capacity without an attempt record.
- Release every reservation on lease expiry: rejected because a dispatched
  effect can have consumed an unknown amount.
- Treat token and cost ceilings as advisory when an adapter cannot report
  usage: rejected because the runtime would claim enforcement it cannot prove.

## Consequences

New workflow starts carry a frozen policy and fingerprint, and existing legacy
runs receive an explicit legacy-unbounded policy rather than a synthetic
current default. Consumers can inspect non-secret effective settings and
remaining capacity. The activity schema and repository completion/recovery
transactions grow, and every new resource-accounted extension must report a
bounded request and actual usage.

The unresolved implementation choice is the exact first-release resource
vector for existing builtin activities. The recommended choice is to account
activity slots and canonical input/result/evidence byte lengths now, while
refusing token/cost ceilings for builtins until an adapter supplies trustworthy
usage. This preserves honest enforcement without inventing provider policy.
