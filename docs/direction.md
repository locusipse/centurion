# Centurion direction: an agent-facing harness substrate

## Status and scope

Accepted direction, 2026-12-05; updated 2026-12-06 with the owner's decisions
on Lua activities, capabilities and the effect log, and the answers to the
open questions of 2026-12-05. This is the canonical statement of what
Centurion is for. It supersedes the product intent in
[product-spec.md](legacy/product-spec.md), [tech-spec.md](legacy/tech-spec.md),
[roadmap.md](legacy/roadmap.md), [gap-analysis.md](legacy/gap-analysis.md),
[library-consumption.md](legacy/library-consumption.md) and
[consumer-integration.md](legacy/consumer-integration.md), which stay in place as
history.

This document owns the product direction, the repository boundaries and the
design decisions for the substrate. The ordered delivery slice lives in
[substrate-roadmap.md](substrate-roadmap.md). Engine semantics belong to
[centurion-engine](https://github.com/locusipse/centurion-engine/blob/master/docs/architecture.md)
and its [ADRs](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md).
Proposals here that change the engine need an engine ADR.

## Implementation status

| Capability | Status | Reference |
|---|---|---|
| Centurion consumes centurion-engine | Done (2026-12-05) | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md); engine [extraction plan](https://github.com/locusipse/centurion-engine/blob/master/docs/extraction-plan.md) phase P5 |
| Lua modules, capability interface, grants on the run, Lua activities, effect log (engine) | Built in the engine (2026-12-06; engine PRs [#94](https://github.com/locusipse/centurion-engine/pull/94), [#95](https://github.com/locusipse/centurion-engine/pull/95), [#96](https://github.com/locusipse/centurion-engine/pull/96), [#97](https://github.com/locusipse/centurion-engine/pull/97)); Centurion's pin has not moved to them. A child run keeps only the grants its parent names (`lua-5.5-v11`, engine PR [#98](https://github.com/locusipse/centurion-engine/pull/98), 2026-12-06) | [Capabilities and grants](#capabilities-and-grants), [Lua activities and retries](#lua-activities-and-retries), [The effect log](#the-effect-log); engine ADR-0029 to ADR-0032 ([index](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)), [Lua activities](https://github.com/locusipse/centurion-engine/blob/master/docs/cli.md#lua-activities) |
| Process-execution and clock capabilities (Centurion) | Planned | [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md) (proposed) |
| Model calls: content-block format, and Claude and Codex as Lua activities | Planned; proposed | [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md) (proposed), [substrate-roadmap.md](substrate-roadmap.md) |
| Backends: headless Claude Code, headless Codex, replay, Anthropic API | Planned; Claude Code, Codex and replay proposed | [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md), [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md) (both proposed) |
| Eval framework: `<name>_eval.lua` beside the code, `centurion eval` | Planned; proposed | [ADR-0061](adr/0061-lua-evals-beside-the-code.md) (proposed) |
| Tool definition shape and `workspace.read_file.v1` | Partial | ADR-0020; daemon-bound, not yet an engine activity |
| Write and exec tools in a sandbox | Planned | ADR-0040 (accepted; no code on `main`). An uncontained command runner exists on unmerged PR #21; see the [assessment](assessments/2026-12-05-pr-21-process-supervision.md). |
| Lua loop framework | Planned | — |
| `centuriond` on the engine: in-process, on demand with idle cooldown, long-running | Planned | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7; engine ADR-0014 (transport) and an engine ADR for the on-demand lifecycle |
| Run-event stream, TUI, web run page | Planned | — |
| PR triage loop | Planned | — |
| Build loop, attachments, archived-run benchmarks | Planned | — |
| Loop authoring skills and agent | Planned; they live in this repository as a plugin folder (decided 2026-12-06) | [Loop authoring skills and agent](#loop-authoring-skills-and-agent); [substrate-roadmap.md](substrate-roadmap.md) step 9 |
| Human gates: TUI item, CLI approve, reject and list, watching skill | Planned | [Human gates](#human-gates); engine primitives exist |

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
| centurion-engine | The pure workflow engine: mechanical runtime, workflow execution state, scheduling. Embedded in other applications. It never learns the words model, prompt, token or tool. It ships the capability interface and examples, and no capability of its own. |
| centurion | The harness substrate, a consumer of the engine. Agent loops are Lua workflows. Model calls and tools are activities, which may be written in Lua over native capabilities. Every capability Centurion uses is implemented here. |
| impulsor (planar-impulsor until 2026-12-05) | The engine's first consumer: scenario tests of the real interactive apps (Claude Code, Codex) through herdr. Its engine pin is at the ADR-0013 level (`cbdf7db`), behind engine master. |
| planar | Spec methodology as skills, agents and Markdown for Claude Code and Codex, plus the conductor plugin (which depends on impulsor and herdr). No engine. Its job ends at the spec bundle. It is being refocused on spec shapes: swappable spec methodologies that each end in a bundle ([Planar PRD](https://github.com/locusipse/products/blob/main/planar/prd.md)). |
| media-vault | A Swift macOS app with its own durable workflow runtime (`src/MediaVaultWorkflows`); a target consumer of centurion-engine with no AI in it. Named in the engine's [use cases](https://github.com/locusipse/centurion-engine/blob/master/docs/use-cases.md) and [ADR-0014](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md). |

Centurion covers what impulsor rules out: loops you own and run
yourself, and headless evaluation.

**The engine-boundary test.** If an application with no AI in it (media-vault
is the standing example) cannot use a feature, the feature belongs in
Centurion, not the engine.

## Decisions

| Topic | Decision |
|---|---|
| Loop construction | Lua composes loop shapes, policies and retries. The building blocks are a Lua framework on top of activities. |
| Effects | Three layers (decided 2026-12-05). A workflow is deterministic Lua, frozen per run, and calls activities. An activity is where non-deterministic work happens: it may be Lua, run once per attempt and never replayed, and it may call other Lua scripts and the capabilities its run was granted. Capabilities are the native C++ layer, and the only code that touches the world. A workflow reaches a capability only through an activity. See [Capabilities and grants](#capabilities-and-grants) and [Lua activities and retries](#lua-activities-and-retries). |
| Capabilities in the engine | The engine ships the capability interface and examples, and no capability of its own (decided 2026-12-05). Every Centurion capability is implemented in Centurion. Promoting one later to a third repository or into the engine is not decided. |
| Model-call granularity | Each model call is one capability call, recorded on its own in the [effect log](#the-effect-log) (decided 2026-12-05). An activity may prepare context, run functions and make more than one model call (decided 2026-12-06). The loop's decisions stay in the workflow: an activity does not decide what the loop does next. Whether that is enforced is [open](#open-questions). |
| Message format | Centurion's own thin format, modelled on content blocks, with one adapter per provider and an opaque extras field. |
| Provider order | Anthropic first. OpenAI and OpenRouter follow as adapters. |
| First backends | Headless Claude Code and headless Codex, each run stripped down to a single model call; temporary adapters on the way to direct API calls. Each is a Lua activity over the process-execution capability: building the arguments, parsing the output and extracting usage and cost are Lua (decided 2026-12-06). |
| Vendor agents | Centurion has no activity that hands a whole task to a vendor's agent (decided 2026-12-05). Whole-prompt runs belong to impulsor, which drives whole agents from the outside. Centurion owns every step of a loop itself, so each model call is recorded and comparable. The `provider.agent.<vendor>` activity on unmerged pull request #21 is dropped, and that branch's ADR-0073 is not carried over. |
| The previous product | Its code retires (decided 2026-12-05, [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)). The old daemon, console, TUI, `centurion.v1` gRPC contract and embedded engine are tagged `legacy/daemon-final` and removed from `main`. Centurion is rebuilt on the engine as a submodule, with the engine's toolchain and libraries. Designs carry over, not code, and no database is migrated. |
| `centuriond` | Rebuilt on the engine (decided 2026-12-05, [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)): the engine's daemon composed with Centurion's activities. A loop runs in-process in the `centurion` CLI, in an on-demand daemon the CLI starts and that retires after an idle cooldown, or in a long-running daemon. The transport and the on-demand lifecycle land in the engine first. |
| Transport | No gRPC. Callers reach a daemon over the engine's protocol: a Unix socket, owner-only, length-prefixed JSON frames ([engine ADR-0014](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md)). New socket communication extends that protocol in the engine. |
| Fan-out | Supported. Parallel tool calls and subagents map to engine child runs ([ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)). |
| Evals | Pin everything except the model; record cost, tokens and latency on every trace. |
| Eval files | An eval lives beside the Lua file it evaluates, as `<name>_eval.lua`, like Go's `_test.go` (decided 2026-12-05): `claude_call.lua` and `claude_call_eval.lua`, and a loop's eval beside the loop (decided 2026-12-06, [Where files live](#where-files-live)). An eval file is declarative: it returns its target, cases and scorers (decided 2026-12-06). Evals run against recorded responses by default, and live only on request (decided 2026-12-06). Detail in [ADR-0061](adr/0061-lua-evals-beside-the-code.md), proposed. |
| Retries | The activity is the retry unit, and a finished capability call is memoized by default (decided 2026-12-06). See [Lua activities and retries](#lua-activities-and-retries). |
| Secrets | Credentials never enter Lua, and redaction happens at the capability boundary, before anything is written (decided 2026-12-06). See [Secrets and retention](#secrets-and-retention). |
| UI | One run-event stream, built once, with two clients: a live TUI first, then a web run page that a pull-request check links to. Comparison views come later from the same history. |
| C++ and other-language workflows | Parked. |

## Model-call activity

A model call has the shape of a direct API call, and it is one capability
call, recorded on its own in the effect log. The activity around it may
prepare the context first, and may make more than one call. The loop that
decides what to call next lives in the workflow.

- **Input:** model; system prompt; messages in Centurion's content-block
  format; tool definitions; sampling settings (best effort, because headless
  Claude Code has no temperature control). Which backend is the activity
  called: `claude_call` or `codex_call` in the first slice.
- **Output:** content blocks (text and tool calls); stop reason; token usage,
  latency and cost; the raw provider response, kept opaque.
- **In the first backends** the call is one run of the CLI through the
  process-execution capability. The activity's Lua builds the arguments,
  parses the output and extracts usage and cost. Latency comes from the call's
  own record.
- **While running:** progress events for the live view.

Traces are stored in Centurion's format and stay comparable as models change: a
vendor's format revision must not break old runs. Each provider adapter
translates to and from it. Provider-specific fields, such as thinking blocks
and cache hints, travel in the extras field.

## Backends

| Backend | Purpose | Notes |
|---|---|---|
| Headless Claude Code (`claude -p`) | First live backend | Own system prompt; tools and MCP servers off; one turn; JSON output; run from an empty directory. |
| Headless Codex | Second live backend | The same stripped-down treatment. Flags checked on 2026-12-06 ([ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md), proposed). |
| Replay | Development and tests | Returns recorded results at no cost, from files committed beside the eval ([Evals](#evals)). |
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

## Capabilities and grants

Decided 2026-12-05 and 2026-12-06. The engine interface is engine ADR-0030
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).

- **A capability is the native C++ part.** Capabilities are the only code
  that touches the world: run a process, make an HTTP request, read a file,
  read the clock. The engine ships the interface; the application supplies
  the implementations.
- **One name, two objects.** A capability has a name and the limits it
  understands, such as which hosts or which paths. A grant belongs to the
  caller: this run may use HTTP, only to these hosts. In ADR-0020, ADR-0040
  and the engine's extension authorization, "capability" names a permission
  that is granted; read it as a grant of the capability with that name.
- **The grant is on the run, not on the capability,** so a PR loop can have
  read-only files while a build loop has write access to its sandbox. An
  activity can call exactly the capabilities its run was granted.
- **One authorization rule** (decided 2026-12-06). Anything that uses a
  capability needs the run's grant for it, whether a Lua activity or a native
  one. A native activity that declares no capabilities is unaffected.
- **A child run may only drop grants** in this slice, not narrow a grant's
  limits (decided 2026-12-06). That is a known limit: it will matter when a
  build loop fans out over different paths.
- **The list to start from:** process execution, HTTP, file read and clock.
  Credentials are handled inside process execution and HTTP. The set is not
  final.
- **The first set, for the Claude and Codex slice:** process execution, to
  launch the CLIs, and clock, to measure latency. HTTP waits for the API
  adapter, and file read for the read-file tool. Nothing else stays in C++ for
  this slice.

## Lua activities and retries

Decided 2026-12-05 and 2026-12-06. The engine surface is engine ADR-0031
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).

- **Lua activities exist.** As in Temporal, an activity is where
  non-deterministic work happens. Workflow Lua stays deterministic and is
  replayed; activity Lua runs once per attempt and is not replayed, so it may
  do I/O through capabilities.
- **An activity is not only a model call.** It may run functions, prepare
  context and then make the model call, in one activity. It may call other Lua
  scripts.
- **Why:** a new provider adapter, tool or preparation step is a Lua file a
  person or an agent can write, with no rebuild.

Retries:

- **The activity is the retry unit.** A retry starts the activity's Lua from
  the top. The retry policy (attempts and backoff) is configurable per
  activity.
- **A finished capability call is memoized by default, whatever the
  capability.** On a retry, a call that finished in an earlier attempt returns
  its recorded result, so the activity carries on from where it failed,
  working on the same inputs it saw the first time.
- **A call can be marked fresh.** It runs again on a retry, for example to
  read the latest version of a file.
- **An unfinished call counts as never started.** A call that started and
  recorded no result runs again on the retry.
- **A call that changes something outside can be marked once.** It is an
  option on the call, written in the Lua activity. If the outcome of a once
  call is unclear, it is not run again blindly: it first runs a check the
  author supplied that answers whether the thing already happened. Without a
  check, the activity parks or fails (decided 2026-12-06). The run sets which
  is the default, and a call can override it. The overall default is park,
  with a timeout that turns into a fail. A run with nobody watching, such as
  CI, sets fail.
- **A capability carries its own default.** Clock, file read and a model call
  default to run again. A capability that changes something outside, such as
  posting a comment or pushing, defaults to once. **Process execution defaults
  to once**, because it could run any command; the Claude and Codex activities
  mark their calls as fine to run again.
- **A memoized call is matched by its position in the activity's call order
  plus its input,** so two identical calls in one attempt stay distinct.
- **Latency comes from each call's own record,** because a retry that mixes
  recorded and fresh clock readings would give wrong latencies.
- **The effect log keeps every attempt,** so the cost of retries stays visible.
- **A run that doesn't store payloads still memoizes** (decided 2026-12-06).
  Results stay in memory while the run is alive, so an ordinary retry
  memoizes and nothing sensitive is written to disk. After a crash the memory
  is gone, but the effect log still knows which calls finished: a finished
  call that defaults to run again runs again, and a finished once call with no
  stored result parks or fails, as above. It is never run a second time
  blindly.
- **Which failures to retry is the author's choice.** The platform gives an
  activity a way to fail as not retryable, and sets no rule beyond that
  (decided 2026-12-06).
- **A retry does not pay twice.** A model call with the same input as a
  recorded call returns the recorded result, under the memoize rule.

Safety of an agent-written Lua activity:

- Grants limit what it can reach.
- Timeouts and memory limits on the activity stop runaway code.
- A new activity is dry-run against fake capabilities before it runs for real.
- No human approval is required for a new activity.

## The effect log

Decided 2026-12-05. The engine side is engine ADR-0032
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).

- **A capability records itself.** Calling a capability logs its input and
  output automatically. No activity author has to remember to log.
- **Two streams.** The workflow's event history stays small, and replay
  depends on every event in it. Beside it is the effect log: every capability
  call with its input, output and timing, keyed by run and activity attempt.
  For any run, every capability call's input and output can be seen.
- **It ages on its own terms.** It can be redacted or pruned by policy without
  endangering replay. A run archived as a benchmark keeps everything. Capture
  is full by default, and a sensitive run can turn payload capture down.
- **One timeline for a viewer.** The run view weaves the workflow history and
  the effect log together.
- **Why:** the engine records an activity's result, not what happened inside
  it. Without the effect log, context assembled inside an activity would
  vanish from the record.
- *Proposed, not settled:* large payloads, such as a file read or a model
  response, are stored by hash in the attachment store, and the entry keeps
  only the hash.

## Secrets and retention

Decided 2026-12-06.

- **Credentials never enter Lua.** The capability injects them.
- **Redaction happens at the capability boundary,** before anything is
  written, so a secret never lands on disk.
- **Retention is a per-run setting.** The default keeps everything locally.
- **Who may read a run is deferred** until there is a shared server.

## Where files live

Decided 2026-12-06.

- **Centurion has a Lua library folder, flat:** one file per activity, with
  its eval beside it, for example `claude_call.lua` and `claude_call_eval.lua`.
- **An eval's data goes in a folder,** with one subfolder per eval for its
  recordings and case files, the way Go keeps fixtures in `testdata`:
  `testdata/<name>_eval/` (decided 2026-12-06; not final, and restructured
  later if it gets unwieldy).
- **Loops follow the same rule.**
- **A bundle uses the same layout** inside the bundle.
- **The loop authoring skills live in this repository, as a plugin folder.**
  They version with the Lua framework and the capability list.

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

- Each tool becomes an engine activity, so the engine's history is the tool
  ledger. A tool may be a Lua activity over capabilities: the read-file tool
  over the file-read capability.
- The loop moves from the daemon's C++ into Lua.
- Session, snapshot and grant tables are tied to the console and daemon,
  and retire with them ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)).
  Grants come back on the run ([Capabilities and grants](#capabilities-and-grants)).
- The new content-block format needs a new model client or an adapter over the
  existing OpenAI-format one.

## Evals

The goal is to rerun the same evals as models change and measure the difference
in efficiency and output.

- **Pin everything but the model:** versioned loops, a fixed case set, and
  scorers independent of the backend that produced the trace.
- **Evals beside the code:** `<name>_eval.lua` next to the Lua file it
  evaluates, with declarative cases and scorers, run by `centurion eval`
  (see the Eval files decision; [ADR-0061](adr/0061-lua-evals-beside-the-code.md),
  proposed).
- **When evals run** (decided 2026-12-06): by default against recorded
  responses, which is free and fast; live only on request, through a flag or
  when a new model comes out.
- **Recorded responses are files committed beside the eval** (decided
  2026-12-06). A live run (`--live`) refreshes them by exporting from the
  effect log. An eval never reads an earlier run in the database, so CI needs
  no database.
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
  needs. The loop runs with read-only grants.
- **Untrusted input** (decided 2026-12-06). The model can only make a lane
  stricter. Auto-merge eligibility comes from hard signals: size, paths and
  tests. The model's read can send a pull request to a human, never the other
  way. Pull-request content is data.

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

## Human gates

Decided 2026-12-06. The engine primitives exist (see
[Engine constraints](#engine-constraints)); this is how a gate appears to a
person.

- A pending-approval item in the TUI.
- A CLI command to approve or reject a named gate.
- A CLI command that lists pending gates, with structured output.
- A skill that lets a sub-agent watch a run from a Claude Code session and
  surface gates, failures and budget warnings to the person.
- The watching skill relays and never approves. Approval comes from a person,
  and the record says who gave it.
- Notifications come later.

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

**Every run records the exact code it ran** (decided 2026-12-06), because a
generated loop differs each time: hashes of the loop, of every Lua activity
file it used, and of the Centurion build, recorded when it runs.

**Where they live** (decided 2026-12-06): in this repository, as a plugin
folder, versioned with the Lua framework and the capability list.

**Checking an agent-written loop before it runs** (decided 2026-12-06):

- **A validator** confirms the loop loads in the sandbox, calls only
  activities that exist, declares its grants and has a budget.
- **A dry run against fakes** returns a structured answer to the caller: the
  steps that would run, the grants needed and a cost range. The estimate is
  rough until similar archived runs exist to base it on.
- **A cost estimate is shown before anything live starts.**
- **A policy ceiling.** The team sets maximum grants and budget per
  repository, and a loop that asks for more is refused.
- **A done check** confirms the loop's exit depends on the acceptance checks
  passing, not on the model saying so.
- Not added now: a review of the loop against the spec by a second model, and
  a human gate for loops that ask for write, exec or network. Both wait until
  real runs show a need.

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

**Spec amendments and steering** (raised 2026-12-05; safe point decided
2026-12-06). A running loop can take an amended spec, and an engineer can
steer a running loop, without the workflow rewriting itself.

- **Inputs changed, same loop: a signal.** The signal waits in a queue. The
  loop picks it up only at its next step boundary, right after a step's
  commit, never in the middle of an activity. It takes the new bundle hash,
  re-plans from a clean tree, and the change is recorded in the run's history.
- **The loop's shape must change:** the run stops at its last commit and a new
  run starts, linked to the old one, with the new loop and the new bundle.
  Whether the engine can start that linked run is [open](#open-questions).
- Centurion's authoring skills decide which case an amendment is. Steering
  uses the same signal path.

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
- **Pin the code** (decided 2026-12-06). Every run records hashes of the
  loop, of every Lua activity file it used, and of the Centurion build, so a
  re-run of an archived run can say exactly what differs.
- **Re-runs cost fresh tokens;** caching cannot help on a new model. Centurion
  shows an estimated cost up front from the archived token counts and caps the
  re-run with a budget. Whether to spend is the team's call.

## Metrics and context views

Metrics and the ways to view them are core to the product.

- **Per-run drill-down**, stage by stage, built in Centurion.
- **Context at every step.** Every model call is a recorded capability call
  with its full input in the [effect log](#the-effect-log), so the exact
  context at any step can be shown, including context an activity assembled
  before the call.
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
([products/centurion/inbox](https://github.com/locusipse/products/blob/main/centurion/inbox/README.md)),
one file per item. A session sees an item only when it checks the inbox.

## Engine constraints

Constraints in centurion-engine that agent loops press on:

| Constraint | Effect on agent loops |
|---|---|
| Each evaluation issues one new durable command. Fan-out uses child runs ([ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md), `workflow.children` / `workflow.child`, `lua-5.5-v6`): at most 10,000 children per group, and a tree child ceiling of 64 by default, not yet configurable. | Parallel tool calls and subagents work as child runs. The open item is the tree ceiling, not missing fan-out. |
| Every evaluation replays the full history in a fresh Lua state, under a 4 MiB memory cap and about 1M instructions. These are fixed defaults, not consumer-settable. History rollover (`continue_as_new`) is a listed engine gap. | Loops with hundreds of turns and large transcripts get expensive. |
| Run budgets: at most 2^20 (1,048,576) attempts per run tree (default 16) and a 24-hour deadline cap ([ADR-0012](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0012-consumer-run-budgets.md)). (65,536 is the `activity_concurrency` bound, not the attempt ceiling.) | The deadline cap is shorter than a 24 to 48 hour job. |
| A Lua activity (engine [ADR-0031](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0031-lua-activities-over-capabilities.md), `lua-5.5-activity-v1`) runs in a fresh state per attempt with 64 MiB of memory and 100 million instructions by default, a host may set its own; its effect must be `idempotent`; the host registers it, a bundle can't carry one, and a remote worker doesn't serve one. | A Claude or Codex call fits the defaults; its prompt and transcript go through capabilities, not the Lua state. Centurion registers its Lua activities in its own binary. |
| The effect log ([ADR-0032](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0032-the-effect-log.md)) keeps one row per capability call, under a byte ceiling per run tree (64 MiB by default) and a retention the run sets at start. A finished call's value is reused from its record only when the capability marks the record as the value; otherwise it comes from memory, so after a restart such a call runs again, or, if it is a once call, counts as unclear. | Model calls are recorded in their redacted form, so a retry after a restart repeats a finished model call unless the activity has moved past it. |
| Heartbeats only renew an activity's lease. `evidence_publisher::publish_checkpoint` records progress durably, readable by polling; there is no push. `run history --follow` is not built, and ADR-0014 defers progress on the follow stream. | Confirmed missing: the live view needs an engine piece for pushed progress. |

Human gates have engine support: durable pause, resume and cancel; the
`workflow.interact` call and CLI `interaction list` / `answer`; signals
(`workflow.receive`, `lua-5.5-v9`); and durable timers (`lua-5.5-v8`).

## Open questions

- Does fork-from-history belong in the engine? Eval comparison and result
  caching both lean on it.
- Where does rate limiting live? One option is a generic keyed limiter in the
  engine, with Centurion mapping keys to providers. Related engine mechanisms:
  capacity lanes ([ADR-0017](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0017-claim-only-what-a-lane-can-take.md);
  concurrency, not rate) and exclusive keys
  ([ADR-0023](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0023-deduplicated-starts-and-exclusive-keys.md);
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
- What does the spec bundle contain, and what must it tell the authoring
  agent?
- How is the quality of acceptance checks judged?
- How does a spec handle an existing codebase?
- Can the engine start a linked new run for an amendment that changes the
  loop's shape? History rollover is a listed engine gap.
- Is the rule that an activity does not decide what the loop does next
  enforced at all, for example by a call limit carried on a grant, or does it
  stay a convention?

## Gaps

- **Who may read a run.** Where secrets are redacted and how long runs are
  kept are decided ([Secrets and retention](#secrets-and-retention)). Read
  access is deferred until there is a shared server.
- **What gets redacted.** Redaction happens at the capability boundary; the
  rules each capability applies are undesigned.

## Invariants

- The engine never learns the words model, prompt, token or tool.
- Each model call is one capability call, recorded on its own. An activity
  may make more than one; the loop's decisions stay in the workflow.
- A workflow reaches the world only through an activity, and an activity only
  through the capabilities its run was granted.
- Credentials never enter Lua.
- Traces are stored in Centurion's content-block format, never a vendor's.
- Done is mechanical: checks passing ends a build run.
- Submitted inputs are content-addressed and immutable.

## Cross-references

- [substrate-roadmap.md](substrate-roadmap.md): the ordered delivery slice.
- [Assessment of pull request #21](assessments/2026-12-05-pr-21-process-supervision.md):
  what on the process-supervision branch fits this direction, what belongs in
  the engine, and the order to re-land it.
- centurion-engine: [architecture](https://github.com/locusipse/centurion-engine/blob/master/docs/architecture.md),
  [extraction plan](https://github.com/locusipse/centurion-engine/blob/master/docs/extraction-plan.md),
  [use cases](https://github.com/locusipse/centurion-engine/blob/master/docs/use-cases.md),
  [ADRs](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md).
- Centurion ADRs carried forward: [ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md),
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md).
