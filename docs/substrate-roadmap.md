# Substrate roadmap

## Status

Descriptive delivery order for [direction.md](direction.md), 2026-12-05. Step 1
has landed. Flip a step's status here, in the same change, when it lands.
The previous roadmap, [roadmap.md](legacy/roadmap.md), is superseded.

## The smallest real slice, in order

| # | Step | Status |
|---|---|---|
| 1 | Centurion consumes centurion-engine (engine [extraction plan](https://github.com/locusipse/centurion-engine/blob/master/docs/extraction-plan.md) phase P5), per [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md): retire the old product, then rebuild on the engine. | Done (2026-12-05) |
| 2 | Model calls as Lua activities over the process-execution capability, with replay from recorded calls. | Planned; the [next slice](#next-slice-agent-calls-metrics-and-evals), ADR-0059 and ADR-0060 proposed |
| 3 | A tool-call activity, starting from the existing `workspace.read_file.v1` definition. | Planned |
| 4 | One short Lua loop that uses both. | Planned; a loop without tools comes first, in the [next slice](#next-slice-agent-calls-metrics-and-evals) |
| 4b | `centuriond` on the engine ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7): the engine's socket transport (engine ADR-0014) and on-demand lifecycle land in the engine first, then `centuriond` composes them with Centurion's activities. The CLI runs a loop in-process, in an on-demand daemon with an idle cooldown, or in a long-running one. | Planned |
| 5 | A live TUI that watches that run, as a client of `centuriond`'s run-event stream. | Planned |
| 6 | The Anthropic API adapter, so the loop can run in CI: a Lua activity over an HTTP capability, which waits for this step ([direction](direction.md#capabilities-and-grants)). | Planned |
| 7 | The PR triage loop in shadow mode on centurion-engine's own pull requests, as one CI step. | Planned |
| 8 | A web run page that the pull-request comment links to. | Planned |
| 9 | Loop authoring skills and agent ([direction](direction.md#loop-authoring-skills-and-agent)): author a loop from a spec bundle and submit the loop and the bundle together, starting with a loop of step 4's kind. Settle what the bundle must carry first. Comes before the build loop. | Planned |

Still to design before step 3: the tool-call activity's interface. The
content-block format for step 2 is proposed in
[ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md).

## Next slice: agent calls, metrics and evals

Proposed 2026-12-06, from the owner's brief of 2026-12-05 and the design
decisions of 2026-12-05 and 2026-12-06 ([direction.md](direction.md)):
individual Claude and Codex calls, an example workflow, metrics for those
calls, and an eval framework in Lua with `<name>_eval.lua` beside the code.
It is step 2 with Codex added, then a first loop *without* tools (part of
step 4, ahead of step 3), then evals. Steps a and b are done (2026-12-06);
nothing in Centurion is built yet.

**The engine comes first.** Capabilities, Lua activities and the effect log
are engine features, and Centurion builds on them after its pin moves.

| # | Piece | Where | Decided by |
|---|---|---|---|
| a | Accept the engine decisions: Lua modules, capabilities and grants on the run, Lua activities and the retry rule, the effect log. Done (2026-12-06). | centurion-engine | engine ADR-0029 ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)), ADR-0030 to ADR-0032 ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)) |
| b | Build them in the engine, with an example consumer that has toy capabilities. Done (2026-12-06): engine PRs [#94](https://github.com/locusipse/centurion-engine/pull/94) to [#97](https://github.com/locusipse/centurion-engine/pull/97), the [lua-activity example](https://github.com/locusipse/centurion-engine/blob/master/src/examples/lua-activity/README.md) and [impulsor PR #57](https://github.com/locusipse/impulsor/pull/57). A child run keeps only the grants its parent names, on `lua-5.5-v11` (engine PR [#98](https://github.com/locusipse/centurion-engine/pull/98), 2026-12-06). The one authorization rule changes behaviour for existing runs, so impulsor requests its grants and bumps its pin in step, or its runs stop | centurion-engine, impulsor | the same |
| c | Accept Centurion's decisions | here | [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md), [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md), [ADR-0061](adr/0061-lua-evals-beside-the-code.md) |
| d | Move Centurion's engine pin to the release with b | [docs/engine.md](engine.md) | — |
| e | The `process.exec` capability, the supervisor from pull request #21 re-landed, with credential injection and redaction, its grant limits, and the fixture vendor | `src/` | ADR-0060 §1, §5 |
| f | The `clock` capability | `src/` | ADR-0060 §2 |
| g | `claude_call.lua`: arguments, parsing, content blocks, `model_calls` metrics | the Lua library folder | ADR-0059 |
| h | Replay: the substitute `process.exec`, and recordings | `src/`, the library folder | ADR-0060 §3–4 |
| i | `centurion eval`: discovery, the `eval` workflow (a child run per case), scorers, the report and `--json`; then `claude_call_eval.lua` and its recordings | `src/`, the library folder | ADR-0061 |
| j | `codex_call.lua` and `codex_call_eval.lua` | the library folder | ADR-0059, ADR-0061 |
| k | `centurion run metrics <run>` | `src/cmds/centurion/` | ADR-0059 §4 |
| l | The example loop: Claude summarises a diff, Codex lists what the summary missed, Claude revises once; with its eval, case diffs and recordings | the library folder | ADR-0061 |

The example loop is a cross-vendor draft, review and revise. The loop's
decisions stay in the workflow, and each step is one activity call. It uses
structured output (`response_schema`) instead of tools, so it needs nothing
from step 3. Its eval scores what is checkable without a model: every changed
file is mentioned, no file is invented, and the summary stays short.

## Notes

- **Fan-out maps to engine child runs.** Parallel tool calls and subagents run
  as child workflows
  ([engine ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)).
  The tree child ceiling (64 by default, not yet configurable) is the limit to
  watch.
- **Step 5 needs an engine piece.** Activity progress is recorded but not
  pushed; see [direction.md §Engine constraints](direction.md#engine-constraints).
