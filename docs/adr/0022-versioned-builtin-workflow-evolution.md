# 0022 — Versioned builtin workflow evolution

- Status: accepted
- Date: 2026-07-16

## Context

Workflow definitions are immutable replay contracts identified by a stable ID
and a unique name/version pair. `interactive.chat.turn` version 1 was shipped
with an empty tool-capability set and a zero tool-call budget. Implementing
ADR-0020 changed those policy fields in the version-1 C++ seed, so a daemon
opening a durable database correctly rejected the stored definition instead of
silently changing old-run authority.

Existing version-1 runs must remain replayable under their original contract,
while newly admitted interactive turns need ADR-0020's bounded read-tool
authority. Mutating the stored row, accepting either policy under one version,
or rewriting existing runs would break deterministic replay and auditability.

## Decision

Preserve `interactive.chat.turn` version 1 exactly under definition ID
`00000000-0000-7000-8000-0000000000c1`, including its frozen Lua source,
capabilities manifest, empty tool-capability set, and zero tool-call budget.

Add `interactive.chat.turn` version 2 under distinct stable definition ID
`00000000-0000-7000-8000-0000000000c3`. Version 2 retains the same deterministic
Lua command sequence and engine compatibility, but freezes the accepted
ADR-0020 policy: `filesystem.workspace.read` and an eight-call ceiling.

Daemon startup idempotently seeds and verifies both exact rows. A mismatch in
either stored contract fails closed. New interactive turns select version 2
explicitly and freeze its policy and budget in the run. Recovery and replay do
not redirect versions: every existing run continues to load its immutable
`definition_id`, so version-1 runs remain zero-tool and version-2 runs retain
their bounded tool contract.

The separate ADR-0021 `builtin.workflow-agent` definition remains version 1;
this decision does not change its identity, source, policy, or admission rules.

## Alternatives considered

- **Mutate version 1 in place.** Rejected because persisted definitions and
  existing runs would no longer describe the contract under which they were
  admitted.
- **Accept both policies as version 1.** Rejected because one version would no
  longer identify one deterministic replay and authority contract.
- **Rewrite existing runs to the tool-bearing definition.** Rejected because
  it would retroactively grant authority and destroy historical provenance.
- **Keep all new interactive turns on version 1.** Rejected because it would
  leave ADR-0020's accepted interactive read-tool path unreachable.

## Consequences

Builtin evolution consumes a new stable definition ID and requires exact
compatibility fixtures for every retained version. Startup performs two
idempotent checks, new admission points at the latest explicitly selected
version, and tests must cover old-database startup, version-1 replay, version-2
admission, and mismatch rejection. Future builtin changes follow the same
append-only versioning rule rather than editing an accepted version.
