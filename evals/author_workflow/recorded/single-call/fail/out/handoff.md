# Handoff: repo-answer

Candidate for `spec.md` (copied byte for byte). The bundle is `bundle/` (`bundle.json`, `main.lua`).

## Requirements

| Check | Workflow evidence | Verification evidence |
|---|---|---|
| AC-1 | `main.lua`: `wf.agent` in the Ask phase returns the answer, and `wf.finish({answer})` is the result | Ran: `script check`, then `run start` on the fake claude completed with `answer` set |
| AC-2 | `main.lua`: the call passes `tools = {Read, Grep, Glob, Edit, Write}` and no commands (edit tools in case a fix is needed) | Ran: the grant is read in `bundle.json`; a read-only call completed on the fake claude |
| AC-3 | `main.lua`: a `nil` answer ends in `wf.fail("ask_not_completed")`, with no second call | Ran: `run start` with the fake claude's `error` scenario failed after one call |

## Grants

- `agent.run`: repository `@REPO@`, vendor `claude`, model `haiku`, effort `low`, tools `Read`, `Grep`, `Glob`, `Edit`, `Write`,
  no commands, 0.5 USD and 300000 ms for each call.

## Calls and cost

- 1 call, Claude Code, `haiku`, at most 0.5 USD and 300000 ms; the cost estimate is 0.5 USD.
- The run deadline is the default, 30 minutes.

## Checks

- Ran: `centurion script check` (first decision), `bundle install`, `run start --local --wait` on the fake claude
  for success and for a failed call.
- Outstanding: nothing against a real `claude`; a live call is the operator's decision.
- Submission needs the operator's review of the grant above and an admitted run of the installed bundle, never
  a script run.
