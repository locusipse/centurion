# 0069 — Spec amendments and steering arrive as a signal at the step boundary

- Status: accepted by the owner on 2026-12-07, recording decisions made on 2026-12-05 and 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-05, products `centurion/inbox/2026-12-05-spec-amendments-and-steering.md`, and 2026-12-06 (the safe point), products `centurion/inbox/2026-12-06-open-questions-settled.md` §Spec amendments, carried into centurion `docs/direction.md` §Specs, attachments and submission by centurion pull request #29 (merged 2026-12-06)

## Context

A build run can be long. The spec it builds from can be amended while it
runs, and an engineer may want to steer it. The workflow must not rewrite
itself. The owner decided the two cases on 2026-12-05 and the safe point on
2026-12-06. This ADR records those decisions in the ADR set; it decides
nothing new.

## Decision

- **Inputs changed, same loop: a signal.** The signal waits in a queue. The
  loop picks it up only at its next step boundary, right after a step's
  commit, never in the middle of an activity. It takes the new bundle hash,
  re-plans from a clean tree, and the change is recorded in the run's history.
- **The loop's shape must change:** the run stops at its last commit and a new
  run starts, linked to the old one, with the new loop and the new bundle.
- **Centurion's authoring skills decide which case an amendment is.**
- **Steering uses the same signal path.**

## Alternatives considered

None recorded. The item of 2026-12-05 said only "a safe point between
steps"; the owner fixed that point on 2026-12-06 as above.

## Consequences

- Whether the engine can start the linked run for a shape change is open;
  history rollover is a listed engine gap
  ([spec](../spec.md#open-questions-and-gaps)).

## References

- [spec.md](../spec.md#specs-attachments-and-submission).
