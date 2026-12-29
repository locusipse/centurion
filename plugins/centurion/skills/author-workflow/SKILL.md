---
name: author-workflow
description: Author or revise a Centurion Lua workflow and its bundle from an approved feature spec, including Forma specs. Use for spec-to-workflow handoffs, child runs and joins, activity wiring, and checking a candidate before submission.
---

# Author a Centurion workflow

Paths here and in the references are inside the plugin, so they hold for an
install and for a checkout. The plugin's root, `$PLUGIN` below, is
`<home>/share/centurion/plugins/centurion` for an installed Centurion (the
home is `$CENTURION_HOME`, else `~/.centurion`), and `plugins/centurion` in a
checkout of the repository. This skill's directory is
`$SKILL=$PLUGIN/skills/author-workflow`. The translator is
`$SKILL/translate/js2lua.py`, the child bundle `centurion-agent-call@5` is
`$SKILL/library/agent-call` (and `@6`, for a `parallel` with an isolated item,
`$SKILL/library/agent-call-v3`), and the examples are `$SKILL/examples`. Set
`PLUGIN` to the root before running a command that names `$SKILL`.

Work from the supplied spec and its acceptance checks, the target Centurion
build and host, and the operator's output directory. Preserve the spec and
its IDs. If the target or an activity contract is missing, report what is
needed to qualify the workflow.

1. Map each acceptance condition to a task, its prerequisites, and the
   evidence that proves it passed. Use a sequential child for dependent work
   and a bounded child group for independent work. Define branch inputs,
   stable keys, failure behavior, and which child results the parent returns.
2. Author fresh Lua for this spec. Use the [Lua authoring reference](references/lua.md)
   and the activity contracts registered by the target host. Keep decisions
   deterministic and route effects through supported activities. Make the
   workflow succeed only after its required checks pass. Run builds and
   tests with `centurion.check@1`, as the [Lua reference](references/lua.md#run-a-build-or-test-with-centurioncheck1)
   describes, and test its `passed` value.
3. Write the bundle directory or directories. Keep a snapshot of the spec
   and acceptance checks alongside the candidate, with a handoff mapping
   each requirement to the relevant workflow and verification evidence.
   Include the requested grants, budget, and attachment paths in the
   handoff. A `process.exec` grant follows the
   [grant rules](references/validation.md#grant-processexec-for-centurioncheck1).
   Write the whole manifest and a `rehearsal.json` that reaches every end, as
   [Describe the bundle and rehearse it](references/validation.md#describe-the-bundle-and-rehearse-it)
   says; `centurion workflow convert` rewrites a manifest of the earlier form.
4. Check the candidate with the target runtime, first with
   `centurion workflow rehearse`. Exercise success and the
   relevant failure paths with fakes or a disposable effect-free bundle.
   Report which checks ran, which are outstanding, and what would be
   required for authorized submission.

When the workflow needs a model to read or change a repository, use the
agent activity, one headless call per activity: `centurion.agent@1` runs
Claude Code, and `centurion.agent@2`, which the workflow library calls, runs
Claude Code or Codex, so one run may mix the two. The
[Lua reference](references/lua.md#the-agent-activity)
has its input and result. It is read-only by default (`Read`, `Grep`,
`Glob`); `Bash` is refused, and `Edit` and `Write` are opt-in per call and
must be in the bundle's `agent.run` grant. A version 2 call with
`commands = true` runs commands inside the vendor's sandbox with the network
off: for Claude, only the argv prefixes the grant lists (such as
`make test`); for Codex, any command its sandbox permits. Decide on the
outcome in the result, never retry it, and keep secrets out of prompts,
which stay in the history. Declare the grant and its limits as the
[validation reference](references/validation.md#grant-the-agent-activity)
says (for two vendors and commands,
[its version 2 grant](references/validation.md#grant-two-vendors-and-commands)),
and check the candidate with the fake `claude` and the fake `codex`, never a
real one. The [agent-answer example](examples/agent-answer/main.lua) is a
starting point, and the [build-then-review example](examples/build-then-review/main.lua)
grants both vendors: Claude builds and runs `make test`, then Codex reviews.
For a model that answers from files it asks for, with no tool of the vendor's
own, use `wf.tool_loop` with `wf.tools.read_file`, as the
[read-and-answer example](examples/read-and-answer/main.lua) and the
[Lua reference](references/lua.md#model-turns-and-tools) show. For two vendors in one loop with no tool of their own (one drafts, the other
checks, the first revises), the [diff-summary example](examples/diff-summary/main.lua) is the model. It also checks in code what the
answer must hold, and sends the answer back a bounded number of times. Ship an eval beside a loop, as those two
do ([`main_eval.lua`](examples/diff-summary/main_eval.lua) and the [Lua reference](references/lua.md#evals)). `centurion eval`
allows the folders and programs the eval's grants name with `--allow-folder` and `--allow-program`, or asks the person
at a terminal before the first case. Pass those flags only for a trial's own folders and fake programs; anything of
the person's is theirs to allow. For fan-out (several calls at once, then a join), use the workflow library:
`require("centurion.workflow")` with `parallel` and `phase`, as the
[Lua reference](references/lua.md#the-workflow-library) and the
[review example](examples/review/main.lua) show. Install its child bundle,
[`library/agent-call`](library/agent-call/bundle.json), beside the workflow.
A Claude Code workflow script (JavaScript) becomes a bundle with the translator,
[`translate/js2lua.py`](translate/js2lua.py) (Python, standard library only: it needs `python3` and nothing else); its [translation reference](references/translation.md)
lists what translates, what must be ported by hand and what changes meaning. A call runs on Codex
through a literal `vendor: "codex"` option or `--default-vendor codex`, and `Bash` becomes commands under the grant
only with `--command-prefix`. `--run` installs the translation and runs it with the delivery profile under a run
cost ceiling (`--max-run-usd`, default 5 USD) at the first free or unchanged bundle version, a Codex call's literal schema is made
strict or refused when translating. A run that needs a folder or program the person has not listed waits for
their approval (`centurion gate approve`, typed at their terminal; never approve it or edit the list for them), `--allow-model VENDOR=MODEL` widens the grant's models, and `--catalogue DIR` translates a whole folder of scripts and counts
what does not translate. Review the translator's `meaning_changes` with the
grant before you install the bundle, and never give `Edit`, `Write` or commands to a call that reads another agent's
output.

Checklist for agent calls in a bundle:

- Use `require("centurion.workflow")` for agent calls, not a direct
  `workflow.activity` call, unless the call needs the raw reply.
- `wf.agent(prompt, opts)` returns `answer, reply` (the reply's `cost_usd` is the
  recorded cost, absent for Codex; `reply.vendor` and `reply.commands` say
  who ran it and what it ran), or `nil` and the reply when the outcome is not
  `completed`; test for `nil`.
- `opts.vendor` is `"claude"` (the default) or `"codex"`; a Codex call names
  its `model` (or the bundle sets one with `wf.defaults`), passes no
  `max_budget_usd`, and its `schema` keeps to the strict subset. Give
  `commands = true` only to a call whose prompt you wrote.
- `wf.parallel(thunks)` takes thunks that return a prompt and options, reads
  to `results.n` with nil slots, and returns `failures` and `costs` (`costs.total`); its items are
  read-only or write disjoint paths.
- Count the calls against the tree-wide 16, and check with the checks in
  [library bundles](references/validation.md#check-a-bundle-that-uses-the-workflow-library).
- `wf.ask(name, summary, {choices = list})` asks for information and returns
  `value, answer`; its answer approves nothing.
- `wf.gate(name, summary)` stops for a person and returns `approved, answer`;
  any answer that is not an approval rejects. It records the gate in Centurion's
  store, so the bundle needs `store.put` for `gate` and `gate_settlement` and
  `store.read` for `gate_answer` and `steering_note`, and must be installed from
  a file (a script run cannot gate). It is sequential only, allowed in
  child runs, has no expiry, and needs a run deadline that covers the human
  wait (the default 30 minutes is absolute). `wf.steering()` returns the notes
  sent to the run, read from the store; the root run drains it between stages. A
  person answers with `centurion gate approve|reject` and steers with
  `centurion steer`; you and any skill that watches a run never do.
  Details and checks:
  [Lua reference](references/lua.md#gates-and-steering),
  [validation](references/validation.md#check-a-bundle-that-uses-gates-and-steering).

- `wf.changes(label)` returns a read-only snapshot of what the agents
  changed in the run's worktree (files, counts and a capped diff that includes new
  files), or `nil` and a reply, and records it in Centurion's store, where
  `centurion workspace history` reads it. Call it before each gate so the person who answers
  sees what changed. It needs a `workspace.changes` grant beside `agent.run`, is
  sequential only, and its text is untrusted.
  [Lua reference](references/lua.md#the-workspace-snapshot),
  [validation](references/validation.md#check-a-bundle-that-calls-wfchanges).
- The [hold-for-review example](examples/hold-for-review/main.lua)
  uses `wf.changes`, `wf.gate` and `wf.steering` together. Start a run that waits
  for a person with `centurion delivery start`
  ([Lua reference](references/lua.md#start-a-long-run-with-centurion-delivery-start)).

Read [bundle and runtime checks](references/validation.md) for the local
commands, versioning rules, and live admission boundary. Return the paths
to the bundle, spec snapshot, and handoff plus the check results. Submission
is a separate operator or orchestration step.
