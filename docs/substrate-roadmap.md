# Substrate construction plan

The order of these steps and their status live in the products repository, in
[products/centurion/roadmap.md](https://github.com/locusipse/products/blob/main/centurion/roadmap.md)
(private). This document is the construction plan: what each step builds,
where, and what it depends on. What Centurion does is in [spec.md](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md);
how it is built is in [architecture.md](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md). The previous
product's roadmap, [roadmap.md](legacy/roadmap.md), is superseded.

## Steps

| # | What it builds | Depends on |
|---|---|---|
| 1 | Centurion consumes centurion-engine (engine [extraction plan](https://github.com/locusipse/centurion-engine/blob/main/docs/extraction-plan.md) phase P5), per [ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md): retire the old product, then rebuild on the engine. | — |
| 2 | Model calls as Lua activities over the process-execution capability, with replay from recorded calls. The pieces are in [Agent calls, metrics and evals](#agent-calls-metrics-and-evals). | The engine pieces a and b below; [ADR-0059](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0059-model-calls-as-lua-activities-and-content-blocks.md) and [ADR-0060](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0060-process-execution-and-clock-capabilities-and-replay.md) (proposed) |
| 2b | Centurion's Impulsor-backed session capability and four-mode [Colours acceptance](#colours-session-acceptance). | Impulsor's library-only consumer entry and the [bounded session contract](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0073-bounded-impulsor-session-calls.md) |
| 3 | A tool-call activity, starting from the existing `workspace.read_file.v1` definition. | The tool-call activity's interface, still to design; the file-read capability |
| 4 | One short Lua loop that uses both. | Steps 2 and 3. A loop without tools needs only step 2 (piece l below). |
| 4b | `centuriond` on the engine ([ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md) decision 7): `centuriond` composes the engine's socket transport and on-demand lifecycle with Centurion's activities. The CLI runs a loop in-process, in an on-demand daemon with an idle cooldown, or in a long-running one. | The engine's socket transport (engine ADR-0014) and on-demand lifecycle, which land in the engine first |
| 5 | A live TUI that watches that run, as a client of `centuriond`'s run-event stream ([ADR-0070](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0070-one-run-event-stream-with-two-clients.md)). | Pushed activity progress from the engine ([Notes](#notes)) |
| 6 | The Anthropic API adapter, so the loop can run in CI: a Lua activity over an HTTP capability. | The HTTP capability, which this step adds ([spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#capabilities-and-grants)) |
| 7 | The PR triage loop in shadow mode on centurion-engine's own pull requests, as one CI step ([spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#pr-triage-loop)). | |
| 8 | A web run page that the pull-request comment links to. | |
| 9 | Loop authoring skills and agent ([spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#loop-authoring-skills-and-agent)): author a loop from a spec bundle and submit the loop and the bundle together, starting with a loop of step 4's kind. | What the bundle must carry |

The content-block format for step 2 is proposed in
[ADR-0059](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0059-model-calls-as-lua-activities-and-content-blocks.md).

## Agent calls, metrics and evals

Individual Claude and Codex calls, an example workflow, metrics for those
calls, and an eval framework in Lua with `<name>_eval.lua` beside the code
([spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md), [ADR-0062 to ADR-0070](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md#index)). The pieces
cover step 2 with Codex added, a loop *without* tools (part of step 4), and
evals. Capabilities, Lua activities and the effect log are engine features,
and Centurion builds on them after its pin moves.

| # | Piece | Where | Decided by |
|---|---|---|---|
| a | Accept the engine decisions: Lua modules, capabilities and grants on the run, Lua activities and the retry rule, the effect log. | centurion-engine | engine ADR-0029 to ADR-0032 ([index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md)) |
| b | Build them in the engine, with an example consumer that has toy capabilities (the [lua-activity example](https://github.com/locusipse/centurion-engine/blob/main/src/examples/lua-activity/README.md)). A child run keeps only the grants its parent names, on `lua-5.5-v11`. The one authorization rule changes behaviour for existing runs, so impulsor requests its grants and bumps its pin in step, or its runs stop | centurion-engine, impulsor | the same |
| c | Accept Centurion's decisions | here | [ADR-0059](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0059-model-calls-as-lua-activities-and-content-blocks.md), [ADR-0060](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0060-process-execution-and-clock-capabilities-and-replay.md), ADR-0061 (withdrawn, never accepted; replaced by [ADR-0125](https://github.com/locusipse/products/blob/7b46fc3/centurion/adrs/0125-evals-in-lua-beside-the-code.md)) |
| d | Move Centurion's engine pin to the release with b | [docs/engine.md](engine.md) | — |
| e | The `process.exec` capability, the supervisor from pull request #21 re-landed: commands in the run's worktree, with its grant limits. Claude and Codex calls do not use it; they run through `session.run` | `src/` | ADR-0060 §1, §5 (revised 2026-12-08) |
| f | The `clock` capability | `src/` | ADR-0060 §2 |
| g | `claude_call.lua`: arguments, parsing, content blocks. Not built: the model call is the host-owned activity `centurion.turn@1` (ADR-0110), and the `model_calls` metrics are piece k | the Lua library folder | ADR-0059 |
| h | Replay and recordings: a substitute `turn.call` labelled `replay`, the recordings file and `centurion recording export` (built in change P-165) | `src/host/`, `src/cmds/centurion/` | [ADR-0124](https://github.com/locusipse/products/blob/7b46fc3/centurion/adrs/0124-the-replay-backend.md) |
| i | `centurion eval`: discovery, the `eval` workflow (a child run per case), scorers, the report and `--json` (built in change P-165), and its evals: `lua/turn_eval.lua` for the model call (Claude Code and Codex cases, replacing `claude_call_eval.lua`), the read-and-answer example's eval and the two-vendor example's eval, with the turn eval's recordings from an observed live run (2026-12-15) and the examples' made against the fakes until their live findings are fixed | `src/`, the library folder | [ADR-0125](https://github.com/locusipse/products/blob/7b46fc3/centurion/adrs/0125-evals-in-lua-beside-the-code.md) |
| j | `codex_call.lua` and `codex_call_eval.lua`. Not built: Codex is a vendor of `centurion.turn@1`, and its cases are in `lua/turn_eval.lua` (piece i) | the library folder | ADR-0059, ADR-0125 |
| k | `centurion run metrics <run>`, over a `model_calls` row per finished turn and agent call (built in change P-165) | `src/cmds/centurion/`, `src/store/` | [ADR-0126](https://github.com/locusipse/products/blob/7b46fc3/centurion/adrs/0126-model-call-metrics-in-the-store.md) |
| l | The example loop: Claude summarises a diff, Codex lists what the summary missed, Claude revises once; with its eval, case diffs and recordings (built in change P-165 as the [diff-summary example](../plugins/centurion/skills/author-workflow/examples/diff-summary/main.lua); its recordings come from the fakes until its live finding is settled) | the examples folder | [ADR-0125](https://github.com/locusipse/products/blob/7b46fc3/centurion/adrs/0125-evals-in-lua-beside-the-code.md) |

The agent activity (`centurion.agent@1`, headless Claude Code on any prompt in
a run's worktree) is piece a of the delivery chain in the products
[roadmap](https://github.com/locusipse/products/blob/main/centurion/roadmap.md),
not piece a of the table above. It is built as
[ADR-0085](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0085-the-agent-activity.md) decided, runs through its own
`agent.run` capability beside `session.run`, and is described in the
[spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#the-agent-activity) and
[agent activity guide](guides/agent-activity.md). Its live smoke is not run yet.
Change P-86 adds `centurion.agent@2` over the same capability: Codex as a
second vendor, so one run can mix the two, and commands under the grant
inside the vendor's sandbox
([ADR-0106](https://github.com/locusipse/products/blob/b6167a64f5e33f9143ae4bd5c3041bfdb013a027/centurion/adrs/0106-codex-as-an-agent-vendor.md),
[ADR-0107](https://github.com/locusipse/products/blob/b6167a64f5e33f9143ae4bd5c3041bfdb013a027/centurion/adrs/0107-commands-under-an-agent-grant.md)),
with the
[build-then-review example](../plugins/centurion/skills/author-workflow/examples/build-then-review/main.lua);
its live check waits for the owner.
The delivery chain's status flips in products, in a pull request linked to the
one that built it.

The example loop is a cross-vendor draft, review and revise. The loop's
decisions stay in the workflow, and each step is one activity call. It uses
structured output (`response_schema`) instead of tools, so it needs nothing
from step 3. Its eval scores what is checkable without a model: every changed
file is mentioned, no file is invented, the summary states the change, and
it stays short.
It also checks that the revision happened exactly when Codex listed a miss.

## Colours session acceptance

Centurion's step 2b acceptance runs Colours as a Centurion workflow through
its Impulsor-backed session capability. The fixture comes from the earlier
herdr-backed T-071 runs and the Planar Colours test. Each case gets its own
temporary copy. The workflow starts T-001 (red) and T-003 (count) independently
and starts T-002 (blue) after T-001 succeeds. The fixture must end with `red`
and `blue` in `NOTES.md` and exactly `2` in `COLOURS.md`.
[Impulsor T-071 on Codex](https://github.com/locusipse/impulsor/tree/main/scenarios/t071) ·
[Impulsor T-071 on Claude Code](https://github.com/locusipse/impulsor/tree/main/scenarios/t071-claude) ·
[Planar fixture tests](https://github.com/locusipse/planar/blob/24b2c312e5ac4c6c45669c83621b562b12edeae4/evals/planar/cases/cross-host-handoff/fixture/home/projects/colours/testing-spec.md)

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
sending interactive input. The historical K7 refusal remains a separate
case: an unsupported execution surface refuses before dispatch and leaves
the fixture untouched.

The deterministic baseline writes scratch files. The frozen Colours session
workflow uses the native session activity with approved response fixtures
for all four profile identities. Those tests check the workflow, grant,
and durable receipts without launching vendor clients. Synthetic processes
exercise Impulsor's transport and the one-turn prompt gate separately.
The file oracle checks the exact notes and count checkpoints, rejects
unexpected fixture entries, and requires regular files. Live acceptance
requires the four vendor profiles and the file oracle together.
[ADR-0073](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0073-bounded-impulsor-session-calls.md)

The Herdr campaigns bootstrapped trust for the exact disposable fixture
before launch and restored the previous setting at teardown. Apply that
pattern in isolated vendor profiles for the live Colours cases. A trust or
permission prompt during a run stops the activity. Before enabling any
profile, verify its filesystem and tool scope and where the client writes
transcripts. For interactive clients, verify the readiness and turn
observer against the pinned client before forwarding a task.
[Codex campaign setup](https://github.com/locusipse/impulsor/blob/main/scenarios/t071/setup.lua) ·
[Claude Code campaign setup](https://github.com/locusipse/impulsor/blob/main/scenarios/t071-claude/setup.lua)

The experimental `centurion colours claude-print SOCKET GUEST_ID
EVIDENCE_DIR` command on arm64 macOS runs the frozen workflow in a prepared
Claude Code guest. The host checks the guest's full ID and isolated
configuration, reserves the guest once, and checks exact fixture changes
after each task. Use a fresh guest and an absolute path for a new host
evidence directory. The operator signs in inside the guest before the test.
The command records the database and sanitized casts in the evidence
directory. Authenticated completion has yet to be verified.

The [Codex exec qualification](guides/codex-exec.md)
completed the frozen three-task workflow through Impulsor in an authenticated
guest. The fixture held the exact red and blue notes and the count of two.
Each task retained a digest-bound metadata recording. The TUI and Explorer
observed the same three live attempt identifiers, and Explorer cleared
each pane after its session ended.

The interactive Codex startup probe runs the pinned client in an Impulsor
terminal without a prompt. It checks the guest login separately from the
rendered composer. The initial composer-shaped frame can appear before a
sign-in overlay, so readiness requires the fixture footer, the cursor at the
empty input, and consecutive samples. Run `centurion_host_tests '[.codex-startup]'`
with `CENTURION_CODEX_PROBE_NAME`, `CENTURION_CODEX_PROBE_GUEST` (full ID), and
`CENTURION_CODEX_PROBE_SOCKET` (absolute Docker socket path) set for the prepared
Codex guest. The probe uses a guest-side deadline. The corresponding
`centurion colours codex-interactive` command uses the same readiness check
and verifies one submitted and completed vendor turn per task. The authenticated
three-task run passed the exact fixture oracle and produced three different
vendor turns. The TUI and Explorer opened all three projected screens, and
the workflow finished after detaching the TUI.
[Interactive turn decision](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0077-codex-interactive-evidence.md)

The [guest image recipe](../src/host/testdata/colours-guest/Dockerfile)
pins the client versions. The first test harness pins the exact local image
ID recorded in [the guest verifier](../src/host/session_docker.cpp).
Rebuilding the recipe can produce a different image ID. The verifier
rejects that image until its identity has been reviewed and pinned.

## Notes

- **Fan-out maps to engine child runs**
  ([architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#fan-out)).
- **Step 5 needs an engine piece.** Activity progress is recorded but not
  pushed; see [architecture.md §Engine constraints](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#engine-constraints).
