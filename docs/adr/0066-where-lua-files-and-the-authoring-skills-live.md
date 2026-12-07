# 0066 — A flat Lua library folder with evals beside the code, and the authoring skills as a plugin folder here

- Status: accepted by the owner on 2026-12-07, recording decisions made on 2026-12-05 and 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-05 (evals beside the code) and 2026-12-06 (the rest), products `centurion/inbox/2026-12-06-open-questions-settled.md` §Where files live and §Loop authoring skills, carried into centurion `docs/direction.md` §Where files live, §Decisions row "Eval files" and §Loop authoring skills and agent by centurion pull request #29 (merged 2026-12-06)

## Context

Centurion's activities, loops and evals are Lua files, and its loop authoring
skills are Markdown for Claude Code and Codex. The owner decided where they
live. This ADR records those decisions in the ADR set; it decides nothing
new. The eval file format itself is
[ADR-0061](0061-lua-evals-beside-the-code.md) (proposed).

## Decision

- **Centurion has a Lua library folder, flat:** one file per activity, with
  its eval beside it as `<name>_eval.lua`, like Go's `_test.go`, for example
  `claude_call.lua` and `claude_call_eval.lua`.
- **An eval's data goes in a folder,** one subfolder per eval for its
  recordings and case files: `testdata/<name>_eval/`. This is not final, and
  is restructured if it gets unwieldy.
- **Loops follow the same rule.**
- **A bundle uses the same layout** inside the bundle.
- **The loop authoring skills live in this repository, as a plugin folder.**
  They version with the Lua framework and the capability list.

## Alternatives considered

- **The authoring skills in Planar.** Not taken: authoring a loop requires
  knowing Centurion's Lua framework and its activities, and Planar's job ends
  at the spec bundle (products `centurion/inbox/2026-12-05-loop-authoring-skills-and-agent.md`,
  §Why).

## Consequences

- A change to the Lua framework or the capability list and the matching
  change to the skills land in one change here.

## References

- [architecture.md](../architecture.md#where-files-live),
  [spec.md](../spec.md#loop-authoring-skills-and-agent).
