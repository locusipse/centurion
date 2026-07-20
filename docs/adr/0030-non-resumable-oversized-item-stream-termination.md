# 0030 — Non-resumable oversized-item stream termination and canonical status mapping

- Status: proposed
- Date: 2026-07-20

## Context

ADR-0028 "Bounded replay-to-live streams" guarantees that when a slow consumer
exceeds either queue ceiling the server terminates with canonical
`resource_exhausted` and a typed last-safe durable cursor, and that the client
can reconnect from that cursor and make forward progress. This guarantee is
load-bearing: it is the basis on which clients choose to retry a stream on
`resource_exhausted`.

ADR-0028 was written before a second overflow case was recognized: an item that
exceeds the per-item serialized-byte ceiling on its own, regardless of queue
state. Reconnecting from the last-safe durable cursor re-reads the same item
and produces the same overflow identically, because the item's size is a
structural property of the item, not a function of queue occupancy. This creates
an unbounded reconnect loop with zero forward progress under the
`resource_exhausted` mapping.

The `centurion.daemon.bounded_stream` module (introduced in task 5282) added
`stream_error_code::item_too_large` and `stream_overflow_kind::item_too_large`
to represent this distinct, non-resumable terminal condition. The module's
`make_stream_overflow_error` helper already refuses to report an oversized item
as `resource_exhausted`. What ADR-0028 does not settle is the canonical gRPC
status this condition maps to and whether that mapping is an ADR-level contract
fact.

The `tcp_listener.cpp::stream_overflow_error` helper, written before task 5282,
still maps all stream overflow — including the oversized-item case — to
`resource_exhausted`, with a comment citing ADR-0028. This implementation does
not yet honor the `item_too_large` distinction; alignment is an explicit
implementation obligation created by this ADR.

## Decision

This decision extends ADR-0028. The "Bounded replay-to-live streams" section of
ADR-0028 applies without change to the `resource_exhausted` case (slow consumer
exceeds either queue ceiling with items that could fit in an empty queue); this
ADR adds a narrow, non-resumable carve-out for the oversized-item case that
ADR-0028 did not contemplate.

### Non-resumable oversized-item termination is a contract fact

A stream that terminates because a single item exceeds the per-item
serialized-byte ceiling is structurally non-resumable. The last-safe durable
cursor is still carried in the typed `stream_overflow` response payload as
inspection evidence, but clients MUST NOT use it as a resume point from which
forward progress is expected: they will re-read the same item and terminate
identically.

The `resource_exhausted` reconnect guarantee in ADR-0028 applies exclusively to
cases where the client's reconnection from the last-safe cursor places an empty
queue before the next item, making it possible for that item to fit within the
ceiling. It does not apply when the item's serialized size exceeds the ceiling
on its own.

This distinction is a client-visible wire contract fact. A client that receives
`resource_exhausted` on a stream MUST be able to infer that reconnecting will
make forward progress. A separate status code is required so clients can
distinguish the two conditions and avoid an unbounded reconnect loop.

### Canonical status mapping: `internal`

`item_too_large` maps to the canonical gRPC status `internal` (code 13).

- `resource_exhausted` (code 8) is rejected: it signals the client that
  draining and reconnecting resolves the condition, which is false for an
  oversized item.
- `out_of_range` (code 11) is rejected: in this codebase `out_of_range` reads
  as a cursor or pagination fault and invites the client to adjust its resume
  position; adjusting the position does not resolve a structural size mismatch
  and may also loop.
- `internal` accurately represents a structural violation of the service plane's
  configured serialization bounds. The item is a valid durable domain record
  that cannot be serialized within the configured ceiling; this is a deployment
  or item-authoring concern, not a transient resource constraint and not a
  client-state precondition.

The typed `StreamCursorDetail` metadata is still included in the `internal`
response so operators can identify the stream and the last safely delivered
cursor in audit logs and diagnostics. It carries no reconnect semantics.

### Implementation delivery obligation

`tcp_listener.cpp::stream_overflow_error`, and any other adapter function that
maps a `stream_error` to a canonical status, must be updated to detect
`stream_error_code::item_too_large` and return `internal` rather than
`resource_exhausted`. The existing `resource_exhausted` path and
`StreamCursorDetail` packing remain correct for the queue-ceiling overflow
cases. This implementation update is a separate task; this ADR supplies the
contract.

## Alternatives considered

- **Map `item_too_large` to `resource_exhausted`, same as queue overflow.**
  Rejected because a client honoring the ADR-0028 reconnect guarantee would
  enter an unbounded reconnect loop with zero forward progress. The contract
  distinction between "draining resolves this" and "no client action resolves
  this" must be visible on the wire.

- **Map `item_too_large` to `out_of_range`.**  Rejected because `out_of_range`
  reads as a cursor or pagination fault in this codebase. Clients that see
  `out_of_range` on a stream may adjust their resume cursor and retry, which
  does not resolve the structural size mismatch.

- **Treat as an implementation detail below the ADR line; document only in
  `bounded_stream.cppm` Doxygen.**  Rejected because the condition modifies the
  client-observable reconnect contract established in ADR-0028, which is a wire
  contract fact. Leaving it unspecified at the ADR layer would allow transport
  adapters to map it independently, producing inconsistent client behavior across
  adapters and breaking the "one application authority, one semantic contract"
  invariant ADR-0028 establishes.

- **Map to `unavailable` (code 14).**  Rejected because `unavailable` signals a
  transient condition the client should retry after backoff; the oversized-item
  condition is permanent until the service plane ceiling or the item definition
  changes.

- **Map to `failed_precondition` (code 9).**  Rejected because
  `failed_precondition` signals that the client is not in a valid state for the
  request; the condition here is a mismatch between item size and service
  configuration, not client state.

## Consequences

- Clients observing a stream termination with `internal` and a
  `StreamCursorDetail` payload must treat the cursor as inspection evidence
  only, not as a resume point.
- Clients observing `resource_exhausted` with a `StreamCursorDetail` payload
  retain the ADR-0028 guarantee that reconnecting from that cursor will make
  forward progress.
- Transport adapters must use the `stream_error_code` discriminator — not a
  message string or the presence of overflow evidence alone — to select the
  correct canonical status.
- A durable domain item whose serialized size exceeds the service plane ceiling
  is a deployment misconfiguration or an item-authoring defect. No committed
  event is discarded or duplicated; the operator receives the last safely
  delivered cursor and the stream name via `StreamCursorDetail`.
- The `tcp_listener.cpp::stream_overflow_error` function and its ADR-0028
  comment reference are now partially stale; their alignment is the explicit
  implementation obligation created by this decision.
