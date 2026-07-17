# 0026 — Durable console model selection and frozen turn routing

- Status: accepted
- Date: 2026-07-17

## Context

ADR-0011 makes conversational admission one durable, non-suspending writer
transaction, ADR-0015 prohibits replay or provider failover after an ambiguous
model dispatch, and ADR-0017 makes one qualified route generation the current
readiness authority. ADR-0025 extends that trust boundary to reviewed exact
multi-provider identities. A console model picker must preserve all four
contracts while letting an operator choose `Auto` or one exact model across
disconnect, daemon restart, catalog refresh, and registry metadata evolution.

Selection and readiness can change while a turn is being admitted or executed.
If routing re-read either value later, replay could reinterpret an accepted
turn under a different preference, registry generation, or candidate order.
Conversely, client-local selection would make presentation state authoritative,
and treating an unavailable pin as a request for any working model would erase
the operator's exact identity intent. Workflow-owned agent runs also have
definition- and profile-owned routing; an interactive console choice must not
silently override that durable workflow authority.

The catalog watch used by an open picker has a related durability boundary.
Process-memory notifications can wake readers, but cannot prove ordering or
bridge disconnect and restart. The daemon must remain the authority for query,
selection, admission, routing provenance, and catalog revision delivery.

## Decision

### Durable console-owned selection

Each durable console owns an append-only, monotonically revised model selection
history. Revision 1 is `Auto`; the latest committed revision is authoritative
for the console's next interactive conversational admission. Selection writes
are daemon-owned, authenticated, owner-authorized for the named open console,
idempotent through ADR-0005's durable request ledger, and revision-fenced so
concurrent stale updates do not append. Reconnect and restart read this durable
state; no CLI or picker cache is authoritative.

A selection is either `Auto` or a pin to one case-sensitive exact
`(provider, model)` identity. A new pin must resolve to an active, reviewed,
chat-supported identity, but it need not be currently qualified. The pin
records the reviewed entry at mutation time for audit while preserving the
exact identity as durable intent. It follows only an active reviewed
replacement for that same exact pair across registry metadata generations; it
never follows a family, alias, display label, or similar name. Retirement
without an active exact replacement blocks the pin.

An unavailable pin remains durable and visible so restored discovery or
provider readiness can reactivate the operator's choice. Until then,
conversational admission fails closed with a typed, redacted reason and creates
none of the input, run, turn, link, or routing-snapshot state. Inventory-only,
unsupported, and retired identities cannot become new pins.

### Atomic frozen routing

Extend ADR-0011's conversational admission transaction to resolve the latest
selection and one active qualified route generation before committing the
turn. In the same transaction, freeze the selection revision and mode, active
generation, qualification-set digest, routing-policy version, complete ordered
candidate set, and registry/discovery/qualification lineage beneath that turn.
No network I/O, model call, or coroutine suspension occurs within this
transaction.

For `Auto`, admission freezes the stable ordered subset compatible with the
interactive profile's adapter, tool, prompt/context, output-budget, and other
requirements; an empty set fails admission atomically. For a pin, admission
resolves the current active reviewed entry for that exact identity and requires
one compatible qualified route; its frozen candidate set contains exactly that
one route.

Workflow input, model-attempt creation, retry, repair, and fallback consume
only this immutable snapshot. They do not re-read current console selection or
catalog readiness. A later selection update, manifest reconciliation, or
refresh affects later turns only. Every attempt proves exact identity and
provenance against one frozen candidate, preserving deterministic replay and
restart attribution.

### Bounded retry and fallback

`Auto` may move across its frozen ordered candidates only after outcomes known
to precede any ambiguous effect: `quota_exhausted`, `rate_limited_long`,
`provider_unavailable`, or `transport_unreachable`. Bounded same-route retries,
repairs, and cross-candidate attempts share one global maximum of three model
attempts for the initial release.

Authentication or permission failure, safety refusal, malformed or invalid
response, reported-identity mismatch, tool or protocol violation, and any
ambiguous dispatch do not trigger cross-identity fallback. ADR-0015 remains
authoritative after ambiguous dispatch. A pinned turn may use only bounded
same-route behavior; terminal failure never creates an attempt for another
identity. Pins therefore prohibit provider shopping rather than expressing a
mere first preference.

### Authority and publication boundaries

Console selection applies only to interactive console turns. Workflow-owned
`agent.run` routing continues to come from immutable workflow input,
definitions, and profiles, with no console-selection reference. Any future
workflow selection override requires a separate accepted architecture
contract.

Catalog changes are represented by a durable monotonic revision stream for
every committed refresh outcome and every manifest reconciliation that changes
the projected catalog. Post-commit notifications are wake-up hints only;
watchers replay from durable revisions and cross to live delivery without a
gap. This lets an open picker refresh safely without making its connected or
in-memory state authoritative.

Model list, explanation, current selection, selection mutation, and catalog
watch are additive `centurion.v1.ConsoleService` operations alongside the
existing refresh operation. Existing field and enum meanings remain unchanged,
and unknown values fail closed. These operations share daemon authorization,
request-ledger, bounded/redacted projection, and replay rules; the CLI and TUI
are presentation adapters over the same application authority.

This ADR must be accepted before dependent selection or routing schema, wire,
or runtime implementation merges. This decision records the architecture only;
it does not implement those dependent changes.

## Alternatives considered

- **Keep selection in the CLI or picker.** Rejected because reconnect,
  concurrent clients, and daemon restart would disagree, and presentation state
  would bypass daemon authorization and replay authority.
- **Use one project-, user-, or global-default selection.** Rejected because it
  could silently reroute unrelated consoles; the console is the smallest
  existing durable owner of interactive turns.
- **Reject unavailable trusted pins or clear them during refresh.** Rejected
  because temporary readiness loss should not erase deliberate exact-identity
  intent; admission can fail closed until that identity returns.
- **Treat a pin as the first candidate and fall back to another identity.**
  Rejected because that changes explicit identity intent into a soft
  preference and can provider-shop after a failure.
- **Resolve candidates when each attempt starts.** Rejected because refresh,
  selection, or metadata changes could reinterpret an admitted turn and make
  replay or restart choose different provenance.
- **Allow `Auto` fallback for every terminal failure.** Rejected because
  ambiguous effects cannot be replayed safely, while authentication, refusal,
  identity, and protocol failures are not evidence that trying another
  provider is correct or authorized.
- **Apply console selection to workflow-owned agent runs.** Rejected because it
  would override frozen definition/profile routing through mutable interactive
  state.
- **Publish only in-memory catalog notifications.** Rejected because they
  cannot provide a resumable cursor or a gap-free replay-to-live handoff.
- **Create a breaking service version or a client-specific picker service.**
  Rejected because the existing `ConsoleService` already owns console
  authorization and model refresh, and additive v1 operations keep REPL and TUI
  semantics aligned.

## Consequences

An operator's model choice survives reconnect, restart, temporary
unavailability, and reviewed metadata generations without silently changing
identity. Each admitted turn remains attributable to one immutable preference,
readiness generation, candidate order, and policy even while later state
changes. `Auto` retains bounded availability fallback, while explicit pins and
ambiguous or policy-significant failures trade availability for fail-closed
intent and effect safety.

The dependent work must add reversible persistence, additive Protobuf
operations, daemon application services, immutable admission lineage, bounded
watch replay, and adversarial concurrency/recovery tests. Those changes carry
additional storage and audit cost, and an unavailable pin can intentionally
block chat until the exact route returns or the owner changes selection. None
of that dependent implementation is part of this ADR task.
