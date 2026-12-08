# 0077 — Verify one interactive Codex turn per activity

- Status: accepted
- Date: 2026-12-07
- Author: Codex, workspace work item 12
- Accepted-by: Codex, workspace work item 12
- Accepted-on: 2026-12-07
- Ratification: self

## Context

The pinned interactive Codex client can briefly paint an empty composer
before displaying the sign-in view. The terminal can also look idle after
a failed or unrelated turn. The fixed Colours capability needs positive
readiness and one correlated submission and completion as required by
[ADR-0073](0073-bounded-impulsor-session-calls.md).

## Decision

Run Codex 0.174.0 inside Impulsor in the isolated Codex guest from
[ADR-0075](0075-codex-exec-guest.md). The host attests the guest, confirms
sign-in, and checks the fixture. Each activity opens one terminal. Only a
stable, empty composer for the fixture permits one native submission of
the frozen task. A trust, sign-in, or approval surface ends that attempt.

The guest projects the one new Codex rollout into a session ID, turn ID,
submitted prompt digest, and completion flag. It matches a completed user
message item and a completion event to the same turn. The host accepts
completion after the composer returns, checks the same evidence after
stopping the guest process, and verifies the exact fixture change. The
successful receipt includes the vendor identifiers and prompt digest.
The next activity uses a new terminal and an empty rollout slot. The
previous rollout remains in the disposable guest's temporary home.

The TUI and Explorer can show approved rows of the actual rendered screen
under [ADR-0074](0074-shared-live-terminal-views.md). The host retains the
native dimensions and projects only fixed Codex controls, borders, and the
known prompt. The cast records metadata. Raw rollout bytes stay in the
guest until its temporary home is destroyed.

## Consequences

The observer is pinned to the tested client layout and rollout shape.
An unknown layout or ambiguous turn cannot complete the activity. A guest
timer bounds the process even if Docker disconnects. The native host can
signal that activity's timer and verifies that the disposable guest is
idle before using it again.
