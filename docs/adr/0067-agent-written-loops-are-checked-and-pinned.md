# 0067 — An agent-written loop is checked before it runs, and every run records the code it ran

- Status: accepted by the owner on 2026-12-07, recording decisions made on 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-06, products `centurion/inbox/2026-12-06-open-questions-settled.md` §Checking an agent-written loop before it runs and §Version pinning for archived runs, carried into centurion `docs/direction.md` §Loop authoring skills and agent and §Archived runs as benchmarks by centurion pull request #29 (merged 2026-12-06)

## Context

Centurion's authoring agent writes a loop for each spec bundle, so a loop
differs each time and nobody reviewed it line by line. The owner decided on
2026-12-06 how such a loop is checked before it runs, and what a run records
about its code. This ADR records those decisions in the ADR set; it decides
nothing new.

## Decision

Before an agent-written loop runs:

- **A validator** confirms the loop loads in the sandbox, calls only
  activities that exist, declares its grants and has a budget.
- **A dry run against fakes** returns a structured answer to the caller: the
  steps that would run, the grants needed and a cost range.
- **A cost estimate is shown before anything live starts.**
- **A policy ceiling.** The team sets maximum grants and budget per
  repository, and a loop that asks for more is refused.
- **A done check** confirms the loop's exit depends on the acceptance checks
  passing, not on the model saying so.

Every run records hashes of the loop, of every Lua activity file it used, and
of the Centurion build, so a re-run of an archived run can say exactly what
differs.

## Alternatives considered

Not added now, and left until real runs show a need:

- A review of the loop against the spec by a second model.
- A human gate for loops that ask for write, exec or network.

## Consequences

- The dry run and the cost estimate need fake capabilities and a cost model.
  The estimate is rough until similar archived runs exist to base it on.
- The run record carries three kinds of hash.

## References

- [spec.md](../spec.md#loop-authoring-skills-and-agent),
  [Archived runs and re-runs](../spec.md#archived-runs-and-re-runs).
