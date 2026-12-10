# 0085 — The agent activity: headless Claude Code on any prompt in a run's worktree

- Status: accepted
- Date: 2026-12-08
- Author: Claude Code agent, workspace delivery chain piece a
- Accepted-by: the owner
- Accepted-on: 2026-12-08
- Ratification: independent
- Ratification-evidence: the owner's instruction of 2026-12-08 to accept it as written, defaults included, after [Centurion PR #83](https://github.com/locusipse/centurion/pull/83) proposed it

## Context

Piece a of the delivery chain asks for an agent activity: Claude Code
headless on any prompt in a run's workspace, with the model and effort chosen
per call, and an answer that matches a JSON schema when one is given
([PRD R69, R70](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain),
[roadmap, piece a](https://github.com/locusipse/products/blob/main/centurion/roadmap.md)).
The owner chose a local git worktree on the host over a Docker guest, and
Claude Code first, Codex later behind the same activity.

What exists, verified against the code at this commit (engine pin `a145a4e`):

- [ADR-0072](0072-whole-prompts-only-through-the-impulsor-capability.md): a
  whole prompt reaches a vendor's agent only through the impulsor-backed
  session capability.
- [ADR-0073](0073-bounded-impulsor-session-calls.md): the only path today is
  `centurion.session_run@1` over `session.run` v1. It has fixed task ids, a
  compile-time prompt table (`session_profile.cpp`) and a Docker guest argv.
  Its receipt carries no stdout. The general CLI refuses the grant
  (`host.cpp`). ADR-0073 says: "Before exposing the capability to arbitrary
  bundles, enforce the authorization and retry constraints at the host or
  engine boundary."
- [ADR-0081](0081-scoped-session-admission.md) and
  [ADR-0083](0083-reviewed-headless-colours.md) admit the Colours fixture
  only, through a Centurion-controlled path.

Three facts about the engine decide the route.

1. **The general `centurion` binary cannot host a native session-style
   handler.** `session_activity` needs a runtime pointer for `effects()`,
   `workflows()` and `attempt_calls_for()`. The engine's commands open the
   runtime per invocation from the base options and apply `--database` there,
   so `make_extensions` never sees the runtime. The route that works is
   [engine ADR-0031](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0031-lua-activities-over-capabilities.md):
   a host-registered Lua activity (effect class idempotent) whose code calls a
   host capability. `capability.call` follows the engine's `once` and
   `unclear` rules.
2. **A capability sees too little of the call.** `capability_context` carries
   the run, activity, attempt, position, cancellation and deadline. Without a
   change it cannot name the root run (one worktree per root run needs it) nor
   tell a bundle from a script (admission needs it). The grant policy sees
   only the principal and the requested grants.
3. **The run budget is fixed for the CLI.** The defaults are an activity
   concurrency of 4, an attempt ceiling of 16, an input budget of 1 MiB, a
   result budget of 1 MiB and a run deadline of 1,800,000 ms, after which no
   new attempt is admitted. The per-attempt reservation is the result budget
   divided by the concurrency, 256 KiB. The CLI has no flag to change them.

Definitions installed from a bundle carry origin `file`. Definitions of a
script run carry origin `generated`.

This ADR depends on an engine change and on a pin bump. It is not
implementable against the engine as pinned today.

## Decision

### 0. Engine prerequisite

[Engine ADR-0036](https://github.com/locusipse/centurion-engine/blob/feat/capability-caller-provenance/docs/adr/0036-calling-run-provenance-in-capability-context.md)
(proposed, on branch `feat/capability-caller-provenance`; this link becomes
the merged ADR when its PR lands) adds to `capability_context`:

- `root_run_id_`: the root of the run's tree.
- `caller_`: id, name, version, source digest and origin of the definition the
  run executes.
- `granted_by_`: the same, for the run whose start fixed the grants and their
  limits. A script cannot launder its grants through an installed bundle by a
  child or a started run.

This is generic call provenance. An application with no AI in it, such as
media-vault, could scope a resource per run tree or admit by origin, so it
passes the engine-boundary test. Centurion moves its engine pin in its own
change, after the engine PR merges, and implements nothing against these
fields before then. Until the pin moves, the pieces that need no engine
change (the contract module and the runner, written against an explicit scope
struct) can proceed.

### 1. The contract

Activity `centurion.agent@1` is registered with `register_lua_activity`.

- Effect class idempotent, as the engine requires for a Lua activity.
- `max_concurrent_attempts` 4. Required capability `agent.run`.
- Its whole source is host-owned:
  `return capability.call("agent.run", input, { unclear = "fail" })`. It
  never passes `fresh` or `again`.
- Capability `agent.run` v1 has the default rule `once` and the
  implementation label `agent.run/claude-headless@1`. Its recorded value
  equals the returned value, so the result is the same on replay.
- **At-most-once comes from the capability.** `once` with `unclear = "fail"`:
  a retry returns the memoized value; a call whose outcome is unclear fails
  with the engine's `effect_outcome_unknown` and never relaunches Claude.
  Workflow replay reads the activity result from history and never runs it
  again.
- The input, result and limits schemas are canonical JSON in source. Their
  SHA-256 values are the descriptor digests.
- Lua calls it with
  `workflow.activity(key, "centurion.agent@1", json.encode(input), opts)` on
  engine version `lua-5.5-v3` or later; v7 or later is recommended. An author
  sets no retry policy: refusals are not retryable, and a Lua resource retry
  returns the memoized call. `attempt_timeout_ms` should be `deadline_ms`
  plus 60,000.
- `session.run`, `centurion.session_run@1`, ADR-0073 and ADR-0081 are
  unchanged.

### 2. Input

A closed object. An unknown key is `agent_input_refused`.

| Field | Rule |
|---|---|
| `vendor` | Required. Only `"claude"` in v1. |
| `prompt` | Required. 1 to 65,536 UTF-8 bytes, no NUL. |
| `model` | Required. 1 to 64 characters of `[A-Za-z0-9._-]`. Must be in the grant's models. |
| `effort` | Required. One of `low`, `medium`, `high`, `xhigh`, `max`. Must be in the grant's efforts. |
| `tools` | Optional. Default `[Read, Grep, Glob]`. Unique, each in `{Read, Grep, Glob, Edit, Write}` and in the grant's tools. |
| `schema` | Optional JSON object, at most 16,384 bytes minified. Passed as `--json-schema=<minified>`. |
| `system` | Optional, at most 16,384 bytes, no NUL. Passed as `--append-system-prompt=<system>`. |
| `max_budget_usd` | Required. Greater than 0 and at most the grant's `max_budget_usd`. |
| `deadline_ms` | Required. An integer from 1,000 to the grant's `max_deadline_ms`. The call uses the smaller of it and the attempt's deadline. |

The whole minified input is at most 131,072 bytes. The run's cumulative input
budget is 1 MiB.

### 3. Result

An object of at most 98,304 bytes minified; the same value is recorded in the
effect log. It carries:

- `outcome`, one of `completed`, `blocked`, `vendor_failed`, `schema_unmet`,
  `invalid_stdout`, `output_limit`, `answer_limit`, `nonzero_exit`,
  `timed_out`, `cancelled`, `evidence_failure`, `launch_failure`;
- `vendor`, `implementation`;
- `workspace`: `path` and `base_commit` (40 hex), absent only on a
  `launch_failure` before the worktree exists;
- `answer` (outcome `completed`, no schema, at most 65,536 bytes) or
  `structured` (outcome `completed`, a schema was given, at most 65,536 bytes
  minified);
- `model`, `session_id`, `num_turns`, `duration_ms`, `usage` (input, output,
  cache read and cache write tokens), `cost_usd`;
- `permission_denials` (at most 32 entries, each a `tool_name`), `exit_code`;
- `reason` for a `launch_failure`: one of `profile_unavailable`,
  `claude_not_found`, `claude_version`, `worktree_failed`,
  `worktree_mismatch`, fixed host text of at most 256 bytes;
- `recording` and `recording_sha256` of the evidence cast, at most 32,768
  bytes.

The outcome is the first of these that applies:

1. `output_limit`: stdout over 1,048,576 bytes.
2. `invalid_stdout`: not one JSON result object, or an unknown type or
   subtype.
3. `blocked`: `permission_denials` is not empty.
4. `schema_unmet`: subtype `error_max_structured_output_retries`, or a schema
   was given and `structured_output` is missing.
5. `vendor_failed`: `is_error` is true, or subtype `error_during_execution`,
   `error_max_turns` or `error_max_budget_usd`.
6. `nonzero_exit`: the exit code is not 0 and none of the above applies.
7. `answer_limit`: the answer is over 65,536 bytes. No answer is returned.
8. `completed`: otherwise. `stop_reason` is ignored.

`credential_expires_at`, raw stdout, stderr, and the result text when a schema
was given are never copied. A non-`completed` outcome is a value, not an
activity failure: the workflow decides what to do.

The activity fails, not retryable, with `error_json`
`{"code": ..., "retryable": false}` for `agent_input_refused`,
`agent_admission_refused`, `capability_not_granted` (the engine) and
`effect_outcome_unknown` (the engine, an unclear `once` call).

### 4. Runner

- Each call runs one `claude -p` through `session_process::run` on the
  impulsor local host, as a direct argv with no shell. It runs on a dedicated
  per-call thread, as the Colours path does, so the Lua home executor is
  never blocked. The working directory is the run's worktree.
- Argv, in this order: `<claude> -p --input-format text --output-format json
  --model <m> --effort <e> --permission-mode dontAsk --permission-prompts none
  --restricted --strict-mcp-config --mcp-config {"mcpServers":{}}
  --setting-sources= --disable-slash-commands --no-session-persistence
  --max-budget-usd <n> --tools <comma-joined> --allowedTools <Tool(./**) per
  tool> [--append-system-prompt=<system>] [--json-schema=<schema>] --
  <prompt>`. A value that can begin with `-` uses the single-argv
  `--flag=value` form, and `--` comes before the prompt.
- Environment: `inherit_environment` false, then `HOME`, `USER`, `LOGNAME`,
  `LANG`, a fixed `PATH`, `TMPDIR` and `CLAUDE_CODE_SKIP_PROMPT_HISTORY=1`.
- The capability answers no prompt
  ([impulsor ADR-0002](https://github.com/locusipse/products/blob/main/impulsor/adrs/impulsor-0002-safety-rules.md)).
  `dontAsk` together with `--permission-prompts none` turns every would-be
  prompt into a denial, which the outcome `blocked` reports.
- Success means all of: exit 0, type `result`, subtype `success`, `is_error`
  false, empty `permission_denials`, and `structured_output` present when a
  schema was given.

### 5. Grants and admission

1. The bundle manifest declares `agent.run` with closed limits:

   ```json
   {
     "repository": "/abs/repo",
     "vendors": ["claude"],
     "models": ["haiku"],
     "efforts": ["low"],
     "tools": ["Read", "Grep", "Glob"],
     "max_budget_usd": 2,
     "max_deadline_ms": 1200000
   }
   ```

   `repository` is absolute, normalized, equal to its realpath, and a
   non-bare git work tree. `models` has 1 to 16 entries. `tools` is a subset
   of `{Read, Grep, Glob, Edit, Write}`; any other tool is `grant_refused`.
   `max_budget_usd` is greater than 0 and at most 20. `max_deadline_ms` is
   1,000 to 1,500,000.
2. Centurion's grant policy (`host.cpp`) checks the limits against this closed
   schema and the host ceilings at run start, and fails `grant_refused`
   otherwise. It still refuses `session.run` for an ordinary start.
3. **Admission by provenance.** Before launch, the capability requires both
   `caller_.origin` and `granted_by_.origin` to be `file`, an installed
   bundle. Otherwise it fails `agent_admission_refused`, not retryable. This
   is an allowlist of `file`; it does not merely deny `generated`. A script
   run that asks for `agent.run`, directly or through a child or a started
   bundle, starts and then fails at the call, before any launch.
4. Each call must lie within the grant: otherwise `agent_input_refused`
   before launch. The grant limits are visible only to the capability, so the
   capability does this validation.

Installing a bundle is a local, unauthenticated command. Origin `file`
proves provenance, not review. Whether to require a digest approval as in
ADR-0081, or a host allowlist of repository roots, is for the owner (point 2).

### 6. The worktree

- The capability cannot learn the `--database` path, so the worktree root is
  host-owned: `CENTURION_WORKTREES` (absolute) if set, else
  `$HOME/.local/state/centurion/worktrees`.
- The worktree path is `<root>/<root_run_id>`; the id is checked as a UUID.
  Under an `flock` on `<root>/<root_run_id>.lock`, the first call runs
  `git -c core.hooksPath=/dev/null -c core.symlinks=false -c
  core.fsmonitor=false -C <repo> worktree add --detach <path> HEAD` with an
  explicit environment. No repository hook runs on the host, and tracked
  symlinks check out as plain files. (ADR-0091 section 3, proposed, would drop
  `core.symlinks=false`: later git calls do not keep a `-c` setting, so they saw
  every tracked symlink as a type change.)
- Later calls in the tree, children included, reuse the worktree after
  checking that its git common directory equals the realpath of the
  repository's common directory. `base_commit` is recorded in the result.
- Nothing else is granted: no `--add-dir`. Removal is manual in v1. Evidence
  casts are kept under `<state>/centurion/evidence/<run_id>/<activity_id>.cast`.

### 7. Permissions

The default tools are Read, Grep and Glob. Edit and Write are opt-in per call
and must be in the grant. Bash, WebFetch, WebSearch, MCP and every other tool
are refused in v1. `--bare` is not used (it needs an API key) and
`--dangerously-skip-permissions` never.

### 8. Bounds

- Stdout 1 MiB; answer 64 KiB; result 96 KiB, below the 256 KiB default
  per-attempt reservation.
- Prompt 64 KiB; system 16 KiB; schema 16 KiB; input 128 KiB; cast 32 KiB.
- Deadline at most 1,500,000 ms (25 minutes), which keeps one call below the
  default 30-minute run admission deadline. Budget at most 20 USD per call.
- The default attempt ceiling of 16 caps calls per root run, so at most 16
  times the budget ceiling. The 96 KiB result allows about 10 maximum-size
  calls in 1 MiB of run result budget. The CLI cannot raise that budget, so
  authors cannot either; only a host's `runtime_options.budget_` can.

### 9. Records

The prompt and the answer are workflow data in history, and under capture
`full` in the effect log. This departs from ADR-0073's "raw prompts out of
durable inputs" for `agent.run` only. Under capture `metadata`, a restarted
run that retries finds the `once` call unclear and fails.

The route does not re-verify a receipt in the host as ADR-0073's native
wrapper does. If settling the effect record fails, the value still returns
once; a later retry then fails with `effect_outcome_unknown` and does not
relaunch Claude.

### 10. The executable

The `claude` path comes from a host option (tests), else `CENTURION_CLAUDE`
(absolute), else `PATH` resolved to an absolute path. The host checks
`--version` is at least 2.1.337. On a build without `CENTURION_IMPULSOR_SESSION`
the capability returns `launch_failure` with reason `profile_unavailable`.

### 11. Codex

Codex follows as a separate ADR or an amendment of this one. A schema change
is a new contract version.

## Alternatives rejected

- **Widening `session.run`.** It reopens ADR-0081's scope and the fixed task
  ids and Docker guest ADR-0073 chose.
- **A native handler in `make_extensions`.** Impossible in the general CLI
  without an engine hook that exposes the opened runtime. The Lua-activity
  route (engine ADR-0031) is the one that works today.
- **A Docker guest.** The owner chose the host.
- **The worktree under the database directory.** The capability cannot see
  `--database`.
- **A worktree per run id rather than per root.** Child runs would not share
  edits.
- **Admission in the grant policy.** It would need a larger engine change to
  the policy's signature. Deferred; the capability admits instead.
- **A digest allowlist for admission.** Deferred to the owner.
- **Failing the activity on a non-completed outcome.** The workflow decides.
- **`--bare` and `--dangerously-skip-permissions`.** See §7.

## Consequences

- This is the first entry in Centurion's general registry.
- The engine pin moves, in its own change, after engine ADR-0036 merges. This
  ADR does not claim the pin is unchanged.
- `session_run.cpp` keeps its own empty registry: `make_extensions` stays
  empty, and a new `add_agent_activity` is called only from `main.cpp`. The
  Colours runtime surface is unchanged.
- One git command runs on the host outside
  [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)'s
  `process.exec`.
- ADR-0060, as revised and accepted on 2026-12-08, says vendor agents run
  "through `session.run` only (ADR-0072)". This ADR adds `agent.run` as a
  second impulsor-backed capability under ADR-0072, beside `session.run`.
  ADR-0060 is not edited. Its rule that a `process.exec` grant never names
  `claude` or `codex` still holds: a vendor agent reaches a run only through
  `session.run` or `agent.run`.
- History holds prompts and answers. Authors must not put secrets in them.
- Docs and authoring guidance change: the spec, the architecture, the Lua
  and validation references, the authoring skill and a new example.
- ADR-0073 and ADR-0081 stay unedited. The brief calls this a partial
  supersession, but the index defines only a full `superseded by`, so this ADR
  states the scope it adds in its own text: for `agent.run` and
  `centurion.agent@1`, an installed bundle may be admitted, and the call
  records its prompt and answer. For `session.run` and the Colours fixture
  nothing changes.

## Open points

For the owner to confirm:

1. The tool defaults (Read, Grep, Glob), and Bash refused.
2. Admission is `file` origin only. Whether to require a digest approval as in
   ADR-0081, or a host allowlist of repository roots.
3. The worktree: in the host state directory, hooks disabled, symlinks off,
   no automatic removal, from the repository's `HEAD` (uncommitted changes are
   not included).
4. Prompts and answers recorded in history and the effect log.
5. The bounds, including the 25-minute call ceiling and 16 attempts per root
   run.
6. How `claude` is resolved and the minimum version, 2.1.337.
7. Whether to note "scope extended by 0085" in ADR-0073's index entry. The
   proposal is no.
8. `--setting-sources` covers settings, not memory files. A user-level
   `~/.claude/CLAUDE.md` and a project `CLAUDE.md` in the worktree may still
   load. Is the project `CLAUDE.md` wanted?
9. There is no per-run cost ceiling beyond the budget times the attempt
   ceiling.
10. That `agent.run` stands beside `session.run` as a second
   impulsor-backed path for vendor agents, extending the wording of
   ADR-0060 (see Consequences).

Unverified until the live smoke: Claude Code 2.1.339's behaviour for
`--setting-sources=` with `--restricted`, `--effort` on haiku, the relative
`Tool(./**)` rule scope, the subtypes and exit codes on failure, a `-`-leading
value in `--flag=value` form, and the OAuth login under the explicit
environment.
