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

Four engine facts decide the design:

1. A workflow is a sequential Lua script. `workflow.activity` blocks until the
   activity settles, so concurrency comes only from `workflow.children`. A
   child is a bundle name plus JSON input; a closure cannot cross into a child.
2. A failure raised by `workflow.activity` cannot be caught by `pcall`
   ([engine ADR-0020](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0020-call-options-and-failures-as-values.md)),
   so the library never relies on `pcall` around a workflow call. It uses
   `workflow.try_activity`, which returns a failed activity as `nil, error_json`,
   and `workflow.fail(error_json)`, which ends the run with a structured error.
3. The engine has no log or record call. Lines the workflow logs must return
   in its result, or in the failure it ends with.
4. A Lua `error()` reaches the run's record only as `lua_runtime_error`, with no
   detail. A refusal the author must read has to end the run through
   `workflow.fail`.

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

An agent outcome that is not `completed` (ADR-0085 section 3) is a value. An
infrastructure failure, and a call the library refuses, end the run.

| Call | Behaviour |
|---|---|
| `agent(prompt, opts)` | One `centurion.agent@1` call through `workflow.try_activity`, with `{attempt_timeout_ms = deadline_ms + 60,000, retry = {max_attempts = 1}}`: one attempt per call. When the outcome is `completed` it returns the `answer`, or the `structured` object when `opts.schema` is given. For any other outcome it returns `nil` and the reply, whose `outcome` and `reason` say why. |
| `parallel(thunks, opts)` | Each thunk is a function that returns the prompt and its options. The parent evaluates the thunks, then starts one child run per thunk, of the bundle `centurion-agent-call@1`, in a `workflow.children` group with `on_failure = "collect_all"` and `grants = {"agent.run"}`, and waits for all of them. It returns `results, failures`. `results.n` is the number of thunks; a slot is `nil` when that call's outcome was not `completed`. `failures` lists `{index, outcome, reason}` for those slots. `opts.concurrency` defaults to 4 (1 to 256). |
| `compact(results)` | The non-nil values of a `parallel` result, in order. |
| `phase(title)` | Starts a phase. Keys of later calls carry the phase number (`phase-N.agent-M`, `phase-N.parallel-M`), so the history shows the phase of each call. It logs `phase: title`. |
| `log(message)` | Appends a line to the run's log. The lines reach the record through `wf.finish(value)` (`{result, logs, phase}`), through the failure of `wf.fail`, or through `wf.logs()`. |
| `finish(value)` | Completes the run with `{result = value, logs, phase}`. |
| `fail(code, message)` | Ends the run as failed with `{code, message, retryable = false, logs, phase}`. |

A read of `results` goes by index up to `results.n`, not with `ipairs` or `#`,
because a nil slot ends them early.

**Options.** `model`, `effort`, `tools`, `system`, `schema`, `max_budget_usd`
and `deadline_ms` go to the agent call. Defaults: `haiku`, `low`, 1 USD,
600,000 ms, which the bundle's grant must allow. `label` and `phase` (strings)
are accepted because past scripts pass them; they are logged
(`call <key>: <label> (<phase>)`) and never sent. `agentType` and `isolation`
are refused with `unsupported_option`: the library cannot honour them. Any
other key is refused with `invalid_options`.

**Failures.** Three kinds end the run:

- An activity failure of a call (`agent_input_refused`,
  `agent_admission_refused`, `capability_not_granted`,
  `effect_outcome_unknown`, `attempt_timed_out`) ends the run through
  `workflow.fail` with `{code = <the cause's code>, message, key, cause,
  retryable = false, logs, phase}`.
- An engine limit does not come back to the library. The attempt ceiling's
  `resource_exhausted` (the engine's error names a `ceiling`) and
  `run_deadline_exceeded` are raised by `workflow.try_activity` and not
  returned (engine ADR-0020 section 4), as are a cancelled or abandoned run. A
  sequential `agent` call that meets one ends the run with the engine's own
  error: no key, cause, logs or phase. Inside `parallel` the child fails
  instead, and the parent ends the run with `parallel_child_failed`, below.
- A library refusal (`invalid_options`, `unsupported_option`, `invalid_prompt`,
  `invalid_thunks`, `invalid_phase`, `invalid_log`, `agent_in_thunk`) and
  `wf.fail(code, message)` end the run through `workflow.fail` with `{code,
  message, retryable = false, logs, phase}`. The library does not raise a Lua
  error for them, so the code and the log reach the record.

Only the first and third kinds carry the library's logs and phase.

A child that settles with a status other than `completed` (`failed`, `refused`,
`cancelled`, `nondeterministic`) is an infrastructure failure, not an agent
outcome: `parallel` ends the run with `parallel_child_failed`, naming the
group, the item, its status and its error.

**Thunks.** A thunk returns its prompt and options and must not call
`wf.agent`; that is refused with `agent_in_thunk`. `parallel` clears its
guard even when a thunk raises: it runs each thunk under a local `pcall` and
raises the same error again, so a bundle that catches the raise can still call
`wf.agent`.

A thunk is a function that returns a prompt, not a closure that calls `agent`.
That is the difference from Claude Code's `parallel`: a child run is the unit of
concurrency, and only data crosses into it. The translation of a script (piece g)
rewrites each `() => agent(...)` as a thunk that returns its prompt and options.

`pipeline` is not in this library. It is not needed by the shapes that come
first (survey, write and verify; plan, then build with review; adversarial review),
and it can be a later call over `parallel`. `log` has no engine sink.

### 3. The child bundle

`centurion-agent-call@1` makes one `centurion.agent@1` call whose request is
the child's input, through `workflow.try_activity`. For any agent outcome it
completes with `{outcome, value, cost_usd, reason}`: `value` is the answer (or
the structured object) when the outcome is `completed` and absent otherwise.
It fails only on an activity failure, through `workflow.fail`, with the cause's
code; an engine limit (above) fails it with the engine's own error. Its source is
`plugins/centurion/skills/author-workflow/library/agent-call/`. It declares no
grant: it holds the parent's `agent.run` grant, narrowed to that grant by the
group (ADR-0030 section 2). Install it beside any bundle that calls `parallel`.

### 4. Keys and replay

Keys come from a counter that restarts with each evaluation and from the phase number.
The workflow's order fixes them, so replay makes the same calls. A call's key is
unique within the run; the counter never repeats one.

### 5. Bounds and the shared worktree

The engine counts these for the whole run tree, and refuses at the limit
([engine ADR-0012](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0012-consumer-run-budgets.md),
[ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md),
ADR-0085 section 8). The library counts none of them.

| Bound | Default | What it means for a script |
|---|---|---|
| Attempts | 16 | Each `agent` call and each `parallel` item is exactly one attempt (retry is capped at one). A script has at most 16 calls in all. The call that passes the limit is refused with `resource_exhausted` (ceiling `attempt_ceiling`, limit 16): a sequential `agent` call ends the run with the engine's error (no library logs or phase), and a `parallel` item fails its child, so the run ends with `parallel_child_failed`, whose `error` is the engine's refusal. A `parallel` of 17 items launches the fake claude exactly 16 times; which item the engine refuses depends on scheduling (item 17 in the test), so a script must not rely on it. |
| Live attempts | 4 | At most 4 calls run at once, whatever `concurrency` says. |
| Run deadline | 30 minutes | No new attempt starts after it; the call that meets it ends the run with the engine's `run_deadline_exceeded` (inside `parallel`, as `parallel_child_failed`). With the default 600,000 ms deadline per call, about 2 sequential calls fit; one 25-minute call uses almost all of it. |
| Result bytes | 1 MiB | A `parallel` item costs its reply plus its child's value. |
| Input bytes | 1 MiB | Every prompt counts. Pass paths, not file contents. |
| Owned children | 64 | A `parallel` item is one child. |

Raising any of them is a host `runtime_options.budget_` decision, not a call
the CLI or a bundle can make; the delivery chain's piece e decides a profile.

Every child shares the root run's single worktree (ADR-0085 section 6). The
library cannot tell a read-only call from a writing one, because tools are per
call, so `parallel` is for read-only calls, or for writes to disjoint paths.
Build and fix rounds stay sequential. Any later call that takes earlier agent
output in its prompt keeps read-only tools: that output is untrusted text.

### 6. Tests and the example

The example `examples/review` (fan-out reviewers, then one verify call) mirrors the
parallel-review-then-verify shape of past Claude Code workflow scripts. It reads
its results up to `results.n`, skips nil slots, fails with `no_review_completed`
when none completed and with `verify_not_completed` when the verify call did
not. It runs against the fake claude in `CENTURION_EXAMPLES` and
`CENTURION_AGENT_CALL` through `src/cmds/centurion/centurion.t.cpp`, as does the
test bundle `src/host/testdata/bundles/workflow-library`, which only the fake
claude answers.

`src/cmds/centurion/centurion.t.cpp` runs these cases through bundle install and
`run start --wait --local` against the fake claude: a thunk that raises leaves
the guard clear; a `parallel` of three items with one `schema_unmet` outcome
completes with `n = 3`, two compacted values and `failures = [{index = 2,
outcome = "schema_unmet"}]`; a sequential call with that outcome returns nil
and the reply; `invalid_options`, `unsupported_option` and `agent_in_thunk`
each fail the run with the library's code, the log so far and the phase in the
record, before any launch; `label` and `phase` are logged and never sent; a
child bundle that is not installed ends the run with `parallel_child_failed`
and status `refused`; and 17 items end it with `parallel_child_failed` and the
engine's `resource_exhausted` after exactly 16 launches. The review case reads
the run's history for the keys `phase-1.parallel-1` and `phase-2.agent-2`, and
checks that each child holds only the `agent.run` grant when its parent holds
another as well. An empty `logs` list in a failure record is encoded as `{}`,
because Lua has one table type.

## Alternatives considered

- **Copy the library into each bundle.** It works on any engine version with
  `require`, but each bundle carries a copy that can drift from the host. Rejected for
  the embedded module, which every bundle on this host shares.
- **Run concurrency inside one bundle with non-blocking activity starts.** The engine
  offers no such call. Rejected.
- **Let `parallel` take closures that call `agent`.** Closures cannot be sent to a
  child run, and the agent call is recorded only inside a run. Rejected.
- **Raise on a non-completed outcome (the first draft).** `agent` would raise
  `agent_not_completed` and `parallel` would raise on the first item that did not
  complete. A script that wants to tolerate one failed reviewer could not, because
  nothing catches an activity failure and a Lua `error()` cannot be told from a
  bug. Rejected: an agent outcome is a value (ADR-0085), and infrastructure
  failures stay fatal. If the owner prefers raising, an `opts.optional` flag
  gives the value form instead.
- **Refuse with `error()`.** It reaches the record only as `lua_runtime_error`,
  with no code and no log. Rejected for `workflow.fail`.
- **Make `log` an activity.** It would need a registered no-op activity and an effect
  record for each line. Rejected: the lines belong with the result.

## Consequences

- A script sees an agent outcome as `nil` and a reply, so it must check for
  `nil`; the example shows how.
- The tree-wide bounds block long loops of agent calls on the default host
  budgets (a build and review loop easily passes 16 calls or 30 minutes). That
  is a host profile decision for piece e, not an engine change.
- The library is a new author-facing surface. The authoring skill and its Lua
  reference change in the same commit (`plugins/centurion/skills/author-workflow/`).
- A bundle that calls `parallel` needs both `centurion-agent-call@1` and an
  `agent.run` grant, and its engine version is `lua-5.5-v11`.
- Logs are durable only through the result or the failure. The engine has no log sink; a future
  engine record call would supersede this section.
- The host carries one more module, so `runtime_options` changes for every runtime it
  opens.

## Open points

For the owner to confirm:

1. Thunks return their call, rather than calling `agent`. Accepted only if the translation
   of a Claude Code script (piece g) can rewrite each `agent` call that way.
2. Whether `pipeline` is needed in this library or later.
3. Whether the child bundle name `centurion-agent-call@1` is the name to ship.
4. Failures as values by default, with `opts.optional` as the fallback if raising is preferred.
5. Whether to accept `label` and `phase` (logged, never sent), as the library does now.
