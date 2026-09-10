# 0051 — Bounded shutdown: two lease classes, a graceful deadline, and an independent force deadline

- Status: accepted
- Date: 2026-09-10

## Context

[ADR-0049](0049-on-demand-shared-host-ownership.md) settled *who owns a host*.
[ADR-0050](0050-host-retirement-and-admission-drain-serialization.md) settled *when
it may stop*, and stopped one step short of *how it stops when it is told to*.
`docs/library-consumption.md` states the remaining contract:

> Native handler cancellation is cooperative; a library cannot guarantee an
> in-process method yields. The runtime requests stop, stops admission and waits
> up to the configured graceful deadline. If it cannot drain, it reports a
> non-drained state and retains handler objects; it does not destroy live
> coroutine dependencies. The process host owns a watchdog independent of the
> serialized runtime executor. At the force deadline the host terminates the
> process, not an individual C++ handler. […] Forced exit interrupts all runs in
> that host. […] A supervisor cannot claim that killing the host killed its
> subprocess tree.

Four problems sit underneath that, and each has an obvious wrong answer.

1. **`begin_drain` proves less than a shutdown needs, and reading it more
   strongly is fatal.** ADR-0050 is explicit: returning from `begin_drain` proves
   no admitted *submission* is in flight, which is narrower than "no durable
   write", because leases are taken on the new-submission path only. Run control,
   console mutations, resumes, interaction answers and bundle installs commit
   without one. An idle retirement can live with that — it retires *because*
   nothing was running. A shutdown cannot: it ends the process, so a shutdown that
   reads `begin_drain` as "nothing is writing" terminates on top of a durable write
   it never waited for. The tempting fix is to restate the docstring. The correct
   fix is more leases.
2. **An unbounded drain is not a shutdown.** Cancellation of a native in-process
   handler is cooperative, and a library cannot make a C++ method return. A drain
   that waits forever therefore has no bound at all in exactly the case an explicit
   shutdown exists for: one handler that never yields strands the sequence
   indefinitely, and the host neither serves nor exits.
3. **A deadline that lives where the handler blocks is not a deadline.** The
   natural place to put a force deadline is the runtime — a timer, a task, a
   coroutine. Every one of those is scheduled on the executor the blocked handler
   is occupying, so the deadline stops running for precisely the reason it was
   needed. Independence has to be structural, not a comment.
4. **Forcing must not tear down what is still executing.** This milestone has
   already shipped and fixed one heap-use-after-free in this area. At the force
   deadline a native handler is *by definition* still inside a live handler object.
   Closing the listener, unwinding the process gracefully, or destroying handler
   storage all run destructors of objects a running thread is executing in. So does
   releasing an `flock` while the socket those objects answer on is still bound —
   a different failure, but the same category: an action taken on the assumption
   that the thing it touches is finished.

## Decision

### Two lease classes, one drain, and only one of them is a decision

`admission_gate` gains `enter_write()`, issuing a `quiescence_lease` counted in
its own counter alongside `admit`'s. Every drain — bounded or not — waits for
both counters to reach zero.

The two classes are not a naming convenience; they differ in what a refusal
*means* and therefore in where the lease may be taken.

An **admission lease is a decision**. Refusing one is how a new submission is kept
out of a host that is leaving, so it must be issued under the very mutex that
moves the lifecycle state — that is ADR-0050's whole serialization argument, and
it is why the lease is threaded down into `run_service` and held across the
durable write rather than probed at the edge.

A **quiescence lease is a wait**. It exists only so the drain knows the write has
not finished. It therefore may be taken anywhere that *strictly encloses* the
write, and the listener takes one for the whole of a mutating call instead of
threading it through every service method. Enclosing more than the write is
conservative in the safe direction: the drain waits slightly longer than it must
and never less, which is the error a shutdown can afford.

Both are refused in the same states, and the refusal is transient and durably
silent in both cases. That is what satisfies ADR-0048's positional rule here
*trivially* rather than by placement: the rule forbids a refusal that commits a
durable failure ahead of a replay, stranding a caller whose operation already
succeeded. A quiescence refusal writes nothing to any ledger, so the caller is
answered a retryable `unavailable` and recovers the same answer from the same
durable state against the next host. Two regression tests guard the hoisting the
rule actually forbids; neither is touched, because nothing durable moved.

What this buys, concretely, *on the transport that takes the lease*: an in-flight
`cancel_run` or `submit_console_input` that took its lease while the host was
accepting **commits, and the drain waits for it**. One that had not yet taken a
lease is refused, writes nothing, and is admitted exactly once against the next
host. There is no third branch in which such a write commits into a host that has
already terminated.

The qualifier is load-bearing and is not rhetorical hedging. The Unix listener
makes seventeen `Request*` registrations, five of which are mutations that hold no
admission lease, and this ADR leases all five. It registers `RequestPauseRun`,
`RequestResumeRun` and `RequestAnswerInteraction` **zero times** and serves none of
them: they reach the store over `tcp_listener`, which this ADR does not touch. So
"run control" is covered here only in its cancellation half. See the named gaps in
the consequences below.

### The graceful deadline bounds a wait; the force deadline bounds the process

`drain_for(bound)` moves the state under the same lock `begin_drain` uses — the
serialization is identical, only the waiting differs — and returns a
`drain_result` carrying the outcome and, on a timeout, the two counts read under
the same lock the wait released.

On `timed_out` **nothing is stopped, cleared, or assumed finished**: the gate is
left `draining`, the leases are still outstanding, the counters are intact, and the
caller may wait again. A bounded drain's only honest output when the bound elapses
is a description of what it could not wait out.

`shutdown_host` derives its outcome from that result rather than assigning one:

```
report.outcome_ = drain.outcome_ == quiesced ? drained : forced;
```

That single line is the whole of "bounded termination does not claim success". The
claim is not a field anyone sets, so there is no arrangement of this code in which
a timed-out drain reports success — and `retirement_report` stays empty on the
forced path, because ADR-0050 already made `steps_` record only steps that ran.

### The watchdog is independent by construction

`force_deadline_watchdog` owns its **own `std::thread`**, blocks on its **own
mutex and condition variable**, holds **no pointer to any handler, listener,
executor, gate, or store**, and does exactly one thing when the deadline elapses:
call an action contracted to end the **process**.

Each clause is load-bearing:

- Its own thread, posted to no executor, is why a blocked runtime executor cannot
  stop it from running.
- Its own mutex and condition variable — private, taken only by `arm`, `disarm`,
  and the watchdog thread — is why no handler can delay the wake by holding
  something. A watchdog that waited on the gate's mutex would be blockable by the
  very code it bounds.
- Holding no reference to anything destructible is why it *cannot* destroy a live
  handler object, even by accident. There is nothing reachable from it to destroy.
- The action must be an immediate process end (`_exit` or a signal), not a
  graceful teardown, for problem 4 above.

It is armed **first**, before cooperative stop is even requested, so a shutdown
whose very first step calls into a handler that never returns is still bounded. A
watchdog armed after the drain would not be armed at all in the one case it exists
for.

### The forced path does only what touches nothing that is still running

On `quiesced`, `retire_host` runs unchanged — retract, stop serving, release
ownership, terminate — and the watchdog is disarmed. This is the only path that
claims success, and it claims exactly what `retirement_report` says it did.

On `timed_out`, the endpoint record is retracted, because that touches only the
filesystem and stops any further caller joining a host that is about to die. Then
the sequence **stops**:

- `stop_serving_` is not run: closing the listener destroys objects an in-flight
  call may still be executing inside.
- `terminate_` is not run: a graceful terminator unwinds the process the same way.
- Ownership is not released, **and the session is deliberately leaked so its
  destructor cannot release it either**. `retire_host` takes the session by value
  precisely so its ordering cannot be reversed; on this path that same by-value
  ownership is the hazard, because returning would run `~startup_lock` and free
  the claim while the socket is still bound — publishing a free identity against a
  live process, which is ADR-0049's `indeterminate` state that refuses to resolve
  itself. The kernel releases the `flock` and the socket together when the
  watchdog ends the process. That is the one release that cannot be misordered,
  and the leak is bounded by the force deadline: a process that is ending leaks
  nothing that matters.

Forced exit interrupts every run in the host, and `shutdown_host` records no
outcome for any of them — not succeeded, not failed, not cancelled. Each is left
in the durable status it was in, so recovery classifies every interrupted attempt
from its own committed evidence ([ADR-0046](0046-effect-evidence-admission-and-outcome-identity.md))
and a surviving external descendant is reconciled rather than assumed dead.

### Cancellation moves the fence before the wait, not after it

`shutdown_hooks::request_stop_` runs *before* the drain, and it is where the
authoritative fence moves. What that buys is precise, and it is worth stating
precisely, because an earlier draft of this decision got it wrong.

Once cancellation has landed the activity is terminal, and
[ADR-0046](0046-effect-evidence-admission-and-outcome-identity.md)'s fourth rule
applies: a terminal activity is obsolete for **admission** whatever its generations
say. A handler that outlives the shutdown can therefore start **no new effect** —
an intent or checkpoint published afterwards is refused `conflict`. Evidence of
what had *already* run is still committed, deliberately: an uncertain surviving
effect must stay visible for reconciliation rather than vanish with the host that
observed it.

What defeats the late *response* is consequently not the publication fence but the
**acceptance** fence, and the two are separate on purpose.
`accept_reconciled_outcome` is fenced on `reconciliation_required` and on the
owning run's cancellation generation, so it refuses the proof whoever presents it,
and the cancelled run keeps its terminal outcome and its empty result. Proving what
happened never changes what the run may do.

The draft this replaces claimed the late record would come back `documentary`. It
does not, and the reason matters: `activity_repository::cancel` moves *neither*
generation — precisely the gap ADR-0046 closed by adding the terminal-status test —
so the publisher's remembered fence still matches. A `documentary` disposition comes
from a generation that genuinely moved, such as a re-leased attempt after recovery.
Asserting `documentary` here would have been asserting a mechanism that is not the
one carrying the guarantee.

Requesting stop *after* the drain loses all of it: the activity would still be live
when the handler finished, a fresh effect could be admitted into a host that is
about to be killed, and nothing would have moved to refuse it.

### ADR-0050's un-rechecked window is closed by reporting, not by reversing

ADR-0050 records that the retirement decision is taken before the drain and never
re-observed, so a submission admitted in between is committed and then abandoned.
It offers two closures: re-observe the evidence after `begin_drain`, or add a
`draining` → `accepting` path.

For an explicit shutdown the second is the wrong one. `classify_retirement`
answers `retire` unconditionally for `shutdown_requested_` because an operator
asked the host to stop; a shutdown that quietly resumed accepting because work
arrived during the drain would be overruling that, and would give one busy caller
the power to prevent a shutdown indefinitely — the same failure a liveness hold is
deliberately not allowed to cause. `lifecycle_state`'s transitions stay one-way.

So this decision takes the first. `shutdown_host` re-reads durable evidence
**after** the drain and reports it as `unresolved_work`: how many runs were still
non-terminal, how many were durably parked, how many activities need
reconciliation, and the distinct roots of the interrupted forest. The window
becomes a recorded handover instead of silent loss, which is what scenario 2673
means by "reopening shows incomplete effects and reconciliation requirements, and
descendants are accounted for".

Descendants need no separate query, and deliberately get none: a descendant *is* a
run and is already in `non_terminal_runs`. Reporting the distinct `root_run_id_`s
is what lets a reader tell a half-finished tree from unrelated runs **without
trusting a live process's account of its own children** — which is the account a
forced exit destroys, and the account a supervisor must never substitute for
evidence.

An observation that fails reports `observed_ == false`, meaning *unknown*. It never
reports *none*. A composition whose store is already closed supplies no hook and
gets the same honest answer.

### No migration

Nothing durable changes. Every mechanism here is process state (two counters, a
thread, a deadline) or a read of existing tables. Schema depth stays 28.

## Alternatives considered

**Restate `begin_drain`'s guarantee as "no durable write".** Free, and wrong: the
words would change and the leases would not. ADR-0050 identified this as the
single most dangerous thing it handed forward, and the whole point of naming it was
that the guarantee must be *earned* by taking more leases.

**Thread the quiescence lease into every service method, as the admission lease
is.** Correct, and unnecessary. The admission lease had to go there because
refusing one is a decision that must be atomic with the state transition. A wait
needs only to enclose the write, and the listener edge encloses it strictly. The
service-level version buys nothing and costs a parameter on every mutating method.

**Let the runtime own the force deadline.** The failure mode is exactly problem 3:
one blocked handler stops the executor, and everything on it — including the
deadline — stops with it. The spec is explicit that the *process host* owns the
watchdog for this reason.

**Have the watchdog cancel handlers, close the listener, or destroy the registry at
the deadline.** This is the use-after-free. At the force deadline a thread is
inside a live handler object; a watchdog that unwinds anything it is inside of is
not bounding the process, it is corrupting it. The watchdog ends the process and
nothing else.

**Release ownership before forcing, so the identity is not stranded.** ADR-0049's
reasoning appears to demand it, and inverts here. Ownership is released early on
the *drained* path because a host may stop serving and not exit. On the forced path
the host is still serving — the socket is deliberately still bound — so a released
lock would advertise a free identity against a live process. Letting the kernel
release both at once is the only ordering with no window.

**Abort the shutdown and return to `accepting` when work arrives during the
drain.** Closes ADR-0050's window structurally, and defeats the operator's
instruction while making a one-way state machine two-way. Reported, not reversed.

## Consequences

`admission_gate` grows a second counter and a second lease class; `begin_drain`
now waits on both. A composition that takes no quiescence lease is unaffected —
the counter is zero and the wait is exactly what it was — so every existing call
site and every existing test keeps its meaning.

`unix_listener::config` gains a trailing, defaulted `quiescence_` probe, and the
five mutating handlers this transport serves (`CancelRun`, `CreateConsoleSession`,
`SubmitConsoleInput`, `CloseConsoleSession`, `SelectConsoleModel`) take a lease for
the whole call. An empty probe permits everything, which is what every embedded,
test, and CLI composition gets. The two start paths already hold an admission
lease and are unchanged.

**The gaps that remain are named, and naming them is the point.** ADR-0050 listed
five classes of durable write that take no admission lease; this ADR leases the
ones the owner-only Unix listener actually serves, which is run *cancellation* and
the four console mutations. The rest are gaps with remedies, not oversights:

*Bundle installation cannot be covered by any transport probe.* No RPC installs a
bundle (ADR-0047): the host process calls `bundle_repository::install` directly. A
host that wants its installs waited for takes `gate.enter_write()` itself around
them, which is one call at the only site that performs them.

*Everything `tcp_listener` serves is uncovered, because this ADR wires one
transport.* That includes `method_pause_run` (14), `method_resume_run` (15) and
`method_answer_interaction` (18) -- the run-control and interaction writes the Unix
listener does not serve at all -- along with the workspace mutations and the
artifact-upload commits. `tcp_listener` takes neither an `admission_probe` nor a
`quiescence_probe`; it received no ADR-0050 wiring either, so it is uniformly
unleased rather than half-leased. Nothing regresses:
`engine.cpp` composes the Unix listener with neither probe set, so both transports
are equally unleased in every shipped composition today, and the probes exist for
the embedded host compositions that set them. The remedy is one task that gives
`tcp_listener` **both** probe fields and takes a quiescence lease around its
mutating dispatch arms; giving it only the second would ship an asymmetry ADR-0050
never sanctioned. Deliberately not done here and tracked as task 6720: it is a
second transport's wiring, not this task's, and it needs its own scenarios.

`shutdown_host` composes `retire_host` on the drained path rather than replacing
it, so the retract-before-release ordering and the truthful step recording stay in
one place and are asserted once.

**The watchdog must outlive the call.** It is a caller-owned parameter for exactly
this reason: on the forced path it is what ends the process *after* `shutdown_host`
has returned. A composition that constructs one as a local inside its shutdown
function will destroy it — disarming the deadline — the moment that function
returns, and will then have no bound at all. This is the sharpest edge the API has.

**The forced path retains a `host_session` past its own scope deliberately**, in a
reachable function-local static rather than through a discarded `new`. The effect
on the claim is identical; the difference is that an unreachable allocation is a
real leak LeakSanitizer is right to report, and a sanitizer finding that has to be
explained away on every run is a finding nobody reads. Anyone tempted to "tidy" the
retention away should read the forced-path ordering above first.

Task 6477 (`external-consumer`) and 6478 (`consumer-acceptance`) inherit three
things. The watchdog's `force_terminate_` is where a consumer supplies its own
process supervision, and the spec is explicit that an embedded consumer needing a
hard bound must supply an equivalent. `shutdown_policy`'s defaults match
`runtime::policy`'s `graceful_shutdown_` / `force_stop_grace_` but are **not read
from it**: nothing yet resolves a configured policy into a `shutdown_policy`, and
wiring that is composition work rather than mechanism. And `unresolved_work` is the
report a consumer fixture asserts against to prove that an interrupted run is
visibly unresolved rather than silently retried.
