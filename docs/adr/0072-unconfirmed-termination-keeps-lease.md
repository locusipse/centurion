# 0072 — An unconfirmed force termination records its ending and keeps the workspace lease

- Status: accepted
- Date: 2026-09-26
- Author: Claude Code agent, Centurion task 6940 (plan 1045 M2)
- Accepted-by: Operator, Centurion task 6940
- Accepted-on: 2026-09-26
- Ratification: independent
- Ratification-evidence: decision:1153

## Context

ADR-0059 made the workspace lease's release structural. The transaction that
records an execution's ending also deletes its lease, so no terminal path can
forget to give the workspace back.

One ending breaks the premise. After a force termination the supervisor
checks whether the process group still exists (ADR-0058, `group_survives`).
When it cannot confirm the group gone, it reports `unconfirmed`: the direct
child is reaped, but a descendant may still be running, and may still be
writing to the workspace. Releasing the lease then lets a second command, or
a second provider agent, into a workspace a survivor is using. The
supervisor's own comment names exactly that as the reason `unconfirmed`
exists.

The provider test spec says the same:
- scenario 2794: an unconfirmed termination defers to the survivor check;
- scenario 2803: the attempt directory persists until recovery has reaped the
  survivor.

## Decision

`command_executions` gains `termination_unconfirmed` (migration 0035,
default 0). An ending recorded with it set:

- keeps its real `terminal_class` (`timed_out`, `cancelled` or `failed`),
  because the child did end and the class says how;
- is the one ending `finish` records WITHOUT deleting the lease;
- can be released only by `command_execution_repository::release_unconfirmed`.
  That call refuses an execution that is still running, finished confirmed,
  or no longer holds a lease. It exists for the survivor check (task 6589),
  and nothing else calls it.

A command that never started cannot be marked unconfirmed.

The recorded launch sets the flag from the supervisor's
`termination_confirmation`. The provider handler keeps an unconfirmed
attempt's scratch directory, which recovery removes after the survivor
check (scenario 2803).

Decision 1153 asked for a new terminal class. It is a flag instead because
adding a value to `terminal_class` means rebuilding the table under its
CHECK. SQLite allows that only with foreign keys off, which cannot happen
inside the transaction every migration runs in, and
`workspace_execution_leases` references the table. The flag records the same
fact and keeps the lease the same way.

## Consequences

- Until the survivor check exists (6589, blocked), a workspace whose last
  launch ended unconfirmed stays refused `workspace_busy`. That is the safe
  direction, and the operator chose it.
- ADR-0059's "every terminal path releases by construction" now has exactly
  one stated exception, and it lives in the same transaction, so it can't be
  taken by accident.
- A reader tells "ended, group gone" from "ended, group possibly alive" from
  one column.

## Alternatives considered

- **Keep releasing and fold the fix into 6589.** Until then, a surviving
  group could share a workspace with a new launch. Rejected by the operator.
- **A new `terminal_class` value.** Not possible without a table rebuild the
  migration transaction forbids (above).
