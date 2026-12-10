# Centurion Implementation Roadmap

## Status

**Superseded 2026-12-05 by [direction.md](../direction.md). Historical; not authoritative.**

The library-consumption independent-consumer slice now reaches the public
extension contract from outside this repository. `runtime_configuration::extensions_`
([ADR-0052](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0052-host-composed-extension-runtime.md)) lets a host compose an
`extension::registry` it owns into the runtime's activity dispatch and its
contract-resolving `lua-5.5-v3` surface, narrowing the activity worker's claim
filter to exactly the contracts that host can resolve; with the field unset the
stock daemon composes byte-for-byte what it always did, and no older Lua surface
changes meaning. `tests/source_consumer/extension_fixture/` proves the happy path
of scenario 2687 end to end from a build with no runtime access to this
checkout: a thin host on public targets registering its own
`extension::activity_handler`, and a separate caller process linking only
`centurion::client` that starts a published bundle and validates a result only
that handler produces. Reconnect, cancellation, crash recovery, liveness holds
and validated result evidence are now built too (task 6478): `tests/consumer/`
drives all four through `centurion::client` against a real owner-only Unix
listener and a real runtime composed with a consumer-owned registry, in-tree, so
the regression guard on each does not depend on a scenario that rebuilds
Centurion. Four consumer-surface gaps remain, all recorded in
[library-consumption.md](library-consumption.md): bundle installation still
requires `centurion::store` *in a consumer's own host process* (task 6723) —
though a consumer that ships no C++ at all no longer needs one, because the
stock daemon installs bundles from a configured directory at startup
([ADR-0055](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0055-configured-bundle-directory.md), task 6718); the owner-only Unix listener still
cannot be started without the loopback TCP adapter; a bundle-admitted run still
cannot be ANSWERED through any transport, because `AnswerInteraction` requires a
selected console session (it can now be cancelled, paused and resumed by its
admitting principal — [ADR-0057](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0057-bundle-admitted-run-control.md), task
6576); and a run's terminal failure reason reaches
no client surface at all, because the committed payload spells the code the
store's way while the wire message expects the Protobuf enum name.

The library-consumption configuration slice now resolves closed selected-profile
and invocation settings at the public runtime boundary, records redacted
provenance and a stable fingerprint, and freezes its canonical policy and
resource ceiling for every RunService adapter (embedded, in-process, Unix, TLS,
and loopback TCP) and console-originated workflow admission. Store admission
rejects incomplete, forged, or unbound policy/budget snapshots before it can
create a resource budget.
Durable reservation settlement and recovery remain tracked by ADR-0043.
The library-consumption extension slice now persists an activity's frozen
implementation contract as an immutable `activity_contracts` row referenced by a
nullable `activities.contract_id`, under migration 0024 and
[ADR-0044](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0044-persisted-activity-contract-references.md). A worker claims
only pinned activities whose contract it resolves exactly, so a missing
implementation blocks its own work without being claimed, dispatched, or failed
while unrelated compatible runs proceed, and blocked contracts are inspectable
without dispatch. Activity rows written before this migration carry no reference
and keep their legacy builtin meaning. The Lua host's `durable_v3` compatibility
surface (`lua-5.5-v3`) now resolves a scheduled activity's effect class and
pinned contract row from `centurion.extension`'s registered, authorized
descriptors, refusing an unknown or unauthorized contract before scheduling;
every earlier surface keeps emitting the legacy `pure`, contract-less command
unchanged, and a replayed `durable_v3` command trusts the row already recorded
for it rather than re-resolving against a possibly-changed live registry.
That slice now also publishes fenced durable effect evidence under migration
0025 and [ADR-0045](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0045-fenced-durable-extension-evidence.md). A handler
commits an intent before it starts an effect, checkpoints typed process
identity, and records terminal evidence; publication is idempotent on identity
and content and refuses changed content. An obsolete generation cannot admit an
intent, a checkpoint, or terminal success, while late evidence is still recorded
as documentary and does not revive eligibility. Because a missing intent is the
only proof of absence, a crash in the process-start window reports ambiguity
rather than absence, and staged output is reclaimed by reference rather than by
age. Reconcilers read a value-typed evidence view with no database handle.

That evidence is now consumed by the durable workers themselves, which completes
the library-consumption extension milestone. Recovery classifies an expiring
attempt from its committed records instead of from `dispatch_state` and the
frozen effect class alone: an outcome proven under a live fence parks the
activity for acceptance rather than repeating an effect whose result is already
known -- including for an `idempotent` contract, where the effect class alone
would have handed the work straight back to a worker -- and an admitted intent
contradicts `not_dispatched`, so it can no longer grant a retry. A proven
outcome is then accepted exactly once, fenced on the parked status and on the
owning run's cancellation generation, settling the attempt's retained
`uncertain` reservation in the same transaction so a retry can neither reset the
run budget nor spend the same capacity twice. Documentary proof is refused at the
durable boundary as well as in the reconciler, so a report from an obsolete fence
documents a prior effect without reviving eligibility or overwriting a terminal
outcome. A worker losing the right to commit its result now documents the
attempt's outcome before unwinding, and claims terminality only for a handler
that actually reached success; a handler that admitted an effect and then failed
parks the activity as unresolved instead of asserting a terminal failure the
runtime cannot prove. ADR-0045 deliberately left the source of `start_token`
unbuilt; it is now the kernel's own process start marker, read through
`/proc` on Linux and `proc_pidinfo` on macOS with no added dependency, and a host
that cannot obtain a trustworthy one records that fact rather than substituting a
weaker token, so ownership stays `unknown` instead of being falsely proven.
Evidence staging is swept by reference at startup, with the store answering the
reference question and the service owning the deletion.

Review of that slice found four rules ADR-0045 had left underspecified, and
[ADR-0046](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0046-effect-evidence-admission-and-outcome-identity.md) now
supersedes it while carrying its core forward. A terminal record's content *is*
the activity result, bare, so a drained host and a host allowed to finish commit
the same durable result instead of differing by an envelope. An unadmitted
outcome parks by effect class rather than by how the host stopped, so a `pure` or
`idempotent` activity whose handler failed retryably is retried exactly as an
expired lease would have retried it, instead of parking forever. Presented proof
is scoped to a `resolved` attempt and prefers an `admitted` record, so an earlier
documentary report cannot mask genuine proof published later. A terminal activity
status is obsolete for admission whatever the generations say, closing the direct
`cancel` path where a late handler could still be told a brand-new effect was
authorized; and an attempt admits at most one operation, so a second operation's
unaccounted effect cannot hide behind the first's terminal evidence.

The library-consumption client milestone now opens with generic non-console
workflow admission under migrations 0026-0027 and
[ADR-0047](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0047-host-installed-bundle-admission.md). A host process installs
immutable `workflow_bundles` rows through `store::bundle_repository::install` —
registration is deliberately not a wire operation, so a transport credential
cannot install Lua into the execution authority — and `RunService.StartBundleRun`
admits a start by `name@version` behind the `centurion.workflow.bundles`
capability key, with `ListWorkflowBundles` enumerating only what the calling
principal may start. Reinstalling an identical bundle is idempotent on definition
content rather than on a minted identifier, so a host restart converges; changing
a bundle's contract, authorized principals, or implementation requires a new
version rather than an edit.

That slice also closes an ownership hole the prior non-console path carried. A
run created without a console was claimed by no console and therefore had no
owner, so any authenticated principal could read it; `bundle_run_admissions` now
records the admitting principal and `authorize_run_lineage` projects another
principal's non-console run as the same non-leaking not-found an absent run
gives. Schema triggers make a bundle admission and a console link mutually
exclusive in both directions, so admission without a console session is a durable
property of the run rather than of the code path that created it, and caller
input may not carry a reserved `centurion.`-prefixed or `console_session_id` key
at any depth. An unknown bundle and an unauthorized principal produce the
byte-identical refusal, so a start is never an existence oracle. Every
deterministic refusal commits a `failed` ledger row and replays verbatim, while a
transient refusal commits nothing — the rule the on-demand host's
accepting-to-draining boundary depends on, since a durable refusal there would
lose the submission instead of allowing it to be retried under the same identity.
Migration 0027 makes the authorization half structural as well: an admission must
name a principal the frozen bundle's authorized set contains, so a direct store
call cannot record an admission `start_bundle_run` would have refused. The bundle
*start* surface is armed on the owner-only Unix listener; the loopback TCP,
in-process, and TLS transports resolve its capability key to `nullopt` and refuse
it. Bundle *ownership* on the run read surface is separate and is enforced on
every transport that serves `GetRun`, `WatchRun`, or `FollowRun`, including the
ones that arm no bundle method — a transport that cannot create a bundle run can
still read one out of the same database.

The protocol client is now extracted (task 6471). `centurion::client`
(`src/lib/client/`) is a public target with typed readiness/start/get/watch/
cancel/interaction operations over the owner-only Unix gRPC transport, using
`centurion.v1.RunService`/`InteractionService`'s existing canonical semantics
unchanged. It links no daemon execution component, and
`cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule enforces that
structurally at every configure — `tests/architecture`'s `client-to-store`/
`-workflow`/`-model`/`-activity` cases prove the guard actually fires. Since the
Unix listener served only `StartRun`/`GetRun`/`WatchRun` plus the bundle and
console surfaces, `CancelRun` is now armed there too (transport exposure only,
its existing selected-console-lineage semantics unchanged); `InteractionService`
remains unregistered on that listener, so `answer_interaction` reports that
absence as a fast, classified `unimplemented` rather than guessing from the
proto declaration or hanging on an unarmed-but-registered method. `tests/client`
drives all of this against a real listener, covering scenarios 2662-2665's
non-console happy path, empty input, unknown/unauthorized-bundle and
spoofed-authority refusals, and lost-acknowledgement replay/conflict identity
through the client. Cancelling or answering an interaction for a bundle-admitted
(console-less) run remains out of reach through any transport today — that gap
is unchanged by this task and is called out as residual risk, not silently
closed.

The bundle lifecycle is now built, under migration 0028 and
[ADR-0048](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0048-bundle-admission-lifecycle.md). `workflow_bundles` rows stay
immutable, so everything decided after installation lives in a separate mutable
`workflow_bundle_lifecycle` row per version: `installed`, `published`, or
`retired`. `store::bundle_repository::publish`/`retire`/`uninstall` are the only
writers and, like installation, are host-process capabilities no RPC reaches. A
partial unique index makes at most one published version per name structural, so
an upgrade's demote-and-promote commits atomically and a reader never sees two
selections or none; rollback is publication of an older version rather than a
reversal, and it touches no installed row, definition, admission, or run.
Retirement is terminal at the schema and is not a deletion: a withdrawn version
keeps every run it admitted, with its frozen source, contract, and owner, and a
schema trigger refuses any *new* admission naming it — failing closed on a
missing lifecycle row too. `start_bundle_run` refuses a withdrawn version earlier
with the byte-identical non-leaking `not_found` an unknown bundle gives, and
commits it durably like every other deterministic refusal — but only for an
identity that has not already succeeded. Withdrawal is the first admission
predicate that reads mutable state, so a completed start replays ahead of it,
carrying the bundle that admitted the run rather than the one published now:
withdrawal narrows new admission and never re-decides a committed one.
`uninstall` retires every version of a name in one set-based update, draining
admission while deleting nothing; an empty catalog is a valid catalog.
`ListWorkflowBundles` excludes retired versions inside the query and reports the
selection through an appended `WorkflowBundle.published` field, and an appended
`StartBundleRunRequest.use_published_version` lets a start take the selection
instead of naming a version. The capability probe now covers the lifecycle slice
too, so a database migrated to 0027 reports the surface unsupported rather than
advertising it and refusing every call.

The on-demand shared host now has its startup half, under
[ADR-0049](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0049-on-demand-shared-host-ownership.md) and `centurion::host`
(`src/lib/host/`). One startup owner per canonical protocol/state identity holds a
kernel-owned `flock` for its whole process lifetime, so exclusivity is decided by
a single syscall — there is no window in which two callers both believe they may
start — and a crashed owner frees the identity with no sweep and no timeout. The
configuration fingerprint is checked but does not partition the identity, so two
profiles over one database therefore contend and the loser is refused rather than
both starting.
Readiness is published only after the owner's launcher reports the host serving,
into an atomically renamed owner-only endpoint record carrying the identity, the
socket target, a per-instance identifier, the catalog digest, and the owner's
process claim as `extension::attest_process_start` produced it. A host that
cannot attest itself publishes **no** typed identity at all, exactly as
`evidence_publisher::publish_process_start` does, so
`classify_process_ownership` answers `unknown` rather than comparing two
substituted placeholders and concluding `owned`.

Stale-endpoint recovery follows from that: reclaiming a published endpoint
requires holding the lock, which a live host is holding, so pid evidence can veto
a reclamation but never authorize one — a recycled pid cannot displace a running
host, and an owner that could never be attested is still recoverable rather than
deadlocked. Holding the lock while the recorded process is *provably* still alive
is a contradiction, so it fails closed as `indeterminate_owner` instead of
displacing a measurably live process. The bounded readiness deadline binds
waiters only; an overrunning owner is never abandoned, because releasing the lock
while a half-initialized runtime holds the database is precisely how a second
host gets started. "Another caller can recover" is therefore a property of
publishing last: a failed launch releases ownership having published nothing. A
live host whose profile or catalog a caller does not accept is reported and left
running, never displaced. Idle retirement (task 6475) is now built
([ADR-0050](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0050-host-retirement-and-admission-drain-serialization.md)) and
`host::lifecycle_state` is load-bearing rather than vocabulary. Admission is
serialized against draining by a lease the durable write holds — not by a flag a
caller reads — so a submission at the boundary is either durably committed or
refused transiently and retryable under the same request identity; the
`StartBundleRun` refusal sits after `replay_start`, so a start that already
committed still replays while its host drains. Retirement is a conjunction in
which runnable work, unresolved reconciliation, an armed retry timer, and any
integration liveness hold each defer it and the configured grace is checked last,
so a zero grace still retires only after safe idle; a run waiting on a pending
retry is covered by the runnable-work conjunct, because retry timers are per
activity and `run_status::waiting_retry` is written by no production path. Durably
parked interactions and passive watchers retain nothing, and evidence is read from
`non_terminal_runs` so completed history cannot keep a host alive. `retire_host`
owns the session by value, which makes ADR-0049's retract-before-release ordering
structural rather than conventional, and its report now records only the steps
that ran and accumulates every failure. Bounded shutdown (task 6476) is now built
too ([ADR-0051](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0051-bounded-shutdown-and-the-independent-force-deadline.md)).
The durable writes that take no admission lease are bounded by a *second* lease
class rather than by reading the first one more strongly: `admission_gate::admit`
is a decision and stays at the durable boundary, while `enter_write` is only a
wait and is taken at the transport edge for the whole of every mutating call, so
an in-flight run-cancellation or console commit is waited for and one that had not
started is refused transiently. Coverage is the five mutating methods the Unix
listener serves plus the seventeen the loopback TCP listener serves, which
include run pause/resume and interaction answers — durable writes reachable
through no other transport. Its gated set is *computed* from
`rpc_semantics(operation).mutating_`, the same bit that routes a call to the
serialized writer queue, so a mutation added later is leased by construction
rather than by remembering to extend a list. Bundle installs remain a host-side
call no transport probe reaches, and are named as a gap with its remedy in
ADR-0051. `drain_for` bounds the wait and, on a timeout,
stops and clears nothing; `shutdown_host` *derives* its outcome from that drain
rather than assigning one, so bounded termination cannot claim success. The
process deadline belongs to a watchdog that is independent by construction — its
own thread, its own mutex, and no reference to anything destructible — so it fires
while a non-yielding native handler still holds the runtime executor, and it ends
the process rather than a handler. A forced shutdown retracts its endpoint record
and then deliberately does not stop serving, terminate, or release the `flock`,
leaking the session so the kernel frees the claim and the still-bound socket
together. Cancellation moves the authoritative fence *before* the drain, so a
handler that outlives the shutdown can admit no new effect, while the evidence of
what already ran is still recorded and visible for reconciliation; the separate
acceptance fence is what refuses the late response, so the cancelled run keeps its
terminal outcome. ADR-0050's un-rechecked window is closed
by re-observing durable evidence after the drain and reporting what is left —
including the roots of the interrupted forest, so descendants are accounted for
from durable state rather than from a live process's own bookkeeping — rather than
by making a one-way state machine two-way. Reading `durable_timers` for the
pending-retry set is deliberately still open (task 6700-series follow-up): the
retention *outcome* is already correct through the runnable-work conjunct, and
observing it directly needs a new `store` query that belongs with the idle
decision rather than with the shutdown sequence.

Until M6 all of that was *built* and nothing composed it, which this paragraph
previously did not say. `centurion::host` appeared in no `target_link_libraries`
outside `tests/`, the daemon supplied no `service::admission_probe`, and because
an empty `std::function` probe permits everything by definition the shipped
`centuriond` was uniformly ungated rather than subtly wrong: it never drained,
never retired, and never armed a force deadline. The composition edge now exists
([ADR-0053](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0053-daemon-composed-host-lifecycle.md), task 6740), and a
workflow can now take a hold of its own
([ADR-0054](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0054-journaled-lua-liveness-holds.md), task 6739): `lua-5.5-v4`
adds `workflow.hold`/`workflow.release` as **journaled decisions** rather than
host functions, because the evaluator re-executes the whole script on every
evaluation while `liveness_registry` counts rather than deduplicates, so a direct
acquire would leak one hold per replay and the host would never retire. Live holds
are derived by folding each non-terminal run's journal immediately before every
retirement decision and before admission opens — one computation that serves as
both the steady state and post-restart recovery, and that releases a hold at run
termination by the run leaving the non-terminal set, covering completion, failure,
cancellation, nondeterminism and a crash with one rule.
`src/cmd/daemon/lifecycle.cppm` carries the first production link edge to
`centurion::host`, constructs and owns the gate, the liveness registry and the
force-deadline watchdog, and hands the runtime a share of the registry plus two
erased probes. A continuous `centuriond` serving the owner-only local socket now
wins its identity through `acquire_host`, opens admission only once every
required hold is re-established, re-takes `classify_retirement` over
`observe_retirement_evidence` on every poll, and ends through `shutdown_host`
with the watchdog retained past the call that armed it. The site is
`src/cmd/daemon` and not `src/lib/runtime` because the watchdog ends the
*process* and the `flock` names this pid: `centurion::runtime` therefore keeps a
link closure free of `centurion::host`, enforced at configure time with three
positive controls. `bootstrap_options::idle_retirement_ms_`, which
`acquire_host` previously read nowhere, is now both the published and the applied
policy — the loop takes its grace from the record on disk, so the two cannot
drift. Two steady-state changes an operator can observe come with it. Two daemons over
one database no longer both start: the loser joins and exits 0 when it agrees on
the profile fingerprint, and is refused `incompatible` and exits 1 when it does
not. And a fully idle daemon, which previously issued no durable queries at all,
now runs two per poll interval forever, one of them scaling with the number of
live runs, because an idle host cannot discover that it is idle without asking;
the cadence is one second by default and an explicit stop is not bounded by it.
The idle grace an operator gets is now the one they configured (task 6741).
`runtime_configuration::{profile,invocation}_configuration_` -- the two spans
`runtime_policy::resolve_configuration` reads, which no composition in the tree
populated -- are populated at the daemon's invocation edge from the same
GAP-011 tiers every other daemon key resolves through: the `~/.centurion/config`
file maps onto the policy's *profile* tier, the `CENTURION_IDLE_GRACE`
environment variable and any future flag onto its *invocation* tier, and an
unset key emits no entry at all, so "not configured" stays distinguishable from
"configured to the default". The key is the policy's existing closed
`idle_grace`, not a second spelling of it. A consequence worth stating: the
effective-configuration fingerprint carried by the host identity was a constant
over compiled defaults in every stock daemon ever started and is now genuinely
variable, which makes the `incompatible` exit above reachable rather than
latent -- two daemons over one database whose configured graces differ contend
for one lock and the loser is refused with exit 1 instead of joining.

All four composed transports now carry both probes and lease every durable
mutation they serve -- task 6743 finished the set `unix_listener` (6740) and
`tcp_listener` (6742) began -- and a half-wired pair is refused both at each
listener's construction and at `engine::initialize`, before any startup phase
runs. Two things in this area remain open and are named rather than implied:
bundle installation is a host-side call (ADR-0047) that no transport probe can
reach, so its remedy is host-side and stays a named ADR-0051 gap; and the poll
interval is still compiled rather than operator-configurable (task 6799 -- it is
not one of the eleven keys `runtime_policy` declares closed, so exposing it is a
decision about that closed set rather than one more schema entry).

Draft execution sequence for the product described in
[product-spec.md](product-spec.md), [tech-spec.md](tech-spec.md), and
[data-model.md](data-model.md). Milestones are ordered to prove the durability
model before adding expensive model-driven behavior.

The closing-contract milestone has accepted
[ADR-0031](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md)
and
[ADR-0032](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
and indexed both decisions. This satisfies the architecture prerequisite for
later generalized-turn and complete-service-plane work. The additive common,
generalized-turn inspection, and artifact-transfer wire schemas plus golden
descriptor compatibility fixtures have now landed. The bounded M2/M3
persistence, runtime supervision, capability probes, and owner-authorized
`GetAgentTurn` consumer described below are also delivered. Shared bounded
streams and owner-authorized artifact bytes are delivered through daemon
handlers and the loopback listener. The gRPC source is vendored and the daemon
now composes and hosts the in-process, owner-only Unix, and default-off
mutual-TLS listeners from the frozen snapshot behind readiness, with packaging
that gives a deployed daemon a persistent, owner-only runtime-directory named
volume for the Unix socket and a `centuriond --healthcheck` probe over the
composed listeners. A protocol-only CLI run client now selects Unix or mutual-
TLS gRPC from a closed endpoint profile, applies bounded deadlines and
cancellation, and resumes watches from the last accepted durable cursor. It
carries no client-side artifact or capability-negotiation surface — artifact
transfer is served by the daemon alone — and REPL/TUI are available only under
explicit loopback profiles because the gRPC listeners do not expose the
ConsoleService unary surface.
Generalized-turn list/watch operations, service-method parity beyond the
supported gRPC operation sets, and transport-capability advertisement remain
explicit follow-ons outside this closing slice. Aggregate release proof was the
final closure gate; it has now passed.
The supported in-process, Unix, and TLS operation sets now pass a shared
malformed-input, authorization, deadline/cancellation, request-replay,
reconnect, message-limit, and bounded-stream corpus. Artifact transfer now has
explicit zero/boundary/binary, cancellation/resume, digest, and non-leaking
authorization fault coverage, and the deterministic provider simulator covers
fragmented repeated tool calls, partial/ambiguous responses, and deadline
stalls. GAP-009 and GAP-013 are closed; the broader follow-ons remain roadmap
work.
The canonical service-error runtime seam now maps every declared
code, supplies deterministic retryability, rejects unbounded or non-allowlisted
metadata and typed details, preserves non-leaking not-found authorization, and
reports missing or invalid credentials as unauthenticated through embedded and
loopback adapters. The shipped embedded/loopback surface now also uses one
29-operation semantic table for capability gates, request/response ceilings,
canonical unknown-field/UTF-8/enum validation, field-mask policy, default and
maximum deadlines, pre-commit cancellation, and durable replay/achieved-state
classification. Existing mutation repositories remain the authority for exact
ledger replay and achieved-state results; a post-commit cancellation cannot
replace their committed outcome. The implemented gRPC listeners use the same
semantic table; the remaining transport work is missing service-method/client
coverage and capability advertisement, not normalized parity for the operation
sets already exposed. The
reversible migration-0016 persistence slice has now landed:
logical turns, append-only checkpoints, immutable attempt-adapter snapshots,
versioned legacy-compatible attempt/tool lineage, immutable artifact metadata
and upload staging, and redacted RPC audit classifications. The typed logical
turn repository now admits turns with their initial checkpoint atomically,
appends digest-validated checkpoints, freezes each generalized model attempt
with its immutable adapter snapshot, enforces generation-fenced transitions
and single-assignment terminal outcomes, and reconstructs owner-authorized
aggregates after reopen. Checkpoint admission now enforces closed versioned
payload schemas and binds embedded predecessor, ordered reference, accepted-row,
and remaining-budget authority exactly to the normalized durable facts. It now
also compiles deterministic provider-neutral
handoffs exclusively from digest-validated committed context, accepted
transcript entries, terminal generalized tool results, authorized artifact
references, response-schema provenance, and remaining budgets, while excluding
provider-private and nonterminal state. Follow-on migration 0019 now persists
the exact bounded canonical response schema in version-2 adapter snapshots;
freeze, restart reconstruction, and closed version-2 handoff validation bind
those bytes to a recomputed SHA-256, while pre-migration digest-only snapshots
remain explicitly legacy and cannot acquire synthetic generalized authority.
Migration 0020 preserves the shipped migration-0016 checksum while adding
workflow-profile routing and exact canonical adapter-manifest,
tool-presentation, and identity-digest authority. Reopen recomputes every
adapter, capability, tool, schema, and identity digest before dispatch.
Shared interactive/workflow generalized execution supervision now advances the durable fenced
legal states through repeated model and existing sequential read-tool
continuations, applies frozen global ceilings before dispatch, commits exactly
one terminal outcome, and permits assistant publication only after
`response_complete`. The supervisor commits `model_streaming` immediately after
the frozen attempt and durable dispatch fact, before provider I/O; corrupt
pre-dispatch adapter state closes the undispatched attempt, turn, and session
without a provider request. ADR-0033 adds the legal
`model_streaming -> model_pending` retry/repair/failover boundary, so every new
attempt is pending before its dispatch fact and streaming only afterward.
Authorized post-restart inspection includes bounded per-attempt durable usage
and one checked aggregate projection. Generalized ordered tool-batch admission, fenced
terminal collection, and stable-order continuation rendering are implemented.
Restart continuation reconstruction now commits an exact
provider-neutral tool-results checkpoint for every complete batch and rebuilds
the next provider request only from the current checkpoint's accepted ordered
calls and byte-exact terminal results. Admission/pending recovery, committed
result reuse, and fail-closed ambiguous dispatch have process-loss coverage.
Interactive and workflow-profile `Auto` execution now commits a provider-neutral handoff before
crossing to the next compatible frozen route after quota exhaustion, a long
rate limit, unavailability, or proven pre-effect transport failure. The
successor request renders only from that accepted checkpoint, while pins and
unsafe or ambiguous failures remain fail-closed. Same-route retry/repair and
cross-route execution share the original global ceilings. Workflow-agent
version 2 freezes exact `workflow.agent.default` candidates and generation
provenance without reading console selection, then uses the same adapter,
checkpoint, tool, handoff, cancellation, result-publication, and global-budget
path; version 1 remains unchanged. Confined artifact filesystem publication and
startup staging reconciliation — committed-offset resume across a restart,
uncommitted-trailing-byte truncation, generation-fenced completion of the
rename/transaction crash window, and generation-fenced TTL expiry, all
fail-closed on missing or ambiguous evidence and never deleting a published or
audit-held artifact — are now implemented (ADR-0032). Redacted RPC
authorization/termination audit-evidence production (the append-only
`rpc_audit_entries` write surface and its redacting recorder) is now wired into
the currently delivered canonical dispatch boundaries, including call-scoped
terminal evidence for the TLS artifact and watch streams. Service/client
methods beyond the supported gRPC operation sets remain deferred. The
artifact health/readiness projections are also implemented: every new artifact
capability advertises its readiness through the daemon-wide capability probe,
and the confined artifact roots' permissions/path-shape precondition fails
startup closed before readiness. Owner-authorized `GetAgentTurn`
inspection now reconstructs bounded redacted turn, checkpoint, frozen
attempt/adapter/route, ordered tool, selected fallback, budget, run-cursor, and
terminal lineage after reopen. The canonical
`centurion.agent.generalized_turns` capability is advertised only while every
executable chat-runtime prerequisite probe succeeds. Artifact and bounded-stream
readiness are delivered on the daemon/loopback plane. The daemon now also
composes and hosts the ADR-0032 gRPC listeners from the frozen service-plane
snapshot — the in-process transport always, the owner-only Unix listener when
its local policy is enabled, and the remote mutual-TLS listener only when remote
admission is opted into — and the packaged stack gives a deployed daemon a
persistent, owner-only runtime-directory named volume for the Unix socket plus a
`centuriond --healthcheck` readiness probe over every composed listener. The
authenticated TLS adapter now also serves `ArtifactService` and the
`WatchRun`/`WatchConsole`/`WatchModels` streams through the shared application
boundary; the in-process and Unix adapters retain their narrower
`StartRun`/`GetRun`/`WatchRun` surface. The protocol-only run client consumes
that common run slice over configured Unix or TLS gRPC; it has no client-side
artifact or capability-negotiation surface, and full REPL/TUI use remains
blocked on the missing gRPC ConsoleService unary registrations. Supported-operation parity
is covered; broader service/client methods and transport-capability
advertisement remain explicit follow-ons. Aggregate release readiness was the
final closure gate; it has now passed, closing GAP-009 and GAP-013. The declared
`ListAgentTurns` and `WatchAgentTurn` methods
also remain unimplemented follow-ons. Generalized
attempts now compile and freeze the complete executable adapter/capability,
prompt/tokenizer, tool-presentation, exact response-schema, identity,
route-candidate, and checkpoint provenance before committing a dispatch fact; the
daemon revalidates the immutable aggregate and fails closed before provider I/O
when it is corrupt. The admission slice is now complete: new immutable chat version
3 and workflow-agent version 2 definitions atomically admit their logical turn
and authoritative input checkpoint with exact context, empty/read-tool,
routing, global-budget, deadline, and generation authority before model I/O.
Legacy chat versions 1/2 and workflow-agent version 1 remain unchanged and
acquire no generalized children during replay.

Walking skeleton 3's M1-M4 foundations and its provider codec plus bounded
sequential M5 loop, restart-boundary fault coverage, and isolated host-native
plus installed end-to-end proof have landed. The credential-free final release
matrix is green; the validated `workspace.tools.*` startup configuration
surface has landed, and workspace capability advertisement is now fail-closed
on a configuration, an operational, and an authorization axis, so a daemon left
at the default `workspace.tools.enabled = false` still advertises no read
capability, and a caller with no authenticated principal or on the remote
mutual-TLS surface is withheld the model-facing tool keys. That third axis is
enforced but not yet differentiating: one shared loopback bearer token means
every authenticated caller resolves to the same principal (GAP-007).
[ADR-0020](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0020-durable-read-only-workspace-tool-boundary.md) is
accepted, its index/gap cross-links are recorded, and the additive
`centurion.v1` workspace register/unregister/list/show/select schema plus
generated C++ integration and compatibility fixtures have landed. The accepted
contract preserves the shipped zero-tool version-1 runtime while version 2
admits the bounded read-tool path: the reversible canonical
workspace/tool schema, typed workspace repository, and daemon register,
unregister, list, show, and explicit-selection service have landed. Mutations
use durable request replay, bounded safe projections, active selection/turn
fences, transport principals, and loopback dispatch. Health advertises
`centurion.workspace.registry = 1` and `centurion.workspace.selection = 1`, but
does not advertise a read tool or filesystem capability. The CLI/TUI now
negotiates those workspace capabilities, lists safe projections, performs
explicit revision-fenced selection, renders the last successful selection
response, and exposes host-native-only register/unregister commands. It never
infers selection from cwd or opens a workspace. Installed mutations are
rejected with `centurion-stack workspace add/remove` guidance. The installed
launcher now owns deterministic owner-only mapping state, exact resolved
long-form read/write bind validation, serialized/resumable add/remove, daemon-only
recreation/readiness, pre-mutation removal fencing, and bounded compensation.
The daemon now owns a synchronous read primitive that normalizes canonical
relative paths, traverses beneath a retained root descriptor without following
symlinks, validates regular files, and returns bounded canonical UTF-8/base64
results with raw-byte SHA-256 digests. Daemon-owned read execution now uses the
bounded blocking pool with structured cancellation, attempt/generation fencing,
and path/content-redacted telemetry; cancellation or supersession discards late
filesystem outcomes. A new client process also
cannot query an existing selection because the accepted five-method wire
contract has no selection query.
The daemon now reconciles the one exact compiled read-tool definition, rejects
durable registry drift, and atomically admits workflow-owned agent sessions with
immutable empty or one-tool snapshots resolved from the selected console's
current owner grant, revisions, definition hash, and bounded limits. Typed
logical tool-call/attempt persistence now binds
exact snapshot, definition, workspace, grant, model-attempt, canonical argument,
generation, dispatch, terminal-result, and forward-retention lineage. Tool
schema rendering, complete single-call stream validation, canonical argument
normalization, and provider-neutral accepted-call/result continuation rendering
have landed as daemon-owned codec seams. The daemon loop now renders the exact
eligible snapshot, admits and generation-fences one call at a time, dispatches
through the bounded reader, commits one terminal result, reconstructs durable
continuation, enforces frozen budgets, and reuses an already-terminal result
without another read. A real process-loss/reopened-SQLite matrix proves replay
before admission, accepted/pending resumption, fail-closed ambiguous dispatch,
and byte-exact terminal-result continuation with zero repeated reads. The
isolated installed E2E now proves launcher-owned mapping add/remove, workspace
selection/status, grounded continuation, disconnect/restart reuse, read-only
model authority, retention, and unchanged workflow/run operations. Final
release validation is complete; the validated `workspace.tools.*` startup
configuration surface has landed, workspace capability advertisement is now
fail-closed rather than unconditional and additionally scoped to the requesting
principal and transport, and health still advertises no
filesystem capability at the default `workspace.tools.enabled = false`.
Those implementation slices remain ordered below.

### Closing-contract delivery sequence

The accepted decisions are implemented only through later gated slices:

1. **Complete:** freeze additive `centurion.v1` common, generalized-turn, and
   artifact schema with golden descriptors and compatibility checks before
   runtime consumers.
2. **Repository slice complete:** add reversible generalized-turn/checkpoint,
   attempt-adapter, artifact-upload, and RPC-audit persistence, then expose typed
   logical-turn admission, checkpoint, adapter-freeze, transition, terminal, and
   authorized aggregate operations with restart and competing-terminal proof.
   Broader transaction-fault and runtime invariant proof remain in later tasks.
3. **Admission slice complete:** add explicit generalized definition versions
   and atomically freeze turn/checkpoint, context, tool, routing, budget,
   deadline, and generation authority while preserving legacy replay.
4. **Interactive supervisor and tool-batch slices complete:** the
   provider-neutral compiler and daemon-private legal-turn supervisor are
   implemented and verified for repeated
   model continuations and atomically admitted ordered read-tool batches under
   one frozen budget. Batch continuation waits for terminal fenced results and
   preserves provider order. Generalized restart reuse, safe provider fallback,
   and workflow-profile routing are complete. Owner-authorized bounded
   `GetAgentTurn` inspection and fail-closed generalized-runtime capability
   readiness are also complete; they do not imply `ListAgentTurns`,
   `WatchAgentTurn`, artifact, stream, transport, or release readiness; those
   later slices are tracked independently below.
5. **Canonical errors, shared streams, and artifacts complete on the daemon/loopback plane:**
   the currently implemented embedded/loopback operations have canonical
   field-mask, deadline, cancellation, idempotency, achieved-state, capability,
   and message-bound semantics. The shared bounded replay-to-live adapter and
   authorized artifact staging, committed-offset resume, publication,
   reconciliation, metadata, and resumable download operations are implemented
   and readiness-gated. Artifact roots fail closed unless owner-controlled and
   owner-only.
6. **Transport runtime/listener slice complete:** one closed startup snapshot
   provides owner-only Unix defaults, default-off complete mutual-TLS policy,
   exact leaf-fingerprint authority, bounded transport/resource limits, and a
   structured launcher projection with no shell evaluation. The accepted gRPC
   archive, completion ownership, and in-process, Unix, and optional mutual-TLS
   listeners are delivered. The supported operation sets have parity coverage;
   service/client methods beyond those sets remain.
7. **Closure complete:** capability readiness is fail-closed, and the transport
   parity, crash, migration, compatibility, artifact, security,
   installed-distribution, sanitizer, release, and Linux-container gates pass;
   GAP-009 and GAP-013 are closed.

At the present milestone the ADRs, aligned documentation, additive wire freeze
with generated-schema integration and golden compatibility fixtures,
migration-0016/0018 substrate, bounded generalized runtime consumer,
`GetAgentTurn`, executable capability probes, and the bounded canonical
service-error mapping/validation seam and shipped embedded/loopback operation
semantics are complete. Shared bounded-stream infrastructure and authorized
artifact transfer through the daemon/loopback plane are also complete.
Generalized-turn list/watch operations remain a planned follow-on. Aggregate
release readiness has passed and closes GAP-009 and GAP-013. On the gRPC path
the pinned dependency is vendored and the bounded completion-ownership runtime
adapter — completion
records crossing into `centurion.async` through the I/O executor, the
structured RPC scope, and the stop-admission/cancel/drain/fence/join shutdown
ordering of ADR-0032 — is implemented. The in-process, owner-only Unix-socket,
and optional TLS/TCP mutual-authentication listeners are implemented over that
runtime and the shared `dispatch_*` boundary; the remote TLS listener is
disabled by default and admits a caller only against a complete mutual-TLS
policy and an exact leaf-fingerprint→principal map, failing closed on any absent,
malformed, untrusted, expired, or unmapped certificate. The daemon now composes
and hosts that listener set from the frozen snapshot behind readiness: the
in-process transport always, the Unix listener when its local policy is enabled,
and the remote TLS listener only under opted-in remote admission, with each
create failure aborting startup before readiness and every listener torn down in
the listener-first shutdown window. `centuriond --healthcheck` probes the
composed Unix socket and, when enabled, the TLS bind alongside the loopback
port. The packaged stack matches that composition: a persistent, owner-only
runtime-directory named volume carries the Unix socket on a real filesystem
(never a host bind, so it survives neither the virtiofs boundary nor a
cross-instance path collision), the daemon entrypoint takes exclusive ownership
of that directory before the daemon binds, and Compose scopes the volume and the
host port per project for multi-instance isolation. Protocol-only clients
beyond the run slice remain pending. The authenticated TLS adapter additionally
serves `ArtifactService`, `WatchConsole`, and `WatchModels`, and its `WatchRun` path
uses the shared bounded stream. The in-process and Unix adapters remain
limited to `StartRun`, `GetRun`, and `WatchRun`, but their live `WatchRun`
paths now use the same bounded producer-to-gRPC relay and cancellation
ownership as TLS. Cursor-stable keepalives are additive and request-gated so
legacy clients retain event-only responses. Secure service-plane
configuration is frozen and validated at
daemon invocation assembly but does not advertise a transport capability before
those clients land.

The daemon-owned interactive-console feature has completed its contract and
schema foundation: accepted ADR-0011 fixes durable console transaction and
replay boundaries, accepted ADR-0012 fixes the additive `centurion.v1` service
shape, and migration 0005 implements console sessions, gap-free transcript
entries, run links, and single-active-turn projections. The typed repository
now implements session lifecycle and authorized reads, gap-free entry append and
watch pages, atomic ledger/input/run/link/turn admission, idempotent response
and notice commitment, and startup turn-projection reconciliation. The additive
`ConsoleService` messages, health capability negotiation, generated C++
integration, and compatibility/golden checks have also landed. The daemon now
owns Protobuf-free console lifecycle/query operations for create, get, filtered
and paginated list, and idempotent close. Both the generated-message adapter and
loopback listener derive authorization exclusively from the authenticated
transport principal, collapse missing and cross-principal targets to the same
not-found result, enforce UUIDv7/title/page bounds, and advertise
`centurion.console = 1` through health negotiation. Atomic input admission and
bounded `WatchConsole` replay-then-follow now use committed session sequences,
subscribe-before-replay notification handoff, resumable slow-consumer errors,
and cooperative disconnect cancellation. The daemon now owns command catalog
version 9, bounded deterministic slash-command lexing, catalog-derived help and
completion metadata, and atomic transcript admission for read-only results and
workflow-start commands. Health advertises
`centurion.console.command_catalog = 9`, and the additive catalog RPC exposes
stable keys plus explicit availability requirements. Bounded workflow summary
pages are ordered by name/version/id, use immutable-boundary continuation
tokens, omit source and internal authoring data, and execute `/workflow list`
under the same selected-console authorization as `/workflow show`; health now
advertises `centurion.console.workflow_list = 1`. Run controls, interactions,
Console-linked run summary pages and individual projections now execute through
principal plus selected-console lineage joins at the repository boundary;
`/run list [page-token]` uses stable `run1` keyset cursors, `/run show <run-id>`
returns metadata-only projections, and absent, unlinked, or foreign runs share a
non-leaking not-found result. Health advertises
`centurion.console.run_query = 1`. Catalog version 8 also makes
`/interaction list [status] [page-token]` and
`/interaction answer <interaction-id> <answer>` executable through the shared
typed interaction service. List pages are status-bound and opaque; answers
preserve multi-token text with single-space joining. Health advertises
`centurion.interactions = 1` only while both commands are executable, and
clients treat a first pending page as authoritative, merge continuation pages
by interaction ID, and remove answered or otherwise terminal interactions from
their durable projections.
`/run follow <run-id> <after-sequence>` now
commits an authorized explicit-cursor directive; REPL and TUI activate it via
the typed `PrepareRunFollow` boundary and gap-free bounded `WatchRun` replay,
reauthorizing selected-console lineage on every reconnect. `/run pause
<run-id>`, `/run resume <run-id>`, and `/run cancel <run-id>` now authorize the
selected console lineage, freeze the current durable cursor, and adapt through
the same typed `RunService` boundary as direct callers. Outer console request
replay returns the admitted transcript before reinvoking the mutation, while
the typed request ledger remains the control authority. Health advertises
`centurion.console.run_control = 1` only when the repository, adapter, and
dispatch composition are executable. Model explanation and session-close
commands remain unavailable general capability slices. The CLI-private console
controller and line-oriented REPL are implemented with durable cursor replay,
bounded reconnect, daemon-derived help and completion, structured safe
rendering, linked-run following, interactive-terminal editing, and an explicit
local close control that durably closes the selected daemon session before
stopping local observers. Local detach remains distinct from close. The
REPL and TUI consume exact `/quit` and `/exit` input (plus compatibility
`:quit`) before request-ID allocation or daemon submission; outer ASCII
whitespace is accepted, while arguments, prefixes, and quoted variants remain
ordinary input. All aliases reuse the owned observer shutdown and terminal
restoration paths without closing a console or cancelling linked work. The
full-screen TUI is shipped with a reference-inspired flat Chat canvas and a
second Runs tab. Chat presents the durable transcript, live activity context,
turn state, and bordered composer without a permanent diagnostic sidebar; Runs
separates active linked workflows from terminal history for the selected
console. Ctrl-]/Ctrl-[ cycle those local projections, with Escape sharing the
Ctrl-[ byte and Ctrl-Q retaining dedicated exit behavior. Tab/Shift-Tab traverse
catalog completion forward/backward; all preserve daemon ownership. Compact terminals retain the same tab header,
connection/session/run context, transcript, and composer. Its controls
also include a Ctrl-T floating picker over a 15-theme semantic palette catalog:
Darkened and every Catppuccin, Kanagawa, Rosé Pine, and Tokyo Night variation.
Picker movement previews locally, apply persists to `~/.centurion/tui.json`,
cancel restores the prior palette, and invalid settings fall back safely.
Theme state remains CLI presentation policy and never enters daemon state. The
remaining controls include catalog completion, pane/session/run selection, Unicode grapheme-safe
editing, transcript scrolling, and catalog-gated run query/control and
interaction list/answer intents. REPL and TUI render the same complete daemon
catalog (including required capabilities), structured query projections, opaque
continuation tokens, run directives/status/events, and durable interaction
state through terminal-safe presentation adapters. TUI Ctrl-L/O/G resolve run
list/show/follow, Ctrl-P/R/K resolve pause/resume/cancel, Ctrl-U resolves
interaction list, and pane selection prepares run show or interaction answer;
missing or degraded catalog entries produce local diagnostics without a daemon
mutation attempt. Installed-bundle publication now probes the
checkout-independent `centurion repl` and `centurion tui` entry points and
requires the exact daemon image selected for `~/.centurion` to advertise
compiled `centurion.console` version 1 support before release selection.
An isolated black-box installed-artifact gate now drives the real installer,
the installed `centurion-stack` launcher, its recorded immutable daemon image,
and the installed Compose service/network boundary. It uses a deterministic
CLIProxyAPI-compatible provider container because a live shared provider would
make the release gate credential-dependent and mutate the operator's provider
lifecycle; the synthetic provider retains the same Compose hostname, port,
OpenAI-compatible discovery/chat surface, and persistent auth/log mounts. The
gate covers model-backed chat, workflow-command admission, abrupt
disconnect/reconnect, REPL-to-TUI handoff, Compose daemon restart, and
asset-only uninstall preservation under a synthetic install root, Compose
project, database volume, and host ports without opening or changing the
canonical shared CLIProxyAPI/auth tree or its containers. A deterministic
console fault matrix now proves atomic rollback and idempotent recovery at
submission, workflow-run creation, and response commitment, and ties those
store failpoints to the existing model-dispatch ambiguity, replay/live handoff,
and ordered-shutdown cases. Malformed/auth/limit coverage is complete, and the
aggregate release matrix now passes debug, uniformly instrumented unsuppressed
ASan/UBSan, release, Doxygen, migration and Protobuf compatibility, Linux
container/runtime, and isolated installed-distribution gates.

Accepted
[ADR-0017](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0017-sqlite-model-registry-and-discovery-readiness.md) now fixes
the next installed-chat architecture increment: Centurion-owned trusted model
capabilities live in SQLite, ordinary CLIProxyAPI discovery is inventory
evidence only, startup and authorized `/models refresh` share one serialized
atomic application service, exact `openai/gpt-5.4-mini` is preferred before
stable priority/provider/model fallback ordering, and a failed refresh disables
new chat admission while retaining the prior successful snapshot for audit.
The reversible registry/discovery migration and typed store repository are now
implemented, including atomic generation activation, failed-refresh admission
disablement, immutable discovery/qualification evidence, and frozen
model-attempt provenance. Compiled seed and qualification policy are now
implemented: startup idempotently reconciles exact
`openai/gpt-5.4-mini` plus the stable `openai/gpt-5.4` fallback, ordinary
capability-free inventory is persisted and intersected exactly, unknown models
remain unqualified, and only the compiled OpenAI-compatible adapter can become
executable. The shared startup/manual refresh service now serializes discovery,
atomically activates complete generations, durably replays manual request
identities, clears admission on a recorded failure, and safely replaces the
health/readiness route publication. The additive typed model-refresh operation
and authenticated daemon-owned `/models refresh` command now delegate to that
same service, expose stable counts/snapshot/completion/replay/readiness fields,
and retain bounded redacted failures across typed, REPL, and TUI rendering.
The installed capability-free discovery proof has landed in the isolated
installed-console gate: the real installer and installed Compose topology use a
CLIProxyAPI-compatible provider with one exact trusted model, run startup and
manual refresh through the shared service, and prove authenticated discovery,
qualified generation replacement, chat admission, restart rediscovery, frozen
route provenance, `tools: []`, and tool-request rejection without provider
credentials.

The trusted multi-provider model-picker slice has now completed its daemon
routing milestone. Exact compiled OpenAI, Anthropic, and Antigravity adapter
profiles gate qualification and response identity. New interactive admission
reads the durable console `Auto` or exact pin, filters the active generation for
the frozen profile requirements, and atomically commits the turn with its
immutable ordered candidates; an unavailable pin or empty compatible set
leaves no input, run, turn, link, or snapshot. Interactive attempts can be
created only from that snapshot, cite the matching candidate ordinal, and
share the three-attempt ceiling. Cross-identity fallback is Auto-only and
availability-only, while pins, refusal, authentication, identity/protocol
failure, and ambiguous dispatch stop without provider shopping. Existing
response checkpoint recovery remains authoritative, workflow-owned routing
continues to ignore console selection, and `WatchModels` now follows the
committed catalog-revision sequence live on the shared bounded replay-to-live
adapter — the third and last watch leg to adopt it — woken by an in-process
catalog-revision notifier the refresh-worker commit path publishes through the
composition root (ADR-0037) and still backed by durable cursor replay. M4 is
complete: additive model list,
explain, current-selection, selection-mutation, and catalog-watch wire/service
operations have landed alongside catalog-v9 daemon-owned `/models list`,
`/models explain`, `/models select`, and `/models refresh` commands. The REPL
now completes exact identities and renders their structured results safely.
Health advertises catalog, selection, and watch capabilities only when the
authoritative catalog is readable. M5 is complete: Ctrl-P opens the floating
TUI picker backed by the same controller, durable current selection, and
catalog-watch authority. It supports exact search, provider/state filters,
disabled-row explanations, Auto and eligible exact pins, authenticated refresh,
cancel fencing, reconnect, compact layouts, and terminal-safe rendering.

The M6 deterministic fake, host-native model-picker gate, and installed
interactive scenarios now cover reviewed multi-provider qualification, exact
scripted responses, Auto availability fallback, pinned-route blocking,
ambiguous recovery, command/picker parity, live picker refresh, reconnect, and
workflow-selection isolation without real credentials or provider quota. The
documentation closeout is part of that slice. Final aggregate release-gate
verification has passed and closes GAP-009 and GAP-013; these results do not
close the broader workflow model-routing or generalized tool-loop roadmap.

Accepted
[ADR-0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0018-durable-run-control-and-safe-quiescence.md) now freezes the
next run-control architecture increment: request intent is distinct from proven
`paused` status, pause/resume propagate by owned-tree lineage, cancellation
atomically fences descendants and activities, ordered events remain the cursor
authority, and startup converges durable intent before normal admission. The
additive `RunService` wire surface now freezes selected-console request
identity, expected cursors, durable control intent/generations, quiescence, and
replay/achieved-state results. Migration 0009 and the typed store repository now
implement transactional selected-console authorization, exact request replay,
owned-tree propagation, safe-point persistence, ordered cancellation, activity
fencing, and startup recovery reads, with reversible and fault-oriented store
coverage. The daemon now also owns pre-admission control reconciliation,
per-run cooperative stop sources, cancellation-generation commit fences, typed
`PauseRun`, `ResumeRun`, and `CancelRun` application services, and additive
loopback transport dispatch. The catalog-version-7 console adapter and existing
REPL/TUI catalog-derived intents now execute those exact typed services with
selected-console authorization, stable bounded results, and durable outer
request replay. Restart recovery defers controlled runs until that
reconciliation converges, and notifier delivery remains a wake hint rather than
the source of truth. The remaining process-crash matrix is deferred to the next
increment; no P0 gap is closed by this operator-surface increment alone.

Accepted
[ADR-0019](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0019-durable-workflow-interactions.md) now freezes the durable
interaction increment: `lua-5.5-v2` emits one replay-checked normalized
question/approval/choice, `waiting_user` retains no live Lua state, pending
queries follow selected-console lineage and stable pagination, and one
authenticated writer transaction commits the answer, ordered event, run
release, and request-ledger outcome. Expiry and ADR-0018 cancellation converge
through the same terminal interaction state machine. The additive
`InteractionService` wire contract now freezes selected-console pagination,
bounded prompt/option/response metadata, answer identity, expected cursor, and
replay/achieved-state results. Migration 0010 and the typed store repository now
implement normalized interaction/event lineage, deterministic admission replay,
selected-console reads, atomic answer/run release, bounded expiry, startup
validation, and cancellation-tree convergence. The frozen `lua-5.5-v2`
producer now validates and canonicalizes interaction commands, releases its
fresh Lua state at the durable boundary, validates unified command history,
replays frozen answers, and converges expiry during supervisor reconciliation.
The typed interaction application service and loopback transport implement
principal plus selected-console authorization, bounded `ix1` keyset pages,
safe projections, frozen answer validation, request-ledger replay, and
post-commit workflow wake-up. Catalog-version-8 console execution, REPL/TUI
projection and selection, capability-gated answer preparation, and
transaction-boundary/race coverage have now landed. Health advertises
`centurion.interactions = 1` only while list and answer are both executable.
This completes the interaction operator slice without expanding into the
broader GAP-002 workflow-language or post-closure service-plane follow-ons.

Operator entry points are now stable for this slice:

```text
centurion      [--config-dir <path>] [--session <uuidv7>]
centurion repl [--config-dir <path>] [--session <uuidv7>]
centurion tui  [--config-dir <path>] [--session <uuidv7>]  (compatibility)
```

On an interactive terminal, the bare command and its root-level flags select
the TUI. Redirected bare invocation retains the established usage error and
does not consume stdin. Without `--session`, each command creates a new durable console. Supplying a
session reconnects from its committed cursor. Exact `/quit` and `/exit` detach
both clients locally, compatibility `:quit` remains available, and `:close`
closes the selected daemon session before detaching. Other slash commands come
from the daemon catalog, not a CLI-owned parser. TUI Escape/Ctrl-Q detaches,
Ctrl-C cancels the local client, Tab completes, Ctrl-F/Ctrl-B move pane focus,
and Ctrl-P opens the model picker. Ctrl-R/Ctrl-K prepare catalog-gated
resume/cancel intents for a selected linked run. Ctrl-L/Ctrl-O/Ctrl-G list,
show, and follow runs, while
Ctrl-U lists interactions; Enter uses the selected run or pending interaction.
Those shortcuts execute only when catalog version 9 advertises the corresponding
query, run-control, or interaction command and otherwise display the required
capability without submitting an intent.

Conversational submission is enabled only when a configured CLIProxyAPI catalog
contains at least one explicitly capability-qualified streaming chat route for
the frozen version-2 read-tool profile. A non-empty raw model catalog remains
insufficient. Existing version-1 runs remain frozen to their zero-tool profile.
The daemon now executes a fail-closed prerequisite gate and reports independent
readiness for deterministic Lua activities, durable model routing, agent
sessions, prompt compilation, the bounded model/tool loop, the built-in chat
workflow, and its console-response activity. The production composition root
currently proves the `lua-5.5-v1` durable evaluator/worker seam, the frozen
built-in workflow, authority-preserving prompt-context compilation, the
registered `console.response.commit` activity, and a bounded `agent.run`
provider loop. Qualified routes are sorted and frozen into each run input with
the logical profile and an explicit empty tool-capability set; each selected
route, dispatch, terminal effect, usage record, and exact result checkpoint is
then durable. Raw `/models` discovery is not treated as capability evidence.
The response activity accepts only the
exact durable result of the completed upstream `agent.run`, rejects non-final
model effects, atomically commits or replays one assistant entry, and publishes
its transcript hint only after commit; model transport discovery is not
mistaken for durable routing. Migration 0006 records
immutable per-`agent.run` selection metadata and ordered console-entry hashes,
while transcript content remains authoritative only in `console_entries` and is
rehydrated and verified on replay. Migration 0007 and the typed store API now
provide an authorized, restart-safe inspection aggregate spanning the console
turn, workflow run, agent activity, context snapshot, logical agent session,
gap-free provider attempts/effects, usage against frozen budgets, and terminal
response or notice. The lineage ledger stores stable classifications,
correlation identifiers, and accepted-content hashes, never copied prompt,
response, reasoning, tool, credential, or raw-error content. The accepted
initial capability set deliberately exposes no tools: requests carry
`tools: []`, the frozen tool-call budget is zero, and any provider tool request
fails closed rather than being advertised as executable. Provider
absence, transport failure, non-success HTTP status, and malformed catalog
responses therefore degrade only chat readiness; daemon startup, console
inspection, and explicit commands continue serving. ADR-0015 checkpoints an
exact result atomically with the completed model effect; a dispatched attempt
lost before a terminal effect becomes ambiguous and is never blindly replayed.
The daemon also retains immutable builtin definition `interactive.chat.turn`
version 1 under stable definition ID
`00000000-0000-7000-8000-0000000000c1`. Its frozen `lua-5.5-v1` source
(`aed198afc277af8a442d4a8164912fec2be234a6b899e0216793178c250aa66a`)
emits explicit `interactive.chat.turn.agent`/`agent.run` and
`interactive.chat.turn.response`/`console.response.commit` durable commands.
The definition manifest freezes those capabilities, the
`interactive.chat.default` model profile, an empty tool-capability set, and
ceilings of 8,192 model tokens, zero tool calls, three model attempts, and 120
seconds. Accepted ADR-0022 adds version 2 under stable definition ID
`00000000-0000-7000-8000-0000000000c3`, retaining the same Lua commands while
freezing the read capability and eight-tool-call ceiling. Startup verifies both
exact persisted versions, new turns select version 2, and existing runs replay
their stored definition ID. Recovery derives parsing and tool admission from
that durable ownership: the shipped version-1 input without a duration field
uses its frozen 120-second default and receives an empty snapshot even under a
selected workspace, while version 2 retains the current read tool. Health advertises chat,
routing, agent-session, and model-loop readiness only while qualified route
evidence and executable activity registrations exist; otherwise ordinary text
returns structured `UNAVAILABLE` before transcript, turn, or workflow-run
admission. Provider rejection, budget/capability failure, cancellation, and
recovered post-dispatch ambiguity continuously converge the console turn and
one durable notice, releasing later-turn admission without a daemon restart.
The unrelated `builtin.fake-echo` workflow is never a chat fallback. Slash
commands and console inspection remain available when chat is disabled.

The daemon also seeds accepted ADR-0021's distinct
`builtin.workflow-agent`/`workflow.agent.run` path. Console command admission
replaces its prompt-only public input with daemon-owned owner/session/routing,
one-read capability, and 2-attempt/4,096-token/1-tool/60-second ceilings. Its
context snapshot is sourced from the exact durable activity input and linked
workflow run under the exact builtin version and command key, not a synthetic
chat turn. Host-native coverage proves one grounded read/continuation, rejects
non-builtin and bare-start lineage, and separately proves selection release,
grant revocation/expiry, workspace removal, and revision drift each freeze an
empty tool snapshot with no tool call, attempt, or filesystem read; the
installed-stack E2E proves the same grounded workflow path
through the shipped CLI, daemon, provider, bind mapping, and database.

Implementation has satisfied the Phase 1 core exit gate and is now building
the Phase 2 durable scheduler walking skeleton. The repository has versioned
Protobuf run/workflow contracts, a configured SQLite connection and checked SQLx-style
migration runner, and the first workflow-core migration with typed definition,
run, transition, and event-history operations. A direct embedded Protobuf
adapter provides durable `StartRun`, `GetRun`, replay-only `WatchRun`, and
gap-free live following after an event cursor. Live following subscribes before
its initial replay, delivers ordered committed tails until terminal state or
cancellation, and falls back to configurable 250 ms SQLite polling when an
in-process notifier is unavailable. The embedded service is linked into
`centuriond`: the daemon
ships a builtin `fake.echo` workflow definition and can start a run of it
through `run_service::start_run` (the `--start` flag), perform initial
`pending -> runnable` admission during recovery, and drain it to completion in
one `--once` pass. This closes the first arrow of walking skeleton 1 — an
embedded Protobuf request now produces a durable run that the supervisors
execute to a terminal event stream, all in one process. The terminal CLI ships
all three `run` subcommands exclusively over the authenticated daemon protocol:
`run start` prints the run id and durable status; `run show` prints committed
status, input, result/error, and last event sequence; `run watch` streams
committed events line-by-line from an optional `--after` cursor until a
terminal event or a clean SIGINT-driven stop. CLI errors are mapped from the
wire taxonomy to the documented exit-code contract (0 success, 1 internal, 2
invalid argument/usage, 3 not-found, 4 conflict, 5 failed-precondition). An in-process post-commit notifier now wakes live
followers and workflow admission without waiting for the fallback poll interval,
so runs created against a continuous daemon can be admitted immediately.
Activity and attempt persistence now includes atomic sequential
scheduling, conditional claims, heartbeats, dispatch tracking, lease-generation
fencing, completion, and effect-aware expired-lease recovery. Retry/failure
transitions now apply effect-class safety, persist restart-safe retry timers,
route ambiguous effects to reconciliation, and atomically fence cancellation
against late results. The first `centurion.async` slice now provides typed lazy
tasks, deferred executor resumption, structured task ownership, cancellation
propagation, observed child failures, and cancellation-aware monotonic timer
awaiters with deterministic manual time. The first worker slice now claims
durable work, resolves a frozen registry entry, records dispatch, renews its
fenced lease in a sibling coroutine, and atomically commits success, terminal
failure, or durable retry using injected clocks and UUIDv7 sources. The
continuous supervisor now enforces logical concurrency, polls retry timers,
recovers expired leases, observes worker failures, and drains its private work
scope on shutdown. A production serialized event-loop executor now supplies
real-time scheduling, and `centuriond` applies migrations before constructing
the worker runtime, supports bounded one-pass execution, and handles process
signals through structured cancellation and drain. Startup now scans
non-terminal workflow projections, durably suspends interrupted evaluations,
and resumes only runs whose frozen policy allows it, while preserving manual
and user-waiting states. A bounded workflow supervisor now claims compatible
runnable projections through explicit history transitions and drives the
`fake-1` deterministic evaluator; unsupported frozen engine versions remain
runnable, and shutdown leaves active evaluations recoverable. The evaluator
decision boundary now supports durable activity commands, and the first
multi-step fake workflow schedules `fake.echo`, stops, resumes through a fresh
history replay, and completes both uninterrupted and after a daemon restart
immediately following command commit. Broader query models, authenticated RPC
request ledger, socket-backed event delivery, platform I/O adapters, and the
remaining fake-workflow recovery matrix remain before the later exit gates.
Ordered replay traces are now checked against immutable activity contracts, and
any mismatch terminates the run as nondeterministic without a new effect.
Live-scope shutdown deliberately leaves in-flight claims for lease recovery
rather than recording a false terminal failure.

Lua 5.5.0 is now pinned and vendored. The `lua-5.5` evaluator retains its frozen
completion-only surface, while `lua-5.5-v1` adds frozen run input and pure,
single-attempt durable activities. Activity outcomes are projected in history
order into each fresh Lua evaluation, reconstructed commands are checked
against their immutable stored contracts, and restart coverage exercises the
command-commit boundary through daemon completion. Richer activity effects,
retry policies, timers, signals, child workflows, and model-facing activity
types remain later Phase 3 slices.

A deterministic, test-only CLIProxyAPI server now establishes the provider
contract ahead of the production model client. It supports authenticated model
discovery, exact ordered request expectations, arbitrary JSON failures and
headers, SSE response streams, and a captured request ledger. Its contract test
runs under CTest without Docker or real provider credentials. Model-client and
durable failover tests will reuse this fixture; live CLIProxyAPI coverage remains
an opt-in smoke-test layer.

ADR-0002 now closes the runtime-topology selection: a dedicated libuv loop
thread backs the project-owned C++23 coroutine executor, libcurl's multi-socket
API supplies bounded HTTP/SSE transfers on that loop, and SQLite writes and
blocking/CPU work retain separate bounded execution domains. Implementation is
underway: the bounded executor, aggregate HTTP transport, and coroutine-consumed
streaming transport run against the scripted fake. Stream buffers enforce byte
capacity with curl pause/resume backpressure. The bounded incremental SSE
framer is implemented and tested across every two-chunk split. Provider JSON
decoding and outcome classification are implemented in the provider-neutral
failure classifier and the OpenAI chat stream normalizer; model discovery,
request construction, capability routing, and the durable model activity come
next.

After the terminal CLI shipped, implementation of the containerized development
stack accepted in [adr/0003](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0003-containerized-dev-stack-topology.md)
completed its M1-M6 delivery sequence. A Linux container build of `centuriond`
now joins CLIProxyAPI in `compose.yaml`, established the Linux toolchain CI will
reuse (`docs/toolchain-parity.md`), and boots against a daemon-owned SQLite named volume (`centuriond-db`) that a
policy assertion (`scripts/check-compose-db-not-bind-mounted.sh`) confirms is
never bind-mounted to the host. `~/.centurion/` is now the defined host-side
configuration and credential directory (`src/lib/config`'s `centurion.config`
module): a JSON `config` file and a daemon-written loopback bearer-token
file, bind-mounted read-write into the container
(`scripts/check-config-bind-mount.sh` proves host edits are visible live),
and the well-known default loopback port with `~/.centurion/config`/
`CENTURION_PORT` overrides is resolved by one mechanism shared by native
daemon and CLI paths. The supported Compose launcher validates the same
precedence before Docker interpolation: its resolved host-loopback publication
maps to ADR-0004's fixed in-container daemon/healthcheck target `47932`.
`scripts/check-compose-port-override.sh` proves that translation with real
authenticated host-CLI RPCs. This pulls the GAP-011/GAP-019 configuration- and data-directory
layout decision forward, narrowed to the concrete tiers this slice defines
(the general "system"/"project" precedence tiers remain unspecified). M4
completed the runtime transport: the daemon consumes `~/.centurion/config` and writes/reads
`~/.centurion/token` at runtime, the loopback TCP listener (`centurion::
service::tcp_listener`) frames `StartRun`/`GetRun`/`WatchRun` over a real
socket with the same `authenticate_frame` seam now enforcing the loopback
bearer token, and the host `centurion` CLI targets the daemon exclusively
through its command-owned TCP transport adapter. Migration 0004 and
the shared repository/service path now implement the authenticated
`rpc_requests` ledger: TCP derives a non-secret principal from the validated
token, and TCP `StartRun` admission is posted to the daemon's process-owned
serialized SQLite writer queue. Matching successes and canonical redacted
failures replay durably without rerunning the mutation; read/follow replay stays
on scoped read connections. Client request IDs remain principal-scoped ledger
keys rather than workflow domain IDs; `StartRun` generates independent UUIDv7
run/event IDs, and invalid request UUID failures commit and replay from the
ledger without a domain insertion. Accepted [ADR-0004](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0004-container-namespace-bind.md) resolves
the published-port-vs-loopback-bind contradiction ADR-0003/cycle A flagged: the
daemon binds strictly `127.0.0.1` everywhere except inside a container that
sets the `CENTURION_CONTAINER_BIND=1` opt-in (compose-only plumbing, no CLI
flag or config key), which widens the in-namespace bind to `0.0.0.0` so the
compose-published host-loopback port mapping actually reaches the listener.
The compose healthcheck (`daemon-healthcheck`, resequenced into M4 per
question 815) is a socket-accept against that same fixed internal listener via
a `centuriond --healthcheck --listen-port 47932` in-namespace probe, independent
of the host-facing configured port and bind-width decision. The daemon now owns an `io_executor` for the listener lifetime and
a fixed-size, bounded blocking executor for synchronous `run_service` and
per-connection SQLite work. The listener, accepted connections, reads, writes,
disconnect detection, and teardown are all handles/callbacks on that existing
libuv loop; bounded admission rejects on saturation and the transport owns no
accept or per-connection threads.

Accepted [ADR-0006](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0006-container-runtime-identity.md) closes the Linux
credential-ownership failure in that topology: the supported Compose launcher
maps the invoking Linux UID/GID, while macOS uses a fixed unprivileged Docker
Desktop identity. A bounded entrypoint initializes the daemon-owned named
volume, narrowly repairs only a valid legacy root-owned token in development
directory-bind mode, and drops all root privilege before executing the daemon
or healthcheck. Installed file-bind mode instead validates both individual
mounts and prepares only their image-local parent inode; it never changes the
mounted config or token. The shared token remains `0600` and readable by the
host CLI without recursively changing a configuration bind mount.

M6 exports the separately container-built Linux `centurion` executable through
an opt-in mapped artifact directory on Linux hosts, preserving caller uid/gid
ownership. A pre-Docker platform gate refuses the export on macOS, whose
supported CLI remains the native Homebrew LLVM/libc++ build path; the default
Compose stack and existing daemon runtime image are unchanged. A path-scoped CI
release gate now validates both the daemon runtime image and the non-shipping
Linux release-gate image on `linux/amd64`. It covers the architecture-specific
CMake/Ninja checksum branches, a complete daemon/CLI/test build, CTest, the
isolated installed CLI smoke, and migration packaging, with an amd64-scoped
BuildKit cache. Native CMake install now packages the exact 10 reversible
migration pairs below `${CMAKE_INSTALL_DATADIR}/centurion/migrations`; the
Linux gate verifies all 20 files under
`/opt/centurion-smoke/share/centurion/migrations`, runs the installed daemon
only against that directory, and requires ordered successful schema-history
records for versions 1 through 10 with no failures. The runtime packages
migrations at `/usr/share/centuriond/migrations` and selects them with the
daemon's explicit `--migrations` override, so the production image contains no
build-time `/src`
tree; the same CI path also asserts that omitting libc++ produces a diagnosed
dynamic-loader failure.

Accepted [ADR-0007](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0007-installed-bundle-and-state-layout.md), as
superseded for root and daemon mounts by
[ADR-0008](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0008-unified-dot-directory-installation.md), now extends
that checkout-bound development stack with a per-user release transaction.
The installer builds and records the daemon's exact local image ID, installs
the host-appropriate CLI and Linux runtime bundle, atomically selects immutable
releases under `~/.centurion`, and preserves the protected CLIProxyAPI
configuration, authentication, and log tree across same-revision reinstalls
and upgrades. The installed `centurion-stack` launcher validates the selected
release, protected bind roots, exact daemon image, and created-container
identity before startup. Ordinary shutdown preserves authentication, logs, and
the daemon database; provider login uses CLIProxyAPI's supported OAuth entry
points, while state deletion requires a separately named command and exact
confirmation. The aggregate installed-distribution gate now composes the real
Compose-model check with isolated installer and launcher suites plus a
hermetic integrated scenario. That scenario uses the real installer to
publish two revisions into one synthetic root, removes the source fixture
before invoking the installed launcher, and carries authentication,
configuration, logs, and simulated database state through shutdown, restart,
reinstall, and upgrade. It also proves unavailable rollback fails closed and
only exact destructive confirmation purges state. Together the gates cover
interruption recovery, host-specific CLI selection, checkout independence,
persistent authentication, image-ID enforcement, and guarded removal without
addressing the operator's real installation or container-engine state.
The unified dot-directory preserves or securely seeds the established daemon
`config` and `token` files, while Compose binds only those two files into the
daemon and structurally excludes the sibling provider-authentication tree.
Accepted [ADR-0009](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0009-dedicated-cliproxyapi-host-ports.md) narrows the
shared Centurion CLIProxyAPI's long-lived host surface to API port `18317`.
The installed and development stacks reserve no OAuth callback ports while the
proxy is serving. Their guarded one-shot authentication lifecycle pauses the
canonical proxy writer, temporarily publishes only the pinned image's actual
provider-fixed callback port, and restores the prior proxy state afterward, so
unrelated project-owned proxy stacks can remain running concurrently unless
they are authenticating the same provider at the same moment. Authentication
now fails closed on an image override, rejects foreign predictable-name
collisions, and removes only a captured one-shot ID whose Compose and random
per-run ownership labels still match.

Architecture decisions now live in [adr/](https://github.com/locusipse/products/tree/main/centurion/adrs); the Phase 0 ADRs that predate
that directory are listed there as a retroactive backlog. Accepted
[ADR-0010](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0010-command-owned-application-layers.md) resolves the
composition-root decision: the engine is daemon-private, command application
layers remain under `src/cmd`, and `src/lib` contains command-neutral
substrates. The engine facade now lives as a private daemon module, and the
standalone shared engine target and its stale CLI-consumer contract have been
removed. The process edge now owns effective invocation resolution,
healthcheck probing, `SIGINT`/`SIGTERM`, their translation into structured
cancellation outside handler context, and a condition-variable lifetime wait
that also wakes when a supervisor commits a terminal outcome; migrate-only
is a distinct edge path that migrates and constructs no runtime. The
composition root opens and migrates SQLite, closes that connection, and
injects a database connection factory, so the engine opens only connections
it owns and runs no migrations. The engine owns an ordered phased
`initialize()` — open-store, seed-registries, build-repositories,
recover-and-reconcile, register-activities, wire-supervisors,
start-transport — plus notifier-backed repositories, evaluator and activity
registries, executors, workers, supervisors, the transport listener, and
reverse-order shutdown, with a failing phase releasing exactly the state
prior phases acquired. The engine sees only an injected `std::stop_token`
and installs no signal handler. The daemon's Protobuf application service
and TCP listener now live in a daemon-private target. The CLI owns only its
client transport adapter and routes `run start`, `run show`, and `run watch`
exclusively through the authenticated daemon protocol; it no longer links
the store, notifier, or daemon service target.
Configure-time architecture checks now traverse the project target graph and
reject shared-to-command dependencies, CLI-to-daemon-private dependencies, and
CLI links to the store, workflow, activity, or model execution components. A
command-neutral identity module supplies both commands and the store with one
UUIDv7 generator and one builtin-definition identifier contract, so the CLI
does not duplicate durable-store constants or identifier construction.

Accepted [ADR-0016](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0016-ftxui-cli-terminal-renderer.md) resolves the
interactive console's terminal-library choice. FTXUI 7.0.0 is pinned and
vendored as a release archive and linked only to the CLI-private application
target. A pure CLI-private reducer now projects controller snapshots, linked-run
status, and diagnostics into explicitly separated daemon-derived and ephemeral
presentation state while ignoring stale or unlinked run observations. The
deterministic FTXUI frame now lays out committed transcript entries, local input,
connection and session status, the active turn, linked-run projections, and
pending interactions while keeping durable session, entry, and run identifiers
visible. A pure keyboard-input reducer now provides cyclic pane navigation,
Unicode-safe editing, daemon-catalog completion, durable session and linked-run
selection, interaction-answer preparation, and catalog-gated pause, resume, and
cancel intents without executing workflow policy in the CLI. Resize events drive
a compact single-column fallback that retains connection, session, run,
transcript, and input access. The CLI-private FTXUI event-loop adapter now
translates terminal input into reducer events and controller intents, observes
cancellation and connection loss without blocking input, and uses stack-owned
alternate-screen lifecycle cleanup. Bounded UTF-8 validation makes C0/C1
controls, bidi overrides, invalid bytes, and oversized daemon text inert before
rendering; pseudo-terminal gates prove mode and screen restoration for normal
exit, cancellation, connection loss, and handled signals. A shared parity
fixture now drives the same logical input and committed-event streams through
REPL and TUI adapters, uses request-ledger replay to prove byte-equivalent daemon
mutations, and compares their reduced durable console projections.
The shipped bare `centurion` command now starts that renderer against a selected
or newly created durable console session; `centurion tui` remains compatible.
A CLI-private follower publishes live
controller snapshots into the running FTXUI loop, while input intents return to
the daemon-backed controller; session switches restart only the local follower.
Follower snapshots refresh and retain the authorized session catalog used by
keyboard selection, and bounded reconnect exhaustion drives terminal cleanup
through the event loop's real connection-health probe. Shipped-command PTY
coverage exercises post-start console entries, linked-run status delivery,
session-catalog rendering, and connection-loss restoration.
Controller intents execute on a bounded, owned worker queue rather than the
FTXUI event thread; completion snapshots and errors return as reducer events,
and alternate-screen restoration remains responsive while an operation is
delayed. The input reducer moves and deletes whole extended grapheme sequences,
including combining marks, variation selectors, emoji modifiers, and ZWJ
emoji, instead of stopping at individual UTF-8 code points.
Because terminals encode Tab and Ctrl-I as the same byte, Tab is unambiguously
completion and Ctrl-F/Ctrl-B provide forward/backward pane focus. Pending
interaction payloads retain their durable identifiers through transport
adaptation, rendering, keyboard selection, answer preparation, and daemon input
submission rather than exposing only an aggregate count.

## Delivery principles

- Build vertical slices with executable recovery tests.
- Prove deterministic replay before building the full agent harness.
- Use fake activities and a fake model server before relying on providers.
- Every public C++ API is documented when introduced.
- All C++ follows the modules-first conventions in
  [coding_style_guide.md](coding_style_guide.md).
- All third-party libraries follow the repository's CPM release-archive,
  checksum, vendoring, and version-documentation convention.
- Do not declare a milestone complete based only on happy-path demos.
- Keep migrations, event shapes, workflow fixtures, and recovery tests under
  version control from their first introduction.

## Walking-skeleton sequence

The implementation proceeds through independently demonstrable vertical slices.
The numbered architecture phases below supply work to these slices; a phase is
not a mandate to build every subsystem horizontally before proving an end-to-end
path.

1. **Durable kernel:** embedded Protobuf request → frozen Lua workflow → fake
   durable activity → injected crash/restart → completed event stream.
2. **One model activity:** one role profile → CLIProxyAPI → persisted prompt,
   messages, usage, and schema-valid result.
3. **One tool turn:** read-only idempotent tool → durable result → restart → model
   continuation without repeated execution. ADR-0020 and the additive wire
   schema, stack/daemon/client foundations, durable call ledger, and synchronous
   filesystem primitive and its bounded, cancellation-aware blocking-pool
   runtime, provider codec, bounded durable model/tool loop, and real-DB restart
   boundary recovery proof and isolated host-native/installed end-to-end
   scenarios and the credential-free final release matrix have landed.
4. **Sequential coding loop:** coder → deterministic gates → independent reviewer
   → bounded terminal verdict.
5. **Remote control plane:** authenticated TLS client → registered remote
   workspace → reconnectable event stream.
6. **Cross-model failover:** preferred model rate limited → portable checkpoint
   → compatible fallback attempt.

Each skeleton has its own fault matrix and can be used by development users
before the next skeleton is complete.

## Phase 0 — Architecture contracts

### Objective

Resolve the decisions that would otherwise cause persistence or API rework.

### Deliverables

- Accept or amend the four planning documents.
- Record ADRs for:
  - deterministic replay rather than Lua-stack serialization;
  - SQLite as the authoritative local state store;
  - activities as the sole side-effect boundary;
  - frozen workflow source and skill snapshots;
  - CLIProxyAPI versus Centurion retry/failover responsibilities;
  - Protobuf as the canonical service contract, gRPC as the initial socket
    transport, and a shared in-process adapter;
  - standard C++23 coroutines with project-owned structured-concurrency and
    executor abstractions for live asynchronous work;
  - Lua release and compatibility policy;
  - UUID and timestamp representation.
- Define the activity effect classes and ambiguous-result reconciliation model.
- Define normative Lua child, parallel, cancellation, signal, timer, retry, and
  `continue_as_new` semantics.
- Define Planar/Centurion ownership and cross-database saga behavior.
- Select the concrete initial coroutine, SQLite-writer, and blocking-pool
  topology with bounded queue behavior.
- Select the process/tool sandbox and granular capability model.
- Define remote principals, scopes, workspace identity, and secret references.
- Set initial quantitative recovery, history, concurrency, queue, message-size,
  storage, and shutdown targets.
- Define initial workflow, run, activity, and event state machines.
- Define coroutine ownership, cancellation, resumption, error, and shutdown
  invariants.
- Define the frozen initial Lua host-function allowlist.
- Define the first configuration-file shape and lookup order.
- Select and pin SQLite and Lua release archives.
- Select compatible Protobuf and gRPC release archives and decide the hermetic
  code-generation policy.
- Define the `centurion.v1` package and field/enum compatibility rules.

### Exit gate

- State transitions and transaction boundaries are reviewable without referring
  to model behavior.
- No open decision changes the identity or uniqueness of workflow commands.
- Dependency additions satisfy the vendoring convention.

## Phase 1 — SQLite store and event history

### Objective

Create the durable substrate before adding scheduling or Lua.

### Deliverables

- `centurion.store` module and connection lifecycle.
- WAL, foreign-key, busy-timeout, and durability configuration.
- SQLx-style reversible sequential migration pairs and a checked compatible
  runner with migration checksums.
- Initial migrations for workflow definitions, runs, events, activities, and
  activity attempts.
- Migrations for signals, reconciliation, continuation lineage, model turns,
  integration operations, configuration snapshots, workspaces/grants, and RPC
  idempotency/audit.
- Typed repository operations for runs and append-only events.
- Atomic per-run event sequencing.
- Database integrity, backup, and diagnostic commands.
- Read-only query models suitable for the CLI.
- Initial Protobuf run/event entity messages and an in-process application
  service adapter over the typed store APIs.

### Verification

- Migration application and idempotency.
- Apply every up migration, revert every down migration in reverse order, then
  reapply the full chain.
- Sequence gap, missing migration, and checksum mismatch refusal.
- Concurrent readers with the controlled writer.
- Transaction rollback leaves no half-created run or event.
- Reopen the database and reconstruct run state without process memory.

### Exit gate

A test can create, transition, close, reopen, and audit a workflow run entirely
through typed store APIs.

## Phase 2 — Durable activity scheduler and auto-resume

### Objective

Implement the generic execution and recovery machinery with fake activities.

### Deliverables

- Activity registry and typed input/result validation.
- `centurion.async` C++23 coroutine primitives for typed tasks, async streams,
  executor-aware awaiters, and structured task scopes.
- Initial libuv event backend for timers, process I/O, model/network I/O, and
  gRPC completion integration. ADR-0002 records the backend and topology; the
  executor and initial HTTP adapter are implemented, while process and gRPC
  adapters remain open.
- Pending-work selection with conditional atomic claims.
- Worker leases, heartbeats, timeouts, cancellation, and retry timers.
- Bounded concurrency and graceful daemon shutdown.
- Startup scan of non-terminal runs and activities.
- Automatic resume policy and manual pause/resume controls.
- Reconciliation of expired leases and abandoned attempts.
- Effect-class-aware reconciliation for confirmed, absent, and still-unknown
  external outcomes.
- Durable client-visible progress events.
- gRPC server adapters for Unix-domain-socket and optional TLS/TCP listeners.
- Authentication principal and authorization context shared by embedded, local,
  and remote calls.
- Idempotent mutating request ledger and ordered `WatchRun` replay from an event
  sequence.
- A deterministic fake activity capable of delay, success, transient failure,
  permanent failure, and simulated crash.

### Verification

- Crash before and after activity claim.
- Crash after an activity result is stored but before supervisor wake-up.
- Lease expiration and exactly one accepted terminal result.
- Retry timer restoration after restart.
- `waiting_user` and manually paused runs do not auto-resume.
- Cancellation wins against a late worker result according to documented policy.
- Ambiguous `at_most_once` and `unsafe` effects never retry automatically.
- Lease generations prevent stale workers from overwriting newer outcomes.
- No mutex, SQLite transaction, or borrowed database resource crosses a
  suspension point.
- Cancellation and child failure propagate through structured scopes without an
  unobserved detached coroutine.
- Daemon shutdown drains or cancels active coroutine scopes within its deadline.
- Embedded, in-process gRPC, Unix-socket, and TLS test clients observe identical
  service semantics.
- A remote event stream reconnects from its cursor without an event gap.

### Exit gate

A multi-step fake workflow survives process termination at every persistence
boundary without losing progress or duplicating a completed fake effect.

## Phase 3 — Sandboxed Lua and deterministic replay

### Objective

Make Lua the workflow language while keeping all effects durable.

### Deliverables

- Vendored Lua dependency and C++23 module wrapper.
- Per-evaluation Lua state with memory and instruction/time ceilings.
- Restricted standard libraries and denied dynamic-loading surfaces.
- Frozen, tested host-function registry.
- Frozen workflow-definition storage with source hash and compatibility version.
- Canonical JSON bridge with deterministic object ordering.
- Explicit stable command-key contract.
- Replay interpreter that returns recorded results and emits at most one new
  command per evaluation.
- Nondeterminism diagnostics for key, type, order, or input mismatch.
- Owned-child, parallel failure, signal, cancellation, resource-ceiling, and
  `continue_as_new` semantics.
- Initial `workflow`, `timer`, `context`, and fake-activity Lua APIs.
- Workflow validation and graph/command preview command.

### Verification

- Denied `os`, `io`, process, environment, network, filesystem, random, time,
  package, debug, and dynamic-load access.
- Memory exhaustion and runaway-loop termination.
- Replay after the source file on disk changes uses frozen stored source.
- Recorded commands do not dispatch again.
- Changed command ID, input, order, and type produce nondeterminism without a
  new effect.
- Child-run command identities remain stable across replay.
- Long history rolls over while preserving root-run, provenance, and budget
  lineage.

### Exit gate

A checked-in Lua workflow runs, sleeps durably, calls fake activities, branches
on recorded results, survives restarts, and completes through replay.

## Phase 4 — CLIProxyAPI model client and routing

### Objective

Add model connectivity and deterministic role-profile routing independently of
the full agent/tool loop.

The transport foundation, SSE framer, provider-neutral failure classifier, and
OpenAI chat stream normalizer are implemented. The normalizer covers bounded
text, usage, finish reasons, in-stream errors, and fragmented tool calls. Model
discovery, request construction, capability routing, durable attempts, and
same-route retry plus safe Auto failover execution are implemented. ADR-0017
accepts the SQLite trust,
discovery-refresh, qualification, deterministic initial preference, frozen
provenance, and stale-readiness contract. Its schema and repository transaction
surface, seed qualification, daemon refresh orchestration, and authenticated
typed/catalog command surface are implemented; the installed proof remains
open.

The first milestone of the reviewed multi-provider registry and console-picker
expansion is complete. ADR-0025 and ADR-0026 are accepted, and the daemon now
contains a reviewed exact 34-identity manifest with five supported identities
across OpenAI, Anthropic, and Antigravity. Compiled adapter-profile bindings and
credential-free compatibility tests gate every supported identity, including
exact response-identity validation. This milestone establishes executable
trust evidence. The second milestone is also implemented in the durable
substrate: reversible migration 0015, reviewed multi-provider seed
reconciliation, append-only per-console Auto/pinned selections, immutable
turn-routing snapshots/candidates, bounded union catalog list/explain queries,
and durable catalog-revision replay now have populated upgrade/downgrade and
repository coverage. The catalog substrate now preserves reviewed capability
tri-states and reconstructs trust, readiness, pin eligibility, exact discovery
and qualification lineage, owner-authorized current selection, and bounded
historical frozen-use provenance without exposing provider payloads or secrets.
Catalog list and explain results share the same atomic revision, refresh,
registry, inventory, and readiness envelope, including failed/stale refresh and
manifest-only boundaries, so command layers cannot explain an entry against a
different authority snapshot.
M3 is complete: selection-aware admission and provider-specific runtime
dispatch consume frozen candidates under the accepted Auto/pin fallback rules.
M4 is also complete: additive catalog list/explain, current-selection,
selection-mutation, and catalog-watch operations are mapped through the daemon
service and loopback transport; catalog-v9 exposes the four daemon-owned model
commands; the REPL completes and safely renders their structured outcomes; and
catalog, selection, and watch capabilities are readiness-gated. M5 is complete:
the floating TUI picker, reducer/controller state, daemon selection/catalog
rehydration, watch-driven reload, filters, explanations, refresh, apply/cancel,
reconnect, and picker integration coverage have landed. The M6 deterministic
fake plus host-native and installed interactive scenarios have also landed,
covering multi-provider qualification, commands, picker refresh, Auto fallback,
pin blocking, ambiguous recovery, reconnect, and workflow isolation. This
documentation closeout records those results. Final aggregate release-gate
verification has passed, closing GAP-009 and GAP-013. Durable schema or client
presence alone still advertises no capability.

### Deliverables

- OpenAI-compatible CLIProxyAPI client using the Centurion development endpoint.
- Streaming response normalization.
- Coroutine-backed model streaming with bounded buffers, cancellation, and
  deadline propagation.
- Model discovery from `/v1/models`.
- Project-owned model capability registry and endpoint adapters.
- Role and model-profile configuration.
- Deterministic candidate filtering and ordering.
- Model health, cooldown, and circuit-breaker state.
- Failure classifier for rate limits, quota, transport, `5xx`, invalid response,
  context limits, and safety refusal.
- Durable model attempts, usage, and routing rationale.
- Durable model-turn states for partial, complete, and ambiguous responses.
- Snapshotted capability registry, prompt adapter, tokenizer, and tool-schema
  versions.
- Short-wait retry and cross-model failover policies.
- A fake CLIProxyAPI server covering every classified outcome. The reusable
  scripted server and its base contract tests are implemented; classified
  client outcomes are added as each production classifier lands.

### Verification

- An orchestration profile can prefer an Opus-class model while a coding
  profile prefers a GPT implementation model.
- A short `Retry-After` creates a durable timer.
- A long rate limit selects the configured compatible fallback.
- Safety refusal does not trigger provider-shopping.
- Candidate ordering and concrete selection reproduce from stored inputs.
- Retry ceilings prevent CLIProxyAPI and Centurion from creating a retry storm.
- Failover excludes partial unaccepted content and reuses committed tool results.

### Exit gate

A durable model activity records its preferred attempt, fails over under a
simulated quota condition, and completes through a fallback with a complete
routing audit.

## Phase 5 — Agent sessions, prompts, context, skills, and tools

### Objective

Turn model calls into bounded, resumable logical agent assignments.

### Deliverables

- Agent-role registry and response-schema validation.
- Logical agent sessions with multiple model attempts.
- Prompt compiler with explicit authority ordering.
- Repository-instruction discovery and snapshotting.
- Metadata-only skill catalog and trigger resolution.
- Complete selected-skill loading plus routed reference loading.
- Skill snapshot and resume policy.
- Typed context records, selection, token estimation, and capsule compilation.
- Context authority, trust, sensitivity, source-revision, validity, and
  required/optional metadata with injection regression fixtures.
- Provider-neutral agent checkpoints.
- Tool registry, schemas, authorization, and idempotency keys.
- One compiled `workspace.read_file.v1` definition with
  `filesystem.workspace.read`, immutable agent tool snapshots, and frozen
  version-1 path/read/result/call/continuation/deadline/queue limits.
- Tool effect classes, granular capabilities, sandbox/resource policies, secret
  references, and reconcilers.
- Unified configuration precedence, snapshot, reloadability, and secret-reference
  model.
- Recorded model/tool loop with no repeated completed tool effect.
- Workspace records and scoped read/write modes.
- Explicit registered-root selection with no cwd inference; stack-owned exact
  read/write installed binds with resumable compensated add/remove; and
  daemon-owned handle-relative regular-file reads whose mounted visibility
  grants no model write capability.
- Canonical `workspaces`, `workspace_grants`,
  `console_session_workspaces`, `tool_definitions`, `agent_tool_snapshots`,
  `tool_calls`, and `tool_call_attempts` schema evolution through a reversible
  migration pair.
- Generation-fenced, single-assignment tool results, fail-closed ambiguous
  dispatch recovery, exact committed-result continuation, and explicit
  archive/retention protection for replay-required bytes.
- Redaction before persistence.

### Verification

- Prompt snapshot identifies every instruction, skill, context item, tool, and
  response schema supplied to the model.
- A resumed session uses frozen skills by default.
- Failover receives a portable checkpoint without provider-private reasoning.
- A completed tool call is reused after a simulated stream disconnect.
- Installed add/remove either converges completely or restores the prior
  healthy mapping and registry state, and the resolved Compose model contains
  only the exact registered read/write roots.
- A reviewer profile cannot obtain write tools under the default policy.
- Context compaction retains decisions, risks, artifacts, outstanding work, and
  provenance while excluding redundant raw output.

### Exit gate

A planner or coder agent can use tools, checkpoint, fail over between compatible
models, resume after restart, and return a schema-valid terminal result.

## Phase 6 — Reference coder/reviewer workflow

### Objective

Deliver the first valuable deterministic orchestration pipeline.

### Deliverables

- Versioned built-in Lua workflows for:
  - dispatch planning;
  - one coding cycle;
  - deterministic repository gates;
  - optional test-coder expansion;
  - independent review;
  - reviewer-verdict routing;
  - durable user escalation;
  - final closeout.
- Closed reviewer-verdict schema.
- Hard review iteration cap.
- Role capability separation.
- Workspace base/head/diff capture.
- Structured context handoff between coder, test-coder, and reviewer.
- Optional Planar adapter for task brief, claim, heartbeat, completion, block,
  and context-record operations.
- Durable Planar integration outbox, reconciliation, idempotency, and conflict
  states; no cross-database atomicity claim.

### Verification

- Approve on the first pass.
- Multiple request-changes cycles followed by approval.
- Request-changes at the cap cannot loop again.
- Open question pauses durably and resumes after a client response.
- Abort preserves worktree, logs, model attempts, and findings.
- Daemon restart during coder, tool, gate, reviewer, retry, and interaction.
- The reviewer sees requirements, diff, gates, decisions, and scope—not the
  coder's full transcript.

### Exit gate

Centurion can deterministically run one real coding task through implementation,
gates, independent review, bounded corrections, and completion.

## Phase 7 — Child workflows, worktrees, and parallel fan-out

### Objective

Support long plans with isolated concurrent work and deterministic fan-in.

### Deliverables

- Named child workflows with stable parent/child command identity.
- Bounded `parallel_children` API.
- Dependency-respecting wave planning and validation.
- Exclusive workspace/worktree ownership and leases.
- Per-lane coder/reviewer workflow execution.
- Heartbeats across long model and gate activities.
- Deterministic merge order, conflict detection, and escalation.
- Fan-in context capsule and final reviewer cadence options.
- Orphaned-worktree reconciliation and safe cleanup.

### Verification

- Two or more independent lanes run concurrently without shared-worktree edits.
- Serialized tasks never enter a parallel wave.
- Restart with partially completed waves resumes only unfinished lanes.
- Merge conflict pauses with durable evidence and no destructive auto-resolution.
- Parallelism, model calls, and tokens cannot exceed root budgets.

### Exit gate

A multi-wave plan runs across isolated worktrees, resumes after interruption,
and fans in deterministically with full lineage.

## Phase 8 — Dynamic workflow authoring

### Objective

Allow models to propose useful workflows without granting uncontrolled execution.

### Deliverables

- Workflow-author agent role and source response schema.
- Static validation of API names, capabilities, explicit command IDs, and
  declared budgets.
- Best-effort detection plus runtime enforcement of bounded loops and fan-out.
- Dry-run graph and maximum-resource preview.
- Operator-approval policy for generated definitions.
- Immutable generated definition versions and provenance.
- Optional explicit child-workflow adoption point.
- Compatibility checks for adopting a generated child during a run.
- Workflow validation diagnostics designed for model repair.

### Verification

- Reject general exec, raw network/filesystem access, undeclared capabilities,
  missing stable IDs, and budget escalation.
- Reject or safely stop an unbounded generated workflow.
- Identical accepted source produces an identical source hash and graph.
- A workflow cannot rewrite its own active definition.
- Adoption records author session, validation result, approval, source, hash,
  capabilities, and budget.

### Exit gate

An operator can ask an agent for a workflow, inspect its graph and resource
envelope, approve it, run it, and later audit the exact accepted source.

## Phase 9 — Operational UX and hardening

### Objective

Make long-running operation understandable, maintainable, and safe.

### Deliverables

- Stable versioned Protobuf API with compatibility and breaking-change checks.
- CLI run tree, session tree, logs, follow, model-routing explanation, budget,
  interactions, pause/resume/cancel, and recovery views.
- Client disconnect and reattach from an event cursor.
- FTS-backed search over redacted logs, messages, and context.
- OpenTelemetry traces, Prometheus-compatible metrics, readiness, queue/WAL
  saturation, model-health, and stuck-run signals.
- Retention, archive/export, pruning, WAL checkpoint, vacuum, backup, restore,
  and integrity-check commands.
- Metrics for run outcomes, activity latency, model health, failover, tool calls,
  tokens, and budget exhaustion.
- Database, Unix-socket, TLS, authentication, and RPC authorization hardening.
- Load, soak, corruption, and forced-crash test suites.
- Virtual clock, deterministic executor, transaction-boundary fault injector,
  state-machine property tests, invariant checker, and Protobuf/Lua/history
  fuzzers.
- Upgrade compatibility fixtures for migrations, events, workflow definitions,
  and non-terminal runs.

### Verification

- Multi-day soak with injected provider and daemon failures.
- Coroutine leak and suspended-frame accounting remains at zero after repeated
  cancellation, reconnect, failover, and shutdown cycles.
- Database remains queryable while workflows and log followers are active.
- Backup and restore preserve resumability and audit relationships.
- Retention cannot delete data required by a live run or capsule provenance.
- Upgrade an older database containing non-terminal runs and resume compatible
  workflows.

### Exit gate

Centurion can be operated as a dependable local daemon rather than a development
demo.

## Phase 10 — Schedules and external triggers

### Objective

Start workflows from durable time- and event-based definitions without coupling
trigger state to individual run execution.

### Deliverables

- First-class once, cron, and interval schedules.
- Enable/disable, next-fire calculation, history, and durable missed-run policy.
- Explicit overlapping-run and coalescing behavior.
- Authenticated webhook trigger with idempotent delivery.
- Extension points for repository, Planar, and filesystem events.
- Trigger quotas, audit records, and operator inspection commands.

### Verification

- Restart before and after a fire boundary creates exactly one logical run.
- Clock jumps and missed intervals follow recorded policy.
- Duplicate webhook/event delivery does not duplicate a run.
- Disabled schedules and exhausted quotas cannot dispatch.

### Exit gate

Schedules and triggers create ordinary workflow runs through the same durable
start path used by embedded and RPC clients.

## Cross-cutting workstreams

### Documentation

- Keep product, technical, data-model, roadmap, ADRs, CLI reference, Lua API
  reference, configuration reference, and operator recovery guide synchronized.
- Include runnable workflow examples and failure/recovery walkthroughs.

### Security

- Threat-model generated Lua, prompt injection, tool authorization, path
  confinement, persisted secrets, malicious repository content, and model
  safety-refusal handling.
- Test the exact Lua host allowlist and role/tool capability matrix.

### Compatibility

- Version database migrations, workflow history payloads, Lua host APIs, prompt
  schemas, tool schemas, and model adapters independently.
- Keep replay fixtures from every released workflow compatibility version.

### Performance

- Measure replay time, prompt compilation, log write amplification, WAL growth,
  context selection, FTS indexing, and large run-tree queries.
- Add snapshots or projections only when measurement shows replay/query cost,
  while preserving append-only history as the authority.

## MVP boundary

MVP delivery is incremental:

- **Kernel developer preview:** walking skeleton 1 proves SQLite history,
  Protobuf in-process control, frozen Lua replay, fake activities, auto-resume,
  and cursor-based events.
- **Agent developer preview:** skeletons 2 and 3 add one persisted model activity
  and one idempotent tool turn. Model failover is not required yet.
- **Sequential workflow MVP:** skeleton 4 adds the coder/gate/reviewer loop,
  prompts, selected skills, context capsules, workspaces, durable interaction,
  logs, and hard iteration caps.
- **Remote MVP extension:** skeleton 5 adds authenticated TLS, registered remote
  workspaces, authorization, artifact policy, and stream reconnection.
- **Resilience MVP extension:** skeleton 6 adds cross-model failover and portable
  checkpoints after the single-model state machine is proven.

Parallel fan-out, LLM-authored workflows, schedules, rich search, and archival do
not delay the sequential workflow MVP.

## Open sequencing decisions

- Whether the Planar adapter belongs in the Phase 6 MVP or immediately after it.
- Whether mutual TLS, short-lived bearer credentials, or both ship in the first
  remote-access release.
- Whether context capsule compilation initially uses deterministic templates or
  a dedicated inexpensive model profile.
- Whether dynamic in-run child-workflow adoption ships with Phase 8 or remains a
  later hardening item.
