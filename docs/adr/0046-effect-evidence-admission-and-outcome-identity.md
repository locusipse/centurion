# 0046 — Effect-evidence admission, outcome identity, and per-attempt operation scope

- Status: accepted
- Date: 2026-09-08
- Supersedes: [0045](0045-fenced-durable-extension-evidence.md)

## Context

[ADR-0045](0045-fenced-durable-extension-evidence.md) introduced the effect
record: an immutable, append-only durable row an executing handler publishes
under a generation fence, read back by recovery as a value-typed
`evidence_view`. Its core is right and is carried forward unchanged below. What
it did not do is say precisely enough *what an effect record's content means*,
*what makes a fence obsolete*, and *what an attempt's disposition is a
disposition of*. Implementation exposed five places where those three silences
produce observably wrong durable behavior.

**The result of a reconciled activity depended on how its host stopped.** Two
code paths publish terminal evidence. A handler publishing its own writes the
bare result; the worker's late-outcome path wrapped it in
`{"schema_version":1,"outcome":"succeeded","result":<X>}`. Reconciled
acceptance stores that content verbatim as `activities.result_json`. So a
handler that admitted an intent, performed its effect, returned success, and
was then drained — a graceful shutdown, not a crash — resumed its Lua workflow
with the envelope, while the identical handler whose worker was allowed to
finish resumed it with `<X>`. A durable activity result that differs by how the
host stopped is a replay-determinism break, and ADR-0045 never said which of
the two producers was correct because it never fixed what a terminal record's
content *is*.

**`fail` and `recover_expired` decided opposite fates for identical durable
evidence.** ADR-0045 justifies parking an activity whose effect was admitted
but whose outcome nobody observed. `recover_expired` applies that to the frozen
effect class: `pure` and `idempotent` keep their contract that repetition is
safe and go back to `pending`. The worker-return path did not — it routed *any*
unadmitted outcome to `reconciliation_required`, deliberately bypassing the
`retry_safe` value computed one line above. An `idempotent` activity whose
handler admitted an intent and then failed retryably parked forever, while the
same activity whose worker *died* was retried. ADR-0045's indefinite parking is
justified for at-most-once work; it was never justified for a class whose
frozen contract says repetition is safe.

**An earlier documentary record masked later admitted proof.** `evidence_view`
answered "what proves this outcome?" with the first `terminal_` record in
publication order across the whole activity, ignoring `disposition_` and
ignoring which attempt made the activity resolvable. Both durable consumers
require admitted proof: `recover_expired` reads
`terminal = 1 AND disposition = 'admitted'`, and `accept_reconciled_outcome`
refuses anything else, attempt-scoped. So for an `idempotent` activity whose
first attempt expired, was retried, and whose survivor then reported late, a
`documentary` record from attempt one preceded attempt two's `admitted` proof;
reconciliation marked the activity documentary-only, skipped acceptance, and
parked it permanently while genuine, acceptable proof sat in the same table.

**The fence is defined over generations, and a direct cancel moves neither.**
`activity_repository::cancel` bumps neither `lease_generation` nor
`cancellation_generation`, so a handler that outlived a direct activity cancel
could publish an **admitted `intent`** — the store telling it a brand-new
effect is authorized on an activity nobody will ever accept a result for — and
likewise a `checkpoint`, which ADR-0045 itself says "would assert live
ownership the publisher no longer holds." Acceptance is separately fenced on
`reconciliation_required`, so this was not a safety hole; it was ADR-0045's
first stated rule going unenforced on a reachable path.

**Per-operation keys, per-attempt disposition.** ADR-0045 is careful that an
activity is classified by its most blocking attempt "so one ambiguous attempt
is not masked by a sibling that resolved" — and then leaves exactly that
masking open one level down. The per-attempt disposition ORs "an admitted
intent exists", "a checkpoint exists" and "a terminal record exists" across
every record of the attempt. An attempt publishing operation A (intent →
terminal evidence) and operation B (intent only; effect started, never heard
from) classifies `resolved`, and reconciliation returns `accept_completion`.
B's ambiguity vanishes.

Every one of these lived on a path no test covered. The suite was green
throughout, which is why the decision, not only the code, needed correcting.

## Decision

ADR-0045 is superseded rather than amended, because several of its stated rules
change meaning. Everything not restated here is carried forward from it
unchanged.

### Carried forward from ADR-0045

- **The effect record itself**: one immutable, append-only row per publication,
  identified by `(attempt_id, operation_key)`, idempotent on identity *and*
  content, with typed `terminal` and process-identity columns rather than
  conventions inside caller-defined `content_json`.
- **The intent rule as the only source of negative knowledge.** No effect may
  start before its intent record commits, which is what makes a missing
  admitted intent a proof that nothing happened. Its observable half stays
  enforced in the schema: evidence or a checkpoint is refused unless an
  admitted intent exists for that attempt.
- **The admit/document asymmetry.** Late `evidence` is recorded as
  `documentary` rather than discarded, because the publisher may hold the only
  knowledge of an effect that really ran; a documentary record changes no
  status and creates no eligibility.
- **Structured process identity over a bare PID** — pid, start token, process
  group, and operation key compared together, with `reused` and `unknown` as
  first-class answers.
- **Reference-aware staging reclamation**, and **reconciliation receives
  values, not a handle**.
- **Attempt-scoped operation keys**, so a retry never inherits an earlier
  attempt's intent.

### Terminal evidence content is the activity result

A record with `terminal = 1` carries the activity's result, bare. Not a
description of it, not an envelope around it. `accept_reconciled_outcome`
stores that content verbatim as `activities.result_json`, so this is the rule
that makes a reconciled acceptance and a live `complete` indistinguishable to a
replaying workflow.

The worker's late-outcome path therefore publishes the bare result when its
handler reached success. Its non-terminal branch — a handler interrupted
mid-effect — keeps a self-describing shape, because that record proves nothing
about the effect and is never read as a result.

The alternative was to keep the envelope and have the acceptance path project
the result out of it. Rejected: it makes every future producer of terminal
evidence responsible for matching one consumer's parser, and it puts a
content-format assumption inside a store method that ADR-0045 deliberately
keeps ignorant of caller-defined content.

### An unadmitted outcome parks by effect class, not by how the host stopped

An unresolved failure — a real classified failure whose effect's outcome nobody
observed — parks the activity in `reconciliation_required` only where repeating
the effect is unsafe. `pure` and `idempotent` keep their frozen contract that
repetition is safe and are routed by the ordinary retry rules, exactly as
`recover_expired` returns one to `pending` on the identical durable shape.

The store is authoritative: it re-derives the class from the activity row
rather than trusting the caller's flag, so a worker cannot park an idempotent
activity by asserting `unresolved`. `not_dispatched` deliberately does not
qualify as safe here: an admitted intent contradicts it, and ADR-0045's whole
point is that absence of proof is not proof of absence.

### Proof identity: admitted, and scoped to a resolved attempt

`evidence_view::proven_outcome` searches only attempts the view classifies
`resolved`, and prefers an `admitted` record over a `documentary` one wherever
both exist. A documentary record is returned only when no admitted record
exists, which is what still lets a reconciler *report* a prior effect without
reviving eligibility.

This aligns the value-typed view with what the durable boundary will actually
accept. The view is the layer that decides *which* record to present; both
durable consumers then re-check admission themselves, so the view being wrong
never produced an unsound acceptance — it produced a permanently parked
activity holding acceptable proof, which is a liveness failure rather than a
safety one, and no less a defect.

### The fence for admitting an effect is the generations *and* the status

An activity that has reached a terminal status — `completed`, `failed`,
`cancelled`, or `abandoned` — is obsolete for admission whatever its
generations say. `intent` and `checkpoint` are refused on it exactly as they
are refused under an obsolete generation. `evidence` still commits, because an
effect that really ran before the cancel must stay visible.

Bumping a generation inside `cancel` was the alternative. Rejected: the
generations are the lease and cancellation *control* fences, read by claim,
completion, heartbeat and run-level cancellation checks, and moving one to
express "this activity is over" overloads a value whose meaning several
unrelated paths depend on. Reading the status the activity already carries
states the same rule without giving an existing column a second job.

Record `disposition` stays derived from the generations alone. Disposition
answers "was this published under the fence the publisher believed it held",
which is a question about generations; whether the resulting record can change
anything is decided by the separately fenced acceptance path, which refuses
every status but `reconciliation_required`.

### An attempt admits at most one operation

A second admitted `intent` under a different operation key, in the same
attempt, is refused with `conflict`. Republishing the same key with identical
content remains an exact repeat and returns the committed row.

This is what makes the per-attempt disposition sound. With one admitted
operation per attempt, ORing that attempt's records *is* a per-operation fold,
and ADR-0045's "most blocking wins" rule holds at both levels: an attempt's
unaccounted operation can no longer hide behind a sibling operation that
resolved, just as an ambiguous attempt cannot hide behind a sibling attempt
that resolved.

Folding disposition per operation key was the alternative, and it is not
implementable against the record shape ADR-0045 defined. Nothing links an
evidence record to the intent it resolves: the established convention publishes
an intent under `spawn:build` and its evidence under `spawn:build/exit`, so a
per-key fold would classify every intent key as permanently ambiguous. Adding
a resolves-this-key column is a schema change that buys a capability — several
concurrent operations inside one attempt — that no handler in the tree needs
and that multiplies the states recovery must reason about. A handler needing
two effects uses two attempts, or admits one composite operation and describes
its parts in `content_json`.

## Consequences

A reconciled result is now byte-identical to the result a live completion would
have committed, which is what replay determinism requires and what the previous
shape silently broke.

An `idempotent` or `pure` activity whose handler admitted an effect and then
failed retryably is retried rather than stranded. The honest cost is that such
a retry may repeat an effect whose outcome was never observed — which is
precisely the contract those two classes froze, and precisely what
`recover_expired` already did to the same activity when its host died.

An activity holding genuine admitted proof is accepted even when an earlier
attempt left a documentary record ahead of it, so the "retry, survivor reports
late, second attempt proves it" sequence no longer parks work permanently.

A handler that outlives a direct cancel is told `conflict` when it tries to
start something new, instead of being told a fresh effect is authorized. It can
still report what already happened, and that report still cannot revive the
run.

The restriction that bites hardest is one operation per attempt. It is a real
narrowing of what a handler may do inside a single attempt, and it is the price
of a disposition that cannot silently drop an unaccounted effect. It is
enforced in the store rather than in the schema, alongside the fence rules it
belongs with — the schema keeps the rules that are invariants of a row's own
shape, while the rules that require reading the activity's live state stay in
the repository method that already reads it.

No migration accompanies this decision: every rule here is a constraint on what
`publish_effect_record` and `fail` admit, or on how committed rows are read.
Migration 0025 and its reversibility argument are unchanged.
