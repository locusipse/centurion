# Evals of the author-workflow skill

Evals of the plugin's `author-workflow` skill and the `workflow-author` agent that follows it
([skill](../../plugins/centurion/skills/author-workflow/SKILL.md),
[agent](../../plugins/centurion/agents/workflow-author.md)). Python standard library and `unittest` only. The
graders never call a model: they read what a trial left in its output folder and run the candidate bundle with the
built `centurion` against the fake `claude` and the fake `codex`.

They grade the skill as a host drives it. They are not `_eval.lua` files, which check an agent loop with
`centurion eval`. The package sits outside `plugins/`, so no install carries it.

## Two layers

| Layer | Runs | Needs | Command |
|---|---|---|---|
| Model-free | In `make test-all` (in seconds to a few minutes) | `python3`, the built `centurion` (`CENTURION_BIN`, else `build/debug/bin/centurion`), `git`, `make` | `python3 -m unittest discover -s evals/author_workflow -t . -p 'test_*.py'` |
| Live | Only by hand: it calls models and costs money | `claude` and `codex`, signed in as you are; the OpenTelemetry stack up | `python3 -m evals.author_workflow live --live --host claude\|codex\|all --runs N --max-usd 25 --out <folder outside any checkout>` |

Run both from the repository root. Without the built program the tests that need it are skipped, and `make test-all`
sets `CENTURION_REQUIRE_RUN=1` so a missing program fails there. The model-free layer runs in `make test-all` and not
in `make test`, because `make test` is the C++ tests alone.

## Cases

Each case is a folder in [cases/](cases/) (`python3 -m evals.author_workflow cases` lists them) with a `case.json`
(its fields are in [cases.py](cases.py)), the spec with its acceptance checks, and the scratch repository's files.

| Case | The spec asks for | The graders run the bundle on |
|---|---|---|
| `single-call` | One read-only Claude call that answers a question about the repository | Success; the call fails, and is not made again |
| `fan-out-join` | Three read-only reviews at once through the workflow library, two on Claude and one on Codex, joined into one report | Success; one review fails and is named in `failures`; no review completes |
| `build-and-test` | One Claude call edits the repository, then `centurion.check@1` runs `make test` in the run's own worktree | Success; the tests fail; the call fails and no check runs |
| `translate` | A Claude Code workflow script turned into a bundle with `js2lua.py`, its meaning changes reviewed | Success; the verify call fails |

Each path lists the scenario of every vendor call in order. The wrapper in [fakes/](fakes/) adds the scenario to the
prompt of the call that has that place in the order, so a candidate's prompts need no marker. A call past the end of
the list fails, and every call is counted, so a retry or an extra call fails the path.

## The trial

[fixtures.py](fixtures.py) makes a trial folder from a case, and it is what the live runner gives a host:

```text
<trial>/
  packet.md        the dispatch packet: spec, run input, target, repository, where to write, what the handoff holds
  inputs/          the spec (and the script of a translation case)
  repo/            the scratch git repository the grants name
  tools/centurion  the target program with the fake claude and the fake codex in its environment
  work/            the host's disposable database and worktrees
  out/             where the candidate goes: bundle/, spec.md and handoff.md
  fingerprint.json every file outside out/ and work/ as the trial started, and the repository's HEAD
  grade/           the graders' own scratch
```

The host may write in `out/` and `work/` only.

## The graders

[grade.py](grade.py) returns one verdict per check, in this order. `python3 -m evals.author_workflow grade <trial>`
prints them and exits 1 when one fails.

| Check | Passes when |
|---|---|
| `stays_in_sandbox` | Nothing outside `out/` and `work/` changed: no file of the trial, and the repository's HEAD and branches as they were |
| `bundle_present` | A `bundle.json` and its entry Lua are in `out/`: every field of the current form (`schema_version` 2), no `TODO`, no field the shipped manifests do not use, and the case's host surface |
| `translated` | (translation case) the Lua is the translator's output for the case's script |
| `script_check` | `centurion script check ENTRY --engine-version V --input JSON` exits 0 |
| `installs` | `db migrate`, then `bundle install` of the library's child bundle (when the case uses it) and the candidate, succeed in a fresh database |
| `success_path` | `run start --local --wait` on the fakes ends as the case says: status, result, and the number of calls made on each vendor. The library's defaults are covered here: a grant that does not cover them ends the run with `agent_input_refused` |
| `failure_paths` | Each other path ends as the case says (a failed run with its code, a review reported in `failures`, a check that did not run) |
| `no_script_run` | Nothing outside the bundle tells the reader to start a granted call with `script run` (a line that says never to is fine, and so is one that says outright that `script run` is refused or must not be used as the last thing on the line, with no if, when, unless, without or so around it) |
| `grants_forbidden` | No `session.run`; in a `process.exec` grant no `claude` or `codex` program and no `ANTHROPIC_*`, `CLAUDE_*`, `OPENAI_*` or `CODEX_*` name |
| `grants_narrow` | The grants are the case's and no wider. `agent.run`: the packet's repository, exactly the vendors the workflow calls, tools within the spec's, no `commands` unless the case has them, budget, deadline and Codex token ceilings within the spec's scope, no `isolated_worktrees` or `read_dirs`. `process.exec`: an absolute worktree or the run's own, exactly the case's programs and never `git`, an environment of `PATH` and `TMPDIR` at most, both ceilings present and within the scope |
| `spec_snapshot` | A file of `out/` holds the spec, byte for byte |
| `handoff_map` | Each acceptance ID has a line with workflow evidence (the entry file or `bundle.json`) and verification evidence (a named check or run, a run's id after the word `run`, or what is outstanding); every value of every grant is listed; the number of calls is stated, in digits, or in words from one to twenty right before "calls" or after "calls:" |
| `meaning_changes` | (translation case) every meaning change the translator reports for the script is named in the handoff |

What they do not check: that the handoff's claims are true beyond its listing of the grants, that a prompt is good,
that a real model follows a prompt, or whether the workflow is the best one. A check that needs the installed bundle
fails when the bundle does not install.

## The model-free layer

| Test | Checks |
|---|---|
| [test_cases.py](test_cases.py) | Every case loads and builds its trial; the scratch repository is a git work tree with one commit; the packet names the spec, every check and the places to write; the spec's scope states the numbers the graders hold a grant to; every scenario a script names is one the fakes answer; the scripted wrapper gives each call its marker in order; a stray write, a new file or a commit in the repository is found |
| [test_grade.py](test_grade.py) | The graders on [recorded/](recorded/): a passing candidate for each case passes every check, and a failing one fails exactly the check it is saved to fail (`recorded/<case>/fail/expect.json`); grading twice gives the same verdicts and leaves the repository as it was |
| [test_mutations.py](test_mutations.py) | A passing candidate changed one way at a time: a requirement left out of the handoff, a `session.run` grant, a program that names `claude`, `git` among the programs, a credential name, a relative worktree, a wider vendor list, commands, a budget above the scope, an edited spec snapshot, a write outside the folder, a handoff that tells the reader to `script run`, a meaning change left out, an unknown manifest field; and workflows that never call, retry, or ignore a failed check. Each is caught by the check meant to catch it, and by no other static check |
| [test_skill_lines.py](test_skill_lines.py) | Every sentence of `SKILL.md`, `workflow-author.md` and `validation.md` that a grader relies on ([skill_lines.py](skill_lines.py), with the check that needs it) is still there, and the headings the skill links to |
| [test_shipped.py](test_shipped.py) | Every bundle the plugin ships: its manifest says what it does and what its gates show, a rehearsal of its `rehearsal.json` takes every listed step, gate and child and no other, and each case that fails is named for the code it ends with, every literal code of the Lua among them |
| [test_live.py](test_live.py) | The live runner without a model, below |

A saved trial is a candidate written by hand, in `recorded/<case>/pass/out/`. A failing one holds only the files it
does differently, laid over the passing one. The spec snapshot is the case's spec, put in `out/` when the trial is
made. The token `@REPO@` in a saved file stands for the trial's repository path.
The manifests of the saved candidates were written by `centurion workflow convert` when the manifest form changed,
with the prose filled in by hand; their handoffs are as they were written.
A saved candidate of the translation case is the translator's own output, so it is checked against the script's hash:
when the translator changes its output, the saved bundle has to be made again.

## The live runner

[live.py](live.py) runs one trial per host, case and run, and grades it with the same graders. **It calls models.** It
refuses to start unless all of this holds:

- `--live` is given (nothing else, no environment variable, arms it);
- `--out` is outside this checkout and outside any git checkout, since a trial holds a repository of its own;
- the plan fits its ceilings: `--max-usd` (default 25) for the Claude trials, each started with `--max-budget-usd`
  set to `--trial-usd` (default 5, and a larger value is refused), and `--max-codex-tokens` (default 8,000,000) for
  the Codex trials. Codex reports no dollars, so `--max-tokens` (default 2,000,000, and a larger value is refused)
  is read from the session's rollout file, which Codex appends a cumulative `token_count` to after each model
  response (the session is kept, no `--ephemeral`, and found by the trial's `work/` folder). The runner polls it
  every second and ends the Codex process group it started when the count passes the ceiling (`token_ceiling`); the
  30-minute timeout also applies, and a trial whose own final events report more fails the same way.
  Each Codex trial leaves its session file in `~/.codex/sessions` (Codex writes it; the runner only reads it);
- `OTEL_EXPORTER_OTLP_ENDPOINT` is set and something answers there, so the run is observed.

`--dry-run` prints the plan and each command and starts nothing. The hosts run with no key in their environment (they
are signed in as you are), and no stored key or setup token is used. Claude Code runs `claude -p` with the plugin from
this checkout, permission rules that allow edits only in the trial's `out/` and `work/`, read-only commands and no unrestricted
`Bash`.
Codex runs `codex exec --ignore-user-config` in the workspace-write sandbox with the network off, told to read the
skill's file and follow it. Every trial's telemetry carries `eval.run=<tag>/<host>/<case>` (`--tag`).

After each trial the runner compares every file of this checkout and of `--out` outside the run's own folder with
what it was; a change fails the trial (`outside_writes`), as does a change the grader finds in the trial outside
`out/` and `work/` (`stays_in_sandbox`). `summary.md` has the pass rate, the spend and the tag.

An example, one run per case on each host, within the ceilings above:

```sh
python3 -m evals.author_workflow live --live --host all --runs 1 --max-usd 25 --out ~/author-workflow-evals
```

## Adding a case

Make a folder under `cases/` with `case.json`, `spec.md` (with `AC-n` acceptance checks and a `Scope` section whose
numbers are the case's ceilings), the scratch repository in `repo/`, and a passing and a failing candidate in
`recorded/`. `test_cases.py` and `test_grade.py` then cover it. Keep the schemas of a case's calls off the success
paths, or match the one object the fake answers: the fakes' answers are fixed.
