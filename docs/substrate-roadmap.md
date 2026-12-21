# Substrate construction plan

This document is the construction plan: what each step builds, where, and
what it depends on. The maintainers set the order of the steps. What Centurion
does and how it is built are in the README and the guides. The previous
product's roadmap, [roadmap.md](legacy/roadmap.md), is superseded.

## Steps

| # | What it builds | Depends on | Status |
|---|---|---|---|
| 1 | Centurion consumes centurion-engine (engine [extraction plan](https://github.com/locusipse/centurion-engine/blob/main/docs/extraction-plan.md) phase P5): retire the old product, then rebuild on the engine. | — | Built: the old product is at the tag `legacy/daemon-final`, and the engine is a pinned submodule ([engine.md](engine.md)) |
| 2 | Model calls as activities, with replay from recorded calls. The pieces are in [Agent calls, metrics and evals](#agent-calls-metrics-and-evals). | The engine pieces a and b below, and Centurion's decisions on the content-block format and the process-execution capability | Built, as the host-owned activity `centurion.turn@1` over the `turn.call` capability (Claude Code and Codex) rather than as Lua over `process.exec`; replay from recordings, `centurion recording export` and `centurion run metrics` |
| 2b | Centurion's Impulsor-backed session capability and four-mode [Colours acceptance](#colours-session-acceptance). | Impulsor's library-only consumer entry and the bounded session contract | Partly: the capability is tested offline and the authenticated Codex exec and interactive Codex runs passed; the four-profile acceptance is open |
| 3 | A tool-call activity. | The file-read capability | Built for reading: `centurion.read_file@1` over the `workspace.read` capability. Write and exec tools in a sandbox are not built |
| 4 | One short Lua loop that uses both. | Steps 2 and 3. A loop without tools needs only step 2 (piece l below). | Built: `wf.tool_loop` in the workflow library and the [read-and-answer example](../plugins/centurion/skills/author-workflow/examples/read-and-answer/main.lua); the loop without tools is piece l |
| 4b | `centuriond` on the engine: `centuriond` composes the engine's socket transport and on-demand lifecycle with Centurion's activities. The CLI runs a loop in-process, in an on-demand daemon with an idle cooldown, or in a long-running one. | The engine's socket transport and on-demand lifecycle, which land in the engine first | Built |
| 5 | A live TUI that watches that run, as a client of `centuriond`'s run-event stream. | Pushed activity progress from the engine ([Notes](#notes)) | Partly: `centurion run watch` reads the run's history through `centuriond` every half second, and `centurion turn progress` lists the running model turns' progress rows; activity progress is not pushed |
| 6 | The Anthropic API adapter, so a loop can run in CI without a vendor CLI. | An HTTP client | Built, as the vendor `anthropic` of `turn.call`: the Messages API, streamed over the system's libcurl ([engine.md](engine.md#the-systems-libcurl)), with the key from `ANTHROPIC_API_KEY` |
| 7 | The PR triage loop in shadow mode on centurion-engine's own pull requests, as one CI step. | | Not built |
| 8 | A web run page that the pull-request comment links to. | | Partly: the [`explorer-link` action](guides/explorer-link.md) links a check to a run in a Centurion Explorer deployment; Explorer is a separate viewer that is not yet public |
| 9 | Loop authoring skills and agent: author a loop from a spec bundle and submit the loop and the bundle together, starting with a loop of step 4's kind. | What the bundle must carry | Built: the [author-workflow skill](../plugins/centurion/skills/author-workflow/SKILL.md) and the [workflow-author agent](../plugins/centurion/agents/workflow-author.md) ([guide](guides/author-a-workflow.md)) |
| 9b | Paste and run a Claude Code workflow script: translate it, install it and run it as it would run in Claude Code, with its fan-out shapes as child runs and under a run cost ceiling. | Step 9's translator, the delivery budget (`centurion delivery start`) and the engine's child runs | First part built and tested offline: catalogue mode (`js2lua.py --catalogue`), the default tools of a call that names none, a `parallel` over a top-level helper and `pipeline` as child runs, `js2lua.py --run` under `--max-run-usd`, and the live comparison check ([translation reference](../plugins/centurion/skills/author-workflow/references/translation.md#paste-and-run)). Second part built and tested offline: `try`/`catch` over script-level errors, `parallel` items with a body of their own as child runs, a worktree per agent call (`centurion.agent@3`, `isolation: 'worktree'`, the grant's `isolated_worktrees`) and the run cost ceiling shared among a fan-out's children; then options built in a variable, and the comparison's fixture is tic-tac-toe in C. Third part built and tested offline: refusals that do not end a translated call, directories to read beside the repository (`--read-dir`, the grant's `read_dirs`), per-call caps, `--wait` past five minutes through the daemon, a locked comparison state and a warning about `args` the input lacks. The check's live runs wait for the maintainers |

Step 2 uses version 2 of the content-block format, which is decided.

## Agent calls, metrics and evals

Individual Claude and Codex calls, an example workflow, metrics for those
calls, and an eval framework in Lua with `<name>_eval.lua` beside the code. The pieces
cover step 2 with Codex added, a loop *without* tools (part of step 4), and
evals. Capabilities, Lua activities and the effect log are engine features,
and Centurion builds on them after its pin moves.

| # | Piece | Where | Status |
|---|---|---|---|
| a | Accept the engine decisions: Lua modules, capabilities and grants on the run, Lua activities and the retry rule, the effect log. | centurion-engine | Done |
| b | Build them in the engine, with an example consumer that has toy capabilities (the [lua-activity example](https://github.com/locusipse/centurion-engine/blob/main/src/examples/lua-activity/README.md)). A child run keeps only the grants its parent names. The one authorization rule changes behaviour for existing runs, so impulsor requests its grants and bumps its pin in step, or its runs stop | centurion-engine, impulsor | Built |
| c | Accept Centurion's decisions: the content-block format, the `process.exec` and `clock` capabilities, and evals in Lua (a first eval design was withdrawn and replaced by the one piece i builds) | here | Partly: the model call and its content-block format are accepted |
| d | Move Centurion's engine pin to the release with b | [docs/engine.md](engine.md) | Done |
| e | The `process.exec` capability over the process supervisor: commands in the run's worktree, with its grant limits. Claude and Codex calls do not use it; they run through `session.run` and `agent.run` | `src/` | Built |
| f | The `clock` capability | `src/` | Built |
| g | `claude_call.lua`: arguments, parsing, content blocks | the Lua library folder | Not built: the model call is the host-owned activity `centurion.turn@1`, and the `model_calls` metrics are piece k |
| h | Replay and recordings: a substitute `turn.call` labelled `replay`, the recordings file and `centurion recording export` | `src/host/`, `src/cmds/centurion/` | Built |
| i | `centurion eval`: discovery, the `eval` workflow (a child run per case), scorers, the report and `--json`, and its evals: `lua/turn_eval.lua` for the model call (Claude Code and Codex cases, replacing `claude_call_eval.lua`), the read-and-answer example's eval and the two-vendor example's eval | `src/`, the library folder | Built; the turn eval's recordings come from an observed live run (2026-12-15), the examples' from the fakes until their live findings are fixed |
| j | `codex_call.lua` and `codex_call_eval.lua` | the library folder | Not built: Codex is a vendor of `centurion.turn@1`, and its cases are in `lua/turn_eval.lua` (piece i) |
| k | `centurion run metrics <run>`, over a `model_calls` row per finished turn and agent call | `src/cmds/centurion/`, `src/store/` | Built |
| l | The example loop: Claude summarises a diff, Codex lists what the summary missed, Claude revises once; with its eval, case diffs and recordings | the examples folder | Built as the [diff-summary example](../plugins/centurion/skills/author-workflow/examples/diff-summary/main.lua); its recordings come from the fakes until its live finding is settled |

The agent activity (`centurion.agent@1`, headless Claude Code on any prompt in
a run's worktree) is the first piece of the delivery chain, not piece a of
the table above. It runs through its own
`agent.run` capability beside `session.run`, and is described in the
[agent activity guide](guides/agent-activity.md). Its live smoke is not run yet.
`centurion.agent@2` adds, over the same capability: Codex as a
second vendor, so one run can mix the two, and commands under the grant
inside the vendor's sandbox,
with the
[build-then-review example](../plugins/centurion/skills/author-workflow/examples/build-then-review/main.lua);
its live check waits for the maintainers.

The example loop is a cross-vendor draft, review and revise. The loop's
decisions stay in the workflow, and each step is one activity call. It uses
structured output (`response_schema`) instead of tools, so it needs nothing
from step 3. Its eval scores what is checkable without a model: every changed
file is mentioned, no file is invented, the summary states the change, and
it stays short.
It also checks that the revision happened exactly when Codex listed a miss.

## Colours session acceptance

Colours is a small acceptance fixture: a scratch repository and a fixed
three-task workflow in which an agent writes colour names to `NOTES.md` and a
count to `COLOURS.md`, so the result can be checked exactly. Centurion's step
2b acceptance runs it as a Centurion workflow through the Impulsor-backed
session capability. The fixture comes from Impulsor's earlier Colours
scenarios and Planar's Colours test. Each case
gets its own temporary copy. The workflow's three tasks are named in the
fixture ([colours bundle](../src/host/testdata/bundles/colours/worker/main.lua)):
it starts T-001 (red) and T-003 (count) independently and starts T-002 (blue)
after T-001 succeeds. The fixture must end with `red`
and `blue` in `NOTES.md` and exactly `2` in `COLOURS.md`.
[Impulsor's Colours scenario on Codex](https://github.com/locusipse/impulsor/tree/2e579cc68ebf4f9de824fb539bf2297a9adc3331/scenarios/t071) ·
[on Claude Code](https://github.com/locusipse/impulsor/tree/2e579cc68ebf4f9de824fb539bf2297a9adc3331/scenarios/t071-claude)

| Case | How Centurion invokes the agent |
|---|---|
| Interactive Codex | Start the Codex TUI in an Impulsor terminal session and submit the task in that session. |
| Interactive Claude Code | Start the Claude Code TUI in an Impulsor terminal session and submit the task in that session. |
| Headless Codex | Give the task to `codex exec` at launch through the same capability and read the result when it exits. |
| Headless Claude Code | Give the task to `claude -p` at launch through the same capability and read the result when it exits. |

All four cases check the task order and exact fixture changes. They also
check that Centurion identifies the vendor and mode and can associate the
terminal evidence with the run. The interactive cases observe the submitted
turn and its completion. The headless cases observe output and exit without
sending interactive input. The refusal of an unsupported surface remains a separate
case: an unsupported execution surface refuses before dispatch and leaves
the fixture untouched.

The deterministic baseline writes scratch files. The fixed Colours session
workflow uses the native session activity with approved response fixtures
for all four profile identities. Those tests check the workflow, grant,
and durable receipts without launching vendor clients. Synthetic processes
exercise Impulsor's transport and the one-turn prompt gate separately.
The file oracle checks the exact notes and count checkpoints, rejects
unexpected fixture entries, and requires regular files. Live acceptance
requires the four vendor profiles and the file oracle together.

Impulsor's Colours scenarios set up trust for the exact disposable fixture
before launch and restored the previous setting at teardown. Apply that
pattern in isolated vendor profiles for the live Colours cases. A trust or
permission prompt during a run stops the activity. Before enabling any
profile, verify its filesystem and tool scope and where the client writes
transcripts. For interactive clients, verify the readiness and turn
observer against the pinned client before forwarding a task.
[Codex scenario setup](https://github.com/locusipse/impulsor/blob/2e579cc68ebf4f9de824fb539bf2297a9adc3331/scenarios/t071/setup.lua) ·
[Claude Code scenario setup](https://github.com/locusipse/impulsor/blob/2e579cc68ebf4f9de824fb539bf2297a9adc3331/scenarios/t071-claude/setup.lua)

The experimental `centurion colours claude-print SOCKET GUEST_ID
EVIDENCE_DIR` command on arm64 macOS runs the fixed workflow in a prepared
Claude Code guest. The host checks the guest's full ID and isolated
configuration, reserves the guest once, and checks exact fixture changes
after each task. Use a fresh guest and an absolute path for a new host
evidence directory. The operator signs in inside the guest before the test.
The command records the database and sanitized casts in the evidence
directory. Authenticated completion has yet to be verified.

The [Codex exec qualification](guides/codex-exec.md)
completed the fixed three-task workflow through Impulsor in an authenticated
guest. The fixture held the exact red and blue notes and the count of two.
Each task retained a digest-bound metadata recording. The TUI and Explorer
observed the same three live attempt identifiers, and Explorer cleared
each pane after its session ended.

The interactive Codex startup probe runs the pinned client in an Impulsor
terminal without a prompt. It checks the guest login separately from the
rendered composer. The initial composer-shaped frame can appear before a
sign-in overlay, so readiness requires the fixture footer, the cursor at the
empty input, and consecutive samples. Run `centurion_capabilities_tests '[.codex-startup]'`
with `CENTURION_CODEX_PROBE_NAME`, `CENTURION_CODEX_PROBE_GUEST` (full ID), and
`CENTURION_CODEX_PROBE_SOCKET` (absolute Docker socket path) set for the prepared
Codex guest. The probe uses a guest-side deadline. The corresponding
`centurion colours codex-interactive` command uses the same readiness check
and verifies one submitted and completed vendor turn per task. The authenticated
three-task run passed the exact fixture oracle and produced three different
vendor turns. The TUI and Explorer opened all three projected screens, and
the workflow finished after detaching the TUI.

The [guest image recipe](../src/host/testdata/colours-guest/Dockerfile)
pins the client versions. The first test harness pins the exact local image
ID recorded in [the guest verifier](../src/capabilities/session_docker.cpp).
Rebuilding the recipe can produce a different image ID. The verifier
rejects that image until its identity has been reviewed and pinned.

## Notes

- **Fan-out maps to engine child runs.**
- **Step 5 needs an engine piece.** The engine records activity progress
  but does not push it to clients yet.
