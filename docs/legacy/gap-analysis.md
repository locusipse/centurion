# Centurion Design Gap Analysis

## Status

**Superseded 2026-12-05 by [direction.md](../direction.md). Historical; not authoritative.**

Accepted design worklist. This document records gaps found during an adversarial
review of the product, technical, data-model, and roadmap specifications. A gap
is closed only when its contract is represented in the normative specification,
data model where applicable, roadmap deliverables, and verification plan.

## Review summary

The design has strong product direction and component boundaries. Its largest
risks are at ambiguity boundaries: an external effect may have occurred without
a recorded result; two durable systems may disagree; a model stream may fail in
the middle of a tool turn; or a long workflow may outgrow replay from its first
event. These cases require explicit states and reconciliation behavior rather
than optimistic retry.

## Priority definitions

| Priority | Meaning |
|---|---|
| P0 | Must be resolved before implementing the durable scheduler or committing public APIs |
| P1 | Must be resolved before the sequential agent-workflow MVP is considered complete |
| P2 | May follow the sequential MVP but the architecture must leave a compatible path |

## Gap register

| ID | Priority | Gap | Closure artifact |
|---|---|---|---|
| GAP-001 | P0 | Ambiguous external effects and late results | Activity effect classes, reconciliation state machine, per-tool policy |
| GAP-002 | P0 | Incomplete Lua workflow semantics | Normative semantics for children, parallelism, cancellation, timers, signals, retries, and limits |
| GAP-003 | P0 | Planar and Centurion dual-write consistency | Integration saga, outbox, idempotency, ownership contract |
| GAP-004 | P0 | Unspecified coroutine/thread/SQLite topology | Executor, blocking pool, database-writer, queue, and shutdown design |
| GAP-005 | P0 | Tool execution isolation | [ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) for the first read-only workspace tool; broader sandbox, secrets, network, resource, and process-tree policy |
| GAP-006 | P0 | Unbounded event-history replay | Continue-as-new, snapshots, history limits, and compatibility markers |
| GAP-007 | P1 | Incomplete remote authorization | [ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) for selected-workspace owner grants; broader principal, scope, credential lifecycle, and audit model |
| GAP-008 | P1 | Remote workspace and artifact identity | [ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) for registered-root identity and installed mapping; broader checkout, artifact transfer, and Git credential contract |
| GAP-009 | P1 | Partial model-turn ambiguity and route provenance | **Closed 2026-08-02.** [ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md), [ADR-0033](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0033-model-attempt-predispatch-state-boundary.md), the generalized runtime, and the [M6 aggregate release evidence](roadmap.md#closing-contract-delivery-sequence) close the accepted ambiguity, provenance, durability, budget, and fault-injection contract. Generalized-turn list/watch remains a follow-on. |
| GAP-010 | P1 | Context correctness and injection controls | Trust/sensitivity metadata, selection rules, tokenization, and regression fixtures |
| GAP-011 | P1 | Configuration and secret lifecycle | Precedence, snapshots, reloadability, validation, and secret references |
| GAP-012 | P1 | Missing quantitative targets | Recovery, scale, latency, storage, and concurrency budgets |
| GAP-013 | P1 | Protobuf operational details | **Closed 2026-08-02.** [ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md), the implemented supported service plane, and the [M6 aggregate release evidence](roadmap.md#closing-contract-delivery-sequence) close the accepted wire, RPC, artifact, authenticated-transport, and parity contract. Broader service/client methods and transport-capability advertisement remain follow-ons. |
| GAP-014 | P1 | SQLite operational failure behavior | Disk-full, corruption, locking, backup, WAL, migration, and single-daemon lock handling |
| GAP-015 | P1 | Testing lacks a deterministic simulator | Virtual time, deterministic executor, fault injection, fuzzing, and invariant checking |
| GAP-016 | P1 | MVP is too broad | Walking-skeleton delivery sequence with independent exit gates |
| GAP-017 | P2 | Scheduling and external triggers | First-class schedule and trigger model with overlap/missed-run policy |
| GAP-018 | P2 | External observability | OpenTelemetry traces, metrics, readiness, alerts, and saturation signals |
| GAP-019 | P2 | Deployment and upgrade lifecycle | Packaging, drain, upgrade, compatibility negotiation, and recovery runbook |

## Implementation status snapshot (2026-08-02)

Design-level closure (contract present in the specs above) is distinct from
implementation. Where the P0 contracts stand in code today: GAP-004's topology
decision is closed by ADR-0002, and ADR-0018 now records the run-control portion
of GAP-001/GAP-002 without closing either gap. ADR-0020 records the bounded
read-only workspace/tool portion of GAP-005; the broader P0 isolation decision
remains open.

ADR-0031 and ADR-0032 close the architecture-decision prerequisite for the
targeted GAP-009 and GAP-013 work. Their additive common, generalized-turn
inspection, and artifact service
wire schemas plus golden compatibility fixtures have landed. Generalized-turn
persistence, typed repositories, admission, and the handoff compiler have also
landed, including exact canonical response-schema snapshot and handoff binding;
the shared legal-turn supervisor, atomic ordered tool batches, and
checkpoint-only restart reconstruction have also landed. Safe interactive and
workflow-profile `Auto` fallback persists an accepted handoff, renders the next
compatible frozen route from it, and shares one global budget with same-route
retry/repair. Workflow routing is selection-independent and freezes exact
profile candidate provenance at admission. Owner-authorized bounded
`GetAgentTurn` inspection and fail-closed generalized-runtime capability
readiness are also implemented. The canonical error runtime seam now enforces
bounded allowlisted metadata and typed details, deterministic retryability,
all declared domain-code mappings, non-leaking not-found authorization, and
unauthenticated credential failures across embedded and loopback adapters.
`ListAgentTurns`/`WatchAgentTurn`, gRPC service/client methods beyond the run
slice, transport-capability advertisement, and broader service readiness remain
explicit follow-ons outside this closing slice. The supported in-process, Unix,
and TLS operation sets have negative, replay, reconnect, limit, and
bounded-stream parity coverage; the generalized provider simulator and artifact
service have the closing fault matrices. The aggregate release matrix passed
debug, unsuppressed sanitizer, release, migration, Protobuf compatibility,
host-native, installed-distribution, Linux-container, and secret-redaction
gates. GAP-009 and GAP-013 are therefore closed. The
artifact runtime, field-mask/deadline semantics, secure service configuration,
vendored gRPC dependency, completion runtime, and composed authenticated gRPC
listeners are implemented.

- **GAP-001** — largest implemented share: effect classes, lease generations,
  dispatch-state tracking, effect-aware expired-lease recovery, and
  cancellation fencing are in migrations 0002/0003 and `centurion.store`, with
  fault tests. Missing: the reconciler mechanism itself — activities parked in
  `reconciliation_required` have no path out — and the crash matrix does not
  yet cover every persistence boundary.
  [ADR-0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0018-durable-run-control-and-safe-quiescence.md) fixes the
  additional operator-cancellation fence: a run cancellation generation is
  independent of activity lease ownership and rejects every stale completion.
  Migration 0009 and the store repository now implement that fence and atomic
  activity cancellation; the reconciler and remaining crash matrix still keep
  GAP-001 open.
- **GAP-002** — semantics are normative in the tech spec; in code only
  single-activity commands and nondeterminism detection exist. Children,
  parallelism, signals, timers-as-commands, and ceilings are unimplemented.
  ADR-0018 fixes pause safe points, owned-child propagation, independent child
  pause lineage, and whole-tree cancellation for the run-control slice. The
  migration, store transactions, cooperative worker stops, pre-admission
  supervisor convergence, typed daemon service/transport path, and the
  catalog-version-7 `/run pause|resume|cancel` console adapter now implement
  that slice. General child execution, parallelism, signals,
  timers-as-commands, and ceilings remain absent, so GAP-002 remains open.
  [ADR-0019](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0019-durable-workflow-interactions.md) additionally fixes the
  deterministic `workflow.interact` host version, normalized waiting/response
  history, expiry/cancellation convergence, and atomic answer/run-release
  boundary. The additive interaction wire messages, field numbers,
  generated-schema integration, and golden compatibility coverage have landed.
  Migration 0010 and the typed repositories implement normalized persistence,
  admission replay, selected-console reads, answer/run-release, bounded expiry,
  startup validation, and cancellation-tree convergence. The frozen
  `lua-5.5-v2` producer and daemon reconciliation loop now implement canonical
  command emission, live-state release, unified history checks, frozen-answer
  replay, and due expiry. The typed application service and loopback transport
  now provide authorized bounded pages and idempotent answer/run release over
  that repository. Catalog-v8 console list/answer execution, capability
  advertisement, REPL/TUI rendering, restart recovery, expiry, cancellation,
  and wrong-principal fault coverage have also landed. General child
  execution, parallelism, signals, timers-as-commands, and ceilings still keep
  the broader workflow-language gap open.
- **GAP-003** — design only. No integration outbox schema or Planar adapter.
- **GAP-004** — decision closed by ADR-0002 (libuv loop thread, libcurl
  multi-socket HTTP, serialized SQLite writer, bounded blocking pool). The
  bounded libuv executor, streaming HTTP transport, and daemon-owned bounded
  blocking pool are implemented. The daemon's serialized `thread_executor` is
  the process-owned SQLite writer queue for supervisor and TCP mutations;
  loopback `StartRun` is posted there while read/follow replay remains on the
  bounded blocking pool with scoped read connections. Writer saturation
  telemetry remains unimplemented.
- **GAP-005** — [ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md)
  accepts the first bounded read-only slice: explicit registered-workspace
  selection, mount/capability separation, handle-relative file access,
  daemon-only execution, and canonical durable call/result recovery. Canonical
  schema, typed workspace registry repository, authorized replay-safe daemon
  registry/selection service, CLI/TUI workspace client, and installed mapping
  lifecycle now exist. The exact compiled `workspace.read_file.v1` metadata,
  startup reconciliation, and immutable bounded per-agent snapshot persistence
  also exist. Daemon-owned workflow agent admission now atomically freezes an
  empty or exact read-tool snapshot from the selected console's current owner
  grant and bounded limits. The typed canonical logical
  call/attempt repository now preserve normalized arguments, lineage,
  generation fencing, single terminal assignment, and forward-only retained
  audit state. The daemon-owned synchronous filesystem primitive now performs
  canonical relative-path normalization, retained-handle no-follow traversal,
  regular-file validation, frozen byte/result limiting, lossless UTF-8/base64
  encoding, and raw-byte SHA-256 result hashing with redacted failures. Its
  daemon-owned execution runtime uses the bounded blocking pool, structured
  cancellation, attempt/generation fencing, and redacted telemetry; late
  outcomes cannot become authoritative. M3 persistence and the M4 execution
  runtime are complete. M5 provider tool rendering and the bounded sequential
  durable model/tool loop now admit, dispatch, terminally commit, continue, and
  exactly reuse completed calls under frozen budgets. Real process-loss tests
  reopen SQLite across admission, pending, dispatch, result, terminal-commit,
  and continuation boundaries, proving fail-closed ambiguity and zero rereads
  after terminal commitment. Isolated host-native and installed-distribution
  scenarios now prove the grounded read turn, exact read/write mount lifecycle,
  restart/reconnect reuse, retention safety, read-only model authority, and
  unchanged non-chat operations. The credential-free final release matrix is
  complete. Startup configuration parsing for the workspace tool surface has
  landed: `workspace.tools.*` schema entries resolve through the GAP-011
  precedence order, fail closed against the compiled ceilings, and declare a
  startup-only-versus-snapshotted reload classification. Capability
  advertisement is now fail-closed for every workspace key: the registry and
  selection keys carry live schema evidence instead of a constant `1`, and the
  per-tool `workspace.read_file.v1` and per-capability
  `filesystem.workspace.read` keys exist and are advertised only when the
  `workspace.tools.enabled` opt-in is set and the compiled definition is
  reconciled at its frozen digest — so a default daemon still advertises no
  workspace tool. Advertisement is now also scoped to the requesting principal
  and transport: a tool key is withheld unless a non-empty authenticated
  principal is asking over a same-host owner transport, so a caller on the
  remote mutual-TLS surface and a composition root that threads no caller both
  see the keys absent. That axis is enforced but **not yet observable as
  differentiation**: the loopback listener mints one principal from one shared
  bearer token, so every authenticated caller of it evaluates identically.
  Per-principal differentiation needs per-principal credentials and stays
  GAP-007 work, as does any stronger launcher provenance.
  Writable/process tools, platform sandboxing, secrets, network,
  resource/process-tree policy, and their escape tests remain open, so GAP-005
  is not closed.
- **GAP-006** — schema carries continuation lineage (`continued_from_run_id`,
  `history_generation`, `replay_count`) and lineage invariants are tested;
  `continue_as_new` behavior itself is unimplemented.
- **GAP-011** — the precedence order is implemented for the daemon's whole
  schema, and as of M6 the *runtime-policy* tiers it feeds are populated too:
  `runtime_configuration::{profile,invocation}_configuration_` receive the
  daemon's resolved `idle_grace`, mapping the file tier onto `profile` and the
  environment tier onto `invocation`, so the effective configuration a host
  freezes — and the fingerprint its identity carries — reflects what an operator
  configured rather than compiled defaults alone. An unset key emits no entry,
  keeping `defaults` provenance meaningful. Still open and unchanged: no
  "system" or "project" tier, no reload path (so every reload class is a
  declaration), no secret references, and an environment tier that is not closed
  — `apply_environment` iterates declared keys, so an unrecognised `CENTURION_*`
  variable is ignored rather than refused (task 6798).
- **GAP-015** — deterministic foundations exist (manual executor with virtual
  time, injected clocks and UUIDv7 sources, real-DB crash/restart tests). The
  interactive-console slice adds SQLite-trigger failpoints at submission,
  workflow-run creation, and response commitment and connects them to the
  existing dispatch, stream-handoff, and shutdown recovery cases. A reusable
  system-wide transaction-boundary injector, property tests, and fuzz targets
  do not yet exist.

The P1/P2 implementation remains partial. The daemon-owned interactive-chat
milestone and accepted workspace/tool contract advance several P1 gaps without
closing them:

- **GAP-007/GAP-008** — ADR-0020 accepts a bounded local workspace slice: one
  stable registered-root identity, owner grant, explicit selected revision,
  and stack-owned exact read/write mapping whose visibility does not grant a
  model capability. The canonical owner-grant and explicit-selection storage
  boundary and daemon service authorization are implemented. General remote principals, workspace ACLs and
  credentials, checkout policy, artifact transfer, and Git
  credential contracts remain open, so neither gap is closed.

- **GAP-009** — the frozen version-1 zero-tool chat profile now durably records
  qualified route selection, ordered provider attempts, dispatch and terminal
  effects, usage, and the exact accepted `agent.run` result checkpoint. A
  completed effect and checkpoint commit atomically; restart reuses those exact
  bytes without contacting the provider again. A dispatched attempt recovered
  without a terminal effect becomes `response_ambiguous` and is never retried
  or failed over automatically. The response activity accepts only a completed,
  checkpointed result and never promotes partial output. This slice is governed
  by [ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0014-redacted-chat-agent-lineage-ledger.md) and
  [ADR-0015](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0015-agent-result-checkpoint-and-ambiguous-model-recovery.md).
  [ADR-0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0022-versioned-builtin-workflow-evolution.md) preserves that
  version-1 contract for replay and assigns new interactive turns to exact
  version 2 with ADR-0020's bounded read-tool policy; startup fails closed on a
  mismatch in either immutable definition.
  [ADR-0017](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0017-sqlite-model-registry-and-discovery-readiness.md)
  additionally closes the design decision for trusted route qualification:
  SQLite owns Centurion-seeded capability metadata and qualified generations,
  discovery is inventory evidence only, exact `openai/gpt-5.4-mini` is the
  initial preference, admitted routes freeze registry/discovery provenance, and
  failed refresh disables new admission without destroying the last auditable
  success. Its migration and exact compiled seed/qualification path are now
  implemented. The shared refresh service now owns serialized startup/manual
  discovery, ledger replay, atomic activation or failed-readiness publication,
  and complete route evidence replacement. Catalog-v9 `/models list`, `/models
  explain`, `/models select`, and `/models refresh`, additive typed catalog,
  current-selection, selection-mutation, and watch operations,
  readiness-gated capability/degraded-state reporting, selection-aware trusted
  route admission and provider dispatch, safe REPL completion/rendering, and
  credential-free installed-stack proof have landed. The floating TUI picker,
  reducer/controller state, durable selection rehydration, exact search and
  filters, explanation, refresh/watch reload, and revision-fenced apply/cancel
  behavior have now landed too. Bounded generalized interactive/workflow turn
  supervision, repeated tool/checkpoint continuation, safe `Auto` handoff, and
  executable runtime-capability probes have also landed. The aggregate release
  proof has passed, closing GAP-009. The still-declared generalized-turn
  list/watch work remains a follow-on, as do broader artifact and authenticated
  gRPC surfaces outside the accepted closure contract.
  [ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) now accepts
  the design for one sequential read-only tool: durable admission before
  dispatch, generation-fenced single-assignment terminal results, exact
  committed-result reuse, and fail-closed post-dispatch ambiguity. Canonical
  call/attempt persistence, synchronous filesystem primitive, bounded
  cancellation-aware blocking execution, provider rendering, durable
  dispatch/recovery, startup recovery, and exact-result model continuation are
  implemented for that one bounded read-tool loop. The shared generalized
  legal-turn supervisor now integrates that seam under frozen global ceilings.
  Atomic ordered tool-batch admission, fenced terminal collection, stable-order
  continuation rendering, and exact terminal-result reuse are implemented.
  Generalized restart continuation reconstruction now appends and reuses exact
  ordered tool-results checkpoints under the live turn/run/cancellation fences;
  admitted and pending calls resume, terminal bytes are never re-executed, and
  dispatched-without-terminal calls fail closed. Safe interactive and
  workflow-profile `Auto` provider fallback is implemented. Owner-authorized
  bounded `GetAgentTurn` inspection reconstructs checkpoint, adapter/route,
  ordered tool, selected fallback, per-attempt usage, checked aggregate usage,
  budget and terminal lineage after reopen;
  foreign or mismatched-console requests retain one non-leaking not-found
  projection. `centurion.agent.generalized_turns` is gated by the complete
  executable chat-runtime probes. The aggregate release proof has passed, so
  GAP-009 is closed.
  Their architecture is now fixed by
  [ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md):
  append-only provider-neutral checkpoints, complete pre-dispatch adapter
  snapshots, repeated bounded tool batches, safe `Auto` handoff, one frozen
  global budget, fail-closed ambiguity, and explicit legacy replay. The
  additive authorized inspection schema and golden descriptor fixtures now
  exist. M2 persistence, live-run-fenced typed repositories, generalized
  chat/workflow admission, the accepted-authority handoff compiler, and
  checkpoint-only generalized fallback rendering and workflow-profile routing
  are implemented. Authorized bounded `GetAgentTurn` inspection and fail-closed
  generalized runtime capability readiness are implemented without claiming
  the follow-on `ListAgentTurns`, `WatchAgentTurn`, broader protocol-client, or
  transport-capability-advertisement surfaces. Aggregate release readiness has
  passed and closes GAP-009 without claiming those surfaces.
- **GAP-010** — [ADR-0013](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0013-authority-preserving-console-context-snapshots.md)
  and [ADR-0021](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0021-console-bound-workflow-agent-context.md), with
  migrations 0006 and 0014, implement an authority-preserving console-context slice:
  each `agent.run` freezes compiler/tokenizer versions and entry, byte, and token
  limits; records ordered authoritative console-entry identities and content
  hashes; selects only authorized committed conversation entries through the
  current input; and rehydrates and verifies the source bytes on replay without
  copying transcript content into derived tables. The implemented workflow variant separately freezes exact
  activity-input context, proves its authenticated console-run link, and carries
  no synthetic turn or transcript-entry authority. Still open: generalized typed
  context records carrying trust, sensitivity, source revision, validity, and
  required/optional metadata; model-generated provenance-preserving capsules;
  and the context-selection, compaction, and prompt-injection regression fixtures
  required for full GAP-010 closure.

Other P1/P2 gaps are unstarted in code except GAP-013 (closed: `centurion.v1`
error-detail and pagination messages, idempotent `StartRun`, embedded daemon
ingress, and gap-free cursor-based live following now exist. The follow path
uses in-process post-commit hints when available and a configurable SQLite poll
fallback otherwise. The M4 loopback TCP transport
(`centurion::service::tcp_listener`) now authenticates every call with the
`~/.centurion/token` bearer token and passes its token-derived, non-secret
principal through the shared `run_service`. Migration 0004 supplies the
durable `(principal, request_id)` ledger; matching success and canonical
redacted failure outcomes replay without another mutation, while a changed
operation tuple conflicts. Concurrent TCP mutations are serialized by the
daemon-owned writer queue. The same authenticated adapter now exposes the
additive `ConsoleService` lifecycle, catalog, submit, and replay/follow methods.
The REPL and TUI consume that one contract, reconnect by durable session cursor,
and keep workflow execution and command classification in the daemon. Bounded
console watcher queues, subscribe-before-replay handoff, terminal-safe
rendering, idempotent client retry, capability negotiation, and terminal-mode
restoration have deterministic and pseudo-terminal coverage. The catalog-v8
interaction list/answer adapter now uses the same service and transport path,
with capability negotiation and installed-console coverage. Canonical error
enum values and typed safe details, field-mask projection, stream
keepalive/cursor records, and the artifact common/service schema are frozen,
integrated into generated C++, and covered by golden contract tests. Runtime
canonical-error validation and embedded/loopback adapter mapping are now
implemented. The shipped 29-operation surface also enforces one canonical
semantic table for capability, request/response, input-shape, field-mask,
deadline, pre-commit cancellation, and durable replay/achieved-state behavior.
Shared bounded replay-to-live streams and authorized artifact transfer/staging
are implemented through daemon handlers and the loopback listener.
The secure configuration, vendored gRPC runtime, completion ownership, composed
in-process/Unix/default-off mutual-TLS listeners, and authenticated TLS artifact
and watch streaming have landed. Supported-operation parity is covered;
broader service/client methods and transport-capability advertisement remain
follow-ons. The aggregate transport/release evidence has passed, closing
GAP-013 without claiming those follow-ons)
and GAP-011/GAP-019
(partial, pulled forward by ADR-0003's containerized dev-stack slice: the
`~/.centurion/` configuration/credential-directory layout, its
loopback-endpoint-port precedence resolver — built-in default < config file <
`CENTURION_PORT`, the concrete three-tier subset of the general GAP-011 order
this slice defines — and the daemon-owned SQLite named volume are implemented
in `centurion.config`/`compose.yaml`, with a policy assertion that the
database is never bind-mounted. The M4 slice now reads `~/.centurion/config`
and writes/reads `~/.centurion/token` at runtime (including read-path
permission repair and 64-hex format validation), and
[ADR-0004](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0004-container-namespace-bind.md) resolves the
container-namespace-bind question the dev-stack slice raised. The workspace
tool surface adds the gap's first reload-classified settings: every
`workspace.tools.*` key resolves through the same tiers, validates against the
compiled ceilings, declares whether it is startup-only or snapshotted per
admission, and fails closed with a diagnostic that names at most a declared key
— never a host path, a file's contents, or a rejected value. Still open: the
"system"/"project" configuration tiers of the general GAP-011 order have no
defined path, no setting is classified hot-reloadable yet because the daemon
has no reload path, and secret references are undesigned. The installed bundle
now provides transactional install/update,
immutable release selection, persistent daemon/proxy data, uninstall/purge,
image-provenance checks, and an operator recovery table. The rest of GAP-019's
deployment/upgrade lifecycle — graceful drain, backup-before-upgrade,
compatibility negotiation, rollback limits, certificate rotation, and service
manager integration — remains undesigned).

## P0 contracts

### GAP-001 — Activity effects and reconciliation

Every registered activity and tool declares one effect class:

| Effect class | Meaning | Automatic retry after ambiguous worker loss |
|---|---|---|
| `pure` | No externally observable mutation | Yes |
| `idempotent` | Repeating with the same idempotency key is safe | Yes |
| `reconcilable` | The target can be queried to determine whether the effect occurred | Only after reconciliation |
| `at_most_once` | Repetition may duplicate an irreversible effect | No |
| `unsafe` | No reliable idempotency or reconciliation contract | No; explicit approval required before dispatch |

An activity whose worker disappears after dispatch enters
`reconciliation_required`, not `pending`. Its type-specific reconciler returns:

```text
effect_confirmed(result)
effect_absent
still_unknown(reason)
```

Only `effect_absent` permits another dispatch. `effect_confirmed` records the
discovered result. `still_unknown` pauses for an operator unless policy defines
a safer terminal action.

Late results include the lease generation used by the worker. A result from an
expired generation is accepted only through the activity's late-result policy
and only while no newer generation has committed a result.

#### Closure criteria

- Activity registration requires an effect class and reconciliation policy.
- The database has a durable reconciliation state and attempt generation.
- Fault tests cover process death before dispatch, after dispatch, after effect,
  after result receipt, and after result commit.
- No ambiguous `at_most_once` or `unsafe` activity retries automatically.

### GAP-002 — Workflow-language semantics

The authoritative language is imperative deterministic Lua replay. Graph
preview is a partial traced projection and must label unresolved dynamic
expansion points rather than claim completeness.

Normative initial semantics:

- Every effectful command has an explicit stable ID.
- A child run has one parent command and one frozen workflow definition.
- Cancelling a parent requests cancellation of all non-detached children.
- The initial API does not support detached child workflows.
- Parallel children use a stable item key, bounded concurrency, deterministic
  result ordering, and explicit `fail_fast` or `collect_all` policy.
- Parent completion waits for all owned children to reach terminal states.
- Workflow retries wrap a new activity attempt; activity retry policy owns
  transient execution retries. Lua does not create hidden retry loops.
- Timers and user interactions are durable commands and honor run cancellation.
- External signals are ordered workflow events with stable signal IDs.
- Recursion depth, command count, child count, parallelism, replay time, and wall
  time have operator-owned ceilings.
- Compensation is explicit workflow code over recorded activity results; the
  engine does not imply transaction rollback across external systems.

#### Closure criteria

- Each host function documents input, output, suspension, cancellation,
  idempotency, and replay behavior.
- Parallel and cancellation semantics have state-machine tests.
- Preview output distinguishes known nodes from dynamic expansion points.
- Resource ceilings terminate or pause runaway workflows predictably.

### GAP-003 — Planar integration consistency

Planar owns plan/task/claim state. Centurion owns workflow/activity/session/tool
state. Centurion must not mirror Planar task status as an independently mutable
authority.

Calls that mutate Planar use a durable integration operation:

1. Record an outbox operation with an idempotency key.
2. Dispatch the Planar verb.
3. Query Planar to reconcile ambiguous completion.
4. Record the observed Planar entity state and external acknowledgement.
5. Wake the Centurion workflow.

There is no cross-database atomicity claim. The adapter is a saga and exposes
`pending_sync`, `synchronized`, `conflict`, and `reconciliation_required`.

#### Closure criteria

- A Planar integration specification assigns ownership for every shared concept.
- All mutations have idempotency or reconciliation behavior.
- A crash matrix covers every boundary between outbox write, command execution,
  Planar commit, acknowledgement, and workflow wake-up.
- Conflicting external Planar changes pause rather than being overwritten.

### GAP-004 — Runtime topology

[ADR-0002](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0002-libuv-libcurl-runtime-topology.md) selects libuv as the
cross-platform event backend, a single loop-owned I/O thread, libcurl's
multi-socket API for bounded HTTP streams, a separate serialized SQLite writer,
and a separate bounded blocking/CPU pool. The decision portion of this gap is
closed. The bounded libuv executor and first aggregate libcurl transport are
implemented. Incremental coroutine stream consumption now enforces a byte bound
with curl pause/resume backpressure. Daemon composition now owns the I/O
executor and a fixed-size blocking executor, and the loopback transport rejects
connections when its blocking admission is saturated. For this slice, the
daemon's process-owned serialized `thread_executor` satisfies the SQLite
writer-queue contract: supervisor mutations and loopback `StartRun` jobs are
admitted to that same executor. A dedicated bounded writer-executor abstraction,
writer saturation telemetry, and fully saturated daemon shutdown tests remain
GAP-004 follow-up; loopback listener/connection socket state is now owned by the
existing libuv loop.

The initial daemon uses:

- one coroutine I/O executor abstraction with a selected platform backend;
- one serialized SQLite writer queue and separate read-only connections;
- one bounded blocking pool for operations without native async integration;
- structured task scopes rooted at daemon, listener, run, and activity lifetimes;
- bounded queues with observable saturation and explicit rejection/backpressure;
- no implicit executor migration across an `await` boundary.

The database writer accepts transaction closures or typed store commands; it
does not expose connections across executors. CPU-heavy prompt processing,
compression, and parsing use a bounded CPU/blocking executor rather than the I/O
reactor.

#### Closure criteria

- An ADR selects the first event backend and thread topology.
- Queue sizes and overload behavior are configurable and observable.
- Shutdown ordering is specified and tested with every queue saturated.
- Thread and executor affinity assertions exist in debug builds.

### GAP-005 — Tool isolation

Tool authorization uses granular capabilities rather than a single shell flag:

```text
filesystem.workspace.read
filesystem.workspace.write
process.build
process.test
process.project_script
git.local.read
git.local.write
git.remote.push
network.github
network.package_registry
secret.use:<name>
```

Every process activity declares workspace, executable policy, environment
allowlist, secret references, network policy, CPU/memory/output/time limits, and
process-tree cancellation behavior. Canonical path validation must account for
symlinks and paths created after validation.

[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) accepts the
first narrower slice: an explicitly selected registered workspace exposes only
`filesystem.workspace.read`, and file containment is enforced by
handle-relative opens. It does not close the general isolation contract below.

#### Closure criteria

- A platform sandbox decision is documented for macOS and any supported remote
  deployment target.
- Generated workflows cannot request capabilities above the root run policy.
- Secrets are injected only into the specific activity that is authorized to
  use them and are redacted before persistence.
- Escape, symlink-race, fork-bomb, output-flood, and cancellation tests exist.

### GAP-006 — History rollover and compatibility

Long histories use `continue_as_new`. The workflow emits or the supervisor
requests a rollover at a safe command boundary. A new run starts with a
canonical continuation input and references the previous run; the prior history
remains immutable and queryable.

The compatibility model versions:

- Lua host API;
- workflow definition source;
- command input and result schemas;
- workflow event payloads;
- activity implementations;
- prompt and role schemas.

Workflow code may use explicit version markers to preserve historical branch
behavior after a compatible upgrade. A frozen run never silently executes
changed semantics.

#### Closure criteria

- Replay and storage limits trigger deterministic rollover before exhaustion.
- A continued run preserves root-run observability and budget lineage.
- Upgrade fixtures replay histories from every released compatibility version.
- Operators have a documented repair/terminate path for incompatible or buggy
  frozen workflows.

## P1 contracts

### GAP-007 and GAP-008 — Remote principals and workspaces

Remote authentication maps to a principal. Authorization is expressed through
scopes such as `run.start`, `run.control`, `run.observe`, `transcript.read`,
`interaction.answer`, `artifact.read`, `workspace.use:<id>`, and
`admin.configure`.

A remote run selects a server-side workspace ID, not a client-local path. The
workspace registry owns repository origin, canonical path, allowed principals,
credential references, checkout policy, and artifact-transfer policy.

[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) accepts the
local registered-root, owner-grant, selected-revision, and installed mapping
slice. Remote principal, credential, checkout, and artifact policy remain open.

### GAP-009 — Model-turn ambiguity (closed 2026-08-02)

Persist model requests and turns with explicit states:

```text
prepared → sent → streaming → tool_calls_pending → tool_results_recorded
         → response_complete
         → response_partial
         → response_ambiguous
```

Fallback receives only accepted assistant content and committed tool results.
Partial structured output is discarded unless the response schema explicitly
supports resumable fragments. Capability-registry and prompt-adapter versions
are snapshotted per attempt.

[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) accepts the
first sequential tool-call/result and restart-recovery slice. Canonical logical
call admission, attempt dispatch, generation fencing, terminal commitment, and
retention persistence are implemented. The synchronous daemon-owned filesystem
primitive and its bounded cancellation-aware blocking runtime are also
implemented. Durable dispatch/recovery wiring and exact-result model
continuation now have a reopened-SQLite crash matrix covering each transaction
boundary. The broader fallback/checkpoint architecture is now fixed by
[ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md):
one logical session owns gap-free generalized turns, append-only accepted
checkpoints, complete attempt-adapter snapshots, repeated terminal tool batches,
safe compatible `Auto` handoffs, and one frozen global budget. Dispatch without
terminal evidence remains ambiguous; legacy version-1/version-2 rows acquire no
synthesized authority. The entities, reversible migrations, live-run-fenced
repositories, exact checkpoint admission, response-authority commitment,
generalized admission, owner-authorized inspection, handoff compiler, and
restart fixtures are implemented. Interactive and workflow attempts now also
freeze and revalidate a complete executable adapter snapshot before provider
dispatch,
with corrupt snapshots failing closed. The shared supervisor now advances
the fenced legal turn states, drives repeated model and existing sequential
read-tool continuations under one frozen global ceiling, and commits one terminal
outcome before assistant publication. Ordered generalized tool batches now
validate and admit atomically, execute under frozen policy, and continue only
after all stable-position results are terminal. Interactive restart reuse now
consumes only the current accepted checkpoint and exact durable terminal
results. Safe interactive and workflow-profile `Auto` fallback now crosses only
compatible frozen routes from an accepted handoff under the original global
ceilings. Workflow-agent version 2 freezes `workflow.agent.default` candidates
without consulting console selection and uses the same attempt/checkpoint/tool
lineage. Owner-authorized bounded `GetAgentTurn` inspection and
generalized-runtime readiness gating are implemented, including durable
per-attempt and checked aggregate usage projection. Deterministic fixtures now
cover fragmented repeated tool batches, partial and ambiguous terminal
responses, and deadline stalls. List/watch inspection remains a planned
follow-on. The aggregate release evidence has passed, so GAP-009 is closed
without claiming that follow-on.

Trusted capability provenance follows
[ADR-0017](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0017-sqlite-model-registry-and-discovery-readiness.md).
Centurion seeds versioned exact provider/model entries in SQLite and intersects
them with one successful CLIProxyAPI discovery snapshot; proxy metadata and
unknown models cannot confer capability. Qualification and active-generation
replacement are atomic and serialized. Every admitted attempt freezes endpoint
adapter, registry entry version/generation, discovery snapshot ID, and canonical
qualification hash. A failed refresh keeps prior success for audit but makes new
chat admission unavailable until a later complete success. Capability support
is distinct from the turn's separately frozen tool authorization.

[ADR-0025](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0025-exact-multi-provider-model-trust.md) and
[ADR-0026](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0026-durable-console-model-selection-and-frozen-routing.md)
define the implemented interactive expansion. An exact reviewed 34-identity
manifest exposes five fixture-proven chat identities across OpenAI, Anthropic,
and Antigravity. Per-console Auto or exact pins are durable; admission freezes
selection, qualification lineage, and ordered candidates; and only Auto may
cross identities after a pre-effect availability-class failure. Catalog-v9
commands and the Ctrl-P picker are presentation adapters over the same daemon
selection, catalog, refresh, and watch authority. Workflow-profile handoff now
uses the same frozen generalized runtime without changing this interactive
console-selection contract. Arbitrary new tool classes and runtime readiness
remain separate work.

### GAP-010 — Context correctness

Context records add authority, trust, sensitivity, source revision, validity,
required/optional status, and tokenizer-specific cost. Selection and compaction
are evaluated with regression fixtures that assert required facts are retained
and poisoned or irrelevant content is excluded.

Model-generated capsules retain provenance and are schema-validated. Security
policy clearly separates repository content from runtime instructions.

### GAP-011 — Configuration and secrets

Configuration precedence is:

```text
built-in defaults < system < user < project < invocation
```

Each setting declares whether it is startup-only, hot-reloadable, or snapshotted
per run/activity. Secret values use references and are resolved only at the
authorized activity boundary; snapshots store the reference and version, not
the value.

### GAP-012 — Initial quantitative targets

Targets must be benchmarked and revised, but Phase 0 should set an initial
envelope for:

- maximum concurrent runs and activities;
- default queue capacities;
- maximum event history before continue-as-new;
- event-stream reconnect latency;
- restart recovery time for a defined number of runs;
- maximum prompt, message, log, and artifact-inline sizes;
- SQLite database/WAL warning thresholds;
- graceful-shutdown deadline;
- default model retry, failover, and token ceilings.

### GAP-013 — Protobuf completeness (closed 2026-08-02)

The `centurion.v1` contract adds a canonical error detail model, pagination,
field masks, deadline/cancellation rules, API-capability negotiation, message
size limits, artifact streaming, authentication metadata, watch keepalives, and
resumable backpressure errors. Direct embedded calls use the same asynchronous
service contract with an optional synchronous CLI convenience wrapper.

[ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
now fixes the complete design: one daemon application authority and canonical
per-operation semantics; bounded subscribe-before-replay streams; authorized,
generation-fenced artifact upload/download; owner-only local Unix gRPC;
default-off TLS 1.3 mutual authentication with exact leaf-fingerprint principal
mapping; restart-bound validated service configuration; bounded gRPC completion
ownership; and the pinned gRPC C++ 1.82.1 archive. The dependent additive
canonical errors, typed details, bounded stream keepalive/cursor records,
generalized-turn inspection, and `ArtifactService` descriptors plus golden
compatibility fixtures now exist. Runtime artifact transfer, loopback routing,
and artifact capability/readiness evidence are implemented. The secure
configuration, dependency, completion runtime, and authenticated gRPC listeners
are also implemented. Their supported operation sets now share a
malformed-input, authorization, deadline/cancellation, request-replay,
reconnect, message-limit, and bounded-stream parity corpus. Service methods and
clients beyond that supported set, transport-capability advertisement, and
broader methods are not implemented. Those methods and
transport-capability advertisement are follow-ons outside this closing slice.
The aggregate transport/release evidence has passed and closes GAP-013 without
claiming them.

ADR-0019 fixes additive interaction-service evolution, selected-console
authorization, bounded pages and answers, capability gating, and old-client
compatibility for that slice. The Protobuf messages and field numbers,
generated C++ schema integration, and golden compatibility fixtures have
landed. Repositories, migration, frozen Lua production/replay, recovery, typed
service, loopback transport dispatch, and catalog-v8 console execution have
also landed. Canonical authorization error codes, typed details, field-mask
projection, keepalive/cursor, and artifact wire records are frozen. Their
canonical-error validation and embedded/loopback mapping semantics are
implemented. Shipped embedded/loopback field-mask, deadline, cancellation,
idempotency, and achieved-state semantics are implemented. Bounded shared
streams and artifact transfer are implemented on that plane. The gRPC runtime,
secure configuration, and composed in-process, Unix, and default-off mutual-TLS
listeners are implemented, with artifact and watch streaming additionally
served by the authenticated TLS adapter. The artifact fault corpus now covers
zero, chunk/total boundary, binary, cancellation/resume, digest, and non-leaking
authorization behavior. Missing service/client methods and capability
advertisement remain planned follow-ons. The aggregate release evidence has
passed, so GAP-013 is closed without claiming those follow-ons.

The additive `model.proto` catalog, explanation, current-selection,
revision-fenced mutation, and durable catalog-watch messages are also
implemented through the authenticated loopback service. Their bounded pages,
opaque continuations, durable revision cursors, cancellation, capability
negotiation, REPL commands, and TUI picker/watch consumer cover this model
slice. Separately, canonical error enum values and typed safe details,
field-mask projection, stream keepalive/cursor records, and the artifact
common/service schema are frozen, generated, and golden-tested. Canonical-error
domain/runtime mapping, retryability, and credential classification are
implemented through the embedded/loopback seam. Shipped operation-level
field-mask/deadline/cancellation/idempotency behavior is also implemented:
each operation's declared capability key is bound to the advertised health
surface at the dispatch boundary, its declared idempotency class is enforced
against the parsed request, durable server streams carry their declared
long-lived deadline rather than the unary default, and all four loopback server
streams terminate queue backpressure with canonical `resource_exhausted` plus
a typed `StreamCursorDetail` last-safe cursor. Shared bounded replay-to-live
behavior and authorized artifact transfer/staging are implemented on the
daemon/loopback plane. The authenticated gRPC listeners, secure configuration,
vendored gRPC runtime, and TLS artifact/watch streaming are implemented, and
the supported adapter operations have normalized negative/replay/reconnect and
bounded-stream parity coverage. Missing service/client methods and
transport-capability advertisement remain planned follow-ons. The aggregate
transport/release evidence has passed, so GAP-013 is closed without claiming
those follow-ons.

### GAP-014 — SQLite operations

Specify and test single-daemon locking, disk-full behavior, busy timeout,
corruption detection, WAL thresholds, online backup, checkpointing, incremental
vacuum, partial migration recovery, and restore validation. A failed maintenance
operation is observable and cannot silently delete live-run provenance.

### GAP-015 — Deterministic test harness

Provide a virtual clock, deterministic executor, fake activity worker,
scriptable CLIProxyAPI, transaction-boundary fault injector, state-machine
property tests, replay-history fuzzer, Protobuf/Lua fuzz targets, migration
fixtures, and an invariant checker.

The central property is:

> At every injected crash point, recovery reaches the same terminal result or a
> classified safe waiting state, and no committed effect executes twice.

## P2 contracts

### Scheduling and triggers

Keep schedules separate from task/activity executions. Future schedule types
include once, cron, interval, webhook, repository event, Planar event, and file
change. Each schedule defines overlap, missed-run, coalescing, enable/disable,
and history policy.

### External observability

SQLite remains the durable audit source while OpenTelemetry traces,
Prometheus-compatible metrics, health/readiness, saturation, WAL, stuck-run,
model-health, and failover signals support remote operations and alerting.

### Deployment and upgrades

Define configuration/data directories, service-manager integration, graceful
drain, schema and protocol compatibility checks, backup-before-upgrade, rollback
limits, certificate rotation, and operator recovery runbooks.

The first packaging slice has landed as the containerized development stack
([ADR-0003](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0003-containerized-dev-stack-topology.md), accepted): a Linux
container build of `centuriond` joins `compose.yaml`, the database lives in a
daemon-owned named volume with a policy assertion that it is never bind-mounted,
`~/.centurion/` is the host configuration/credential directory bind-mounted
read-write into the container, and its loopback-endpoint-port discovery mechanism —
built-in default < config file < environment, pulling the configuration
precedence decision forward from this gap and GAP-011 — is implemented and
shared between the daemon and CLI. M4 is complete: the host CLI reaches the
daemon over the authenticated loopback TCP transport, while the daemon reads
`~/.centurion/config` and creates or reads the owner-only
`~/.centurion/token`. Accepted
[ADR-0006](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0006-container-runtime-identity.md) additionally maps the Linux
host identity, uses an unprivileged macOS fallback, and keeps the steady-state
daemon non-root after narrowly bounded volume initialization.

The per-user installed bundle adds transactional immutable releases, a stable
launcher path, persistent daemon and CLIProxyAPI state, explicit host-port
overrides, image-provenance verification, update/reinstall recovery, and
uninstall with separately confirmed data purge. These are implemented slices,
not closure of GAP-019: graceful drain, backup-before-upgrade, schema/protocol
compatibility negotiation, rollback limits, certificate rotation, and service
manager integration remain open.

## Walking-skeleton delivery plan

The first implementation sequence is intentionally narrower than the complete
MVP described in the original roadmap:

1. **Durable kernel:** embedded Protobuf call → frozen Lua → fake durable
   activity → crash/restart → completed event stream.
2. **One model activity:** one role profile → CLIProxyAPI → persisted prompt,
   messages, usage, and structured result.
3. **One tool turn:** read-only idempotent tool → durable result → restart → model
   continuation without repeated execution.
4. **Sequential coding loop:** coder → gates → reviewer → bounded verdict route.
5. **Remote control plane:** authenticated TLS client → remote daemon → cursor-
   resumable event stream over a registered remote workspace.
6. **Cross-model failover:** preferred attempt rate limited → portable checkpoint
   → compatible fallback attempt.

Each skeleton is independently demonstrable, fault-tested, and releasable to
development users before the next begins.

## Closure process

- P0 gaps become ADRs and normative technical/data-model language before Phase 1
  public APIs are finalized.
- P1 gaps become milestone acceptance criteria before the sequential MVP exits.
- P2 gaps remain visible roadmap work and receive compatibility hooks where
  needed.
- Closing a gap updates this register with links to its ADR, specification
  section, migrations, and tests.
