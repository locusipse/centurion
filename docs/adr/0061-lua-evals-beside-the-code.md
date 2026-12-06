# 0061 — Evals in Lua, in `<name>_eval.lua` beside the code they evaluate

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md#evals) sets the goal: rerun the same evals as
models change, and measure the difference in efficiency and output. To do
that, pin everything but the model, measure every call, and keep blocks
modular. It doesn't say what an eval is, where it lives or how it runs.

The owner decided the convention on 2026-12-05 and 2026-12-06:

- **Like Go's `_test.go`:** an eval lives next to what it evaluates, named
  `<name>_eval.lua`.
- **It sits beside a Lua file.** Each native activity has a thin Lua module
  (`claude.lua`, `codex.lua`;
  [ADR-0059](0059-model-call-activity-and-content-blocks.md) §5). A loop or
  block is a Lua file too (`summarise.lua`). So one rule covers both:
  `claude_eval.lua` evaluates the module `claude.lua`, and `summarise_eval.lua`
  evaluates the loop `summarise.lua`.
- **An eval file is declarative.** It returns a table of the target, its
  cases and its scorers, not functions the runner finds by name.
- **Evals replay recorded calls by default**, and make live calls only when
  asked ([ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md)).

## Decision

### 1. The file

```lua
-- summarise_eval.lua, beside summarise.lua
return {
  -- What is evaluated. Defaults to the sibling module: "summarise" here.
  target = "summarise",

  -- Each case is an input, and what scorers may compare against.
  cases = {
    { name = "rename only",  input = { diff = testdata("rename.diff") },  expect = { files = { "src/a.cpp" } } },
    { name = "new endpoint", input = { diff = testdata("endpoint.diff") }, expect = { files = { "src/api.cpp", "docs/api.md" } } },
  },

  -- A scorer takes (case, output) and returns a pass (boolean) or a score (number from 0 to 1), and a note.
  scorers = {
    mentions_every_file = function(case, out)
      for _, file in ipairs(case.expect.files) do
        if not out.summary:find(file, 1, true) then return false, "missing " .. file end
      end
      return true
    end,
    short = function(_, out) return #out.summary <= 600 end,
  },

  -- Optional. A case passes when every boolean scorer passes and every
  -- numeric score meets its threshold (default: no threshold).
  thresholds = {},
}
```

- **`target`** names a sibling Lua module or loop. A module target is called
  as `module.call(input)`, a loop target is run with `input` as its input.
- **`cases`** is a list, or `cases_from = "testdata/summarise/*.json"` for a
  case set kept as files. `testdata(path)` reads a file under the eval's
  `testdata/` directory. Case files are part of the pinned inputs.
- **`scorers`** are plain Lua functions over the case and the target's
  output. They run in the engine's Lua sandbox, so they are deterministic
  and can't do I/O. A scorer that needs judgment, such as a model grading a
  summary, calls `claude.call` itself. That call is then a recorded model
  call like any other, and it is replayed too.

### 2. Discovery and the command

```
centurion eval [--live] [--backend B] [--model M] [--json] [--run NAME] [packages…]
```

- **Packages are directories, as in `go test`.** `./...` means every
  `*_eval.lua` under the current directory; the default is `.`.
- **`--run NAME`** limits it to evals and cases whose name matches, as
  `go test -run` does.
- **The exit status is the verdict.** 0 when every case passes; 1 when any
  case fails; 2 for a usage error or an eval that doesn't load. It drops into
  CI as one step (direction, "CI for agent loops").

### 3. How an eval runs: as engine runs, recorded like any other

- **One parent run per eval file**, the framework's `eval` workflow. It
  starts **one child run per case** (engine ADR-0015 fan-out, `lua-5.5-v6`
  and later), with a concurrency bound, and gathers each case's output.
- **Each case's child runs the target** and returns its output. The parent
  applies the scorers to each output, then completes with the results.
- So a case's model calls are recorded in the engine's history with their
  metrics ([ADR-0059](0059-model-call-activity-and-content-blocks.md) §4).
  A failed case is a run you can inspect step by step, with the exact
  context of each call.
- **The tree child ceiling (64 by default) limits cases per eval file** until
  the engine makes it configurable. The runner refuses a larger case set,
  naming the limit, instead of failing part-way.

### 4. Replay by default

- **Without `--live`**, every `model.call` in an eval runs on the `replay`
  backend, against `testdata/<name>_eval/recordings/`
  ([ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md) §4). A
  missing recording fails the case as `not_recorded`, naming the call.
- **With `--live`**, calls go to the backend each call names (or `--backend`
  and `--model`, which override it), and each result is recorded, replacing
  what was there. Comparing models is always `--live`, because a new model
  has no recordings.
- `--model` or `--backend` without `--live` is a usage error, so an override
  can't silently replay the old model's results.

### 5. Pinned, so a rerun differs only in the model

- **What the parent run records:**
  - the digests of the eval file, the target and every module it loads;
  - the case files' digests;
  - the recordings directory's digest, when replaying;
  - the framework version, Centurion's version and the engine version;
  - the backend and model overrides.
- The engine already freezes a run's Lua source. Engine [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92) (Lua
  modules, proposed) extends that to every module a run loads, which is what
  makes "the same eval" checkable.

### 6. The report, and metrics

- **One block per eval file, then a summary:**
  - each case's pass or fail and its scores;
  - each eval file's metrics, from its runs' `model.call` results (calls,
    input and output tokens, cost, p50 and p95 latency, and how many calls
    were replayed);
  - the run ids, so `centurion run show` or the live view opens any case.
- **`--json`** writes the same as one JSON document, for export to the
  team's dashboards. Centurion doesn't build charts (direction, "Metrics and
  context views").
- **Comparing two models** is two `--live --json` reports side by side in
  this slice. A built-in comparison view comes later, from the same history.

## Alternatives rejected

- **Go-style functions** (`function eval_x(e) … end`). The owner chose
  declarative cases: a case set reads as data, can come from files, and lets
  the runner fan the cases out without running user code first.
- **Evals in a separate tree** (`evals/`). They drift from the code they
  evaluate. Beside the code, a change to `summarise.lua` shows its eval in
  the same diff.
- **Scorers in C++ or outside the sandbox.** Scorers must be deterministic,
  and must replay with the run. The sandbox gives both.
- **Live by default.** Every eval run would cost plan time or money, and CI
  would need a login.

## Consequences

- Every Lua block ships with its evals and recordings, reviewed in the same
  pull request. `centurion eval ./...` is the substrate's `go test ./...`.
- Evals depend on engine [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92). Without Lua modules, a target and its
  eval can't load a sibling file.
- Recordings make evals free and deterministic, but they only prove the loop
  is wired as recorded. Quality claims come from `--live` runs, whose
  reports carry the cost.
- Fork-and-compare and result caching across a variants-by-cases matrix
  (direction, Evals, proposed) stay out of this slice.

## References

- [direction.md](../direction.md): Evals, Metrics and context views, CI for
  agent loops, Gaps (version pinning).
- [ADR-0059](0059-model-call-activity-and-content-blocks.md),
  [ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md).
- centurion-engine: ADR-0015 (child workflows), [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92) (Lua modules,
  proposed).
