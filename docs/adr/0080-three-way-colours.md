# 0080 — Fan out three independent Colours tasks

- Status: accepted
- Date: 2026-12-07
- Author: Codex, workspace work item 41
- Accepted-by: Codex, workspace work item 41
- Accepted-on: 2026-12-07
- Ratification: self

## Context

The existing Colours workflow joins two child branches and runs the red
and blue notes tasks in order. Its single disposable guest serializes
native work. A separate fixture can demonstrate real overlap without
breaking the red-before-blue dependency.

## Decision

The parallel Colours command starts exactly three owned children through
the engine. They independently write red notes, a count of two, and green
notes. Each task is bound by the native host to its own distinct, attested
Codex guest and executor. The run exposes one shared read-only terminal
feed. The parent joins all three successful receipts and fails fast if
any child fails. Each receipt and retained artifact belongs to its own
activity attempt.

The existing guest guard, fixed prompt, workspace scope, and interactive
turn corroboration apply to all three slots. Guest IDs are supplied only
to the host and never to Lua.

## Consequences

The parallel fixture needs three fresh guests and three activity slots.
It uses the engine's existing fan-out and join protocol. The original
Colours workflow retains its task order and single guest.
