# 0017 — SQLite model registry and discovery readiness

- Status: accepted
- Date: 2026-07-15

## Context

The installed interactive-chat path currently needs a proxy catalog entry to
carry non-standard capability metadata before it can qualify a route. Ordinary
CLIProxyAPI discovery supplies model identity and availability, not the trusted
adapter and feature contract Centurion needs to execute a model safely. Treating
an arbitrary discovered model as executable would let untrusted inventory
select code paths, and treating a previous successful catalog as current after
a failed refresh would admit work against stale readiness.

The version-1 interactive profile must prefer exact route
`openai/gpt-5.4-mini`, remain deterministic when that route is absent, authorize
zero tools even when the selected model supports tool calls, and preserve enough
route evidence that restart never reinterprets an admitted turn under newer
metadata. Startup and an authorized live refresh also need one concurrency and
failure contract.

## Decision

SQLite is the live authority for model capability trust, discovery attempts,
and qualified route generations. Centurion idempotently reconciles compiled,
versioned `model_registry_entries` at daemon startup. Registry entries contain
exact provider/model identity, a compiled-allowlist endpoint-adapter name,
bounded feature metadata, stable priority, and seed provenance; they contain no
endpoint URL, credential, executable code, or operator-supplied adapter. The
initial registry contains exact provider `openai`, model `gpt-5.4-mini`, adapter
`openai-chat-completions-v1`, with streaming chat enabled.

CLIProxyAPI discovery is inventory evidence only. Every startup or manual
attempt creates a `model_discovery_snapshots` record with bounded, redacted
status. A successful catalog stores its exact bounded provider/model identities
in `model_discovery_entries`. Unknown identities are retained as explicitly
unqualified inspection evidence and never acquire capabilities from discovery.

Qualification intersects one successful discovery snapshot with one valid
registry generation by exact provider/model identity. It rejects unknown
adapters, invalid or conflicting seeds, duplicate or oversized discovery state,
and every inexact identity match. A successful refresh atomically persists the
snapshot, discovery entries, `model_route_generations`, deterministic
`model_qualified_routes`, and the single active-generation pointer. Admission
reads one active generation in one transaction and cannot combine generations.

The `interactive.chat.default` profile requires an allowlisted
OpenAI-compatible streaming-chat adapter. It selects exact
`openai/gpt-5.4-mini` first when qualified, then stable registry priority, then
provider and model as ascending tie-breakers. Capability and per-turn authority
are separate: a tool-capable registry entry may qualify, while the admitted
turn still freezes an empty authorized-tool set and zero tool-call budget,
sends `tools: []`, and rejects any returned tool call.

Each admitted route freezes provider, model, endpoint adapter, registry entry
version and generation, discovery snapshot ID, and a canonical qualification
hash in workflow/model-attempt lineage. A changed registry or later discovery
therefore affects only later admission.

One typed daemon application service owns both startup refresh and the
authorized `/models refresh` mutation. Refresh operations serialize at that
application boundary; discovery performs no SQLite transaction across network
I/O, and the writer commits only a complete success or stable failure outcome.
Manual calls use the authenticated principal and durable request ID, so an
identical retry reconstructs the same bounded result and a different semantic
request conflicts. The stable result reports snapshot ID, discovered/
qualified/unqualified counts, completion time, and status without credentials,
raw catalog content, or raw provider errors.

A successful refresh admits new chat only from its complete active generation.
An empty successful catalog or one with no qualified match reports a specific
unavailable state. A transport failure, invalid seed/catalog state, or failed
refresh records a redacted failed attempt and atomically clears admission
eligibility; it does not partially activate a generation or delete the previous
successful snapshot. That prior snapshot remains available for audit, not stale
admission. Already admitted work may continue solely from its frozen route
evidence.
Console inspection and supported non-chat commands remain available. Readiness
distinguishes transport failure, no match, invalid seed state, unsupported
adapter, stale/failed refresh, and executable qualified routes.

## Alternatives considered

- Trust a CLIProxyAPI `capabilities` extension. Rejected because discovery is
  provider inventory, the extension is not part of the ordinary catalog shape,
  and proxy data must not select Centurion adapter behavior.
- Treat every discovered OpenAI-named model as chat-capable. Rejected because
  naming is not capability evidence and would fail open for unknown models.
- Keep registry trust only in configuration or process memory. Rejected because
  refresh, audit, deterministic restart, and frozen provenance require one
  transactional durable authority.
- Continue admitting from the last successful generation after refresh fails.
  Rejected because last-known inventory is not current readiness. The snapshot
  remains auditable, but new admission fails closed.
- Couple tool support to tool authorization. Rejected because a capable model
  can safely serve a zero-tool turn when request and response enforcement freeze
  no tool authority.

## Consequences

Ordinary capability-free CLIProxyAPI discovery can qualify a reviewed model
without extending the proxy contract, and unknown models remain visible without
becoming executable. Route ordering and restart behavior are deterministic,
and operators can refresh availability without restarting the daemon.

The model-registry migration, seed/repository implementation, qualification
code, refresh service, health projection, `/models refresh` protocol/catalog
surface, and installed-chat proof remain separate implementation work. They
must preserve the atomicity, authorization, redaction, provenance, and
stale-readiness contracts above. A failed refresh intentionally sacrifices new
chat availability until a later successful refresh rather than silently using
stale inventory.
