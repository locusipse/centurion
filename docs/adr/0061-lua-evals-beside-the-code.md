# 0061 — Evals in Lua, in `<name>_eval.lua` beside the code they evaluate

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md#evals) set the goal: rerun the same evals as
models change, and measure the difference in efficiency and output. Everything
but the model is pinned, every call is measured, and blocks stay modular.

The owner's decisions on evals:

- **Beside the code, like Go's `_test.go`** (2026-12-05): an eval lives next
  to what it evaluates, named `<name>_eval.lua`.
- **Where files live** (2026-12-06): Centurion's Lua library folder is flat.
  It holds one file per activity, with its eval beside it, for example
  `claude_call.lua` and `claude_call_eval.lua`. Loops follow the same rule, and
  a bundle uses the same layout inside the bundle.
- **Declarative** (2026-12-06): an eval file returns a table of target, cases
  and scorers, not functions the runner finds by name.
- **When evals run** (2026-12-06): by default against recorded responses,
  which is free and fast; live only on request, through a flag or when a new
  model comes out.
- **Version pinning** (2026-12-06): every run records hashes of the loop, of
  every Lua activity file it used, and of the Centurion build.

An earlier draft of this ADR, in the same pull request, evaluated thin Lua
modules wrapping a native activity, and replayed a `replay` backend. The
owner's design makes model calls Lua activities over capabilities
([ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md)), so the
target is the activity file itself, and replay is a substitute capability
([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md) §3).
The file convention, the declarative shape, the command and the report stand.

## Decision

### 1. The file

```lua
-- claude_call_eval.lua, beside claude_call.lua
return {
  -- What is evaluated. Defaults to the sibling: "claude_call" here.
  target = "claude_call",

  -- Each case is an input, and what scorers may compare against.
  cases = {
    { name = "json reply",
      input = { model = "claude-sonnet-4-6", system = "Reply in JSON.",
                messages = {{ role = "user", content = {{ type = "text", text = "Name one prime." }} }},
                response_schema = { type = "object", properties = { prime = { type = "integer" } } } },
      expect = { stop_reason = "end_turn" } },
  },

  -- A scorer takes (case, output) and returns a pass (boolean) or a score
  -- (a number from 0 to 1), and a note.
  scorers = {
    parsed = function(_, out) return out.content[1].type == "json" end,
    stopped = function(case, out) return out.stop_reason == case.expect.stop_reason end,
    usage_reported = function(_, out) return out.model_calls[1].usage.output_tokens ~= nil end,
  },

  -- Optional. A case passes when every boolean scorer passes and every
  -- numeric score meets its threshold (default: no threshold).
  thresholds = {},
}
```

- **`target`** names a sibling Lua activity or loop. An activity is called as
  an activity with the case's input. A loop is run as a workflow with the
  case's input.
- **`cases`** is a list. `cases_from = "<pattern>"` reads a case set kept as
  files instead, and `testdata(path)` reads one file. Case files are part of
  the pinned inputs.
- **The eval's data folder** is `testdata/<name>_eval/`, one subfolder per
  eval, holding its case files and its recordings, the way Go keeps fixtures
  in `testdata` (decided by the owner on 2026-12-06; not final, and
  restructured later if it gets unwieldy). The eval file itself stays flat,
  beside its activity. The library folder's own name and place in this
  repository are chosen when it is created.
- **`scorers`** are plain Lua functions over the case and the target's
  output. They run in the engine's workflow sandbox, so they are deterministic
  and can't do I/O. A scorer that needs judgment, such as a model grading a
  summary, calls `claude_call` itself. That is then a recorded call like any
  other, and replayed like any other.

### 2. The command

```
centurion eval [--live] [--model M] [--json] [--run NAME] [packages…]
```

- **Packages are directories, as in `go test`.** `./...` means every
  `*_eval.lua` under the current directory. The default is `.`.
- **`--run NAME`** limits the run to evals and cases whose name matches, as
  `go test -run` does.
- **`--live`** makes real calls (§4). **`--model M`** overrides the model in
  every case. It requires `--live`, because a new model has no recordings, and
  an override must never silently replay the old model's results.
- **The exit status is the verdict:** 0 when every case passes, 1 when any
  case fails, and 2 for a usage error or an eval that doesn't load. It drops
  into CI as one step.

### 3. How an eval runs: as engine runs, recorded like any other

- **One parent run per eval file:** the framework's `eval` workflow, which
  loads the eval file as a module (engine ADR-0029,
  [accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
- **One child run per case** (engine ADR-0015 fan-out), with a concurrency
  bound. Each child calls the target and returns its output. The parent
  applies the scorers, then completes with the results.
- **Grants:** an eval run is granted what its target needs, and no more. For
  `claude_call` and `codex_call` that is `process.exec` limited to their
  program, and `clock`.
- **Every case is an inspectable run.** Its capability calls are in the
  effect log, and its model calls' metrics are in the target's result.
- **The tree child ceiling (64 by default) caps the cases per eval file**
  until the engine makes it configurable. The runner refuses a larger case set,
  naming the limit, rather than failing part-way.

### 4. Recorded by default, live on request

- **Without `--live`,** the eval's runs use replay substitutes for
  `process.exec`
  ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
  §3). The target's Lua runs in full against recorded output. A missing
  recording fails the case as `not_recorded`, naming the call.
- **With `--live`,** the real capabilities run, the calls land in the effect
  log, and the eval's recordings are refreshed by exporting them from it
  ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
  §4). An eval never reads an earlier run in the database.
- **"When a new model comes out"** is `centurion eval --live --model M`. What
  triggers it, such as a CI job watching a model list, is not designed here.

### 5. Pinned, so a rerun differs only in the model

The parent run records:

- the hashes of the eval file, of the target, and of every Lua activity file
  and module the cases ran (engine ADR-0029 and ADR-0031 pin them per run and
  per attempt);
- the hash of the Centurion build;
- the hashes of the case files and recordings;
- the model override.

Every run records the hashes of its loop, its Lua activity files and the
Centurion build (direction, decided 2026-12-06), so an eval's runs carry
them already. A rerun can say exactly what differs.

### 6. The report, and metrics

- **One block per eval file, then a summary:**
  - each case's pass or fail and its scores;
  - the file's metrics, from its runs' `model_calls`: calls, input and output
    tokens, cost, p50 and p95 latency, and how many calls were replayed;
  - the run ids, so `centurion run show` or the live view opens any case.
- **`--json`** writes the same as one JSON document, for export to the team's
  dashboards. Centurion doesn't build charts.
- **Comparing two models** is two `--live --json` reports side by side in
  this slice. A built-in comparison view comes later, from the same history.

## Alternatives rejected

- **Go-style functions** (`function eval_x(e) … end`). The owner chose
  declarative cases: a case set reads as data, can come from files, and lets
  the runner fan cases out without running user code first.
- **Evals in a separate tree** (`evals/`). They drift from the code. The
  owner put them beside it.
- **Scorers outside the sandbox.** Scorers must be deterministic and replay
  with the run. The sandbox gives both.
- **Live by default.** Every eval run would cost plan time or money, and CI
  would need a login.
- **Replaying at the model call** (the earlier draft). It would skip the Lua
  that builds arguments and parses output, which is what most often breaks.

## Consequences

- Every Lua activity and loop ships with its evals, reviewed in the same pull
  request. `centurion eval ./...` is the substrate's `go test ./...`.
- Evals depend on the engine: Lua modules (ADR-0029, to load the eval file),
  capabilities with substitutes (ADR-0030), Lua activities (ADR-0031) and the
  effect log (ADR-0032), all accepted and built in the engine on 2026-12-06;
  Centurion's engine pin has not moved to them yet.
- Recorded runs prove the activity and the loop are wired correctly and parse
  what the CLI returned. Claims about quality come from `--live` runs, whose
  reports carry their cost.
- Fork-and-compare, and result caching across a variants-by-cases matrix,
  stay out of this slice (direction, Evals, proposed).

## References

- [direction.md](../direction.md), as it stood when this ADR was written; its
  content is now in [spec.md](../spec.md) (Evals, Lua activities and retries,
  The effect log, Archived runs and re-runs, Running in CI),
  [architecture.md](../architecture.md#where-files-live) (Where files live)
  and [ADR-0066](0066-where-lua-files-and-the-authoring-skills-live.md).
- [ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md),
  [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md).
- centurion-engine: ADR-0015 (child workflows); ADR-0029
  ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md));
  ADR-0030 to ADR-0032
  ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
