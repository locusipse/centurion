# 0005 — Durable authenticated request ledger

- Status: accepted
- Date: 2026-07-12

## Context

Every mutating `centurion.v1` request carries a client-generated `request_id`.
The same application service is reached through embedded and socket transports,
and retries caused by disconnects, timeouts, or process restarts must not apply a
mutation twice. Transport-local duplicate suppression is insufficient because
it is lost on restart, cannot coordinate concurrent calls on different
transports, and would give embedded and TCP callers different semantics.

The data model already specifies an `rpc_requests` ledger keyed by
`(principal, request_id)`, containing the API operation, canonical request hash,
lifecycle status, durable response reference, and stable redacted failure. It
also requires the ledger decision, domain mutation, and completed result to be
committed in one transaction. The service architecture requires every adapter
to supply an authenticated principal and use the same validation,
authorization, and idempotency path. The container-stack specification extends
that path to loopback TCP using a bearer-token-derived principal; it does not
create a new public RPC or change a Protobuf message.

[ADR-0002](0002-libuv-libcurl-runtime-topology.md) gives all mutating SQLite
transactions to one serialized writer queue. The ledger must preserve that
topology: neither a TCP connection nor an embedded caller may own a competing
write transaction or hold a database transaction across a coroutine suspension.

There is one planning conflict to resolve at acceptance: artifact 468 describes
the ledger as existing and says its container/TCP feature expects no schema
change, while `docs/data-model.md` describes `rpc_requests` as the required
durable schema and the current implementation has not established that table.
This ADR treats the data model as the target invariant and requires the ledger's
initial reversible migration before TCP can claim ledger coverage. If artifact
468 intended to exclude that prerequisite from its feature scope rather than
assert that the table already exists, its wording should be clarified; the TCP
adapter must not substitute an in-memory ledger to preserve the zero-schema
claim.

## Decision

Use `rpc_requests` as the single durable authenticated request ledger for every
transport. Its uniqueness boundary is `(principal, request_id)`, not transport,
connection, process, or method. Embedded, TCP, future Unix-socket, in-process
gRPC, and TLS adapters all call the same application-service ledger operation.

### Principal boundary

Authentication belongs to the transport adapter. Before invoking the
application service, an adapter validates its credential or trusted local
context and produces a non-empty, stable, opaque principal identifier. The
service receives that identifier as trusted authorization context; it never
receives a bearer secret and does not reinterpret transport credentials.
Authorization still runs for each invocation and target. A ledger hit does not
bypass current authentication or authorization.

The loopback TCP adapter derives a non-secret stable principal from the
validated bearer-token identity. Raw bearer tokens, TLS private keys, and other
credential secrets are never stored in `rpc_requests`, audit rows, errors, or
logs. Embedded production mode supplies one explicit stable local principal and
passes through the same authorization and ledger path. Arbitrary principal
injection is permitted only through an explicitly test-only policy seam; an
embedded caller may not choose a principal from request data.

Principal comparison is exact byte-for-byte comparison of the service's
canonical identifier. Principal normalization and credential-to-principal
mapping are transport authentication policy and must be fixed before a remote
listener is enabled.

### Transaction and replay invariant

For each mutating call, the service canonicalizes the semantic request and
computes `request_sha256` before entering the SQLite writer queue. The operation
identity compared on a ledger hit is the complete tuple `api_version`,
`service`, `method`, and `request_sha256`. The writer then performs exactly one
non-suspending SQLite transaction:

1. Insert the `(principal, request_id)` ledger row, or read the existing row.
2. If an existing row's operation identity differs, make no domain change and
   return the canonical idempotency-conflict result. Reusing a key for another
   method conflicts even if its serialized request bytes happen to hash alike.
3. If an existing row has a terminal status and matching operation identity,
   make no domain change and reconstruct the original success or failure from
   its durable outcome.
4. For the first writer, perform the domain mutation through the same store
   operation used by every adapter, record the terminal durable outcome in the
   ledger, and commit both together.
5. Return success only after commit. Publish notifications and serialize the
   transport response after commit and outside the transaction.

The unique constraint and SQLite writer serialization select the first writer;
there is no check-then-mutate gap. Concurrent duplicate calls are ordered by the
writer queue, so the later call observes the committed terminal row. A crash or
ordinary domain failure before commit rolls back both ledger and mutation. A
successful mutation is never committed with only a `running` ledger row, and a
successful response is never returned for an uncommitted transaction.

`running` remains a valid schema status for future multi-transaction operations,
but this invariant does not use a separately committed `running` row. Any future
operation that must span transactions requires a separate architecture decision
defining recovery of that state.

### Durable outcome representation

The ledger uses the representation already specified by the data model:

- `completed` stores `response_type` plus `response_ref`, identifying the
  durable entity or normalized record from which the same semantic response is
  reconstructed;
- `failed` stores a stable canonical `error_code` and redacted `error_message`;
- `created_at` and `completed_at` record the attempt and terminal decision.

Replay means the same semantic `centurion.v1` result, not preservation of
transport framing or opaque serialized Protobuf bytes. Transport metadata,
peer data, and authentication secrets are not part of the replayed response.
An operation may join the ledger only when its terminal success can be
reconstructed from a durable entity/reference in the same transaction. If a
future response cannot be reconstructed that way, its design must first add an
explicit normalized durable outcome (or specifically justify an opaque payload)
through the normal schema and ADR process; it may not return an ephemeral result
while marking the ledger complete.

### Schema, migration, and topology

The implementing schema must match the documented `rpc_requests` columns and
enforce a unique constraint on `(principal, request_id)`. It must be introduced
with reversible up/down migrations and the data-model documentation in the same
change. The down migration may remove the new ledger because no released schema
is being downgraded across this initial introduction; after release, a migration
that would discard request outcomes requires an explicit compatibility and data
retention decision.

Ledger reads used to decide a mutation and all ledger writes execute inside the
serialized SQLite writer transaction from ADR-0002. Read-only inspection may
use scoped read connections, but it cannot make an admission or replay decision.
No database connection or transaction crosses an executor or suspension point.

### Security boundary

The ledger provides idempotency and an authenticated audit correlation key; it
is not an authentication mechanism, authorization cache, or proof that a
credential remains valid. Each delivery is authenticated and authorized before
its result is returned, including exact retries. Conflict responses must not
disclose the prior request, response, target, hash, or principal. Durable and
logged errors are redacted, and transport identity plus authorization decisions
belong in the separate `rpc_audit_entries` records described by the data model.

This decision does not enable a remote listener, define TLS or bearer-token
issuance, or alter `centurion.v1`. Those remain separate security and transport
decisions.

## Alternatives considered

- **A ledger local to the TCP adapter.** Rejected because it would not cover
  embedded or later transports, would be lost or divergent across restarts,
  and could race the application mutation.
- **Uniqueness on `request_id` alone.** Rejected because independently
  authenticated principals may generate the same client identifier. It would
  permit one principal to collide with or probe another principal's request.
- **Uniqueness on `(principal, method, request_id)`.** Rejected because it
  permits accidental reuse of one request ID for different mutations. Method is
  conflict-checking data, not part of the idempotency namespace.
- **Store only the request hash and rely on each domain table for replay.**
  Rejected because failures and response reconstruction would vary by method and
  could not be handled uniformly across transports.
- **Commit a `running` row before applying the mutation.** Rejected for the
  current unary mutations because it creates a crash-recovery state without
  improving atomicity. Operations that genuinely span transactions need a
  separately designed state machine.
- **Store serialized transport responses.** Rejected because framing is not the
  application contract, opaque Protobuf storage is not required by the current
  data model, and durable normalized entities already define the response.

## Consequences

Duplicate authenticated deliveries across transports and daemon restarts
converge on one committed domain mutation and one semantic result. A
same-principal request-ID collision is deterministic and safe even when the
method differs. Transport adapters stay responsible for authentication while
the application service owns one shared idempotency policy.

The first implementation must add the reversible `rpc_requests` migration,
repository operation, service integration, and parity tests as later work; this
ADR deliberately implements none of them. Tests must cover first delivery,
identical replay after commit, concurrent duplicate delivery, same-key request
hash and method conflicts, durable failure replay, rollback before commit,
embedded/TCP parity, invalid authentication, and authorization on replay.

Accepting this ADR fixes the ledger key, operation-conflict tuple,
single-transaction first-writer rule, normalized durable outcome policy,
principal boundary, and writer-queue ownership. Enabling remote authentication
still requires a decision for credential-to-principal mapping, rotation, and
revocation semantics.
