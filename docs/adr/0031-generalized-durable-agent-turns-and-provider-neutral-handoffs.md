# 0031 — Generalized durable agent turns and provider-neutral handoffs

- Status: accepted
- Date: 2026-07-18

## Context

ADR-0014 records a redacted logical agent-session ledger, ADR-0015 makes an
accepted final model response recoverable without repeating an ambiguous
dispatch, ADR-0020 establishes one provider-neutral durable tool-call authority,
and ADR-0026 freezes turn routing and permits bounded availability fallback for
`Auto` selections. Those decisions support the current bounded chat path, but
they do not define a generalized turn that can survive several model
continuations, several tool batches, and a safe provider handoff under one
budget.

Treating a provider session, response stream, coroutine frame, or client
connection as that turn would make recovery depend on ephemeral or
provider-private state. Reconstructing a handoff from partial deltas, reasoning,
raw errors, or uncommitted tool effects could grant unaccepted content authority
or repeat an external effect. Re-reading current routing, adapter, schema, tool,
or budget configuration for a later continuation could also reinterpret a turn
after admission.

The shipped `interactive.chat.turn` version 1 and version 2 definitions are
already immutable replay contracts. Generalized persistence must extend their
architecture without synthesizing new authority for old runs or rewriting any
accepted ADR.

## Decision

This decision extends, and does not supersede or modify, ADR-0014, ADR-0015,
ADR-0020, and ADR-0026.

### Durable logical turns and checkpoints

An `agent_session` remains the logical workflow-activity, lineage, and budget
root. It contains one or more gap-free ordered logical turns. A logical turn
starts from one authoritative input checkpoint and ends with exactly one
accepted response or one classified terminal failure. Its durable state is
independent of any provider session, coroutine, stream, or client lifetime.

The daemon-private supervisor advances a turn through generation-fenced states:
`prepared`, `model_pending`, `model_streaming`, `tool_calls_pending`,
`tool_results_recorded`, then another `model_pending`, and finally exactly one
of `response_complete`, `response_partial`, `response_ambiguous`, `failed`,
`cancelled`, or `deadline_exceeded`. The complete-results path may repeat the
model/tool segment within the frozen limits. Only `response_complete` may
publish assistant content as an authoritative console entry or workflow
activity result. Partial and ambiguous content remains bounded redacted lineage
and is not portable authority.

Continuation checkpoints are append-only, gap-free, provider-neutral records.
Their kinds distinguish authoritative input, committed tool results, handoff,
and accepted response boundaries. A checkpoint canonically binds its
authoritative context references, accepted assistant content, completed logical
tool calls and exact terminal results, artifact references, response-schema
state, source-reference digest, content digest, and remaining budgets. It never
contains streamed token fragments, provider-private reasoning, raw provider
errors, secrets, or an admitted-but-nonterminal tool result.

Admission and every transition are short serialized writer transactions. The
request-dispatch fact commits before external model or tool I/O. No writer
transaction spans provider, filesystem, socket, tool, or coroutine suspension,
and notifications are post-commit hints only.

### Repeated bounded tool continuations

Every continuation uses the immutable `agent_tool_snapshots` authority from
ADR-0020. A normalized assistant continuation may request a bounded ordered
batch. Before dispatch, the daemon validates the batch ceiling, stable unique
call keys, definitions, authorization, and canonical arguments; it then admits
the logical calls and authorization outcomes in deterministic order.

Allowed calls may execute with bounded concurrency appropriate to their frozen
effect classes, but each exact terminal result commits under its call and turn
generation fence. The next continuation is admitted only after the whole batch
is terminal, and it renders accepted results in original call order. A denied
or failed call is either a typed result the frozen response contract permits the
model to handle or a policy-fatal turn failure. A committed result is always
reused byte-for-byte. Recorded dispatch without terminal evidence is ambiguous
and is never repeated automatically.

### Complete attempt adapter snapshots

Before every model attempt dispatch, including same-route retries, repairs, and
later continuations, the daemon persists one immutable executable adapter
snapshot. It records the exact provider and model; compiled adapter profile,
version, and hash; capability set and hash; prompt compiler and tokenizer
versions; tool presentation; response schema; identity-validation rules; frozen
route lineage and candidate ordinal; and input-checkpoint digest. The snapshot
must exist and validate before dispatch and cannot be attached or changed
afterward. Provider-native session identifiers are optional same-route
optimizations, never the sole interpretation or recovery state.

### Provider-neutral handoff and safe fallback

A handoff compiler reads only committed authority: cited context records,
accepted assistant entries, completed logical tool calls and exact results,
authorized artifact references, durable decisions, response-schema state, and
remaining budgets. It emits canonical provider-neutral JSON with content and
source-reference digests. Each compatible provider adapter renders that same
checkpoint through its own frozen attempt snapshot.

Cross-identity fallback is available only to an admitted `Auto` route and only
across its frozen ordered compatible candidates. Before dispatch,
`quota_exhausted`, a long rate limit, provider unavailability, or unreachable
transport may select the next candidate. After an accepted checkpoint, a later
continuation may hand off only when the classified failure proves that no
uncommitted useful response exists. Compatibility includes the frozen tool,
response-schema, identity, adapter, and recalculated context requirements.

Explicit pins never cross identities. Authentication or permission failures,
safety refusals, response-identity mismatch, invalid protocol or schema,
tool-policy violations, and ambiguous dispatch never provider-shop. Same-route
retry or repair remains bounded by the frozen policy and cannot weaken these
cross-identity prohibitions.

### One frozen global budget

Admission freezes one global set of attempt, token, tool-call, wall-time, and
fallback ceilings for the logical agent session and its generalized turns.
Every initial attempt, retry, repair, model continuation, tool batch, and
fallback consumes from that same authority. Checkpoints carry the remaining
projection; a new continuation or candidate cannot reset, raise, or reinterpret
the ceiling. The daemon checks the remaining budget before every external
dispatch and terminally classifies exhaustion rather than admitting one extra
effect.

### Ambiguity and legacy replay

A committed model request-dispatch fact without terminal evidence is
`response_ambiguous`. It publishes no portable content and cannot retry, repair,
or fall back automatically. A committed tool dispatch without a terminal result
likewise remains an ambiguous logical call and blocks automatic repetition.
Operator reconciliation, if added by a later accepted contract, must retain the
same logical identities and generation fences and cannot overwrite a terminal
fact.

Legacy durable workflow definitions and rows continue through their recorded
compatibility paths. In particular, `interactive.chat.turn` version 1 remains
the exact zero-tool contract and version 2 retains its accepted bounded read
tool contract. Recovery loads each run's recorded definition and authority;
upgrade does not synthesize generalized-turn children, tool authority,
checkpoints, adapter snapshots, or new budgets for pre-generalized rows. New
generalized definitions and persistence use an explicit version discriminator.

This ADR must be accepted before dependent generalized-turn migrations or
runtime changes merge. Acceptance records architecture only: it changes no
schema or wire contract, enables no capability, and does not claim GAP-009 or
any implementation work complete.

## Alternatives considered

- **Treat each provider request as a logical turn.** Rejected because a useful
  turn can require several continuations and tool batches, and provider-request
  identity cannot own the accepted application outcome.
- **Resume from provider sessions or partial streams.** Rejected because those
  are provider-specific and ephemeral, and partial content has not crossed an
  accepted authority boundary.
- **Store only the latest mutable checkpoint.** Rejected because append-only
  accepted boundaries and their digests are required to explain replay,
  fallback, and budget consumption after restart.
- **Snapshot adapters only when the route changes.** Rejected because compiler,
  tokenizer, tool, schema, identity, or capability interpretation can differ
  between attempts even on the same provider/model route.
- **Allow fallback after any failure or reset budgets at handoff.** Rejected
  because that enables provider shopping, can repeat ambiguous effects, and
  converts bounded work into an unbounded cross-provider loop.
- **Backfill generalized children for legacy rows.** Rejected because inferred
  checkpoints or authority would not be facts accepted under the original
  immutable workflow definition.

## Consequences

Generalized agent work can resume after daemon loss from provider-neutral
accepted state, perform repeated bounded tool batches, and cross compatible
`Auto` providers without making provider sessions or partial streams
authoritative. Every dispatch remains attributable to exact executable adapter,
route, checkpoint, and remaining-budget evidence.

The dependent implementation must add reversible versioned persistence, legal
transition and digest invariants, complete adapter-snapshot validation, a
handoff compiler, deterministic batch coordination, restart/fault fixtures, and
authorized inspection before advertising generalized-turn readiness. This adds
storage and orchestration complexity, and fail-closed ambiguous boundaries may
require operator intervention.

Existing accepted ADRs and legacy definition bytes remain immutable. This
decision does not implement its target schema or runtime, alter the
`centurion.v1` contract, authorize additional tools, or close the broader agent
runtime gap.
