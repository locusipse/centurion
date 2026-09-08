# 0045 — Fenced durable extension evidence

- Status: superseded by 0046
- Date: 2026-09-07

> Superseded by
> [ADR-0046](0046-effect-evidence-admission-and-outcome-identity.md), which
> carries this decision's core forward — the intent rule as the only source of
> negative knowledge, the admit/document asymmetry, structured process identity,
> reference-aware staging reclamation, attempt-scoped operation keys — and
> corrects what this decision left underspecified: what a terminal record's
> content is, when an unadmitted outcome parks, which record counts as proof,
> what makes a fence obsolete, and what an attempt's disposition is a
> disposition of.

## Context

[ADR-0044](0044-persisted-activity-contract-references.md) pins *which*
implementation may serve a persisted activity.
[ADR-0043](0043-durable-run-resource-reservations.md) charges *how much* one
attempt may consume. Neither records *what an attempt actually did to the
outside world*, and `centurion.extension` currently gives a handler no way to
say so.

That gap is load-bearing for every effect class above `pure`. An
`activity_attempts` row carries `dispatch_state` — `not_dispatched`,
`dispatched`, `acknowledged`, `ambiguous` — which is a single forward-only
enum for the whole attempt. It cannot name a specific operation, cannot carry
the operation's content, cannot say which OS process was started, and is
written by the worker rather than by the handler that owns the effect. When a
host dies mid-attempt, `recover_expired` reads that enum and classifies the
activity by its frozen `effect_class` alone. For a `reconcilable` or
`at_most_once` activity it stops at `reconciliation_required`, which is
correct but uninformative: the reconciler is told *that* the outcome is
unknown and nothing about *what* was attempted.

The worst shape is the process-start window. A handler that spawns a
subprocess crosses an interval between `fork`/`posix_spawn` returning and the
host committing the child's identity. A host that dies inside that interval
leaves a durable record identical to a host that died *before* spawning
anything. Today both read as "nothing recorded". Treating the first as the
second repeats an effect that already ran; treating the second as the first
strands work that never started. The tech spec is explicit that this window is
"explicitly ambiguous" and that "recovery must not infer absence from a missing
PID record."

A PID alone cannot resolve it afterwards either. PIDs are reused, so observing
a live process at the recorded number is not evidence that it is *our* process,
and observing no process at that number is not evidence that ours never ran.

The closest existing precedent is artifact upload staging: `artifact_uploads`
rows carry a generation fence and a pre-allocated `commit_object_key`, and
startup reconciliation compares durable rows against confined filesystem
evidence rather than re-performing the upload. That pattern — commit the
intent, then reconcile from evidence — is the right one; it is simply not
available to an extension handler, and it has no notion of an operation key.

There is no `operation_key` concept anywhere in the tree today. Introducing one
is a new durable concept, and the fence semantics below change the replay
model, so this decision is recorded before implementation.

## Decision

Add one immutable, append-only durable record kind — the **effect record** —
that an executing handler publishes under a fence, and expose it to a
reconciler as a value-typed read-only view that holds no database handle.

### Identity and immutability

`activity_effect_records` holds one row per published record: the owning
activity, the concrete attempt, a caller-chosen `operation_key`, a `kind` of
`intent`, `checkpoint` or `evidence`, canonical `content_json` with its
`content_sha256`, the two generations observed at publication, a fence
`disposition`, a `terminal` flag, three typed process-identity columns, an
optional `staged_object_key`, and `published_at`.

Terminality and process identity are typed, constrained columns rather than
conventions inside `content_json`. Recovery has to answer "is this outcome
proven?" and "is that process ours?" without interpreting caller-defined
content, so the two facts recovery depends on are schema-enforced: `terminal`
is valid only on an `evidence` record, and the process columns are valid only
on a `checkpoint` and must be wholly present or wholly absent.

Identity is `(attempt_id, operation_key)`. Publication is idempotent on
identity *and* content: republishing an operation key with byte-identical
canonical content and the same kind returns the committed row unchanged, and
republishing that key with different content or a different kind is refused
with `conflict`. An update trigger makes a published row immutable, so an
acknowledgement means a durable commit that nothing later rewrites.

Keys are attempt-scoped rather than activity-scoped on purpose. A later attempt
reusing the same logical key must not silently inherit the earlier attempt's
record — that would let a retry believe it had already published an intent it
never published. Cross-attempt reasoning is the reconciler's job, performed
over the activity-scoped read, not something the uniqueness constraint should
quietly do.

### The intent rule makes absence provable

**No effect may start before its intent record commits.** This ordering rule is
what gives recovery any negative knowledge at all: if no admitted `intent` row
exists for an attempt, the effect provably never started, because starting it
would have required committing one first. Every other durable signal in this
area is one-sided — evidence proves something happened, but its absence proves
nothing. The intent record is the only construct that lets the runtime say
"nothing happened" and be right.

The rule is a contract on handlers, not something the store can enforce from
the inside, so the store enforces its observable half: an `evidence` or
`checkpoint` record is refused unless an admitted `intent` already exists for
that attempt. A record cannot document an effect that was never admitted.

### The fence admits effects but never suppresses evidence

Every publication carries the `cancellation_generation` and `lease_generation`
the handler believes it holds. The store compares them against the activity
row and takes one of three paths:

- **Current fence.** The record is committed with disposition `admitted`.
- **Obsolete fence, `intent` or `checkpoint`.** Refused with `conflict`. An
  obsolete generation must not admit a new effect, and a checkpoint on a stale
  fence would assert live ownership the publisher no longer holds.
- **Obsolete fence, `evidence`.** Committed with disposition `documentary`.

The asymmetry is the point. A worker whose lease expired, or whose run was
cancelled, may still be holding the only knowledge of an effect that really
happened; discarding that report to keep the fence tidy would destroy the
evidence a reconciler needs and would make an already-executed effect look
retryable. So late evidence is recorded — but a `documentary` record changes no
activity status, clears no cancellation, and creates no eligibility. It
documents a prior effect without reviving it.

Terminal acceptance stays where it already is. Nothing in this decision
completes, fails, or cancels an activity; `complete` remains separately fenced
on `lease_generation` exactly as before. Publishing evidence and accepting a
result are deliberately two different fences, so proving what happened never
becomes a side channel for changing what the run is allowed to do next.

### Process identity is a structured claim, never a bare PID

A process-start `checkpoint` carries a complete identity: the `pid`, a
`start_token` that distinguishes a reused PID from the original process, a
`process_group` establishing process-tree ownership, and the row's
`operation_key`, which names the operation the process was started for.
Ownership is decided by comparing all four against an observation. A match on
`pid` alone classifies as `reused`, never as `owned`; and observing nothing at
the recorded `pid` classifies as `unknown`, never as absent, because a process
that already exited is indistinguishable from one that never ran. A supervisor
therefore cannot claim a process is its own — or that killing the host killed
the subprocess tree — on PID evidence alone.

Recovery classifies each attempt into exactly one **effect disposition**:

| Disposition | Durable shape | Recovery may |
|---|---|---|
| `no_effect_admitted` | no admitted `intent` | retry; the effect provably never started |
| `ambiguous_start` | admitted `intent`, no checkpoint, no terminal evidence | **not** repeat the effect; report ambiguity |
| `unresolved` | a checkpoint exists, no terminal evidence | **not** repeat; probe the recorded identity |
| `resolved` | terminal `evidence` present | accept the proven outcome once |

`ambiguous_start` is the crash window, and it is reported as ambiguity rather
than as absence. An activity is classified by its most blocking attempt, so one
ambiguous attempt is not masked by a sibling that resolved. Reconciliation reads these records to *discover* an outcome;
it never reruns the original effect merely to find out what happened.

### Staging is reclaimed by reference, not by age

An evidence record that publishes large output records the
`staged_object_key` it refers to. Reclamation is reference-aware: a staged
object named by any effect record is retained, and only staging that no record
references is reclaimable. The store answers the reference question as a pure
read — `reclaimable_staged_objects` returns the subset of caller-supplied
candidates that nothing references — and the caller owns the filesystem
deletion, exactly as ADR-0032 keeps the atomic rename outside the store
transaction. Retention is deliberately by *any* record rather than by *live*
attempt: evidence proving a completed effect must stay readable long after the
attempt that wrote it ended.

### Reconciliation receives values, not a handle

`extension::load_evidence` reads an activity's records once and returns an
`evidence_view` — a value type owning a vector of records and a computed
disposition, with no pointer to a repository, connection, or database. A
reconciler receives that view. This keeps the Components rule that "no raw
database/repository handle crosses the interface" true for the recovery path as
well as the execution path, and makes reconciliation logic testable against
constructed evidence with no database at all.

### Reversibility

Migration 0025 adds one table and its indices. Its down file aborts while any
effect record exists, for the same reason ADR-0044's does: an attempt whose
effect was durably recorded cannot be re-expressed as an attempt that recorded
nothing, and a reversible pair that silently discards recorded meaning is not
reversible. A database that never published an effect record downgrades,
reapplies, and keeps every row it had.

## Alternatives considered

- **Widen `activity_attempts` with evidence columns.** Rejected: one attempt
  publishes several records under several operation keys, so a fixed column set
  cannot hold them, and a mutable column cannot be immutable-by-construction.
- **Reuse `dispatch_state` for the crash window.** Rejected: its `ambiguous`
  value is one enum for the whole attempt, cannot name the operation or carry
  its content, and is written by the worker rather than the handler that owns
  the effect.
- **Refuse late evidence on an obsolete generation.** Rejected: it destroys the
  only record of an effect that really executed, and makes an at-most-once
  effect that already ran look eligible for retry.
- **Accept late evidence and revive eligibility.** Rejected: it lets an expired
  lease resurrect a cancelled run, which is exactly the fence the cancellation
  generation exists to enforce.
- **Activity-scoped operation keys.** Rejected: a retry reusing a logical key
  would inherit the previous attempt's intent and conclude it had already
  published one, skipping the commit that makes absence provable.
- **Record the PID alone.** Rejected: PID reuse means a live match is not
  ownership and a missing match is not absence, so a bare PID cannot answer
  either question recovery asks.
- **Infer absence from a missing PID record.** Rejected explicitly by the tech
  spec, and unsound: it repeats effects that already ran.
- **Reclaim staging by TTL.** Rejected: it can delete output that committed
  evidence still references. TTL expiry remains correct for `artifact_uploads`,
  which no evidence record references.
- **Hand the reconciler a repository reference.** Rejected: it puts a live
  database handle across the public extension boundary and makes reconciliation
  untestable without a database.

## Consequences

An extension handler gains a durable place to say what it is about to do, what
it started, and what happened, and gets a refusal rather than a silent
overwrite when it contradicts itself. A handler performing an external effect
must now publish an intent before starting it; a handler that does not is
correct only for `pure` activities, where there is nothing to reconcile.

Recovery gains the ability to distinguish "never started" from "cannot tell",
and reconciliation gains a value-typed view it can be tested against without a
database. Operators gain an inspectable per-operation trail where previously
there was a single per-attempt enum.

The cost is that ambiguity is now visible and persistent. An `ambiguous_start`
attempt does not resolve itself: it waits for a reconciler with authoritative
external knowledge, or for an operator. That is the honest outcome — the
alternative is a runtime that guesses — but it means at-most-once work can park
indefinitely, and the durable record grows with the number of published
operations rather than with the number of attempts.

The unresolved implementation choice is the source of `start_token`. It is
platform-specific (process start time on Linux via `/proc`, `proc_pidinfo` on
macOS), and this decision fixes only that the token must be recorded and
compared, not how a host obtains it. A host that cannot supply a trustworthy
token must record that fact rather than substitute a weaker one, on the same
principle ADR-0043 applies to unaccountable token ceilings: the runtime does
not claim proof it does not have.
