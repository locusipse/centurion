# Handoff: parallel-review

Candidate for `spec.md` (copied byte for byte). The bundle is `bundle/` (`bundle.json`, `main.lua`). It needs
`centurion-agent-call@2` (the skill's `library/agent-call`) installed in the same database.

## Requirements

| Check | Workflow evidence | Verification evidence |
|---|---|---|
| AC-1 | `main.lua`: `wf.parallel` over the three thunks, and the Join phase builds `reviews` in order | Ran: `run start` on the fake claude and codex completed with three reviews |
| AC-2 | `main.lua`: one `wf.parallel` call, every thunk passes `tools = {Read, Grep, Glob}` and no commands | Ran: `run start` on the fakes made 3 child runs; the grant lists the read tools only |
| AC-3 | `main.lua`: a nil slot is read to `answers.n` and its concern goes to `failures`; the run still finishes | Ran: `run start` with one fake claude call set to `error` completed with one failure |
| AC-4 | `main.lua`: no joined review ends in `wf.fail("no_review_completed")` | Ran: `run start` with every fake call set to `error` failed with that code |

## Grants

- `agent.run`: repository `@REPO@`, vendors `claude` and `codex`; models `haiku` for Claude and `gpt-6.2-astra` for
  Codex; efforts `low` for both; tools `Read`, `Grep`, `Glob`; no commands; 1 USD and 300000 ms for each Claude call;
  300000 ms for the Codex call; 500000 tokens for Codex in the run (`max_run_tokens`).

## Calls and cost

- 3 calls (2 Claude Code, 1 Codex), all in one `wf.parallel`, against the tree-wide 16; 3 child runs.
- Claude: at most 1 USD and 300000 ms each; Codex reports no dollars, its ceiling is the 500000 tokens.
- The run deadline is the default, 30 minutes.

## Checks

- Ran: `script check`, `bundle install` of the library and of this bundle, `run start --local --wait` on the fake
  claude and the fake codex for the three paths above.
- Outstanding: nothing against a real `claude` or `codex`; a live call is the operator's decision.
- Submission needs the operator's review of the grant above and an admitted run of installed bundles, never a
  script run.
