# 0054 — A Lua liveness hold is a journaled decision on a new frozen engine version

- Status: accepted
- Date: 2026-09-16
- Author: coder agent, Planar plan 1058 milestone M6 (task:6739)
- Accepted-by: orchestrator agent, Planar plan 1058
- Accepted-on: 2026-09-16
- Ratification: independent
- Ratification-evidence: task:6739 — an independent blind review verified every Decision clause against the diff, re-ran the plain-host-function mutation (5 failures; the held run reaches nondeterministic and the registry count falls to 0), confirmed the journal-parsing and restart assertions carry the journaling claim where the count assertions do not, and cleared a silent-bug hypothesis about make_contract_resolver being moved from in a loop. Accepted by the orchestrating agent, which did not author this ADR. No human operator has ratified it; see task:6727 for the standing question of who may.

## Context

ADR-0050 built the host retirement decision and with it
`host::liveness_registry` — a *counted*, thread-safe registry of RAII holds that
defer idle retirement. Task 6738 exposed it to consumers as
`daemon::liveness_holds`, keyed by run id and caller label (Planar decision
1097), and task 6740 composed the whole lifecycle into the shipped daemon
(ADR-0053). What no workflow could do was say "do not retire yet" from inside
the workflow itself. `docs/library-consumption.md` and Planar decision 1042 both
describe a runtime-owned hold that a workflow acquires and releases; nothing
implemented it.

The obvious implementation is a pair of Lua host functions that call
`liveness_holds::acquire` and release. It is also wrong, and wrong in a way that
produces the exact inverse of what the feature is for.

`centurion.lua`'s evaluator is a *pure replay function*. It destroys its
`lua_State` at every suspension and re-executes the whole script from the top on
every subsequent evaluation, reconstructing prior effects from durable history
rather than repeating them. A host function that acquired directly would
therefore acquire again on every evaluation. And `liveness_registry` counts
rather than deduplicates — by design, because two independent integrations
holding under one name must both have to release. A workflow that suspended four
times would leave four counts, a release would drop one, and the host would never
retire. The failure is unbounded, silent, and passes every test that looks at a
single evaluation.

Two further constraints shape the answer.

**Planar decision 1098** fixes the asymmetry that governs recovery: a Lua hold is
*derived*, never *required*. `admission_gate::open` refuses to leave `starting`
while a required hold is missing, so one unreadable journal row treated as
required would wedge a daemon into admitting nothing. A derived hold wrongly
re-established only defers retirement, which is observable and recoverable.

**There is no run-teardown hook.** Planar decision 1042 requires the hold to be
"released during owner teardown", and nothing in the runtime observes a run
reaching a terminal status in one place: cancellation goes through
`run_control_repository`, failure and completion through the worker,
nondeterminism through a separate transition, and a crash through no code path at
all. Hanging release off any one of them would cover one path and quietly miss
three.

## Decision

A Lua liveness hold is a **journaled decision**, recorded once in durable history
and reconstructed on replay, exposed on a **new frozen engine version**
`lua-5.5-v4`, and **derived** — by both the steady state and recovery — from a
fold over that history immediately before every retirement decision.

### 1. `lua-5.5-v4`, a new frozen surface

`lua::host_api::durable_v4` adds `workflow.hold(label)` and
`workflow.release(label)` to everything `durable_v3` offers. It is a new version
rather than an addition to `lua-5.5-v3` because the surface a definition was
admitted with is part of what its committed history means: a run already
committed against v3 must keep finding `workflow.hold` absent, and calling it an
error, rather than silently gaining a capability its author never declared.

v4 is registered on the same gate as v3 — only when the composition root supplies
an `extension::registry` — for the reason ADR-0052 fixed for v3: advertising a
contract-resolving version a host can dispatch nothing through turns "this host
does not speak that version" into "this host speaks it and refuses everything".
v4 *is* v3 plus the hold pair, so it inherits that requirement whole.

The script supplies the **label only**. The run id half of the key comes from the
run, so a script cannot attribute its hold to another run. The label is bounded
at 64 bytes and restricted to `A-Z a-z 0-9 . : _ -` at acquisition — refused with
a specific diagnostic naming the offending offset and the byte in hex, never
echoed and never truncated. That charset excludes every byte that could terminate
a quoted field, start a line, or introduce a separator, which is what lets the
registry name, the durable payload, the status report and every log line treat
the label as already safe instead of each escaping it correctly forever.

### 2. The decision is journaled, and replay reconstructs it

`workflow.hold` touches no live registry. It appends a `liveness_decision` to the
evaluation result and consults `evaluation_context::liveness_journal_` — the
decisions this run's history already committed — at the call's ordinal. Below the
journal's length the decision is *reconstructed*; at or beyond it, it is *new*.
This is structurally the same ordinal replay `workflow.activity` and
`workflow.interact` already use.

The worker commits new decisions through
`store::workflow_repository::append_run_event`, a new seam that appends one
immutable event under the optimistic status/sequence discipline `transition_run`
already applies, but without changing status. A self-transition would have been
the alternative and is worse: `transition_allowed` refuses `from == to` by
construction, and weakening that rule to admit a no-op edge opens every state
machine in the store for one caller's convenience. The append rides no existing
event because there is no single event to ride — three of the four evaluation
outcomes append theirs from inside `activity_repository::schedule`,
`interaction_repository::admit`, or not at all.

The decisions are committed **before** the outcome is applied, because every
outcome but `waiting_interaction` suspends or terminates the run.

Replay divergence is not reconciled, it is *fatal*: the evaluator reports what the
script said, `replay_matches` compares it against the committed journal, and a
mismatch fails the run as `nondeterministic` exactly as a diverging command
history does.

No migration is required. `workflow_events.event_type` is an open `text` column;
the interaction trigger constrains only its own four event types. The migration
count stays at 28.

### 3. Holds are derived from history, and that is where release happens

`daemon::reconcile_liveness_from_history` reads `non_terminal_runs`, folds each
run's journal with `derive_liveness_labels`, and reconciles a
`daemon::liveness_hold_table` **by difference** — acquiring only what is missing,
releasing only what is gone, and holding exactly one `liveness_hold` per
(run, label). Reconciling by re-acquisition would reproduce the counted-registry
leak one layer out, once per poll interval forever.

This single function is both the steady state and recovery, because a hold is a
fold over committed history and the answer does not depend on how long this
process has been up. Two things follow that no separate recovery path would give:

- **Release at run termination happens by the run leaving the non-terminal set.**
  Completion, failure, cancellation and nondeterminism are all simply absence, so
  every path is covered by one rule and none can be forgotten. A crash is covered
  more simply still: the registry dies with the process, and the next scan
  re-derives only what survives. **This is the answer to the missing teardown
  hook — the seam is "derive from durable history", not "observe a teardown".**
- **The recovery path is exercised continuously** rather than only at startup,
  which is what makes scenarios 2926 and 2927 assertions about production code
  rather than about a path that runs once.

`host_lifecycle::classify` reconciles immediately before reading the registry
count, so there is no window in which a held run looks idle.
`host_lifecycle::open_admission(runtime)` reconciles before `admission_gate::open`,
so a hold that survived a restart is re-established before the first submission is
admitted — and because admission refuses transiently until it opens, that ordering
is observable at the process edge rather than merely asserted. A reconcile failure
is logged and admission opens anyway: derived, not required (Planar decision 1098).

Per-run history is re-read only when `last_event_sequence_` has moved, so an idle
host with parked runs pays one `non_terminal_runs` query per interval.

## Consequences

- A workflow can defer idle retirement for as long as it needs, across any number
  of suspensions, at the cost of exactly one durable event per *decision* — not
  per evaluation.
- `lua-5.5-v3` and every older version are untouched, byte for byte, for every
  already-committed run.
- The label charset is now spelled in two modules that cannot import each other
  (`centurion.workflow` and `centurion.daemon`'s `:liveness` partition, which
  imports `std` alone so that carrying it costs `centurion::runtime` no link
  edge). `engine.cpp` `static_assert`s their agreement over all 256 byte values,
  so a divergence is a build failure at the seam rather than a hold that one layer
  journals and the other refuses.
- `append_run_event` is a general seam. It is deliberately narrow — no status
  change, no command or activity lineage, refused outright while a run carries
  durable control intent — but a future durable decision that is not a status
  change now has somewhere to go.
- A hold whose journal entry cannot be parsed stops the scan rather than reading
  as an absent hold, because "absent" is what makes a hold retire.
- Holds still defer *idle* retirement only. `classify_retirement` consults them
  strictly after `shutdown_requested_`, so a Lua hold can no more strand an
  explicitly stopped host than an integration hold can.

## Alternatives rejected

**Plain host functions calling `liveness_holds::acquire`.** The whole reason this
ADR exists: unbounded per-replay accumulation against a counted registry, with the
host never retiring. Rejected on the mechanism, not on taste.

**Deduplicate inside `liveness_registry`.** This would fix the symptom by breaking
ADR-0050's contract for everyone else: two integrations holding under one name
must each have to release, and collapsing them would let one integration's release
drop another's claim. It would also leave the hold undurable, so nothing would
survive a restart.

**Add the pair to `lua-5.5-v3`.** Changes what an already-committed run's frozen
surface means, which is exactly the hazard the versioned host surface exists to
prevent.

**Model the hold as a durable activity command.** It would journal correctly, but
a hold is not an external effect needing at-most-once execution and a worker to
dispatch it; making it one would cost a suspension and an activity round trip per
acquire, and would put a hold at the mercy of the activity retry policy.

**Release from a new run-teardown hook.** The hook does not exist, and adding one
would have to be called from four separate terminal paths plus be somehow correct
for a crash. Deriving from the non-terminal set covers all five with one rule.

**Re-establish recovered holds as `admission_gate` required holds.** Refused by
Planar decision 1098: one unreadable journal row would wedge the daemon into
admitting nothing, while a wrongly-derived hold only defers retirement.

## Evidence

- `tests/lua/lua_tests.cpp` — the evaluator's half: the v4 version gate and the
  hold pair's absence from every older surface; a replayed decision reconstructed
  with no new decision emitted across three evaluations, against a negative
  control showing the same three evaluations *without* the journal accumulating
  three decisions; hostile labels refused at acquisition; and the accepted charset
  checked over all 256 byte values against `workflow::is_permitted_liveness_byte`.
- `tests/runtime/liveness_journal_tests.cpp` — the durable half, over a real store,
  a real worker and the real counted `host::liveness_registry`: one hold surviving
  four durable waits as **count == 1**, re-derivation over 25 passes not
  multiplying it (with a control proving the registry does count), a tampered
  journal failing the run as nondeterministic against an untampered control,
  release at `cancelled`/`failed`/`nondeterministic` without a release statement,
  a parked hold-free run retaining nothing, and a restart re-establishing exactly
  the surviving run's hold and nothing for the released or terminated ones.
- `tests/host/host_lifecycle_composition_tests.cpp` — the ordering, through the
  shipped `open_admission(runtime)`: admission observably refused in the window
  before the call, the hold established and admission accepting after it, and no
  hold re-established for a terminated run.
