# Write and run an eval

An eval checks a loop against cases, in Lua, beside the code it checks.
A run of `centurion eval` is a workflow of its own: one root run for each eval
file and one child run for each case.

## Start from a template

```sh
centurion eval --new ./agents/summarise
```

writes `main_eval.lua` beside the bundle in that folder (named after the
bundle's entry file) and runs nothing. The file has the sections GRANTS, CASES
and CHECKS. Its example case holds every input field the bundle's contract
requires, with a value of the declared type to replace, and its example check
fails with a message that tells you to replace it. `--new` refuses a folder with
no bundle and never overwrites a file.

## The files

Put `<name>_eval.lua` next to the bundle's `<name>.lua` entry (a bundle whose
entry is `main.lua` has `main_eval.lua`). The file returns a table, here one
check to a block:

```lua
-- Eval: the doubling bundle.
local eval = { checks = {}, scorers = {} }

-- GRANTS: the bundle's, unless named here.

-- CASES
eval.cases = {
  { name = "two", input = { n = 2 }, expect = 4 },
  { name = "three", input = { n = 3 }, expect = 6 },
}

-- CHECKS

-- The output is the double of the input.
function eval.checks.exact(case, output)
  return output.doubled == case.expect, "wanted " .. case.expect
end

-- SCORERS

-- How close the output is to the expected one, from 0 to 1.
function eval.scorers.near(case, output)
  return math.min(output.doubled, case.expect) / math.max(output.doubled, case.expect)
end
eval.thresholds = { near = 0.8 }

return eval
```

- `target` is optional. Without it the eval tests the bundle beside it, whose
  entry must be `<name>.lua`. Name one activity instead with
  `target = { activity = "centurion.read_file@1" }`; an activity target needs
  `grants` in the eval file, because the eval holds the grants. There is no
  target that names another bundle: put the eval beside the bundle it tests.
  An eval that names `target.bundle` is refused as invalid input.
- A case has a `name` (unique, letters, digits, `_`, `.` and `-`), an `input`
  object that the target's input contract must accept, and any other fields the
  checks and scorers want. At most 64 cases. `cases_from = { "cases/one.json" }` reads
  one JSON object for each file under `testdata/<name>_eval/`; the name defaults
  to the file's stem, and each file's SHA-256 is in the report.
- `checks` and `scorers` are tables of functions by name; an eval has at least
  one of the two, at most 32 of both together, and a name is used once across
  them. Each function gets the case and the target's output (the completed
  result decoded as JSON) and returns its result and, optionally, a note of at
  most 512 bytes.
- A check passes or fails: it returns `true` or `false`. A scorer gives a score:
  it returns a number from 0 to 1, and is where a model judges. A case passes
  when every check holds and every score meets its threshold; a score with no
  threshold is recorded and holds. `thresholds` name scorers only. A check that
  returns a number is refused with a message that says scores belong in
  `scorers`, and a scorer that returns a boolean with one that says pass or fail
  belongs in `checks`; the case is an `error`, as is a function that raises and
  a case whose run does not complete.
- A check or a scorer may judge with a model: call `wf.model` from
  `require("centurion.workflow")`. The judge turn is a turn of the eval's own
  run, recorded and replayed like the target's, and counted in its metrics.
- The sandbox has the `regex` table (RE2: `regex.find`, `regex.match`,
  `regex.gmatch`, `regex.gsub` and `regex.escape`, each taking the subject and
  then the pattern) for what `string.find` would do in plain Lua, which the
  sandbox does not have.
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
  a tool request), and checks on the turn's outcome, stop reason, shape and
  answer and a scorer on its metering. Use it as the model of an eval
  of a host-owned activity.
- [`read-and-answer/main_eval.lua`](../../plugins/centurion/skills/author-workflow/examples/read-and-answer/main_eval.lua)
  evaluates a tool loop over a small repository checked in under its testdata
  (the grant names it relative to `testdata/main_eval/`). A `workspace.read`
  grant needs a git work tree, which a checked-in folder cannot hold, so run
  `git init -q testdata/main_eval/repo` before the eval.
- [`diff-summary/main_eval.lua`](../../plugins/centurion/skills/author-workflow/examples/diff-summary/main_eval.lua)
  evaluates the two-vendor loop of that example with `cases_from`: three small
  diffs, each a JSON file under `testdata/main_eval/cases/`.

The recordings come from observed live runs: the turn eval's on Claude Code and
Codex (2026-12-15, all six cases passed), and the two examples' on
2026-12-24, `read-and-answer` on Claude Code and `diff-summary` on Claude Code
and Codex. The checks test structure (a choice the schema allows, a
well-formed tool call, files that exist) and facts present in the input, never
wording. What a live run does not show on demand (an empty reply, a vendor that
runs a shell of its own, a summary sent back) is in the C++ tests, with the
repository's fake `claude` and `codex` (`src/host/testdata/`). A new observed
live run, made deliberately because it calls the models and spends money,
replaces the recordings: `centurion eval --live --update --max-usd N ./...`.

## Run it

```sh
centurion eval ./...                       # every eval below here, replayed
centurion eval ./agents/summarise          # one folder (a file works too)
centurion eval --run '^agents/.*:two$' ./...
```

`./...` skips folders that start with `.` or `_` and `testdata`. An eval is
named by its path from the current directory without `_eval.lua`; `--run`
matches that name (every case of it) or `name:case`.

An eval, replayed or live, starts only with the folders and programs its grants
name allowed for this command: `--allow-folder DIR` and `--allow-program FILE`,
which repeat. What they do not cover is asked about once, before the first case,
at a terminal; with none, nothing runs and the message gives the flags to add.
`config.toml`'s list is neither read nor written
([folders and programs a run may be granted](grants.md#evals)).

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
eval that does not load.

The text report prints, for each file, a header line (its name and the mode),
one line for each case (a mark, the name and how many of its checks and scores
held, such as `5/5`) and, under a case that failed, one line for each check or
score that did not hold, with its note. It never prints the note of a check that
held. Then it prints `N passed, M failed`, the time and the cost. When the file
made a model call it adds the calls (real and replayed), p50 and p95 latency and
tokens (input, output, cache read and cache write; `-` where the vendor reported
none).

```text
brief/main                                    replay

  ✓ one-record                                   5/5
  ✗ first-batch                                  4/5
      ✗ one_each   3 briefs for 4 records

  1 passed, 1 failed   1.7s   $0.00
```

`--verbose` adds every check and score of every case, the run ids and the path
of `report.json`. `--json` has all of it, and the same figures under `metrics`,
whatever `--verbose` says.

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
