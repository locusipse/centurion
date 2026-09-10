# 0050 — Host retirement: admission serialized against draining, liveness holds, and idle grace

- Status: accepted
- Date: 2026-09-09

## Context

[ADR-0049](0049-on-demand-shared-host-ownership.md) settled *who owns a host*: one
startup owner per canonical protocol/state identity, holding an `flock` for its
whole process lifetime, publishing an endpoint record only after readiness. It
deliberately stopped there. It declared `host::lifecycle_state`
(`starting` → `accepting` → `draining` → `stopped`) as vocabulary, wired it to
nothing, and left the question this decision answers: **when may a host stop?**

`docs/library-consumption.md`'s "On-demand lifecycle" section states the contract:

> An idle timer is configurable; 60 seconds is a proposed initial default.
> Runnable work, active effects, and unresolved reconciliation keep the host
> alive. Durably parked user interactions may survive shutdown. Retry timers keep
> the initial host alive until due. […] Admission and entry into draining share a
> serialized decision boundary. Rejected or uncertain submissions retry with the
> same durable request ID after reconnect.

Four problems sit underneath that paragraph, and each has an obvious wrong answer.

1. **"Serialized" is not a flag.** The natural implementation of a drain is a
   `draining` boolean that the admission path reads. It does not work. Between
   the read and the durable commit there is a window, and a host that flipped the
   flag and declared itself quiesced can have a submission commit into it
   afterwards. Whether anything notices depends on thread timing, which means the
   failure is rare, non-reproducible, and lands as durable state that no
   subsequent host expects.
2. **A refusal in the admission path is positionally dangerous.**
   [ADR-0048](0048-bundle-admission-lifecycle.md) established that a refusal
   reading mutable host state is safe only *after*
   `bundle_repository::replay_start`, and ADR-0049 restated it as binding on this
   task specifically. The reason is not abstract: a caller whose start already
   committed, and whose acknowledgement was lost, retries the same request
   identity to recover its run id. A refusal ahead of the replay answers that
   caller `unavailable` and it never gets the run id back from this host.
3. **"Idle" is not the absence of runnable work.** A host with nothing runnable
   may still be holding a retry timer that has not fired, an integration fixture
   that is mid-session, or reconciliation it has not finished. Meanwhile things
   that *look* like retention are not: a durably parked interaction, and a passive
   watcher. Getting the set wrong in one direction abandons work; in the other it
   produces a host that never exits.
4. **A host that stops serving but does not exit still holds its `flock`.**
   ADR-0049's most load-bearing consequence. The identity stays claimed against a
   process that no longer serves, and because the lock is the *only* liveness
   authority, nothing can recover it. Idle retirement is precisely the code path
   most likely to get this wrong, because "stop accepting" reads like the whole job.

## Decision

Add a `:retirement` partition to `centurion::host` (`src/lib/host/retirement.cppm`)
owning four things: the admission gate, the liveness-hold registry, the idle
decision, and the retirement sequence. `lifecycle_state` moves into it from
`host.cppm`, because this is the decision that makes it load-bearing.

### Draining is decided against leases, not against a flag

`admission_gate::admit()` returns an `admission_lease` — an opaque
`std::shared_ptr<void>` — and `begin_drain()` does not return until every lease
issued before the transition has been released. Both operate under one mutex, so
the transition is totally ordered against every admission.

A submission is therefore on exactly one side of the boundary, and there is no
third option:

- **It got a lease.** The drain waits for it, so the submission is durably
  *committed* before the host can consider itself quiesced.
- **It got no lease.** Nothing durable was written, so the identical request
  identity is admitted exactly once against the next host that accepts.

There is no branch in which a submission commits into a host that has finished
draining, because committing requires a lease and draining does not complete
while one is outstanding. This is scenario 2671's "no acknowledged submission
disappears, and no effect is duplicated", and it is a structural property rather
than a timing one.

What the lease establishes is *committed*, not *retained*. The distinction is
recorded in Consequences below as a gap this decision does not close, because
`retire_host` takes no evidence and re-checks none: a submission admitted between
`classify_retirement` answering `retire` and `begin_drain` acquiring the mutex is
waited for and committed, and then left behind by a host that retires anyway. It
is not lost — the run is durable and runnable, and on-demand ownership (ADR-0049)
starts a host for it on the next submission or resume — but that is a self-healing
property of the ownership model, not a structural property of this gate, and this
ADR previously asserted it as the latter.

The lease is held **across the durable write**, not probed and dropped. That is
the entire difference from a flag, and it is asserted at both levels, because
asserting it at one proves nothing about the other.

At the gate level, `tests/host` runs one harness twice over 32 submitters: once
through the gate, where a commit after the drain reports itself finished must
never happen, and once through a plain `draining` flag, where one is *required* to
happen. Both sections park every admitted submitter inside its write on a latch,
so the interleaving is chosen by the test rather than by the scheduler; the only
difference between them is whether the thing declaring quiescence can wait. That
exercises `admission_gate` over a synthetic commit, not the admission path.

At the service level — where the integration claim actually lives —
`tests/daemon` drives the real `run_service` with a bare `gate.admit()` probe and
blocks the *clock* instead, at the last read before `create_run` opens its
transaction, then requires two things: that the drain has not completed at that
instant, and that the drainer, sampling `workflow_runs` the moment `begin_drain`
returns, already sees the committed row. The acceptance criterion for those
assertions is the mutant they exist to exclude: brace-scoping `lease` in
`start_bundle_run` so it is released as soon as the probe returns must make them
fail. An earlier version of this test blocked inside the probe, held its own lease
for the duration, and survived that mutant.

### The type erasure is deliberate

`run_service` holds a lease without linking `centurion::host`. The seam is two
aliases in `src/lib/daemon_service/admission.hpp`:

```
using admission_lease = std::shared_ptr<void>;
using admission_probe = std::function<admission_lease()>;
```

An **empty** probe admits everything, which is what every embedded, test, and CLI
composition that owns no host lifecycle gets — those have nothing to drain, so
gating them would refuse work for a transition that can never happen. The
dependency direction stays host → service, matching ADR-0049's placement of
`centurion::host` above the client and service layers, and no CMake edge is added
to `daemon_service`.

### Where the refusal sits, and the asymmetry between the two start paths

For `start_bundle_run` the refusal sits **after** `replay_start`, at the position
ADR-0048 and ADR-0049 both name. That buys the better of the two behaviors
scenario 2671 permits, and it buys it for the right callers: a submission that
already committed still replays and still gets its run id back *even while the
host drains*, while only a genuinely fresh submission is refused. The refusal is
`error_code::unavailable` and writes nothing, matching the existing transient
refusal for a missing bundle authority.

`start_run` cannot have the same property today and is refused **before**
`create_run` instead. It performs no in-service replay — `create_run` replays the
identity inside its own `BEGIN IMMEDIATE` — so there is no position that is both
after the replay and before the commit. The available alternative,
`create_run`'s `deterministic_failure`, is exactly what ADR-0048 forbids here: it
commits a durable failure row, which under an identity that already succeeded
strands that caller permanently.

The cost of the asymmetry is bounded and worth naming precisely: because the
refusal writes nothing, a `start_run` caller whose start already committed is
answered `unavailable` rather than its run id, and recovers that run id by
retrying the identical identity against the next host, which replays it. Nothing
is lost; one recovery takes an extra round trip. The closure — surfacing a
transient-refusal hook from `create_run` alongside `deterministic_failure`, so
the refusal can be consulted after the replay inside the same transaction — is a
store change and is left to task 6476 or later.

### Idle retirement is a conjunction, and its order only chooses the reason

`classify_retirement` is a pure function of `retirement_evidence`, in the same
spirit as ADR-0049's `classify_stale_endpoint`: no I/O, no handles, exercised
across its truth table with no database and no processes.

| checked | answer when true |
|---|---|
| `shutdown_requested_` | `retire` |
| `runnable_work_` or `reconciliation_pending_` | `active_work` |
| `armed_timer_` | `armed_timer` |
| `liveness_holds_ > 0` | `liveness_held` |
| `idle_for_ < idle_grace_` | `within_grace` |
| — | `retire` |

Retiring requires *all* of those to be false; the order decides only which
blocking reason gets reported. Two consequences are load-bearing.

**Zero grace is still safe.** The grace is the last conjunct, never a substitute
for the others, so an operator who configures `idle_grace_` to zero gets "retire
on safe idle" rather than "retire immediately". Scenario 2672 asks for exactly
that, and here it falls out of the ordering instead of being a special case
someone has to remember to write.

**An explicit shutdown proceeds through every hold.** `shutdown_requested_` is
checked first. A hold that could veto a shutdown would let one integration strand
a host its operator has asked to stop, which is scenario 2688's second half. What
happens to work still in flight when a shutdown proceeds is the drain sequence's
problem (task 6476), not this decision's.

### What does *not* retain a host, and why it is carried anyway

`parked_interactions_` appears in the evidence and changes no answer. Scenario
2672 requires that durably parked work with no liveness hold survives retirement
and that a later answer resumes it, so parking must not retain a host. The field
is carried and deliberately ignored rather than omitted, because "parked does not
retain" and "the code never read the field" are indistinguishable from the
outside; carrying it makes the decision auditable, and the test asserts the
*invariance* — flipping the field changes no answer anywhere in the truth table —
rather than a single output.

Passive watchers are handled one level further down, structurally: they never
reach the evidence at all. A follow stream writes no non-terminal run, and
`observe_retirement_evidence` reads nothing else about connections. The reconnect
half of scenario 2672 needs nothing new — `client::watch_run`'s client-local
durable cursor (task 6471) already resumes strictly after the last accepted
sequence — so "passive watchers reconnect without keeping execution alive" is the
conjunction of an existing mechanism and this decision's silence about watchers.

### History cannot retain a host, structurally

`observe_retirement_evidence` reads `workflow_repository::non_terminal_runs`, so a
completed, failed, or cancelled run is not filtered out of the decision — it is
never presented to it. Scenario 2667's inspection, which starts a host, finds no
runs, and leaves terminal rows behind, therefore holds nothing alive even if the
decision were wrong about what retention means. An observer that read all runs
and classified them would keep a host alive forever after its first completed
workflow.

`classify_run_retention` maps each non-terminal status to `active`, `timer`, or
`parked` in an exhaustive switch with no default, so adding a run status is a
compile error here rather than a run silently defaulting into "retains nothing"
and being abandoned, or "retains everything" and pinning a host forever.
`waiting_retry` is `timer`, `waiting_user` and `paused` are `parked`, and
everything else non-terminal is `active`.

**`timer` is currently unreachable, and scenario 2672's "a pending retry timer
retains the initial host until due" is in fact observed through `active`.** Retry
timers are per *activity*, not per run: `durable_timers` constrains `timer_type`
to `activity_retry` (`migrations/0003_durable_timers.up.sql`), and scheduling one
moves the *activity* to `waiting_retry` while the run sits in `waiting_activity`,
which classifies `active`. No production path writes `run_status::waiting_retry`
at all — every occurrence outside tests is a name mapping or a display switch. The
retention outcome is therefore correct, but it is reached by a different conjunct
than `armed_timer`, and this ADR previously named the wrong one.

The mapping is kept rather than deleted, because it is the right answer for the
status if the engine ever writes it and deleting it would stop the exhaustive
switch from guarding that status; the tests are explicit that this leg covers a
status production does not produce. Observing the pending set by reading
`durable_timers` directly, rather than inferring it from run status, is handed to
task 6476 below.

### Restart re-establishes required holds before admission, structurally

`admission_gate::open` takes the liveness registry and refuses to leave
`starting` while any required hold is missing. Scenario 2688's "restart
re-establishes required holds before admission" is therefore not an ordering a
composition may choose for itself: a restarted host that forgot a hold cannot
reach `accepting`, so there is no window in which it admits work it is not yet
equipped to run.

Holds are counted per name rather than deduplicated, so two fixtures of one
integration each release only their own claim.

### The retirement sequence owns the session, so its ordering cannot be reversed

`retire_host` takes the `host_session` **by value**. ADR-0049 requires that a
host retract its endpoint record *before* releasing ownership, because the
reverse leaves a published record naming a live process against a free lock —
`classify_stale_endpoint`'s `indeterminate` row, which refuses to reclaim and
which nothing can resolve. Taking the session by value puts the `startup_lock`'s
destruction inside this function, after the retraction, and no arrangement of
caller code can reorder the two.

The order is: drain → retract → stop serving → release ownership → terminate. The
socket is unbound while the lock is still held, so the identity is never free at
a moment when this host is still answering on the path a replacement will bind.

ADR-0049's first constraint gets two answers rather than one, because it is the
one most likely to be got wrong. Ownership is released **explicitly**, and before
`terminate_` runs, so even a composition whose terminator does nothing has freed
the identity rather than stranding it. And an empty `terminate_` is reported in
the `retirement_report` rather than tolerated, so a host that stops serving and
does not exit is visible instead of silent. The report records the steps in
execution order, which is what the test asserts against: the *end* state of the
correct order and the reversed one is identical — record gone, lock free — so
only the order distinguishes them.

### No migration

Consistent with ADR-0049 and for the same reason: this is process-lifetime state
whose correct behavior after a crash is to *not* survive, which is the opposite
of what the durable store guarantees. Nothing here adds a column, a table, or a
row. The only durable state consulted is state that already exists.

## Alternatives considered

- **A `draining` boolean read by the admission path.** Rejected above, and the
  test suite carries it as an executable positive control rather than as an
  argument: it loses submissions, reproducibly.
- **A reader-writer lock held across every admission, with the drain taking the
  write side.** Equivalent in effect and rejected on the seam: it would put a
  `std::shared_lock` in `run_service`'s signature and with it a dependency on
  whatever type owns the mutex. The lease erases to `shared_ptr<void>` and keeps
  `daemon_service` free of `centurion::host`.
- **Refusing a drained submission durably, through `create_run`'s
  `deterministic_failure`.** Rejected: a drain is not a decision about a request.
  Committing it means the identical identity replays the refusal forever, so an
  acknowledged submission is lost to a transition that has nothing to do with it.
- **Refusing with `failed_precondition` or a new `retiring` code.** Rejected:
  `unavailable` already means "a required service is not ready", already maps to
  gRPC `UNAVAILABLE`, and is already what the admission path returns for a
  missing bundle authority. ADR-0049 separately fixes that a *drained caller*
  gets `instance_retired` from `verify_session_current`; that is the session
  check's vocabulary and is unaffected.
- **Treating a durably parked interaction as retention.** Rejected: it is the
  reading that produces a host which never exits, since a question nobody answers
  parks forever. Scenario 2672 requires the opposite, and the liveness hold is the
  mechanism for an integration that genuinely does need the host to stay.
- **Letting a liveness hold defer an explicit shutdown.** Rejected: one
  integration could strand a host indefinitely against its operator's instruction.
- **Deciding idle from a count of live connections.** Rejected: it makes a passive
  watcher retain execution, which scenario 2672 forbids, and it makes client
  disconnection behave like cancellation, which the spec forbids separately.
- **Terminating the process without releasing ownership first, on the ground that
  the kernel frees the `flock` on exit.** True but fragile: it makes correctness
  depend on the terminator actually terminating, which is the exact failure
  ADR-0049 names. Releasing explicitly costs nothing and fails safe.

## Consequences

`run_service` gains one optional constructor parameter, trailing and defaulted,
so every existing call site is source-compatible and every composition that
supplies nothing behaves exactly as before. `local_start_run`,
`local_start_bundle_run`, and `unix_listener::config` thread it through, which is
what lets a real host — which owns the long-lived state the per-RPC,
stack-constructed `run_service` cannot — supply the gate.

`centurion::host` still composes no runtime: `retire_host` takes its
stop-serving and terminate actions as hooks because this library owns no `main`
and constructs no listener.

Task 6476 (`host-shutdown`) inherits seven things.

`admission_gate::begin_drain` is the serialized boundary an explicit shutdown
enters through. Returning from it proves **no admitted submission** is still in
flight — deliberately narrower than "no durable write", which is what an earlier
draft of this ADR and of the `begin_drain` docstring claimed. Leases are taken on
the new-submission path only, so `resume_run`, interaction answers, run control,
console starts and bundle installation all commit without one and are not waited
for. That scope is correct for scenario 2671, which is about submissions at the
accepting-to-draining boundary; a shutdown that read the stronger promise would
terminate on top of writes it never waited for. Bounding those is 6476's.

`retire_host` is the ordered sequence, and an explicit shutdown differs from an
idle retirement only in what decided it, not in what it does. Its report now
records only the steps that actually ran and accumulates every failure rather than
keeping the first, so shutdown reporting can be built on it: a retirement whose
retraction failed *and* whose composition supplied no stop-serving hook — a socket
still answering on a path whose record could not be removed — previously reported
neither fact and claimed both steps in `steps_`.

`classify_retirement` already answers `retire` for `shutdown_requested_`
regardless of holds, so the "explicit shutdown proceeds" half is done; what
remains is bounding how long owned work is given to finish, which is the "explicit
limits" the spec names and which this decision does not address.

**The retirement decision is not atomic with the drain.** `retire_host` takes no
evidence and re-checks nothing, so a submission that takes a lease between
`classify_retirement` answering `retire` and `begin_drain` acquiring the mutex is
waited for, committed, and then abandoned by a host that retires anyway, leaving a
durable runnable run with no host. On-demand ownership self-heals it, which is why
it is a recorded gap rather than a defect, but closing it structurally needs
either evidence re-observed after `begin_drain` or a way back from `draining` to
`accepting` — and `lifecycle_state`'s transitions are deliberately one-way, so a
genuine abort is a change to the state machine this ADR fixes. It belongs with the
shutdown sequence, which is where the decision and the drain become one call.

Reading `durable_timers` for the pending-retry set, so retention by a timer is
observed rather than inferred from a run status the engine never writes, is the
second correction handed forward.

And the `start_run` positional asymmetry above is the one piece of debt handed
forward with a named closure.
