# Centurion spec

What Centurion does. This is the anchor of its spec: it states the behaviour
here and links the documents that hold the detail of one area
([Specialized documents](#specialized-documents)).

- Why Centurion exists, for whom and in what order: the owning product,
  Centurion, in the products repository
  ([centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md),
  private).
- How it is built: [architecture.md](architecture.md).
- Why a choice was made: [the ADR index](adr/README.md).
- The engine's own behaviour (replay, runs, activities, bundles, the Lua host
  surface): [centurion-engine](https://github.com/locusipse/centurion-engine/blob/main/docs/architecture.md)
  and its [ADRs](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md).

Sections marked **Planned** describe behaviour that is decided and not built.
What is built today is in [Implementation status](#implementation-status).
The retired product's documents in [legacy/](legacy/) are history, not
authority.

## Scope

Centurion is a set of building blocks for constructing, running, watching and
evaluating agent loops.

- An agent loop is a Lua workflow on centurion-engine.
- Model calls and tools are activities. An activity may be Lua over native
  capabilities that Centurion implements.
- Every model call and every effect on the world is recorded, so a run can be
  inspected, re-run and compared.
- Centurion runs a loop from its CLI, so a loop can run as one step in an
  existing CI pipeline. Builds and tests stay in that pipeline
  ([Running in CI](#running-in-ci)).

## Implementation status

Status (2026-12-07).

| Capability | Status | Reference |
|---|---|---|
| Centurion consumes centurion-engine | Done (2026-12-05) | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md); engine [extraction plan](https://github.com/locusipse/centurion-engine/blob/main/docs/extraction-plan.md) phase P5 |
| The `centurion` command: the engine's command families over Centurion's runtime options, plus `version`, `run watch`, `gate`, `steer`, `annotate` and `delivery start` | Done (2026-12-05). It registers `centurion.agent@1` and `agent.run` ([ADR-0085](adr/0085-the-agent-activity.md)), and `centurion.check@1`, `process.exec` and `clock` ([ADR-0087](adr/0087-check-activity-and-process-exec-contract.md)) (2026-12-08), and `centurion.commit@1` and `delivery start` ([ADR-0091](adr/0091-the-delivery-chain.md), proposed) | [The centurion command](#the-centurion-command) |
| Lua modules, capability interface, grants on the run, Lua activities, effect log (engine) | Built in the engine (2026-12-06; engine PRs [#94](https://github.com/locusipse/centurion-engine/pull/94), [#95](https://github.com/locusipse/centurion-engine/pull/95), [#96](https://github.com/locusipse/centurion-engine/pull/96), [#97](https://github.com/locusipse/centurion-engine/pull/97)); Centurion's pin has not moved to them. A child run keeps only the grants its parent names (`lua-5.5-v11`, engine PR [#98](https://github.com/locusipse/centurion-engine/pull/98), 2026-12-06) | [Capabilities and grants](#capabilities-and-grants), [Lua activities and retries](#lua-activities-and-retries), [The effect log](#the-effect-log); engine ADR-0029 to ADR-0032 ([index](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md)), [Lua activities](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md#lua-activities) |
| Process-execution and clock capabilities, and the `centurion.check@1` and `centurion.commit@1` activities (Centurion) | Built and registered in the general `centurion` command (2026-12-08; the commit activity 2026-12-09, proposed): run a granted build or test command in a worktree, with grants checked at start. A grant may name the calling root run's own worktree, checked against the repository on every call ([ADR-0091](adr/0091-the-delivery-chain.md), proposed). No replay substitute, no resource ceilings, no contained execution. The contract is ADR-0087, accepted. | [Process execution and the clock](#process-execution-and-the-clock), [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md) (accepted), [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md) (accepted) |
| Session capability: agent command-line calls in a virtual terminal, over the Impulsor library (Centurion) | Impulsor integration, the private session activity and Colours response replay exercise the contract offline. The Codex exec qualification completed one authenticated T-001 activity and verified its file change. The full four-profile Colours acceptance remains open. | [ADR-0073](adr/0073-bounded-impulsor-session-calls.md), [Colours acceptance](substrate-roadmap.md#colours-session-acceptance) |
| The agent activity `centurion.agent@1` over the `agent.run` capability: headless Claude Code on any prompt in a run's worktree | Built (2026-12-08) and registered in the `centurion` binary; tested offline against a fake `claude`; the live smoke is not run yet | [The agent activity](#the-agent-activity), [ADR-0085](adr/0085-the-agent-activity.md) |
| The workspace snapshot `centurion.workspace@1` over the read-only `workspace.changes` capability, and `wf.changes` | Built (2026-12-09), proposed in [ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md); tested offline with the fake claude and real temporary repositories. Live tree browsing waits on the daemon (R77). | [The workspace snapshot](#the-workspace-snapshot) |
| Centurion's own store: the file, its migration series and identity, the spec tables and their functions, the `store.put` capability and `centurion.store@1` activity that write a plan, a gate or a gate's outcome to it, and the `store.read` capability and `centurion.store-read@1` activity that read the CLI's rows | Built (2026-12-09), proposed in [ADR-0093](adr/0093-centurions-store-and-the-plan-table.md) and [ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md); tested offline: a write, a retry after a failure past the commit, a replay, a conflict, a scoped read, a replayed read and the refusals. `wf.gate`, `centurion gate list|approve|reject` and `run watch` use the gate tables ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md) sections 3 to 5); steering does not yet. `centurion plan show` reads a revision back from the store alone. The delivery conductor records each plan revision through the activity before its `plan` gate, and its reviews, decisions and the pull request text ([ADR-0096](adr/0096-delivery-records-in-the-store.md)); `centurion pr show` and `centurion review show` read them. The spec tables (migration 0008, ADR-0092 as amended: versions, batches, comments, answers) and their functions are built and tested in the store module; readers never migrate. | [Centurion's store](#centurions-store) |
| The spec version `centurion.store-document@1` over the `store.document` capability, which writes each version to Centurion's store and reads a stored comment batch, the `revise` gate answer and the batch read (`wf.spec_version`, `wf.spec_batch`, `delivery.validate_batch`) | Built (2026-12-09) and rebuilt on the store (step r3), proposed in [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md); tested offline with the fake claude and real temporary repositories. Every `annotate` reader (`show`, `add`, `list`, `history`) reads the store (step r4), and `annotate history --json` is the contract `centurion.spec.v1`. `centurion annotate` is built ([Human gates](#human-gates)), and so is the conductor's revision loop with `centurion-delivery-revise@1` ([The delivery chain](#the-delivery-chain)). Explorer shows the recorded versions, comments and answers read-only (ADR-0092 section 9; creating comments in the browser is its next step). | [Spec versions](#spec-versions-and-comments) |
| The delivery chain: the module `centurion.delivery`, the stage bundles spec, plan, build, review, decide and the conductor with its gates | Built (2026-12-09), proposed in [ADR-0091](adr/0091-the-delivery-chain.md); tested offline end to end with the fake claude: the happy path, rework to the build and to the plan, escalation by rounds, budget and attempts, rejected gates, steering and `serve`. One live run reached the `pr` gate at 0.57 USD (ADR-0091 section 7); it also found a defect the offline tests missed, left for its own Red-test commit: a denied read tool fails a review call as `blocked`. | [The delivery chain](#the-delivery-chain) |
| Model calls: content-block format, and Claude and Codex as Lua activities | Planned; proposed | [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md) (proposed), [construction plan](substrate-roadmap.md) |
| Backends: headless Claude Code, headless Codex, replay, Anthropic API | Headless Claude Code built as the agent activity ([ADR-0085](adr/0085-the-agent-activity.md)); Codex, replay and the Anthropic API planned | [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md) (proposed), [ADR-0085](adr/0085-the-agent-activity.md) (accepted). Vendor agents never run through `process.exec` ([ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md)) |
| Eval framework: `<name>_eval.lua` beside the code, `centurion eval` | Planned; proposed | [ADR-0061](adr/0061-lua-evals-beside-the-code.md) (proposed) |
| Tool definition shape and `workspace.read_file.v1` | Partial | ADR-0020; daemon-bound, not yet an engine activity ([architecture](architecture.md#tool-calls-from-the-daemon-era)) |
| Write and exec tools in a sandbox | Planned | ADR-0040 (accepted; no code on `main`). An uncontained command runner exists on unmerged PR #21; see the [assessment](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md). |
| Lua loop framework | Planned | — |
| `centuriond` on the engine: in-process, on demand with idle cooldown, long-running | Planned | [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7; engine ADR-0014 (transport) and an engine ADR for the on-demand lifecycle; [architecture](architecture.md#centuriond-and-transport) |
| Run-event stream, TUI, web run page | Local TUI and Explorer read the daemon history. Workers can publish captured stdout and stderr for an attempt. The Explorer link action adds run or event evidence to the CI job summary. General pushed activity progress remains planned. | [Live view](#live-view), [ADR-0070](adr/0070-one-run-event-stream-with-two-clients.md) |
| PR triage loop | Planned | [PR triage loop](#pr-triage-loop) |
| Build loop, attachments, archived-run benchmarks | Planned | [Build loop](#build-loop), [Specs, attachments and submission](#specs-attachments-and-submission), [Archived runs and re-runs](#archived-runs-and-re-runs) |
| Loop authoring skills and agent | Planned; they live in this repository as a plugin folder (decided 2026-12-06) | [Loop authoring skills and agent](#loop-authoring-skills-and-agent); [construction plan](substrate-roadmap.md) step 9 |
| Human gates: TUI item, CLI approve, reject and list, watching skill | Local TUI item built. `wf.gate` and `wf.steering` built in the library, and the `gate` and `steer` commands built; a gate, its answer attempts and its outcome are rows of Centurion's store ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md), proposed). The watching skill is planned. | [Human gates](#human-gates), [ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md) |

The `centurion` binary runs Lua bundles and scripts through the engine's
commands (`bundle`, `script`, `run`, …), with Centurion's activities
registered: today the agent activity (see [The agent activity](#the-agent-activity)). `centuriond` is rebuilt on the
engine later. The previous product's code, the old `centuriond` with its
console, TUI and gRPC contract, is at the tag `legacy/daemon-final`
([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)), and its docs
are in [legacy/](legacy/).

## The centurion command

The `centurion` binary carries the engine's command families
(`centurion.engine.commands`, engine ADR-0025: `db`, `bundle`, `script`,
`run`, `interaction`, `serve`) over Centurion's runtime options, so they run
Centurion's activities. It adds `version`, [`run watch`](#live-view), the [`gate` and `steer` commands](#human-gates),
[`delivery start`](#the-delivery-start), [`plan show`](#plan-show) and [`pr show` and `review show`](#pull-request-and-review-show).

- The database is `--database`, else `$CENTURION_DATABASE`, else
  `centurion.db`. Centurion's own [store](#centurions-store) is a second file:
  `$CENTURION_STORE` when it is set and not empty, otherwise `<stem>-store.db`
  beside the database (`centurion-store.db` for the default), made absolute.
  `main` resolves `--database` by the engine's rule before the command line is
  parsed, so the store capability and the command name the same file. A database
  of `:memory:` with no `CENTURION_STORE` has no store: a write fails
  `store_unavailable`. Back up both files.
- The commands are documented once, in the engine's
  [docs/cli.md](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md).
- Centurion's own commands, such as `centurion eval` and
  `centurion run metrics`, are **planned**
  ([ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md),
  [ADR-0061](adr/0061-lua-evals-beside-the-code.md), both proposed).

How the binary is built on the engine is in [engine.md](engine.md).

### The delivery start

`centurion delivery start <bundle[@version]> [--input JSON] [--key K] [--effects JSON] [--wait] [--timeout S] [--local]`
([ADR-0091](adr/0091-the-delivery-chain.md) section 2, proposed) starts a bundle
run as `run start` does, with one difference: the run's budget is the delivery
profile, set for that start only. A delivery run waits at gates for hours, which
the default budget (30 minutes, 16 attempts, 1 MiB) cannot hold. The profile is
a 24-hour run deadline, 4096 attempts, 16 MiB each of input, result and
evidence, a 256 MiB effect log and 4 live attempts. `run start`, `script run` and
every other start keep the defaults, and no runtime default changes. Through a
daemon that serves the database the profile goes in the `budget` argument of
`run.start_bundle`. `--local` is refused while a daemon serves the database, as
for `run start`. The run deadline is absolute from the run's creation and is
checked when an activity is claimed, so a wait at a gate counts, and a run held
longer than 24 hours fails at its next activity with `run_deadline_exceeded`.
`--wait` with `--local` returns at the first gate; `centurion serve` continues
the run after the gate is answered.

## Effects: workflows, activities and capabilities

There are three layers ([ADR-0063](adr/0063-effects-reach-the-world-through-granted-capabilities.md)):

- A **workflow** is deterministic Lua, frozen per run. It calls activities and
  holds the loop's decisions.
- An **activity** is where non-deterministic work happens. It may be Lua, run
  once per attempt and never replayed. It may call other Lua scripts and the
  capabilities its run was granted.
- A **capability** is native C++, and the only code that touches the world.

A workflow reaches a capability only through an activity. Loop shapes,
policies and retries are composed in Lua, from a framework on top of
activities.

## Capabilities and grants

The engine interface is engine ADR-0030
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md)).
Centurion's side is [ADR-0063](adr/0063-effects-reach-the-world-through-granted-capabilities.md).

- **A capability is the native C++ part.** Capabilities are the only code
  that touches the world: run a process, make an HTTP request, read a file,
  read the clock. The engine ships the interface; Centurion supplies the
  implementations.
- **One name, two objects.** A capability has a name and the limits it
  understands, such as which hosts or which paths. A grant belongs to the
  caller: this run may use HTTP, only to these hosts. In ADR-0020, ADR-0040
  and the engine's extension authorization, "capability" names a permission
  that is granted; read it as a grant of the capability with that name.
- **The grant is on the run, not on the capability,** so a PR loop can have
  read-only files while a build loop has write access to its sandbox. An
  activity can call exactly the capabilities its run was granted.
- **One authorization rule.** Anything that uses a capability needs the run's
  grant for it, whether a Lua activity or a native one. A native activity
  that declares no capabilities is unaffected.
- **A child run may only drop grants,** not narrow a grant's limits. That is a
  known limit: it will matter when a build loop fans out over different
  paths.
- **The list to start from:** process execution, HTTP, file read and clock.
  Credentials are handled inside process execution and HTTP. The set is not
  final.
- **The first set:** process execution, to run a build or a test in a run's
  worktree, and clock. `process.exec` never launches Claude or Codex: a grant
  that names one is refused, and the CLIs run through the session capability
  below. A call's duration comes from the call's record in the effect log, not
  from the clock. HTTP comes with the API adapter, and file read with the
  read-file tool
  ([ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md),
  accepted; [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md),
  accepted, has the detail).
- **A granted command is trusted with the host.** `process.exec` is not a
  sandbox. A program in a grant runs as Centurion's user, with the host's
  file system, network and toolchains, and can start anything it can reach,
  including a vendor agent through an interpreter. The grant is the list of
  what may start, and it is reviewed before a run is admitted. A bundle that
  grants `process.exec` and calls `centurion.check` also declares each listed
  program safe to repeat.
- **A grant's worktree is a path, or the root run's own.** The string form
  names one existing directory. The object form
  `{"root_run": true, "repository": "/abs/repo"}` names the worktree that
  `agent.run` makes for the calling root run: it is resolved on every call and
  must be a linked work tree of the repository (`worktree_missing` before the
  run's first agent call, `worktree_mismatch` for anything else), so a check
  runs in the directory its agent edited, in every runtime that evaluates runs
  ([ADR-0091](adr/0091-the-delivery-chain.md), proposed, section 1).
- **Planned: the session capability.** Headless Claude Code and Codex calls,
  and other agent command-line tools, run through a capability that starts
  the program in a virtual terminal, supervises it and records the session.
  It is implemented in centurion and links the impulsor library for the
  terminal machinery
  ([ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md)).
  Its shape, how it relates to `process.exec`, input to a running call, and
  how a recording fits the effect log and replay are open (ADR-0071, Not
  decided).

The private session runtime can bind a run to approved dispatch slots.
Each slot matches the workflow entry source digest and the approved activity
request digest. Only the admitted root and its owned children can use the
slots. A slot permits one dispatch across the run tree. A retry of the
same activity may reuse its confirmed receipt. The normal CLI still refuses
session grants. The submission and preflight path is defined in
[ADR-0081](adr/0081-scoped-session-admission.md).

A host-only replay preflight accepts a bounded inventory of module-free v6
or v7 bundles, an explicit root and input, and snapshots of the spec and
acceptance checks. It compares an independently supplied approval digest
before opening the database. The private runtime installs the verified
bytes, supplies its own grant, and runs only the approved replay records.
The retained database and sibling submission directory preserve the result,
bundle bytes and attachments. The caller checks the result against the
acceptance criteria.

### Colours replay preflight

```sh
centurion colours preflight SUBMISSION.json NEW_ABSOLUTE_EVIDENCE_DIR --sha256 REVIEWED_SHA256
```

Supply the reviewed SHA-256 of the exact JSON file. The closed submission
object has these fields.

| Field | Value |
|---|---|
| `scenario` | `ordered` or `parallel` |
| `root`, `root_version` | Root bundle name and integer version |
| `worker` | Bundle name permitted to call `centurion.session_run@1` |
| `bundles` | Array of objects with `manifest` and `lua` strings containing the exact `bundle.json` and `main.lua` bytes |
| `spec`, `acceptance` | Exact spec and acceptance-check text |

Centurion supplies the root input, a JSON object keyed by the task IDs
below. Pass each value through as the session activity request. The host
supplies the Codex profile and grants. Use `--profile codex-exec` to check
the headless profile. The default is `codex-interactive`. Author manifests
without grants and use the returned receipt to check each task's outcome.

| Scenario | Tasks and expected positive result | Negative control |
|---|---|---|
| `ordered` | Start red (T-001) before blue (T-002), then return `{"red":"T-001","blue":"T-002"}`. | The blue receipt fails. The workflow must fail. |
| `parallel` | Join one three-child group keyed by `red`, `count` and `green`, with concurrency three. Return `{"red":"T-001","count":"T-003","green":"T-004"}`. | The count receipt fails. The workflow must collect all three results and fail. |

A passing preflight emits one JSON report with replay mode, digests and
both run IDs. Evidence stays in `positive.db`, `negative.db` and their
submission snapshots. Exit 1 indicates a failed replay check or execution
error. Exit 2 indicates an unreadable, malformed or unapproved submission
file. Replay verifies orchestration and receipt handling. Live terminal
overlap and resulting files are measured by the separate live eval.

The private authored Colours launch path repeats both replay cases with
the selected native profile and the same frozen input it will use for
dispatch. It saves both run IDs, the candidate digest, the profile, task
count, concurrency and deadlines before calling the native dispatcher
factory. The live database installs the same frozen candidate. Failure in
either replay stops before dispatcher setup. The Workbench replay command
continues to run without any vendor sessions.

Completed interactive Codex receipts can include `turn_started_unix_ms`
and `turn_finished_unix_ms` from the matched vendor rollout. These fields
travel together and are absent when no corroborated interval is available.
Use them to grade overlap on the shared Docker host.
[Turn timing decision](adr/0082-interactive-codex-turn-intervals.md)

### Run reviewed Colours live

On a build with Impulsor support, use the same reviewed submission file
with `centurion colours run-reviewed SUBMISSION.json SOCKET GUEST EVIDENCE`.
Supply `--sha256`, `--estimated-cost-cents`, and `--approved-cost-cents`.
The cost values are an operator estimate and its approved ceiling in USD
cents. Centurion checks them before replay or guest contact and prints them
with the fixed number of session slots. The runtime enforces one-use task
slots and deadlines. Billing remains with the provider.

Use `--profile codex-exec` for the reviewed headless path. The default
is `codex-interactive`. Ordered Colours uses one prepared guest. Parallel Colours
uses the prepared red guest as the primary guest and requires the count and
green IDs in `--parallel-count-guest` and `--parallel-green-guest`.
The authored fixture uses `notes.txt` and `count.txt`, as specified by
Workbench. The built-in regression keeps its existing filenames and prompt
digests. Centurion repeats both replay cases with the selected profile
and exact frozen input used for dispatch. It records the replay verdicts
and budget in `preflight.json` and the reviewed package digest and monetary
approval in `launch-approval.json` before contacting the guests. It also
retains the exact reviewed `submission.json`.

A completed reviewed headless receipt carries the same turn identity and
interval fields as interactive Codex. The host validates structured stdout
and corroborates the thread, prompt digest, and timestamps against the
single exec rollout in guest-local temporary storage. The retained output
excludes raw stdout and rollout text.
[Reviewed headless decision](adr/0083-reviewed-headless-colours.md)

Use `--live-terminals` to open the private read-only workflow and terminal
feeds. After the run, `colours inspect EVIDENCE` reopens the retained
workflow history. A successful command returns the live run ID. Workbench's
final eval still checks the retained feature output and overlap.

## Process execution and the clock

**Built** in the general `centurion` command (2026-12-08). The contract is
[ADR-0087](adr/0087-check-activity-and-process-exec-contract.md) (accepted),
which completes [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md)
(accepted). A run of the delivery chain uses it to run its build and tests in
its worktree.

- **`process.exec`** runs one granted command, by default `once`. The grant
  limits name the `worktree` (an absolute directory, never a filesystem
  root), the `programs` (absolute paths to executables, at most 64), an `env`
  block (`allow`, `pass` and `secret` names), `max_deadline_ms` and
  `max_output_bytes`. Unknown keys are refused. The grants are checked when a
  root run starts, so a bad bundle fails its start with `grant_refused`, and
  again on every call.
- **What a call takes.** `argv`, an optional `cwd` relative to the worktree,
  an `env` of names the grant allows, `stdin` and a `deadline_ms` within the
  ceiling. `argv[0]` is an exact grant entry or a bare name matching exactly
  one entry's basename; `PATH` is never searched.
- **What it returns.** `exit_status`, `signal`, `timed_out`, and `stdout` and
  `stderr` as `{text, truncated, lossy, bytes}`. The text is bounded by
  `max_output_bytes` on the encoded text and is valid UTF-8. A nonzero exit is
  a value, not a failure. A failure is `{code, message, retryable}`, never
  retryable.
- **The environment is closed.** The child sees the names in `pass` that are
  set in Centurion's environment, and the names the input sets from `allow`,
  and nothing else. Names that match `ANTHROPIC_*`, `CLAUDE_*`, `OPENAI_*` or
  `CODEX_*` are refused in a grant. A `secret` is a `pass` name whose value is
  scrubbed from both streams, in the value and in the record, as
  `[redacted:NAME]`.
- **Vendor agents are refused.** A grant whose entry, or its `realpath`, has a
  path component `claude`, `codex`, `claude-code`, `@anthropic-ai` or
  `@openai`, or a basename starting `claude-` or `codex-`, is refused. Agents
  run through `session.run` or `agent.run`.
- **Containment.** The command runs in a new process group, with signals
  reset and every other descriptor closed. At the deadline, on cancellation,
  or when the leader exits with group members left, the group gets SIGTERM and
  then, after five seconds, SIGKILL. The pipes are drained for at most 100 ms
  once the group is gone.
- **`clock`** is by default `run_again`. Limits and input are `{}`. It returns
  `wall_ms` (UTC milliseconds) and `monotonic_ms`, which is comparable only
  within one process.
- **`centurion.check@1`** is a Lua activity over `process.exec`, in
  [`lua/check.lua`](../lua/check.lua). It takes the `process.exec` input plus
  an optional `name`, and returns `{name, passed, exit_status, signal,
  timed_out, stdout, stderr}`. `passed` is an exit status of 0 without a
  timeout. A failing command is a value; only a call that could not run raises.
  It requires a `process.exec` grant: without one the attempt fails with
  `capability_not_granted`.
- **`centurion.commit@1`** is a Lua activity over `process.exec`, in
  [`lua/commit.lua`](../lua/commit.lua)
  ([ADR-0091](adr/0091-the-delivery-chain.md) section 3, proposed). It takes
  `{message, step_key, branch?, base?}`, never argv, and returns `{step_key, commit,
  branch, created}`. It commits the whole worktree once per step key, as
  Centurion (`Centurion <centurion@centurion.invalid>`), without a sign-off, and
  adds the trailer `Centurion-Step: <step_key>`. Every git call runs with hooks,
  the file-system monitor, signing and the user's global excludes and attributes
  files off, as the gate's snapshot reads. The worktree keeps tracked symlinks as
  symlinks, so a commit does not turn one into a plain file. Before it commits it
  refuses, and unstages everything, when a tracked path changed type
  (`type_change`), when a changed path is longer than 100 bytes or needs quoting
  (`path_not_listable`) or when more than 64 paths changed (`too_many_paths`):
  64 paths of 100 bytes is what the conductor's gates name (the snapshot cuts a
  path only at 1,024 bytes; 100 is Centurion's own limit for the gate text), so
  every path a commit stages is named in a gate and in the pull request text.
  With `base` (the snapshot's `base_commit`, a 40-digit hash; the spec commit and
  the build's commits pass it) the paths are counted since that commit, so the
  build's commits together stay within the pr gate's list, and a commit after
  which a path an earlier commit since the base changed is no longer in the net
  diff (deleted, or back to its base content) is refused as `path_dropped`, so
  the net diff the gates list is every path the branch's commits touched;
  without `base` the paths count from HEAD and nothing is checked against
  earlier commits. The conductor also ends the run with `path_dropped` before the
  escalate and pr gates when uncommitted work undid a path the branch's commits
  changed, so those gates never omit a committed path; a snapshot that cannot be
  read once the chain has committed ends the run with `workspace_unavailable`, and
  the two path reads, the escalate and pr gates and their records are held back from `attempt_budget`. The activity cannot read the gate's
  snapshot, so the staged set is the snapshot's by the same git settings and
  these refusals, not by a list passed in; the user's other global git
  configuration still applies to the commit. A commit that already carries the
  step's trailer is returned as it was made; a clean tree gives
  `created = false` and the HEAD commit; a branch is created with `git switch
  -c` unless HEAD is already on it, and a branch that exists elsewhere fails
  `branch_exists`. It never fetches, pushes or names a remote. The commit call is
  a `once` call: an unclear outcome parks the activity (engine ADR-0031).
  A message carrying its own `Centurion-Step` line is refused. It needs a
  `process.exec` grant that lists `git` and the root-run worktree.
- **The workflow library** is `centurion.workflow`, in
  [`lua/workflow.lua`](../lua/workflow.lua) and embedded in the host. It offers
  `agent` (one `centurion.agent@1` call), `parallel` (thunks that each return
  one call, run as child runs of `centurion-agent-call@1` and joined in order),
  `compact`, `phase`, `log`, `finish` and `fail`, over `lua-5.5-v11`. An agent
  outcome that is not `completed` is a value (`agent` returns `nil` and the
  reply; `parallel` leaves a nil slot and lists a failure); a completed `agent`
  returns the answer and the reply, whose `cost_usd` is the recorded cost, and
  `parallel` returns `costs` (each call's `cost_usd`, `costs.total`) as a third value; an activity failure,
  a child that did not complete and a library refusal end the run through
  `workflow.fail` with the code and the log. The engine's tree-wide bounds
  apply (16 calls, 30 minutes), and parallel calls share one worktree. Its
  calls, keys, bounds and result shape are
  in [ADR-0088](adr/0088-the-workflow-library.md); the author's reference is
  the [Lua reference](../plugins/centurion/skills/author-workflow/references/lua.md#the-workflow-library).
- **The workflow translator** turns a Claude Code workflow script into a bundle that uses the library. It
  names each construct it cannot translate and writes no bundle then; see [ADR-0090](adr/0090-the-workflow-translator.md) and the
  [translation reference](../plugins/centurion/skills/author-workflow/references/translation.md).

Limits, recorded and not fixed:

- **Not a sandbox.** See the grants section. Network and file access are the
  host's.
- **A process can escape its group.** One that calls `setsid` or forks into a
  new group outlives the call, because macOS has no subreaper. The pipes are
  closed after 100 ms so it cannot hold the call open. Contained execution is
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md)'s.
- **The `cwd` check has a small race.** The worktree is resolved and the
  directory opened a moment later, so a symlink swapped in between could
  move the command's directory.
- **The string form of the worktree is static.** The root-run form follows the
  worktree made for each root run ([ADR-0091](adr/0091-the-delivery-chain.md)
  section 1).
- **No ceilings on CPU and memory** (ADR-0086, proposed on its own branch, is
  not implemented) and no replay substitute.

## The agent activity

Status: built, as [ADR-0085](adr/0085-the-agent-activity.md) decided; the
ADR holds the contract, the bounds and the reasons.

- **What it is.** `centurion.agent@1` is a Lua activity, registered by the
  `centurion` binary, over the `agent.run` v1 capability. One call runs one
  headless `claude -p` in the run tree's worktree and returns a bounded result
  value: the outcome, the answer or the structured answer, the cost and the
  recording. A non-`completed` outcome is a value; the workflow decides what
  it means. Its input, result and grant limits are closed schemas
  (`agent_contract`).
- **Grant.** A bundle declares `agent.run` with closed limits (repository,
  vendors, models, efforts, tools, a budget and a deadline ceiling). The
  runtime's grant policy checks them when a root run starts and refuses a
  grant outside the schema with `grant_refused`: a tool other than Read, Grep,
  Glob, Edit and Write, a relative repository, a repository that is not its own real path or not a
  non-bare git work tree, a budget over 20 USD, a deadline over 1,500,000 ms. It still refuses `session.run`.
- **Admission.** The capability admits a call only when both the definition
  that makes it and the definition that fixed the grants were installed from
  a bundle (origin `file`). A script run that holds the grant starts and then
  fails at the call with `agent_admission_refused`, before any launch.
  Origin is provenance, not review: installing a bundle is a local command.
- **Each call** must lie within the grant (model, effort, tools, budget,
  deadline), else `agent_input_refused`. A run without the grant fails with
  `capability_not_granted`. These failures are not retryable.
- **At most once.** The capability defaults to `once` and the activity's Lua
  passes `unclear = "fail"`: a retry returns the recorded call, and a call
  whose outcome is unclear fails with `effect_outcome_unknown` instead of
  launching again. Replay re-evaluates the workflow and launches nothing.
- **The worktree** is one per root run, shared by its child runs, under
  `CENTURION_WORKTREES` (else `$HOME/.local/state/centurion/worktrees`), and is
  never removed automatically. The agent activity guide's
  [procedure](guides/agent-activity.md) installs a bundle, runs it,
  reads the effect log, finds the worktree and removes it, and holds the
  documented live smoke command, which has not been run.
- **Tests.** The command-tree tests run it end to end with
  `src/host/testdata/fake-claude`: the schema answer reaching Lua, replay,
  the memoized retry, the unclear call, a script run refused, a child run in
  the root's worktree, a call outside its grant refused, refused grant limits,
  and the largest answer fitting the result reservation. The authoring
  plugin's [agent-answer example](../plugins/centurion/skills/author-workflow/examples/agent-answer/main.lua)
  is installed and run the same way.

### The workspace snapshot

Status: built as [ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md)
section 7 decided, and recorded in Centurion's store as
[ADR-0095](adr/0095-workspace-snapshots-in-the-store.md) decides (both
proposed). `centurion.agent@1` is unchanged.

- **What it is.** `centurion.workspace@1` is a Lua activity, registered by the
  `centurion` binary beside the agent activity, over the read-only
  `workspace.changes` v1 capability. A call reads the root run's existing
  worktree and returns a bounded snapshot of what differs from where the
  worktree began. It creates no worktree: before any agent call made one the
  result is `{"error":"no_worktree"}`.
- **Grant.** A bundle declares `workspace.changes` with exactly
  `{"repository": "/abs/repo"}`, checked as `agent.run` checks its repository
  (absolute, normalized, its own real path, a non-bare work tree) and refused at
  the start with `grant_refused` otherwise. Admission is the same provenance
  rule: only an installed bundle, else `workspace_admission_refused`. The input is
  one of two shapes, and anything else is `workspace_input_refused`: a snapshot,
  `{"label": text, "key": text}` (the label at most 128 bytes without control
  characters, the key 1 to 64 characters of letters, digits and `._-`), or a
  branch probe, `{"label": text, "branch": name}` (see the next bullet).
- **The branch probe.** A call with a `branch` (a plain name of at most 128
  bytes: a letter or digit first, then letters, digits and `._/-`, no `..`, `//`
  or `/.`, no end of `/`, `.` or `.lock`) reads no worktree. It asks the granted
  repository whether it has that local branch, with `git for-each-ref` under the
  snapshot's explicit environment and with hooks and the file-system monitor off,
  and returns `{"branch_exists": true}` or `{"branch_exists": false}`
  (`{"error":"git_failed"}` when git fails or the name is not plain). It answers
  before the first agent call made a worktree, which is what the delivery
  conductor needs ([ADR-0091](adr/0091-the-delivery-chain.md) section 5).
- **Result.** At most 65,536 bytes: `base_commit` (where the worktree began, the
  oldest entry of its HEAD reflog), `head`, `files` (at most 256 of `path`,
  `status` `A`, `M`, `D`, `T` or `?` for an untracked file that is not ignored,
  `added`, `removed`; a path over 1,024 bytes is cut and marked
  `path_truncated`), `diff` (at most 32 KiB, cut on a UTF-8 boundary, invalid
  bytes shown as U+FFFD) and `truncated`. The file list takes at most 32 KiB, so
  the diff keeps room. A worktree that is not a work tree of the granted
  repository, a failed git command, a cancellation and a passed deadline give
  `{"error":"git_failed"}`: the activity never fails for them.
- **The store is the record.** A successful snapshot is written to Centurion's
  store (`workspace_snapshots`, migration `0005`) by the capability itself, under
  the root run, the calling run and the call's `key`; no workflow can write the
  kind with `store.put`. The reply `no_worktree`, `git_failed` and a branch probe
  write nothing. The first write wins: a call under a key that holds a snapshot
  returns that snapshot and reads no git, even after the worktree is gone. A store
  that cannot be opened or written fails the call `store_unavailable`, and a store
  of another engine database `store_mismatch`. The effect log records a reference,
  `{record: "workspace_snapshot", key, sha256}`; the full snapshot is the
  activity's result (a by-product in the run's history), and readers read the
  store.
- **Reading it.** `centurion workspace history ROOT [--run R] [--json]` lists the
  snapshots under the root run `ROOT`, optionally those written by the run `R`.
  `--json` is `centurion.workspace.v1`: `{format, root_run_id, snapshots: [{writer_run_id, key,
  label, base_commit, head, files: [{path, status, added, removed, path_truncated?}], diff, truncated,
  sha256, recorded_at_ms}]}`, oldest first; the shape is a contract. It reads the
  store alone, in text or JSON, with no daemon needed. When an engine is reachable
  (a daemon serves the database, or the engine database file exists) it asks that
  engine whether the principal owns the run and answers `not found` when it does
  not; with no engine it reads the store, which is the single-user case (ADR-0095
  open point 2). Exit codes: 0 found; 1 none recorded, no store configured or the
  run is not the principal's; 2 for a store written by a newer Centurion or a bad
  option. Explorer reads this command, never `run.effects`.
- **How it reads.** The diff is built in a private temporary index and object
  directory, with the repository's objects as an alternate, so the worktree's
  index, its mtime and the repository's objects are not written. Git runs with an
  explicit environment, `--no-optional-locks`, `GIT_CONFIG_GLOBAL=/dev/null`,
  `GIT_CONFIG_NOSYSTEM=1`, an empty `HOME`, and hooks, fsmonitor,
  external diff, textconv and attribute and ignore files off. A repository-local
  filter driver that the worktree's `.gitattributes` selects is not covered
  (ADR-0089 states the residual risk). The snapshot holds file contents, so a
  secret an agent wrote reaches Centurion's store and, as the activity's result,
  the run's history.
- **In a workflow.** `wf.changes(label)` (the [workflow library](adr/0088-the-workflow-library.md))
  passes its activity key (`phase-N.changes-M`) as the snapshot's key and returns
  the snapshot or `nil, {error = ...}`. It describes the whole shared worktree, so
  parallel children's writes are mixed.
- **Tests.** `src/host/workspace_changes.t.cpp` reads real temporary repositories
  (tracked, deleted, new, ignored, staged and binary files, a commit in the
  worktree, a filter that must not run, a hook that must not run, a symlink that
  is not followed, the caps and every `git_failed` cause). The command-tree tests
  run `wf.changes` against the fake claude's `edit-files` mode, check that the store
  holds the row and the effect log only a reference, that `workspace history`
  returns it (and not to another principal), that replay leaves the record as it
  was, that a second call under one key returns the first snapshot, and a missing
  grant, a script run and refused limits. `src/host/workspace_capability.t.cpp`
  tests the capability directly (what is recorded, first write wins, what writes
  nothing, the store failures), `src/store/store.t.cpp` the table and
  `src/cmds/centurion/workspace.t.cpp` the command.

### Centurion's store

Status: built as [ADR-0093](adr/0093-centurions-store-and-the-plan-table.md)
decided (proposed). The engine's history carries identifiers and opaque
payloads; what Centurion records about a delivery run is a row in a SQLite file
of Centurion's own ([ADR-0084](adr/0084-centurion-keeps-its-own-store.md)), and a
reader reads that file. The file, its location, its migrations and the plan
tables are in [architecture](architecture.md#centurions-store).

- **What it is.** `centurion.store@1` is a Lua activity, registered by the
  `centurion` binary, over the `store.put` v1 capability. A call writes one
  record under the call's root run and returns after the write is committed. It
  is idempotent and the capability defaults to `run_again`.
- **Input** `{"record": "plan", "key": "1", "value": {...}}`, closed keys. The
  engine sees a record kind, a key and an opaque value. `record` is a closed
  list: `plan`, `gate`, `gate_settlement`, `delivery_request`, `pull_request`, `review` and
  `decision`; each later kind needs its own ADR and table. `gate_answer`, `steering_note` and `workspace_snapshot` are known
  kinds that a workflow never writes (the CLI and the workspace capability do), so
  a call naming one fails `record_not_writable`, and no `store.put` grant can name
  one. For `gate` the key is the gate key (`phase-N.gate-M`, numbers of up to 6
  digits) and the value is `{name, summary, answers: [...]}` (the name 1 to 64 of
  `a-z0-9._-`; a summary of 1 to 16 KiB; 1 to 8 decisions, each 1 to 32 of
  `a-z0-9_-`); for `gate_settlement` the key is the same gate key and the value
  `{decision}` or `{decision, answer_id}`, written for a gate that is recorded. For
  `plan` the key is the revision (digits, no leading zero) and the value is
  `{summary, steps: [{id, title, commit, instructions, paths, checks: [{name,
  argv}]}]}` with the bounds of the delivery plan (1 to 12 steps; the store holds
  at most 49,152 bytes of it). The call's value is limited to 256 KiB before it is
  parsed. Unknown keys, wrong types, bounds and repeated step ids are
  `invalid_input`. The three delivery kinds ([ADR-0096](adr/0096-delivery-records-in-the-store.md))
  take closed values. `pull_request`, key `pr`: `{verdict (done | escalated),
  reason, title, body, branch, head?}`. `review`, key the round (1 to 99):
  `{actor, summary, lenses, truncated, files_changed?, findings: [{severity,
  scope, title, detail, path?, line?, lens?}]}` with at most 64 findings.
  `decision`, key the round: `{action, reason, blocking, acceptance: [{name,
  passed}], steps: [{id, passed, commit?, failure?}], rework?: {summary,
  findings}}`. The row is the record of each; the bounds are in
  `centurion.store`.
- **Identity.** The run id is the call's root run and the writer is the calling
  run. Neither is read from the input.
- **Result** `{record, run_id, key, sha256, created}`. The same record again
  returns `created: false` and changes no row. Other content under the same key
  is `record_conflict`, which is not retryable. The effect log keeps the same
  object as the call's record.
- **Grant.** A bundle declares `store.put` with exactly
  `{"records": ["plan", ...]}`: a non-empty list of the kinds a workflow writes,
  none twice, refused at the
  start with `grant_refused` otherwise. Admission is the same provenance rule as
  `agent.run`: only an installed bundle, else `store_admission_refused`. A call
  for a kind outside the grant is `record_not_granted`. A run without the grant
  fails with `capability_not_granted`.
- **Unavailable.** `store_unavailable` is a store that is not configured
  (`:memory:`), cannot be created or opened, or a write that failed; a store
  written by a newer Centurion fails it without a retry. A retry after a failure
  that came after the commit finds the record and succeeds with `created: false`.
  A completed run that is replayed or resumed does not call the capability again.
- **Tests.** `src/host/store_capability.t.cpp`: a write read back through the
  store module, a retry past the commit (two attempts, one row set), the engine's replay
  of a completed run, and a run resumed after a restart with its write before the
  suspension (the write counter stays, one row set), a repeat, a conflict, revisions, the
  location from the options and `CENTURION_STORE`, `:memory:`, every refusal of
  origin, grant and input, and a run without the grant. The command-tree tests
  check that the database `main` resolves is the one `bind` gives a handler.
- **Store discipline** ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)
  section 0, proposed). The host's calls migrate the store and record the
  engine database's identity in it; a call against a store of another engine
  database fails `store_mismatch`, which is not retryable. `centurion serve`
  brings the store to this version when it starts. A command that writes the
  store (`open_store_writer`) migrates it only when no daemon serves the
  database, and under a daemon exits 2 with "restart centurion serve" when the
  store is not at this version. Tests: `src/store/store.t.cpp` and
  `src/cmds/centurion/store_access.t.cpp`.

### Reading the store from a workflow

`centurion.store-read@1` is a Lua activity over the read-only `store.read` v1
capability ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)
section 2, proposed). It reads rows the CLI wrote, which a workflow cannot write
(`gate_answer`, `steering_note`), and it writes nothing.

- **Input** `{"record": "gate_answer", "keys": [...]}`, closed keys, 1 to 32
  distinct keys of 1 to 192 bytes. `record` is `gate_answer` or `steering_note`; any
  other name is `invalid_input`. A gate answer's key is the gate key, a slash and
  the answer id (`phase-1.gate-1/<answer id>`); a note's key is its note id.
- **Result** `{record, run_id, items: [{key, sha256, value}], missing: [...]}`,
  the items in the order of the keys. A gate answer's value is `{gate_key,
  interaction_id, decision, reason, by, answered_at_ms}` and a note's `{note, by,
  sent_at_ms}`. The result lands in the run's history as a by-product; the store is
  the record.
- **Scope.** The caller's root run. A gate answer is found only under a gate the
  calling run itself opened, and a steering note only when its target is the
  calling run. A row outside the scope is in `missing`, as is one that does not
  exist, so a run cannot probe another. A store that does not exist, or that an
  older Centurion left without the table, has nothing recorded: every key is
  missing, and nothing is created or migrated.
- **Grant.** `{"capability": "store.read", "limits": {"records": [...]}}`, the same
  closed shape as `store.put`, naming `gate_answer` and `steering_note` only. A
  call for a kind outside it is `record_not_granted`; code that is not an
  installed bundle's, `store_admission_refused`. The default is `run_again`: a read
  repeats safely, and a replayed or resumed run does not read again.
- **Failures.** `store_mismatch` for a store of another engine database (a workflow
  acts on what it reads, so unlike a command it does not read it with a warning);
  `store_unavailable` for no store configured, one a newer Centurion wrote (not
  retried), or a read that failed.
- **Tests.** `src/host/store_read_capability.t.cpp`: both kinds read back, the order
  of the keys, every scope (another root, another run of the tree, another
  target), a store that is absent or older (left as it is), a store of another
  engine database, version skew, every refusal of origin, grant and input, 32
  keys, a run that reads what the CLI wrote under its own identifier with a replay
  and a restart that do not read again, and a run without the grant.

**The spec record** (migration 0008, [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md),
proposed). The migration also adds `max_revisions` (0 to 8, not null, default 3) to
`delivery_requests`, the spec gate's limit as the request recorded it. The store module holds the record of spec versions, comment batches,
comments and answers in four tables, `spec_versions`, `spec_batches`,
`spec_comments` and `spec_answers`, keyed by the root run id and the conductor
run id (the run that asks the spec gate and writes the versions; several
conductors under one root do not collide). They name engine objects by id only and
hold no foreign key or join into the engine's file; the foreign keys inside
Centurion's own file are comments to their batch (cascading), answers to a comment
and to a version, and a batch to its gate, a row of the `gates` table of migration
0003 named by the two columns `gate_run_id` and `gate_key`. The batch carries no
engine interaction id: a store refuses a batch whose gate row is not recorded
(`invalid_input`), and a gate that another run than the batch's conductor opened.
A development store written before the batch named its gate this way must be
deleted, because the migration was edited in place before any release.

- **Writes** are idempotent upserts committed before the caller reports success.
  A **batch** is stored as its canonical form (compact JSON, keys sorted, at most
  61,440 bytes) and its comments as rows; the store recomputes the identifier,
  the SHA-256 of the canonical form without `batch_id`, and refuses a batch whose
  `batch_id` differs (`invalid_input`). Its canonical form names the gate as
  `gate_key` and `gate_run_id`, the key of the gate's row in the store
  (`phase-N.gate-M`) and the conductor that opened it. A **version** is a path, a blob id, the
  size, the line count and the text (at most 64 KiB, UTF-8, no NUL); with
  `answered` it also writes its answers in the same transaction: the batch must be
  stored for the same conductor, and the answers must be exactly one for each of
  its comments, with a verdict `applied`, `declined` or `answered` and a text of
  1 to 1,024 bytes (otherwise `invalid_input` and nothing is written).
- **Content** is defined per table and excludes timestamps: a batch's is its
  canonical form, a version's is path, blob, bytes, lines, text, the batch it
  answers and its answers. The same content under the same key is a no-op
  (`created` false); other content is `record_conflict`, which is not retryable.
  A batch that another revision has answered is `record_conflict` too, and a batch
  written for a conductor other than the one that opened its gate is `invalid_input`. A root run holds at most 64 batches,
  orphans from failed sends included (`too_many_batches`).
- **Reads** never migrate (see [Plan show](#plan-show)). `get_spec_version` takes
  the latest revision of a conductor or a named one; with no conductor named it
  takes the only conductor that recorded a version, and with several it fails
  `ambiguous_conductor` and lists them. `get_spec_batch` reads one batch of a
  conductor, rebuilt from its rows and checked against its canonical form and its
  identifier (a mismatch is `storage`, never a batch). `spec_history` returns every
  version, batch, comment and answer of a root run, grouped by conductor. A store
  that has no spec tables yet reads as empty.
- **Tests.** `src/store/store.t.cpp`: a batch round trip and its canonical form,
  the identifier rule, a repeat as a no-op, a batch for another conductor or a missing gate row
  refused, a conflict (other content), every bound of a batch and of a version, the 64-batch cap, answers
  (one for each comment, a foreign or missing batch, a repeat, a second revision
  answering the same batch), two conductors under one root, the history, the
  foreign keys and checks, an upgrade from a store that holds only migration 0001
  and a plan, down then up, a reader of a store that is behind, one that is ahead
  and one with no version table (no byte of the file changes), and a grep of
  `src/store` and `migrations` for `ATTACH`, the engine's migrator and the
  engine's table names. The capability, the loop and the CLI use these
  functions (ADR-0092 steps r2 to r4, built; [Spec versions and
  comments](#spec-versions-and-comments) below describes them). Only Explorer's
  reading through `annotate history --json` (ADR-0092 section 9) remains.

### Plan show

`centurion plan show RUN [--revision N] [--json]`
([ADR-0093](adr/0093-centurions-store-and-the-plan-table.md) section 7,
proposed) prints a plan revision that `centurion.store@1` recorded. `RUN` is the
root run's identifier, the one the store keys its rows by.

- **It reads the store and nothing else.** It opens the file that
  `$CENTURION_STORE`, else the file beside the database that `--database` or
  `$CENTURION_DATABASE` names (see [the centurion command](#the-centurion-command)), through the store's reader. It never opens the engine's
  database and never contacts a daemon, so it answers the same with
  `centurion serve` running or stopped, and it creates and changes no file. Without
  `--revision` it shows the latest revision; `N` is a whole number from 1.
- **Text.** The revision, the run, the time and the writing run, the digest, the
  summary, then each step in position order: id, title, commit message, paths,
  checks and instructions. Text from the store goes through the same escaping as
  the gate commands, so a control character never reaches the terminal.
- **`--json` is a contract.** One object, `{"format": "centurion.plan.v1",
  "run_id", "revision", "writer_run_id", "summary", "sha256", "recorded_at_ms",
  "steps": [{"id", "title", "commit", "paths": [...], "checks": [{"name",
  "argv": [...]}], "instructions"}]}`, with the steps in position order and
  `recorded_at_ms` in milliseconds since the epoch. A change to a key or a
  meaning is a new `format` value and an ADR; a reader checks `format`.
- **Exit codes.** 0 shown. 1 with `no plan recorded for RUN` (and `at revision N`
  when one was named) when the file or the row is absent; 1 with `no store
  configured` for an in-memory database with no `CENTURION_STORE`; 1 when the
  file cannot be opened or read. 2 for a bad `--revision` and for a store
  written by a newer Centurion (`store written by a newer centurion`).
- **Version skew.** The reader reads `_centurion_migrations` and migrates
  nothing ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)
  section 0, proposed). A store with a version this binary does not know is
  refused (exit 2), so an older binary does not read a newer store; a store older
  than this binary is read as it is. A store that belongs to another engine
  database is read with a `warning:` line on stderr. A store that is
  behind (no `plans` table yet) reads as having no plan, and nothing is written
  to the file.
- **Tests.** `src/cmds/centurion/plan.t.cpp`: the text and the latest and a named
  revision, the JSON shape, a missing file, an unknown run and revision, an
  existing file that was never migrated (read as empty, unchanged), `CENTURION_STORE`, `:memory:`, a bad
  `--revision`, control characters, a read while another connection holds a write
  transaction, and version skew.
### Spec versions and comments

Status: built as [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md)
(proposed). **The record is Centurion's store** (ADR-0092 as amended): its tables
and functions are in [Centurion's store](#centurions-store), and since step r3 the
capability writes each version to it and reads a batch from it, `annotate send`
writes the batch to it, and the conductor's loop reads both. The engine's history
holds only what a call returns, as a by-product that nothing reads. Since step r4
every reader reads the store, never the effect log: `annotate show`, `add`, `list`
and `history`, which opens it without migrating and so needs no daemon; Explorer's
read through `history --json` is built (step r5). The conductor's loop is in
[The delivery chain](#the-delivery-chain); Explorer's workspace view shows the versions, comments and answers read-only (its EX20 row; creating comments in the browser is its next step); the CLI is [`centurion annotate`](#human-gates).

- **What it is.** `centurion.store-document@1` is a Lua activity, registered by the
  `centurion` binary beside the workspace activity, over the `store.document`
  v1 capability (`run_again` on replay, implementation
  `store.document/git@1`, safe because a repeated write of the same content is a
  no-op). A `version` call reads one file of the root run's existing worktree and
  **writes it to Centurion's store** as a spec version, under the root run's id and
  the calling run's id as the conductor, and completes after the commit. A `batch`
  call reads a stored comment batch. The store's file comes from the host's
  runtime options, as for `store.put`, never from the input or the grant. It
  creates no worktree and writes nothing in the worktree, its index or the
  repository. What the engine keeps of a call is its input and its result, a
  by-product: a reader reads the store.
- **Grant.** `{"repository": "/abs/repo"}`, checked as `workspace.changes`
  checks its own, and the worktree is the root run's (`worktree_resolver`).
  Admission is the same provenance rule (`spec_admission_refused`); an input
  outside the contract is `spec_input_refused`.
- **The version call.** Input `{"op":"version","path":P,"revision":N,
  "answered"?:{"batch_id":ID,"answers":[{"id","verdict","text"}]}}`. The path is
  relative, at most 256 bytes, with no empty, `.`, `..` or `.git` segment (in any
  case), no backslash and no control byte; the revision is 1 to 1,000 (counted by
  `wf.spec_version`); `answered` has a 64-digit batch id and 1 to 64 answers with
  unique ids, a verdict `applied`, `declined` or `answered` and a text of 1 to
  1,024 bytes. The read is **no-follow**: each component is opened with
  `O_NOFOLLOW` below the worktree, a link at any component is refused, a file
  that is not regular is refused (a FIFO does not block), and a file over 64 KiB
  is not read.
- **Result.** `{run_id, revision, path, blob, bytes, lines, text, created}` at most
  65,536 bytes encoded; `run_id` is the root run's id and `created` is false for a
  version that was already stored. `answered` is validated against the stored batch
  and not echoed. The encoded result must fit before anything is written. `blob` is the git blob id of the bytes in the repository's
  object format (40 hex digits for SHA-1, 64 for SHA-256), hashed with
  `git hash-object --no-filters`, so no filter or end-of-line setting changes it
  and it equals the id the spec commit holds. `lines` counts line feeds, plus one
  for a last line without one. The text is UTF-8 without NUL. Errors are results,
  as for `workspace.changes`: `no_worktree`, `git_failed`, `spec_unreadable`
  (missing, not a regular file, a link, not UTF-8) and `spec_too_large` (over 64
  KiB raw or once escaped); `store_unavailable` (no store is configured, or it
  cannot be opened or written) and `record_conflict` (the revision holds other
  content, as when the spec file changed between a committed write and its retry).
  An `answered` that names a batch the store does not hold for this conductor, or
  does not answer each of its comments exactly once, is `spec_input_refused` and
  nothing is written.
- **The batch call.** `{"op":"batch","batch_id":ID}` returns the stored canonical
  batch of the caller's own root and conductor (a batch of another conductor or
  root is not found, and neither is one whose gate another run opened), or
  `{error:"batch_missing"}`; it needs no worktree and reads nothing else. A store
  file that does not exist yet is `batch_missing` too, and no file is created; one
  that is not configured, or that cannot be opened for reading (a newer one, a
  storage error), is `store_unavailable`, which ends the run. There is no digest call: the store recomputes a batch's id
  when it is written and checks it when it is read.
- **In a workflow.** `wf.spec_version(path, answered)` returns the version or
  `nil, {error}` (key `phase-N.document-M`); `wf.gate(name, summary, {revise = true})`
  records the gate with `revise` among its answers (no line is added to the
  summary) and reads `{"decision":"revise","batch":ID}` as a third answer; the
  answer it returns carries `key`, the gate's key in the store; `wf.spec_batch(batch_id)`
  reads the stored batch the answer names with one activity call (key
  `phase-N.document-M`) and returns it, or `nil, {error}` with `batch_missing` or
  `store_unavailable`. There is no comment signal and no drain: a batch is a record,
  so a second read finds it again. No code reads a summary or a prompt as protocol:
  words in a summary that tell a person to answer `revise` change nothing, and
  `delivery.clean_text` only cuts a text and removes control characters.
  `delivery.validate_batch(batch, version, gate_key)` validates a batch's shape
  (`invalid_batch`) and its currency (`stale_version`: another blob, path or gate
  key, a range past the version, a quote that is not the lines' text); the batch's
  `gate_run_id` is the calling conductor's by the scope of the read.
- **Tests.** `src/host/spec_annotations.t.cpp` reads real temporary repositories
  (the blob against `git hash-object`, SHA-256 repositories, filters and
  autocrlf, links, FIFOs, `..`, oversize raw and escaped, non-UTF-8, every
  `git_failed` cause). `src/host/spec_capability.t.cpp` calls the capability over a
  store file: a version written and read back, the same version again as a no-op, a
  changed file under the same revision as `record_conflict`, a retry after a write
  that failed past the commit, answers written with their version, answers refused
  (no such batch, another conductor's, not one for each comment), a `batch` call
  scoped to its root and conductor, no store and an unreachable one, two conductors,
  a result too large to return, and every refusal of origin, grant and input. The
  command-tree tests run the library against the fake claude: the recorded
  versions and their replay, the revise answer with and without the option, a summary
  that asks for `revise` in words, and a stored batch that is valid, for another gate or version,
  for another conductor or root, missing or tampered with.

### Pull request and review show

`centurion pr show RUN [--writer W] [--json]`, `centurion review show RUN [--writer W] [--round N] [--json]` and
`centurion request show RUN [--writer W] [--json]`
([ADR-0096](adr/0096-delivery-records-in-the-store.md) sections 3 and 4, proposed) print what a delivery run recorded. `RUN` is the root run's
identifier. Like `plan show` they read the store and nothing else: no daemon, no engine database, the same answer with
`centurion serve` running or stopped, no file created or changed, text escaped as the gate commands do, and a store written by a newer
Centurion refused (exit 2) while an older one is read as it is. A root can have more than one conductor run under it; when it does and
`--writer` names none, the commands list the writers on stderr and exit 2.

- **`pr show --json`** is `centurion.pull_request.v1`: `{"format", "run_id", "writer_run_id", "verdict", "reason", "title", "body",
  "branch", "head" (null when no worktree was read), "sha256", "recorded_at_ms"}`.
- **`request show --json`** is `centurion.delivery_request.v1`: `{"format", "run_id", "writer_run_id", "prompt", "spec_path", "branch",
  "shape_name", "max_rounds", "fix_rounds", "max_revisions", "attempt_budget", "budget_micro_usd", "max_call_micro_usd", "lenses", "block_on_major", "sha256",
  "recorded_at_ms"}`: the task, the specification path, the branch and the limits the run was started with, recorded by the conductor as
  its first call. `max_revisions` is the most spec revisions the spec gate allows (0 to 8,
  [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 7); the text form prints it as `spec revisions N` beside the
  rounds. It shows a run that ended before it had any other record.
- **`review show --json`** is `centurion.review.v1`: `{"format", "root_run_id", "writer_run_id", "rounds": [{"round", "review": null | {"actor",
  "summary", "lenses", "truncated", "files_changed" (or null), "findings": [{"severity", "scope", "title", "detail", "path", "line", "lens"}],
  "sha256", "recorded_at_ms"}, "decision": null | {"action", "reason", "blocking", "acceptance": [{"name", "passed"}], "steps": [{"id",
  "passed", "commit", "failure"}], "rework": null | {"summary", "findings": [...]}, "sha256", "recorded_at_ms"}}]}`, rounds in order, a
  round that has only one of the two with the other `null`. `--round N` (1 to 99) keeps one round.
- **Exit codes.** 0 shown. 1 when nothing is recorded (`no pull request recorded for RUN`, `no review or decision recorded for RUN`, with
  `at round N` when one was named), or no store is configured. 2 for a bad `--round`, an empty `--writer`, several writers and a store
  written by a newer Centurion.
- **Tests.** `src/cmds/centurion/delivery_show.t.cpp`: both texts, both JSON shapes, what is missing, several writers, an older and a
  newer store. `delivery.t.cpp` checks the rows of a whole fake-claude run, an escalation before the decide stage, a conflict and the
  bounds.

## Lua activities and retries

The engine surface is engine ADR-0031
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md)).
Centurion's retry rules are [ADR-0064](adr/0064-capability-call-retries-and-memoization.md).

- **Lua activities exist.** As in Temporal, an activity is where
  non-deterministic work happens. Workflow Lua stays deterministic and is
  replayed; activity Lua runs once per attempt and is not replayed, so it may
  do I/O through capabilities.
- **An activity is not only a model call.** It may run functions, prepare
  context and then make the model call, in one activity. It may call other Lua
  scripts. A new provider adapter, tool or preparation step is a Lua file,
  with no rebuild.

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
  check, the activity parks or fails. The run sets which is the default, and
  a call can override it. The overall default is park, with a timeout that
  turns into a fail. A run with nobody watching, such as CI, sets fail.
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
- **A run that doesn't store payloads still memoizes.** Results stay in memory
  while the run is alive, so an ordinary retry memoizes and nothing sensitive
  is written to disk. After a crash the memory is gone, but the effect log
  still knows which calls finished: a finished call that defaults to run
  again runs again, and a finished once call with no stored result parks or
  fails, as above. It is never run a second time blindly.
- **Which failures to retry is the author's choice.** The platform gives an
  activity a way to fail as not retryable, and sets no rule beyond that.
- **A retry does not pay twice.** A model call with the same input as a
  recorded call returns the recorded result, under the memoize rule.

Safety of an agent-written Lua activity:

- Grants limit what it can reach.
- Timeouts and memory limits on the activity stop runaway code.
- A new activity is dry-run against fake capabilities before it runs for real.
- No human approval is required for a new activity.

## The effect log

The engine side is engine ADR-0032
([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md)).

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
- The engine records an activity's result, not what happened inside it. The
  effect log is what keeps context assembled inside an activity in the
  record.
- *Proposed, not settled:* large payloads, such as a file read or a model
  response, are stored by hash in the attachment store, and the entry keeps
  only the hash.

## Secrets and retention

[ADR-0065](adr/0065-secrets-stay-out-of-lua-and-off-disk.md).

- **Credentials never enter Lua.** The capability injects them.
- **Redaction happens at the capability boundary,** before anything is
  written, so a secret never lands on disk.
- **Retention is a per-run setting.** The default keeps everything locally.
- Who may read a run is not designed ([Open questions and gaps](#open-questions-and-gaps)).

## Model-call activity

**Planned.** A model call has the shape of a direct API call, and it is one
capability call, recorded on its own in the effect log. The activity around it
may prepare the context first, and may make more than one call. The loop that
decides what to call next lives in the workflow. The format and the activities
are proposed in
[ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md),
which is the specialized definition of the content-block format.

- **Input:** model; system prompt; messages in Centurion's content-block
  format; tool definitions; sampling settings (best effort, because headless
  Claude Code has no temperature control). Which backend is the activity
  called: `claude_call` or `codex_call`.
- **Output:** content blocks (text and tool calls); stop reason; token usage,
  latency and cost; the raw provider response, kept opaque.
- **In the headless backends** the call is one run of the CLI through the
  process-execution capability. The activity's Lua builds the arguments,
  parses the output and extracts usage and cost. Latency comes from the call's
  own record.
- **While running:** progress events for the live view.

Centurion's message format is its own thin format, modelled on content blocks,
with one adapter per provider and an opaque extras field. Traces are stored in
it and stay comparable as models change: a vendor's format revision must not
break old runs. Each provider adapter translates to and from it.
Provider-specific fields, such as thinking blocks and cache hints, travel in
the extras field.

A whole prompt reaches a vendor's agent only through an activity over the
impulsor-backed session capability, run as headless Claude Code or Codex or
as a full session inside impulsor (planned;
[ADR-0072](adr/0072-whole-prompts-only-through-the-impulsor-capability.md),
which supersedes ADR-0062). No other activity hands a whole task to a
vendor's agent.

## Backends

**Planned.** Each backend is an activity behind the same model-call shape.

| Backend | Purpose | Notes |
|---|---|---|
| Headless Claude Code (`claude -p`) | Live backend | Own system prompt; tools and MCP servers off; one turn; JSON output; run from an empty directory. |
| Headless Codex | Live backend | The same stripped-down treatment. Flags checked on 2026-12-06 ([ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md), proposed). |
| Replay | Development and tests | Returns recorded results at no cost, from files committed beside the eval ([Evals](#evals)). |
| Local model | Plumbing tests | Any OpenAI-compatible local server. |
| Anthropic API | The target | The activity is designed to this shape. |
| OpenAI, OpenRouter | Other providers | Adapters behind the same interface. |

The headless backends each run a stripped-down CLI as a single model call,
through the session capability ([ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md)),
never through `process.exec`. Known limits of
the stripped-down `claude -p` backend:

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

The `claude -p` backend is good for checking that a loop shape works and weak
for showing one variant is reliably better, because it has no temperature
control and runs under plan limits.

## Tool calls

**Planned.**

- Each tool is an engine activity, so the engine's history is the tool
  ledger. A tool may be a Lua activity over capabilities: the read-file tool
  over the file-read capability.
- The first tool is `workspace.read_file.v1`, from the daemon era
  ([ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md)).
- Write and exec tools run inside a sandbox
  ([ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md),
  accepted, no code).
- The loop that calls tools is Lua, in the workflow.
- An effect whose completion cannot be proven fails closed.

What exists from the daemon era, and what carries over, is in
[architecture.md](architecture.md#tool-calls-from-the-daemon-era).

## Evals

**Planned;** proposed in [ADR-0061](adr/0061-lua-evals-beside-the-code.md).

- **Pin everything but the model:** versioned loops, a fixed case set, and
  scorers independent of the backend that produced the trace.
- **Evals beside the code:** `<name>_eval.lua` next to the Lua file it
  evaluates, like Go's `_test.go`: `claude_call.lua` and
  `claude_call_eval.lua`, and a loop's eval beside the loop. An eval file is
  declarative: it returns its target, cases and scorers. `centurion eval`
  runs them.
- **When evals run:** by default against recorded responses, which is free and
  fast; live only on request, through a flag or when a new model comes out.
- **Recorded responses are files committed beside the eval.** A live run
  (`--live`) refreshes them by exporting from the effect log. An eval never
  reads an earlier run in the database, so CI needs no database.
- **Measure every call:** cost, tokens and latency on each trace.
- **Keep blocks modular:** the same loop runs against another model or backend
  by changing one input.
- **Reuse recorded results** *(proposed)*: caching model results by input hash,
  so a variants-by-cases matrix pays only for unseen calls.
- **Fork and compare** *(proposed; needs an engine ADR, because replay fails
  closed on divergence)*: start a run from another run's history up to step N,
  with one block changed.

Where eval files and their data live is in
[architecture.md](architecture.md#where-files-live).

## Live view

The local terminal viewer (`centurion run watch RUN_ID`) and Explorer read
the same daemon under the configured principal. Both show numbered run events,
pending interactions, worker waits and the final outcome. The terminal command
exits with zero on completion and three on failure, cancellation or
nondeterminism. Ctrl-C detaches the viewer. A lost daemon connection ends the
command with a diagnostic. Run it again to replay the history.

- The viewer is a read-only subscriber to the run's event stream.
- Long activities such as model calls emit progress while they run; otherwise
  the view updates only when a call finishes. The engine has no push path for
  this yet ([architecture](architecture.md#engine-constraints)).
- The run-event stream is its own surface, built once. The TUI and a web run
  page are its clients. The web page serves CI: a pull-request check links
  straight to the run
  ([ADR-0070](adr/0070-one-run-event-stream-with-two-clients.md)).
- A comparison view over finished runs reads the same history.

[Centurion Explorer](https://github.com/locusipse/products/blob/main/centurion-explorer/specs/spec.md) owns the web client. Centurion owns the TUI and publishes the shared run-event stream.

## Human gates

The local TUI displays pending approvals. The engine primitives exist
([architecture](architecture.md#engine-constraints)); this is how a gate
appears to a person.

- A pending-approval item in the TUI. `run watch` shows a gate as
  `Awaiting gate <name> (<interaction id>)` with its summary.
- CLI commands to list, approve and reject gates, and to steer a run (the
  table below).
- A skill that lets a sub-agent watch a run from a Claude Code session and
  surface gates, failures and budget warnings to the person. It is planned.
- The watching skill relays and never approves or steers. Approval comes from
  a person, and the record says who gave it.
- No notifications yet.

**Built in the library.** `wf.gate(name, summary)` is recorded in
[Centurion's store](#centurions-store) and then asked as one engine `question`
interaction under the key `phase-N.gate-M`, whose prompt is only the reference
`centurion gate phase-N.gate-M` ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md),
proposed). It makes up to four store calls and returns `approved, answer`:
- it writes the gate (name, summary, the decisions it accepts) through
  `store.put` before it asks;
- it reads the decision from the engine's answer, which carries only
  `{decision, interaction_id, answer_id}` and fails closed: `approve` or a JSON
  object that names `approve` approves, and every other text is a reject;
- when the answer names an `answer_id`, it reads that answer attempt through
  `store.read` and takes the reason and the approver (`by_claimed`) from it, only
  if the attempt names the same decision and interaction;
- it writes the outcome (the decision and the attempt it used) through
  `store.put`, so the store records the gate's outcome even for a raw engine
  answer, which has no reason.

A bundle that gates needs `store.put` for `gate` and `gate_settlement`, `store.read` for
`gate_answer`, and installation from a file; a store that cannot be used ends the run
`store_unavailable`, `record_conflict` or `store_mismatch`. There is no expiry, because the engine ends an expired
interaction with a bare `interaction_expired`. The run deadline is absolute and
checked when an activity is claimed, so a gate-bearing run needs a
`run_deadline_ms` that covers the human wait; the host's budget profile does
not yet. A gate is sequential only, allowed in child runs, and refused inside a
`parallel` thunk. `wf.steering()` reads `centurion.steer` signals without
waiting, and the conductor drains it. A signal carries only the id of a note that
`centurion steer` recorded in Centurion's store, and the drain reads the notes of the
ids it received with one `store.read` call (up to two attempts, and a bundle that
drains needs `store.read` for `steering_note`); a signal with no id, a repeated id and an
id with no note for this run are logged and skipped. `wf.changes(label)` gives the person who answers a recorded snapshot of what changed ([workspace snapshot](#the-workspace-snapshot)); call it before each gate. See
[ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md) (proposed).

**Built in the CLI.** Global options such as `--json`, `--principal` and
`--database` come before the command words.

| Command | What it does |
|---|---|
| `gate list RUN` | The gates of the run's tree (the run and every descendant) from Centurion's store: name, summary, status (`pending` with its interaction id, `settled` with the decision and who gave it, or `closed`: neither pending nor settled, such as a gate answered whose run has not resumed, or whose run ended), plus the other pending interactions, marked `not a gate`. `--json` is `centurion.gates.v1`: `{format, root_run_id, gates: [{run_id, key, name, summary, answers, opened_at_ms, status, interaction_id?, settlement?: {decision, reason?, by?, settled_at_ms}}], other_interactions: [{id, run_id, type}]}`. It never parses an interaction's prompt. Exit 0 when the run exists, also when no gate is recorded or the store file does not exist yet (no gate line; JSON `"gates": []`); exit 1 with no store configured or the run not found; 2 for a store written by a newer Centurion (a store of another engine database warns). `gate list ROOT --recorded` reads the store alone ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)): it opens no engine database, daemon client or runtime and parses no prompt. `ROOT` is a root run id used as it is, as the key the gates are recorded under, so a child run id or an unknown run lists nothing and nothing resolves it or walks ownership. Its `status` is `open` (no settlement recorded; whether the engine still holds the question is not asked) or `settled`, with no `interaction_id` and an empty `other_interactions`; once every gate is settled its `--json` is byte for byte the full listing's. Exit 0 with an empty list when the store file is absent or older than the gate tables, 1 with no store configured, 2 for an empty `ROOT` or a store written by a newer Centurion (a store of another engine database warns). |
| `gate approve TARGET [--gate NAME] [--note TEXT] [--key K]` | Approves one gate. `--note` is the reason. |
| `gate reject TARGET --reason TEXT [--gate NAME] [--key K]` | Rejects one gate. A reason is required. |
| `steer RUN NOTE [--key K]` | Records the note (at most 8 KiB) in Centurion's store, under the run's root and addressed to RUN, and sends RUN the `centurion.steer` signal with the payload `{note_id}`. The run must exist and be the principal's, or nothing is written (exit 1). The same key with the same note is a no-op and returns the same `note_id`; another note under the key is refused (exit 1) before any signal; two principals using one key have separate notes. `--json` prints `{note_id, signal_id, ordinal, outcome, replayed}`. |
| `annotate show RUN [--conductor ID]` | The latest spec version the run recorded in Centurion's store, numbered (`--json`: `{revision, conductor_run_id, path, blob, bytes, lines, text}`). It opens the store without migrating or creating it and needs no daemon, no engine database and no effect capture. A run with no version (also: no store file, or a store that has no spec table yet) is `no_version`; a store written by a newer binary is `version_skew` (exit 2); when more than one conductor of the root recorded versions, `--conductor` names one, else `ambiguous_conductor` lists them. |
| `annotate add RUN [--conductor ID] --lines A[-B] --kind K [--text T] [--with R] [--requirement ID]` | Drafts one comment on the latest version in the store, read as `show` reads it: `K` is `delete`, `insert`, `replace` or `remark`; the quote is read from the version; `--with` is the new text of `insert` and `replace`. `--text` may be left out only for a `delete`. Bounds as [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 2; at most 64 drafts. |
| `annotate list RUN` | The drafts, then the batches sent with each comment's answer, read from the store (`--json` gives `{drafts, sent}`; each sent batch has `batch_id`, `conductor_run_id`, `comments`, `by_claimed`, `state` (`waiting` or `answered`) and, once answered, the `revision` and the `answers`). |
| `annotate drop RUN ID` | Removes one draft. |
| `annotate history RUN` | Everything the store holds of the run's spec, by conductor: the versions, the batches sent and each comment's answer. With `--json` it is the contract `centurion.spec.v1`: `{format, run_id, conductors: [{conductor_run_id, versions: [{revision, path, blob, bytes, lines, text, batch_id?, recorded_at_ms}], batches: [{batch_id, gate_run_id, gate_key, spec_path, blob, actor_kind, by_claimed, sent_at_ms, comments: [{id, kind, lines: {start, end}, quote, requirement_id?, text, replacement?, answer?: {verdict, text, revision}}]}]}]}`; the members marked `?` are absent when empty, and the lists are in key order. Nothing recorded, a missing store file and a store that is behind exit 0 with empty lists. Exit 1 means only that no store is configured (the database is in memory and `CENTURION_STORE` is not set); a store from a newer binary or one that cannot be read exits 2, with nothing on stdout. A change to the shape is a new `format` value and an ADR. |
| `annotate send RUN` | Stores the drafts as one batch in Centurion's store and answers the pending `spec` gate with `revise`, which names the batch by its id alone. Refused before any write: `no_revise_gate` (no pending `spec` gate whose record in the store takes `revise`), `ambiguous_gate`, `too_many_comments`, `batch_too_large` (over 60 KiB), and, from a read of the store that opens it without migrating or creating it, `no_version` (the store holds no version of the gate's conductor with the drafts' blob: nothing to comment on, or this command resolved a store the run does not write, see `CENTURION_STORE`; no file is created) and `stale_version` (the drafts are on an older version of that conductor). Then it records `sending` in the drafts file (the batch, the gate's row, the engine's question and the id of the revise attempt, so a rerun by another principal compares the attempt that was sent), writes the batch (`put_spec_batch`; the batch names the gate's row in the store, `gate_run_id` and `gate_key`, and the store refuses a batch whose gate row is missing; `too_many_batches` when the root holds 64, `store_unavailable` when the store cannot be written), records the answer attempt `revise` in the store as `gate approve` records its own ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md) section 4), and answers the gate under the key `annotate-<batch id>` with `{decision, batch, interaction_id, answer_id}`, ids only; it prints the store's path. **A rerun decides the fate of an earlier send from the store**, never from the text of an engine answer: a settlement of the gate with this send's attempt and the decision `revise` is `revised` (the drafts go once the run has recorded the version that answers the batch); any other settlement is `gate_answered` (the drafts stay); no settlement while the engine's question still waits is `pending` (the send is repeated under the same keys); no settlement and no pending question is `unsettled` (the workflow writes the settlement only after it resumes from the gate): nothing is sent, the drafts stay and the command exits 0, to be run again once the run has continued (`centurion serve`, or `--local`). If another answer settles the gate after the batch is stored (the engine refuses ours as `conflict`, or as `invalid_state` when the gate expired, was cancelled or its run cannot take an answer), the command fails with `gate_answered`, keeping the drafts; an identical revise answer already committed counts as sent. Repeating it is a no-op write once the batch is stored: the drafts then go only if the gate's recorded outcome is this send's revise and the store holds a version that answers the batch; if the outcome is this send's revise and no such version exists yet, the rerun reports it pending and keeps the drafts; if the gate was settled otherwise, another batch's revise included, it fails with `gate_answered` and keeps them. |

- **Addressing.** `TARGET` is an interaction id: an id names one interaction,
  so an answer settles only that gate. A run id is accepted only when exactly
  one gate is pending in the run's tree (and matches `--gate`, when given); the
  command prints the id it took before it answers. None or several are a usage
  error that lists the candidates. A gate is the recorded gate of the run that
  opened the interaction whose prompt is exactly its reference; an interaction
  that is not a gate is refused. An id that names no pending interaction (the
  gate was settled, or it is not yours) is refused without a key. With a key it
  is passed to the engine as a retry only, which replays the first answer under
  that key and never lands on another gate; an answer that repeats one already
  given under a new key is refused.
- **Answer attempts.** An answer is an attempt: the command opens the store (a
  store that belongs to another engine database is refused, exit 2), finds the
  gate, confirms the interaction is pending, writes the attempt (decision,
  reason, principal; its identifier is derived from the principal and `--key`,
  or is a fresh UUID) and only then answers the engine with `{decision,
  interaction_id, answer_id}`. A failed engine answer therefore leaves an
  attempt and does not lock the gate: the next answer is another attempt, and
  the workflow reads the one the engine's answer names. A retry with the same
  key and the same content writes nothing new.
- **Who acted.** Every mutation sends a request key (`--key`, or a new one), so
  the engine's request ledger records the principal. `by` in the answer attempt
  or the note is that principal, never a flag, and the workflow reads it as
  `by_claimed`: a copy, not an authority, until `centuriond` stamps actors
  (R74, R75). A principal that does not own the run gets `not_found`.
- **Transport.** `gate` commands go through the daemon that serves the
  database when there is one (`engine::client`), and in-process otherwise.
  `steer` checks the run through the daemon or in-process, writes the note to the
  store, and sends the signal in-process through `runtime::signal`, as `run signal` is,
  because the engine has no `run.signal` operation on the wire. That falls
  short of R76 until the engine has one (an engine ADR, the owner's call).
- **Annotate.** The drafts are one file per run on the machine that runs the
  command (`$CENTURION_ANNOTATIONS`, else
  `$HOME/.local/state/centurion/annotations`; directory 0700, file 0600, replaced
  atomically); a draft is a convenience and nothing the run depends on. `show`,
  `add` and `send` read the version through the daemon's `run.effects` when one
  serves the database; `send` writes the signal in-process, as `steer` does, and
  answers the gate through the daemon or in-process, as `gate approve` does.
  `by_claimed` is the principal, with no flag. Every text that came from a spec, a
  draft or a signal is escaped before it reaches a terminal. See
  [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 6.
- **A way around.** The engine's `interaction answer` and `run signal`, which
  Centurion also exposes, answer or steer with any text and no rule about gates.
  Nothing here enforces who may approve. A raw `interaction answer` still
  settles the decision, which the store records, but it has no reason or
  approver, since those come from an answer attempt. A raw `run signal` of a
  steering note is skipped by the drain, since the text of a note comes from the
  store; only an id of a note recorded for the receiving run is read.

## The delivery chain

Status: the conductor and the stage workflows are built and tested offline, and
two dogfood sessions ran the chain with a live Claude Code on 2026-12-09
([ADR-0091](adr/0091-the-delivery-chain.md) section 7, proposed, records them
and holds the contracts, the bounds and the reasons). The chain turns a task into a branch of reviewed
commits and a pull-request body, and a person pushes: no stage pushes.

| Piece | What it is | Status |
|---|---|---|
| `centurion.delivery` ([`lua/delivery.lua`](../lua/delivery.lua)) | A host module: the plan, findings and verdict schemas (each under 16 KiB), fail-closed validators, `render_plan` (12 KiB), `render_gate` (the question, then every changed path, then the diff cut to what is left), `listing_problem` (a snapshot of more than 64 paths or a path a gate cannot name), `render_pr` (14,000 bytes, every path named), `worst_case_attempts` and `decide` | Built |
| `centurion-delivery-spec@1` | An agent with Edit and Write writes the specification to `spec_path` in the shape the input gives; it reads the file back with `wf.changes` | Built |
| `centurion-delivery-plan@1` | A read-only agent returns the plan as JSON data; the stage validates it and ends the run with `invalid_plan` when it fails. The stage's result and its digest are history; the record of the plan is in Centurion's store, written by the conductor | Built |
| `centurion-delivery-build@1` | Per step: an edit, the step's checks, a read-only review of the step, up to `fix_rounds` fix passes, then one commit through `centurion.commit@1`. A step that fails after its fix passes is not committed and the later steps are skipped | Built |
| `centurion-delivery-review@1` | 1 to 3 read-only lenses at once; the findings are validated and merged into a verdict that names its actor | Built |
| `centurion-delivery-decide@1` | `decide` as a workflow: `done`, `rework_build`, `rework_plan` or `escalate` | Built |
| `centurion-delivery-revise@1` | Answers a batch of a person's comments on the specification, one answer (`applied`, `declined` or `answered`) for each comment, and edits the file at `spec_path` where a comment is apt; it holds `agent.run` and nothing else. The conductor runs it at the `spec` gate ([ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 7, proposed) | Built |
| `centurion-delivery-conductor@1` | The root run, started with `centurion delivery start`: spec, the `spec` gate (with its revision loop), plan, the plan recorded in Centurion's store, the `plan` gate (again after every re-plan), rounds of build, the person's acceptance checks, review and decide, then the `pr` gate; an `escalate` gate when a round or a bound runs out. It completes with `{verdict: done \| escalated, branch, head, pr_title, pr_body, rounds, plan_revisions, spend_usd}` and never pushes | Built |

The conductor's input names the task, a Forma shape's text, the spec path, the branch, 1 to 8 acceptance checks the person
supplies (they decide `done`), the check programs and the budget; a plain `run start` of it would keep the 30-minute
default, so it is started with `delivery start`. Approving the `spec` gate commits the specification through
`centurion.commit@1`; rejecting any gate ends the run with a code and the gate's key, not the reason: the reason is the person's text, recorded in Centurion's store (`centurion gate list RUN`), and the engine's failure record and the run's log lines never hold it. The first thing the run does is read the
repository's refs: a branch that already exists (the leftover of a rejected or failed run) ends it with `branch_exists`
(`branch_unreadable` when the refs cannot be read) before any agent call, so a restart spends nothing before it is refused. Before each stage the conductor compares the
recorded spend and the attempts and child runs it has reserved with the stage's worst case (`delivery.stage_bounds`) and
goes to the `escalate` gate first when the stage might not fit, so no engine limit ends the run; approving an escalation
presents the branch as it is with the verdict `escalated` and a pull-request body that starts with what failed. It drains
`wf.steering()` before each stage and passes the notes to the stage as input; steering reaches the root run only, so it is
not read between the steps of a build. The drain reads the notes of the ids it received in one store call, and every drained stage's
bound reserves `delivery.STEER_ATTEMPTS` (2) attempts for it.

**The plan's record.** Centurion's store, not the run's history, is the record of the plan
([ADR-0093](adr/0093-centurions-store-and-the-plan-table.md), proposed). After the plan stage returns a validated plan the
conductor writes it through `centurion.store@1` under the activity key `record-r<revision>.store`, with the revision as the
store key, before it asks the `plan` gate; a re-plan is a new revision. The conductor's bundle declares the grant
`{"capability": "store.put", "limits": {"records": ["plan", "gate", "gate_settlement", "delivery_request", "pull_request", "review", "decision"]}}` (and `store.read` for `gate_answer` and `steering_note`, which `wf.gate` needs); a stage child never holds it. Every `plan` gate shows
the plan digest (cut at 12 KiB, naming `centurion plan show <run> --revision R` when it is cut) and a line
`Recorded as plan revision R of run <run>: centurion plan show <run> --revision R`, so the person reads the full plan from the
store with [`plan show`](#plan-show). The plan also sits in the plan stage's result, in the store activity's input and in the
effect log's call record: those are by-products of the engine, and no Centurion reader reads them. The write is one attempt
inside the plan stage's reserved bounds (`delivery.STORE_ATTEMPTS`, 1), so every revision reserves it, and it costs no USD.
Every gate reserves `delivery.GATE_ATTEMPTS` (4) attempts for its store calls ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md) section 8):
the spec and plan stages include the gate that follows them in their bounds (5 + 4 and 6 + 4 attempts, plus 2 for the steering drain before each, and 1 for the record of the request in the spec stage's), and the escalate and pr gates,
which come at the end, are held back from every stage's bound with the two path reads and the two records they may write (an escalation's decision and the pull request: `delivery.HELD_ATTEMPTS`, 12).
A gate whose store call fails ends the run `store_unavailable`, `record_conflict` or `store_mismatch` before the gate is asked.
When it fails the run ends after the plan stage spent, before the gate: `record_conflict` for other content under the same
revision key, and `store_unavailable` for a missing grant, a store that is not configured (`:memory:` without
`CENTURION_STORE`) or cannot be opened or written, or a store written by a newer Centurion.

**The delivery records** ([ADR-0096](adr/0096-delivery-records-in-the-store.md), proposed). What the chain was asked and what it decides
are in the store too, not only in the run's input and the stages' results. Before it reads the repository the conductor records the
request (the task, the specification path, the branch, the shape's name, the rounds, the spec revisions limit, the attempt budget, the budget and per-call
ceiling in micro-USD, the review lenses and whether a major finding blocks) as `delivery_request` under the activity key
`request.store`; `centurion request show RUN` reads it. After the review stage the conductor records the round's review (the verdict the review
stage gave, or the one it synthesizes when a step failed and no review ran) with its findings, under the activity key
`review-r<round>.store`; after the decide stage it records the round's decision (the action, the reason, how many findings block, every
acceptance check as `{name, passed}`, every build step as `{id, passed, commit?, failure?}` and, when the round is sent back, the
findings sent back) under `decision-r<round>.store`, before it acts on it; an escalation before the decide stage (a bound that
would be passed, or a decide stage that did not complete) records a decision with the action `escalate` and the bound's reason under
the round that did not complete; and between rendering the pull request text and the `pr` gate it records the title, body, branch, head,
verdict and reason as `pull_request` under `pr.store`. Each is one attempt (`delivery.RECORD_ATTEMPTS`, 1): the spec stage's bound includes the request's, the review stage's bound
includes its review's, the decide stage's its decision's, a round whose step failed (no review stage runs) reserves the synthesized review's one
attempt itself, escalating when it does not fit, and the last stretch's two are held back. Other content under a key ends the
run `record_conflict`, and any other failure `store_unavailable`, as the plan's does. The `pr` gate text names `centurion pr show RUN`
and the `escalate` gate text `centurion review show RUN --round N`; the end codes and the completion result do not change (`pr_title`
and `pr_body` there are a by-product). The build stage's step-review findings and fix passes stay in the build child's result.

**End codes of the conductor.** A run that does not complete ends with one of: `invalid_input`; `branch_exists` or
`branch_unreadable` (checked before any agent call, so nothing was spent); `spec_rejected`, `plan_rejected`,
`escalation_rejected` or `pr_rejected` (a gate was rejected); `invalid_plan` or `spec_not_written` (the stage's own
code); `spec_unreadable` or `spec_too_large` (the specification cannot be recorded as a version); `batch_missing`,
`stale_version` or `invalid_batch` (the fourth comment batch in a row that did not arrive or did not fit); `invalid_revision`
(the revise stage did not give one answer for each comment); `revision_out_of_bounds` (a revision changed more than
`spec_path`, or a snapshot was cut); `store_unavailable` or `record_conflict` (the plan, a review, a decision or the pull request could not be recorded); `path_dropped`, `too_many_paths`,
`path_not_listable`, `type_change` or `workspace_unavailable` (the worktree or the branch cannot be named by a gate); or
the code of a stage that failed when the spec or the plan stage does.

**The spec gate's revision loop** ([ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 7, proposed).
Unless `max_revisions` is 0, the conductor records the specification as version 1 (`wf.spec_version`) before the `spec` gate and
opens the gate with `{revise = true}`, so the gate recorded in the store takes `revise` (a gate row whose answers list it; no line is added to the summary and no code reads the text), and the gate's text names the root run's id, the blob and
the revisions left, and, after a revision, `Version N answers` the comments of the batch (the number is the version's, as `annotate list` and the store say it). A store that cannot be written ends the run `store_unavailable`, and a revision already stored with other content `record_conflict`, before any person is asked. On a `revise` answer it reads the stored batch the answer names (`wf.spec_batch`), validates the batch against the
recorded version and the gate's key (`delivery.validate_batch(batch, version, answer.key)`), and asks the gate again with the reason when the batch did not
arrive or does not fit (`batch_missing`, `stale_version`, `invalid_batch`; the fourth in a row ends the run). Then it checks the
bounds (`delivery.stage_bounds("comments")` for the batch read, `("revise")` for the stage: one agent call, the snapshot after it
and the version read), runs `centurion-delivery-revise@1`, checks that the answers are exactly one for each comment
(`delivery.validate_revision`) and that only `spec_path` differs between the snapshots either side
(`delivery.revision_in_bounds`; a cut snapshot fails, so a worktree whose snapshot is cut is offered no revision), records the
new version with the batch id and the answers, and asks the gate again with the answers (`delivery.render_answers`, 4,000
bytes) and the changed lines (`delivery.render_spec_change`, 3,000 bytes). A gate asked after the last allowed revision drops
the option, so `centurion annotate send` is refused there with `no_revise_gate` and a raw `revise` answer rejects the spec.
Approving commits the spec whose blob is the last version recorded. A stage that does not fit the budget goes to the
`escalate` gate with the specification uncommitted in the worktree.

The stage bundles are in [`plugins/centurion/delivery/`](../plugins/centurion/delivery/README.md)
with an install guide that fills in the repository and program paths. A stage
that cannot complete fails with a code (`invalid_input`, `agent_<outcome>`,
`invalid_plan`, `invalid_findings`, `review_incomplete`, `spec_not_written`,
`workspace_unavailable`) and the conductor escalates it; a step that failed and a
blocking finding about the plan are results that `decide` reads. A plan is
untrusted data until `validate_plan` accepts it: no unknown key, no duplicate
id, no absolute, `..` or `.git` path, no check program outside the granted list
or named git, and a worst case of attempts within what the run has left. A
finding blocks only when its severity is `blocking` (a `major` one blocks when
the input says so). The build stage's checks run code an agent wrote, on the host:
this is not a sandbox.

**Spec annotations (proposed, partly built).** A person's comments on the lines of
the spec, stored as one batch in Centurion's store, named by the answer to the spec gate
and answered by a bounded revision loop, with the record in Centurion's store, are
proposed in [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md)
(R73). It amends proposed ADR-0089 section 1 (a `revise` gate answer) if
accepted. Built so far: the version capability, the gate answer and the batch
read ([Spec versions](#spec-versions-and-comments)), `centurion annotate`
([Human gates](#human-gates)), the revision loop with the revise stage (above) and
Explorer's read-only view of versions, comments and answers (creating comments in
the browser is not built; it is the next step in Explorer's EX20 row).

## PR triage loop

**Planned.** A loop that triages pull requests into lanes and reviews them. In
shadow mode it is advisory and read-only; how long shadow mode lasts is a
product decision
([PRD R25](https://github.com/locusipse/products/blob/main/centurion/prd.md#pr-triage-loop),
private).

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

- **Shadow mode.** A pull request is labelled auto-merge eligible without
  being merged, and the build is never failed.
- Lane rules are configuration the team owns.
- Read-only tooling; `workspace.read_file.v1` covers most of what the loop
  needs. The loop runs with read-only grants.
- **Untrusted input** ([ADR-0068](adr/0068-pr-triage-treats-pull-request-content-as-untrusted.md)).
  The model can only make a lane stricter. Auto-merge eligibility comes from
  hard signals: size, paths and tests. The model's read can send a pull
  request to a human, never the other way. Pull-request content is data.

Every run records lane, cost, tokens, latency, finding counts and whether the
human agreed. The same loop re-runs on a new model, with cost and quality side
by side.

## Build loop

**Planned.** Centurion's [loop authoring agent](#loop-authoring-skills-and-agent)
builds a loop for a spec bundle, and Centurion runs it as a large autonomous
run that builds one feature from that spec.

Skeleton: input a spec bundle with its acceptance checks; plan; implement one
step in a sandboxed worktree; run the build and tests and feed failures back;
repeat within a budget; open a pull request, which the PR triage loop grades.

Rules:

- **Done is mechanical.** Checks passing ends the run, never the model saying
  it has finished.
- **Each step ends in a commit**, so the engine's fork and rollback line up with
  git history.

It needs write and exec tools inside a sandbox (ADR-0040, no code), and the
PR triage loop as its grader.

## Loop authoring skills and agent

The [author-workflow skill](../plugins/centurion/skills/author-workflow/SKILL.md)
and [workflow-author role](../plugins/centurion/agents/workflow-author.md)
take a supplied spec and write a Lua workflow, bundle manifests, and a
preflight handoff. Codex and Claude Code can use the shared skill. Claude Code
can also dispatch the named role. The spec can come from Forma or another
authoring process. The skill ships in this repository
([ADR-0066](adr/0066-where-lua-files-and-the-authoring-skills-live.md)).

The workflow and its frozen spec are intended to go through the same live
submission. The full admission gate and attachment path are planned. See
[local validation](../plugins/centurion/skills/author-workflow/references/validation.md)
for checks available to workflow authors.

**Every run records the exact code it ran:** hashes of the loop, of every Lua
activity file it used, and of the Centurion build, recorded when it runs
([ADR-0067](adr/0067-agent-written-loops-are-checked-and-pinned.md)).

**Checking an agent-written loop before it runs**
([ADR-0067](adr/0067-agent-written-loops-are-checked-and-pinned.md)):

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

## Specs, attachments and submission

**Planned.** A submission is a loop and a spec bundle, submitted together.

- A submission carries **attachments**: any artifact the loop needs, including
  a frozen snapshot of the spec and its acceptance checks.
- Attachments are **content-addressed and immutable**, stored by hash, so the
  run record points at exact inputs and a re-run gets the same spec. The
  frozen spec is what a grader judges done against.
- *Proposed:* the blob store is generic enough to live in the engine as an
  opaque store.

**Spec amendments and steering**
([ADR-0069](adr/0069-amendments-arrive-at-the-step-boundary.md)). A running
loop can take an amended spec, and an engineer can steer a running loop,
without the workflow rewriting itself.

- **Inputs changed, same loop: a signal.** The signal waits in a queue. The
  loop picks it up only at its next step boundary, right after a step's
  commit, never in the middle of an activity. It takes the new bundle hash,
  re-plans from a clean tree, and the change is recorded in the run's history.
- **The loop's shape must change:** the run stops at its last commit and a new
  run starts, linked to the old one, with the new loop and the new bundle.
  Whether the engine can start that linked run is
  [open](#open-questions-and-gaps).
- Centurion's authoring skills decide which case an amendment is. Steering
  uses the same signal path.

A spec methodology can itself run as a loop. Its resulting bundles are built
into loops by the same version of the authoring skills, so two methodologies
can be compared end to end by checks passed, cost and rework.

## Archived runs and re-runs

**Planned.** A finished feature can be rebuilt later with a new methodology or
model in one command: pick an archived run, swap the model or method, go.

Each archived run keeps the brief and attachments, the repository's starting
commit, the acceptance checks, the original trace with its numbers, and the
pinned sandbox image.

- **Separate method from model.** The old workflow can also be re-run on the
  new model, and those two runs are compared.
- **Pin the environment.** The sandbox image is archived with the run, so a
  rebuild does not fail for reasons unrelated to the method.
- **Pin the code.** Every run records hashes of the loop, of every Lua
  activity file it used, and of the Centurion build, so a re-run of an
  archived run can say exactly what differs
  ([ADR-0067](adr/0067-agent-written-loops-are-checked-and-pinned.md)).
- **Re-runs cost fresh tokens;** caching cannot help on a new model. Centurion
  shows an estimated cost up front from the archived token counts and caps the
  re-run with a budget.

## Metrics and context views

**Planned.**

- **Per-run drill-down**, stage by stage, built in Centurion.
- **Context at every step.** Every model call is a recorded capability call
  with its full input in the [effect log](#the-effect-log), so the exact
  context at any step can be shown, including context an activity assembled
  before the call.
- **Context diffs.** One step against the one before: what was added, what
  compaction dropped, how tokens split between spec, tool output and history.
- **Aggregate metrics are exported** to tools teams already use.

## Running in CI

**Planned.** Centurion runs as one step in an existing pipeline, through its
CLI. It runs the parts where a model decides what happens next; builds and
tests stay in the pipeline. Records and controls apply to submitted workflows.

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

## Open questions and gaps

Design questions. Product questions are in the products repository
([centurion/open-questions.md](https://github.com/locusipse/products/blob/main/centurion/open-questions.md),
private).

- Does fork-from-history belong in the engine? Eval comparison and result
  caching both lean on it.
- Where does rate limiting live? One option is a generic keyed limiter in the
  engine, with Centurion mapping keys to providers. Related engine mechanisms:
  capacity lanes ([ADR-0017](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0017-claim-only-what-a-lane-can-take.md);
  concurrency, not rate) and exclusive keys
  ([ADR-0023](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0023-deduplicated-starts-and-exclusive-keys.md);
  accepted, not built).
- Can the engine start a linked new run for an amendment that changes the
  loop's shape? History rollover is a listed engine gap.
- Is the rule that an activity does not decide what the loop does next
  enforced at all, for example by a call limit carried on a grant, or does it
  stay a convention?
- **What gets redacted.** Redaction happens at the capability boundary; the
  rules each capability applies are undesigned.
- **The session capability**
  ([ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md)):
  how centurion pins impulsor; whether a call may be sent input, under which
  grant, and whether input may answer an approval prompt; how a recorded
  terminal session fits the effect log, the once default and replay. The ADR
  that settles these writes the replay design that
  [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md)
  withdrew.
- **Who may read a run** is deferred until there is a shared server.
- **The agent activity** (headless Claude Code on any prompt in a run's
  worktree): accepted: [ADR-0085](adr/0085-the-agent-activity.md).

## Specialized documents

- [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md):
  the content-block format, v1, and the Claude and Codex activities
  (proposed).
- [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md):
  the `process.exec` and `clock` capabilities (accepted; its replay sections
  are withdrawn).
- [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md): the
  `centurion.check@1` activity and the exact `process.exec` and `clock`
  contracts (accepted).
- [ADR-0091](adr/0091-the-delivery-chain.md): the delivery chain: the root-run
  worktree grant, the delivery start and its budget, `centurion.commit@1`, the
  `centurion.delivery` module and the stage workflows (proposed).
- [ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md): spec
  annotations and the spec revision loop: the record in the store, the spec version,
  `centurion.store-document@1`, the `revise` gate answer and `centurion annotate`
  (proposed).
- [ADR-0084](adr/0084-centurion-keeps-its-own-store.md): Centurion keeps its
  own tables in its own SQLite file (accepted).
- [ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md):
  the session capability over the impulsor library.
- [ADR-0061](adr/0061-lua-evals-beside-the-code.md): the eval file format and
  `centurion eval` (proposed).
- [engine.md](engine.md): the engine pin, the build and the one dependency
  set.
- The engine's [cli.md](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md),
  [protocol.md](https://github.com/locusipse/centurion-engine/blob/main/docs/protocol.md)
  and [data-model.md](https://github.com/locusipse/centurion-engine/blob/main/docs/data-model.md).
- [The assessment of pull request #21](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md):
  a dated assessment of the process-supervision branch (history).

A completed headless vendor response can contribute measured tokens and cost to the session receipt. Readers find the numeric fields in `model_usage` on the recorded capability output. Missing fields are unmeasured. See [ADR-0076](adr/0076-publish-vendor-usage-in-session-receipts.md) for vendor-specific accounting.

A successful Colours worker can publish its verified NOTES.md or COLOURS.md checkpoint as a retained artifact in the evidence directory. The scoped capability receipt identifies its bytes. [ADR-0078](adr/0078-retained-attempt-artifacts.md)
