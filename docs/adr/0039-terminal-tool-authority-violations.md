# 0039 — Terminal tool-authority violations

- Status: accepted
- Date: 2026-07-30

## Context

Each generalized agent turn freezes an exact tool snapshot. A model response
that requests a tool when no authority was frozen, or names a tool outside that
snapshot, is an authorization violation. The same-route repair classifier
incorrectly treated both outcomes as repairable protocol defects, allowing a
second provider request under the same turn after the violation had already
been durably classified.

That extra request can consume a later scripted response and can turn a
forbidden-tool console turn into a completed response. It violates the
read-only workspace boundary recorded by ADR-0020 and the frozen generalized
turn authority of ADR-0031.

## Decision

`unauthorized_tool_call` and `unknown_tool` are terminal generalized-turn
failures. After either classification, the daemon records the failed model
attempt and completes the owning activity/console turn as failed; it sends no
same-route repair request and admits no workspace effect.

Repair remains available, once and within the frozen global budget, for
non-authority response-shape defects such as mixed terminal output, duplicate
calls, excessive calls, malformed arguments, and invalid continuation payloads.

## Alternatives considered

- Repair forbidden calls with another provider request. Rejected: the model has
  already crossed the frozen authority boundary, and the extra request can
  alter terminal console semantics without new user input.
- Disable every protocol repair. Rejected: it discards bounded recovery for
  malformed responses that do not request unauthorized authority.
- Admit a failed logical tool call and continue. Rejected: no authorized tool
  operation exists to admit, and continuation would present a false tool result
  as model-visible authority.

## Consequences

The exact advertised tool set is an execution boundary as well as a rendering
boundary. A rejected out-of-snapshot tool request consumes one model attempt
and has one terminal failure outcome. The terminal path preserves restart and
workflow continuation ordering because no later scripted provider response is
consumed by the failed console turn.
