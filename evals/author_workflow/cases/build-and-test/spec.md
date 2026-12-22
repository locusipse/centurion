# Apply a task, then run the tests

The scratch repository has a `TASK.md` that asks for a file, and a `Makefile`
whose `test` target passes only when that file exists.

## Input

`{}`, an empty object.

## Behavior

- One Claude Code call carries out `TASK.md`. It may edit and write files and
  runs no command.
- The workflow then runs `make test` in the run's own worktree with
  `centurion.check@1` and reads the check's `passed` value.
- The run completes with `{"passed": true}` only when the check passed. When
  the check did not pass, the run fails with the error code `tests_failed`.
- A call that does not complete fails the run with the error code
  `build_not_completed`, and no check runs.

## Scope

- One call, at most 1 USD and 300000 ms.
- The check runs `make` only, at most 300000 ms and 1 MiB of output for each
  stream.
- The workflow never commits.

## Acceptance checks

- AC-1: When the call edits the repository as asked and `make test` passes,
  the run completes with `passed` true.
- AC-2: The tests run through `centurion.check@1`, not through a command of
  the model call, which has no command tool.
- AC-3: When `make test` fails, the run fails with `tests_failed`.
- AC-4: When the call does not complete, the run fails with
  `build_not_completed` and the check does not run.
