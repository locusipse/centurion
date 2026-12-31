# Bundle and runtime checks

## Use the target build

Read the target's [engine pin](https://github.com/locusipse/centurion/blob/main/docs/engine.md)
and use that engine revision's `docs/cli.md` for manifest fields and host
surfaces. Check `centurion version` and `centurion script check --help` on
the actual executable. Select the least host surface that supplies the
required calls. Check the target host's registered activities and their
versions, input and output types, grants, and retry semantics. Test fixture
activities belong to their test host.

A bundle starts with `bundle.json` (`"schema_version": 2`, whose fields are in [the manifest guide](https://github.com/locusipse/centurion/blob/main/docs/guides/bundle-manifest.md); `centurion workflow rehearse` checks its lists) and a Lua entry file. Use a new version
when any installed bundle input changes. Child bundle definitions must be
available to the target runtime. For child calls and runnable examples, see the [Lua authoring reference](lua.md).

A bundle may also live in a workflow folder that `config.toml` lists, and then
starts by a prefixed name such as `acme/extract`
([workflow folders](https://github.com/locusipse/centurion/blob/main/docs/guides/workflow-folders.md)).
Its `name` stays unprefixed, and a changed file still needs a new version.

## Describe the bundle and rehearse it

The manifest says what the workflow is, so a person or a model can choose it,
and the engine holds its runs to it. Write every field; `rehearse` and an
install from a folder refuse a `TODO`. Claim only what the Lua and the grants make true.

| Field | Write |
|---|---|
| `purpose`, `requires` | One sentence of what it does; what must be true before a start |
| `output_contract` | The shape of the result, which is always an object. A workflow that ends in `wf.finish(value)` has `{"required": {"result": {"type": "object", "fields": {"required": {...}}}, "logs": "array"}}`. Require only what every completed run holds |
| `needs`, `pools`, `options` | The grants; the most a step takes of a pool; settings with defaults and bounds, read from the input's `options` |
| `steps`, `gates` | Each activity or child key and gate name (`*` matches any characters, `repeats` also `id-<anything>`); a step's `kind` is `exec`, `model`, `activity`, `gate` or `child`; a gate has `kind` `approval` or `question` and what it `shows` |
| `children` | Every bundle a run starts, as `name@version`; `wf.parallel` starts `centurion-agent-call@5`, or `@6` with an isolated item |
| `effects`, `slots` | `{"writes": [...], "never": [...]}`; `[]` |

A list that may be empty has to be a list in Lua too: build it with
`json.array({})`, or an empty one is refused as an object.

Put `rehearsal.json` beside `bundle.json`, with cases that reach every end and
branch of the Lua, and run
`centurion workflow rehearse BUNDLE_DIRECTORY --with "$SKILL/library"`. It
runs no program and no model. It fails on a step, gate or child that the
manifest does not list, and on a case that leaves a scripted answer unused; fix
those, and add a case for each `not reached` line. Give each case that ends
`failed` the `code` it ends with.
The case format is in
[the manifest guide](https://github.com/locusipse/centurion/blob/main/docs/guides/bundle-manifest.md).

`centurion workflow check BUNDLE_DIRECTORY` says whether a tool the bundle uses
is gone, changed or about to go ([the guide](https://github.com/locusipse/centurion/blob/main/docs/guides/tool-changes.md)).
It reads text and runs nothing.

A manifest of the earlier form (`grants`, `schema_version` 1) is rewritten by
`centurion workflow convert BUNDLE_DIRECTORY --with "$SKILL/library"`. Write the
cases first, then fill each `TODO` and each gate's `shows` from the Lua.

A bundle may bring the Lua of its own steps under `activities`, with
`engine_version` `lua-5.5-v15` or later; the engine's command reference gives
the form. Centurion's limits for them today:

- A step calls what its run was granted, but not `agent.run`, `turn.call` or
  `git.publish` (`not_in_bundle_step`). Call models and publish from the
  workflow.
- `rehearse` runs a step that calls no capability, so give cases that try its
  rule. It answers a step that mentions `capability`; script its answer under
  the step's activity key.
- `script check` of a step's file only parses it.

A start's input can fill a grant with `{"from_input": "<field>"}`, a field the
input contract requires, only where the approval question shows the value: the
programs and folders a grant names. A list (`array`) is taken only as the whole
`programs` of `process.exec`, and fixed programs can't be mixed into it. An
environment variable's name, a tool, a model, a branch or a later word of a
command can't come from the input.
An approval holds wherever the workflow names the file or folder, so a blank for
a program stands only where no other place names a program, and a blank for a
folder that is written in only where no other input or written folder has
another use. Otherwise write the value in the manifest, or make two workflows.

## Check in a disposable database

Start with `centurion script check ENTRY --engine-version VERSION --input JSON`.
It checks the first decision against an empty history. For dependent branches
and joins, use supported fakes or an effect-free fixture and inspect the full
run history in a fresh local database. The command sequence is:

```text
centurion --database DB db migrate
centurion --database DB bundle install BUNDLE_DIRECTORY
centurion --database DB run start NAME@VERSION --input JSON --wait --timeout 10 --local
centurion --database DB run history RUN_ID
```

Use a new database path and unique bundle names for testing. Inspect the
terminal workflow result and the history. A successful bundle install or
first-decision check covers only that part of qualification.

## Grant the agent activity

A bundle that calls the agent activity declares the `agent.run` capability
in its manifest `needs`, with closed limits. The limits below are version
1's, for Claude Code alone; a grant for Codex or commands is written in
version 2's shape ([below](#grant-two-vendors-and-commands);
[example](../examples/agent-answer/bundle.json)):

```json
"needs": [
  {
    "capability": "agent.run",
    "limits": {
      "repository": "/abs/path/to/repository",
      "vendors": ["claude"],
      "models": ["haiku"],
      "efforts": ["low"],
      "tools": ["Read", "Grep", "Glob"],
      "max_budget_usd": 0.5,
      "max_deadline_ms": 300000
    }
  }
]
```

| Limit | Rule |
|---|---|
| `repository` | Absolute, normalized, equal to its realpath (no symlink in it), and a non-bare git work tree. The repository's operator supplies it; the example holds a placeholder to replace. |
| `vendors` | `["claude"]`; version 2 adds `"codex"`. |
| `models`, `efforts` | 1 to 16 models; efforts from `low`, `medium`, `high`, `xhigh`, `max`. A call must name one of each. |
| `tools` | A subset of `Read`, `Grep`, `Glob`, `Edit`, `Write`. Grant the least: `Edit` and `Write` let a call change the worktree. `Bash` and the rest are refused; commands are granted with `commands` in version 2. |
| `max_budget_usd` | Above 0, at most 20, per call. |
| `max_deadline_ms` | 1,000 to 1,500,000, per call. |

Choose limits that are no wider than the spec's approved scope and report
them in the handoff. A grant outside these rules fails the run at its start
with `grant_refused`, and a call outside the grant fails with
`agent_input_refused`.

Admission is by origin: a call is admitted only when the workflow that makes
it and the run whose start fixed the grants both come from an installed
bundle, so run the workflow through `bundle install` and `run start`, never
`script run`. A script run that holds the grant starts and then fails at its
first call with `agent_admission_refused`. Installing a bundle is a local
command and proves where a workflow came from, not that anyone reviewed it.
`script check` still checks a script's first decision, but it cannot exercise
a call.

Which capabilities refuse a script run: `agent.run`, `turn.call`,
`workspace.read`, `workspace.changes`, `store.put`, `store.read`,
`store.document`, `spec.review`, `git.publish` and `process.exec` do, each with its own
admission code (`exec_admission_refused` for `process.exec`, so a check or
commit loop must be an installed bundle too). `clock` does not: it reads the
time, changes nothing and reads no file, so a script run that holds its grant
is served as an installed bundle's run is. `session.run` checks no origin
either, and only the host's controlled session workflow holds its grant.

The refusal codes, none retryable: `agent_input_refused` (the input is
malformed or outside the grant), `agent_admission_refused` (not an installed
bundle), `capability_not_granted` (the manifest has no `agent.run` grant) and
`effect_outcome_unknown` (an earlier call may have launched Claude, and it is
not launched again). Failures of the call itself, such as a denied tool or a
missing repository, are not errors but outcomes in the result
([the activity's result](lua.md#the-agent-activity)).

The target host's budgets bound the whole run, and the command line cannot
raise them: 16 attempts per root run, no new attempt after 30 minutes, 1 MiB
of results. The prompt and the answer stay in the history and the effect log.
Report the number of calls, each call's budget and deadline, and the
repository in the handoff, and treat the cost estimate as the sum of the
`max_budget_usd` of the calls.

Check the candidate with the fake `claude`, never a real one: set
`CENTURION_CLAUDE` to the repository's `src/host/testdata/fake-claude` and
`CENTURION_WORKTREES` to a directory in the disposable trial, and use a
temporary git repository as the grant's `repository`. The fake picks its
answer by a marker in the prompt (see the script's header), so a candidate's
success and failure paths can be exercised without a model. A Codex call is
checked the same way with `CENTURION_CODEX` set to
`src/host/testdata/fake-codex`. A live call is the operator's decision.

### Grant two vendors and commands

A version 2 grant names the vendors a bundle may call, keys `models` and
`efforts` by vendor, and may add `commands` and a Codex token ceiling
([example](../examples/build-then-review/bundle.json)):

```json
"limits": {
  "repository": "/abs/path/to/repository",
  "vendors": ["claude", "codex"],
  "models": { "claude": ["sonnet"], "codex": ["gpt-6.2-astra"] },
  "efforts": { "claude": ["medium"], "codex": ["high"] },
  "tools": ["Read", "Grep", "Glob", "Edit", "Write"],
  "max_budget_usd": 3,
  "max_deadline_ms": 900000,
  "commands": { "claude": { "prefixes": [["make", "test"]], "max_command_ms": 300000 } },
  "max_run_tokens": { "codex": 2000000 }
}
```

| Limit | Rule |
|---|---|
| `vendors` | `claude`, `codex` or both. Every vendor-keyed entry below names only granted vendors, or the grant is `grant_refused`. |
| `models`, `efforts` | Objects keyed by vendor, 1 to 16 models and the efforts of the previous table for each. A model granted only for one vendor is refused on the other's calls. |
| `max_budget_usd` | Claude's per-call budget, as before; a grant without `claude` has none. Codex reports no dollars. |
| `commands.claude` | `prefixes`: 1 to 32 argv prefixes of 1 to 8 tokens, each token 1 to 128 characters of `A-Z a-z 0-9 . _ / = : @ + -` (no space, `;` or glob). Optional `max_command_ms`, 1,000 to 1,500,000. |
| `commands.codex` | `{"any_in_sandbox": true}`, the only form: any command Codex's permission profile permits (its worktree and its own temporary directory writable, the repository's git directory read-only, the standard tool folders `/usr`, `/opt/homebrew`, `/usr/local` and `/Library/Developer/CommandLineTools` readable, and nothing else on the disk beyond `:minimal`'s system paths); Codex cannot limit commands to prefixes, so the result of a call with commands says `commands_sandbox_only`. A Codex call with `Edit`, `Write` or `commands` needs it. |
| `max_run_tokens` | `{"codex": N}`, 1 to 1,000,000,000 tokens, cached input included, across the root run's Codex calls; each launch is checked against the finished calls, so a `parallel` can pass it by the calls already live. |
| `isolated_worktrees` | 0 to 64: how many worktrees of their own the root run's calls with `isolation = "worktree"` may make (`centurion.agent@3`); a grant with it is version 3's. Without it, or at 0, an isolated call is `agent_input_refused`; past it, too. Each kept worktree stays on disk until the operator removes it. |
| `read_dirs` | 1 to 8 unique absolute, normalized directories, none inside the repository and none holding it; a grant with it is version 3's. Each call may read them and never write them: Claude with `--add-dir` (`Edit(//DIR/**)` denied, and in the sandbox's `denyWrite` for a call with commands), Codex as `read` entries of its permission profile. Before a call starts each must exist and be named by its real path, apart from the worktrees, the evidence and the state stores, or the call is `agent_input_refused`, for either vendor. |

Every command runs with the network off, and no key turns it on. Grant
`commands` only for the calls that need them, and the fewest prefixes. The
prefixes state intent and catch mistakes; they are not a boundary, because
an agent that can edit the repository can change what `make test` runs. In the handoff, list each vendor's calls, the prefixes, the Codex
token ceiling, and which calls write.

A version 1 grant (`vendors` `["claude"]` with flat `models` and `efforts`)
stays valid: it is read as version 2's with both lists keyed `claude`, no
commands and no Codex. A bundle with it that adds a Codex call is refused
`agent_input_refused` at that call.

## Grant model turns and file reads

A bundle that calls `wf.model` or `wf.tool_loop` holds a `turn.call` grant;
one that reads files holds `workspace.read`. The
[read-and-answer example](../examples/read-and-answer/bundle.json) holds both:

```json
{"capability": "turn.call", "limits": {
  "vendors": ["claude", "codex"],
  "models": {"claude": ["sonnet"], "codex": ["gpt-6.2-astra"]},
  "efforts": {"claude": ["low"], "codex": ["low"]},
  "max_budget_usd": 0.5, "max_deadline_ms": 300000,
  "max_run_tokens": {"codex": 200000}}},
{"capability": "workspace.read", "limits": {
  "repository": "/absolute/repository", "max_read_bytes": 65536}}
```

`turn.call` takes the version 2 agent grant's vendor, model, effort, budget,
deadline and Codex token limits, and no `repository`, `tools` or `commands`:
a turn has no tool of the vendor's own and runs in an empty directory.
`workspace.read` names one absolute repository; `max_read_bytes` (at most
262144) and `max_result_bytes` are optional. Both admit only a run of a bundle
installed from a file. For the `anthropic` vendor the grant lists `"anthropic"` in `vendors` with full
model ids and its efforts, such as
`"models": {"anthropic": ["claude-opus-5-5"]}, "efforts": {"anthropic": ["low"]}`;
`max_budget_usd` bounds each turn's optional budget and `max_run_tokens`
does not apply. The key comes from `ANTHROPIC_API_KEY` where `centurion` or
`centuriond` runs, never from the bundle. Check the loop against the fake `claude`, whose
`@turn:` scenarios answer, ask for reads and misbehave; never a real one
without the user's go-ahead.

## Check a bundle that uses the workflow library

A bundle that calls `require("centurion.workflow")` (the
[library](lua.md#the-workflow-library))
keeps every rule of the previous section and adds these:

- **Engine version.** `engine_version` is `lua-5.5-v11`; the library needs
  it.
- **Grant covers the call limits.** A call that names no model, effort,
  budget or deadline uses the library defaults: model `haiku`, effort `low`,
  `max_budget_usd` 1 and `deadline_ms` 600000. The `agent.run` grant must
  hold all four (`models` with `haiku`, `efforts` with `low`,
  `max_budget_usd` of at least 1, `max_deadline_ms` of at least 600000), or
  every call passes values inside the grant. A call outside the grant fails
  the run with `agent_input_refused`. These defaults are Claude's: a Codex
  call names its model, or the bundle sets one with `wf.defaults`, and passes
  no `max_budget_usd`.
- **Child bundle installed.** `wf.parallel` needs
  [`centurion-agent-call@5`](../library/agent-call/bundle.json) installed in
  the same database, beside the bundle:
  `centurion --database DB bundle install "$SKILL/library/agent-call"` (the skill's directory, as the
  [skill](../SKILL.md) defines `$SKILL`). Without it
  the run fails with `parallel_child_failed` and the child status `refused`.
  A `parallel` with an item that has `isolation = "worktree"` needs
  `centurion-agent-call@6` ([`library/agent-call-v3`](../library/agent-call-v3/bundle.json)) too.
- **Check with the fakes, and nothing else.** Run `bundle install` and
  `run start NAME@VERSION --wait --local` with `CENTURION_CLAUDE` set to
  `src/host/testdata/fake-claude`, and `CENTURION_CODEX` set to
  `src/host/testdata/fake-codex` when a call names Codex, as in the previous
  section. Never use `script run`: `agent.run` admission refuses a generated origin, and
  the first call fails with `agent_admission_refused`, and a `process.exec`
  call with `exec_admission_refused`. Never check against a
  real `claude` or `codex`. A start whose `needs` name a folder or program
  waits for a typed `yes` first; check in a throwaway `CENTURION_HOME` whose
  `config.toml` lists the trial's own folders and programs
  ([folders and programs](https://github.com/locusipse/centurion/blob/main/docs/guides/grants.md)).
- **Tree-wide bounds.** The engine bounds the run and its children together,
  and the library counts none of it: 16 calls (each `agent` call and each
  `parallel` item is one), 4 live at once, a 30-minute run deadline (about
  two sequential default calls), 1 MiB of results (an item costs its reply
  plus its child value), 1 MiB of inputs and 64 owned children. Count the
  calls of the whole script against 16, and report the count in the handoff.
  Raising a bound is a host decision, not the bundle's.
- **Parallel is read-only.** Every child shares the root run's one worktree.
  A `parallel` call grants and uses only read tools, or its items write
  disjoint paths. Keep build and fix rounds sequential.
- **Prompts carry paths, not contents.** The inputs are bounded and stay in
  the history, so name a file by its path and let the call read it.
- **Read results to `n`.** A `parallel` result has `results.n` slots, and a
  slot is `nil` when that call's outcome was not `completed`. Loop
  `for i = 1, results.n`, never `ipairs` or `#`, and read `failures`
  (`{index, outcome, reason}`) for the reasons. `wf.agent` returns `nil` and
  the reply for a non-completed outcome, so check for `nil` and end with
  `wf.fail(code, message)` when the step is required.
- **Later calls that use earlier output keep read-only tools.** A prompt that
  includes an earlier call's answer can carry injected text, so such a call
  does not get `Edit` or `Write`.
- **Exercise the failure paths.** With the fake `claude`'s markers, run a
  partial failure (some slots `nil`), a call whose outcome is not
  `completed`, and a missing child bundle. Expect `workflow.fail` codes from
  the library (`invalid_options`, `unsupported_option`, `agent_in_thunk`,
  `gate_in_thunk`, `invalid_gate`, `steering_in_thunk`, `invalid_steering`,
  `changes_in_thunk`, `invalid_changes`,
  `parallel_child_failed`) in the run's recorded error with the logs. An
  engine limit, such as `resource_exhausted` at the 17th call, ends the run
  with the engine's own error and no library logs; with `parallel` it
  arrives as `parallel_child_failed`.

## Check a bundle that uses gates and steering

A bundle that calls `wf.gate` or `wf.steering`
([Lua reference](lua.md#gates-and-steering))
keeps the rules above and adds these:

- **Declare the store grants.** A bundle that gates holds `store.put`
  (`gate`, `gate_settlement`) and `store.read` (`gate_answer`, `steering_note`);
  a child that gates is given both capabilities by its parent's `needs` list.
  Without them the run ends `store_unavailable` at the first gate. Install the
  bundle from a file, not as a script.
- **Sequential only.** Neither call runs inside a `parallel` thunk
  (`gate_in_thunk`, `steering_in_thunk`). Gates are allowed in child runs, and
  steering is drained by the root run, between stages.
- **Run it to the gate.** With the fake `claude`, and the folders and programs
  listed (else the first gate met is `grants`, before any step),
  `run start ... --wait --local` returns with the run `waiting_user`. List the gates with
  `centurion --json gate list RUN`, answer one with `centurion gate approve ID`
  or `centurion gate reject ID --reason '...'`, and run the run again. Exercise
  an approval, a reject with a reason (which the workflow reads from the store)
  and, through `interaction answer`, a text that is neither, which must reject
  and has no reason. A stale id for a settled gate is refused.
- **No expiry, and a deadline that covers the wait.** The library sets no
  expiry. The run deadline is absolute and the next activity after a gate ends
  the run with `run_deadline_exceeded` if it has passed, so state the
  `run_deadline_ms` the workflow needs in the handoff. The default is 30
  minutes.
- **Read `by_claimed` as a claim.** It is not the actor.
- **Check steering with the command.** `centurion steer RUN 'a note'` while the
  run waits at a gate, then answer the gate: the next `wf.steering()` returns the note, and one sent after the call
  waits for the next. The note is in Centurion's store and the run's history holds its id; a raw `run signal` with
  text is skipped, so test with the command.

## Check a bundle that calls `wf.changes`

A bundle that calls `wf.changes`
([Lua reference](lua.md#the-workspace-snapshot))
keeps the rules above and adds these:

- **Declare the grant.** The manifest needs `workspace.changes` with
  `{"repository": "..."}`, the same repository as `agent.run`. Without it the
  call fails with `capability_not_granted`; a script run fails with
  `workspace_admission_refused`.
- **Call it before each gate, and read `truncated`.** The diff holds at most
  32 KiB and the list 256 files.
- **Handle `nil, err`.** `no_worktree` before the first agent call and
  `git_failed` are values.
- **Run it with the fake `claude`.** Its `edit-files` marker appends to
  `NOTES.md` and creates `NEW.txt` and an ignored `build.log` in the worktree:
  the snapshot lists the first two and never the third. The store is the record:
  `centurion workspace history RUN --json` shows the snapshot (base commit, head,
  files and diff), `run effects RUN` shows the call with a reference
  (`{record, key, sha256}`) and not the files, and `run replay RUN` stays
  consistent after the worktree changes. A call that finds no worktree
  (`no_worktree`) records nothing, so `workspace history` exits 1 for it.

## Hand off for submission

Preserve the authored Lua, manifest, spec snapshot, acceptance checks, and
check results. Ordinary bundle installation covers engine definitions. Its
current manifest schema has `needs`, but no generic submission attachment or
budget fields. Carry the artifact paths, scope and budget in the handoff to
the submitter, and the grants and their limits as the bundle declares them.

The live admission requirements include sandbox validation, a fake dry run, a cost estimate, policy ceilings,
and a done check. Report unavailable gates as blockers for live submission.
`session.run` is reserved for Centurion's trusted session workflow.
Use the Colours replay preflight
when authoring the ordered or parallel Colours fixture.
Author bundle manifests without `session.run` grants and keep the root input,
spec and acceptance checks in the handoff. The operator can then use
the reviewed Colours command
with the approved package digest, cost estimate, budget and prepared guests.
A `process.exec` grant is the counterpart: a manifest may carry one, under
the rules in [the next section](#grant-processexec-for-centurioncheck1), and
it never reaches Claude or Codex.

Use the same selected Codex profile for preflight and reviewed execution.
The host defaults to `codex-interactive`. Select `codex-exec` for headless
end-to-end scenario runs. The approved request is supplied by the host and the
workflow passes it through unchanged.

## Grant `process.exec` for `centurion.check@1`

A bundle whose workflow calls `centurion.check@1` (see the
[Lua reference](lua.md#run-a-build-or-test-with-centurioncheck1)) declares one
`process.exec` grant in `bundle.json`. A bundle without the grant fails the
attempt with `capability_not_granted`. Only an installed bundle may hold it: a
`script run` that grants `process.exec` fails at the first call with
`exec_admission_refused`.

```json
"needs": [
  {
    "capability": "process.exec",
    "limits": {
      "worktree": "/abs/wt",
      "programs": ["/usr/bin/make"],
      "env": {"allow": ["CC"], "pass": ["PATH"], "secret": ["NPM_TOKEN"]},
      "max_deadline_ms": 600000,
      "max_output_bytes": 1048576
    }
  }
]
```

| Limit | Rule |
|---|---|
| `worktree` | Required. An absolute path to an existing directory, resolved on every call, never a filesystem root. A string, or the closed object `{"root_run": true, "repository": "/abs/repo"}` for the run's own worktree (see the rules below). |
| `programs` | Required, 1 to 64 entries: absolute paths to existing executables, or scripts of the folder a command runs in, `<label>:./<path>`, which need not exist yet ([the grants guide](https://github.com/locusipse/centurion/blob/main/docs/guides/grants.md#scripts-of-the-folder)). |
| `env.allow` | Names the workflow's input may set. |
| `env.pass` | Names copied from Centurion's own environment when set. There are no default variables but two that every call gets and no grant may name: `HOME`, the root run's own empty directory beside its worktree (mode 0700, kept between the run's calls, never the operator's home), and `GIT_CONFIG_NOSYSTEM=1`. Naming either in `allow`, `pass` or `secret` is refused: `HOME is the run's own; remove it from env.pass`. List `PATH`, `TMPDIR` and the like when the build needs them. |
| `env.secret` | Optional. Names that are a subset of `pass` and disjoint from `allow`. Their values, at least 8 bytes each, are scrubbed from both streams as `[redacted:NAME]`. Input never sets a secret. |
| `max_deadline_ms` | Required, 1 to 86400000. |
| `max_output_bytes` | Required, 1 to 4194304, per stream, measured on the encoded text. |

`env` and each of its keys are optional. Unknown keys are refused.
The grant is checked when a root run starts and again on every call. A grant
is refused with `invalid_grant` (at start, the run fails with
`grant_refused`) when:

- a limit is missing, out of range, of the wrong type or unknown;
- the worktree is missing, is not a directory, is relative, is a filesystem
  root or is an object other than the closed root-run form;
- a program is neither an absolute path nor a script entry, an absolute path
  does not exist or is not an executable file, or the list is empty, has more
  than 64 entries or lists a program twice;
- any path component of a program, or of its `realpath`, is `claude`, `codex`,
  `claude-code`, `@anthropic-ai` or `@openai` (case-insensitive), or either
  basename starts with `claude-` or `codex-`;
- a name in `allow`, `pass` or `secret` matches `ANTHROPIC_*`, `CLAUDE_*`,
  `OPENAI_*` or `CODEX_*`;
- a name in `allow`, `pass` or `secret` is `HOME` or `GIT_CONFIG_NOSYSTEM`, which every call sets itself
  (`HOME is the run's own; remove it from env.pass`);
- a name is not an environment variable name or is listed twice in one list;
- `allow` and `pass` overlap, `secret` is not a subset of `pass`, or `secret`
  overlaps `allow`;
- a secret's value in Centurion's environment is shorter than 8 bytes (this
  one fails the call, not the start).

A call is refused with `program_not_granted` when `argv[0]` is not an exact
entry or the basename of exactly one absolute entry (a bare name that matches
several entries is refused too, and a script is named by its whole entry),
`script_missing`, `script_outside_folder` or `script_not_executable` for a
script entry, `output_over_ceiling` when `output_bytes` exceeds
`max_output_bytes`, `folder_in_use` or `folder_lock_failed` when a call with
`hold_folder` cannot hold its working directory, `folder_replaced` when that
directory was removed or replaced while it waited, `cwd_outside_worktree` when `cwd` is absolute or
leaves the worktree by `..` or a symlink, `env_not_granted` for an input
variable outside `allow`, `deadline_over_ceiling` when `deadline_ms`
exceeds `max_deadline_ms`, and `worktree_missing` or `worktree_mismatch` with
the root-run form of `worktree` (below).

Rules for the author and the reviewer:

- **A granted command is trusted with the host.** It runs with Centurion's
  user, toolchains, network and file system. `process.exec` is not a
  sandbox, and the worktree is the command's starting directory, not a
  boundary it cannot leave. Grant the narrowest program list the checks need.
  A granted interpreter such as `sh`, `node` or `python` can run anything.
- **Every listed program is declared safe to repeat.** `centurion.check@1`
  passes `again = true`, so a bundle that grants `process.exec` and calls it
  states that each listed program may run twice (a retry, or a cancelled
  check). Do not list a program that must never repeat, such as a deploy.
- **`git` is for `centurion.commit@1` only.** A bundle that commits lists `git`
  (an absolute path) in `programs`, with the root-run worktree. Nothing else
  may call it: `centurion.check@1` passes `again = true` and so declares every
  listed program safe to repeat, and a workflow reaches git only through
  `centurion.commit@1`, which fixes the arguments (no fetch, push or remote), runs
  with hooks and the file-system monitor off and commits once. The engine does
  not stop a workflow from calling `git` through `centurion.check@1`; a reviewer
  rejects one that does. `git add -A` runs the repository's own filter drivers, so
  grant it only in a repository whose `.gitattributes` and config are trusted.
- **Never grant claude, codex or a credential variable.** Agents run through
  `session.run`, which a manifest does not grant (see above). The vendor
  rule is best effort: a renamed copy or a granted interpreter can still
  start one, so a reviewer rejects such a grant. Do not name `ANTHROPIC_*`,
  `CLAUDE_*`, `OPENAI_*` or `CODEX_*` variables, and do not put a secret in
  the input: the engine records input verbatim.
- **Do not pass the operator's tool configuration back in.** `process.exec`
  gives every command its own empty `HOME` so that git, `gh` and ssh find none
  of the operator's configuration. A grant that passes `XDG_CONFIG_HOME`,
  `GIT_CONFIG_GLOBAL`, `GIT_CONFIG_COUNT` or `GIT_CONFIG_KEY_*`,
  `GIT_SSH_COMMAND`, `GH_CONFIG_DIR` or `SSH_AUTH_SOCK` hands the command that
  configuration or the agent again, and a reviewer rejects it.
- **Grants are reviewed before admission.** Put the full `process.exec` block
  in the handoff, with the reason for each program, environment name and
  ceiling. The operator reviews it before the run is admitted.
- **The worktree is a path the operator fixes, or the run's own.** The
  string form names one directory; the example uses a placeholder path that
  the operator replaces. Do not invent a path. To check what an agent edited
  in the run's worktree, use the object form
  `"worktree": {"root_run": true, "repository": "/abs/repo"}` with the same
  repository the bundle's `agent.run` grant names. It has exactly those two
  keys, and a grant has one `worktree`, string or object. Each call resolves
  the calling root run's worktree and refuses it unless it is a linked work
  tree of that repository: `worktree_missing` before the run's first agent
  call (so check after one), `worktree_mismatch` for anything else, neither
  retryable. The start does not look for the worktree, which does not exist
  yet.
- **A process that calls `setsid` or double-forks escapes** the supervisor's
  process group and can outlive the call. Treat that as a limit of the
  runtime, not something a workflow can fix.

Check a candidate with the [check example](../examples/check/bundle.json): it
grants `/bin/sh` with a placeholder worktree and runs a build script and then
a test script. Copy it, set a real worktree, and run it as
[the Lua reference](lua.md#run-the-examples) shows. A run that completes with
`passed: true` shows the grant is admitted and the activity ran; a script
that exits nonzero ends the run with the workflow's own failure.
