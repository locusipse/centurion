# 0062 — No activity hands a whole task to a vendor's agent

- Status: superseded by 0072
- Superseded by: [ADR-0072](0072-whole-prompts-only-through-the-impulsor-capability.md), 2026-12-07
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decision recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-05, products `centurion/inbox/2026-12-05-no-vendor-agent-activity.md`, carried into centurion `docs/direction.md` §Decisions, row "Vendor agents", by centurion pull request #24 (merged 2026-12-05)

## Context

Unmerged pull request #21 added a `provider.agent.<vendor>` activity: a whole
vendor agent session (Claude Code or Codex with its own tools on) run against
a workspace as one activity, defined by that branch's ADR-0073. The
[assessment of pull request #21](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md)
found that it conflicts with the rule that a model call is one recorded call.

The owner decided on 2026-12-05, while going through that assessment, that
Centurion has no such activity. The decision was recorded in the products
inbox item
[2026-12-05-no-vendor-agent-activity.md](https://github.com/locusipse/products/blob/main/centurion/inbox/2026-12-05-no-vendor-agent-activity.md)
and in direction.md's Decisions table (pull request #24). This ADR records it
in the ADR set; it decides nothing new.

## Decision

- Centurion has no activity that hands a whole task to a vendor's agent.
- Centurion owns every step of a loop itself, so each model call is recorded
  and comparable ([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md)).
- Whole-prompt runs through a vendor's agent belong to impulsor, which drives
  whole agents from the outside.
- The `provider.agent.<vendor>` activity on pull request #21 is dropped, and
  that branch's ADR-0073 is not carried over. It is not kept as a second
  activity type beside the model-call activity.

## Alternatives considered

- **Keep `provider.agent.<vendor>` as a second activity type.** Not kept, by
  the owner's decision (products
  `centurion/inbox/2026-12-05-no-vendor-agent-activity.md`, §Need). The
  item's §Why: a vendor agent running its own loop inside one activity hides
  the steps.

## Consequences

- The headless Claude Code and Codex backends run the CLIs stripped down to a
  single model call, with their own tools off
  ([ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md),
  proposed).
- Work that needs a whole vendor agent is impulsor's, not Centurion's.

## References

- [spec.md](../spec.md#model-call-activity), [Invariants](../spec.md#invariants).
- [Assessment of pull request #21](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md).
