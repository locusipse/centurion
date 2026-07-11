# 0001 — Versioned Lua durable-activity host

- Status: accepted
- Date: 2026-07-11

## Context

The initial `lua-5.5` adapter exposes only
`workflow.complete(result_json)`. Completing the durable-kernel walking
skeleton requires Lua to read its immutable run input, emit a durable activity,
stop at that command boundary, and receive the committed result during a fresh
replay. Adding globals to the existing adapter would change the behavior of
already-frozen source because a workflow can branch on whether a global exists.

The first activity bridge must prove replay and recovery without prematurely
exposing arbitrary effect classes or policy construction to generated Lua.

## Decision

Keep `engine_version = "lua-5.5"` as the completion-only compatibility surface.
Introduce `engine_version = "lua-5.5-v1"` with these additional host functions:

```text
workflow.input()
workflow.activity(command_key, activity_type, input_json)
```

`workflow.input()` returns the run's frozen input as a JSON string and has no
side effects.

`workflow.activity(...)` is restricted in v1 to activities registered with the
`pure` effect contract. It validates non-empty command and type identifiers and
JSON input, computes the SHA-256 of the exact validated input bytes, and emits a
command with fixed empty reconciliation and late-result policies, a single
attempt retry policy, no idempotency key, and no timeout.

On first encounter, the call returns control to C++ by terminating the current
Lua evaluation with an internal sentinel; the workflow worker atomically
persists the activity and waiting state. No Lua stack or coroutine survives.
After the activity reaches a terminal state, the worker evaluates the frozen
source in a new Lua state. Matching recorded commands return their recorded
result. A changed command key, type, input, hash, or policy is rejected by the
existing replay validator as nondeterministic before a new effect is scheduled.

A recorded failed or cancelled activity becomes a structured workflow failure.
A recorded non-terminal activity at evaluation time is invalid durable history.

## Alternatives considered

- **Expand `lua-5.5` in place.** Rejected because global availability is
  observable workflow behavior and would weaken frozen-engine replay semantics.
- **Serialize the suspended Lua state.** Rejected because native interpreter
  state is not a stable durable compatibility format.
- **Let Lua declare every effect and retry policy.** Rejected for the first
  bridge because incorrect effect classification is a recovery-safety risk.
- **Expose only `agent.run` immediately.** Deferred until the agent activity and
  model persistence schema exist; the pure primitive proves the durable seam
  without inventing that subsystem early.

## Consequences

The daemon must retain both Lua engine registrations while definitions using
either key may exist. Typed helpers such as `agent.run` and `gate.run` can later
compile to durable commands under new versioned host surfaces. Supporting
idempotent, reconcilable, at-most-once, or unsafe activity calls requires a new
contract that derives effect classification from trusted registration and
frozen policy rather than arbitrary Lua input.
