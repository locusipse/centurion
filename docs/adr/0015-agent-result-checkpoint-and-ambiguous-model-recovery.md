# 0015 — Agent result checkpoint and ambiguous model recovery

- Status: accepted
- Date: 2026-07-15

## Context

`agent.run` performs an external CLIProxyAPI request inside a durable activity.
Its redacted model ledger can prove that a response completed, but deliberately
does not retain response content. A daemon can stop after committing the
completed model effect and before the activity worker commits its result. On
restart, replaying the provider request could duplicate an external effect,
while the digest-only ledger cannot reconstruct the exact result required by
`console.response.commit`.

The converse boundary is also important: once request dispatch has been
recorded, worker loss cannot prove whether the provider observed the request.
Automatically treating that attempt as a pre-dispatch failure would permit an
unsafe replay.

## Decision

When a model response is complete and accepted, atomically commit its redacted
terminal model effect, usage, attempt transition, and the exact final
`agent.run` result as a checkpoint in the owning activity's existing
`result_json` column. The activity remains `running` until the fenced activity
worker performs the ordinary completion transaction. That completion must use
the exact checkpointed bytes. A recovered worker returns the checkpoint and
does not contact the provider again.

An attempt with a durable `request_dispatched` effect but no terminal effect is
classified `response_ambiguous` after worker loss. It is terminally failed and
is never retried or failed over automatically. Attempts with an authoritative
provider rejection may follow the frozen bounded retry/failover policy because
the provider outcome proves that no usable response was accepted.

The outer version-1 Lua activity envelope remains `pure` for replay scheduling,
but `agent.run` is permitted on that trusted built-in surface only because its
internal model-effect ledger and checkpoint implement the stronger recovery
contract. User-authored arbitrary external effects remain forbidden by
ADR-0001.

## Alternatives considered

- Store response content in `model_effects`. Rejected because that ledger is a
  redacted audit surface and would become a second content authority.
- Replay every incomplete provider attempt. Rejected because disconnect or
  restart after dispatch is ambiguous and can duplicate an effect.
- Add a new result-outbox table. Rejected because the activity row already owns
  the authoritative result and can hold the pre-completion checkpoint without
  a schema change.
- Complete the activity inside the model repository transaction. Rejected
  because activity completion also fences the worker, closes its attempt,
  advances the workflow run, and appends workflow history.

## Consequences

Recovery can reproduce the exact activity result across the model-effect and
activity-completion boundary without provider replay. Inspection may observe a
running activity with non-null `result_json`; this means a checkpoint awaiting
fenced activity completion, not a completed activity. Repository writes must
bind the checkpoint to the same agent session, model attempt, and activity, and
conflicting bytes fail closed.

Ambiguous attempts can require operator reconciliation or a new logical turn;
availability is deliberately traded for at-most-once external dispatch.
