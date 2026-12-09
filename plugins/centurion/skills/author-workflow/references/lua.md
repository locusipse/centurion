# Centurion Lua authoring reference

Use the [target engine's Lua surface and manifest schema](validation.md#use-the-target-build)
to choose the version. The sequence and fan-out examples use the v7 host surface and
require no activities or capability grants. The check example calls
`centurion.check@1` and needs a `process.exec` grant.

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
Centurion's default CLI registers two activities: `centurion.agent@1`
(ADR-0085), over the `agent.run` capability, and `centurion.check@1`
([below](#run-a-build-or-test-with-centurioncheck1)). A fixture activity or
a capability name alone does not establish an activity contract.

A bundle declares its root grants and the host decides whether to admit them.
Child runs inherit grants from the parent. On v11 and newer, a child can
narrow the inherited set where supported. For Impulsor work, see the
[session admission boundary](validation.md#hand-off-for-submission).

## Run a build or test with `centurion.check@1`

[`centurion.check@1`](https://github.com/locusipse/centurion/blob/main/docs/adr/0087-check-activity-and-process-exec-contract.md)
runs one granted command in the run's worktree and says whether it passed.
It needs a `process.exec` grant in the bundle (see
[the grant block](validation.md#grant-processexec-for-centurioncheck1)).
Without the grant the attempt fails with `capability_not_granted` before Lua
runs.

Input is a JSON object. Unknown keys are refused with `invalid_input`.

| Field | Meaning |
|---|---|
| `argv` | Required. 1 to 256 strings, no NUL, 256 KiB in total. `argv[0]` is a granted absolute path or a bare name equal to the basename of exactly one granted program. `PATH` is never searched. |
| `cwd` | Optional. A path relative to the grant's worktree, default `"."`. It must stay inside the worktree. |
| `env` | Optional. `{NAME: value}` for names the grant's `env.allow` lists, 64 KiB in total. Never put a secret here: the engine records the input verbatim. |
| `stdin` | Optional. UTF-8, at most 1 MiB. Absent, the program reads `/dev/null`. |
| `deadline_ms` | Optional. At most the grant's `max_deadline_ms`, which is also the default. |
| `name` | Optional. A string of at most 128 bytes, returned unchanged as `name`. Use it to label the check in results. |

Output is a JSON object with `name` (the input's, or `null`), `passed`,
`exit_status`, `signal`, `timed_out`, `stdout` and `stderr`. `passed` is
`exit_status == 0 and not timed_out`. `exit_status` is an integer, or `null`
when a signal ended the command, and `signal` is the number or `null`. Each
stream is `{text, truncated, lossy, bytes}`: `text` is valid UTF-8 bounded by
the grant's `max_output_bytes`, `lossy` says invalid bytes were replaced, and
`bytes` counts everything the command wrote.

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
itself could not run: `invalid_input`, `invalid_grant`, `program_not_granted`,
`cwd_outside_worktree`, `env_not_granted`, `deadline_over_ceiling`,
`spawn_failed`, `termination_unconfirmed`, `supervisor_error` or `cancelled`.
Every one of them has `retryable = false` except `cancelled`. Use
`workflow.try_activity` to handle a raised failure as a value.

A cancelled check may have run. `centurion.check@1` raises `cancelled` with
`retryable = true`, because the activity passes `again = true` and so declares
every program in the grant safe to repeat. Retrying it runs the command a
second time. Do not list a program that must never repeat in a grant that a
`centurion.check` workflow uses.

The [check example](../examples/check/main.lua) runs a build script and then a
test script this way and fails the workflow with the failing step's code.

## Run the examples

From the repository root, put the Centurion executable on your path and
use the example bundles in a fresh database.

```sh
examples=plugins/centurion/skills/author-workflow/examples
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
to establish actual overlap in a Workbench run.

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
