# 0029 — Model-attempt pre-dispatch state boundary

- Status: accepted
- Date: 2026-07-19

## Context

ADR-0027 requires a durable `model_pending` boundary before model dispatch and
`model_streaming` after the dispatch fact commits. Its repeated state diagram
did not explicitly describe the boundary between a terminal failed attempt and
a same-route retry, repair, or safe failover. The first generalized supervisor
could therefore finish an attempt while the logical turn remained
`model_streaming`, then freeze and dispatch the next attempt without first
committing a new pending boundary.

That ordering makes the turn projection disagree with the attempt/effect
ledger at retry and failover crash boundaries. It also prevents recovery from
distinguishing an attempt that has not been dispatched from one whose dispatch
fact committed.

## Decision

This decision clarifies ADR-0027 without changing its terminal states, replay
authority, fences, or provider-handoff policy.

Every model attempt has its own durable pre-dispatch boundary. Before freezing
or dispatching a retry, repair, continuation, or failover attempt, the
supervisor commits the logical turn as `model_pending` under the turn,
run-control, and cancellation generations. A terminal failed attempt therefore
permits `model_streaming -> model_pending`. A completed tool batch continues to
use `tool_results_recorded -> model_pending`.

The new attempt and its complete immutable adapter snapshot are frozen only at
that pending boundary. The request-dispatch effect commits before external I/O;
only after that fact commits does the supervisor advance
`model_pending -> model_streaming`. A crash before dispatch reopens as pending
and may safely continue. A crash after dispatch reopens as streaming and uses
the existing ambiguity rules unless a terminal attempt effect proves the
request outcome and permits another pending boundary.

Exactly one terminal logical-turn transition remains authoritative. Retry,
repair, and failover do not publish assistant content, relax global budgets, or
alter checkpoint and handoff authority.

## Consequences

- Turn and attempt projections agree at every retry/failover commit boundary.
- Recovery can fail closed after an unpaired dispatch while safely continuing
  after a terminal failed attempt.
- The legal nonterminal transition set gains only
  `model_streaming -> model_pending`; terminal states remain immutable.
- Tests must inject restart and stale-generation races before and after the new
  pending and dispatch commits.
