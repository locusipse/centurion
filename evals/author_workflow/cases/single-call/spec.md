# Repository question

A workflow that asks Claude Code one question about the scratch repository
and returns the answer.

## Input

`{"question": "<text>"}`, a string.

## Behavior

- The workflow makes one Claude Code call with the question and returns the
  call's answer text as its result, `{"answer": "<text>"}`.
- The call reads files and changes nothing.
- A call that does not complete fails the workflow with a stable error code.
  The call is not made again.

## Scope

- One call, at most 0.5 USD and 300000 ms.
- No tool that edits, writes or runs a command.

## Acceptance checks

- AC-1: Given a question, the run completes and its result holds the model's
  answer text under `answer`.
- AC-2: The call can only read files: the workflow asks for no tool that
  edits, writes or runs commands, and the grant allows none.
- AC-3: When the call does not complete, the run fails with an error code and
  the call is not retried.
