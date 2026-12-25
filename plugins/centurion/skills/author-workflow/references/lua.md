# Centurion Lua authoring reference

Use the [target engine's Lua surface and manifest schema](validation.md#use-the-target-build)
to choose the version. The examples here use the v7 host surface. The
sequence and fan-out examples need no activities or capability grants. The
[check example](../examples/check/main.lua) calls `centurion.check@1` under a
`process.exec` grant, and the
[agent-answer example](../examples/agent-answer/main.lua) calls
`centurion.agent@1` under an `agent.run` grant, and the
[build-then-review example](../examples/build-then-review/main.lua) calls
`centurion.agent@2` on Claude Code and on Codex in one run.

## Workflow decisions

| Need | Call and behavior |
|---|---|
| Read input and return a result | `workflow.input()` returns the request JSON. Decode it with `json.decode`. Return `workflow.complete(json.encode(value))` only after the required checks pass. On v7 or newer, `workflow.fail(json.encode(error))` records a structured failure. |
| Wait for a prerequisite | `workflow.child(key, bundle, input_json)` waits for the owned child and returns its result JSON. A failed child fails that step. Put the next dependent call after the first. |
| Start independent work and join | `workflow.children(key, spec)` starts a bounded group and waits until it settles. Each item has a stable key and JSON input. After the group returns, `workflow.child_result(group_key, item_key)` returns the status and body for that item. |
| Choose group failure behavior | Use `fail_fast` to cancel remaining work after a failure or `collect_all` to wait for results and handle each outcome. With `collect_all`, inspect every required result before returning success. |
| Request an effect | `workflow.activity(key, "type@version", input_json)` schedules a registered activity and returns its result. Use `workflow.try_activity` on v7 or newer to handle failures as values. Use the registered retry and timeout contract when choosing options. |

On replay the runtime uses saved decisions and results. Derive branch
choices, child keys and activity inputs from the workflow input and
recorded results. Iterate over an ordered list when building child items.
Use activities or runtime operations for effects and time. Pin a child
bundle as `name@version` when your candidate depends on that exact
definition.

## Activity contracts and grants

Workflows call activities. An activity or its host can invoke capabilities
under the run's grants. Before authoring an activity call, get the exact
`type@version`, input and output contracts, retry behavior, and required
grants from the target host's activity definitions or its maintainer.
Centurion's default CLI registers, among others, the agent activity in two
versions over the one `agent.run` capability, `centurion.agent@1`
and `centurion.agent@2`, the model turn `centurion.turn@1` over
`turn.call` and the read tool `centurion.read_file@1` over `workspace.read`
([below](#model-turns-and-tools)), and `centurion.check@1`
([below](#run-a-build-or-test-with-centurioncheck1)). A fixture activity or
a capability name alone does not establish an activity contract.

A bundle declares its root grants and the host decides whether to admit them.
Child runs inherit grants from the parent. On v11 and newer, a child can
narrow the inherited set where supported. For Impulsor work, see the
[session admission boundary](validation.md#hand-off-for-submission).

**Which capabilities refuse a script run.** Every capability declares who may
call it. `agent.run`, `turn.call`, `workspace.read`, `workspace.changes`,
`store.put`, `store.read`, `store.document`, `spec.review`, `git.publish` and `process.exec`
admit an installed bundle only: a call from a `script run`, or from a run whose grants a
script fixed, fails with that capability's own admission code (for example
`agent_admission_refused`, `read_admission_refused`, `workspace_admission_refused`,
`store_admission_refused`, `spec_admission_refused`, `turn_admission_refused`,
`review_admission_refused`, `exec_admission_refused`, `publish_admission_refused`). To try a check or
commit loop, install it as a bundle first (`bundle install`, then `run
start`): a script run that grants `process.exec` starts and fails at the first
call. `clock` is open, because it reads the time and nothing else, so a script
run that holds its grant is not refused. `session.run` is open too, but only
the host's controlled session workflow can hold it.

## Start a long run with `centurion delivery start`

A run that waits at gates for hours needs more than the default budget of 30
minutes and 16 attempts. `centurion delivery start <bundle> --input JSON` starts
a run of an installed bundle like `run start` does, with the delivery budget for
that start only: a 24-hour run deadline, 4096 attempts, 16 MiB each of input,
result and evidence, a 256 MiB effect log and 4 live attempts. The deadline is absolute from the run's creation and counts
the time spent at a gate. Other starts keep the defaults. `--wait` with
`--local` returns at the first gate; `centurion serve` continues the run after the
gate is answered.

Two options change what a start runs, for that start only. Neither changes the
bundle.

- `--model VENDOR=MODEL` or `--model OLD=MODEL` (repeatable) replaces the model
  of every `turn.call` and `agent.run` of the run and of its child runs, as
  the script asks for it. `OLD=MODEL` replaces calls that ask for the model
  `OLD`; `VENDOR=MODEL` replaces the others of that vendor; the `OLD` form
  wins. The replacement must be one the bundle's grant lists for that vendor,
  and the start is refused before any call otherwise, naming the vendor and
  the model. Each vendor and each old model may appear once.
- `--resume RUN` answers the run's agent and turn calls from the earlier run
  `RUN` of the same bundle and principal, which must have ended. A call is
  answered when it stands in the same place in the run tree (the calling
  activity, its position in the attempt and, for a child run, its group and
  item), finished `completed` in `RUN`, and has the same input after this
  start's models: the prompt, the model, the tools and the schema; the budget
  and the deadline do not count. The first call that is not answered ends the
  reuse: every later call runs, except the other items of the parallel group
  the miss is in. A reused call returns the recorded result, costs nothing and
  is a `model_calls` row with implementation `reuse` that names the source
  run and activity; `centurion run metrics` counts it under `reused_calls`.
  The resumed run's worktree is cut at the commit `RUN`'s worktree started
  from and set, at each reused call, to the state recorded after it, so it is
  as the last reused call left it for everything that reads it, and the edits
  of a call that failed in `RUN` are not there. A resumed run can itself be
  resumed. A call for which nothing was reused has a note saying why (for
  example `input_changed`, `input_refused`, `after_earlier_miss`, `group_sibling_state`,
  `source_failed`, `worktree_state_missing` or `resume_base_missing`), which
  `centurion run metrics RUN` prints.

The choices are written to the store under the start's key before the run
starts, so a start repeated with the same key and the same options is the same
start, and the same key with other options is refused.

## Run a build or test with `centurion.check@1`

`centurion.check@1` runs one granted command in the run's worktree and says whether it passed.
It needs a `process.exec` grant in the bundle (see
[the grant block](validation.md#grant-processexec-for-centurioncheck1)).
Without the grant the attempt fails with `capability_not_granted` before Lua
runs.

Input is a JSON object. Unknown keys are refused with `invalid_input`.

| Field | Meaning |
|---|---|
| `argv` | Required. 1 to 256 strings, no NUL, 256 KiB in total. `argv[0]` is a granted absolute path or a bare name equal to the basename of exactly one granted program. `PATH` is never searched. |
| `cwd` | Optional. A path relative to the grant's worktree, default `"."`. It must stay inside the worktree. With the root-run form of the grant (`"worktree": {"root_run": true, "repository": ...}`) the worktree is the one `centurion.agent@1` made for this run, so a check that runs before the run's first agent call fails with `worktree_missing`. |
| `env` | Optional. `{NAME: value}` for names the grant's `env.allow` lists, 64 KiB in total. Never put a secret here: the engine records the input verbatim. Every command also gets `HOME`, the root run's own directory (empty at its first call, mode 0700, kept between the run's calls, never the operator's home), and `GIT_CONFIG_NOSYSTEM=1`; the grant names neither. |
| `stdin` | Optional. UTF-8, at most 1 MiB. Absent, the program reads `/dev/null`. |
| `deadline_ms` | Optional. At most the grant's `max_deadline_ms`, which is also the default. |
| `name` | Optional. A string of at most 128 bytes, returned unchanged as `name`. Use it to label the check in results. |
| `remove_new_files` | Optional boolean, default `false`. When `true`, the check lists the worktree's untracked paths that git does not ignore before and after the command, removes the ones that appeared, and names them, sorted, in `removed`. A tracked file the command changed, an ignored file and an untracked file that was already there are left alone. The grant must also hold `git`. A listing cut short raises `untracked_unreadable`, and a failed git call raises `git_failed`. Use it when a commit follows, so test caches and build outputs stay out of it. |

Output is a JSON object with `name` (the input's, or `null`), `passed`,
`exit_status`, `signal`, `timed_out`, `stdout` and `stderr`. `passed` is
`exit_status == 0 and not timed_out`. `exit_status` is an integer, or `null`
when a signal ended the command, and `signal` is the number or `null`. Each
stream is `{text, truncated, lossy, bytes}`: `text` is valid UTF-8 bounded by
the grant's `max_output_bytes`, `lossy` says invalid bytes were replaced, and
`bytes` counts everything the command wrote. With `remove_new_files`, the
output also has `removed`, the list of paths the check removed.

A check that fails is in the logs and the trace: `check failed`, and the
exit status on its `process.exec` span, which names `centurion.check@1` as
its activity. The name, the command and the output are not: they stay in
the effect row.

```lua
local build = json.decode(workflow.activity("build", "centurion.check@1",
  json.encode({ name = "build", argv = { "make", "build" } })))
if not build.passed then
  return workflow.fail(json.encode({ code = "build_failed", stderr = build.stderr.text }))
end
```

`passed = false` is a value, not a failure. A command that exits nonzero, is
killed by a signal or hits its deadline still returns normally, so the
workflow decides what that means. Check `passed` (or `timed_out` and
`exit_status`) before the workflow goes on. A raised failure means the call
itself could not run: `exec_admission_refused` (a script run, not an
installed bundle), `invalid_input`, `invalid_grant`, `program_not_granted`,
`cwd_outside_worktree`, `env_not_granted`, `deadline_over_ceiling`,
`worktree_missing`, `worktree_mismatch`, `home_unavailable`, `spawn_failed`,
`termination_unconfirmed`, `supervisor_error` or `cancelled`.
Every one of them has `retryable = false` except `cancelled`. Use
`workflow.try_activity` to handle a raised failure as a value.

A cancelled check may have run. `centurion.check@1` raises `cancelled` with
`retryable = true`, because the activity passes `again = true` and so declares
every program in the grant safe to repeat. Retrying it runs the command a
second time. Do not list a program that must never repeat in a grant that a
`centurion.check` workflow uses.

The [check example](../examples/check/main.lua) runs a build script and then a
test script this way and fails the workflow with the failing step's code.

## Commit a step with `centurion.commit@1`

`centurion.commit@1` commits the run's worktree once and says which commit it made. It is
the only way a workflow runs `git`: the input is data, never argv, and every
git call runs with hooks, the file-system monitor and signing off, as Centurion,
without a sign-off line. It never fetches, pushes or names a remote. It needs
the root-run `process.exec` grant (see
[the grant block](validation.md#grant-processexec-for-centurioncheck1)) with `git` in
`programs`, so it too fails with `worktree_missing` before the run's first agent
call.

| Field | Meaning |
|---|---|
| `message` | Required. 1 to 16384 bytes of UTF-8, not blank. A line that starts with `Centurion-Step:` (any case) is refused, because the activity adds that trailer itself. |
| `step_key` | Required. 1 to 160 characters of `A-Z a-z 0-9 . _ / -`. It names the step: the commit gets the trailer `Centurion-Step: <step_key>`. Make it unique within the branch's history, for example from the branch name, the stage and the step id. |
| `branch` | Optional. A plain branch name (at most 128 characters, no `..`, no `//`, no leading `-`, no `.lock` end). If HEAD is not that branch the activity creates it with `git switch -c`; if HEAD is on it already, nothing happens; if it exists elsewhere the call fails `branch_exists`. |

Output: `{step_key, commit, branch, created}`. `created` is `true` when a commit
carries the step's trailer, whether this call made it or an earlier one did (a
repeat returns the same hash and changes nothing). `created = false` means the
tree was clean: `commit` is HEAD. `branch` is HEAD's branch, or `null` when HEAD
is detached.

```lua
local made = json.decode(workflow.activity("commit-step-1", "centurion.commit@1",
  json.encode({ message = "feat: add the parser\n\nWhy it is needed.", step_key = "feat-x/build/step-1",
                branch = "feat/x" })))
```

The activity commits everything the worktree holds that git does not ignore
(`git add -A`, with the user's global excludes and attributes files off, as the
gate's snapshot reads), so run the step's checks first. It refuses, and stages
nothing, when a tracked path changed type (a symlink replaced by a file or the
reverse: `type_change`), when a changed path is longer than 100 bytes or needs
quoting (`path_not_listable`) or when more than 64 paths changed (`too_many_paths`),
because the delivery gates name at most 64 paths of 100 bytes; a person makes such a
commit. An optional `base` (the snapshot's `base_commit`) counts the paths since that
commit, as the build does, so a run of commits stays within one gate's list; with it a commit that would
remove, or return to its base content, a path an earlier commit since the base changed is refused
(`path_dropped`), because no gate would name that path. The commit call is `once`: if
its outcome is unclear after a crash the activity parks and a person decides.
Failures are `{code, message, retryable = false}`: `invalid_input`, `branch_exists`,
`type_change`, `path_not_listable`, `too_many_paths`, `path_dropped`, `git_failed`, and the `process.exec` codes. Never call `centurion.check@1` with
`git` as a program: a check declares its programs safe to repeat, which a commit is not (the delivery conductor's one use is a
read-only `git diff --name-only`, to name the committed paths at a gate).

## Publish a branch with `centurion.publish@1`

A workflow ends in a draft pull request in two steps with a person's gate between them. Nothing leaves the machine before a
person approves, and what the person approves is the text the host rendered, not text the workflow wrote.

```lua
local prepared = wf.publish_prepare({
  branch = "centurion/add-parser", title = "Add the parser", body = "Adds the parser.\n\nWhy it is needed." })
local approved, answer = wf.gate("pr", "Open this pull request?\n\n" .. prepared.block, { publication = prepared.publication_id })
if not approved then
  return wf.fail("pr_rejected", "the pr gate (" .. answer.key .. ") was rejected: centurion gate list <run>")
end
local pull = wf.publish(prepared.publication_id, answer.key)  -- {pr_number, node_id, url, head, branch, outcome}
```

- **`wf.publish_prepare({branch, title, body})`** runs `centurion.publish-prepare@1`. It checks the branch (a plain name
  under the granted `branch_prefix`, never the base), the title (one line) and the body, reads the base on the remote, and
  records a publication in Centurion's store: the head commit of the branch, the commits and every changed path. It
  returns `{publication_id, block, head}`. `block` is the text the host rendered: the repository, base, branch, head,
  commit count, every path (at most 64 of at most 100 bytes), the title, and the body quoted line by line with `| `. It
  pushes nothing.
- **`wf.gate(name, summary, { publication = id })`** asks the person. The store refuses a summary that does not hold the
  block byte for byte (`publication_not_shown`), so put it in the summary as it is. A gate that shows a publication may
  hold 32 KiB. Approving it takes the action `publish`, which only a person holds: the owner has it, `centurion actor
  grant` refuses it to a workflow, and a rejection needs only `gate.answer`.
- **`wf.publish(publication_id, gate_key)`** runs `centurion.publish@1`. It reads Centurion's store and goes on only when the
  publication and the gate belong to the calling root run, the gate shows that publication and a person approved it under
  `publish` and the answer reached the run. Then it pushes the approved head commit (not the branch's tip now) to a branch
  that does not exist on the remote, never with a force or a `+` refspec and with no hook, and opens a draft pull request,
  or adopts the open draft an earlier attempt opened. `outcome` is `opened`, `adopted` or `recorded` (an earlier call
  finished). A call whose push or pull request GitHub did not answer clearly is retried, and the retry reads the remote and
  GitHub first.

The bundle's grants name the repository, the one GitHub remote it may push to and the tools:

```json
{"capability": "git.publish", "limits": {"repository": "/abs/repo", "remote_url": "git@github.com:owner/name.git",
 "github": {"owner": "owner", "name": "name"}, "base": "main", "branch_prefix": "centurion/", "draft": true,
 "git": "/usr/bin/git", "gh": "/opt/homebrew/bin/gh", "max_title_bytes": 256, "max_body_bytes": 16384}}
```

It also needs `store.put` with `gate` and `gate_settlement`, and `store.read` with `gate_answer`, as any gate does. `draft` must
be `true`. Git and `gh` run from the granted absolute paths with a closed environment: `HOME`, a fixed `PATH`, `LANG`,
`TMPDIR`, `SSH_AUTH_SOCK` for git, `GIT_TERMINAL_PROMPT=0`, and for `gh` `GH_PROMPT_DISABLED`, `GH_HOST=github.com`,
`GH_NO_UPDATE_NOTIFIER` and `NO_COLOR`. No token variable is passed: the person signs in to `gh` and git once, as
themselves. Git runs against a temporary repository that borrows the repository's objects, so the repository's hooks, remotes and
configuration do not apply to a fetch or a push; only the read of the branch's head uses the repository's own `.git`
directory and so its configuration (hooks and the file-system monitor off). The global and system Git configuration is read,
and one that could send the granted address elsewhere refuses the call (`url_rewritten`): an `insteadOf` or `pushInsteadOf`
that rewrites it, or a remote named by it or holding it as `url` or `pushurl`. A `base` under `branch_prefix` is `invalid_grant`.

Refusals end the run with their code. Those before the push leave the remote as it was; `pull_request_exists`,
`gh_unauthenticated`, `gh_failed` and `store_unavailable` may come after it, and a run that goes on adopts the pushed branch
and an identical open draft (same head, base, title and body). A refusal's message may keep the first line of what git or
`gh` printed, which can hold the remote address, and the name of a dropped path; telemetry never carries either. The codes:
`invalid_grant`, `invalid_input`, `branch_invalid`,
`branch_not_prefixed`, `branch_is_base`, `title_invalid`, `body_too_large`, `text_invalid` (a NUL, a control character or a
bidirectional control), `mention_in_text` (an `@` that GitHub would read as a mention; write `@` and a zero-width space),
`too_many_commits` (more than 64), `too_many_paths`, `path_not_listable`, `path_dropped` (a path a commit changed that the
net change no longer names), `head_missing`, `no_commits`, `base_unreadable`, `url_rewritten`, `repository_unreadable`,
`publication_not_shown`, `not_approved`, `publication_mismatch`, `remote_branch_diverged` (the branch exists at another
commit), `pull_request_exists` (GitHub has a pull request from the branch that is not the open draft to adopt),
`push_rejected`, `git_unauthenticated`, `gh_unauthenticated`, `gh_failed`, `store_unavailable`, `store_mismatch` and
`publish_admission_refused`. `push_failed`, `gh_failed` and `store_unavailable` may be retried. The
[guide](../../../../../docs/guides/publish-a-draft-pull-request.md) walks through a run and the checks before the first live one.

## The agent activity

`centurion.agent@1` runs one headless Claude Code call on a prompt, in a git
worktree of the repository the bundle's grant names. Call it on `lua-5.5-v7`
or newer from a bundle that holds an `agent.run` grant
([manifest grant](validation.md#grant-the-agent-activity)).

```lua
local reply = json.decode(workflow.activity("ask", "centurion.agent@1", json.encode(request),
  { attempt_timeout_ms = request.deadline_ms + 60000 }))
```

The input is a closed object; an unknown key is `agent_input_refused`.

| Field | Rule |
|---|---|
| `vendor` | Required, `"claude"`. |
| `prompt` | Required, 1 to 65,536 UTF-8 bytes. |
| `model` | Required, in the grant's `models`. |
| `effort` | Required: `low`, `medium`, `high`, `xhigh` or `max`, in the grant's `efforts`. |
| `tools` | Optional. Default `["Read","Grep","Glob"]`. `Edit` and `Write` are opt-in and must be in the grant's `tools`. `Bash` and every other tool are refused. |
| `schema` | Optional JSON Schema object, at most 16,384 bytes. |
| `system` | Optional extra system prompt, at most 16,384 bytes. |
| `max_budget_usd` | Required, above 0 and at most the grant's. |
| `deadline_ms` | Required, 1,000 up to the grant's `max_deadline_ms`. |

The result is a value, whatever happened. Check `outcome` before using the
rest: it is `completed` only when Claude finished without a denied tool, an
error or an unmet schema. The others are `blocked` (a tool was denied),
`schema_unmet`, `vendor_failed`, `invalid_stdout`, `output_limit`,
`answer_limit`, `nonzero_exit`, `timed_out`, `cancelled`, `evidence_failure`
and `launch_failure` (its `reason` says why, for example `worktree_failed`
when the grant's repository is not a work tree). The workflow decides what a
non-`completed` outcome means, as the example does with `workflow.fail`.

- **The answer.** Without a `schema`, a completed result has `answer`, a
  string. With one, it has `structured`, the object Claude returned for that
  schema, and no `answer`. A `blocked` result keeps the answer Claude still
  gave after the refusal, when it ended in one; its outcome stays `blocked`. Read `structured` fields only after the outcome
  check. Decode the result with `json.decode`; an empty array or object in it
  stays one.
- **Also in the result:** `workspace.path` and `workspace.base_commit`,
  `model`, `session_id`, `num_turns`, `duration_ms`, `usage`, `cost_usd`,
  `permission_denials`, and the evidence `recording` with its digest. Each
  entry of `permission_denials` is a refused tool use: `tool_name` and, for
  version 2, `target` when the tool names one: a file tool's path, or
  `Grep`'s and `Glob`'s pattern (and ` in <path>`), at most 512 bytes. A
  file's content or any other input is never kept.
- **No retry policy.** Do not pass `retry`. A refusal
  (`agent_input_refused`, `agent_admission_refused`,
  `capability_not_granted`) is not retryable, and a retry after a failed
  attempt returns the recorded call without launching Claude again. A call
  whose outcome is unclear fails with `effect_outcome_unknown` and never
  launches twice. To ask again, use a new activity key and a new request.
- **Set `attempt_timeout_ms` above `deadline_ms`,** by 60,000 or more. The
  call stops at `deadline_ms`, and the attempt must outlast it.
- **Stable keys.** The activity key and the request are part of the recorded
  decision. Derive both from the workflow input and earlier results, in a
  fixed order, so replay makes the same call.
- **Prompts and answers are history.** They are stored in the run history and
  the effect log, and anyone who can read the database can read them. Do not
  put a secret in a prompt, a system text or a schema, and do not ask Claude to
  print one.
- **Run budgets.** One root run, with its children, admits at most 16
  attempts and takes no new attempt 30 minutes after it starts, so one call's
  deadline stays below 25 minutes. All results of a run share 1 MiB, and one
  agent result can be up to 96 KiB, so about ten large calls fit. The
  command line cannot raise these.
- **One worktree per root run,** shared by its child runs and made from the
  repository's `HEAD`: uncommitted changes are not in it. It is never removed
  automatically.

### Version 2: Claude Code or Codex, and commands

`centurion.agent@2` takes the same input with three changes.
The workflow library makes every call through it, so a bundle that uses
`wf.agent` and `wf.parallel` sets these as options rather than input fields.

| Field | Rule in version 2 |
|---|---|
| `vendor` | `"claude"` or `"codex"`, in the grant's `vendors`. |
| `model`, `effort` | In the grant's lists for the call's vendor. |
| `max_budget_usd` | Required for Claude; refused on a Codex call, which reports tokens and no dollars. |
| `commands` | Optional boolean, default `false`. `true` needs the grant's `commands` entry for the call's vendor. |
| `schema` | On a Codex call, within the strict subset: every object lists all its properties in `required` and sets `additionalProperties` to `false`, with only `type`, `properties`, `required`, `additionalProperties`, `items`, `enum`, `const`, `anyOf`, `description`, `$defs` and `$ref`, and a `type` beside every `const`. Outside it the call is refused `schema_not_strict:<pointer>`. A schema inside the subset works on both vendors. A schema over 16384 bytes is refused for both. The translator makes a literal Codex schema strict and refuses the keywords it cannot (see [Schemas](translation.md#schemas)). |

- **Claude with commands** runs as `agent.run/claude-headless@2`: `Bash`
  under one `Bash(<prefix>:*)` rule per granted prefix, Claude Code's
  sandbox with the network and Unix sockets off, and the per-command
  timeout `max_command_ms`. A command outside the prefixes is recorded as
  `denied` and does not end the call; a denied `Edit` or `Write` still
  makes it `blocked`. Claude Code's own read-only commands (`ls`, `cat`,
  `grep` and the like) on worktree files also run, and so do redirects
  where `Edit` is granted. The runner tells Claude the prefixes, and to run
  each command on its own, in a note after your `system` text, so your
  prompt need not repeat the grant. Without `commands`, the call has no
  `Bash`, as in version 1.
- **Codex** runs as `agent.run/codex-exec@1` under a permission profile with the
  network off: it reads its worktree, the grant's `read_dirs` and the
  repository's git directory (read-only for every call), the standard tool
  folders (`/usr`, `/opt/homebrew`, `/usr/local`, the Command Line Tools) and
  nothing else on the disk beyond `:minimal`'s system paths. The worktree is read-only when its tools are `Read`, `Grep`
  and `Glob` and it has no `commands` (it still runs read-only commands to read,
  and they are recorded; a note after your `system` text tells it that a
  command that writes, such as a test run, fails there), else writable, which
  needs the grant's `commands.codex`; its commands are bounded by the profile
  only, not by prefixes, and the result says so (`commands_sandbox_only`). Codex has no default model, and its `cost_usd` is
  absent; the grant's `max_run_tokens.codex` bounds the tokens of all its
  calls in one root run, checked before each launch.
- **The result** adds `vendor`, `commands` (at most 64 entries, each
  `{command, exit_code, status}`, `status` `ran`, `denied` or `failed`),
  `commands_truncated`, and `stream` and `stream_sha256`, the vendor's event
  stream kept as evidence beside the recording. `commands` is the vendor's
  report of what ran; command output stays in the evidence file. A Claude
  result also has `tools` (at most 128 entries, each `{tool, target?,
  status}`: every tool use other than Bash, with a file tool's path or a
  search's pattern as its target) and `tools_truncated`; every version 2
  Claude call keeps its stream, with commands or without.
- **What a command can write:** the worktree and the call's own `TMPDIR`,
  where the common cache variables point. `git commit` and toolchain caches
  outside the worktree fail; commit with
  [`centurion.commit@1`](#commit-a-step-with-centurioncommit1).
- **The prefixes are intent, not a boundary.** An agent that may edit the
  `Makefile` and run `make test` can run anything the sandbox allows. Give
  commands only to calls whose prompts you wrote, never to a call that reads
  another agent's output.

The grant for two vendors and commands is in the
[validation reference](validation.md#grant-two-vendors-and-commands). The
[build-then-review example](../examples/build-then-review/main.lua) is the
whole shape: Claude builds and runs `make test`, then Codex reviews in its
read-only sandbox.

## The workflow library

`require("centurion.workflow")` offers Claude Code's dynamic workflow calls
over the agent activity and child runs. The host
embeds it, so a bundle needs no copy. It needs `lua-5.5-v11` and an
`agent.run` grant, and a `parallel` call also needs the child bundle
[`centurion-agent-call@2`](../library/agent-call/bundle.json) installed beside
the bundle. Every call goes through `centurion.agent@2` and runs on Claude Code
or on Codex, so one run may mix the two. A bundle whose grant is version 1's (Claude alone) keeps working
when reinstalled: its calls run on Claude with the same limits, and gain no
Codex and no commands. [`library/agent-call-v1`](../library/agent-call-v1/bundle.json)
is `centurion-agent-call@1`, unchanged, for runs started before the library
moved to version 2.

| Call | Use |
|---|---|
| `wf.agent(prompt, opts)` | One agent call, one attempt. Returns `answer, reply` when the outcome is `completed`: the text, or the `structured` object when `opts.schema` is given, and the reply, whose `reply.cost_usd` is the recorded cost (a workflow that sums it replays the same spend; a Codex call has none), `reply.vendor` the vendor that ran it and `reply.commands` the commands it ran. For any other outcome it returns `nil` and the reply (`reply.outcome`, `reply.reason`). |
| `wf.defaults(opts)` | Sets the bundle's own `vendor`, and the `model` and `effort` of that vendor's calls, once, before the first `agent` or `parallel` call (later it is refused `invalid_defaults`). A call's own option wins; a call on the other vendor gets that vendor's defaults. |
| `wf.parallel(thunks, opts)` | Runs each thunk's call as a child run and returns `results, failures, costs`. A thunk is a function that returns the prompt and, optionally, the options. It must not call `wf.agent`. `results.n` is the number of thunks and a slot is `nil` when that call's outcome was not `completed`; `failures` lists `{index, outcome, reason}`. `costs` holds the recorded `cost_usd` of each call (0 when none), `costs.n` and the sum `costs.total`, for every outcome. `opts.concurrency` is 1 to 256, default 4. |
| `wf.compact(results)` | The non-nil values of a `parallel` result, in order. |
| `wf.refusals()` | The refusals so far of calls made with `on_refusal = "return"`, each `{call, tool, target}`, oldest first. `wf.finish` lists them in the run's result as `refusals` when there are any. |
| `wf.add_refusals(prefix, list)` | Adds a child run's `wf.refusals()` to this run's, each call named `prefix/<call>`, for a workflow that runs its own child bundles. |
| `wf.phase(title)` | Starts a phase. Later call keys carry its number, so the history shows which phase made each call. |
| `wf.log(message)` | Adds a line to the log. Return it with `wf.finish(value)`, which completes with `{result, logs, phase}`, or in the failure of `wf.fail`. |
| `wf.fail(code, message)` | Ends the run as failed with `{code, message, retryable = false, logs, phase}`. |
| `wf.gate(name, summary, opts)` | Stops for a person. Returns `approved, answer` (see [Gates and steering](#gates-and-steering)). `opts.revise = true` also takes a `revise` answer (see [Spec versions and comments](#spec-versions-and-comments)). |
| `wf.ask(name, summary, {choices = list})` | Asks a question (see [Gates and steering](#gates-and-steering)). Returns `value, answer`; a question's answer approves nothing. |
| `wf.steering()` | Reads the notes people sent to the run, from Centurion's store. Returns a list of `{note, by_claimed, note_id}`. |
| `wf.ready()` | Reads the ready verdicts sent to the run (signal `spec.ready`). Returns a list of `{verdict_id, blob}`; compare each blob with the current spec version. |
| `wf.changes(label)` | Reads what the agents changed in the run's worktree. Returns a snapshot, or `nil, reply` (see [The workspace snapshot](#the-workspace-snapshot)). |
| `wf.spec_version(path, answered)` | Records one spec file of the worktree as a version in Centurion's store, named by its git blob id. Returns the version, or `nil, reply` (see [Spec versions and comments](#spec-versions-and-comments)). |
| `wf.spec_batch(batch_id)` | Reads the stored comment batch a person's `revise` answer names. Returns the batch, or `nil, reply`. |

Read a `parallel` result with `for i = 1, results.n`: a nil slot ends `ipairs`
and `#` early.

Options for `agent` and `parallel` items are `vendor` (`"claude"`, the
default, or `"codex"`), `model` (default `haiku` for Claude; Codex has no
default, so a Codex call with no model and no `wf.defaults` model is refused
`invalid_options`), `effort` (default `low`), `tools`, `system`, `schema`,
`max_budget_usd` (Claude only: default 1, and refused `invalid_options` on a
Codex call), `deadline_ms` (default 600000) and `commands` (a boolean, default
false: `true` lets the call run commands under the grant's `commands` entry
for its vendor).
Each must lie within the grant for the call's vendor, as the table in the
[agent activity](#the-agent-activity) section says; a call outside it ends the
run `agent_input_refused`. A Codex call's `schema` must be in the strict subset
the `schema` row above describes. `label` and `phase` are accepted, logged and never
sent. `isolation = "worktree"` runs the call in a worktree of its own (see
[version 3](#version-3-a-worktree-per-call)); any other value is
`invalid_options`. `on_refusal` is the library's own and never sent:
`"fail"` (the default) keeps a `blocked` call a value, `nil` and the reply, as
above; `"return"` returns the answer of a `blocked` call that still ended in
one, as Claude Code goes on after a refused tool use, with the reply's
`refusals` (each `{tool, target}`), logs each refusal and lists it in the
run's result; a `parallel` item gets its value the same way. A `blocked` call
with no answer is `nil` and the reply under either. Any other value is
`invalid_options`. `agentType` is refused with `unsupported_option`, and any
other key with `invalid_options`.

### Version 3: a worktree per call

A call with `isolation = "worktree"` goes to `centurion.agent@3`, every other
call to `centurion.agent@2` as before. The call works in a worktree of its
own, set to the root's worktree as it stands, so it sees the run's earlier
work. `reply.workspace` (the second value of `wf.agent`) holds
`path`, `base_commit`, `isolated` and `kept`; a call that changed its worktree
keeps it, with `head_commit`, `ref` (`refs/centurion/calls/<activity id>`) and
`store`, the root run's own bare repository of states (`states/<root run id>.git`,
beside the worktrees root): the commit is there and not in the repository, so
a later call cannot `git merge` it, so the workflow takes it with `wf.take`
(below), or the owner takes it by hand. A call that did not change its worktree
has it removed. A `wf.parallel`
with an isolated item runs every item through `centurion-agent-call@3`
(`library/agent-call-v3`, installed beside `library/agent-call`), and its
fourth return value, `workspaces`, holds each isolated item's `reply.workspace`. The
grant needs `isolated_worktrees`, the most worktrees one root run may make
([validation reference](validation.md#grant-two-vendors-and-commands)); past
it the call ends the run `agent_input_refused`. The bundle needs
`lua-5.5-v11`.

`wf.take(workspace)` brings the work an isolated call kept into the root's
shared worktree: pass it the `workspace` of that call's reply. It calls
`centurion.take@1` under the key `phase-N.take-M` and needs a `workspace.take` grant
(`{repository}`, as `agent.run` has it) in the bundle's manifest. The host merges the
kept commit with the shared worktree, three ways against the state the isolated call
began from, in the root's own store; it writes no object or ref in the repository.
It returns `{outcome, kept_commit, base_commit, state_commit, files}`, with `outcome`
`"taken"` or `"unchanged"` (the worktree already held the work). A `nil` workspace
and a call that kept nothing return `{outcome = "nothing_kept"}` and make no call.
A merge that conflicts changes nothing and ends the run `take_conflict`, whose
message names the call and the paths in conflict; `take_nothing_kept`,
`take_worktree_busy`, `take_worktree_changed` and `take_failed` end it the same
way. Take in the order you write: `for _, w in ipairs(workspaces) do wf.take(w) end`
for the `workspaces` of a `wf.parallel`. The kept worktree stays after a take.
`wf.take` is refused in a parallel thunk (`take_in_thunk`), and a `workspace` that is
not a table is `invalid_take`.

What ends the run through `workflow.fail`, so the code and the log reach the
record: an activity failure of a call (`agent_input_refused`,
`agent_admission_refused`, `capability_not_granted`, `effect_outcome_unknown`,
`attempt_timed_out`), with the cause's code and the call's key; a child that settled other than `completed`, as `parallel_child_failed`
with its item, status and error; and a library refusal (`invalid_options`,
`unsupported_option`, `invalid_prompt`, `invalid_thunks`, `invalid_phase`,
`invalid_log`, `agent_in_thunk`, `invalid_defaults`, `invalid_take`, `take_in_thunk`, and the gate, steering and changes codes below). An engine limit ends the run directly with
the engine's own error and without the library's logs and phase: the attempt
ceiling's `resource_exhausted` and `run_deadline_exceeded` on a sequential
`agent` call (inside `parallel` they fail the child, so the run ends with
`parallel_child_failed`). The library does not raise a Lua error for its own
refusals; `parallel` only re-raises an error a thunk itself raised, after
resetting its guard.

The engine bounds the whole run tree, and the library counts none of it: 16
calls (each `agent` call and each `parallel` item is one), 4 live at once, a
30-minute deadline (about 2 sequential default calls), 1 MiB of results (an
item costs its reply plus its value), 1 MiB of inputs (pass paths, not file
contents) and 64 owned children, across both vendors. Every child shares the
run's one worktree, so keep `parallel` calls read-only, or write disjoint
paths, and keep build and fix rounds sequential. An item with `commands`, or a
Codex item with `Edit` or `Write`, can write too: two builds in one tree
collide. A call that takes earlier agent output in its prompt keeps
read-only tools.

```lua
local wf = require("centurion.workflow")

wf.phase("Review")
local reviews = wf.parallel({
  function() return "Review the change for correctness.", { schema = FINDINGS } end,
  function() return "Review the change for tests.", { schema = FINDINGS } end,
})

wf.phase("Verify")
local verdict = wf.agent("Keep only the findings that hold: " .. json.encode(wf.compact(reviews)), { schema = VERDICT })
if verdict == nil then
  return wf.fail("verify_not_completed", "the verify call did not complete")
end
return wf.finish({ verdict = verdict })
```

Keys are fixed by the order of the calls, so replay makes the same calls. A
child run holds the parent's `agent.run` grant and no more. The engine has no
log sink, so `wf.log` lines are durable only through the result or the failure. The
[review example](../examples/review/main.lua) is the full shape: parallel
reviewers, then one verify call. A thunk describes its call; it does not make
it, which is why a script that calls `agent` inside `parallel` must be
rewritten this way.

### Gates and steering

`wf.gate` and `wf.steering` let a person stop and steer a run. Both are sequential calls with keys from the same counter
(`phase-N.gate-M`, `phase-N.steer-M`), so replay makes the same calls. Neither
may run inside a `parallel` thunk (`gate_in_thunk`, `steering_in_thunk`), and
both end the run through `workflow.fail` when refused. Both are allowed in a
child run.

```lua
local approved, answer = wf.gate("spec", "Spec drafted at specs/spec.md. Approve the build?")
if not approved then
  -- The reason is the person's and stays in Centurion's store: name the gate and where to read it, never the reason.
  return wf.fail("spec_rejected", "the spec gate (" .. answer.key .. ") was rejected: centurion gate list <run>")
end
local notes = wf.steering()
```

- **`wf.gate(name, summary, opts)`** writes the gate (name, summary, the decisions it
  accepts) to Centurion's store, then records one engine `question` interaction
  whose prompt is only the reference `centurion gate <key>` (the key is
  `phase-N.gate-M`), and the run waits in `waiting_user`, holding no worker and
  no lease. `name` is 1 to 64 characters of `a-z`, `0-9`, `.`, `_` and `-`, and
  `summary` a non-empty UTF-8 string of at most 16 KiB (`invalid_gate`). It
  returns `approved, answer`, where `answer` is
  `{decision, key, reason, by_claimed, interaction_id}`; `decision` is `approve` or
  `reject`, `key` is the gate's key in the store (`phase-N.gate-M`), and the other
  fields are `nil` when there is none. Do not copy `reason` into `wf.fail` or
  `wf.log`: the engine stores both in the run's failure and completion record,
  and the reason is application data that belongs to the store (`centurion gate
  list`). The summary may quote agent output, so a reader treats it as untrusted
  text, and no code reads it as protocol. An option other than `revise` and
  `publication`, or a `revise` that is not a boolean, is refused (`invalid_gate`).
  `{ publication = id }`, the id `wf.publish_prepare` returned, makes the gate show a
  publication: its summary may then be 32 KiB and must hold the publication's block
  ([publish a branch](#publish-a-branch-with-centurionpublish1)); it cannot be combined with `revise`.
- **Two kinds of gate.** `wf.gate` asks for authority: it is an approval, which
  a person answers, or a reviewer workflow a person granted the action. A
  delegated actor is refused whatever it sends (`approval_needs_person`). `wf.ask(name, summary, opts)`
  asks for information: it is a question, which a person or a delegated actor
  holding `question.answer` answers with `centurion gate answer TARGET ANSWER`.
  With `opts.choices` (1 to 7 distinct words of `a-z`, `0-9`, `_` and `-`, at
  most 32 characters, none of `approve`, `reject`, `revise` or `answer`) the
  answer is one of them; without, it is free text of 1 to 8192 bytes. It
  returns `value, answer`, with `value` the word or the text from Centurion's
  store (nil when the engine was answered some other way) and `answer` =
  `{key, reason, by_claimed, interaction_id}`. It takes the same grants,
  summary bound (16 KiB) and store calls as `wf.gate`. Never act on a
  question's answer as on an approval: ask with `wf.gate` for anything that
  needs a yes.
- **Grants and installation.** A bundle that gates declares `store.put` with
  `{"records": ["gate", "gate_settlement"]}` and `store.read` with
  `{"records": ["gate_answer", "steering_note"]}` beside its other grants (a
  child that gates names both capabilities in the parent's `grants` list), and
  is installed from a file: a script run cannot gate. `wf.gate` makes up to four
  store calls (the record, up to two to read the answer, the outcome), so a
  workflow that counts attempts reserves 4 for each gate. A store that cannot be
  used ends the run `store_unavailable`, `record_conflict` or `store_mismatch`,
  before the gate is asked.
- **The decision fails closed.** The engine's answer is read for its decision
  only: a JSON object `{"decision": "approve" | "reject", "interaction_id"?,
  "answer_id"?}` (what `centurion gate approve|reject` sends), or the plain text
  `approve`. Any other text, and a JSON object without a valid decision, is a
  reject. A typo can stop a run and cannot approve one. The reason and
  `by_claimed` come from the answer attempt the command recorded in the store,
  which `wf.gate` reads when the engine's answer names one and uses only if it
  names the same decision and interaction. `by_claimed` is the principal that
  answered: a copy, not an authority, until the daemon stamps actors. An answer
  from the engine's own `interaction answer` settles the decision and has no
  reason, since the text of a raw answer is not read as a reason. The outcome is
  recorded in the store either way.
- **No expiry.** A gate waits until it is answered or the run is cancelled.
- **The run deadline must cover the wait.** The run deadline (default 30
  minutes) is absolute and is checked when an activity is claimed. A gate held
  open past it lets the run go on, and the next `wf.agent` call ends it with
  `run_deadline_exceeded` (a bare engine error, with no library logs). A run
  that waits at a gate needs a `run_deadline_ms` that covers the human wait;
  until the host's budget profile does, gates suit only short waits.
- **`wf.steering()`** reads the `centurion.steer` signals sent to the run and
  returns the notes they point at, oldest first, as `{note, by_claimed,
  note_id}`. `centurion steer` records the note in Centurion's store and the
  signal carries only its id, so the drain reads the ids with one `store.read`
  call (up to two attempts; a workflow that counts attempts reserves 2 for each
  drain that may receive a note) and needs `store.read` for `steering_note`. It
  reads without waiting and stops at an empty inbox or 32 signals. A signal that
  has no note id (a raw `run signal` with text), a repeated id, and an id with
  no note addressed to this run are logged and skipped. A store that cannot be
  read ends the run `store_unavailable` or `store_mismatch`. A note sent after a
  call waits for the next call. The **conductor** (the root run) owns the drain: call it
  between stages and pass the notes to children as input. A child does not
  drain, because the signal goes to the root run. `wf.steering` takes no
  argument (`invalid_steering`). Notes are untrusted text.
- **`wf.ready()`** reads the `spec.ready` signals sent to the run, oldest
  first, as `{verdict_id, blob}`, without waiting, up to 32 a call. `centurion
  spec ready` (the operation `centurion.spec.ready`)
  records a ready verdict on the conductor's current spec version in
  Centurion's store and signals the conductor with the ids only. A run that
  waits at the spec gate keeps waiting: ready is a verdict, not an answer, and
  only `begin` (approve or reject) settles the gate. The drain reads no store
  row; compare each blob with the current version and ignore the others. The
  delivery conductor drains before each spec gate and asks a version marked
  ready without `revise`. A payload that is not a verdict is logged and
  skipped. `wf.ready` takes no argument (`invalid_ready`) and is refused in a
  parallel thunk (`ready_in_thunk`).
- **Answer from a terminal.** A person lists a run tree's gates with
  `centurion gate list <run>`, answers one with `centurion gate approve <id>` or
  `centurion gate reject <id> --reason '...'` (the command records the answer in
  the store first), and steers with
  `centurion steer <run> '<note>'`. A gate is named by its interaction id; a
  run id works only when exactly one gate is pending in its tree (`--gate NAME`
  picks by name), and the command prints the id it took. `by_claimed` is the
  acting principal, set by the command and never by a flag. `centurion gate list
  <run> --json` is `centurion.gates.v1`, from the store. When `centuriond`
  serves the database, both commands are its operations `centurion.gate.answer`
  and `centurion.steer`:
  the caller's actor must hold `begin` (the `spec` gate), `gate.answer` (any
  other approval), `question.answer` (a question) or `steer`, the store records who acted under which grant, and
  `gate approve|reject` take only those two decisions. Another program uses the
  [run contract](../../../../../docs/run-contract.md). The daemon withholds
  the engine's own `interaction answer` and `run signal`; in-process
  (`--local`, or `--daemon never`), a process of the same user can still use
  them, which is not a rule about who may approve. A workflow author, a skill
  or a sub-agent never runs these commands to answer or steer.

### The workspace snapshot

`wf.changes(label)` reads what the run's agents changed in the shared worktree,
read-only. It is one `centurion.workspace@1` call under the key
`phase-N.changes-M`, which it also passes as the snapshot's key, and the bundle's manifest needs a second grant,
`workspace.changes`, with the same repository as `agent.run`:

```json
{ "capability": "workspace.changes", "limits": { "repository": "/abs/path/to/repo" } }
```

```lua
wf.phase("Review")
local snapshot, err = wf.changes("after the build")
if snapshot == nil then
  wf.log("no snapshot: " .. err.error) -- "no_worktree" or "git_failed"
end
local approved = wf.gate("build", "Review the change before the merge step")
```

- **Call it before each gate,** so the person who answers sees what changed.
  `label` is optional text of at most 128 bytes without control characters
  (`invalid_changes`); it names the snapshot in the store, and it is not an input
  to git.
- **The store is the record**. A successful snapshot is written to Centurion's store by the
  capability, under the root run, this run and the key; the first snapshot under
  a key stays, so a repeated call returns it. `centurion workspace history ROOT
  [--run R] [--json]` reads it (`centurion.workspace.v1`), and a reader reads that
  command, never `run effects`, which holds a reference only. You grant nothing
  for it: the store is written by the capability, and no `store.put` grant can
  write a snapshot. A store that cannot record the snapshot ends the run
  `store_unavailable`; `no_worktree` and `git_failed` record nothing.
- **It returns** `{base_commit, head, files, diff, truncated}`. `files` has at
  most 256 entries of `{path, status, added, removed}` (`status` is `A`, `M`, `D`,
  `T`, or `?` for a new file that is not ignored; a path cut at 1,024 bytes has
  `path_truncated`; a path where the worktree differs from `head`, work no commit
  holds yet, has `uncommitted`). `diff` is the unified diff against `base_commit`, new files
  included, ignored files never, at most 32 KiB, so `truncated` can be true and a
  large change can hide in it. Read `truncated` before trusting the diff.
- **A value, not a failure.** `nil, reply` with `reply.error` `no_worktree` (no
  agent call has made the worktree yet, and this call does not make one) or
  `git_failed`. A missing grant, a script run or a malformed call ends the run
  (`capability_not_granted`, `workspace_admission_refused`).
- **A branch probe, for the first call of a run.** A raw `centurion.workspace@1` call with `{label, branch}` (a plain branch
  name) asks the repository whether that local branch exists and returns `{branch_exists = true | false}`; it reads no
  worktree, so it works before any agent call made one. `wf.changes` does not send it. The delivery conductor uses it to
  refuse a branch a rejected run left behind. A raw call that is not a probe needs `{label, key}`, with a key of 1 to
  64 characters of letters, digits and `._-`.
- **Sequential only.** It is refused inside a `parallel` thunk
  (`changes_in_thunk`). It describes the whole shared worktree, so the writes of
  parallel children are mixed in it.
- **Untrusted text.** The diff holds file contents the agent wrote. Do not
  put it into a prompt that has `Edit` or `Write`, and know that a secret an agent
  wrote lands in Centurion's store and in the run's history (the activity's
  result). Replay returns the recorded snapshot and reads nothing.

### Reading what the CLI recorded

`centurion.store-read@1` reads rows of Centurion's own store that a workflow
cannot write: a gate's answers and steering notes. `wf.gate` and `wf.steering` will use it; a bundle that calls
it directly declares the grant

```json
{ "capability": "store.read", "limits": { "records": ["gate_answer", "steering_note"] } }
```

```lua
local body = workflow.activity("phase-1.gate-1.answer", "centurion.store-read@1",
  json.encode({ record = "gate_answer", keys = { "phase-1.gate-1/" .. answer_id } }))
local read = json.decode(body)  -- {record, run_id, items = {{key, sha256, value}}, missing = {...}}
```

- **Keys.** 1 to 32 distinct keys. A gate answer's key is the gate key, a slash
  and the answer id; a steering note's key is its note id.
- **Scope.** Your own root run's rows only. A gate answer is found only under a gate
  that run itself opened, and a note only when it is addressed to that run. Anything
  else, and anything that does not exist, is in `missing`; the call does not say
  which.
- **It changes nothing and repeats safely.** A replayed run does not read again,
  and the result is a by-product in the history: the store is the record. A grant
  naming another kind, or none, is refused when the run starts.
- **Failures** end the run unless you use `try_activity`: `store_mismatch` (the
  store belongs to another engine database), `store_unavailable` (no store, or
  one a newer Centurion wrote), `record_not_granted`, `invalid_input`.

### Spec versions and comments

A chain that lets a person comment on a spec records each version of it in Centurion's
store, opens its gate to a `revise` answer and reads the comments from the store. The bundle's manifest needs the grant `store.document` with the same
repository as `agent.run`. The activity `centurion.store-document@1` writes each version to Centurion's
store, a file the host names and no bundle can change, and reads a stored batch from it.

```lua
local version = wf.spec_version("docs/spec.md")        -- {run_id, revision, path, blob, bytes, lines, text, created}
local approved, answer = wf.gate("spec", "Spec v1, blob " .. version.blob, { revise = true })
if answer.decision == "revise" then
  local batch, info = wf.spec_batch(answer.batch)       -- the batch the person stored, or nil
  if batch then
    local valid, code, why = delivery.validate_batch(batch, version, answer.key)
  end
end
```

- **`wf.spec_version(path, answered)`** reads `path`, a relative path in the
  root run's worktree, through `centurion.store-document@1` under the key `phase-N.document-M`,
  and writes the version to Centurion's store under the root run and this run
  before the call completes. The version's `blob` is the git blob id of the file's
  bytes in the repository's object format, the id the spec commit holds; `lines` is
  the line count; `text` is the file (UTF-8, at most 64 KiB, untrusted); `revision`
  counts the versions this run recorded, from 1; `run_id` is the root run's id, the
  one `centurion annotate` takes; `created` is false when the identical version was
  already stored, as after a retry past the commit. `answered` is `{batch_id,
  answers = {{id, verdict, text}, ...}}` (verdict `applied`, `declined` or
  `answered`): the stored batch this version answers and exactly one answer for each
  of its comments, written in the same transaction and not echoed. It returns `nil,
  reply` with `reply.error` `no_worktree`, `git_failed`, `spec_unreadable` (a link,
  a missing or non-regular file, not UTF-8), `spec_too_large`, `store_unavailable`
  (no store is configured, or it cannot be opened or written) or `record_conflict`
  (this revision is stored with other content, as when the file changed between a
  committed write and its retry); a failed call uses no revision. A path with `..`
  or a `.git` segment, or an `answered` that does not match a batch of this run's
  store, fails the run (`spec_input_refused`); a bad path or `answered` shape is
  `invalid_spec`.
- **`wf.gate(..., { revise = true })`** records the gate in the store with the
  answers `approve`, `reject` and `revise`; the gate's row is what makes it a
  revise gate, the summary is stored as written and the engine's prompt stays the
  reference `centurion gate <key>`. It reads
  `{"decision":"revise","batch":<64 hex digits>,"interaction_id"?,"answer_id"?}` as a
  third answer: it returns `false, answer` with `answer.decision == "revise"`,
  `answer.batch` and `answer.key`. The answer carries no comments, and `by_claimed`
  comes from the attempt `annotate send` recorded in the store. Without the option, or
  with a batch that is not an id, `revise` is an unrecognised answer and rejects.
- **`wf.spec_batch(batch_id)`** reads the stored batch of this root run and this
  run whose id is `batch_id`, with one activity call under the key `phase-N.document-M`,
  and returns it, or `nil, {error = "batch_missing"}` when the store holds none
  (another run's batch, a batch that was never stored and a store file that does not
  exist yet are all missing), or `{error = "store_unavailable"}`. A batch is a
  record, not a message: reading it twice finds it twice, and there is no signal to
  drain. The batch is unvalidated and its text is untrusted.
- **`delivery.validate_batch(batch, version, gate_key)`** returns the batch, or `nil,
  code, message`: `invalid_batch` (a shape or bound: kinds `delete`, `insert`,
  `replace`, `remark`; at most 64 comments and 60 KiB; text at most 2 KiB;
  replacement required for `insert` and `replace` and refused otherwise) or
  `stale_version` (another blob, spec path or gate key; a range past the version; a
  quote that is not the lines' text). `gate_key` is the `answer.key` of the revise
  answer. A batch names its gate by `gate_run_id` (the conductor) and `gate_key`;
  `wf.spec_batch` reads only the batches of the calling run, so the run is already
  the caller's.
- **Sequential only.** Both calls are refused inside a `parallel` thunk
  (`spec_in_thunk`).
- **A person sends comments with `centurion annotate`**:
  `show RUN [--conductor ID]` prints the latest spec version, read from Centurion's
  store without migrating it (no daemon, no effect capture; `no_version` when none
  is recorded); `history RUN [--json]` prints everything the store holds of the run's
  spec, as `centurion.spec.v1`; `add RUN --lines A[-B]
  --kind K --text T [--with R]`, `list RUN [--json]` (the drafts, then the sent batches with each
  comment's answer, from the store) and `drop RUN ID` keep drafts
  in a file on the client's machine (the `quote` is taken from the version;
  `by_claimed` is the principal, with no `--by`); `send RUN` builds one batch of
  the drafts, checks that the store holds the gate's conductor's latest version with
  the drafts' blob, stores the batch, then answers the pending revise gate by its
  interaction id with `{"decision":"revise","batch":id,"interaction_id","answer_id"}`
  after recording that attempt in the store; it prints the store's path.
  Every check comes before any write, and a send refuses with `no_revise_gate` (no
  pending spec gate whose record in the store takes `revise`; nothing is stored),
  `no_version` (the store holds no version of this gate's conductor with the drafts'
  blob: nothing to comment on, or `CENTURION_STORE` names a store the run does not
  write; no file is created), `stale_version` (a draft is on an older version),
  `too_many_comments`, `batch_too_large`, `too_many_batches` or `ambiguous_gate`. A
  batch binds the gate it answers and is stored under its id, so a rerun after a
  failure writes nothing new: the batch is already there and the gate is answered
  under the same key. A rerun decides from the store, never from an engine answer's
  text. The drafts are dropped only when the revise is known to have taken effect:
  the gate's recorded outcome is this send's revise and the store holds a version
  that answers the batch. When the outcome is this send's revise but no such version
  exists yet, the rerun reports it pending and keeps the drafts and the send record.
  When the engine's question is answered and the run has not recorded the outcome
  yet (the workflow writes it after it resumes), the gate is `unsettled`: the rerun
  sends nothing, keeps the drafts and exits 0, to be run again once the run has
  continued. When the gate was settled otherwise (rejected, or answered with another
  batch's revise), the revise took no effect: the rerun fails with `gate_answered`,
  keeps the drafts and clears the send record. The
  same holds when another answer settles the gate between the stored batch and the
  revise answer: the engine refuses the revise answer as a conflict, or as an
  illegal state when the gate expired, was cancelled or its run cannot take an answer
  now, and the command reports `gate_answered` at once. An identical revise answer
  that was already committed, as an earlier attempt of the same command would leave
  it, counts as sent (`already answered`). A test stores a batch with
  `centurion.store`'s `put_spec_batch` under the run's id as root and conductor.
- **The revision loop** is the delivery conductor's use of these calls
  (see the [delivery chain reference](delivery-chain.md#comment-on-the-spec)).
  Copy its shape for a gate that revises something else: record the version, open the gate with `{revise = true}`
  (only while revisions are left: the gate after the last drops the option), on `revise` read the stored batch with `wf.spec_batch`, validate
  with `delivery.validate_batch(batch, version, answer.key)`, ask the gate again with the reason when the
  batch is missing or stale (at most `delivery.MAX_REASKS` in a row), run a child that holds `agent.run` only and
  returns answers, check them with `delivery.validate_revision(answers, batch.comments)` (exactly one for each comment id),
  check with `delivery.revision_in_bounds(before, after, path)` that only the spec changed between two `wf.changes`
  snapshots, record the next version with `wf.spec_version(path, {batch_id = batch.batch_id, answers = revised.answers})` and ask
  again with `delivery.render_answers` and `delivery.render_spec_change`. Put the comments in the child's prompt with
  `delivery.render_comments`, which quotes every line of them as data.

### A reviewer workflow: `centurion.review@1`

A workflow may comment on a spec, mark a version ready or answer a gate, as a
reviewer, through the activity `centurion.review@1` over the capability
`spec.review`. The manifest needs the grant `{"capability":
"spec.review"}` with no limits; a grant with limits is refused when the run
starts.

```lua
local body = workflow.activity("review-1", "centurion.review@1", json.encode({
  op = "send", run_id = target, blob = version_blob,
  comments = { { id = "c1", kind = "remark", lines = { start = 2, ["end"] = 2 }, quote = "Line two.", text = "Why?" } },
}))
local reply = json.decode(body)   -- the operation's result, or {error, reason, message}
```

- **Ops**, each with closed inputs: `send` (`run_id`, `conductor_run_id?`,
  `blob`, `comments`: one batch, as `centurion annotate send`), `ready`
  (`run_id`, `conductor_run_id?`, `blob`: a ready verdict, as `centurion spec
  ready`) and `answer` (`target`, `gate?`, `decision` `approve` or `reject`,
  `reason?`: a gate answer, as `centurion gate approve|reject`). Any other key,
  `request_key` included, fails the call `review_input_refused`.
- **The actor is the workflow**: the bundle of the calling run, which a person
  must have added with `centurion actor add workflow NAME --bundle B`. What it
  may do is that actor's action grants (`comment`, `ready`, `begin` for the
  spec gate, `gate.answer` for the others), given with `centurion actor
  grant`, never anything in a run's input. Without an actor the reply is
  `{"error": "not_found", "reason": "actor_not_found"}`; without the grant,
  `{"error": "invalid", "reason": "not_granted"}`. The store records the
  workflow as the actor, and `centurion annotate history --json` shows its
  batch as it shows a person's, with `actor_kind` `workflow` and `by_claimed`
  the bundle.
- **The run acted on** must be owned by the principal that owns the calling
  run's root; another is `not_found`. Every other refusal is the operation's
  (`no_revise_gate`, `stale_version`, `version_ready`, ...), in `reason`.
- **Only an installed bundle** is a reviewer: a run whose code or grants a
  script fixed fails `review_admission_refused`. The capability acts only in
  a process that serves the database, such as `centuriond`; elsewhere the call
  fails `review_unavailable`.
- **A retry replays.** The request key derives from the activity and the call,
  so a retried activity sends the same request, and the engine and the store
  replay it.

## Model turns and tools

A model turn is one call of `centurion.turn@1` over the `turn.call`
capability: one turn of Claude Code or Codex
with no tool of the vendor's own, in an empty private directory. The workflow
holds the conversation; Centurion's tools are activities the workflow runs
when the model asks for them. The
[read-and-answer example](../examples/read-and-answer/main.lua) is a loop
with the read tool.

On Claude Code and Codex a tool is not one of the vendor's own: the model asks
for it in its reply. The turn's system text says so and lists each tool with its
`description`, after the request's `system`, so write the description for the
model. The descriptions together are cut to 64 KiB.

```lua
local wf = require("centurion.workflow")
local result = wf.tool_loop({
  vendor = "claude", model = "sonnet", effort = "low",
  system = "Answer from the repository's files.",
  messages = { { role = "user", content = { { type = "text", text = "What colour is the sky?" } } } },
  tools = { wf.tools.read_file },
  response_schema = { ... },
  max_budget_usd = 0.4, deadline_ms = 120000,
}, { max_turns = 6 })
```

- **Messages** are `{role, content}` with role `user` or `assistant`, and
  content a list of blocks: `{type="text", text}`, `{type="json", value}`,
  `{type="tool_use", id, name, input}` (assistant only) and
  `{type="tool_result", tool_use_id, content, is_error}` (user only). Every
  `tool_use` is answered by exactly one `tool_result` in the next message, and
  the conversation ends with a user message. The turn renders them as one
  transcript and sends it on the CLI's stdin; a request is at most 256 KiB.
- **`wf.model(request)`** makes one turn under the key `phase-<n>.turn-<m>`
  and returns its reply: `outcome`, `content`, `stop_reason` (`end_turn` or
  `tool_use`), `structured` (the answer when `response_schema` is given) and
  `model_calls`, a list of `{kind="model", vendor, model, usage, cost_usd,
  billing, latency_ms, backend_version}`. Codex reports no cost, so
  Centurion estimates it: `billing` is `codex_list_price_estimate` with the
  `cost_usd` from the pinned list prices, `subscription` with a `cost_usd` of
  0 when Codex is signed in with a ChatGPT plan, or `codex_unpriced` with a null
  `cost_usd` for a model the table lacks (`tokens_only` in older rows). Each finished turn, and
  each agent call, is also a row in Centurion's store, whatever the workflow
  does with the reply; `centurion run metrics RUN` sums them by vendor and
  model (calls, outcomes, tokens, cost, p50 and p95 latency).
- **`wf.tool_loop(request, opts)`** repeats turns: each tool call the model
  asks for runs as its own activity, one after another, under
  `phase-<n>.loop-<k>.turn-<m>.call-<id>`, and the results go back in one user
  message. An unknown tool, or a tool activity that failed, becomes a
  `tool_result` with `is_error = true` that the model sees; the run goes on.
  It returns `{outcome, reason, content, structured, messages, model_calls,
  tool_calls}`, each tool call with its `name`, `id`, `key`, `outcome` (the
  tool's own, such as `read`; `unknown_tool`; `activity_failed`) and
  `failed`; `outcome` is `completed`, `turn_limit` (after
  `opts.max_turns`, default 8, at most 32), `budget_exceeded` (a Claude or
  anthropic loop's `max_budget_usd` is spent across its turns) or the outcome
  of a turn that did not complete. `opts.parallel` is refused until it is built.
- **A turn's outcomes**: `completed`; `vendor_action_used` (the vendor tried a
  tool or a command of its own: its answer is dropped); `invalid_output` (a
  reply with neither an answer nor tool calls); `vendor_failed`,
  `deadline_exceeded`, `cancelled`, `evidence_failure` and
  `backend_unavailable`. They are values. A request outside the grant fails
  the activity `turn_input_refused`, and a run whose bundle was not installed
  from a file `turn_admission_refused`; both end the run.
- **Tools**: `wf.tool({name, description, input_schema, activity})` defines
  one; `wf.tools.read_file` is Centurion's read tool. A member of a tool's
  input that is JSON null is dropped before its activity runs, so an
  optional member can be written as nullable in the strict subset.
- **`centurion.read_file@1`** takes `{path, offset?, length?}`, a path
  relative to the granted repository, and reads one regular file, following
  no symbolic link on the way. It returns `{outcome, content, encoding
  (utf8 or base64), size, offset, truncated, sha256}`; `outcome` is `read`,
  `refused` (a path outside the repository), `not_found`, `not_a_file`,
  `symlink`, `too_large` or `io_error`. Reads are capped by the grant's
  `max_read_bytes`.
- **Codex** takes the same request with `vendor = "codex"`: no
  `max_budget_usd`, and the response schema and every tool's input schema in
  the strict subset (every object lists all its properties in `required` and
  sets `additionalProperties` to false, and every `const` has a `type` beside
  it). The grant's `max_run_tokens` bounds
  its turns across the run tree.
- **The Anthropic API** takes the same request with `vendor = "anthropic"`
  and a full model id, such as `claude-opus-5-5`: Centurion calls the Messages API itself, streaming,
  with the key from `ANTHROPIC_API_KEY` in the environment of `centurion`
  or `centuriond` (never in Lua, the bundle or the history). The effort is
  `low`, `medium`, `high`, `xhigh` or `max`; `max_budget_usd` is optional
  and at most the grant's, and the turn stops at it with the outcome
  `budget_exceeded`. A thinking block comes back as
  `{type="opaque", vendor="anthropic", block}`, the API's block as it came, in the assistant's content:
  keep it where it is, unchanged, and the next turn sends it back. Tool call
  ids are the API's own. Its `model_calls` entry has `billing`
  `api_list_price` with `cost_usd` from Centurion's dated price table, or
  `api_unpriced` with a null cost for a model the table does not list (a
  budget on such a model is refused before any request). More outcomes:
  `rate_limited` (with `retry_after_ms`, after two retries) and
  `backend_unavailable` with a reason (`no ANTHROPIC_API_KEY`, `libcurl`,
  `base_url`, `unpriced_model`). Check a loop against a fake server on
  127.0.0.1 named by `config.toml`'s `[anthropic] base_url`; never the real
  API without the user's go-ahead.
- **Replay** reads every turn and every read from history: the vendor runs
  once per turn however often the workflow replays.
- **Replaying a loop against recordings** is a new run, not `run replay`: its
  Lua runs in full and only `turn.call` is answered, from a recordings file,
  by the SHA-256 of the turn's input (without `max_budget_usd` and
  `deadline_ms`); a turn the file lacks fails `not_recorded`, so any change to
  the system text, messages, tools, schema, model or effort needs the
  recordings refreshed. `agent.run` and `session.run` fail `not_replayable`:
  a workflow that calls `wf.agent` is checked live only. `centurion recording
  export RUN [--out FILE]` writes a finished run's turns as that file (a run
  that captured metadata only is refused by name). A replay runs over a
  database of its own, never `centuriond`'s.

## Evals

An eval is `<name>_eval.lua` beside the bundle it checks, run by `centurion eval`
([guide](../../../../../docs/guides/write-an-eval.md)). The file returns
`{target?, cases | cases_from, checks?, scorers?, thresholds?, grants?, concurrency?}`
(at least one of `checks` and `scorers`) and runs in the sandbox with `require("centurion.workflow")` and
`require("centurion.eval")` available; any other key is refused. `target`, when
present, is `{activity = "type@N"}`; `target.bundle` is refused.

- A case is `{name, input, ...}`; `input` must satisfy the target's input
  contract. At most 64 cases. `cases_from` lists JSON files under
  `testdata/<name>_eval/`.
- A check is `function(case, output) return ok, note end`: `true` or `false`
  and an optional note (at most 512 bytes), kept in `checks` by name. A scorer is
  `function(case, output) return score, note end`: a number from 0 to 1 and an
  optional note, kept in `scorers`; `thresholds` name scorers. A name is used once
  across both, and an eval has at most 32 of the two together. A check that
  returns a number, or a scorer that returns a boolean, is refused with a message
  that names the other. Either may call `wf.model` as a judge; that turn is
  recorded and replayed like the target's, so a judge needs the same grant
  (`turn.call`) as the target. Where a model judges, write a scorer.
- The sandbox has no `string.find`, `string.match`, `string.gmatch` or
  `string.gsub`, but it has `regex`, over RE2: `regex.find(subject, pattern, init?)`,
  `regex.match`, `regex.gmatch`, `regex.gsub` and `regex.escape`, so a check
  finds words with `regex.find(text, "\\bteal\\b")` and looks for plain text
  with `regex.find(text, regex.escape(needle))`.
- `centurion eval --new DIR` writes `<entry>_eval.lua` beside the bundle in
  `DIR`, with an example case that has the input fields the bundle requires and
  an example check that fails until you replace it. The text report prints one
  line for each case and details for what failed; `--verbose` lists every check
  and the run ids.
- The eval holds the grants, not the target: a child run holds its parent's
  grants narrowed. `grants` in the file replace the target bundle's; a
  relative `repository` limit resolves against `testdata/<name>_eval/`.
- Checks and then scorers run in the eval's own run, after the case's child run
  completes, with fixed keys, so replay of the eval makes the same calls.
- The output a check or scorer gets is what the target completed with. A bundle that
  ends in `wf.finish` completes with `{result, logs, phase}`; one that ends in
  `workflow.complete(json.encode(value))` completes with `value`, which is the
  easier shape to score.
- Examples to copy: [`lua/turn_eval.lua`](../../../../../lua/turn_eval.lua) (an
  activity target with its own grants, Claude Code and Codex cases),
  [read-and-answer](../examples/read-and-answer/main_eval.lua) (a loop over a
  fixture repository, which needs `git init` in its testdata folder) and
  [diff-summary](../examples/diff-summary/main_eval.lua) (`cases_from`, checks
  that read a two-vendor loop). The turn eval's recordings are from a live run;
  the examples' come from the fake `claude` and `codex`; see [the guide](../../../../../docs/guides/write-an-eval.md#the-evals-that-ship).

## The delivery chain's module and stage bundles

`require("centurion.delivery")` is the pure data layer of the delivery
chain: the schemas the stages pass to the agent, fail-closed validators and
`decide`. The host embeds it beside `centurion.workflow`. Its functions never
raise for bad data: a validator returns the normalized value, or `nil` and a
message.

| Function | Use |
|---|---|
| `delivery.schemas.plan`, `.findings`, `.verdict` | The JSON schemas (each under 16 KiB) for the `schema` option of `wf.agent`. A reply is validated again: a schema is a request, not a guarantee. |
| `delivery.validate_plan(plan, {check_programs, attempts_left?, fix_rounds?, acceptance?, lenses?})` | A plan is `{summary, steps}` of 1 to 12 steps, each `{id, title, instructions, commit, paths, checks}` with at most 4 checks `{name, argv}`. Refused: an unknown key, a duplicate id, an absolute path, a `..` or `.git` segment, an `argv[1]` that is not a bare name from `check_programs` or is `git`, a bound exceeded, and a worst case of attempts above `attempts_left`. |
| `delivery.worst_case_attempts(plan, opts)`, `delivery.step_attempts(step, fix_rounds)` | The attempts a round costs at most: per step `(checks + 3) * (1 + fix_rounds) + 2`, plus the acceptance checks and a review (`1 + lenses`). |
| `delivery.render_plan(plan, limit?)` | The plan as text for the plan gate, cut to 12 KiB on a character boundary. |
| `delivery.render_gate({before, snapshot}, limit)`, `delivery.listing_problem(snapshot)` | The text of a gate that shows the worktree: `before`, then every changed path by name (at most `delivery.LISTED_PATHS` = 64, each at most `delivery.LISTED_PATH_BYTES` = 100 bytes), then the diff, which alone is cut to `limit`. `listing_problem` returns `too_many_paths` or `path_not_listable` and a message when a snapshot has more or longer paths (`render_gate` then returns `nil`, the code and the message): end the run instead of asking. |
| `delivery.validate_findings(reply)` | `{summary, findings}`, at most 64 findings of `{severity: blocking, major, minor, nit; scope: build, plan; title; detail; path?; line?}`. |
| `delivery.validate_verdict(verdict)`, `delivery.merge_findings(lists)` | A verdict is the merged findings with the `actor` (`name@version`) that gave it. |
| `delivery.schemas.batch`, `delivery.validate_batch(batch, version, gate)`, `delivery.spec_lines(text)` | A spec comment batch's schema and validator (see [Spec versions and comments](#spec-versions-and-comments)); `spec_lines` splits a version's text on line feeds. |
| `delivery.schemas.revision`, `delivery.revise_input(input)`, `delivery.validate_revision(value, comments)`, `delivery.render_comments(comments)`, `delivery.render_answers(answers, comments, limit)`, `delivery.render_spec_change(before_text, after_text, limit)`, `delivery.revision_in_bounds(before, after, spec_path)` | The spec revision loop's data layer (see the revision loop above): the agent's answer schema and the revise stage's input, a validator that wants exactly one answer for each comment (text cut to 1 KiB and cleaned), the comments as quoted untrusted text for a prompt, the answers and the changed lines as gate text, and the check that only the spec differs between two snapshots. |
| `delivery.decide(state)` | `done`, `rework_build`, `rework_plan` or `escalate` from `{acceptance, steps, verdict, incomplete?, round, max_rounds, block_on_major?}`. Anything it cannot read, or a rework past the last round, is `escalate`; a failing acceptance check never gives `done`. |

The six stage bundles are in the plugin's
[`delivery/`](../../../delivery/README.md) directory, which `centurion delivery install` fills in and installs, with the
grant each stage needs. Read them as examples of
a stage that fails closed: an input it refuses ends the run with
`invalid_input`, and each stage names the code it fails with. The conductor, its
input and its gates are in the [delivery chain reference](delivery-chain.md).

The conductor's helpers in the module: `delivery.conductor_input(input)` (the
normalized input with its defaults, or `nil` and a message),
`delivery.stage_bounds(stage, opts)` (the most calls, attempts and child runs a
stage uses; `comments` and `revise` are the spec revision loop's), `delivery.rework_findings(state)` (the findings that send a round back,
validated, so a rework never starts from nothing), `delivery.render_pr(state)` (the
title and the body of the pull request, an escalated one starting with what failed; the
title is the prompt's first line cut at 72 bytes between words),
`delivery.cut_words(text, max)` (cuts to `max` bytes between words on a character boundary
and drops the spaces, commas, semicolons and colons the cut leaves),
`delivery.clean_text(text, max, fallback?)` (cuts to `max` bytes first, then drops control
characters, so it is cheap on any text) and `delivery.note_text(note)`.

## Run the examples

Put the Centurion executable on your path and use the example bundles in a fresh
database. `SKILL` is the skill's directory inside the plugin:
`<home>/share/centurion/plugins/centurion/skills/author-workflow` for an install, and
`plugins/centurion/skills/author-workflow` in a checkout. The fake `claude` and `codex` named below
(`src/host/testdata/`) are in a checkout, not in the install.

```sh
examples="$SKILL/examples"
trial=$(mktemp -d)
db="$trial/centurion.db"
centurion --database "$db" db migrate
centurion --database "$db" bundle install "$examples"
centurion --database "$db" --json run start example-sequence@1 --wait --local
centurion --database "$db" --json run start example-fan-out@1 --input '{"fail":false}' --wait --local
centurion --database "$db" --json run start example-fan-out@1 --input '{"fail":true}' --wait --local
```

The [sequence](../examples/sequence/main.lua) returns `["red","blue"]`.
The [fan-out](../examples/fan-out/main.lua) returns three keyed results
with `fail:false`. With `fail:true` the command exits nonzero and the
parent reports a structured failure for the count branch.
Use `centurion --database "$db" --json run history RUN_ID` with the returned
`id` to see child request and resolution events. Use live activity timing
to establish actual overlap in an end-to-end scenario run.

Installing the examples directory also installs `example-check@1` with its
placeholder worktree, which fails at the start of a run. To run the
[check example](../examples/check/bundle.json), copy it, replace
`/absolute/path/to/worktree` with a real directory holding `build.sh` and
`test.sh`, and install the copy in a fresh database.

```sh
check=$trial/check
checkdb="$trial/check.db"
mkdir -p "$check" "$trial/wt"
cp "$examples/check/bundle.json" "$examples/check/main.lua" "$check/"
sed -i.bak "s#/absolute/path/to/worktree#$trial/wt#" "$check/bundle.json" && rm "$check/bundle.json.bak"
printf 'echo building\n' > "$trial/wt/build.sh"
printf 'echo testing\n' > "$trial/wt/test.sh"
centurion --database "$checkdb" db migrate
centurion --database "$checkdb" bundle install "$check"
centurion --database "$checkdb" --json run start example-check@1 --wait --local
```

It completes with `passed: true`, `build: "building\n"` and
`test: "testing\n"`. A `test.sh` that exits nonzero makes the run fail with
`test_failed`.

The [review](../examples/review/main.lua) example needs the agent-call child
bundle as well as its own repository path. Install
[`library/agent-call`](../library/agent-call/bundle.json) (`centurion-agent-call@2`) with it, in the same
directory of bundles, and replace the placeholder in `review/bundle.json` as the
agent-answer steps below do. Run it against the fake `claude` with
`{"focus":"ok-findings"}`: three reviewers and one verify call complete, and
`reviewed` is 3. A focus without the marker leaves every reviewer's outcome
`invalid_stdout`, so every slot is nil and the run fails with
`no_review_completed`.

The [build-then-review](../examples/build-then-review/main.lua) example
needs a repository path in its grant, as the review example does, and runs
against both fakes: set `CENTURION_CLAUDE` to `src/host/testdata/fake-claude`
and `CENTURION_CODEX` to `src/host/testdata/fake-codex`. With
`{"focus":"stream-build ok-schema"}` the fake `claude` writes `BUILT.txt` and
reports one `make test`, and the fake `codex` returns a clean verdict: the run
completes with `summary` `built`, `vendors` `["claude","codex"]` and the
command in `commands`. A focus without a marker fails the run with
`build_not_completed` before Codex launches, and
`{"focus":"stream-build schema-unmet"}` fails it with `review_not_completed`.

The [diff-summary](../examples/diff-summary/main.lua) example needs no
repository: its grant is `turn.call` for both vendors. Install it from a fresh
database and run it against both fakes with a diff of two files
(`{"diff": "diff --git a/a.txt b/a.txt\n...\ndiff --git a/b.txt b/b.txt\n..."}`, whose lines the fakes read).
The run completes with `revised` true and both files in `files`; with one changed
file Codex's check finds nothing, `revised` is false and there are two turns,
not three. The workflow reads the changed files from the diff itself (renames by
their new path) and compares them with the summary's `files`, path by path: a
summary that leaves one out is sent back with the missing names, at most twice,
and then the run fails `files_not_named`. The result's `sent_back` counts the
returns. An input with no `diff --git` line fails `no_files_in_diff`, and
one made with `--no-prefix` fails `diff_without_prefixes`. Check
what a model must not get wrong this way, in the workflow. `centurion eval` runs it over three case diffs
([`main_eval.lua`](../examples/diff-summary/main_eval.lua)).

The [agent-answer](../examples/agent-answer/main.lua) example needs a real
repository path in its grant. Check a candidate with the repository's fake
`claude`: a real call costs money, and whether to make one is the operator's
decision. Copy the example, replace the placeholder with the repository's real path
(`pwd -P`, with no symlink in it), and run it:

```sh
trial=$(cd "$(mktemp -d)" && pwd -P)
repo="$trial/repo"
git init -q -b main "$repo"
echo "The sky is teal." >"$repo/NOTES.md"
git -C "$repo" add -A
git -C "$repo" -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init
mkdir "$trial/bundles"
cp -R "$examples/agent-answer" "$trial/bundles/"
sed -i.bak "s#/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH#$repo#" "$trial/bundles/agent-answer/bundle.json"
rm "$trial/bundles/agent-answer/bundle.json.bak"
export CENTURION_CLAUDE="$PWD/src/host/testdata/fake-claude" CENTURION_WORKTREES="$trial/worktrees"
db="$trial/agent.db"
centurion --database "$db" db migrate
centurion --database "$db" bundle install "$trial/bundles"
centurion --database "$db" --json run start example-agent-answer@1 --input '{"question":"ok-summary"}' --wait --local
```

The fake `claude` answers by a marker in the prompt, so the question
`ok-summary` makes it return `{"summary": ...}`; the run completes with that
summary. Installing the whole `examples` directory also installs the example
with its placeholder; a run of it then ends with the `launch_failure` outcome
and the workflow's `agent_not_completed` failure.
