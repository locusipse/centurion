# 0018 — Durable run control and safe quiescence

- Status: accepted
- Date: 2026-07-15

## Context

Centurion exposes `paused` and `cancelled` workflow projections, but an operator
request can race an evaluator, an activity worker, a retry timer, or an owned
child. Treating receipt of `/run pause` as proof that the whole run is quiescent
would permit an already-running coroutine to commit a new command or terminal
result after clients had observed `paused`. Treating cancellation as only a run
status change would leave descendants claimable and allow an expired activity
lease to commit a late result.

The daemon and its SQLite writer are the operational authority. ADR-0005 fixes
the authenticated request-ledger boundary, ADR-0010 keeps application policy out
of clients, ADR-0011 fixes console mutation atomicity, and ADR-0012 fixes
additive `centurion.v1` evolution. The existing run states, activity effect
classes, reconciliation policy, lease generations, ordered events, console-run
lineage, and startup recovery remain authoritative. This decision defines how
pause, resume, and cancel compose with those contracts before schema, service,
wire, and console implementations are added.

## Decision

### One daemon-owned control boundary

`PauseRun`, `ResumeRun`, and `CancelRun` are typed `RunService` mutations. The
console command engine calls the same daemon application operation; it does not
implement a `ConsoleService`-only mutation or update run rows directly. Every
request carries a UUIDv7 `request_id`, canonical `console_session_id`, canonical
`run_id`, and `expected_event_sequence`. The console adapter supplies its
selected session; a direct typed client must select one explicitly.

The transport authenticates the caller. The application operation then proves
that the selected, authorized console has a durable `console_run_links` path to
the target. A missing run, foreign run, missing link, or foreign console returns
the same not-found outcome. Possession of a run identifier is not authority.
Broader administrative control outside console lineage is a separate service
and authorization decision.

Validation and authorization errors are stable, bounded, and redacted. A stale
expected sequence or reuse of one request ID with a different semantic payload
is a conflict. A control that is incompatible with the authoritative state, or
whose required reconciliation is unresolved, is a failed precondition. Neither
outcome commits a ledger row, run projection, event, descendant, activity,
timer, or interaction mutation except that a first delivery may durably record
the canonical failed ledger outcome under ADR-0005. Error text never includes a
foreign identifier, prior request payload, request hash, activity payload,
credential, or unredacted provider/tool diagnostic.

### Durable intent and schema contract

Control intent is not encoded as a new run status. The run-control migration
adds these target columns to `workflow_runs`:

- `control_intent`, nullable and constrained to `pause` or `cancel`;
- `control_generation`, a non-negative integer incremented for each accepted,
  non-equivalent control transition on that run;
- `control_origin_run_id`, nullable, identifying the directly controlled run
  whose operation propagated this intent;
- `control_requested_at`, nullable UTC epoch milliseconds; and
- `cancellation_generation`, a non-negative integer incremented when
  cancellation is accepted for that run.

`control_intent`, `control_origin_run_id`, and `control_requested_at` are either
all null or all present. A `paused` run has `control_intent = pause`. A
`cancelled` run has `control_intent = cancel`. Resume clears the three nullable
intent fields but never decreases either generation. Terminal states other than
`cancelled` have no control intent.

The migration also adds `activities.cancellation_generation`, captured from the
owning run when the activity is scheduled. Activity claim, completion, failure,
retry, timer fire, and late-result admission must match the run's current
`cancellation_generation`. Existing `lease_generation` continues to identify a
worker ownership attempt; it is not replaced by the run cancellation fence.
The migration supplies reversible constraints, indexes for intent recovery and
owned-tree traversal, and defaults that preserve existing history.

These are target-schema commitments. Acceptance of this ADR does not itself
change the database or make run control executable.

### Legal transitions and achieved-state retries

The durable rules are:

- Pause may be requested for `pending`, `runnable`, `running`,
  `waiting_activity`, `waiting_retry`, `waiting_user`, or `suspended`. It first
  records pause intent; only safe-boundary reconciliation changes the projection
  to `paused`.
- Resume may be requested only for a safely `paused` target whose propagated
  pause set has no unresolved activity reconciliation. It clears the matching
  pause intent and moves eligible runs to `runnable`.
- Cancel may be requested for any non-terminal state, including `paused` and a
  run with pending pause intent. It supersedes pause, fences owned work, and
  converges the target tree to `cancelled`.
- `completed`, `failed`, and `nondeterministic` never accept a new control.
  Terminal states never transition to another state.

An exact request-ID replay with the same operation and canonical payload returns
the ledger's original semantic response. Reuse with a different operation or
payload conflicts. A new request ID asking for an already-achieved state returns
success without another domain event only when durable control history proves
that state is the result of the equivalent latest control: pause while already
paused under the same intent, resume after that pause generation has already
produced `workflow.resumed` with no intervening control, or cancel while already
cancelled by that cancellation lineage. A naturally runnable run is not assumed
to be an achieved resume. Other incompatible terminal states are failed
preconditions.

### Writer transactions and event order

The first delivery runs as one non-suspending serialized SQLite writer
transaction. It admits or replays ADR-0005's `(principal, request_id)` row,
rechecks authorization and console lineage, compares the expected run sequence,
validates the complete affected set, writes intent and generation changes,
appends all immediate events, updates projections and owned work, records the
normalized terminal ledger outcome, and commits. There is no partial descendant
or activity propagation. No transaction spans coroutine cancellation, worker
drain, reconciliation, notification, or transport output.

Pause normally has two durable boundaries. Its admission transaction appends
one `workflow.pause_requested` event to every newly affected run. A later
writer transaction, after the safe-point predicate is true, appends exactly one
`workflow.paused` event and changes that run to `paused`. Resume appends exactly
one `workflow.resumed` event to every run released by the matching propagated
pause and changes each eligible projection to `runnable`. Cancellation appends
`workflow.cancel_requested` before `workflow.cancelled` for every newly
cancelled run in the same writer transaction; it also appends the applicable
`activity.cancelled` and interaction/timer cancellation events in their owning
run histories.

Within each cancelled run, the deterministic order is
`workflow.cancel_requested`, owned activity cancellations ordered by activity
ID, timer cancellations ordered by timer ID, interaction cancellations ordered
by interaction ID, then `workflow.cancelled`. Child-run events use the child's
own cursor and the same rule. This ordering is part of replay compatibility.

Events for one run receive consecutive values after its current
`last_event_sequence`; that projection advances in the same transaction. Tree
traversal is stable by depth, then run ID, but sequences are local to each run
and no cross-run total order is promised. Committed sequence, not notification
or stream delivery, defines order. Watch/follow clients resume after a durable
cursor and can observe intent before quiescence, but never an uncommitted event.

### Safe-point and pause propagation

Acceptance of pause immediately prevents new evaluator claims, new child or
activity scheduling, activity retry admission, timer firing, and interaction
release for every run carrying that pause intent. An evaluator already in
memory receives cooperative stop and may commit no command or terminal decision
unless the control generation it observed still matches. It releases its live
Lua/C++ state; no coroutine frame is the paused representation.

Already-dispatched activity effects are not rolled back or redispatched merely
because pause was requested. A matching pre-pause worker generation may commit
its authoritative result under the existing effect and late-result policy, but
that completion cannot make the run runnable while pause intent exists. A retry
timer remains durable and does not fire. An ambiguous activity remains
`reconciliation_required`; pause cannot relabel ambiguity as absence or safe
completion.

An activity that had been scheduled but not dispatched remains in its durable
pending or retry-wait state and is not claimable while pause intent exists. It
does not prevent safe quiescence because it has no live lease or external
dispatch; resume re-enables its scheduler admission under the matching released
pause generation before any fresh workflow evaluation may claim the run.

A run is at the safe paused boundary only when it has no live evaluator claim,
no claimable or running owned activity, no unresolved reconciliation, and every
non-terminal owned child has reached the same safe boundary. Pending timers and
interactions may remain durable because pause prevents their consumption. The
safe-point transaction then changes the run to `paused`. Thus `pause_requested`
is observable intent, while `paused` is proof of durable quiescence.

Children are not detached in the initial workflow contract. Pause propagates
from the target to every non-terminal descendant that does not already carry an
independent control intent. A child independently paused before the parent keeps
its original `control_origin_run_id`; it can satisfy the parent's quiescence
predicate but parent resume does not release it. Resume releases only the
paused descendants whose origin is the controlled root and whose generation
matches that propagated pause. Parent quiescence and release are evaluated
bottom-up so a parent is never shown paused while an owned descendant can admit
new work.

### Cancellation, activities, and late results

Cancellation applies to the target and every owned non-terminal descendant,
including descendants with independent pause intent. In one writer transaction
it replaces pause with cancel intent, increments each affected run's
`control_generation` and `cancellation_generation`, cancels pending timers and
interactions, marks every non-terminal owned activity `cancelled`, increments
the activity's `lease_generation`, clears its lease owner/deadline, closes an
open attempt with the bounded cancellation reason, and marks every affected run
`cancelled`. Completed child, activity, timer, interaction, and run history is
immutable. Cancellation never means that an already-dispatched external effect
was reversed; its recorded dispatch and reconciliation evidence remains audit
history and it is never retried.

After commit the supervisor requests cooperative stop for matching live scopes.
A worker completion is accepted only when both its activity lease generation
and captured run cancellation generation still match and the activity remains
in an admissible state. A result from before cancellation therefore fails the
transactional fence even when it arrives after process restart. It may produce
a bounded diagnostic or audit observation, but it cannot change the activity,
run, budget, event cursor, console turn, or response. No late-result policy may
override an authoritative run cancellation generation.

### Supervisor wake-up, stop, and recovery

Post-commit notification is a scheduling hint. Pause and cancel admission wake
the daemon control reconciler and request stop on affected in-memory scopes;
resume wakes the workflow supervisor only after its release transaction
commits. Notification failure cannot roll back or lose intent, and a client
disconnect never cancels an accepted control.

Before ordinary runnable admission on startup, the daemon scans non-null
control intent in stable tree order. Cancel intent is completed through the same
idempotent cancellation operation and fence checks. Pause intent re-establishes
the admission stop, performs effect-aware activity lease recovery, and advances
to `paused` only when the safe-point predicate is true. A persisted `paused` run
is never auto-resumed by daemon-restart policy. A crash after intent commit but
before quiescence, between child and parent safe-point commits, or after a
domain commit but before notification therefore converges without another
accepted request or duplicated event.

### Wire and capability evolution

The implementing wire change is additive in `centurion.v1`: new RPCs, messages,
fields, and enum values receive new numbers; enums start with
`UNSPECIFIED = 0`; removed numbers and names are reserved; unknown values never
confer authorization or success. Requests expose expected sequence and durable
intent/achieved-state responses without exposing internal worker identifiers or
raw diagnostics.

Run control is advertised through a distinct health capability version and the
command catalog enables pause/resume/cancel only when the migration, repository,
application operation, supervisor reconciliation, and typed adapter are all
executable. Older clients and existing `StartRun`, `GetRun`, and `WatchRun`
semantics remain valid. Any change to safe-point meaning, propagation,
cancellation fencing, authorization scope, or event ordering requires a new ADR
and, if incompatible on the wire, a new versioned package.

## Alternatives considered

- **Move directly to `paused` when the request commits.** Rejected because an
  evaluator, activity, or child could still commit new work after clients had
  observed quiescence.
- **Represent pause request as another run status.** Rejected because it would
  mix operator intent with the execution projection and expand every existing
  state transition with transient control states.
- **Cancel only the target row.** Rejected because owned children, timers,
  interactions, and activity leases would remain executable.
- **Use only activity lease generation as the cancellation fence.** Rejected
  because lease generation identifies worker ownership, not the authoritative
  cancellation epoch of the owning run.
- **Let pause cancel active effects.** Rejected because pause is reversible and
  cannot truthfully undo an already-dispatched external effect or convert an
  ambiguous effect into an absent one.
- **Implement console-only mutations.** Rejected because typed service clients
  and console clients would acquire different authorization, idempotency, and
  recovery semantics.

## Consequences

Operators can distinguish accepted pause intent from proven quiescence, and
pause/resume/cancel races converge through durable generations and ordered
events. Cancellation has an explicit whole-tree transaction and a fence that
late worker results cannot bypass. Restart reconstructs control from SQLite,
not clients or coroutine frames.

The run-control schema, repository, service, wire, supervisor, console, and test
tasks must implement this contract together before advertising the capability.
Tests must cover every legal and illegal source state, stale sequences, exact
ledger replay and semantic key conflict, equivalent new requests, parent/child
propagation, active and ambiguous activities, timer and interaction treatment,
late generations, crash boundaries, cursor order, authorization indistinguishability,
bounded redaction, and old-client compatibility. This ADR does not implement or
claim closure of those slices, GAP-001 reconciliation, or GAP-002 child/runtime
semantics.
