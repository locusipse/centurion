# 0032 — Canonical RPC semantics, artifact streams, and authenticated gRPC transports

- Status: accepted
- Date: 2026-07-18
- Supersedes: [ADR-0027](0027-grpc-daemon-transport.md) (proposed). ADR-0027
  proposed gRPC as the daemon transport in isolation; this ADR subsumes that
  proposal by fixing the transport together with the canonical error, deadline,
  cancellation, stream, and artifact semantics it must carry, so the transport
  choice is no longer a separate open decision.

## Context

Centurion already has one daemon-owned application boundary, an additive
`centurion.v1` Protobuf contract, durable request replay, durable run and
console cursors, and a libuv/`centurion.async` runtime. The embedded and
authenticated-loopback adapters exercise parts of that boundary. They do not
yet fix complete cross-transport semantics for errors, partial updates,
deadlines, cancellation, streams, artifact transfer, or authenticated local and
remote gRPC.

Letting each new adapter fill those gaps independently would create competing
application authorities. A transport could leak resource existence, apply a
different idempotency or cancellation rule, retain an unbounded live queue, or
make connection state authoritative for replay. A partial artifact could become
visible, and a reconnect could either repeat accepted bytes or skip committed
bytes. A remote listener without an exact identity and configuration contract
would also expand the authorization boundary before its secure defaults were
fixed.

gRPC introduces its own completion machinery and a substantial C++ dependency.
It must fit the concurrency topology accepted by ADR-0002 and the repository's
archive-only vendoring convention; it cannot become a second scheduler or
silently replace the project's Protobuf version. These architecture, security,
wire, recovery, and dependency decisions must be accepted before dependent
implementation merges.

## Decision

This decision extends, and does not supersede or modify, ADR-0002, ADR-0005,
ADR-0010 through ADR-0015, ADR-0018 through ADR-0021, and ADR-0031.

### One application authority and one semantic contract

The daemon application services remain the sole owner of workflow transitions,
tool dispatch, authorization, request-ledger decisions, and persistence.
Embedded, authenticated-loopback compatibility, in-process gRPC, Unix-socket
gRPC, and TLS/TCP gRPC adapters authenticate and normalize a call context,
enforce transport bounds, invoke the same application operations, and map the
same normalized result. No CLI, TUI, transport, or artifact adapter owns a
parallel state transition or persistence projection.

Every public operation fixes and tests the following as part of its canonical
contract:

- its capability key, authenticated principal shape, and authorization target;
- request and response byte ceilings, canonical UUID and UTF-8 validation,
  enum handling, and safe unknown-field behavior;
- idempotency key, canonical semantic request identity, exact replay result,
  and any achieved-state rule for a new equivalent request;
- stable pagination order and token binding, or a durable streaming cursor;
- default and maximum deadlines and the cancellation boundary on each side of
  durable commit;
- field-mask support, or explicit rejection when partial mutation does not
  apply; and
- a stable mapping from domain outcomes to canonical `centurion.v1` errors and
  gRPC status.

`centurion.v1` additively gains canonical unauthenticated, permission-denied,
aborted, and deadline-exceeded outcomes. Error metadata is bounded and
allowlisted; typed details carry only safe normalized facts. When policy
requires a non-leaking projection, a missing, foreign, or unauthorized
resource has the same not-found result through every adapter.

Only explicitly partial mutations accept a field mask. Paths are canonical,
allowlisted, non-overlapping, and reject immutable or unknown fields and an
empty effective update. All selected fields and the durable ADR-0005 request
outcome commit atomically. Cancellation before the commit boundary leaves no
mutation; cancellation after it returns or replays the committed outcome.
Deadlines and cancellation never license an automatic repeat under a new
request identity.

### Bounded replay-to-live streams

Run, console, model, and artifact server streams use one daemon-private bounded
adapter. It subscribes to post-commit hints before reading durable history,
captures and drains through a durable high-water mark, and then follows later
hints. This subscribe-before-replay sequence prevents a replay/live gap.
Durable domain sequence or artifact offset, not delivery or connection state,
defines ordering and resumption.

Each subscriber has both item and byte ceilings. Keepalives carry the last
durable cursor, carry no domain mutation, and do not advance the cursor.
Deadline expiry and client cancellation stop production promptly. When a slow
consumer exceeds either queue ceiling, the server terminates with canonical
`resource_exhausted` and a typed last-safe durable cursor. The client can
reconnect from that cursor without requiring a server-side subscription row.
No committed domain event is discarded or duplicated within a replay, and
disposable queue state grants no durable authority.

### Artifact authority and transfer

`ArtifactService` is an additive `centurion.v1` service. `GetArtifact` and
`ListArtifacts` return bounded metadata; `DownloadArtifact` server-streams from
an authorized aligned offset; `BeginArtifactUpload` admits durable staging;
`UploadArtifact` client-streams generation-fenced ordered chunks;
`GetArtifactUpload` reports the last committed offset; and
`CommitArtifactUpload` and `AbortArtifactUpload` provide verified publication
and idempotent cleanup. Download chunks bind artifact ID and exact offset, and
terminal evidence binds the verified digest and total size. Fixed chunk and
total-size contracts bound both directions. Metadata and errors never expose a
canonical host path, temp-object path, credential reference, or artifact
content.

Every artifact operation carries a canonical `console_session_id`. The daemon
must prove that the authenticated principal owns that console and that the
artifact or upload's run is linked through `console_run_links`. Missing,
foreign, unlinked, and unauthorized identifiers use the same non-leaking
not-found projection. An optional workspace reference is authority only when it
is already authoritative for the linked run or is the console's exact active
selection. Ambient mounts, client filesystem paths, an artifact ID, or an
upload ID are never bearer authority.

Upload admission authenticates and authorizes the complete immutable
declaration, then creates one durable staging record and one confined,
daemon-owned opaque temp object. Each chunk supplies the upload ID, current
generation, exact committed offset, and bounded bytes. The daemon flushes the
bytes before conditionally advancing the durable offset. Out-of-order,
overlapping, oversized, or stale-generation chunks fail without moving it.
Reconnect reads the committed offset and resumes exactly there.

Commit reauthorizes the lineage and rechecks generation, size, and digest. A
durable `committing` state generation-fences publication. The filesystem atomic
rename occurs outside a SQLite transaction; immutable artifact metadata and the
terminal request-ledger outcome then publish together in one non-suspending
writer transaction. Startup reconciliation closes the rename/transaction crash
window: it compares durable offset with temp size, truncates uncommitted trailing
bytes, fails closed on missing, short, symlinked, or replaced staging objects,
and completes a generation-matching rename that already occurred. It never
guesses past missing evidence.

Abort and expiry first win a conditional generation fence and then remove only
that upload's owned temp object. Staging has a separate bounded TTL and cannot
be placed on audit hold. Once published, an immutable artifact is governed by
the committed retention and audit-hold policy; staging reconciliation or
cleanup cannot delete it.

### Transport parity, identity, and secure configuration

Embedded, authenticated-loopback compatibility, in-process gRPC, Unix-socket
gRPC, and TLS/TCP gRPC expose the same application semantics, authorization
context, limits, canonical errors, and redacted RPC audit record. Embedded
production callers supply an explicit trusted context. The loopback protocol
remains a compatibility adapter until a later removal decision; it is not a
second application contract.

The local gRPC listener uses an instance-specific Unix-domain socket beneath
the persistent runtime directory. Its parent directory and socket are owner
only, and its configured local-principal mapping is explicit. Unsafe ownership,
permissions, replacement, or path shape fails before readiness. Filesystem
access to the socket is not accepted as cross-user identity or broader
authorization.

Remote TLS/TCP is disabled by default. Enabling it requires an explicit bind,
TLS 1.3 mutual authentication, configured trust roots, server certificate and
key references, and an exact mapping from the SHA-256 fingerprint of each
presented leaf certificate's DER encoding to one principal and its scopes.
Subject names, issuer text, CA membership alone, and partial or normalized
fingerprint matching do not select a principal. An absent, malformed,
untrusted, expired, or unmapped certificate fails closed before domain request
deserialization can reach a mutation. Authorization remains per method and
target after authentication.

One daemon-owned `service_plane` projection fixes unary and stream message
limits, subscriber item and byte limits, keepalive intervals, default and
maximum deadlines, artifact chunk/total/staging limits and staging TTL,
handshake and concurrency ceilings, and shutdown drain deadline. Remote TLS
stays off unless the complete remote configuration validates. Unknown keys,
duplicate socket or port ownership, unsafe permissions, unreadable or symlinked
secret references, invalid certificates, unmapped fingerprints, or inconsistent
limits fail startup before readiness.

Certificate and key bytes remain outside SQLite and logs. Effective
configuration and audit may retain only redacted reference or version digests.
The projection is snapshotted at daemon start and is not hot-reloaded. Rotation
validates new references, drains or cancels connections within the configured
deadline, and activates the new exact fingerprint map only on controlled
restart. Launchers pass structured values without shell evaluation; hostile
whitespace, delimiters, Unicode, and option-like paths are represented literally
by the grammar or rejected before partial mutation.

### gRPC completion and shutdown ownership

gRPC may own the internal poller threads required by its runtime, but those
threads own no Centurion application state and never block on database work.
Asynchronous accept, read, write, finish, cancellation, and completion records
cross into bounded `centurion.async` adapters through the existing libuv I/O
executor. RPC coroutines belong to the server's structured scope; filesystem
work uses the existing bounded blocking workers, and SQLite mutations use the
serialized writer queue. No writer transaction spans a socket, filesystem,
completion, or coroutine suspension.

Listener shutdown stops admission, requests cancellation, drains active calls
within the configured deadline, fences late completion producers, and joins
gRPC-owned pollers before the libuv loop and application repositories are
destroyed. Completion overload and late completion are classified, bounded
failure paths; neither can publish a second terminal result or escape structured
ownership.

### Pinned vendored dependency

Centurion selects gRPC C++ **1.82.1**, whose release dependency baseline is on
the Protobuf 35 line and is compatible with the repository's pinned Protobuf
35.1 contract. The implementation must consume the official `v1.82.1` release
archive through the existing CPM convention using `URL` plus an independently
verified `URL_HASH SHA256=...`, `SYSTEM YES`, and `EXCLUDE_FROM_ALL YES` in
`cmake/dependencies.cmake`. Its extracted sources are committed under
`vendor/`; no Git tree, submodule, `FetchContent`, `find_package`, implicit
download, or private bundled Protobuf replaces the repository's pinned
dependency. Only the narrow protocol/transport targets link gRPC.

The dependency task records the verified archive hash and synchronizes the
version in dependency declarations, top-level dependency commentary, and the
README dependency table. Generated `.grpc.pb` outputs follow the repository's
single reproducible Protobuf generation path and do not create a second source
of wire authority.

This ADR must be accepted before any dependent wire, security, transport, or
dependency change merges. Acceptance records architecture only: it changes no
schema or Protobuf field, opens no listener, vendors no source, advertises no
capability, and does not claim GAP-009, GAP-013, or implementation work closed.

## Alternatives considered

- **Give each transport its own service implementation.** Rejected because
  validation, authorization, idempotency, cancellation, and durable state would
  diverge and adapters could become competing application authorities.
- **Replay first and subscribe afterward, or persist server-side connection
  cursors.** Rejected because the first permits an event gap and the second
  makes disposable delivery state an unnecessary durability authority.
- **Apply producer backpressure or use an item-only stream limit.** Rejected
  because a slow or large-item consumer could stall domain progress or retain
  unbounded memory. A resumable typed overflow preserves bounded execution.
- **Authorize artifacts by artifact ID, upload ID, workspace path, or principal
  alone.** Rejected because identifiers are not capabilities and none proves
  the owned-console and linked-run lineage required by the existing service
  boundary.
- **Publish partial uploads directly or keep staging only in memory.** Rejected
  because partial content could become visible and process loss would destroy
  the only safe resumption offset. Durable generations and reconciliation make
  the filesystem/SQLite boundary explicit.
- **Enable remote TCP by default, trust certificate subjects, or hot-reload
  identity mappings.** Rejected because those choices silently broaden or
  reinterpret principals. Default-off TLS 1.3 mutual authentication and exact
  restart-bound fingerprint mappings fail closed.
- **Run a separate gRPC scheduler or block completion threads on service
  work.** Rejected because it breaks ADR-0002 ownership, structured shutdown,
  and bounded admission.
- **Use a system gRPC package, Git checkout, or gRPC's bundled Protobuf.**
  Rejected because it violates hermetic vendoring and could split generated
  wire/runtime compatibility from the repository's pinned Protobuf contract.

## Consequences

Clients can observe the same normalized outcomes across embedded, in-process,
Unix, and TLS transports, reconnect streams from durable cursors, and resume
artifact uploads from flushed committed offsets. Local and remote listeners
have explicit fail-closed identities, while remote exposure remains opt-in.
gRPC completion work fits the existing coroutine, executor, store, and shutdown
topology instead of creating a second application plane.

The implementation must add compatible Protobuf messages and golden
descriptors, per-operation semantic tables and parity tests, bounded stream
queues, durable upload staging and reconciliation, secure restart-bound
configuration, authenticated listeners, a gRPC completion adapter, and the
pinned vendored source before advertising any capability. This adds storage,
configuration, testing, and dependency weight, and generation-fenced recovery
will deliberately fail closed when filesystem evidence is ambiguous.

Existing accepted ADR bodies remain immutable. This decision neither implements
the service plane nor closes its gaps; later alignment and implementation tasks
must keep design status distinct from verified delivery.
