# 0042 — Consumer boundary for library consumption

- Status: accepted
- Date: 2026-09-06
- Supersedes: [0041 — Embeddable runtime and registered extensions](0041-embeddable-runtime-and-registered-extensions.md)

## Context

ADR-0041 correctly establishes reusable Centurion runtime, extension, and
client boundaries, but its client-lifecycle wording assigned startup and
connection behavior to one consumer. Accepted consumer decision 1012 keeps
consumer workflow conversion, product host wiring, planning state, and provider
policy outside this Centurion delivery.

## Decision

Centurion provides generic runtime, extension, and protocol-client contracts.
Consumers choose and implement their own workflow conversion, host/bootstrap
wiring, planning or coordination state, and provider policy in their own work.
No consumer-specific startup, connection, claim, terminal-reconciliation, or
Lua-path behavior is specified or required here.

The runtime remains the owner of its lifecycle and durable execution
boundaries. A client uses the service protocol and does not obtain execution
state access. An independent consumer fixture proves the public Centurion
contracts without consumer product code or state.

## Alternatives considered

- Specify one consumer's startup and coordination policy: rejected because it
  would make a Centurion contract depend on product work outside this delivery.
- Leave ADR-0041's consumer-specific assertion as current guidance: rejected
  because accepted ADRs are immutable and the assertion conflicts with the
  accepted consumer boundary.

## Consequences

Library-consumption documentation describes only the generic Centurion boundary
and independent-consumer acceptance. Consumer integration work requires its own
design and delivery decision before it can add product-specific behavior.
