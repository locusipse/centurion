# Centurion direction: an agent-facing harness substrate

## Status and scope

Accepted direction, 2026-12-05. This is the canonical statement of what
Centurion is for. It supersedes the product intent in
[product-spec.md](legacy/product-spec.md), [tech-spec.md](legacy/tech-spec.md),
[roadmap.md](legacy/roadmap.md), [gap-analysis.md](legacy/gap-analysis.md),
[library-consumption.md](legacy/library-consumption.md) and
[consumer-integration.md](legacy/consumer-integration.md), which stay in place as
history.

This document owns the product direction, the repository boundaries and the
design decisions for the substrate. The ordered delivery slice lives in
[substrate-roadmap.md](substrate-roadmap.md). Engine semantics belong to
[centurion-engine](https://github.com/locumipsum/centurion-engine/blob/master/docs/architecture.md)
and its [ADRs](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/README.md).
Proposals here that change the engine need an engine ADR.

## Implementation status

| Capability | Status | Reference |
|---|---|---|
| Centurion consumes centurion-engine | Done (2026-12-05) | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md); engine [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md) phase P5 |
| Model-call activity and content-block message format | Planned; contract proposed | [ADR-0059](adr/0059-model-call-activity-and-content-blocks.md) (proposed), [substrate-roadmap.md](substrate-roadmap.md) |
| Backends: claude -p, codex, replay, Anthropic API | Planned; claude -p, codex and replay proposed | [ADR-0060](adr/0060-headless-claude-and-codex-backends-and-replay.md) (proposed), [substrate-roadmap.md](substrate-roadmap.md) |
| Eval framework: `<name>_eval.lua` beside the code, `centurion eval` | Planned; proposed | [ADR-0061](adr/0061-lua-evals-beside-the-code.md) (proposed) |
| Tool definition shape and `workspace.read_file.v1` | Partial | ADR-0020; daemon-bound, not yet an engine activity |
| Write and exec tools in a sandbox | Planned | ADR-0040 (accepted; no code on `main`). An uncontained command runner exists on unmerged PR #21; see the [assessment](assessments/2026-12-05-pr-21-process-supervision.md). |
| Lua loop framework | Planned | — |
| `centuriond` on the engine: in-process, on demand with idle cooldown, long-running | Planned | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7; engine ADR-0014 (transport) and an engine ADR for the on-demand lifecycle |
| Run-event stream, TUI, web run page | Planned | — |
| PR triage loop | Planned | — |
| Build loop, attachments, archived-run benchmarks | Planned | — |
| Loop authoring skills and agent | Planned | [Loop authoring skills and agent](#loop-authoring-skills-and-agent); [substrate-roadmap.md](substrate-roadmap.md) step 9 |

The daemon (`centuriond`), console CLI and embedded engine modules on `main`
are the previous product. Their code retires: [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)
tags it as `legacy/daemon-final` and removes it from `main`. Centurion is
rebuilt on the engine, and so is `centuriond`.

## Direction

Centurion is an agent-facing harness substrate: the building blocks a person or
an agent uses to construct, run, watch and evaluate agent loops. It is not a
user-facing harness.

| Repository | Role |
|---|---|
| centurion-engine | The pure workflow engine: mechanical runtime, workflow execution state, scheduling. Embedded in other applications. It never learns the words model, prompt, token or tool. |
| centurion | The harness substrate, a consumer of the engine. Agent loops are Lua workflows; model calls and tools are native activities. |
| impulsor (planar-impulsor until 2026-12-05) | The engine's first consumer: scenario tests of the real interactive apps (Claude Code, Codex) through herdr. Its engine pin is at the ADR-0013 level (`cbdf7db`), behind engine master. |
| planar | Spec methodology as skills, agents and Markdown for Claude Code and Codex, plus the conductor plugin (which depends on impulsor and herdr). No engine. Its job ends at the spec bundle. It is being refocused on spec shapes: swappable spec methodologies that each end in a bundle ([Planar PRD](https://github.com/locumipsum/products/blob/main/planar/prd.md)). |
| media-vault | A Swift macOS app with its own durable workflow runtime (`src/MediaVaultWorkflows`); a target consumer of centurion-engine with no AI in it. Named in the engine's [use cases](https://github.com/locumipsum/centurion-engine/blob/master/docs/use-cases.md) and [ADR-0014](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md). |

Centurion covers what impulsor rules out: loops you own and run
yourself, and headless evaluation.

**The engine-boundary test.** If an application with no AI in it (media-vault
is the standing example) cannot use a feature, the feature belongs in
Centurion, not the engine.

## Decisions

| Topic | Decision |
|---|---|
| Loop construction | Lua composes loop shapes, policies and retries. The building blocks are a Lua framework on top of native activities. |
| Effects | Model calls, tool dispatch and the sandbox are native C++ activities, because the Lua sandbox has no I/O. |
| Model-call granularity | One activity is exactly one model call, so every call is recorded, replayable and cacheable. |
| Message format | Centurion's own thin format, modelled on content blocks, with one adapter per provider and an opaque extras field. |
| Provider order | Anthropic first. OpenAI and OpenRouter follow as adapters. |
| First backends | Headless Claude Code and headless Codex, stripped down to a single model call; temporary adapters on the way to direct API calls. |
| Vendor agents | Centurion has no activity that hands a whole task to a vendor's agent (decided 2026-12-05). Whole-prompt runs belong to impulsor, which drives whole agents from the outside. Centurion owns every step of a loop itself, so each model call is recorded and comparable. The `provider.agent.<vendor>` activity on unmerged pull request #21 is dropped, and that branch's ADR-0073 is not carried over. |
| The previous product | Its code retires (decided 2026-12-05, [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)). The old daemon, console, TUI, `centurion.v1` gRPC contract and embedded engine are tagged `legacy/daemon-final` and removed from `main`. Centurion is rebuilt on the engine as a submodule, with the engine's toolchain and libraries. Designs carry over, not code, and no database is migrated. |
| `centuriond` | Rebuilt on the engine (decided 2026-12-05, [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)): the engine's daemon composed with Centurion's activities. A loop runs in-process in the `centurion` CLI, in an on-demand daemon the CLI starts and that retires after an idle cooldown, or in a long-running daemon. The transport and the on-demand lifecycle land in the engine first. |
| Transport | No gRPC. Callers reach a daemon over the engine's protocol: a Unix socket, owner-only, length-prefixed JSON frames ([engine ADR-0014](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md)). New socket communication extends that protocol in the engine. |
| Fan-out | Supported. Parallel tool calls and subagents map to engine child runs ([ADR-0015](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)). |
| Evals | Pin everything except the model; record cost, tokens and latency on every trace. |
| Eval files | An eval lives beside the Lua file it evaluates, as `<name>_eval.lua`, like Go's `_test.go` (decided 2026-12-05). Each native activity has a thin Lua module (`claude.lua`, `codex.lua`) for its eval to sit beside, and a loop's eval sits beside the loop. An eval file is declarative: it returns its target, cases and scorers. Evals replay recorded calls by default and call live only when asked (decided 2026-12-06). Detail in [ADR-0061](adr/0061-lua-evals-beside-the-code.md), proposed. |
| UI | One run-event stream, built once, with two clients: a live TUI first, then a web run page that a pull-request check links to. Comparison views come later from the same history. |
| C++ and other-language workflows | Parked. |

## Model-call activity

The activity has the shape of a direct API call. The loop that decides what to
call next lives in Lua.

- **Input:** backend name and model; system prompt; messages in Centurion's
  content-block format; tool definitions; sampling settings (best effort,
  because headless Claude Code has no temperature control).
- **Output:** content blocks (text and tool calls); stop reason; token usage,
  latency and cost; the raw provider response, kept opaque.
- **While running:** progress events for the live view.

Traces are stored in Centurion's format and stay comparable as models change: a
vendor's format revision must not break old runs. Each provider adapter
translates to and from it. Provider-specific fields, such as thinking blocks
and cache hints, travel in the extras field.

## Backends

| Backend | Purpose | Notes |
|---|---|---|
| Headless Claude Code (`claude -p`) | First live backend | Own system prompt; tools and MCP servers off; one turn; JSON output; run from an empty directory. |
| Headless Codex | Second live backend | The same stripped-down treatment. Flags not yet worked out. |
| Replay | Development and tests | Returns recorded results from a run's history at no cost. |
| Local model | Plumbing tests | Any OpenAI-compatible local server. |
| Anthropic API | The target | The activity is designed to this shape. CI needs it, because a subscription login does not fit there, so this adapter moves up. |
| OpenAI, OpenRouter | Later | Adapters behind the same interface. |

The headless backends let loops be built on a Max subscription without API
fees. Known limits of the stripped-down `claude -p` backend:

- **Tool calls are lossy.** With the CLI's tools off it returns no native
  tool-call blocks for Centurion's tools, so the adapter prompts for structured
  output and parses it. This goes away on the API.
- **A small system prompt remains:** about 100 tokens of hardcoded base prompt
  survive the flags, per
  [one wrapper library's notes](https://docs.rs/crate/claude-code/latest/source/docs/claude-cli.md).
- **No sampling controls.** Temperature cannot be set.
- **Billing can surprise.** With `ANTHROPIC_API_KEY` set the CLI bills at API
  rates, and [one bug report](https://github.com/anthropics/claude-code/issues/43333)
  describes API billing with the key unset.
- **Unverified command.** Check each flag against `claude --help` before
  relying on it.

## Tool calls

Centurion has durable tool calls, built in July 2026 for the user-facing
harness ([ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md),
2026-07-16). They are thorough but narrow, and wired to the daemon.

What exists at `b98cb4aa`:

- **One tool**, `workspace.read_file.v1`. `store::tool_effect_class` has one
  value, `idempotent_read`. (Activities have a separate, wider
  `activity_effect` enum.)
- **A full ledger:** tool definitions, logical tool calls and dispatch attempts
  (migrations 0011 to 0013), with call-key idempotency, argument and result
  hashes, and ambiguous attempts that fail closed.
- **Authority:** workspaces, grants and frozen tool snapshots per agent session
  (ADR-0020).
- **A C++ loop:** the model and tool loop is sequential and owned by the daemon.
- **A model client** speaking OpenAI chat-completions through CLIProxyAPI
  ([tech-spec.md §Model routing and failover](legacy/tech-spec.md#model-routing-and-failover),
  ADR-0025, ADR-0026).
- **A decision without code on `main`:**
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md)
  (accepted 2026-08-03) covers workspace mutation and contained execution. No
  write tool exists anywhere. Unmerged pull request #21 adds a host-native
  command runner, `command.exec` (contracts @1 and @2), as extension-registry
  activities allowlisted by the daemon's `command_policy`. It is not
  ADR-0040's contained exec tool: it requires no capability grant, takes its
  workspace from arguments, contains neither filesystem nor network access
  (network posture is recorded, not enforced), and classes process runs as
  `idempotent` or `reconcilable` rather than `opaque_effect`. See the
  [assessment](assessments/2026-12-05-pr-21-process-supervision.md).

What carries over: the tool definition shape (name, version, effect class,
capability, argument and result schemas, digest); the capability vocabulary and
handle-based containment of ADR-0020 and ADR-0040; and failing closed on an
effect whose completion cannot be proven, which the engine's effect-evidence
records already do for activities.

What changes:

- Each tool becomes an engine activity registered through the extension
  registry, so the engine's history is the tool ledger.
- The loop moves from the daemon's C++ into Lua.
- Session, snapshot and grant tables are tied to the console and daemon,
  and retire with them ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)).
  Grants come back, if a tool needs them, as a design on the engine.
- The new content-block format needs a new model client or an adapter over the
  existing OpenAI-format one.

## Evals

The goal is to rerun the same evals as models change and measure the difference
in efficiency and output.

- **Pin everything but the model:** versioned loops, a fixed case set, and
  scorers independent of the backend that produced the trace.
- **Evals beside the code:** `<name>_eval.lua` next to the Lua file it
  evaluates, declarative cases and scorers, run by `centurion eval ./...`,
  replaying committed recordings unless `--live` (see the Eval files
  decision; [ADR-0061](adr/0061-lua-evals-beside-the-code.md), proposed).
- **Measure every call:** cost, tokens and latency on each trace.
- **Keep blocks modular:** the same loop runs against another model or backend
  by changing one input.
- **Reuse recorded results** *(proposed)*: caching model results by input hash,
  so a variants-by-cases matrix pays only for unseen calls.
- **Fork and compare** *(proposed; needs an engine ADR, because replay fails
  closed on divergence)*: start a run from another run's history up to step N,
  with one block changed.

The `claude -p` backend is good for checking that a loop shape works and weak
for showing one variant is reliably better, because it has no temperature
control and runs under plan limits.

## Live view

Watching runs live comes first, because it helps debug loops. The first UI is a
TUI.

- The viewer is a read-only subscriber to the run's event stream.
- Long activities such as model calls emit progress while they run; otherwise
  the view updates only when a call finishes. The engine has no push path for
  this yet (see [Engine constraints](#engine-constraints)).
- The run-event stream is its own surface, built once. The TUI and a web run
  page are its clients. The web page comes second and serves CI: a pull-request
  check links straight to the run. A desktop app is a later option.
- A comparison view over finished runs comes later, from the same history.

## CI for agent loops

Centurion's product shape is CI for agent loops: experiment locally with any
harness, then submit a workflow to Centurion for the durable, recorded run.

- **Integrate first.** Centurion runs as one step in an existing pipeline,
  through its CLI. Nobody replaces their CI to try it.
- **Own the agentic part only.** Centurion runs anything where a model decides
  what happens next. Builds and tests stay in existing CI. It is not a CI
  replacement (runners, caching, secrets, artifacts).
- **Visibility at the submission boundary.** Records and controls apply to
  submitted workflows, not to what engineers do on their own machines.
- **Distributed execution is the longer vision.** Centurion as the harness
  inside shared or distributed coding environments is a much larger build; the
  single-machine slice must not rule it out.

## First slice: PR triage loop

The first loop shipped with Centurion triages pull requests into lanes and
reviews them. It is advisory and read-only at first.

Flow: a CI step fires on a pull request and calls the Centurion CLI with the
repository and the diff; a classify step assigns a lane from hard signals
(size, paths touched, whether tests changed) plus a model's read of the risk;
the lane's loop runs; one summary comment is posted with annotations and a link
to the run.

| Lane | For | What runs | Outcome |
|---|---|---|---|
| Light | Trivial changes | A light check | Auto-merge eligible, or escalate |
| Thorough | Complex changes | The full review loop, checking specific things by complexity | Auto-merge eligible, another pass, or needs human review |
| Human | Risky changes | No automated verdict | Needs human review, annotated with where to look |

The review loop gathers context with read-only tools, makes one model call that
returns structured findings, then makes a second pass that checks each finding
against the code to drop false positives.

Guardrails:

- **Shadow mode first.** A pull request is labelled auto-merge eligible without
  being merged, and the build is never failed. The measure is how often humans
  agree with the label. Wrongly calling a change safe is the expensive mistake.
- Lane rules are configuration the team owns.
- Read-only tooling; `workspace.read_file.v1` covers most of what the loop
  needs.

Every run records lane, cost, tokens, latency, finding counts and whether the
human agreed. What makes it more than a review bot: the same loop re-runs on a
new model, with cost and quality side by side.

Dogfooding: the loop runs on centurion-engine's own pull requests first. The
author is also the judge there, so that agreement rate is a smoke test, not
proof.

## Build loop

The main goal: Centurion's [loop authoring agent](#loop-authoring-skills-and-agent)
builds a loop for a spec bundle, and Centurion runs it as a large autonomous
run that builds one feature from that spec.

Skeleton: input a spec bundle with its acceptance checks; plan; implement one step in a
sandboxed worktree; run the build and tests and feed failures back; repeat
within a budget; open a pull request, which the PR triage loop grades.

Rules:

- **Done is mechanical.** Checks passing ends the run, never the model saying
  it has finished.
- **Each step ends in a commit**, so the engine's fork and rollback line up with
  git history.

It needs write and exec tools inside a sandbox (ADR-0040, no code). The PR
triage loop comes first because it becomes the build loop's grader.

## Loop authoring skills and agent

Decided 2026-12-05. Centurion ships its own skills and an agent that author a
loop on demand from a spec bundle, then submit the loop and the bundle
together.

- **Authoring is a live step.** Once a spec exists and the engineer is working,
  the agent builds the loop for that bundle. Loops are not prepared in advance
  for each spec methodology.
- **Centurion owns the skills.** They run in the engineer's local harness
  (Claude Code, Codex), but Centurion owns and versions them. Authoring a loop
  requires knowing Centurion's Lua framework and its activities.
- **The spec bundle is the contract between Planar and Centurion.** Planar's
  job ends at the bundle.

The flow:

1. The engineer invokes Planar to produce the spec artifacts, the bundle.
2. The engineer invokes Centurion's skills, and the agent builds a loop for
   that bundle.
3. The loop and the bundle are submitted together and run durably in
   Centurion.

*Proposed, not decided:* a run records the exact loop that ran, because a
generated loop differs each time.

## Specs, attachments and submission

Centurion does not own how specs get written; that stays with the engineer or
team and their local harness (Planar today). Planar's job ends at the spec
bundle. Centurion's [loop authoring skills and agent](#loop-authoring-skills-and-agent)
build a loop for the bundle, and the loop and the bundle are submitted
together.

- A submission carries **attachments**: any artifact the loop needs, including
  a frozen snapshot of the spec and its acceptance checks.
- Attachments are **content-addressed and immutable**, stored by hash, so the
  run record points at exact inputs and a re-run gets the same spec.
- Without the frozen spec, the record shows what ran but not what it was meant
  to achieve, and a grader has nothing to judge done against.
- *Proposed:* the blob store is generic enough to live in the engine as an
  opaque store.

## Spec loops and comparing methodologies

A spec methodology can be built as a loop, so it can be measured against others
and swapped quickly. This is a way to compare how specs get written; it does
not move the spec process into Centurion, and build loops are still authored
per bundle, not prepared per methodology. A spec's quality shows only
downstream, so the comparison is end to end: the same feature brief, spec loop
A versus spec loop B, and the same version of the authoring skills building the
loop for each resulting bundle. Compare checks passed, cost and rework. The
comparison is noisy and needs several features and repeats; an authored loop
differs each time, which adds to the noise. Centurion supplies the measuring
stick, not the verdict: the team decides what better means and how much
evidence is enough.

## Archived runs as benchmarks

A finished feature can be rebuilt later with a new methodology or model in one
command: pick an archived run, swap the model or method, go.

Each archived run keeps the brief and attachments, the repository's starting
commit, the acceptance checks, the original trace with its numbers, and the
pinned sandbox image.

- Every finished feature becomes a benchmark case drawn from real work.
- **Separate method from model.** Months later the model has changed too, so
  the old workflow is also re-run on the new model, and those two runs are
  compared.
- **Pin the environment.** The sandbox image is archived with the run, so a
  rebuild does not fail for reasons unrelated to the method.
- **Re-runs cost fresh tokens;** caching cannot help on a new model. Centurion
  shows an estimated cost up front from the archived token counts and caps the
  re-run with a budget. Whether to spend is the team's call.

## Metrics and context views

Metrics and the ways to view them are core to the product.

- **Per-run drill-down**, stage by stage, built in Centurion.
- **Context at every step.** Every model call is a recorded activity with its
  full input, so the exact context at any step can be shown.
- **Context diffs.** One step against the one before: what was added, what
  compaction dropped, how tokens split between spec, tool output and history.
- **Aggregate dashboards are exported** to tools teams already use. Centurion
  does not build a charting product.

## Parked

**Workflows in C++ and other languages.** Ideas so far: one native workflow
interface where all time, randomness and effects go through a context object,
with the Lua runner as one implementation; Lua is sandboxed while C++ workflow
code is on the honour system, and replay failing closed on divergence catches a
workflow that reads a clock or does I/O; a C ABI first, giving Python and any
language with a C FFI a way in; an ABI shaped as a state-machine step (the
engine hands over the next event and gets commands back), avoiding a coroutine
suspended across a language boundary; binding external libraries mostly in
activities unless the library is pure.

**Handing ideas to running sessions.** Ideas and consumer requests go in the
product inbox
([products/centurion/inbox](https://github.com/locumipsum/products/blob/main/centurion/inbox/README.md)),
one file per item. A session sees an item only when it checks the inbox.

## Engine constraints

Constraints in centurion-engine that agent loops press on:

| Constraint | Effect on agent loops |
|---|---|
| Each evaluation issues one new durable command. Fan-out uses child runs ([ADR-0015](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md), `workflow.children` / `workflow.child`, `lua-5.5-v6`): at most 10,000 children per group, and a tree child ceiling of 64 by default, not yet configurable. | Parallel tool calls and subagents work as child runs. The open item is the tree ceiling, not missing fan-out. |
| Every evaluation replays the full history in a fresh Lua state, under a 4 MiB memory cap and about 1M instructions. These are fixed defaults, not consumer-settable. History rollover (`continue_as_new`) is a listed engine gap. | Loops with hundreds of turns and large transcripts get expensive. |
| Run budgets: at most 2^20 (1,048,576) attempts per run tree (default 16) and a 24-hour deadline cap ([ADR-0012](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0012-consumer-run-budgets.md)). (65,536 is the `activity_concurrency` bound, not the attempt ceiling.) | The deadline cap is shorter than a 24 to 48 hour job. |
| Heartbeats only renew an activity's lease. `evidence_publisher::publish_checkpoint` records progress durably, readable by polling; there is no push. `run history --follow` is not built, and ADR-0014 defers progress on the follow stream. | Confirmed missing: the live view needs an engine piece for pushed progress. |

Human gates have engine support: durable pause, resume and cancel; the
`workflow.interact` call and CLI `interaction list` / `answer`; signals
(`workflow.receive`, `lua-5.5-v9`); and durable timers (`lua-5.5-v8`).

## Open questions

- Does fork-from-history belong in the engine? Eval comparison and result
  caching both lean on it.
- Where does rate limiting live? One option is a generic keyed limiter in the
  engine, with Centurion mapping keys to providers. Related engine mechanisms:
  capacity lanes ([ADR-0017](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0017-claim-only-what-a-lane-can-take.md);
  concurrency, not rate) and exclusive keys
  ([ADR-0023](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0023-deduplicated-starts-and-exclusive-keys.md);
  accepted, not built).
- Planar's conductor plugin uses impulsor to launch real Planar runs in
  host sessions, which is outside impulsor's stated scope (scenario tests).
  Does launching stay in impulsor or move to Centurion?
- Planar's job ends at the spec bundle, so Planar does not author the loops
  Centurion runs. Does Planar keep its own local loop shapes
  (`plugins/planar/references/loop.md`, its profiles, and `workflows/run.js`,
  a Claude Code dynamic workflow) for its own process, or retire them?
- Should each Centurion block trace to a Planar gap-log entry or to a loop that
  has actually run? Planar's gap logs are per project
  (`~/.planar/projects/<p>/gaps.md`) and record Planar-side tooling needs, so
  tracing blocks to them maps different kinds of thing; G-005, G-015 and G-016
  are the most relevant. Context: Planar dropped its own engine (the
  C++26/Lua/SQLite CLI in planar-archive, not centurion-engine) because that
  engine's constraints shaped the workflows and small scripts reproduced much
  of its output.
- What does a prior-art pass turn up? None has been done for this direction.
- Where do the loop authoring skills and agent live: in this repository, or in
  a component of their own?
- What must the spec bundle tell the authoring agent?
- How is an agent-authored loop checked before it is admitted to run?

## Gaps

- **Secrets and sensitive data.** Recording the full context at every step puts
  keys and private code into a durable record. Needed: redaction rules,
  retention rules, and a decision on who can read a run.
- **Untrusted input.** The PR loop reads diffs and comments written by others; a
  crafted one could steer the model into the auto-merge lane. Lane decisions
  need hard signals a model cannot override, and pull-request content is data.
- **Version pinning.** Re-running an archived run needs the old loop and block
  versions, not only the inputs. The engine freezes a workflow's source per
  run; Centurion's Lua framework and native activities need the same.
- **Human gates.** A long build run needs a durable pause for approval and
  resume. The engine primitives exist (see [Engine constraints](#engine-constraints));
  how a gate appears to a person, in the TUI, the web page or a pull request,
  is undesigned.

## Invariants

- The engine never learns the words model, prompt, token or tool.
- One model-call activity is exactly one model call.
- Traces are stored in Centurion's content-block format, never a vendor's.
- Done is mechanical: checks passing ends a build run.
- Submitted inputs are content-addressed and immutable.

## Cross-references

- [substrate-roadmap.md](substrate-roadmap.md): the ordered delivery slice.
- [Assessment of pull request #21](assessments/2026-12-05-pr-21-process-supervision.md):
  what on the process-supervision branch fits this direction, what belongs in
  the engine, and the order to re-land it.
- centurion-engine: [architecture](https://github.com/locumipsum/centurion-engine/blob/master/docs/architecture.md),
  [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md),
  [use cases](https://github.com/locumipsum/centurion-engine/blob/master/docs/use-cases.md),
  [ADRs](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/README.md).
- Centurion ADRs carried forward: [ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md),
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md).
