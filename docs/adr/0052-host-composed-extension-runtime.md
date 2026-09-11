# 0052 — The host composes the extension registry the runtime dispatches

- Status: accepted
- Date: 2026-09-10

## Context

[ADR-0042](0042-consumer-boundary-for-library-consumption.md) says Centurion
provides "generic runtime, extension, and protocol-client contracts", and that
"an independent consumer fixture proves the public Centurion contracts without
consumer product code or state". The library-consumption test spec's happy path
for that fixture (scenario 2687) is specific about what must be provable:

> A fresh consumer builds using only public targets, registers its own
> abstract-interface implementation and runs a fixture through a separate
> host/client.

Milestones 2–4 built every piece that sentence names, and none of the wiring
between them.

- [ADR-0044](0044-persisted-activity-contract-references.md) built
  `centurion.extension`: an abstract `activity_handler`, an immutable
  `activity_descriptor`, and a `registry` whose `adapt` turns a registered and
  authorized descriptor into an `activity::activity_registration`.
- `centurion.lua` gained `durable_v3` (`lua-5.5-v3`), the only host surface that
  resolves a scheduled activity's effect class and pinned contract row from that
  registry instead of from caller-controlled assertion.
- `centurion::runtime` owns the `activity_registry` a worker dispatches from and
  the `evaluator_registry` a workflow is evaluated by.

But `runtime_configuration` had no way to hand the runtime a registry, and
`register_activities` registered `completion_v0`, `durable_v1` and `durable_v2`
and stopped. The consequence was not a rough edge; it was that **no consumer
could reach any of it.** A registered extension could be adapted only by code
inside this repository's own targets, and a `lua-5.5-v3` definition resolved to
no evaluator at all, so a workflow that scheduled an extension contract could
not be evaluated by the shipped runtime under any configuration. The abstract
interface was public and unreachable.

Three questions had to be answered before it could be reached, and each has an
answer that looks reasonable and is wrong.

1. **Who owns the registry?** The obvious answer is the runtime: it is what
   dispatches, so let it own what it dispatches. That is wrong, and ADR-0051
   says why. An extension's factory is bound at registration to an
   `async::executor`, and `registry::adapt` runs each attempt's owned work in a
   `task_scope` on that executor. The executor, the factory, and everything the
   factory captures must outlive every attempt — including an attempt that
   outlives a bounded shutdown, which ADR-0051 requires the runtime *not* to
   destroy. The process host owns the supervision boundary and the force
   deadline; it must therefore own the objects whose lifetime that boundary is
   about. A runtime that constructed the registry would be a runtime that
   destroys handler dependencies at its own shutdown, which is exactly the
   failure ADR-0051 exists to prevent.

2. **What happens to the stock daemon?** The obvious answer is to register
   `durable_v3` unconditionally, with an empty registry when nobody supplied
   one. That is wrong for a smaller but sharper reason: `lua-5.5-v3` would
   become a resolvable engine version on every daemon, so a definition naming it
   would evaluate — and every `workflow.activity` call in it would be refused as
   an unknown contract. Advertising a compatibility surface that cannot dispatch
   anything is worse than not advertising it, because the failure moves from
   "this host does not speak that version" to "this host speaks it and refuses
   everything", which is indistinguishable from a mis-authorized extension.

3. **What may this host claim?** `activity::worker_config::resolvable_contracts_`
   is unset in the shipped daemon, which the durable claim filter reads as
   "claim any contract" (`contract_id IS NULL OR ?2 IS NULL OR contract_id IN
   (...)`). Once a host implements *some* contracts, leaving the filter unset
   would let it claim, lease and fail an activity pinned to a contract it cannot
   resolve — precisely what ADR-0044 forbids, and what it built the filter for.

## Decision

`runtime_configuration` gains one field:

```cpp
std::shared_ptr<extension::registry> extensions_{};
```

The **host** constructs the registry, registers its descriptors and factories
against an executor it owns, and authorizes them. It hands the runtime a share
of that ownership; the runtime never mutates the registry and never outlives the
host's share of it.

When the field is set, `register_activities` does exactly four things, in this
order:

1. `extension::record_contract_ids` persists each authorized descriptor's frozen
   contract tuple and returns the qualified-name-to-row-id map. This is first
   because both remaining consumers of that map name durable *row ids*, so the
   rows must exist before either can refer to them. Recording is idempotent on
   the whole frozen tuple, so a restart re-records nothing.
2. Each qualified name is `adapt`ed and registered into the runtime's existing
   `activity_registry`. Adaptation is the only coupling: the registration
   carries the frozen contract, so ADR-0044's rule that an extension
   implementation can never take over a legacy activity's meaning holds without
   a second mechanism.
3. `lua::make_evaluator(durable_v3, lua::make_contract_resolver(registry, ids))`
   is registered as `lua-5.5-v3`.
4. The activity worker's `resolvable_contracts_` is set to exactly the recorded
   row ids.

When the field is unset, **none** of that happens, and the composition is
byte-for-byte the shipped daemon's: no adapted registration, no `lua-5.5-v3`,
and an unset claim filter. Setting the field is purely additive to the older Lua
surfaces: `lua-5.5`, `-v1` and `-v2` emit the same contract-less `pure` command
they always did, so no existing definition changes meaning.

## Alternatives considered

- **Runtime-owned registry, populated through a registration callback.**
  Rejected under (1): it puts the factory's lifetime under the runtime's
  shutdown, contradicting ADR-0051's guarantee that a non-drained handler's
  dependencies are retained.
- **A `centurion::runtime` free function that registers an extension into an
  already-initialized runtime.** Rejected because registration would then race
  recovery. The tech spec requires registration to finish before recovery may
  cause effects; a configuration field is checked during initialization, which
  makes the ordering structural rather than a documented caller obligation.
- **Register `durable_v3` unconditionally.** Rejected under (2).
- **Leave `resolvable_contracts_` unset and let dispatch refuse an unresolvable
  contract.** Rejected under (3): a refusal at dispatch has already claimed,
  leased and consumed an attempt against work this host was never able to do.

## Consequences

The public extension contract is reachable from outside this repository for the
first time, and `tests/source_consumer`'s independent-acceptance scenario proves
it from a build that has no access to this checkout at runtime.

Recovery still runs before `register_activities`, so an extension's contract rows
are recorded after the startup recovery scan. That is safe today because
recovery causes no dispatch and `extension::reconcile_recovered_activities`
decides only from durable evidence, never from the live registry; it is recorded
here because a future recovery step that consulted the registry would need the
phases reordered.

Two boundaries this decision deliberately does not move, both named in
`docs/library-consumption.md`:

- Host-installed bundle admission remains a `centurion::store` capability, so a
  host that installs a bundle links a fourth target beyond the
  runtime/extension/client trio. Where that capability should sit relative to
  the runtime boundary is task 6723.
- The owner-only Unix listener stays behind the same `transport_.enabled_` gate
  as the loopback TCP adapter, so a consumer that wants only the local socket
  still resolves a port and a bearer token.
