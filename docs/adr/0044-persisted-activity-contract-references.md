# 0044 — Persisted activity contract references

- Status: accepted
- Date: 2026-09-07

## Context

[ADR-0041](0041-embeddable-runtime-and-registered-extensions.md), as carried
forward by [ADR-0042](0042-consumer-boundary-for-library-consumption.md), fixes
the semantics of registered extensions: persisted work resolves its recorded
contract exactly, installing a new implementation never silently changes an old
run's meaning, and a missing implementation prevents affected dispatch while
producing inspectable diagnostics. `centurion.extension` now exports the frozen
`activity_descriptor` those semantics describe.

Nothing durable records it. An `activities` row carries only `activity_type`
and `effect_class`, and dispatch resolves an implementation by that type string
alone. Two builds of the same host can therefore register different schema
digests, capability requirements, or concurrency ceilings under one name and
serve an old run with either, which is exactly the substitution ADR-0041
forbids. The library-consumption plan records this as open work: "persist exact
contract identity with commands; establish a migration and legacy mapping if
existing activity rows cannot represent that identity," and leaves the
descriptor-version representation and the treatment of missing extensions
during recovery as open design choices.

Every activity row written before this decision was scheduled by the Lua host,
which asserts `pure` and names a builtin type. Those rows have no contract to
record and must keep meaning exactly what they meant, including after the
separate Lua effect-admission work changes what the binding emits next.

## Decision

Persist the frozen contract as a separate immutable row and reference it from
the activity.

`activity_contracts` holds one row per distinct contract tuple: namespace, name,
version, the `namespace.name@version` qualified name, input and result schema
digests, result nullability, effect class, the canonical sorted JSON array of
required capabilities, and the concurrency ceiling. The whole tuple is the
identity — a `UNIQUE` constraint over every frozen field — so recording is
idempotent on an unchanged descriptor and a descriptor that changed any field
becomes a second row rather than redefining the first. Digests, capabilities,
and the ceiling are columns and canonical text, not opaque blobs, so a
diagnostic can name the field that differs. An update trigger makes a recorded
row immutable; nothing rewrites an admitted contract in place.

`activities.contract_id` is a nullable reference to that table. Null is not
"unknown": it is the legacy builtin contract, which is precisely what every row
written before this migration means. A pinned row must agree with its contract —
insert triggers require `activity_type` to equal the contract's qualified name
and the row's `effect_class` to equal the contract's — and the reference is
immutable once written.

Resolution is an admission filter, not a failure outcome. A worker declares the
contract rows it can resolve exactly; the claim query skips any pinned activity
outside that set, so an activity whose implementation is absent is never
claimed, never leased, never dispatched, and never failed. It waits for a host
that has the implementation, while unrelated compatible work in other runs
proceeds. `activity_repository::unavailable_contracts` reports the blocked
contracts and their activity and run counts as a pure read, and
`extension::missing_contracts` classifies each as unregistered, incompatible, or
unauthorized. Diagnosis produces no effect.

Dispatch re-checks the recorded contract after the claim as well, because the
filter is advisory input rather than proof. A registration carrying a frozen
contract may only execute an activity pinned to exactly that contract; a
registration carrying none may only execute an activity that pinned none. A
mismatch — an absent contract row, a differing tuple, or a legacy row facing a
contract-bearing implementation — refuses before `record_dispatch` and before
the handler exists, and is classified `unavailable_contract`.

The downgrade is reversible but refuses to lie. Migration 0024's down file
aborts while any contract row or pinned activity exists, because an activity
that resolved an extension contract cannot be re-expressed as a legacy builtin
row. A database whose history is entirely legacy — the only shape that predates
this migration — downgrades, reapplies, and keeps every identity, reference, and
effect it had.

## Alternatives considered

- **Widen `activities` with contract columns.** Rejected: it repeats one frozen
  tuple on every row, offers no place to state that the tuple is immutable, and
  makes "which contracts block work" a scan rather than a join.
- **Key contracts by qualified name alone.** Rejected: a redefined descriptor
  would overwrite the contract an older activity already resolved, which is the
  substitution ADR-0041 forbids.
- **Content-address contracts by a digest of the tuple.** Rejected: it adds a
  crypto dependency to the store for an identity that only needs to be stable
  within one database, where a UUIDv7 primary key plus the tuple `UNIQUE`
  constraint already gives idempotent recording.
- **Fail an activity whose contract is unavailable.** Rejected: ADR-0041 says a
  missing implementation prevents dispatch, not that it destroys an old run.
  Failing would make installing the implementation later unable to resume the
  work.
- **Claim and then defer with a backoff.** Rejected: it burns attempts against
  the run's retry budget and creates attempt rows for work that was never
  dispatched, so the durable history would misreport what was tried.
- **Backfill legacy rows with a synthesized contract.** Rejected: it would
  invent an identity those rows were never admitted under and would make the
  downgrade lossy.
- **Make the down migration drop references silently.** Rejected: a reversible
  pair that discards recorded meaning is not reversible.

## Consequences

An extension host records its authorized contracts at startup, receives the
durable row identifiers, and passes them to both its worker's admission filter
and its diagnostic report; recording is idempotent, so a restart with unchanged
descriptors recovers the same rows. Scheduling an activity under a contract now
requires that contract to exist, and the `activity_command` carries the pinned
reference so a future Lua effect-admission path can emit one; the Lua binding
emits none today and its activities stay legacy.

Adding a contract to an already-shipped implementation is a new contract row and
therefore a new admission, never an edit. Downgrading past migration 0024 is
only available to a database that never recorded a contract, which is stated in
the migration and enforced by it.

Native extensions remain trusted host code. A pinned contract constrains which
implementation may serve a persisted activity; it does not sandbox one.
