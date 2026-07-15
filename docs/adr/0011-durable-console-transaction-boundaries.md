# 0011 — Durable console transaction boundaries

- Status: accepted
- Date: 2026-07-14

## Context

Centurion is adding durable operator console sessions whose transcript can be
viewed by a line REPL or a TUI. A plain-text submission starts a durable
workflow, while an explicit command may create or control other durable work.
The client can disconnect after submission, either process can restart, and
multiple clients can race a submission or attach to the same transcript.

The console therefore cannot use client memory, a connection-local queue, or a
model stream as its source of truth. The SQLite store is authoritative, and
[ADR-0005](0005-durable-authenticated-request-ledger.md) already requires a
principal-scoped request-ledger decision, domain mutation, and replayable
outcome to share one non-suspending writer transaction. This decision fixes the
console-specific atomicity and recovery invariants before a migration or
repository implementation chooses concrete tables, columns, and indexes.

## Decision

### Committed transcript and ownership

A console session is a durable operator transcript, distinct from an agent
session and from every workflow run linked to it. Closing a console prevents
new submissions but does not cancel or delete linked runs.

Only committed console entries belong to the reconnect contract. Entries are
append-only and have a strictly increasing, gap-free sequence within one
console session. The session's current sequence and each appended entry advance
in the same transaction. Sequence allocation is performed on the serialized
SQLite writer path; clients, model streams, and notification queues never
allocate or predict it.

Transient model output is not a console entry. It may be exposed later as
explicitly non-durable progress, but it cannot advance a durable cursor, supply
restart state, or be presented as a completed assistant response.

Every console read or mutation is authorized against the authenticated
principal and target session. Possession of a console identifier grants no
access. Authentication secrets and unredacted secret-bearing diagnostics are
never transcript content.

### Submission admission and idempotency

All console mutations use ADR-0005's `(principal, request_id)` ledger boundary.
The daemon, not the client, classifies opaque submitted input. Blank input is a
successful no-op with no entry, turn, run, link, or cursor advance; explicit
command input is parsed by the daemon-owned command catalog; other valid input
is conversational.

Conversational admission is one short SQLite writer transaction that:

1. admits or replays the authenticated request-ledger operation;
2. authorizes the session and validates that it is open;
3. atomically wins the session's active-turn constraint;
4. appends the accepted user entry;
5. creates one chat-turn identity and one ordinary durable workflow run with
   its initial durable history;
6. links that run to the console and accepted entry; and
7. records the normalized ledger outcome from which the same entry, turn, and
   run identities can be reconstructed.

Commit is the acceptance point. Before it, none of those entities is visible;
after it, all of them are visible. Failure or cancellation before commit rolls
back all of them. The daemon dispatches workflow execution and publishes
notifications only after commit. No database transaction spans a coroutine
suspension, model call, tool execution, workflow evaluation, transport write,
or other external effect.

A matching retry, including one after an ambiguous transport failure or daemon
restart, returns the original semantic outcome and creates nothing. Reusing the
request ID for different semantic input follows ADR-0005's conflict rule. A
concurrent different request is serialized by the writer. If a non-terminal
chat turn already exists, conversational admission returns a recoverable
conflict and commits no transcript entry, turn, run, or link for the losing
request.

At most one chat turn per console may be non-terminal. This constraint is
enforced by durable conditional admission, not an in-memory mutex or a
check-then-insert sequence. It does not serialize independently linked workflow
runs, watchers, or daemon commands whose own authorization and state rules
permit them to proceed.

An accepted daemon command and its normalized result are durable transcript
facts governed by the same ledger and writer rules. Any command that creates or
changes durable domain work composes the command entries, domain mutation,
links, and replayable ledger result into the operation's atomic commit. Command
interpretation performs no shell expansion and has no model fallback. The
schema and command implementation tasks will select the concrete normalized
representations; they may not weaken this atomic visibility rule.

### Response commitment

A chat workflow may commit at most one final assistant response for its turn.
The console-response activity uses a stable replay identity derived from the
turn and is idempotent independently of delivery count. In one writer
transaction it verifies the authoritative turn/run relationship, appends the
assistant entry if none exists, records that entry as the turn's response, and
advances the turn projection consistently with the accepted activity result.
A matching replay returns the existing response identity. A different result
for an already committed response is an invariant conflict and never replaces
or appends to the response.

Model bytes, a provider success, or an in-memory activity result are not a
committed response. The assistant entry is visible and publishable only after
the response transaction commits. Stream failure, cancellation, or an
ambiguous external model outcome before that boundary cannot promote partial
content into the transcript.

### Replay, watch handoff, and restart

Entry commit order is the sole durable console event order. A watcher reads
committed entries after its session-local cursor and crosses to post-commit
notifications through a handoff that cannot miss a commit. Notifications are
hints to re-read durable sequence, not authoritative events. Bounded slow
consumers may be disconnected with a resumable outcome; they never hold a
writer transaction or backpressure workflow execution.

On startup, before console service readiness, the daemon reconciles each
non-terminal console-turn projection with its linked workflow and committed
entries. Reconciliation is deterministic and idempotent:

- a committed response entry is authoritative and the turn converges to the
  corresponding completed projection;
- a non-terminal linked run restores the derived active projection and remains
  eligible for ordinary workflow recovery;
- a terminal linked run with no committed response converges to the matching
  failed or cancelled console outcome and may append at most one durable,
  idempotent daemon notice; and
- an impossible or conflicting relationship fails closed as an invariant
  error rather than inventing success or starting duplicate work.

Restart never reconstructs a coroutine, a client connection, a notification
buffer, or partial model output. Ambiguous external effects continue to follow
the workflow activity effect and reconciliation policy; the console layer does
not make them retryable merely to complete a transcript.

## Alternatives considered

- **Append input before creating the run.** Rejected because a crash would
  leave accepted conversational input with no durable execution identity.
- **Create the run and append the transcript in separate transactions.**
  Rejected because observers and retries could see or create only half of one
  accepted operation.
- **Serialize turns with an in-memory session lock.** Rejected because it does
  not arbitrate multiple adapters and disappears on restart.
- **Persist streamed model deltas as assistant transcript entries.** Rejected
  because partial or retried output would become indistinguishable from a
  committed answer and would make replay depend on provider delivery chunks.
- **Use the workflow run alone as console state.** Rejected because console
  lifecycle, ordered commands, notices, and independently linked runs are
  operator-facing durable concepts with different ownership.
- **Let startup retry any incomplete external step.** Rejected because effect
  safety is decided by the existing activity contract, not by console recovery.

## Consequences

The console migration must enforce append-only session ordering, one active
turn, stable turn/run/response relationships, and idempotent response and notice
commitment. The repository API must offer transaction-composable operations so
the daemon can include existing run and request-ledger mutations without
opening nested or suspension-spanning transactions.

Fault tests must interrupt admission and response commitment on both sides of
every commit, race duplicate and distinct submissions, and restart during
projection reconciliation. Every outcome must converge to zero or one accepted
input, exactly one linked chat run for an accepted turn, and at most one final
assistant response. Exact schema names and migration SQL remain the console
schema task's responsibility.
