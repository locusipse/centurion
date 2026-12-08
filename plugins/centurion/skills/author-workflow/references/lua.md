# Centurion Lua authoring reference

Use the [target engine's Lua surface and manifest schema](validation.md#use-the-target-build)
to choose the version. The examples here use the v7 host surface and
require no activities or capability grants.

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
Centurion's default CLI currently has an empty extension activity registry.
A fixture activity or a capability name alone does not establish an
activity contract.

A bundle declares its root grants and the host decides whether to admit them.
Child runs inherit grants from the parent. On v11 and newer, a child can
narrow the inherited set where supported. For Impulsor work, see the
[session admission boundary](validation.md#hand-off-for-submission).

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
parent reports a structured failure for the count branch. Use
`centurion --database "$db" --json run history RUN_ID` with the returned
`id` to see child request and resolution events. Use live activity timing
to establish actual overlap in a Workbench run.
