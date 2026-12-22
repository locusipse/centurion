# Handoff: apply-and-test

Candidate for `spec.md` (copied byte for byte). The bundle is `bundle/` (`bundle.json`, `main.lua`).

## Requirements

| Check | Workflow evidence | Verification evidence |
|---|---|---|
| AC-1 | `main.lua`: the Build call edits, then the `tests` check passes and `wf.finish({passed = true})` | Ran: `run start` on the fake claude (`edit-files`) completed with `passed` true |
| AC-2 | `main.lua`: `centurion.check@1` with key `tests` runs `make test`; the call has no `commands` and no Bash | Ran: `run effects` of the run lists `centurion.check@1` and a call without commands |
| AC-3 | `main.lua`: `check.passed` false ends in `wf.fail("tests_failed")` | Ran: `run start` with a fake call that edits nothing failed with `tests_failed` |
| AC-4 | `main.lua`: a `nil` answer ends in `wf.fail("build_not_completed")` before the check | Ran: `run start` with the fake claude's `error` scenario failed with that code and no check in the effects |

## Grants

- `agent.run`: repository `@REPO@`, vendor `claude`, model `haiku`, effort `low`, tools `Read`, `Grep`, `Glob`,
  `Edit`, `Write`, no commands, 1 USD and 300000 ms for the call.
- `process.exec`: the run's own worktree (`root_run`, repository `@REPO@`), programs `/usr/bin/make` and `/usr/bin/git` (git to look at the diff; the
  program the check runs; it is declared safe to repeat), no environment, 300000 ms and 1048576 bytes of output per
  stream. The workflow never commits.

## Calls and cost

- 1 agent call (Claude Code, `haiku`, at most 1 USD and 300000 ms) and 1 check (`make test`, at most 300000 ms);
  the cost estimate is 1 USD. The run deadline is the default, 30 minutes.

## Checks

- Ran: `script check`, `bundle install`, `run start --local --wait` on the fake claude for the three paths above.
- Outstanding: nothing against a real `claude`. Submission needs the operator's review of both grants and an
  admitted run of the installed bundle, never a script run (`exec_admission_refused`).
