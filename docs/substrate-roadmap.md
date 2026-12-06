# Substrate roadmap

## Status

Descriptive delivery order for [direction.md](direction.md), 2026-12-05. Step 1
has landed. Flip a step's status here, in the same change, when it lands.
The previous roadmap, [roadmap.md](legacy/roadmap.md), is superseded.

## The smallest real slice, in order

| # | Step | Status |
|---|---|---|
| 1 | Centurion consumes centurion-engine (engine [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md) phase P5), per [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md): retire the old product, then rebuild on the engine. | Done (2026-12-05) |
| 2 | A model-call activity with the stripped-down `claude -p` backend and a replay backend. | Planned; [next slice](#next-slice-agent-calls-metrics-and-evals), ADR-0059 and ADR-0060 proposed |
| 3 | A tool-call activity, starting from the existing `workspace.read_file.v1` definition. | Planned |
| 4 | One short Lua loop that uses both. | Planned; a loop without tools comes first, in the [next slice](#next-slice-agent-calls-metrics-and-evals) |
| 4b | `centuriond` on the engine ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7): the engine's socket transport (engine ADR-0014) and on-demand lifecycle land in the engine first, then `centuriond` composes them with Centurion's activities. The CLI runs a loop in-process, in an on-demand daemon with an idle cooldown, or in a long-running one. | Planned |
| 5 | A live TUI that watches that run, as a client of `centuriond`'s run-event stream. | Planned |
| 6 | The Anthropic API adapter, so the loop can run in CI. | Planned |
| 7 | The PR triage loop in shadow mode on centurion-engine's own pull requests, as one CI step. | Planned |
| 8 | A web run page that the pull-request comment links to. | Planned |
| 9 | Loop authoring skills and agent ([direction](direction.md#loop-authoring-skills-and-agent)): author a loop from a spec bundle and submit the loop and the bundle together, starting with a loop of step 4's kind. Settle what the bundle must carry first. Comes before the build loop. | Planned |

Still to design before step 3: the tool-call activity's interface. The
content-block format for step 2 is proposed in
[ADR-0059](adr/0059-model-call-activity-and-content-blocks.md).

## Next slice: agent calls, metrics and evals

Proposed 2026-12-06, from the owner's brief of 2026-12-05: individual Claude
and Codex calls, an example workflow, metrics for those calls, and an eval
framework in Lua with `<name>_eval.lua` beside the code. It is step 2 with
Codex added, then a first loop *without* tools (part of step 4, ahead of step
3), then evals. Nothing here is built.

| # | Piece | Where | Decided by |
|---|---|---|---|
| a | Accept the decisions | here and the engine | [ADR-0059](adr/0059-model-call-activity-and-content-blocks.md), [ADR-0060](adr/0060-headless-claude-and-codex-backends-and-replay.md), [ADR-0061](adr/0061-lua-evals-beside-the-code.md); engine [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92) |
| b | Lua modules: a run can `require` its bundle's modules and the host's, frozen with the run | centurion-engine, then a pin bump | engine [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92) (proposed) |
| c | The process supervisor, `centurion.exec`, re-landed from pull request #21 | `src/exec/` | ADR-0060 §1 |
| d | `model.call@1`: the content blocks, the result with its metrics, the `replay` backend and recordings, the fixture vendor | `src/model/` | ADR-0059, ADR-0060 §4–5 |
| e | The `claude_code` backend | `src/model/` | ADR-0060 §2 |
| f | The `codex` backend | `src/model/` | ADR-0060 §3 |
| g | The Lua modules `model.lua`, `claude.lua` and `codex.lua`, with `claude_eval.lua` and `codex_eval.lua` and their recordings | `lua/` | ADR-0059 §5, ADR-0061 |
| h | `centurion eval`: discovery, the `eval` workflow (a child run per case), scorers, the report and `--json` | `src/eval/`, `lua/` | ADR-0061 |
| i | `centurion run metrics <run>` | `src/cmds/centurion/` | ADR-0059 §4 |
| j | The example loop: Claude summarises a diff, Codex lists what the summary missed, Claude revises once; with `summarise_eval.lua`, its case diffs and recordings | `examples/diff-summary/` | ADR-0061 |

The example loop is a cross-vendor draft, review and revise. It uses
structured output (`response_schema`) instead of tools, so it needs nothing
from step 3, and its eval scores what is checkable without a model: every
changed file is mentioned, no file is invented, and the summary stays short.

## Notes

- **Fan-out maps to engine child runs.** Parallel tool calls and subagents run
  as child workflows
  ([engine ADR-0015](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)).
  The tree child ceiling (64 by default, not yet configurable) is the limit to
  watch.
- **Step 5 needs an engine piece.** Activity progress is recorded but not
  pushed; see [direction.md §Engine constraints](direction.md#engine-constraints).
