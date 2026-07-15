# 0012 — Backward-compatible `centurion.v1.ConsoleService`

- Status: accepted
- Date: 2026-07-14

## Context

The daemon-owned console needs one contract shared by the line REPL, TUI,
embedded callers, and later socket transports. Existing clients already use
the additive `centurion.v1` Protobuf package and its common pagination, error,
idempotency, and durable watch conventions. Adding terminal-oriented messages
or allowing each transport to define console behavior would split authority
between clients and the daemon.

[ADR-0010](0010-command-owned-application-layers.md) makes the daemon engine the
application facade and makes terminal applications protocol-only clients.
[ADR-0011](0011-durable-console-transaction-boundaries.md) fixes the committed
state, idempotency, cursor, and response boundaries that the service must
expose. This decision fixes the public service shape and its evolution rules
without choosing field numbers or implementing the messages.

## Decision

### Additive service surface

Add a new `ConsoleService` to the existing `centurion.v1` package with these
initial unary and server-streaming operations:

```protobuf
service ConsoleService {
  rpc CreateConsoleSession(CreateConsoleSessionRequest)
      returns (CreateConsoleSessionResponse);
  rpc GetConsoleSession(GetConsoleSessionRequest)
      returns (GetConsoleSessionResponse);
  rpc ListConsoleSessions(ListConsoleSessionsRequest)
      returns (ListConsoleSessionsResponse);
  rpc CloseConsoleSession(CloseConsoleSessionRequest)
      returns (CloseConsoleSessionResponse);
  rpc SubmitConsoleInput(SubmitConsoleInputRequest)
      returns (SubmitConsoleInputResponse);
  rpc WatchConsole(WatchConsoleRequest)
      returns (stream WatchConsoleResponse);
}
```

The console wire task will assign field numbers and define the smallest message
and enum set that represents durable console sessions, entries, turn and linked
run references, pagination, and structured outcomes. It must reuse compatible
`centurion.v1` common types where their semantics match. REPL layout, TUI
widgets, terminal styling, key bindings, local `:` actions, and model token
deltas are not wire concepts.

Create, close, and submit are mutations and carry client-generated UUIDv7
`request_id` values governed by ADR-0005. Get, list, and watch are read-only.
Submit carries opaque bounded UTF-8 input; it does not carry an authoritative
client classification. The daemon decides blank, explicit command, or
conversational semantics and returns only committed domain results. Detailed
progress for a linked workflow remains on `RunService.WatchRun` rather than
being duplicated as console events.

The daemon advertises console capability and command-catalog versions through
the established capability/version-negotiation convention. Unsupported
capabilities fail explicitly. An older client that knows nothing about
`ConsoleService` continues to use the existing services unchanged.

### Domain and Protobuf boundary

Generated Protobuf types are edge types. Each transport adapter authenticates
the caller, validates bounded wire input, maps it to daemon-engine domain
values, invokes the same engine operation, and maps the domain result or typed
error back to Protobuf. The daemon engine, console repository, workflow
supervisor, and recovery code do not accept or return generated message types.

The embedded adapter may avoid serialization but uses the same generated
contract, principal context, validation, authorization, idempotency, limits,
and application operation as socket adapters. No adapter opens its own console
transaction or implements its own replay, classification, or authorization
policy. Normalized SQLite state is not an opaque serialized Protobuf envelope.

### Authorization and observable errors

Every delivery is authenticated and authorized at invocation time, including
an idempotent retry and every watch attachment. The authenticated owner may
mutate a console. Reading or watching requires an explicit applicable read
policy; guessing an identifier or having received it previously is not
authority. List returns only sessions visible to the principal. Implementations
must avoid using not-found versus permission errors as an unauthorized
cross-principal existence oracle.

Methods use the package's canonical structured error and transport-status
mapping. Invalid identifiers, invalid or unavailable cursors, closed sessions,
active-turn conflicts, idempotency conflicts, unsupported capability, bounded
resource exhaustion, cancellation, and unavailable service state remain
machine-distinguishable and redacted. Request, response, page, entry, input,
and per-watcher buffer limits are enforced before unbounded allocation or
persistence. Secrets are neither response content nor error metadata.

### Durable cursor and watch semantics

`WatchConsole` selects one authorized console and carries an
`after_sequence` session-local durable cursor. Zero means no committed entry has
been observed. A response carries one committed console entry and enough
session identity and sequence information for a client to reject cross-session
or out-of-order data.

The server emits entries with sequence strictly greater than `after_sequence`
in increasing order, then follows new commits without a replay/live gap. Within
one stream, a committed entry is emitted at most once. No response is emitted
before its entry transaction commits. Keepalives, connection state, transient
model output, and linked-run progress do not advance the console cursor.

The cursor acknowledges what the client supplied, not server-side subscription
state. Reconnect repeats the request with the last entry sequence the client
has durably reduced; clients de-duplicate by console identity and sequence.
Cancellation only ends the attachment. A bounded slow consumer receives a
classified resumable termination and can continue after its last reduced
sequence; it cannot block console commits or workflow execution.

A cursor from another console, beyond the console's committed sequence, or no
longer satisfiable under a future explicit retention policy fails explicitly;
the server never silently resets it to the beginning or skips to live delivery.
Any future named server-side subscription or acknowledged-cursor feature is a
separate additive contract and does not change entry sequence semantics.

### Compatibility and evolution

The additions obey the repository's `centurion.v1` rules:

- new enums begin with an `UNSPECIFIED = 0` value;
- existing field meanings, presence, RPC streaming shape, and enum meanings do
  not change within `centurion.v1`;
- removed fields and enum values reserve both their number and name, and no
  number is reused;
- compatible behavior is added with new optional fields, new enum values whose
  unknown handling is safe, or new RPC methods; and
- a change that makes an existing client interpret a request, response,
  ordering rule, authorization result, or durability guarantee differently
  uses a new versioned package and a new ADR.

Clients must tolerate unknown fields and unknown enum values without treating
them as authorization or success. Proxies preserve unknown fields when acting
as opaque message relays. Servers do not require clients to send newly added
optional fields unless capability negotiation selects a new behavior. Buf
format, lint, descriptor build, and a breaking-change comparison against the
accepted baseline are required gates for the implementing wire change.

## Alternatives considered

- **Extend `RunService` with console RPCs.** Rejected because a console spans
  multiple runs and has its own lifecycle, transcript, authorization target,
  and cursor.
- **Expose one bidirectional terminal stream.** Rejected because it couples
  submission idempotency and durable replay to a connection and makes unary
  retries, pagination, and independent viewers harder to reason about.
- **Send parsed command or chat classifications from the client.** Rejected
  because clients would become competing semantic authorities and could bypass
  daemon command validation.
- **Return terminal-rendered text.** Rejected because REPL and TUI are separate
  presentations over structured committed state, and untrusted terminal
  control data must not become a service contract.
- **Expose repository or workflow types directly from the daemon engine as
  generated Protobuf.** Rejected because it leaks versioned adapter concerns
  into durable domain and recovery code.
- **Create `centurion.v2` immediately.** Rejected because adding a service and
  new messages is backward-compatible and changes no existing v1 semantics.

## Consequences

Existing v1 clients and services remain wire-compatible while console-aware
clients gain one durable application surface. REPL and TUI must reduce the same
structured session and entry messages and use the same request and cursor
semantics; their presentation may differ without changing daemon behavior.

The wire implementation must add the service and messages, adapter mappings,
capability advertisement, authorization checks, limits, and watch tests. Tests
must cover old-client compatibility, mutation replay, adapter parity,
cross-principal denial, pagination, invalid cursors, commit-during-watch
handoff, slow-consumer resumption, cancellation, unknown fields/enums, and
redacted errors. Exact `.proto` layout and field numbering remain the console
wire task's responsibility.
