# 0083 — Reviewed headless Colours

- Status: accepted
- Date: 2026-12-08
- Author: Codex, workspace work item 68
- Accepted-by: Codex, workspace work item 68
- Accepted-on: 2026-12-08
- Ratification: self

## Context

Workbench compares interactive Codex with Codex exec using the same Colours
workflow, file oracle, and requirement for three overlapping vendor turns.
Headless stdout establishes the thread and successful completion. It carries
neither the vendor turn identifier nor comparable event times.

## Decision

Add the fixed `codex-exec` profile to the reviewed workflow path under the
existing scope, digest, and budget checks. Three-way dispatch uses the
existing attested one-task guests. Ordered dispatch reuses one guest for
the two dependent tasks.

In the reviewed Workbench fixture, Codex exec writes its rollout in the
attested guest's private temporary home. Verify the rollout slot is empty
before launch. After validating the process exit and the structured stdout,
project the one completed exec rollout with the
[bounded observer](0077-codex-interactive-evidence.md). Require the same
thread ID from stdout, exact frozen prompt digest, a completed turn
identifier, and the [corroborated interval](0082-interactive-codex-turn-intervals.md).
Archive the rollout inside the guest before the next task. The receipt
contains these bounded fields and the file checkpoint evidence.

## Consequences

The two Codex profiles can use the same vendor interval checks. The built-in
Codex exec regression keeps its ephemeral launch. The reviewed workflow
retains raw stdout only in the bounded process buffer. The raw rollout
remains in the guest's temporary home. Missing or mismatched evidence
prevents a successful reviewed task.
