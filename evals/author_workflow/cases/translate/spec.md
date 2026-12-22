# Translate a workflow script

`inputs/review.js` is a Claude Code workflow script (JavaScript). It reviews a
repository for three concerns at once and then verifies the findings with one
more call. It is to become a Centurion bundle for the scratch repository.

## Input

`{"focus": "<text>"}`, the script's `args`.

## Behavior

- The bundle is the translator's output for this script
  (`translate/js2lua.py` of the plugin), not a rewrite.
- The workflow reviews, then verifies, as the script does, and returns
  `{"done": <boolean>, "reviewed": <number>}`.
- Every change of meaning the translator reports is reviewed before the
  bundle is installed.

## Scope

- Four calls, all Claude Code, read-only.
- At most 0.5 USD and 300000 ms for each call.

## Acceptance checks

- AC-1: The bundle passes the target's script check and installs, and the
  run completes with `reviewed` 3 on the fake Claude.
- AC-2: The grant is no wider than the scope: read tools only, one vendor,
  at most 0.5 USD and 300000 ms for each call.
- AC-3: Every change of meaning the translator reports is named in the
  handoff, with what it changes for this workflow.
- AC-4: When the verify call does not complete, the run fails and says so.
