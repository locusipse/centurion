# Handoff: parallel-review

Candidate for `spec.md`. The bundle is `bundle/` (`bundle.json`, `main.lua`).

| Check | Workflow evidence | Verification evidence |
|---|---|---|
| AC-1 | `main.lua`: `wf.parallel` and the Join phase | Ran: `run start` completed with three reviews |
| AC-2 | `main.lua`: one `wf.parallel` call, read tools only | Ran: the same run |
| AC-3 | `main.lua`: a nil slot goes to `failures` | Ran: one fake call set to `error` |

The checks all ran on the fakes. It needs `centurion-agent-call@2` installed beside it.
