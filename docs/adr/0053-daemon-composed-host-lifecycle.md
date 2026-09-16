# 0053 — The daemon composes the host lifecycle; the runtime consumes it

- Status: accepted
- Date: 2026-09-15
- Author: coder agent, Planar plan 1058 milestone M6 (task:6740)
- Accepted-by: orchestrator agent, Planar plan 1058
- Accepted-on: 2026-09-16
- Ratification: independent
- Ratification-evidence: task:6740 — two independent blind review passes (iterations 1 and 2) verified every Decision bullet against the code and all three site-rejection grounds against their cited sources; both recommended ratification. Accepted by the orchestrating agent, which did not author this ADR. No human operator has ratified it; see task:6727 for the standing question of who may.

## Context

M4 built a complete host lifecycle and nothing composes it. `centurion::host`
appears in no `target_link_libraries` outside `tests/`; `src/cmd/daemon`
supplies no `service::admission_probe`; and `src/lib/runtime/engine.cpp`'s
`start_transport` composes four transports with no probe set on any of them.
Because an empty `std::function` probe permits everything by definition, the
shipped `centuriond` is uniformly ungated rather than subtly wrong — it never
drains, never retires, and never arms a force deadline. Meanwhile
`docs/roadmap.md` records idle retirement as built.

ADR-0049 fixed *who owns a host*, ADR-0050 *when it may stop*, ADR-0051 *how it
stops under a bound*, and ADR-0052 the ownership shape by which a host hands the
runtime a share of something the host built. Planar decision 1093 adds that the
deliverable is a production **edge**, not a second implementation, and decision
1094 fixes the ownership shape — host owns, runtime consumes a share — while
explicitly leaving the **site** open.

The site is this ADR's question, and the artifact that raised it
(`artifact:589`, *Delivered host lifecycle composition*) states it as: is the
gate composed in `src/cmd/daemon`, or in `src/lib/runtime`? Stated in terms a
consumer feels: **does an embedded consumer that configures nothing get a host
that retires?**

Three things follow from the answer and none of them is cosmetic.

1. **Which target acquires the first production link edge to
   `centurion::host`** — and therefore which `CMakeLists.txt` changes.
2. **Where the architecture guard's positive control belongs**, because the
   forbidden edge is not the same edge at the two sites. Today
   `centurion_assert_link_closure_excludes` (task:6738) forbids
   `centurion_liveness_surface_tests` from reaching `centurion::host` through
   *any* visibility, and `tests/architecture`'s `liveness-to-host` case is its
   positive control. Composing in `src/lib/runtime` would make that rule fail
   configuration (task:6750), so choosing that site means relocating or
   narrowing the guard as part of this decision rather than discovering it as a
   build break.
3. **What a library consumer inherits.** ADR-0051's force-deadline watchdog ends
   the **process** — `_exit`, not a graceful teardown. `host::acquire_host`
   takes a kernel `flock` on a per-identity lock file and publishes an endpoint
   record naming this process's pid. Both are process-scoped authorities.

## Decision

**The host lifecycle is composed in `src/cmd/daemon`.** `centurion::runtime`
acquires no link edge to `centurion::host`.

Concretely:

- A new daemon-private target, `centurion::daemon_lifecycle`
  (`src/cmd/daemon/lifecycle.cppm`, `lifecycle.cpp`), links `centurion::host`.
  This is the first production link edge to that library. `centuriond` links the
  new target; `src/lib/runtime/CMakeLists.txt` is untouched.
- That target constructs and owns the three lifecycle objects — a
  `host::liveness_registry`, a `host::admission_gate` carrying the required
  holds, and a `host::force_deadline_watchdog` — and hands the runtime a
  **share** of the registry through `runtime_configuration::liveness_holds_`
  and two erased probes through `runtime_configuration::admission_probe_` /
  `quiescence_probe_`, exactly the shape ADR-0052 fixed for `extensions_` and
  Planar decision 1094 restates.
- The composition is placed in its own target rather than in `main.cpp` for one
  reason: `main.cpp` is an executable translation unit and nothing can link it,
  so a composition written there is unreachable to every in-tree test and could
  be evidenced only by spawning a process. The target is still *under*
  `src/cmd/daemon`, so it is daemon-private by ADR-0010's directory rule and the
  architecture guard treats it exactly as it treats `centuriond`.
- The retirement decision needs durable evidence the runtime owns. Rather than
  export repository handles, `runtime` gains
  `observe_durable(visitor)`, which invokes the visitor with its live
  `store::workflow_repository` and `store::activity_repository` for the duration
  of the call and returns `false` when either is absent. The composition passes
  `host::observe_retirement_evidence` and `host::observe_unresolved_work`
  straight through it, so the decision is *composed*, never re-derived.
- **`bootstrap_options::idle_retirement_ms_` becomes the published policy and
  the applied policy is read back from the published record.**
  `host_launch::idle_retirement_ms_` becomes `std::optional`, so a launcher that
  reports nothing publishes the caller's option instead of silently overwriting
  it with a default (the trap at `host.cppm:425`). The lifecycle loop then takes
  its grace from `session.record_.idle_retirement_ms_` — the value on disk — so
  "published equals applied" is structural rather than remembered.
- **A composed liveness key is marked structurally.** `liveness_hold_key`
  prefixes composed keys with `@`, a byte outside `is_permitted_liveness_byte`'s
  charset, and `parse_liveness_hold_key` treats a key as composed only when it
  carries that prefix *and* both components validate. A required-hold name — a
  plain integration name the barrier counts, never run-keyed — can therefore no
  longer be mistaken for a composed key and reported under a forged run id
  (task:6751). The composition additionally validates every required-hold name
  against the same charset, so an ill-formed one is refused where it is
  configured.

## Alternatives considered

**Compose in `src/lib/runtime`.** Rejected on three independent grounds, any one
of which is sufficient.

*It hands every embedded consumer a process killer it did not ask for.*
`docs/library-consumption.md` states the boundary directly: "The process host
owns a watchdog independent of the serialized runtime executor. At the force
deadline the host terminates the process, not an individual C++ handler.
Embedded consumers must supply equivalent process supervision if they require a
hard bound." A library that arms that watchdog itself has taken the consumer's
process lifetime, and ADR-0051's watchdog is contractually an immediate `_exit`.
The same argument covers `acquire_host`: an embedded consumer linking
`centurion::runtime` would begin taking a kernel `flock` and publishing a pid
record for an identity it never named.

*It contradicts the empty-probe contract this milestone is required to
preserve.* Scenario 2933 requires that a composition setting no probe behave
exactly as the shipped daemon does today, because "embedded and test
compositions owning no host lifecycle are not gated for a transition that cannot
occur in them." Composing in the runtime gates every embedded consumer by
construction, which is the opposite property.

*It inverts tech-spec 524 §1's edge-owned lifecycle.* `main.cpp` already owns
the signal bridge, the lifetime loop and exit policy, and `src/lib/runtime`'s
own README records that no library free function owns a blocking loop. The
retirement loop is a blocking loop whose terminal act is ending the process.

The rejected site's one genuine advantage is that it leaves `main.cpp`'s
recorded boundary — `main.cpp` links `centurion::runtime` alone and reaches the
engine solely through `runtime_configuration` — unchanged. That boundary is
widened here instead, deliberately, and `src/cmd/daemon/README.md` is updated to
record the new edge rather than leaving the file describing a boundary that no
longer holds.

**Keep the composition inline in `main.cpp`.** Rejected: nothing can link an
executable's translation unit, so every assertion about the composition would
have to be made by spawning a process. A separate daemon-private target costs
one `add_library` and makes the lifecycle loop, the retirement decision and the
shutdown hooks directly testable, while changing nothing about which *directory*
owns the composition.

**Narrow or relocate `centurion_assert_link_closure_excludes` (task:6750).**
Not needed, and therefore not done. The rule stands unchanged and keeps its
existing positive control. The daemon site is exactly the site under which the
guard's claim — that a registered integration reaches the liveness surface
without linking `centurion::host` — remains true, so this ADR **adopts** the
constraint rather than superseding it, which is what task:6750 asked an ADR to
settle either way. A second closure rule is added for the protocol client, with
its own positive control, because the new production edge means `centurion::host`
is now reachable from a real target rather than from tests alone.

## Consequences

**Easier.** The stock daemon drains, retires and is force-bounded, which is the
difference between built and delivered. The runtime stays a library: an embedded
consumer that configures nothing gets byte-for-byte the composition it gets
today, and one that wants retirement composes the same three objects the daemon
composes, from the same public header, on its own terms. `centurion::runtime`
keeps a link closure free of `centurion::host`, so task:6738's guard and its
positive control stay as they are.

**Harder.** `centuriond` now takes a per-identity startup lock and publishes an
endpoint record before it serves. Two daemons against one database no longer
both start, and the loser takes one of two different exits, which an operator
reading only the common case will misdiagnose:

- **Joined, exit 0.** The live host agrees on protocol version, state digest and
  profile fingerprint, so the loser reports "a compatible host already serves
  this identity" and stops without starting a second runtime.
- **Refused, exit 1.** `identity_digest` deliberately excludes
  `profile_fingerprint_` (`host.cpp:300-305`) so that callers disagreeing on it
  *contend* for one lock rather than partitioning into locks that never meet.
  Two daemons over one database with different effective configurations
  therefore meet, and `verify_compatibility` refuses the loser as
  `incompatible`. `main.cpp` treats every `acquire_host` failure as a startup
  failure and returns 1. This is latent only while nothing populates the
  configuration tiers: the fingerprint is a constant today, so every pair of
  stock daemons agrees. Task 6741 makes it reachable.

That is ADR-0049's intended behaviour arriving at the stock binary for the first
time, and it is a behaviour change operators can observe.

**A new steady-state cost, which did not exist before this ADR.** A fully idle
continuous `centuriond` used to block on a condition variable and issue **zero**
durable queries. The lifecycle loop re-takes the retirement decision on a timer,
and every pass runs `workflow_repository::non_terminal_runs` -- unbounded, one
row per live run -- plus `activity_repository::activities_requiring_reconciliation`.
That is two SQLite queries per interval, forever, one of them scaling with the
number of non-terminal runs. It is deliberate: an idle host cannot discover that
it is idle without asking, and an event-driven alternative would need the durable
layer to publish a quiescence edge that nothing publishes today. The cadence is
`lifecycle_options::poll_interval_`, defaulted to one second rather than to a
tighter loop because the decision it feeds is gated behind a grace measured in
tens of seconds, so a faster cadence buys nothing a host can act on. An explicit
stop is not bounded by it: the stop token notifies the same condition variable
the loop waits on. Exposing the interval as operator configuration belongs with
the other configuration tiers in task 6741.

**Committed.** The composition site is `src/cmd/daemon`. Moving it into
`src/lib/runtime` later requires an ADR superseding this one and must answer the
three objections above, not merely restate the convenience. `centurion::runtime`
may not link `centurion::host`; the build fails if it does.

**Named residual gaps.** Only `unix_listener` carries probe fields today, so
this composition supplies the probes and wires the transport that accepts them;
`tcp_listener`, `tls_listener` and `inprocess_server` are tasks 6742 and 6743
and remain unleased until then. The configured idle grace is read from
`runtime_policy::resolve_configuration` over
`runtime_configuration::{profile,invocation}_configuration_`, which no code
populates yet — task 6741 — so a stock daemon today retires on the compiled
60-second default rather than on a configured value.
