# 0038 — Completed console history as checkpoint authority

- Status: accepted
- Date: 2026-07-30

## Context

An immutable interactive context snapshot contains ordered console transcript
history, including completed assistant output from earlier chat runs. The
generalized checkpoint guard introduced by migration 0018 accidentally required
an assistant entry's completed `console_turn` to have the same `run_id` as the
newly admitted turn. The second and later chat turns therefore failed before
provider dispatch, despite the entry being selected into the current snapshot
and durably accepted in the same console.

The C++ repository validation and SQLite trigger must enforce one identical
authority invariant. Changing that invariant requires a new reversible
migration; migration 0018 is published and immutable.

## Decision

Accept an `assistant_output` checkpoint reference when all of the following
hold:

- the entry belongs to the admitting turn's immutable context snapshot console;
- the entry is the response entry of a `completed` console turn in that same
  console; and
- the existing checkpoint context, user-input citation, terminal tool, and
  artifact/run-session authority checks hold unchanged.

The source assistant turn need not share the new turn's `run_id`. Migration
0022 replaces the SQLite trigger with this predicate, and the store repository
uses the same rule. Its down migration restores migration 0018's predicate
exactly.

## Alternatives considered

- Keep the current-run equality. Rejected: it makes durable history unusable
  for every later interactive turn and contradicts immutable context snapshots.
- Omit prior assistant output from contexts. Rejected: it weakens the product's
  conversational-history contract rather than repairing authority validation.
- Validate only that an entry exists. Rejected: it would allow unaccepted or
  cross-console output to become checkpoint authority.

## Consequences

Checkpoint authority remains console-scoped and terminal-state-bound while now
matching the persisted history model. A fresh database and an upgraded database
share the same predicate; downgrade intentionally restores the prior behavior
only while migration 0022 is the latest migration. Regression coverage proves
the populated cross-run history case across downgrade and re-upgrade.
