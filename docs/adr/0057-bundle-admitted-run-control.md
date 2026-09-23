# 0057 — A bundle-admitted run is controlled by its admitting principal

- Status: accepted
- Date: 2026-09-23
- Author: Claude Code agent, Centurion task:6576
- Accepted-by: Claude Code agent, Centurion task:6576
- Accepted-on: 2026-09-23
- Ratification: self

## Context

[ADR-0047](0047-host-installed-bundle-admission.md) gave a non-console run an
owner: `bundle_run_admissions` records the principal a `StartBundleRun`
committed under, and `authorize_run_lineage` consults it first so another
principal's run projects as absent through `GetRun`, `WatchRun` and
`follow_run` alike.

Control never got the same treatment. `PauseRun`, `ResumeRun` and `CancelRun`
authorize through `authorized_control_target`, which is one query:
`console_sessions INNER JOIN console_run_links`, keyed on the caller owning the
named session and that session being linked to the run. A bundle-admitted run
has no console link — ADR-0047 made that a schema fence in both directions —
so the join matches nothing and every control attempt answers `not_found`.

`consumer-integration.md` records the consequence plainly: such a run "**cannot
be cancelled or answered through any transport**", and a consumer needing to
stop one "must today bound it in the workflow or in its own handler, not from
the client".

That leaves a run that can be started and watched but never stopped, and it is
the only kind of run a consumer shipping no C++ can create. A cancellation path
that exists for console operators and not for library consumers is the
console coupling ADR-0047 set out to remove, one layer further in.

## Decision

`authorized_control_target` gains a second authorization basis: a control
request that names NO console session is authorized by the run's admission row,
requiring the caller to be the principal that admitted it.

### Two bases, chosen by the request — never a fallback chain

The predicate is selected by whether the request declares a console session,
and the other arm is never tried afterwards. A fallback would be a
vulnerability rather than a convenience: a caller denied on a console-linked
run could simply omit the field and be re-checked against a table that says
nothing about console ownership. Omitting the session is therefore a *different
request*, not a retry of the same one.

A console session that IS present must still be a canonical identifier. An
unparseable one is a malformed request, not an invitation to switch arms.

### The refusal stays non-leaking

A caller that did not admit the run gets `not_found` with the byte-identical
message an absent run gives, which is what ADR-0047 fixed for reads and
decision 820 fixed for run identifiers before it. A control refusal must not
become an existence oracle either.

### The request identity differs, deliberately

`canonical_control_request` digests the console session together with the run
and the expected sequence, so a console-originated cancel and a bundle-admitted
cancel of the same run are different request identities in the ledger. That is
correct: they are authorized on different evidence, and replaying one must not
answer for the other.

### Nothing durable changes

`console_session_id` was only ever an authorization input — no control table
stores it, and the wire field is already an ordinary string, so an empty one is
representable without a proto change. This decision needs no migration and
breaks no existing caller: a request that names a session behaves exactly as
before.

## Consequences

- A consumer that ships no C++ can stop a run it started. Verified from Planar:
  the admitting principal cancels its bundle-admitted run with no console
  session, and a second principal is refused with the non-leaking answer.
- `PauseRun` and `ResumeRun` gain the same path by construction, since all
  three share `admit_control`. Pausing a bundle-admitted run is now possible
  for its admitting principal.
- The console remains the only way to control a *console-linked* run. This
  decision adds an owner-keyed path for runs the console cannot see; it does
  not widen what a console session may reach.
