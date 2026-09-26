# 0069 — The supervisor can be stopped: by a stop token, or by what the caller reads

- Status: accepted
- Date: 2026-09-25
- Author: Claude Code agent, Centurion plan 1045 task 6600
- Accepted-by: Claude Code agent, Centurion plan 1045 task 6600
- Accepted-on: 2026-09-25
- Ratification: self

## Context

ADR-0058's supervisor ends a command's process group on its deadline:
SIGTERM, a bounded grace, SIGKILL. Its own documentation also promised that
"a cancellation ends the whole group", but nothing but the deadline ever did.
A cancelled activity or a host shutting down had to wait for the child.

Recorded vendor streams (tests/provider/captures) made the gap concrete. With
an invalid key, Claude Code 2.1.282 retries for about three minutes and
codex-cli 0.157.0 reconnects ten times before either fails. The stream
announces the refusal on its first retry, so the caller knows the outcome
within a second but has no way to act on it.

## Decision

`launch_observer`, the optional second argument to `run` that already carries
the caller's launch hooks, gains two inputs:

- `on_output(std::string_view) -> bool` is offered each chunk of stdout as it
  arrives, before retention, so it sees bytes beyond `output_limit_` too.
  Returning `false` asks the supervisor to stop.
- `stop` is a `std::stop_token`, honoured within the supervisor's 5 ms poll.

A stop ends the group exactly as a deadline does (SIGTERM, grace, SIGKILL),
except that the deadline stands down and the grace timer is re-armed from the
moment of the request. The outcome's disposition is a new value,
`cancelled`, and `classify_run` reports a stopped run without a terminal
object as `cancelled`, never `timeout`: nothing ran out of time, and a caller
told otherwise would retry. The ledger's terminal classes already include
`cancelled` (migration 0029). A stop is idempotent, and ignored once the
deadline has fired or the group is gone.

Both inputs live on the observer rather than on `command_request`, whose
designated initializers are exhaustive throughout the tree, so every existing
caller is unchanged.

## Consequences

- A provider launch can end a vendor as soon as its stream shows a refusal
  (tech spec D8), rather than after its retries or its deadline.
- Activity cancellation and host shutdown have a way to reach a running
  command; wiring them to it is the handler's job.
- The `termination_confirmation` rules are unchanged: a stop that needed
  SIGKILL is confirmed only when no group member remains.
