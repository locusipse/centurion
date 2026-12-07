# 0068 — The PR triage loop treats pull-request content as untrusted

- Status: accepted by the owner on 2026-12-07, recording a decision made on 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decision recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-06, products `centurion/inbox/2026-12-06-open-questions-settled.md` §Untrusted input in the PR triage loop, carried into centurion `docs/direction.md` §First slice: PR triage loop by centurion pull request #29 (merged 2026-12-06)

## Context

The PR triage loop reads a pull request's diff and text, and a model reads
the risk. A crafted diff or comment could try to steer a change into the
auto-merge lane. The owner decided on 2026-12-06 how the loop treats that
input. This ADR records the decision in the ADR set; it decides nothing new.

## Decision

- **The model can only make a lane stricter.** Its read can send a pull
  request to a human, never the other way.
- **Auto-merge eligibility comes from hard signals:** size, paths and tests.
- **Pull-request content is data.**
- **The loop runs with read-only grants.**

## Alternatives considered

None recorded.

## Consequences

- Lane rules on hard signals are configuration the team owns.

## References

- [spec.md](../spec.md#pr-triage-loop).
