# 0082 — Corroborated interactive Codex turn intervals

- Status: accepted
- Date: 2026-12-08
- Author: Codex, workspace work item 57
- Accepted-by: Codex, workspace work item 57
- Accepted-on: 2026-12-08
- Ratification: self

## Context

The Colours eval needs to distinguish genuinely overlapping Codex turns
from overlapping capability calls. Capability timing also includes guest
attestation, terminal setup, and cleanup.

## Decision

Extend the [interactive turn projection](0077-codex-interactive-evidence.md)
with an optional interval from the same pinned rollout. Use the UTC
timestamps on the matching `task_started` and `task_complete` events.
Project only validated Unix milliseconds and require a positive interval.
The host's final corroboration compares the interval along with the session
ID, turn ID, and prompt digest. Raw rollout bytes stay in the guest.

A successful interactive receipt with corroborated timing may carry
`turn_started_unix_ms` and `turn_finished_unix_ms`. Both fields travel
together. Earlier receipts, replay receipts and unavailable timing leave
the fields absent. A grader that requires observed overlap treats missing
timing as incomplete. Intervals compare across the prepared guests on the
same Docker host.

## Consequences

Workbench can measure overlap without using capability durations or
reading raw vendor logs. Historical receipts remain readable. A timing
format the pinned observer cannot validate leaves the timing unavailable.
