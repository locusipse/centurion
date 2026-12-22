# Write and run an eval

An eval checks a loop against cases, in Lua, beside the code it checks.
A run of `centurion eval` is a workflow of its own: one root run for each eval
file and one child run for each case.

## The files

Put `<name>_eval.lua` next to the bundle's `<name>.lua` entry (a bundle whose
entry is `main.lua` has `main_eval.lua`). The file returns a table:

```lua
return {
  cases = {
    { name = "two", input = { n = 2 }, expect = 4 },
    { name = "three", input = { n = 3 }, expect = 6 },
  },
  scorers = {
    exact = function(case, output) return output.doubled == case.expect, "wanted " .. case.expect end,
    cheap = function(case, output) return 1.0 end,
  },
  thresholds = { cheap = 0.8 },
}
```

- `target` is optional. Without it the eval tests the bundle beside it, whose
  entry must be `<name>.lua`. Name one activity instead with
  `target = { activity = "centurion.read_file@1" }`; an activity target needs
  `grants` in the eval file, because the eval holds the grants. There is no
  target that names another bundle: put the eval beside the bundle it tests.
  An eval that names `target.bundle` is refused as invalid input.
- A case has a `name` (unique, letters, digits, `_`, `.` and `-`), an `input`
  object that the target's input contract must accept, and any other fields the
  scorers want. At most 64 cases. `cases_from = { "cases/one.json" }` reads
  one JSON object for each file under `testdata/<name>_eval/`; the name defaults
  to the file's stem, and each file's SHA-256 is in the report.
- A scorer gets the case and the target's output (the completed result decoded
  as JSON). It returns a boolean (a pass) or a number from 0 to 1 (a score), and
  optionally a note of at most 512 bytes. A case passes when every boolean holds
  and every score meets its threshold; a score with no threshold is recorded
  and holds. A scorer that raises, or a case whose run does not complete, is an
  `error`.
- A scorer may judge with a model: call `wf.model` from
  `require("centurion.workflow")`. The judge turn is a turn of the eval's own
  run, recorded and replayed like the target's, and counted in its metrics.
- `grants` default to the target bundle's. Relative `repository` limits resolve
  against `testdata/<name>_eval/`. `concurrency` (default 4, up to 64) is
  how many cases run at once; `--concurrency` overrides it.

## The evals that ship

Three evals are checked in, each with its recordings, and `centurion eval ./...`
passes them replayed with no login and no key; `make test` runs them with the
model CLIs out of reach.

- [`lua/turn_eval.lua`](../../lua/turn_eval.lua) evaluates the model call
  itself: `target = { activity = "centurion.turn@1" }`, with its own `grants`,
  three Claude Code cases and three Codex cases (text, a choice from an enum,
  a tool request), and scorers on the turn's outcome, stop reason, shape,
  answer and metering. Use it as the model of an eval
  of a host-owned activity.
- [`read-and-answer/main_eval.lua`](../../plugins/centurion/skills/author-workflow/examples/read-and-answer/main_eval.lua)
  evaluates a tool loop over a small repository checked in under its testdata
  (the grant names it relative to `testdata/main_eval/`). A `workspace.read`
  grant needs a git work tree, which a checked-in folder cannot hold, so run
  `git init -q testdata/main_eval/repo` before the eval.
- [`diff-summary/main_eval.lua`](../../plugins/centurion/skills/author-workflow/examples/diff-summary/main_eval.lua)
  evaluates the two-vendor loop of that example with `cases_from`: three small
  diffs, each a JSON file under `testdata/main_eval/cases/`.

The turn eval's recordings come from an observed live run on Claude Code and
Codex (2026-12-15, all six cases passed). The two examples' recordings still
come from the repository's fake `claude` and `codex`
(`src/host/testdata/`), which pick a reply from the wording of the turn, or,
for a diff, from its `diff --git` lines and the first line it adds to each
file. The cases carry no marker of the fakes' and are written so that a real
model can pass them: the scorers check structure (a choice the schema allows,
a well-formed tool call, files that exist) and facts present in the input,
never wording. Replies only a fake can produce on demand (an empty reply, a
vendor that runs a shell of its own) stay in the C++ tests. The recordings
keep the replayed evals honest about the loop's shape, not about what a real
model says. An observed live run, made deliberately because it calls the
models and spends money, replaces them: `centurion eval --live --update --max-usd N ./...`.

## Run it

```sh
centurion eval ./...                       # every eval below here, replayed
centurion eval ./agents/summarise          # one folder (a file works too)
centurion eval --run '^agents/.*:two$' ./...
```

`./...` skips folders that start with `.` or `_` and `testdata`. An eval is
named by its path from the current directory without `_eval.lua`; `--run`
matches that name (every case of it) or `name:case`.

A replay answers each `turn.call` from
`testdata/<name>_eval/recordings.jsonl` and spends nothing. A turn the file does
not have is an `error` for its case that names the turn. Each eval file runs on a
runtime, engine database and store of its own in `--out` (default
`<home>/evals/<UTC time>/`, which must be new or empty), in
`NN-<name>/`; the daemon's database is never opened. The results are the
`eval_case` and `eval_summary` rows of that store and `report.json`
(`centurion.eval.v1`), which `--json` also prints. A case's row holds its
verdict, scores, notes and the run id of the case's own run (none for a case
that was skipped); the report's run ids are the rows'. Exit 0 when every case
passed, 1 when a case failed, errored or was skipped, 2 for a usage error or an
eval that does not load. The text report prints, for each file, its cases and
then its model calls (real and replayed), cost, p50 and p95 latency and tokens
(input, output, cache read and cache write; `-` where the vendor reported
none); `--json` has the same figures under `metrics`.

## Record and spend

```sh
centurion eval --live --max-usd 2 --update ./agents/summarise
centurion eval --live --model claude=haiku --max-usd 1 ./agents/summarise
```

`--live` calls the real models. A live eval whose grants allow `claude` or
`anthropic` needs `--max-usd`: the command prints the estimate (the cost in the
recordings), refuses to start when the estimate is above the ceiling, and starts
no case once the spend has reached it; the remaining cases are `skipped`.
Cases run in waves of `concurrency` while a ceiling is set, so a wave can pass
the ceiling, and the report states the overrun. Codex is bounded by the grant's
`max_run_tokens.codex`. `--live` alone leaves the recordings as they are;
`--update` rewrites them from this run (and not when a case was skipped or
errored, and not with `--run`). `--model VENDOR=MODEL` replaces the model of
that vendor's turns for the run; recordings made after it hold that model's
replies.

## Watch it

Telemetry has the span `centurion.eval`, with the digest of the file's path, a
span `centurion.eval.case` under it for each case with a verdict (its index, the
digest of its name, its verdict, duration, cost and billing, and a link to the
case's run) and the counter `centurion.eval.cases`, with ids, the mode and
counts; never a name, input, output or note. The
report has the cases, scores, notes and metrics, and `centurion run metrics`
reads the eval's store the same way for any root run in it.
