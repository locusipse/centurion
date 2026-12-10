# Centurion library consumption

## Status and scope

**Superseded 2026-12-05 by [direction.md](../direction.md). Historical; not authoritative.**

Accepted Centurion-only runtime-extraction design, governed by
[ADR-0042](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0042-consumer-boundary-for-library-consumption.md), which
supersedes [ADR-0041](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0041-embeddable-runtime-and-registered-extensions.md).
Inspection baseline: `9ed54f31`, 2026-09-06; working tree clean before this proposal.
Source and existing tests were inspected before implementation. Public runtime
composition is now owned by `src/lib/runtime/` as `centurion::runtime`; its
module name remains `centurion.daemon` while source-consumption/package export
work is completed in the following milestone. The stock host owns command-line
policy, signal handlers, and exit policy.

This document owns integration boundaries and delivery gates. Workflow replay
semantics remain in [workflow-engine.md](workflow-engine.md); runtime architecture
in [tech-spec.md](tech-spec.md); wire authority in [transport.md](transport.md).
The consumer-facing *procedure* those boundaries imply — prerequisites, source
consumption, extension authoring, bundle installation, runtime configuration,
upgrade, and recovery — is [consumer-integration.md](consumer-integration.md);
this document stays the authority on what is public, what is built, and what is
open, and the guide links here rather than restating it.

## Implementation status

| Capability | Status | Evidence / delta |
|---|---|---|
| Embeddable lifecycle | Built | `src/lib/runtime/engine.cppm`: initialize/running/shutdown and caller stop token; the stock daemon remains a thin process host. |
| Registered activities | Partial | `src/lib/extension/extension.cppm`: public `centurion.extension` module exports an abstract per-attempt `activity_handler` interface, an immutable `activity_descriptor` (namespaced identity, contract version, schema digests, effect class, required capabilities, concurrency ceiling), and a `registry` that adapts a registered/authorized factory into `centurion::activity::activity_registration`. Registration and authorization are separate steps; every adapted dispatch re-checks authorization, the frozen effect class, and requested-capability containment, and bounds live handler instances per descriptor. `centurion.lua`'s `durable_v3` host surface (`lua-5.5-v3`) now resolves a scheduled activity's effect class and pinned contract row from this registry through `lua::make_contract_resolver`/`extension::record_contract_ids`, refusing an unknown or unauthorized contract before scheduling; every older host surface keeps emitting the legacy `pure`, contract-less command unchanged. `lua-5.5-v4` (task 6739, [ADR-0054](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0054-journaled-lua-liveness-holds.md)) is registered on the same gate and resolves contracts identically, adding only the journaled liveness-hold pair. |
| Persisted contract identity | Built | Migration 0024 and [ADR-0044](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0044-persisted-activity-contract-references.md): immutable `activity_contracts` rows plus a nullable `activities.contract_id` whose null value is the legacy builtin contract. Recording is idempotent on the whole frozen tuple; a worker claims only pinned activities whose contract it resolves exactly, so a missing implementation is never claimed, leased, dispatched, or failed; `extension::missing_contracts` classifies blocked contracts as unregistered, incompatible, or unauthorized without dispatch. `workflow::activity_command` carries the pinned reference; `centurion.lua`'s `durable_v3` surface now produces it for a new scheduling decision, while a replayed command reuses the recorded row rather than re-resolving, so an uninstalled or redefined extension never changes what an already-committed run meant. |
| Durable extension evidence | Built | Migration 0025 and [ADR-0045](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0045-fenced-durable-extension-evidence.md): immutable `activity_effect_records` keyed by `(attempt_id, operation_key)`. `activity_repository::publish_effect_record` is idempotent on identity and content and refuses changed content; an obsolete generation refuses an intent or checkpoint but records evidence as `documentary`, which documents a prior effect without reviving eligibility. Because no effect may start before its intent commits, a missing intent is the only proof of absence; a crash in the process-start window classifies as `ambiguous_start`, never as absence. Process identity is typed (`pid`, `start_token`, `process_group`, operation key), so `extension::classify_process_ownership` reports `reused` on a bare pid match and `unknown` when nothing was recorded or observed. `extension::load_evidence` hands a reconciler a value-typed `evidence_view` with no database handle, and `extension::reconcile` is a pure decision. `reclaimable_staged_objects` reclaims by reference, not by age. [ADR-0046](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0046-effect-evidence-admission-and-outcome-identity.md) supersedes ADR-0045 and tightens three rules on the same schema: a terminal record's `content_json` *is* the activity result, bare, because acceptance stores it verbatim; a terminal activity status is obsolete for admission whatever the generations say, so a handler that outlived a direct cancel cannot publish an admitted intent or checkpoint; and an attempt admits at most one operation, which is what keeps the per-attempt disposition from masking a second operation's unaccounted effect behind the first's terminal evidence. |
| Extension recovery and reconciliation | Built | `recover_expired` now classifies an expiring attempt from its committed effect records rather than from `dispatch_state` and the frozen effect class alone: terminal evidence admitted under a live fence parks the activity for acceptance instead of repeating a proven effect, even when the contract says repetition is safe, and an admitted intent contradicts `not_dispatched` so it can no longer grant a retry. `activity_repository::accept_reconciled_outcome` accepts a proven outcome exactly once, fenced on `reconciliation_required` and on the owning run's cancellation generation, settling the attempt's retained `uncertain` reservation in the same transaction so proven capacity is charged once. `extension::reconcile_recovered_activities` drives that from `activities_requiring_reconciliation`, and the activity supervisor's `after_recovery_` seam runs it after every recovery scan without `centurion.activity` depending on `centurion.extension`. A worker that loses the right to commit its result documents the attempt's outcome before unwinding, claiming terminality only for a handler that actually reached success, and publishes the bare result so a drained host and a finished one commit the same durable result. A handler that admitted an effect and then failed parks the activity as unresolved only where repeating the effect is unsafe: `pure` and `idempotent` keep their frozen contract and are retried, exactly as `recover_expired` returns one to `pending` on the identical evidence, so an activity's fate no longer depends on whether its worker returned or its host died. `evidence_view::proven_outcome` presents proof scoped to a `resolved` attempt and prefers an `admitted` record over a `documentary` one, so an earlier documentary record cannot mask genuine proof published later and park the work permanently. Documentary proof is refused at the durable boundary, not only in the reconciler. |
| Process-start attestation | Built | `extension::attest_process_start` supplies ADR-0045's deliberately unbuilt `start_token` from the kernel's own process start marker -- `/proc/<pid>/stat` field 22 paired with the boot identifier on Linux, `proc_pidinfo`'s BSD task info on macOS -- through platform interfaces already available to the process, adding no dependency. A host that cannot obtain a trustworthy marker records that fact: `evidence_publisher::publish_process_start` then commits a checkpoint carrying **no** typed identity and saying `"attested":false`, so `classify_process_ownership` reports `unknown` rather than comparing two substituted placeholders and concluding `owned`. `service::reclaim_evidence_staging` performs the reference-aware staging sweep, asking the store which confined objects nothing references and owning the deletion itself. |
| Durable workflow execution | Built | `src/lib/workflow/`, `src/lib/lua/`, and existing workflow tests provide the execution authority that the runtime composes. |
| Consumer-selected workflow admission | Built | Migration 0026 and [ADR-0047](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0047-host-installed-bundle-admission.md): immutable `workflow_bundles` rows are installed by the host process through `store::bundle_repository::install` — no RPC installs one — and `RunService.StartBundleRun` / `ListWorkflowBundles` admit and enumerate them behind the `centurion.workflow.bundles` capability key. A start names `name@version` rather than an opaque definition identifier; an unknown bundle and an unauthorized principal return the byte-identical non-leaking refusal; caller input is checked against the bundle's declared input contract and may not carry a reserved `centurion.`-prefixed or `console_session_id` key at any depth. `bundle_run_admissions` gives a non-console run an owner, so `GetRun`/`WatchRun`/`follow_run` project another principal's run as absent, and schema triggers make a bundle admission and a console link mutually exclusive in both directions. Every deterministic refusal commits a `failed` ledger row so a lost acknowledgement replays it, while a transient refusal commits nothing so a submission refused at the accepting-to-draining boundary stays retryable under the same identity. |
| Bundle admission lifecycle | Built | Migration 0028 and [ADR-0048](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0048-bundle-admission-lifecycle.md): a separate mutable `workflow_bundle_lifecycle` row per installed version (`installed`/`published`/`retired`) alongside the immutable bundle rows, written only by `store::bundle_repository::publish`/`retire`/`uninstall`, which are host-process capabilities exactly as installation is. A partial unique index makes at most one published version per name structural, so an upgrade's demote-and-promote is atomic and an invalid publication leaves the previous selection intact; rollback is publication of an older version rather than a reversal and rewrites no installed row, definition, admission, or run. Retirement is terminal at the schema and is never a deletion: a schema trigger refuses any new admission naming a withdrawn version (failing closed on a missing lifecycle row too) while every run it already admitted keeps its frozen source, contract, and owner and stays readable. `uninstall` retires every version of a name in one set-based update, draining admission without deleting anything, and an empty catalog is valid. `ListWorkflowBundles` excludes retired versions inside the query and reports the selection through the appended `WorkflowBundle.published`; the appended `StartBundleRunRequest.use_published_version` starts whatever the host published. `start_bundle_run` refuses a withdrawn version with the byte-identical non-leaking `not_found` an unknown bundle gives, durably. |
| Bundle-admitted run control | Built | [ADR-0057](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0057-bundle-admitted-run-control.md) (task 6576): `PauseRun`/`ResumeRun`/`CancelRun` accept a request naming no console session and authorize it against `bundle_run_admissions`, so the principal that started a bundle run may control it. Before this, `authorized_control_target` was one query over `console_sessions INNER JOIN console_run_links`, which a bundle-admitted run can never match — its console link is forbidden by schema fence in both directions (ADR-0047) — so the only kind of run a consumer shipping no C++ can create could be started and watched but never stopped. The two authorization bases are selected by what the request declares and are NEVER tried in turn: a fallback would let a caller denied on a console-linked run reach it by omitting the field. A caller that did not admit the run gets ADR-0047's byte-identical non-leaking `not_found`, so a control refusal is not an existence oracle either; a present console session must still be a canonical identifier. The console session stays inside `canonical_control_request`'s digest, so a console-originated and a bundle-admitted control of the same run are distinct ledger identities — they are authorized on different evidence and replaying one must not answer for the other. No migration and no wire change: `console_session_id` was only ever an authorization input, and an empty string is already representable. `AnswerInteraction` still requires a console session. |
| Config-driven bundle evaluation | Built | [ADR-0056](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0056-stock-daemon-composes-a-registry.md) (task 6912): a daemon configured with `bundles_dir` composes an `extension::registry` and hands the runtime a share of it, which is what registers the `lua-5.5-v3`/`lua-5.5-v4` contract-resolving evaluators (ADR-0052 gates that whole composition on the field being set, and `src/cmd/daemon` never set it). Measured before the fix against v0.1.0-alpha.2: the daemon installed the bundle, advertised it, ADMITTED a `StartBundleRun` — `workflow_runs` at `runnable` — and never evaluated it, retiring on idle grace with the run still pending; every observable step succeeded while the work silently did not happen. The registry is EMPTY, which suffices because the gate is on its existence rather than its contents; a workflow naming a contract nobody implements now fails to resolve it, a diagnosable refusal rather than a run that never starts. Gated on `bundles_dir` so a console-only daemon keeps its previous composition byte for byte, which is ADR-0052's argument against advertising a version a host can dispatch nothing through. The narrowed `resolvable_contracts_` is safe because the daemon's own stock activities carry a null `contract_id` and the durable filter is `contract_id IS NULL OR contract_id IN (...)`. Verified end to end from Planar: `planar-execute submit` returns the workflow result on stdout, exit 0, run `completed`. Whether the shipped daemon should register stock activity contracts (a `command.exec` a bundle could schedule) is deliberately left to its own ADR. |
| Config-driven bundle installation | Built | [ADR-0055](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0055-configured-bundle-directory.md) (task 6718): the stock `centuriond` installs and publishes bundles from the directory named by its closed `bundles_dir` configuration key, after migrations and before anything serves, so a consumer that ships **no C++ at all** can offer workflows. Each immediate subdirectory holding a `bundle.json` is one bundle; the manifest is closed (an unknown key is refused, never ignored, so a typo'd `authorized_principals` cannot silently produce an inert bundle diagnosed later as an authorization puzzle) and names `schema_version`, `name`, `version`, `entry`, `lua_version`, `engine_version`, an inline `input_contract` object, and `authorized_principals`. Both digests are computed by the daemon from the bytes it installs rather than stated by the manifest, and the contract is minified to a canonical rendering so incidental whitespace cannot fork the identity. This is the same `store::bundle_repository::install` path ADR-0047 fixed as a host-process capability — it is not an RPC and no caller can reach it; what changes is *who* is the host. Installation stays idempotent on the frozen tuple, so a restart over an unchanged directory installs nothing and an edited workflow under an installed `name@version` is refused as the redefinition it is; any malformed bundle aborts startup naming its directory rather than leaving a partially-installed catalog that ADR-0047's non-leaking `not_found` would disguise. An empty or unset key installs nothing and is not an error. The command policy plan 983 will project durably is deliberately not part of this: it has no table yet (task 5793). |
| Reusable protocol client | Built | `centurion::client` (`src/lib/client/`, task 6471; standalone-linkability fixed under task 6477) is a public library target exposing typed `resolve_endpoint`/`start_run`/`start_bundle_run`/`list_workflow_bundles`/`probe_bundle_capability`/`get_run`/`watch_run`/`cancel_run`/`answer_interaction` operations over the owner-only Unix gRPC transport, reusing `RunService`/`InteractionService`'s existing canonical semantics unchanged. It links no execution component (no `centurion::store`, `centurion::workflow`, `centurion::model`, `centurion::activity`, or `centurion::extension`); `cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule enforces that structurally at every configure. `CancelRun` is now armed on the Unix listener (transport exposure only); `InteractionService` is not registered there, so `answer_interaction` reports that absence as a classified `unimplemented` rather than a hang or a guess. `src/cmd/cli/` retains its own gRPC ingress for the CLI's existing `run start`/`show`/`watch` commands; wiring the CLI onto this shared client is follow-up work, not required for the library-consumption boundary itself. The target's archive is now *standalone*-linkable, which it previously was not: `client_bridge.cpp` is a plain translation unit by necessity (generated Protobuf/gRPC headers do not compile inside a module unit), and instantiating `std::stop_callback` there left `libcenturion_client.a` referencing libc++'s `__atomic_unique_lock::__set_locked_bit` -- a `_LIBCPP_HIDE_FROM_ABI static constexpr` member present in no libc++ library -- without emitting it. Every in-tree executable resolved that by accident, because each also links `centurion::runtime`, `centurion::async` or another archive that does emit it; a consumer linking only `centurion::client`, which is precisely what this target promises, could not link on the pinned Linux toolchain at all. The `cancellation_source`/`cancellation_registration` seam (`client_types.hpp`) moves the `std::stop_callback` into `client.cpp`, the module implementation unit, leaving cancellation scoping per reconnect attempt exactly as it was. There is no consumer-side remedy for the original defect -- no flag and no library supplies that entity -- so it had to be fixed on the target rather than documented as a precondition. An audit of every `libcenturion_*.a` for undefined libc++ symbols that are neither self-defined nor defined by any libc++ library found the same latent defect in exactly three further archives -- `centurion::daemon_grpc_inprocess`, `centurion::daemon_grpc_tls` and `centurion::daemon_grpc_unix`, all plain-TU gRPC adapters. None is consumer-facing and nothing links any of them alone, so nothing fails today; they are tracked as task 6725. Every other Centurion archive, `centurion::daemon_grpc` included, is self-contained. |
| Literal-data serialization/process boundaries | Built | `start_run` and `start_bundle_run` (`src/lib/daemon_service/run_service.cpp`) refuse input carrying invalid UTF-8 or an embedded NUL byte anywhere in a `Struct` (keys or nested values), and refuse input whose canonical JSON exceeds the run's own admitted `input_bytes` ceiling — both before any run or admission effect commits, and neither ever names the offending field or echoes its content, so a credential inside a *rejected value* is not placed in a diagnostic. `start_bundle_run` additionally names two caller-controlled *field names* in a durable refusal — a spoofed reserved key and a bundle-undeclared field — after confirming (in that order) the whole input is valid UTF-8 with no embedded NUL, and bounds the echoed name to a fixed byte length so an oversized name cannot itself push the formatted diagnostic over the canonical message-byte cap. For `start_bundle_run`, both refusals sit after `bundle_repository::replay_start` (ADR-0048's corrected, positional framing of task 6472's F1 lesson), so a caller whose start already succeeded replays it regardless of a subsequently shrunken ceiling or a withdrawn bundle. `centurion::client`'s `start_run`/`start_bundle_run` (`src/lib/client/client_bridge.cpp`) and the CLI's gRPC/TCP ingress no longer interpolate a rejected input JSON string into a parse-failure message. No shell or subprocess boundary exists anywhere in `src/lib`/`src/cmd` to interpolate literal data into; the vendored CLI argument parser (`etc::argpcli`) already treats `--` as end-of-options, so an option-like filename argument is never misparsed as a flag. |
| Library-only runtime build | Built | `centurion::runtime` is source-consumable through `add_subdirectory()` with both stock command targets disabled; `tests/source_consumer/` configures, builds, starts, and drains that separate consumer. |
| Independent-consumer acceptance | Built | `tests/source_consumer/extension_fixture/` (task 6477, scenario 2687) is a separate consumer superproject that builds a thin host on `centurion::runtime`/`centurion::extension`/`centurion::store`, implements `extension::activity_handler` itself, installs and publishes a `lua-5.5-v3` bundle, serves the owner-only Unix listener, and spawns a genuinely separate caller process linking only `centurion::client` that starts the bundle and validates a result only the consumer's handler produces. The staged Centurion checkout is deleted before either process runs, migrations come from an installed prefix, and a negative case proves the command-application-private `centurion.daemon.config` is unreachable -- matching the compiler's diagnostic on the module name with a right boundary, because a bare substring match also accepts a mistyped `centurion.daemon.configX` and so would pass for the very fixture bug it exists to exclude. `tests/runtime/extension_composition_tests.cpp` carries the same composition's fast in-tree controls, so the regression guard on a public configuration field does not depend on a scenario that rebuilds Centurion: an unset field leaves the run untouched, a registry implementing a different contract registers `lua-5.5-v3` and durably refuses the run, and a registry implementing the named one completes it with a consumer-produced payload. `tests/consumer/` (task 6478, scenarios 2687/2688/2689/2690) carries the remaining consumer acceptance, driven through `centurion::client` against a real owner-only Unix listener and, where execution matters, a real `daemon::runtime` composed with a consumer-owned registry. It is in-tree for the same reason the composition controls are: none of these properties needs a second Centurion build to be true, and the whole suite costs about 40 s against the out-of-tree scenario's ~375 s. **Reconnect**: a consumer that has accepted sequences up to *N* resumes strictly after *N* -- asserted as an exact sequence vector, so a duplicate and a gap are both failures -- across a listener generation destroyed mid-stream and re-created on the same socket path, which is the only shape ADR-0049 permits, and `watch_run` spans that break internally as well as under caller-driven resumption. **Cancellation**: stopping a follow ends the observation within milliseconds of a 30 s deadline and leaves the run at exactly the status and durable head it had, which is the first real exercise of task 6477's `cancellation_source`/`cancellation_registration` seam through a consumer; cancelling the run itself, through selected-console lineage, keeps its empty result and fences a late completion out of both the projection and the replayable history. **Crash recovery**: a host `SIGKILL`ed with an attempt claimed and no result accepted leaves a consumer a run that is neither completed nor failed nor cancelled, with both terminal payload fields empty and no terminal event invented, while the same request identity still replays the same run -- and the same reopened surface does report a terminal decision once one is genuinely committed, so that silence is information rather than an artifact. **Liveness holds**: the retirement decision is taken over real `observe_retirement_evidence` with a consumer-held hold, an explicit shutdown proceeds through it, and destruction alone releases it; a host killed between two sequential activities is resumed by a second host that dispatches the outstanding activity and not the committed one. **Validated results**: a `result_nullable_` contract's `null` result completes and replays, the identical handler under a non-nullable contract is refused `invalid_result`, and a handler returning no result at all is refused `invalid_handler_result` even under the permissive contract -- three spellings, so "an absent required result is a schema failure rather than equivalent success" is not satisfied by one boolean flip. Two consumer-facing defects this suite surfaced -- a run's failure reason reaching no client surface, and a result's JSON not being byte-stable across reads -- are recorded under "Client and local transport" below rather than fixed here. Where host-installed bundle admission sits relative to the runtime boundary is task 6723's. |
| Dependency/resource packaging | Built for source consumption | `CENTURION_MIGRATIONS_PATH` selects an explicit resource directory; installed reversible migrations and the consumer fixture prove startup after the compiled fallback path is absent. FTXUI remains CLI-only, so library consumers do not compose terminal targets. A separately installed CMake package and prebuilt ABI remain deferred. |
| Effective configuration and run budgets | Partial | `src/lib/runtime/policy.cppm` resolves closed profile/invocation precedence, exposes redacted provenance and a stable fingerprint, and `runtime_configuration` freezes the resulting canonical policy and resource ceiling on run and console admission. [ADR-0043](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0043-durable-run-resource-reservations.md) governs durable reservation settlement and recovery. |
| Effectful Lua extensions | Partial | `src/lib/lua/lua.cpp`'s `durable_v3` surface resolves effect and pinned contract from registered extensions instead of a caller-controlled assertion; every surface, `durable_v3` included, still fixes one attempt and no timeout per activity. |
| On-demand shared host | Partial | `src/lib/host/` and [ADR-0049](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0049-on-demand-shared-host-ownership.md): `centurion::host` establishes exclusive startup, ownership lifetime, bounded readiness, profile/catalog compatibility, and stale-endpoint recovery (task 6474). One owner per canonical protocol/state identity holds a kernel-owned `flock` for its process lifetime, so exclusivity is one syscall and a crashed owner frees the identity with no sweep and no timeout. The identity keys on the resource exclusive startup protects, so one database is one lock: the configuration fingerprint is checked but does not partition, and two profiles over one database therefore contend and the loser is refused rather than both starting. The socket path is a single fixed name shared by every identity and is deliberately not partitioned — an accepted boundary recorded in ADR-0049. Readiness publishes an atomically renamed owner-only endpoint record carrying the identity, socket target, per-instance id, catalog digest, and the owner's process claim from `extension::attest_process_start`; a host that cannot attest itself publishes **no** typed identity, so `classify_process_ownership` answers `unknown` rather than matching a placeholder. Reclamation requires the lock, so pid evidence can veto but never authorize removing an endpoint, and an incompatible live host is reported rather than displaced. `host::verify_session_current` re-establishes liveness through the lock rather than trusting a matching instance id, because a crashed owner never retracts its record; it separates `instance_retired` (the bound instance is gone) from `incompatible` (a different instance replaced it). Idle retirement (6475, [ADR-0050](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0050-host-retirement-and-admission-drain-serialization.md)) and bounded shutdown (6476, [ADR-0051](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0051-bounded-shutdown-and-the-independent-force-deadline.md)) are built; `host::lifecycle_state` is load-bearing rather than vocabulary. Admission is serialized against draining by a lease the durable write holds; a second `quiescence_lease` class extends the drain over the durable writes that take no admission lease, taken at the transport edge for the whole of every mutating call because a wait -- unlike a decision -- need only strictly enclose the write; all four composed transports now carry both probes and lease every durable mutation they serve, and bundle installation -- a host-side call no transport probe can reach -- is the one residual gap, named with its remedy in ADR-0051. `drain_for` bounds the wait and stops nothing on a timeout, and `shutdown_host` derives its outcome from that drain rather than assigning one, so bounded termination cannot claim success. A `force_deadline_watchdog` independent by construction -- its own thread, its own mutex, no reference to anything destructible -- enforces the process deadline while a non-yielding handler holds the runtime executor, and ends the process rather than a handler. | **Composed as of M6**: `src/cmd/daemon/lifecycle.cppm` ([ADR-0053](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0053-daemon-composed-host-lifecycle.md), task 6740) carries the first production link edge to `centurion::host`, so a continuous `centuriond` serving the owner-only local socket wins its identity through `acquire_host`, publishes a record whose `idle_retirement_ms_` is the policy it actually applies (the loop reads its grace back from the record), opens admission only once every required hold is re-established, re-takes `classify_retirement` over real `observe_retirement_evidence` on every poll, and ends through `shutdown_host` with the force-deadline watchdog retained past the call that armed it. `centurion::runtime` composes none of it and keeps a link closure free of `centurion::host`, because the watchdog ends the *process* and the `flock` names this pid -- both authorities this document assigns to the process host, not to a library an embedded consumer linked. Two operator-visible steady-state changes come with it and are stated rather than implied. Two daemons over one database no longer both start: the loser **joins and exits 0** when it agrees on the profile fingerprint, and is **refused `incompatible` and exits 1** when it does not, because `identity_digest` deliberately excludes the fingerprint so that disagreeing callers contend for one lock instead of partitioning; the second exit stopped being latent with task 6741, which made the fingerprint vary with configuration. And a fully idle daemon, which previously blocked on a condition variable and issued no durable queries at all, now runs two per poll interval forever -- `non_terminal_runs`, which scales with the number of live runs, plus `activities_requiring_reconciliation` -- because an idle host cannot discover that it is idle without asking. The cadence is `lifecycle_options::poll_interval_`, one second by default since the decision it feeds sits behind a grace measured in tens of seconds; an explicit stop is not bounded by it. **Configurable as of M6**: task 6741 populates `runtime_configuration::{profile,invocation}_configuration_` at the daemon's invocation edge, so `{"idle_grace":"2000ms"}` in `~/.centurion/config` (profile tier) or `CENTURION_IDLE_GRACE=2000ms` (invocation tier) is the grace the host publishes and applies, the resolved value and its provenance are logged at startup before any run exists, and the effective-configuration fingerprint varies with it. An embedded consumer composes those two spans itself and is unaffected. **Holdable from a workflow as of M6**: task 6739 ([ADR-0054](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0054-journaled-lua-liveness-holds.md)) adds `workflow.hold(label)`/`workflow.release(label)` on a **new** frozen engine version `lua-5.5-v4`, so a workflow can defer idle retirement without a native extension. The pair is a *journaled decision*, not a host function that acquires: the evaluator destroys its `lua_State` at every suspension and re-executes the whole script on each evaluation, while `liveness_registry` counts rather than deduplicates, so a direct acquire would take a fresh hold per replay and the host would never retire. A decision is committed once, through the new `workflow_repository::append_run_event` seam, and reconstructed positionally on replay; a divergence fails the run as `nondeterministic`. Live holds are then *derived* -- `reconcile_liveness_from_history` folds each non-terminal run's journal by difference, holding exactly one hold per (run, label) -- immediately before every retirement decision and before admission opens. That single fold is both the steady state and post-restart recovery, and it is where release at run termination actually happens: a run that completed, failed, was cancelled or went nondeterministic simply leaves the non-terminal set, and a crashed host's registry dies with the process. A recovered hold is derived, never required (Planar decision 1098), so an unreadable journal row defers retirement rather than wedging admission. `lua-5.5-v4` is registered on the same gate as `lua-5.5-v3` -- only when a composition root supplies an `extension::registry`. All four transports take the probes as of task 6743 (`unix_listener` 6740, `tcp_listener` 6742, `tls_listener` and `inprocess_server` 6743), and a half-wired pair is refused at each listener's construction and at `engine::initialize` before any startup phase runs; the poll interval remains compiled rather than operator-configurable (task 6799).
| Integration liveness surface | Partial | `src/lib/runtime/engine-liveness.cppm` (task 6738): `runtime_configuration::liveness_holds_` hands the runtime a **share** of a `daemon::liveness_holds` bound to the `host::liveness_registry` ADR-0050 already built, following the ownership shape [ADR-0052](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0052-host-composed-extension-runtime.md) fixed for `extension::registry`. A hold is keyed by **run id plus caller label**, so two runs sharing one label are two registry names and a release drops exactly its own run's claim; `liveness_holds::status()` reports the total count and the distinct names held, including names the surface did not compose (the required-holds barrier counts plain integration names) rather than hiding them. Every hold is erased behind `std::shared_ptr<void>`, the same erasure `host::admission_lease` uses, so the surface carries no host type and `centurion::runtime` gains no link edge to `centurion::host` -- `cmake/architecture.cmake`'s `centurion_assert_link_closure_excludes` fails configuration if one ever appears in the integration-facing test target's closure, and `tests/architecture`'s `liveness-to-host` case is that guard's positive control. Labels and run ids are bounded at 64 bytes and restricted to `A-Z a-z 0-9 . : _ -`, refused at acquisition with a diagnostic that names the offending offset and byte in hex and never echoes it, so nothing hostile reaches a registry name, the status report or a log line. A composed key now carries a marker byte the charset excludes, and `parse_liveness_hold_key` recognises one only when that marker is present *and* both components pass the validation they passed on the way in (task 6751); a required hold named `acme/worker` is therefore reported whole rather than attributed to a run `acme` that does not exist. The registry is constructed by `centurion::daemon_lifecycle` ([ADR-0053](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0053-daemon-composed-host-lifecycle.md), task 6740), which is where the shipped composition lives. **Partial** because the hold surface is reachable only from a composition root today: the Lua-callable hold pair is task 6739 and ADR-0054. `tests/runtime/liveness_surface_tests.cpp` (host-free) and `tests/runtime/liveness_composition_tests.cpp` (bound to the real registry) are the paired controls. |
| Consumer integration guidance | Built | [consumer-integration.md](consumer-integration.md) (task 6479): the published journey — pinned source consumption, the four consumer-facing targets, extension authoring, host-installed bundles, runtime configuration, upgrade and rollback, and what a consumer may and may not conclude after a crash. Every command in it was executed from an empty directory against a fresh clone, and it names the open gaps (6723, 6728, 6729, 6730, console-less cancellation, the coupled transport gate) rather than describing a surface that does not exist. Consumer workflow conversion and external coordination are explained there as consumer-owned work and are implemented nowhere in this delivery. |
| Headless-agent extension | Planned | Existing model/tool loop is not a complete external agent-process adapter. |

## Architecture

```text
consumer application -> Centurion client -> local service -> integration host
                                                       | runtime library
                                                       | registered extensions
                                                       | durable Lua workflows
                                                       v
                                                 Centurion state
```

The host owns process lifetime. The runtime owns engine composition and durable
execution. An extension supplies an activity implementation through the public
abstract interface. The client owns no Lua VM, scheduling, or execution database.
Stock `centuriond` and an integration host exercise the same runtime. Consumer
workflow conversion, host wiring, and coordination state are outside this
document's scope; see [ADR-0042](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0042-consumer-boundary-for-library-consumption.md).

### Extension contract

The public contract covers descriptor, execution, and reconciliation. Final C++
signatures are a first-milestone deliverable. Registration transfers ownership
and closes before effectful recovery/admission. Capability checks and descriptor
validation precede execution; results are validated before durable acceptance.
Recovery distinguishes proven completion, safe retry, and unknown outcome.
No generic retry may repeat an ambiguous workspace mutation or agent attempt.

A handler publishes durable evidence through `extension::evidence_publisher`,
which is fenced by the claim that authorized its attempt. It must commit an
intent before it starts an effect: that ordering is what makes a missing intent
a proof that nothing happened, and it is the only negative knowledge recovery
has. Failure between creating a process and recording its identity is explicitly
ambiguous, and recovery reports that rather than inferring absence. Reconcilers
receive committed evidence as values; no repository or database handle crosses
the interface. One attempt admits at most one operation, and any evidence it
publishes as terminal carries the activity's result verbatim rather than a
description of it. See [ADR-0045](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0045-fenced-durable-extension-evidence.md)
as superseded by
[ADR-0046](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0046-effect-evidence-admission-and-outcome-identity.md).

Exact contract identity is persisted with commands under [ADR-0044](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0044-persisted-activity-contract-references.md),
and every activity row written before that migration keeps its legacy builtin
meaning. Frozen builtin workflows retain their engine/version semantics: the Lua
host's `durable_v3` compatibility version resolves effect and pinned contract
from validated registered metadata rather than a caller-controlled assertion
that an operation is pure, while `lua-5.5`, `lua-5.5-v1`, and `lua-5.5-v2`
continue emitting exactly what they always have. A replayed `durable_v3`
activity command reuses the contract already recorded for it instead of
re-resolving, so an extension uninstalled or redefined since scheduling never
changes what an already-committed run meant.

Composition is the *host's*, not the runtime's
([ADR-0052](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0052-host-composed-extension-runtime.md), task 6477). The host
builds an `extension::registry`, registers its descriptors and factories against
an executor it owns, authorizes them, and hands the runtime a share of that
ownership through `runtime_configuration::extensions_`. The runtime then records
each frozen contract tuple, adapts and registers every authorized name into the
`activity_registry` it already dispatches from, registers the `lua-5.5-v3`
evaluator resolving against that registry, and narrows the activity worker's
`resolvable_contracts_` to exactly the recorded rows.

Ownership sits with the host because ADR-0051 puts the supervision boundary
there: a factory, its executor, and everything it captures must outlive an
attempt that survives a bounded shutdown, which the runtime is specifically
required not to destroy. `lua-5.5-v3` is registered *only* when a registry is
supplied, because a host advertising a contract-resolving surface that can
dispatch nothing turns "this host does not speak that version" into "this host
speaks it and refuses everything". With the field unset the composition is
byte-for-byte the stock daemon's.

### On-demand lifecycle

One startup owner holds an OS-backed lock per canonical protocol/state identity.
Waiters join readiness with a bounded deadline and verify protocol, configuration,
and extension compatibility. Readiness follows registration and required recovery.
The lifecycle is starting -> accepting -> draining -> stopped.

The startup half is built (`src/lib/host/`,
[ADR-0049](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0049-on-demand-shared-host-ownership.md)). The lock is `flock`,
held by the host process itself for its whole lifetime, and it is the *only*
liveness authority: the winning caller becomes the host in its own process, so a
bootstrap that spawned a detached child would have to transfer lock ownership to
that child before publishing, and that topology is not supported. The bounded
readiness deadline binds waiters and is passed into the owner's launcher rather
than enforced against it, because abandoning a half-initialized owner means
releasing the lock while a runtime that already opened the database is coming up.
Recovery of an abandoned endpoint is a pure decision over three facts — whether
this caller holds the lock, what `extension::classify_process_ownership` says
about the recorded claim, and whether a record exists — in which a pid may veto a
reclamation but never authorize one. The retirement half is built too (`src/lib/host/retirement.cppm`,
[ADR-0050](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0050-host-retirement-and-admission-drain-serialization.md)), and
`host::lifecycle_state` is now load-bearing rather than vocabulary.

Admission and entry into draining share a serialized decision boundary, and it is
serialized by a **lease** rather than by a flag a caller reads:
`admission_gate::admit` hands one back and `begin_drain` does not return until
every lease taken before the transition has been released. The lease is held
across the durable write, so there is no branch in which a submission commits
into a host that has finished draining. A submission at that boundary is
therefore either durably committed, or refused transiently — the refusal commits
no request-ledger row, so the same durable request ID is admitted exactly once
against the next host that accepts. Returning from `begin_drain` proves no
admitted *submission* is in flight, which is narrower than "no durable write":
resumes, interaction answers, run control, console starts and bundle installs
take no lease, and bounding those belongs to the shutdown sequence (task 6476).
Only a deterministic decision about a request — an unknown or unauthorized
bundle, or an input the bundle does not accept — is durable
([ADR-0047](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0047-host-installed-bundle-admission.md)).

Under [ADR-0048](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0048-bundle-admission-lifecycle.md)'s positional rule the
`StartBundleRun` refusal sits *after* `bundle_repository::replay_start`, which
buys more than safety: a caller whose start already committed still replays and
still recovers its run id even while the host drains, and only a genuinely fresh
submission is refused. `StartRun` performs no in-service replay — `create_run`
replays inside its own transaction — so its refusal is necessarily ahead of the
ledger; ADR-0050 records that asymmetry, its bounded cost, and its closure.

An idle timer is configurable; 60 seconds is the default
(`host::default_idle_retirement`). Retirement is a conjunction: runnable work,
unresolved reconciliation, an armed retry timer, and any integration liveness
hold each defer it, and the configured grace is checked **last** — so a zero
grace retires only after safe idle rather than immediately. A run waiting on a
pending retry is covered by the *runnable-work* conjunct rather than the timer
one: retry timers are per activity, so such a run sits in `waiting_activity`,
and `run_status::waiting_retry` is currently written by no production path
([ADR-0050](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0050-host-retirement-and-admission-drain-serialization.md)). The
retirement decision is also not re-observed after draining begins; the run a
submission commits in that window is durable and is picked up by the next host
rather than lost, and closing the window structurally is task 6476's. Durably
parked user interactions survive retirement and retain nothing on their own; a
later answer resumes them on whichever host is running then. An integration that
genuinely needs the host to stay takes a `liveness_hold`, and
`admission_gate::open` refuses to leave `starting` until every required hold is
re-established, so a restart cannot admit work before it is equipped to run it.
An explicit shutdown proceeds through every hold.

A registered integration reaches that hold through
`runtime_configuration::liveness_holds_` rather than through `centurion::host`:
the composition root binds a `daemon::liveness_holds` to the registry it owns and
hands the runtime a share, and `runtime::liveness()` gives it back for the
runtime's whole lifetime (the share is taken at construction, because
`initialize()` consumes the configuration). `acquire(run_id, label)` returns an
RAII hold keyed by **both**, so two runs using one label hold distinctly and one
run's release can never drop a hold the other still needs; releasing twice, or
releasing a moved-from hold, is a no-op because releasing drops an erased
reference rather than decrementing a name. Zero holds is a positive answer that
permits retirement, not an absence of information: `status()` reports the count
and the names separately. Labels and run ids are bounded and charset-restricted
at acquisition, because a label reaches the registry name, the status report and
a log line. Client disconnection is not
workflow cancellation, and a passive watcher retains nothing: retirement
evidence is read from `non_terminal_runs`, which a follow stream never writes
to, so completed history cannot keep a host alive either. `client::watch_run`'s
durable cursor (above) resumes strictly after the last accepted sequence across
a retirement.

Retirement itself is ordered, and `retire_host` takes the session by value so the
order cannot be reversed by a caller: drain, retract the endpoint record, stop
serving, release ownership, terminate. Ownership is released explicitly and before
the terminate hook, because a host that stops serving but does not exit still
holds its `flock` and would strand the identity. Shutdown across autonomous timers
still requires a real external wake mechanism and is deferred.

An **explicit shutdown** (`host::shutdown_host`,
[ADR-0051](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0051-bounded-shutdown-and-the-independent-force-deadline.md)) runs
under two separate deadlines, enforced by two things that share nothing. The
graceful deadline (30 seconds by default) bounds a *wait* performed by the
shutting-down thread; the force deadline adds the force-stop grace (5 seconds by
default) and bounds the *process*.

Because cancelling a native in-process handler is cooperative and no library can
make a C++ method return, the drain is bounded and its timeout stops, clears, and
assumes nothing: the gate stays `draining`, the leases stay outstanding, and the
report says what could not be waited out. `shutdown_host` derives its outcome from
that drain rather than assigning one, so **bounded termination cannot claim
success** and `retirement_report` stays empty on the forced path. Returning from
`begin_drain` proves no admitted *submission* is in flight; the durable writes that
take no admission lease are covered by a second `quiescence_lease` class, taken at
the transport edge for the whole of every mutating call. An in-flight write that
took its lease commits and is waited for; one that had not is refused transiently,
writes nothing, and is admitted exactly once against the next host.

That covers the five mutating methods the owner-only Unix listener serves — run
cancellation and the four console mutations — and no more. The rest of ADR-0050's
list is still uncovered, and each gap is named with a remedy rather than left as
an accident. Bundle installation takes no transport lease because no RPC installs
a bundle; a host that wants its installs waited for takes `enter_write` itself
around them. Pausing and resuming a run, answering an interaction, and every other
mutation `tcp_listener` serves are uncovered because that transport takes neither
probe — it received no ADR-0050 admission wiring either — so covering them means
giving it both, which is tracked as task 6720. Nothing regresses meanwhile: the
shipped daemon composition sets neither probe on either transport, so the probes
matter only to the embedded host compositions that supply them.

The process deadline belongs to a `force_deadline_watchdog` that the process host
owns and that is independent of the runtime executor by construction: its own
thread, its own mutex and condition variable, no pointer to any handler, listener,
executor, gate, or store, and a single action contracted to end the process
immediately. It is armed *before* cooperative stop is requested, so a shutdown whose
first step calls into a handler that never returns is still bounded, and it
terminates the process rather than an individual handler — a graceful teardown at
the force deadline would unwind objects a running thread is still executing in. It
must outlive the `shutdown_host` call, because on the forced path it is what ends
the process afterwards.

A forced shutdown retracts its endpoint record, so no further caller joins, and
then deliberately does *not* stop serving, terminate, or release ownership: the
socket is still bound, and a released lock advertising a still-answering host is
ADR-0049's `indeterminate` state. The session is leaked so its destructor cannot
release it either, and the kernel frees the `flock` and the socket together when
the watchdog ends the process. Forced exit interrupts every run in that host and
records no outcome for any of them, so recovery classifies each interrupted
attempt from its own committed evidence and reconciles surviving descendants
rather than assuming a killed host killed its subprocess tree.

Cancellation moves the authoritative fence *before* the drain, not after it. Once
it has landed the activity is terminal, so a handler that outlives the shutdown can
admit **no new effect** — a late intent or checkpoint is refused `conflict`
([ADR-0046](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0046-effect-evidence-admission-and-outcome-identity.md)) — while
evidence of what already ran is still committed, so an uncertain surviving effect
stays visible for reconciliation instead of vanishing with the host that observed
it. What defeats the late *response* is the separate **acceptance** fence:
`accept_reconciled_outcome` refuses the proof whoever presents it, so the cancelled
run keeps its terminal outcome and its empty result. Publishing proof of what ran
and being allowed to act on it are two different fences, and only the second
decides what the run may do. Finally, ADR-0050's un-rechecked
retirement window is closed by *reporting* rather than by reversing: durable
evidence is re-observed after the drain and returned as `unresolved_work` — how
many runs were still non-terminal, how many were durably parked, how many
activities need reconciliation, and the distinct roots of the interrupted forest,
so descendants are accounted for from durable state rather than from the live
bookkeeping a forced exit destroys. An observation that fails reports *unknown*,
never *none*.

### Client and local transport

`centurion::client` (`src/lib/client/`) is the public protocol client (task
6471): typed operations reusing `RunService`/`InteractionService`'s existing
canonical semantics over the owner-only Unix gRPC transport, with no daemon
execution dependency. `resolve_endpoint`, `start_run`, `start_bundle_run`,
`list_workflow_bundles`, `probe_bundle_capability`, `get_run`, `watch_run`,
`cancel_run`, and `answer_interaction` are exported from `client.cppm`; the
implementation lives behind `client_bridge.cpp`, a plain translation unit that
reaches the generated gRPC stubs directly, exactly as the daemon's own
Protobuf-facing adapters do (see "The invariant that shapes everything" in
[transport.md](transport.md)).

`watch_run` follows with a client-local durable cursor and reconnects on a
transient transport failure (`unavailable`, `deadline_exceeded`,
`resource_exhausted`), resuming strictly after the last accepted sequence; an
empty history is a normal, valid stream. `probe_bundle_capability` negotiates
`centurion.workflow.bundles` directly with a bounded `ListWorkflowBundles` call
rather than through `Health.Check`, because the Unix listener routes no
`Health.Check` at all — it matches the capability-refusal message precisely so
"this deployment never armed the bundle surface" is never confused with an
unrelated `unavailable`.

The Unix listener's served surface grew to include `CancelRun` (task 6471):
transport exposure only, reusing `CancelRun`'s existing selected-console-lineage
semantics unchanged, the same class of change as arming the console surface
before it. `InteractionService` is not registered on that listener at all, so
`answer_interaction` receives gRPC's synthesized `UNIMPLEMENTED` immediately —
never a hang, and never guessed from the proto declaration as supported.
Because `CancelRun` and `AnswerInteraction` both still require a selected
console session, a bundle-admitted (console-less) run cannot be cancelled or
answered through any transport today; this is an unresolved consumer-facing gap
this task surfaced but did not close (see the open questions below).

Two further consumer-facing gaps were surfaced by task 6478's acceptance suite
(`tests/consumer/`) and are recorded rather than closed, because each changes
what every client observes and so belongs in its own decision:

- **A run's failure reason does not reach any client surface.** `workflow.cpp`
  commits a terminal `workflow.failed` payload spelling the code the store's way
  (`"code":"failed_precondition"`, `"internal"`, `"lua_runtime_error"`), but
  `run_service` parses that payload into `ErrorDetail`, whose `code` is an enum
  with `ERROR_CODE_*` JSON names, under `JsonParseOptions::ignore_unknown_fields`
  — so the unrecognized value is dropped rather than rejected. The event reaches
  the wire as `failed: { error: {} }`, and `GetRun`'s projected `error_json_` is
  a bare `{}` as well. A consumer therefore learns *that* a run failed and
  nothing about why, even though the classification is durably recorded on both
  the event and the attempt row. The neighbouring activity path does not have
  this problem: `activity.cpp::failed_payload` writes `protobuf_error_code(...)`,
  which is `ERROR_CODE_*`. `tests/consumer/consumer_recovery_tests.cpp` asserts
  the classification on the durable payload for exactly this reason, with the
  cause named at the assertion.
- **A result's JSON is not byte-stable across reads.** Every JSON result a
  consumer can read — `run_snapshot::result_json_` and a terminal event's
  payload alike — is re-serialized from a `google.protobuf.Struct` on the way
  out, and a Protobuf map has no defined JSON key order. Two reads of one
  unchanged durable value can therefore differ in key order, and the acceptance
  suite observed both surfaces doing it. "Replays it exactly" (scenario 2690)
  holds for the *value*, not for the bytes: a consumer must not hash, diff, or
  byte-compare a result projection.

`cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule makes
`centurion::client`'s freedom from execution dependencies a structural,
configure-time property rather than an incidental one: it walks the target's
own dependency graph (not only the CLI's), and `tests/architecture`'s
`client-to-store`/`-workflow`/`-model`/`-activity` cases prove the rule actually
fires on a synthetic violation.

### Source consumption

Separate runtime/client targets from executable options. Audit unconditional
dependencies, global cache settings, target-name collisions, and transitive
module requirements. Build against a compatible pinned compiler/libc++/language
configuration. Source consumers choose `CMAKE_CXX_STANDARD` before
`add_subdirectory()`; Centurion requires C++23 or later and builds its complete
module graph at that selected standard. Use a pinned release archive with hash
and checked-in dependency cache, following repository vendoring policy. Resolve migrations through
`CENTURION_MIGRATIONS_PATH` or `runtime_configuration::migrations_path_`, never
by requiring the original source checkout at runtime.

A separately installed CMake package and prebuilt ABI distribution are later
packaging options; first prove source consumption in an independent build.

Centurion installs **no** library targets and defines **no** export set: the only
`install()` rules are the reversible migrations and the two stock command
binaries. That is the accepted position, not an oversight — source consumption
with an explicit resource directory is the decision, and an installed CMake
package is deferred behind it. An independent consumer therefore names
`centurion::runtime`, `centurion::extension`, `centurion::client` and
`centurion::store` after `add_subdirectory()`, and the acceptance fixture asserts
its own executables' transitive link closures rather than assuming them.

Two gaps between "public runtime/client/extension targets" and the surface a
host actually needs are open, both surfaced by task 6477 and neither closed by
it:

- **Bundle installation needs a fourth target.** Installing, publishing,
  retiring, and uninstalling a bundle is a host-process capability with no RPC
  ([ADR-0047](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0047-host-installed-bundle-admission.md)), and today it is
  reachable only through `store::bundle_repository` — that is, through
  `centurion::store`, an execution component the client target is structurally
  forbidden to link. A host must link it; a narrow host-side admission surface
  on `centurion::runtime`, or a formal declaration that `centurion::store` is
  part of the consumer-facing set, would close this. It is a decision about
  where bundle installation sits relative to the runtime lifecycle, so it
  belongs in its own task, tracked as task 6723.
- **The owner-only Unix listener cannot be started alone.** `engine::start_transport`
  gates it on `transport_.enabled_ && !service_plane_.local_.socket_.empty()`,
  and that same flag hard-requires a resolved port and bearer token and starts
  the loopback TCP adapter. A consumer that wants only the owner-only local
  socket must therefore also open a TCP listener. Splitting the gate would change
  what the stock daemon composes, so it is deliberately not done here.

## Delivery milestones

1. **Freeze the consumption contract.** Review ADR-0042, map affected accepted
   ADRs, finalize extension ownership/concurrency/versioning and headless admission.
   Gate: each public boundary, compatibility rule, and old-plan dependency is
   explicit; resolve transport and resource-policy choices below.
2. **Extract runtime and build boundary.** Public runtime under `src/lib/`, thin
   stock daemon, executable-independent targets and relocatable resources.
   Gate: independent consumer configures/builds with both CLI and daemon disabled,
   starts a fixture runtime, and shuts it down; existing lifecycle tests pass.
3. **Register an external implementation.** Export abstract interface, adapt to
   workers, enforce frozen descriptors and compatible Lua effect admission.
   Gate: separately authored module executes through normal durable workflow
   dispatch; duplicate/missing/version mismatch, exceptions, cancellation, restart,
   replay without repeated effects, and destruction-after-drain are exercised.
4. **Extract client and workflow admission.** Typed client, definition bundle
   registration, authenticated non-console start, inspect/follow/cancel/interact.
   Gate: no store/Lua/runtime dependency in client; authorized start and response
   replay survive lost acknowledgement; mismatched input is refused. Bundle
   registration/admission, client extraction with start/get/watch/cancel
   coverage, and the admission lifecycle (publication, rollback, withdrawal,
   uninstall) are built (tasks 6470, 6471, 6472); interaction coverage for a
   bundle-admitted run remains open (see below).
5. **Add on-demand host policy.** Startup ownership, readiness/compatibility,
   admission/drain race, idle retirement and reconnect.
   Gate: racing callers start one host; submitting during retirement loses no
   acknowledged work; caller death leaves execution alive; parked interaction
   survives restart; timer behavior and bounded shutdown match policy.
6. **Prove independent consumer acceptance.** Pinned source consumption, a thin
   extension host, and a fixture workflow establish the generic runtime,
   registration, and client contracts. Gate: the fixture proves the documented
   Centurion behavior without consumer product code or state.
   The happy path is built (task 6477): a fresh build on public targets, a
   consumer-owned abstract-interface implementation, and a fixture bundle
   executed through a separate host and protocol client. Reconnect,
   cancellation, crash recovery, liveness holds, and validated result evidence
   are built (task 6478) in `tests/consumer/`, in-tree against a real listener
   and a real runtime; see the Independent-consumer acceptance row above.
   The consumer-facing procedure these fixtures demonstrate is published as
   [consumer-integration.md](consumer-integration.md) (task 6479).

Milestones 2 and 3 establish library consumption. Milestones 4–6 establish the
remaining generic Centurion contracts; consumer integration is separate work.

## Open design choices

Descriptor version representation and the treatment of missing extensions during
recovery are settled by
[ADR-0044](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0044-persisted-activity-contract-references.md): the version is
part of a frozen contract tuple persisted as an immutable row, a missing
implementation blocks only its own pinned activities, and unrelated compatible
runs proceed.

- Choose the minimum local transport and supported operations from implemented
  service coverage; prefer existing owner-only Unix transport where sufficient.
  The bundle-admission surface follows that preference: it is armed on the
  owner-only Unix listener only, and every other transport resolves
  `centurion.workflow.bundles` to `nullopt` and refuses it.
- Choose whether a bundle's declared input contract stays the bounded
  field/type declaration ADR-0047 fixes or adopts a general schema language; the
  contract carries an explicit `schema_version` so a richer language can
  supersede it.
- Bundle *retirement* is settled by
  [ADR-0048](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0048-bundle-admission-lifecycle.md): it is separate mutable
  state in `workflow_bundle_lifecycle`, terminal, and never a deletion, and the
  same table carries the published-version selection an upgrade and a rollback
  move. Bundle *grant* semantics remain open: widening an installed bundle's
  authorized-principal set still requires a new bundle version, because the
  authorized set is part of the frozen immutable tuple and ADR-0048 deliberately
  did not move it into the mutable row.
- Choose per-attempt handler factories versus shared concurrent instances and
  specify which executors may invoke execution/reconciliation.
- Choose packaged migration directory versus embedded immutable migration assets.
- Define provider CLI adapters' containment, credentials, global budget accounting,
  and process-tree reconciliation before allowing real agent effects.
- Consumer startup, workflow conversion, and coordination policy belong to
  consumer-specific design work, outside this delivery.
- Choose whether `CancelRun` and `AnswerInteraction`/`ListInteractions` gain an
  alternative, bundle-admission-based authorization path (mirroring
  `authorize_run_lineage`'s console-lineage-or-bundle-admission choice for the
  read surface) so a non-console run can be cancelled or answered without a
  console session. Today both remain console-lineage-only on every transport;
  task 6471 armed `CancelRun` on the Unix listener under its existing semantics
  rather than deciding this, because widening who may cancel or answer is a new
  authorization boundary, not transport exposure, and belongs in its own
  decision record if pursued.

## Invariants

1. One Lua engine and one durable execution authority, both in Centurion.
2. Registration is implementation availability, not invocation authorization.
3. Module boundaries are not process boundaries or native-code sandboxes.
4. Durable identity survives host restart; native objects do not.
5. Replay never silently adopts a different activity contract.
6. An effect starts only after its durable intent commits, so a missing intent
   is the sole proof that no effect ran; every other silence is ambiguity.
7. No client disconnect, daemon exit, or process exit code establishes task success.
8. A workflow reachable without a console session is one a host installed as a
   bundle, and the principal that admitted a run owns it.
9. Caller input never carries Centurion's reserved namespace, so no field a
   workflow reads under it can have been supplied by a caller.
10. A bundle's lifecycle decides only what admits *new* runs. Publication,
    rollback, withdrawal, and uninstall never rewrite an installed row, a
    definition, an admission, a run, or its events.

## Cross-references

- [Consumer integration guide](consumer-integration.md)
- [ADR index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md)
- [Daemon composition map](https://github.com/locumipsum/centurion/blob/legacy/daemon-final/src/cmd/daemon/README.md)
- [Data model](data-model.md)
- [Roadmap](roadmap.md)
