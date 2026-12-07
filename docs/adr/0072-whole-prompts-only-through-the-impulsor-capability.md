# 0072 — A whole prompt reaches a vendor's agent only through the impulsor-backed capability

- Status: accepted
- Date: 2026-12-07
- Author: Claude Code agent, from the owner's decision recorded in products
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: products pull request #15 (merged 2026-12-07), which records the owner's decision as Centurion PRD R63 and says ADR-0062 is to be superseded
- Supersedes: [ADR-0062](0062-no-vendor-agent-activity.md)

## Context

[ADR-0062](0062-no-vendor-agent-activity.md) decided that no Centurion
activity hands a whole task to a vendor's agent, and that whole-prompt runs
belong to impulsor. On 2026-12-07 the owner decided that impulsor becomes the
terminal library and runs no orchestration of its own: Centurion's session
capability links it ([ADR-0071](0071-the-session-capability-links-the-impulsor-library.md)),
and scenarios and campaigns become Centurion workflows. A whole agent session
that impulsor used to drive by itself now runs inside a Centurion workflow.

The owner then decided, as Centurion PRD R63 in products, that a workflow can
pass a whole prompt to an activity over the impulsor-backed capability, and
that this capability is the only path to impulsor.

## Decision

- A workflow can pass a whole prompt to an activity over the impulsor-backed
  session capability ([ADR-0071](0071-the-session-capability-links-the-impulsor-library.md)).
  The capability runs it as headless Claude Code or Codex, or as a full
  Claude Code or Codex session inside impulsor.
- This is the only way a workflow hands a whole prompt to a vendor's agent.
  No other activity or capability does.
- The `provider.agent.<vendor>` activity of pull request #21 stays dropped:
  the path is the capability, not an activity type of its own.

## Consequences

- ADR-0062 is superseded. Its other reasons still apply to every other
  activity: each model call Centurion makes itself is recorded and
  comparable ([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md)).
- What a whole-prompt activity records (the session's recording and events,
  against the effect log and replay) is not decided here. ADR-0071 lists it
  as open, with input and approval prompts.
