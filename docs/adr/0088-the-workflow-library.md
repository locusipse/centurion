# 0088 — The workflow library: agent, parallel, phase and log over the agent activity and child runs

- Status: proposed
- Date: 2026-12-08
- Author: Claude Code agent, workspace delivery chain piece c
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Claude Code dynamic workflow scripts call `agent(prompt, opts)`, `parallel(thunks)`,
`phase(title)` and `log(message)`. Piece c of the delivery chain
([PRD R72](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain))
offers the same calls to a Centurion bundle, so a proven script translates without
being rewritten by hand (piece g checks the translation). They must run over the
agent activity ([ADR-0085](0085-the-agent-activity.md)) and engine child runs
([engine ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)).

Three engine facts decide the design:

1. A workflow is a sequential Lua script. `workflow.activity` blocks until the
   activity settles, so concurrency comes only from `workflow.children`. A
   child is a bundle name plus JSON input; a closure cannot cross into a child.
2. A failure raised by `workflow.activity` cannot be caught by `pcall`
   ([engine ADR-0020](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0020-call-options-and-failures-as-values.md)),
   so the library never relies on `pcall` around a workflow call.
3. The engine has no log or record call. Lines the workflow logs must return
   in its result.

## Decision

### 1. One Lua library, embedded in the host

`lua/workflow.lua` is the library, in the flat folder of
[ADR-0066](0066-where-lua-files-and-the-authoring-skills-live.md). CMake embeds it
in the `host` library, and `runtime_options` registers it as the host module
`centurion.workflow` (engine `lua-5.5-v10` modules, ADR-0029). A bundle reads it with
`require("centurion.workflow")` and needs no copy.

The module is frozen with each installed definition, as every host module is, so a
later change to the library affects new definitions only.

The bundle needs `lua-5.5-v11` (`require`, and child grants).

### 2. The calls

| Call | Behaviour |
|---|---|
| `agent(prompt, opts)` | One `centurion.agent@1` call. Returns `answer`, or `structured` when `opts.schema` is given. Raises a table `{code = "agent_not_completed", outcome}` when the outcome is not `completed`. The options are `model`, `effort`, `tools`, `system`, `schema`, `max_budget_usd` and `deadline_ms`; any other key is refused. Defaults: `haiku`, `low`, 1 USD, 600,000 ms, which the bundle's grant must allow. |
| `parallel(thunks, opts)` | Each thunk is a function that returns the prompt and its options. The parent evaluates the thunks (a thunk that calls `agent` is refused), then starts one child run per thunk, of the bundle `centurion-agent-call@1`, in a `workflow.children` group with `on_failure = "collect_all"` and `grants = {"agent.run"}`, and waits for all of them. Results return in order. The first item that did not complete raises `parallel_not_completed`. `opts.concurrency` defaults to 4. |
| `phase(title)` | Starts a phase. Keys of later calls carry the phase number (`phase-N.agent-M`, `phase-N.parallel-M`), so the history shows the phase of each call. It logs `phase: title`. |
| `log(message)` | Appends a line to the run's log. The lines reach the record only through `wf.finish(value)`, which completes with `{result, logs, phase}`, or through `wf.logs()`. |

A thunk is a function that returns a prompt, not a closure that calls `agent`.
That is the difference from Claude Code's `parallel`: a child run is the unit of
concurrency, and only data crosses into it. The translation of a script (piece g)
rewrites each `() => agent(...)` as a thunk that returns its prompt and options.

`pipeline` is not in this library. It is not needed by the shapes that come
first (survey, write and verify; plan, then build with review; adversarial review),
and it can be a later call over `parallel`.

### 3. The child bundle

`centurion-agent-call@1` is one `centurion.agent@1` call whose request is the child's
input. It completes with `{"value": ...}`, or fails with the outcome. Its source is
`plugins/centurion/skills/author-workflow/library/agent-call/`. It declares no grant:
it holds the parent's `agent.run` grant, narrowed to that grant by the group
(ADR-0030 section 2). Install it beside any bundle that calls `parallel`.

### 4. Keys and replay

Keys come from a counter that restarts with each evaluation and from the phase number.
The workflow's order fixes them, so replay makes the same calls. A call's key is
unique within the run; the counter never repeats one.

### 5. Tests and the example

The example `examples/review` (fan-out reviewers, then one verify call) mirrors the
parallel-review-then-verify shape of past Claude Code workflow scripts. It runs
against the fake claude in `CENTURION_EXAMPLES` and `CENTURION_AGENT_CALL`
through `src/cmds/centurion/centurion.t.cpp`.

## Alternatives considered

- **Copy the library into each bundle.** It works on any engine version with
  `require`, but each bundle carries a copy that can drift from the host. Rejected for
  the embedded module, which every bundle on this host shares.
- **Run concurrency inside one bundle with non-blocking activity starts.** The engine
  offers no such call. Rejected.
- **Let `parallel` take closures that call `agent`.** Closures cannot be sent to a
  child run, and the agent call is recorded only inside a run. Rejected.
- **Make `log` an activity.** It would need a registered no-op activity and an effect
  record for each line. Rejected: the lines belong with the result.

## Consequences

- The library is a new author-facing surface. The authoring skill and its Lua
  reference change in the same commit (`plugins/centurion/skills/author-workflow/`).
- A bundle that calls `parallel` needs both `centurion-agent-call@1` and an
  `agent.run` grant, and its engine version is `lua-5.5-v11`.
- Logs are durable only through the result. The engine has no log sink; a future
  engine record call would supersede this section.
- The host carries one more module, so `runtime_options` changes for every runtime it
  opens.

## Open points

For the owner to confirm:

1. Thunks return their call, rather than calling `agent`. Accepted only if the translation
   of a Claude Code script (piece g) can rewrite each `agent` call that way.
2. Whether `pipeline` is needed in this library or later.
3. Whether the child bundle name `centurion-agent-call@1` is the name to ship.
