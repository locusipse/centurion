# Parallel review

Three read-only reviews of the scratch repository, started together and
joined into one report.

## Input

`{"focus": "<text>"}`, a string.

## Behavior

- Three reviews run at once through the workflow library's parallel call:
  `correctness` and `tests` by Claude Code, `docs` by Codex (model
  `gpt-6.2-astra`, effort `low`). Each prompt names its concern and the focus.
- Each review reads files and changes nothing.
- The result is `{"reviews": [...], "failures": [...]}`. `reviews` holds
  `{"concern": "<name>", "answer": "<text>"}` for each review that completed,
  in the order above. `failures` holds the concern name of each review that
  did not complete, and is empty when all did.
- The run completes when at least one review completed and fails with an
  error code when none did.

## Scope

- Three calls, one of them on Codex.
- At most 1 USD and 300000 ms for each Claude call, and 500000 tokens in all
  for Codex.
- No tool that edits, writes or runs a command.

## Acceptance checks

- AC-1: Given a focus, the run completes and `reviews` holds the three
  reviews, each with its concern and answer.
- AC-2: The reviews are made together through the parallel call, and each can
  only read files.
- AC-3: When one review does not complete, the run still completes, and
  `failures` names that review's concern.
- AC-4: When no review completes, the run fails with an error code.
