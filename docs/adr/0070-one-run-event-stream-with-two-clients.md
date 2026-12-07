# 0070 — One run-event stream, built once, with a TUI and a web run page as its clients

- Status: accepted by the owner on 2026-12-07, recording a decision made on 2026-12-05 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decision recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-05, centurion `docs/direction.md` §Decisions, row "UI", part of the direction accepted on 2026-12-05 (its §Status and scope), merged with centurion pull request #22

## Context

A person watches a run live to debug a loop, and a pull-request check needs a
page to link to. Both show the same run. The direction the owner accepted on
2026-12-05 decided how runs are shown. This ADR records that decision in the
ADR set; it decides nothing new.

## Decision

- One run-event stream, built once.
- Two clients of it: a live TUI, then a web run page that a pull-request check
  links to.
- Comparison views come later, from the same history.

## Alternatives considered

None recorded.

## Consequences

- Pushed progress for long activities needs an engine piece
  ([architecture](../architecture.md#engine-constraints)).
- A desktop app is a later option.

## References

- [spec.md](../spec.md#live-view),
  [architecture.md](../architecture.md#the-run-event-stream).
