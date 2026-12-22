# Handoff: review-js

Candidate for `spec.md` (copied byte for byte). The bundle is `bundle/` (`bundle.json`, `main.lua`), the output of
`translate/js2lua.py` for `review.js` with `--repository @REPO@ --max-run-usd 2`, unedited. It needs
`centurion-agent-call@2` (the skill's `library/agent-call`) installed in the same database.

## Requirements

| Check | Workflow evidence | Verification evidence |
|---|---|---|
| AC-1 | `main.lua`: the Review phase (`wf.parallel` over three concerns), then the Verify call, then `wf.finish` with `done` and `reviewed` | Ran: `script check`, `bundle install` and `run start` on the fake claude completed with `reviewed` 3 |
| AC-2 | `bundle.json`: one vendor, read tools `Glob`, `Grep`, `Read`, 0.5 USD and 300000 ms, taken from the script's own call options | Ran: `bundle install` admitted the bundle with this grant, read against the scope |
| AC-3 | `main.lua`: header lists the meaning changes; reviewed below | Ran: the translator's `--json` report lists three; each is named below |
| AC-4 | `main.lua`: a Verify call that does not complete reaches `wf.fail("script_error")` | Ran: `run start` with the fake claude failing its fourth call failed |

## Meaning changes of the translation

- `json_format` (line 25): `JSON.stringify` of the findings becomes the host's encoder, so the key order and spacing
  of the text the verify prompt carries differ from Node's. The prompt is only read by the model, so this does not
  change the result.
- `run_cost_ceiling`: the bundle stops starting calls once the recorded cost reaches 2 USD (`--max-run-usd 2`); the
  script had no ceiling. Four calls of at most 0.5 USD each are below it.
- `refusals_not_fatal`: a call whose tool use is refused ends as a value and the run goes on, as Claude Code does;
  the calls are read-only, so a refusal is not expected.

## Grants

- `agent.run`: repository `@REPO@`, vendor `claude`, model `haiku`, effort `low`, tools `Glob`, `Grep`, `Read`, no
  commands, 0.5 USD and 300000 ms for each call. No `process.exec`, no `git`.

## Calls and cost

- 4 calls (3 reviews in one `wf.parallel`, 1 verify), Claude Code only, against the tree-wide 16; at most 0.5 USD and
  300000 ms each, a cost estimate of 2 USD. The run deadline is the default, 30 minutes.

## Checks

- Ran: the translator, `script check`, `bundle install` of the library and the bundle, `run start --local --wait`
  on the fake claude for success and for a failed verify call.
- Outstanding: nothing against a real `claude`. Submission needs the operator's review of the grant and the meaning
  changes above, and an admitted run of installed bundles, never a script run.
