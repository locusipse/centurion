# Substrate roadmap

## Status

Descriptive delivery order for [direction.md](direction.md), 2026-12-05. No
step has landed; step 1 is in progress. Flip a step's status here, in the same change, when it lands.
The previous roadmap, [roadmap.md](legacy/roadmap.md), is superseded.

## The smallest real slice, in order

| # | Step | Status |
|---|---|---|
| 1 | Centurion consumes centurion-engine (engine [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md) phase P5), per [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md): retire the old product, then rebuild on the engine. | In progress |
| 2 | A model-call activity with the stripped-down `claude -p` backend and a replay backend. | Planned |
| 3 | A tool-call activity, starting from the existing `workspace.read_file.v1` definition. | Planned |
| 4 | One short Lua loop that uses both. | Planned |
| 4b | `centuriond` on the engine ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7): the engine's socket transport (engine ADR-0014) and on-demand lifecycle land in the engine first, then `centuriond` composes them with Centurion's activities. The CLI runs a loop in-process, in an on-demand daemon with an idle cooldown, or in a long-running one. | Planned |
| 5 | A live TUI that watches that run, as a client of `centuriond`'s run-event stream. | Planned |
| 6 | The Anthropic API adapter, so the loop can run in CI. | Planned |
| 7 | The PR triage loop in shadow mode on centurion-engine's own pull requests, as one CI step. | Planned |
| 8 | A web run page that the pull-request comment links to. | Planned |
| 9 | Loop authoring skills and agent ([direction](direction.md#loop-authoring-skills-and-agent)): author a loop from a spec bundle and submit the loop and the bundle together, starting with a loop of step 4's kind. Settle what the bundle must carry first. Comes before the build loop. | Planned |

Still to design before steps 2 and 3: the tool-call activity's interface and
the content-block message format in detail.

## Notes

- **Fan-out maps to engine child runs.** Parallel tool calls and subagents run
  as child workflows
  ([engine ADR-0015](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)).
  The tree child ceiling (64 by default, not yet configurable) is the limit to
  watch.
- **Step 5 needs an engine piece.** Activity progress is recorded but not
  pushed; see [direction.md §Engine constraints](direction.md#engine-constraints).
