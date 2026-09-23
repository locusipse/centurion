# 0059 — The command execution ledger, and one lease per workspace

- Status: accepted
- Date: 2026-09-23
- Author: Claude Code agent, Centurion tasks 6583/5805
- Accepted-by: Claude Code agent, Centurion tasks 6583/5805
- Accepted-on: 2026-09-23
- Ratification: self

## Context

[ADR-0058](0058-workspace-execution-supervisor.md) fixed what the supervisor
does to a child process, and deferred everything durable: the record a command
leaves behind, and the rule that stops two commands running in one workspace at
once. Migration 0029 adds both.

They are different kinds of fact and this ADR keeps them apart. *What did this
host run, under whose policy, and how did it end* is a question about the past,
answered forever after the process is gone. *Is this workspace busy* is a
question about the present, with exactly one answer at a time.

## Decision

### Two tables, because they answer questions with different lifetimes

`command_executions` is append-only history. `workspace_execution_leases` is
current state, and empty most of the time. Folding the lease into the ledger as
a nullable "still holding it" column would make the busy question a scan over
history, and would let two rows claim the same workspace with nothing in the
schema to prevent it.

### Exclusivity is the primary key

`workspace_execution_leases.workspace_id` is the PRIMARY KEY. A second holder
cannot be inserted at all, so exclusivity holds even if every writer above it
is wrong. A counter, a status column, or a convention that writers agree to
check can all drift out of agreement with reality; a primary key cannot.

### `workspace_busy` is terminal, not queued

A command that cannot take the lease never ran, and is recorded with that
terminal class rather than waiting. Queueing would turn a bounded wait into an
unbounded one, and the caller that asked for a command with a deadline would
get neither the command nor the deadline.

### Expiry bounds a wait; it never authorizes a steal

`expires_at` is advisory. An expiry cannot distinguish a crashed holder from a
slow command, so treating it as permission to take the lease would run a second
command in a workspace the first is still writing to. A daemon that dies
holding a lease is resolved through the `opaque_effect` reconciliation path
keyed on `owning_attempt_id`.

The owner is an ATTEMPT, not a `tool_calls` row. `tool_calls` admits exactly one
`tool_name` (`workspace.read_file.v1`, migration 0011), so a lease taken for a
command could never name a row in it, and widening that CHECK to make the
reference work would loosen an authorization constraint to satisfy a
bookkeeping one.

### The arguments are never stored, only their digest

An argument tail can carry a secret — the same reason task 5808 redacts it at
the telemetry surface. A digest still proves two executions ran the same
vector, which is what replay and audit actually need, without keeping the
vector anywhere.

### Process identity is not duplicated here

Whether an effect provably started, and the typed process claim that proves it,
live in `activity_effect_records` (ADR-0045/0046). A copy in this ledger would
give recovery two answers and no rule for choosing between them, and the copy
would be the one written by the less careful path.

### A running execution has no terminal class, and says so

The ledger row must exist before its outcome does, because the lease
references it. `terminal_class` is therefore NULL until the command ends,
rather than carrying a placeholder value: an execution interrupted by a crash
and never finished would otherwise read as an ending somebody observed.
`completed_at` separates the two states, and a CHECK ties the pair together so
a row can never be half-running and half-over.

### Release rides in the transaction that records the ending

`finish` deletes the lease in the same transaction that makes the execution
terminal. That is what makes "released on completion, deadline, cancellation
and spawn failure" a property of the schema path rather than a discipline
every caller must remember: there is one terminal path, and it cannot record
an ending without giving the workspace back. An outcome is recorded once, so a
late duplicate cannot reach the release at all.

### The terminal class and the exit status cannot disagree

`spawn_failed` and `workspace_busy` mean no child existed, so a CHECK refuses an
exit status or a signal beside either. Encoding it in the schema rather than in
the writer means no reader ever meets a row whose halves contradict each other,
and reconciliation can classify an outcome without parsing anything.

## Consequences

- `command.exec` (task 6703) and the provider adapters record outcomes through
  a schema that already refuses the rows they must not write.
- Task 5793's `command_policies` table will add the foreign key that
  `policy_entry_name` / `policy_digest` currently carry without one; the digest
  is meaningful on its own in the meantime, since it proves what the rules WERE
  rather than what they are now.
- Every existing migration-ladder test gained one rung. This is the repository's
  standing convention for a new migration — prepend a step, never renumber an
  existing one, since renumbering leaves the ladder one short of the migration
  under test while still passing.
- What this does NOT decide: the transcript staging path (task 6588), resource
  ceilings (5799/6585), network policy (6586), and terminal classification of a
  provider agent's own failures (6587). Each writes into columns this migration
  defines; none changes their meaning.
