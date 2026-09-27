# Architecture decision records

This directory records the architecture decisions that shape Centurion. An ADR
captures one decision: the context that forced it, the decision itself, the
alternatives rejected, and the consequences accepted. ADRs exist so a future
reader can distinguish "deliberate contract" from "incidental implementation."

## Conventions

- **Naming:** `NNNN-short-slug.md`, zero-padded, monotonically increasing.
  Numbers are never reused.
- **Status:** `proposed` → `accepted`, or `superseded by NNNN`. An accepted ADR
  is immutable; to change a decision, write a new ADR that supersedes it and
  update both files' status lines.
- **Ratification:** from ADR-0053 onward, the header records who *accepted* the
  decision separately from who *wrote* it, and says in one word whether the two
  are the same identity. See [Ratification](#ratification) below.
- **When required:** changes to the durability/replay model, SQLite schema
  architectural invariants, the `centurion.v1` wire contract, the
  coroutine/executor/store concurrency topology, the Lua host surface or
  sandbox policy, security/authorization boundaries, or dependency additions
  outside the vendoring convention.
- **Gap closure:** closing a P0 gap in [../gap-analysis.md](../gap-analysis.md)
  requires an accepted ADR linked from the gap register.
- **Index:** add every new ADR to the index below in the same commit. From
  ADR-0053 onward the index entry's parenthetical names the ratification —
  `(accepted; ratified by <accepter>)`, `(accepted; self-accepted)`, or
  `(proposed; ratification pending)` while it is still unratified — so the
  index answers the same question the file does without opening it. The
  parenthetical is checked against the file's own header, not merely required
  to exist.

## Ratification

An ADR's status word says a decision *was* accepted. It does not say by whom,
and until ADR-0053 nothing in the file did. Git authorship cannot supply the
missing half: every commit in this repository is authored by the operator
regardless of which agent drafted the text, so the commit record shows the same
name for a decision an agent accepted itself and one an operator ratified. That
is why the record has to live in the file.

Five header fields carry it, from ADR-0053 onward:

- **`Author`** — who drafted the decision: the agent or person who wrote the
  context, decision and consequences, with the task that produced it.
- **`Accepted-by`** — who ratified it: the identity that read the decision and
  its alternatives and committed the project to it. When nobody other than the
  author did so, this repeats the author verbatim; it is never left blank and
  never names a placeholder.
- **`Accepted-on`** — the date of that ratification, which is not necessarily
  the date the decision was drafted and must not precede it.
- **`Ratification`** — one of `independent`, `self`, or `pending`, stating in a
  single word what `Author` and `Accepted-by` show. The redundancy is the
  point: a skimming reader gets the answer without comparing two names, and a
  false claim has to be made twice, consistently.
- **`Ratification-evidence`** — required when `Ratification: independent`, and
  omitted otherwise: a reference a reader can go and check — a Planar
  `decision:NNN` or `task:NNN`, a review, a commit.

A `proposed` ADR is not yet ratified: `Ratification: pending`, with
`Accepted-by` and `Accepted-on` both literally `pending`, and an index entry
reading `(proposed; ratification pending)`. Ratifying it is the same edit that
moves it to `accepted`, and for a decision that gates implementation, that edit
lands before implementation begins. That ratifying edit is normally a *later*
commit than the one that introduced the file — proposing a decision and
committing the project to it are different acts, and the interval between them
is where review happens. Nothing here requires an ADR to be authored, ratified
and indexed in one commit.

**What this does and does not establish.** A reader can tell a ratified ADR
from a self-accepted one by reading the file alone: the two identity fields
differ, and the `Ratification` word says which case it is. The claim is
*attributable and falsifiable* — a named accepter, a date, and an external
reference that either exists and says what it should or does not — but it is
not proved. A determined author can write a false name. The convention makes
that a specific assertion someone can be held to, in place of today's silence;
it is not an authorization control.

`scripts/check-adr-ratification.sh` enforces the mechanical half — every field
present, the declared word consistent with the identity fields, `independent`
carrying evidence, `Accepted-on` no earlier than `Date` and no later than the
commit that recorded the acceptance, and every ADR indexed under a
parenthetical that repeats the file's own answer. The date rule deliberately
takes the *accepting* commit as its boundary and not the commit that introduced
the file: a rule aimed at the introducing commit would reject the two-step flow
above, leaving a back-dated `Accepted-on` as the only way to satisfy it — which
would make falsifying the one field this convention exists to make attributable
the path of least resistance. It runs as the `centurion.docs.adr-ratification`
ctest test, alongside `centurion.docs.adr-ratification.self-test`, which
replays the rule engine over synthetic ADRs whose expected findings are
asserted exactly — one negative control per rule, including a fixture per
required field — and then runs the check's own main path over those fixtures
twice, asserting that a violating tree exits non-zero and a clean one exits
zero. A rule that stops firing, or a failure path that stops failing, fails the
build rather than passing quietly. The check verifies coherence, never truth:
it cannot know whether the named accepter ratified anything.

**ADR-0001 through ADR-0052 carry no ratification record and are not amended to
add one.** Accepted ADRs are immutable, and backfilling a field whose value
nobody can now establish would manufacture evidence rather than record it. Read
them as *unevidenced*: the file asserts neither independent ratification nor
self-acceptance, and no inference either way is available. An older decision
gains a ratification record only when a superseding ADR written under this
convention restates it.

## Template

```markdown
# NNNN — Title

- Status: proposed | accepted | superseded by NNNN
- Date: YYYY-MM-DD
- Author: <who drafted this — agent or person> (task:NNNN)
- Accepted-by: <who ratified it, or the author verbatim when nobody else did>
- Accepted-on: YYYY-MM-DD
- Ratification: independent | self | pending
- Ratification-evidence: <decision:NNN | task:NNN | commit — required when independent>

## Context

What forces this decision; constraints; the problem being solved.

## Decision

The decision, stated actively and specifically.

## Alternatives considered

What was rejected and why.

## Consequences

What becomes easier, what becomes harder, what is now a commitment.
```

## Index

- [0044 — Persisted activity contract references](0044-persisted-activity-contract-references.md) (accepted; implements ADR-0041's exact-contract resolution, carried forward by ADR-0042, as durable schema)
- [0049 — On-demand shared host: exclusive startup, ownership lifetime, and stale-endpoint recovery](0049-on-demand-shared-host-ownership.md) (accepted; a kernel-held `flock` per canonical protocol/state identity as the sole liveness authority, an atomically published endpoint record carrying ADR-0046's attestation — or, structurally, no identity at all when a host cannot attest itself — a bounded readiness deadline that binds waiters and never abandons an owner mid-launch, and a pure reclamation decision in which pid evidence may veto but never authorize removing an endpoint)
- [0050 — Host retirement: admission serialized against draining, liveness holds, and idle grace](0050-host-retirement-and-admission-drain-serialization.md) (accepted; admission and draining serialized by a lease the durable write holds rather than by a flag a caller reads, so a submission at the boundary is either durably accepted and retained or transiently refused and retryable under the same identity; the `start_bundle_run` refusal placed after `replay_start` so a committed start still replays while its host drains; idle retirement a conjunction in which the grace is last, so a zero grace still retires only after safe idle; parked interactions and passive watchers deliberately retaining nothing while a retry timer and an integration liveness hold do; and a retirement sequence that owns the session by value so retraction cannot be reordered after the release that frees the identity)
- [0051 — Bounded shutdown: two lease classes, a graceful deadline, and an independent force deadline](0051-bounded-shutdown-and-the-independent-force-deadline.md) (accepted; a second `quiescence_lease` class so the drain waits for durable writes against existing state, which take no admission lease, on the transport that takes the lease -- `tcp_listener` and bundle installs are named gaps -- earning the stronger guarantee by taking more leases rather than by reading ADR-0050's more strongly; a bounded `drain_for` whose timeout stops, clears, and assumes nothing; a shutdown outcome derived from that drain rather than assigned, so bounded termination cannot claim success; a force-deadline watchdog independent by construction -- its own thread, its own mutex, no reference to anything destructible, and a single action that ends the process rather than a handler; a forced path that retracts and then deliberately neither stops serving, nor terminates, nor releases the `flock`, leaking the session so the kernel frees the claim and the socket together; cancellation moved before the drain so a handler that outlives the shutdown can admit no new effect while the evidence of what already ran stays visible for reconciliation, the separate acceptance fence being what refuses the late response; and ADR-0050's un-rechecked window closed by re-observing durable evidence after the drain rather than by making a one-way state machine two-way)
- [0052 — The host composes the extension registry the runtime dispatches](0052-host-composed-extension-runtime.md) (accepted; `runtime_configuration::extensions_` as the one seam that makes `centurion.extension`'s public abstract interface reachable from outside this repository, with the registry owned by the *host* rather than the runtime because ADR-0051 assigns the supervision boundary — and therefore the lifetime of a factory, its executor, and everything it captures — to the process host, so a bounded shutdown cannot destroy a non-drained handler's dependencies; the `lua-5.5-v3` evaluator registered only when a registry is supplied, because advertising a contract-resolving surface that can dispatch nothing turns "this host does not speak that version" into "this host speaks it and refuses everything"; the activity worker's `resolvable_contracts_` narrowed to exactly the recorded contract rows so ADR-0044's never-claim-what-you-cannot-resolve rule holds once a host implements any contract; and an unset field left byte-for-byte identical to the shipped daemon's composition)
- [0053 — The daemon composes the host lifecycle; the runtime consumes it](0053-daemon-composed-host-lifecycle.md) (accepted; ratified by orchestrator agent, Planar plan 1058)
- [0054 — A Lua liveness hold is a journaled decision on a new frozen engine version](0054-journaled-lua-liveness-holds.md) (accepted; ratified by orchestrator agent, Planar plan 1058; `workflow.hold`/`workflow.release` exposed on a new frozen `lua-5.5-v4` rather than added to `lua-5.5-v3`, because the surface a definition was admitted with is part of what its committed history means; the pair journals a decision through the new `workflow_repository::append_run_event` seam and reconstructs it positionally on replay, because the evaluator re-executes the whole script on every evaluation while `host::liveness_registry` counts rather than deduplicates — so a plain host function would take a fresh hold per replay and the host would never retire; and holds are *derived* from a fold over durable history immediately before each retirement decision rather than tracked, which makes the steady state and post-restart recovery one computation, makes release at run termination fall out of a run leaving the non-terminal set by every path including crash, and keeps a recovered hold derived rather than required (Planar decision 1098) so one unreadable journal row defers retirement instead of wedging admission)
- [0055 — A configured bundle directory installs bundles into the stock daemon](0055-configured-bundle-directory.md) (accepted; self-accepted, no independent ratification; ADR-0047 fixed bundle installation as a host-process capability and rejected a `RegisterBundle` RPC, but shipping `centuriond` had no host step at all, so its bundle catalog was permanently empty and a consumer shipping no C++ — Planar, by its decision 1075 — could not use bundles; the stock daemon now reads a `bundles_dir` key at startup and installs each manifest directory it finds, with both digests computed by the host rather than stated by the manifest, a closed manifest schema whose unknown key is refused, and a malformed bundle failing readiness by name rather than serving a partial catalog that ADR-0047's non-leaking `not_found` would disguise as an authorization puzzle)
- [0056 — A bundle-serving daemon composes an extension registry](0056-stock-daemon-composes-a-registry.md) (accepted; self-accepted, no independent ratification; ADR-0055 let the stock daemon INSTALL a configured bundle but not run one, because ADR-0052 gates the whole contract-resolving composition — including the `lua-5.5-v3`/`v4` evaluators — on `runtime_configuration::extensions_`, which `src/cmd/daemon` never set; measured against v0.1.0-alpha.2, a bundle run was admitted to `runnable` and then never evaluated while the host retired on idle, every observable step succeeding while the work silently did not happen; a daemon configured with `bundles_dir` now composes an EMPTY registry, which is sufficient because the gate is on the registry existing rather than on its contents, and stays gated on that key so a console-only deployment keeps its previous composition byte for byte per ADR-0052's argument against advertising a version a host can dispatch nothing through)
- [0057 — A bundle-admitted run is controlled by its admitting principal](0057-bundle-admitted-run-control.md) (accepted; self-accepted, no independent ratification; ADR-0047 gave a non-console run an owner for READS but control still authorized through `console_sessions INNER JOIN console_run_links`, which a bundle-admitted run can never match because its console link is forbidden by schema fence — so the only kind of run a consumer shipping no C++ can create could be started and watched but never stopped; `authorized_control_target` now takes a second basis, the admission row, selected by whether the request names a console session and NEVER tried as a fallback, because a caller denied on a console-linked run could otherwise reach it by omitting the field; the refusal keeps ADR-0047's non-leaking `not_found`, the console session stays part of the request digest so the two paths are distinct ledger identities, and nothing durable or on the wire changes)
- [0058 — The workspace execution supervisor, and what it does not contain](0058-workspace-execution-supervisor.md) (accepted; self-accepted, no independent ratification; every command-running capability — the stock `command.exec` activity and the provider adapters above it — was blocked on a missing primitive, and running a program is the largest grant this daemon makes, so the refusals are fixed in one place: no shell and no command string, so injection is structural rather than an escaping discipline; an absolute executable never searched on `PATH`; a CLOSED environment inheriting nothing, which is the strongest containment claim made about a running child since a credential in the daemon's environment must not reach a workflow's command; a pinned working directory that is explicitly NOT a filesystem boundary, because host-native the child runs as the daemon's uid and can write outside it; and its own process group, so a deadline ends the group rather than leaving grandchildren holding the workspace)
- [0059 — The command execution ledger, and one lease per workspace](0059-command-execution-ledger-and-workspace-lease.md) (accepted; self-accepted, no independent ratification; ADR-0058 fixed what the supervisor does to a child and deferred everything durable, so migration 0029 adds two tables kept deliberately apart — `command_executions`, append-only history answering what this host ran, under whose policy, and how it ended, and `workspace_execution_leases`, current state answering whether a workspace is busy; exclusivity is the PRIMARY KEY rather than a counter or a convention writers agree to check, since a key cannot drift out of agreement with reality; `workspace_busy` is terminal rather than queued, because queueing turns a bounded wait into an unbounded one; `expires_at` bounds a waiter and never authorizes a steal, since an expiry cannot tell a crashed holder from a slow command, and the owner is an ATTEMPT because `tool_calls` admits exactly one `tool_name` and widening that CHECK would loosen an authorization constraint to satisfy a bookkeeping one; arguments are never stored, only their digest, and process identity is not duplicated from `activity_effect_records`)
- [0060 — Command output is encoded, never rejected](0060-command-output-encoding.md) (accepted; self-accepted, no independent ratification; the conversion from a command's BYTES to `result_json` runs after the command has already executed, so a converter that can fail would turn "the tool printed a stray byte" into "the activity failed" and discard the only record of work that really happened; `centurion.exec:encoding` is therefore TOTAL — invalid UTF-8 becomes U+FFFD and the stream is MARKED `lossy_utf8` rather than rejected, because a reader who cannot tell a faithful transcript from a repaired one must treat every transcript as suspect; overlong forms, surrogates and scalars above U+10FFFF are invalid since each gives one character a second spelling that a filter inspecting only the canonical form would miss; C0 controls and U+007F are escaped so a transcript cannot drive whatever renders it, while tab, newline and carriage return survive as structure and do not mark the stream lossy; and a byte ceiling backs off to a character boundary — enforced in the supervisor's bounded append, not only in the encoder — because a ceiling that cut mid-sequence would manufacture corruption the command never wrote and the lossy marker would then be reporting our own damage)
- [0061 — Per-child resource ceilings, and the fork/exec this required](0061-per-child-resource-ceilings.md) (superseded by 0066; ratified by operator, centurion tasks 5799/6585, decision:1149; ADR-0058 bounds what a child is STARTED with and how it is ENDED but says nothing about what it may CONSUME, so a command could spin on CPU, exhaust descriptors or fork until the host gave out well inside its deadline; a ceiling must be established between fork and exec, and `uv_spawn` forks internally with no such window — `uv_process_options_t` has no rlimit field and no pre-exec callback — while setting limits in the parent and restoring them was rejected because the daemon is multi-threaded and another thread would race the lowered ceiling; the supervisor therefore forks and execs itself, with libuv keeping the loop, adopted pipes and timers, and ADR-0058's whole contract is what proves the migration since every case driving a real child passed unmodified; the child additionally closes every inherited descriptor — `uv_spawn` did that for us and relying on each opener to have set FD_CLOEXEC is not a containment boundary — before ceilings are applied, since lowering RLIMIT_NOFILE first would shrink the range swept; reaping is a waitpid poll rather than SIGCHLD because a library must not claim a process-wide signal of its embedder; a refused ceiling is recorded and the command still runs per operator decision; and two ceilings are documented as weaker than they sound — RLIMIT_NPROC is per REAL UID on both platforms rather than per child, and RLIMIT_AS is refused outright on macOS where it aliases RLIMIT_RSS and stays opt-in everywhere because address space is measured in mappings, not memory used)
- [0062 — Network posture is recorded authorization, not containment](0062-command-network-posture.md) (accepted; self-accepted, no independent ratification; host-native Centurion has no mechanism to stop a child opening a socket — it runs as the daemon's uid in the daemon's network namespace, and ADR-0061 deliberately delivered no sandbox — so the honest question is not how to enforce but what can truthfully be recorded without implying more; `command_executions.network_access` answers whether a command was SUPPOSED to reach the network and explicitly not whether it could, stated in the migration, the enum, the data model and the ADR in the same spirit as ADR-0058's insistence that the pinned working directory is not a filesystem boundary, because a record that quietly implied containment would be worse than none once the next reader made a trust decision on it; `command` is network-off by default per plan 983 task 5801 while `provider_agent` declares the existing `network.outbound` capability since reaching a model endpoint is the whole point of that process; the column defaults to the restrictive value and is NOT nullable, since NULL would create an 'unknown' third state every reader would have to guess about; and the posture lives in the store beside `command_kind` rather than on `command_request`, because an unenforced field on a security-shaped API invites exactly the assumption this decision exists to prevent)
- [0063 — Command telemetry is redacted where it is built](0063-command-telemetry-redaction.md) (accepted; self-accepted, no independent ratification; a supervised command is handed secrets as a matter of course — a token in an argument, a credential in its environment, an API key it prints while failing — and telemetry leaves the trust boundary while audit evidence is durable, so both are the wrong place for one and both are where one ends up if nobody decides otherwise; redaction therefore happens where the record is BUILT rather than in a sink, since a sink can be reconfigured, replaced, bypassed or simply not applied on the path somebody adds next year while a record that never contained the secret cannot leak it; the argument tail is dropped by rule rather than filtered by judgement — keeping the 'obviously harmless' leading arguments is what fails on the argument nobody anticipated — leaving only the count and the ledger's digest; captured output is reported as byte counts, truncation and fidelity but never as content, with a real transcript staged as an access-controlled artifact instead; absolute host paths are reduced to a final component, including inside free text like a spawn failure that names the executable by construction; reduction is deliberately not deletion, so `/usr/bin/env` becomes `env`, a bare `/` survives and a RELATIVE path is left alone since only a `/` that starts a token begins an absolute path — treating every `/` as one turned `bin/tool` into `bintool`; and keys are emitted in fixed ascending order because audit evidence that is compared and digested cannot depend on iteration order)
- [0064 — The supervisor owns the launch ordering; the caller owns the publishing](0064-launch-evidence-binding.md) (accepted; self-accepted, no independent ratification; ADR-0045/0046 give recovery its only negative knowledge — no admitted intent proves the effect never started — and that guarantee is an ORDERING that for a supervised command must be enforced where the child comes into existence, at `fork`; but publishing needs `centurion.store` and `centurion.exec` is a leaf that must not depend on it to run a process, so `launch_observer` inverts it: the supervisor owns WHEN the three hooks fire and the caller owns what they do, leaving the sequence a property of the supervisor rather than of whoever calls it; a refused intent aborts the launch and reports `invalid_request` rather than `spawn_failed` since nothing was spawned, because running anyway would put an effect in the world no record claims; the identity hook fires IMMEDIATELY after the fork because attestation reads a marker that exists only while the process does, and a failure there does not abort since refusing to acknowledge a running process is worse than an unattested checkpoint; a child that forks but cannot execve fires `after_spawn` and NOT `after_exit`, leaving the operation for reconciliation — synthesizing the available `exited(127)` was rejected because it would erase ADR-0058's distinction between the tool saying no and our failing to run it; and the hooks are optional so a caller wanting no evidence takes no different path through a security primitive)
- [0065 — A command records the policy revision it was admitted against](0065-projected-command-policy.md) (accepted; self-accepted, no independent ratification; migration 0029 recorded `policy_entry_name` and `policy_digest` on every execution with nothing behind them, so an execution could name any policy and nothing could say what it allowed; the question an audit asks is not what the policy allows now — readable from the configuration — but what it allowed WHEN the command ran, which a since-edited file cannot answer; `command_policies` holds one IMMUTABLE row per revision, identified by the digest of its frozen content with the revision number kept for humans, and editing one in place is refused by trigger since that would rewrite the rules past executions were admitted under; content decides identity so a daemon restarting with unchanged configuration recovers the same row rather than inventing a revision that would count restarts instead of changes, while a changed policy becomes a new revision and executions keep pointing at theirs; the reference 0029 promised is enforced by TRIGGER because SQLite cannot add a foreign key to an existing table and rebuilding `command_executions` would rewrite a shipped migration — one trigger refuses an execution naming an unprojected revision, another refuses to delete a revision executions point at; and this deliberately tightens an existing contract, since every test that inserts an execution now has to project a policy, which is the constraint doing its job)
- [0066 — The CPU ceiling is a soft limit under a hard one, and binds only on Linux](0066-cpu-ceiling-soft-under-hard.md) (accepted; self-accepted, no independent ratification; supersedes 0061, carrying its decision forward and changing two points found by the first Linux run: with soft equal to hard, Linux kills a CPU runaway with an anonymous SIGKILL, so RLIMIT_CPU is now set with the hard limit five CPU-seconds above the ceiling and both kernels send SIGXCPU at the ceiling; and macOS never kills at the hard limit, so a child ignoring SIGXCPU is bounded there only by the deadline, which makes RLIMIT_CPU a third ceiling weaker than it sounds)
- [0067 — Provider configuration names credentials by reference, and enters the fingerprint by name](0067-provider-configuration.md) (accepted; self-accepted, no independent ratification; provider activities need per-vendor launch settings, and the daemon schema holds only flat keys, so a `providers` key names a closed JSON document validated at the invocation edge like `command_policy`; credentials are references only — `none`, `env:NAME`, or an owner-only `file:PATH` inspected but never read at load — so the configuration never holds a secret; runtime policy's closed fingerprint set is not widened: with no providers the published fingerprint is unchanged, otherwise it is SHA-256 over it and a length-prefixed provider digest that carries a credential's name and never its value)
- [0068 — A workflow may call a capability-gated contract only if its installed definition grants that capability](0068-workflow-capability-grants.md) (accepted; ratified by operator, centurion task 6935, decision:1150; today a contract's required capabilities are checked only host-wide by `registry::authorize`, so once a host authorizes `provider.agent.<vendor>` every workflow it runs may spawn agents; a workflow definition gains an explicit grant list written only by bundle installation from an optional manifest `capabilities` array, absent meaning none, and the Lua contract resolver refuses a contract whose required capabilities the running definition does not grant as a terminal authority violation before any activity row exists; host authorization is unchanged and still required)
- [0069 — The supervisor can be stopped: by a stop token, or by what the caller reads](0069-supervisor-cancellation.md) (accepted; self-accepted, no independent ratification; the supervisor promised that a cancellation ends the whole group but only its deadline ever did, while recorded vendor streams show a refusal announced a second in and then minutes of retries; `launch_observer` gains `on_output`, offered every stdout chunk before retention with `false` meaning stop, and a `std::stop_token`; a stop ends the group as a deadline does with the grace re-armed from the request, reports the new disposition `cancelled`, and classifies as `cancelled`, never `timeout`)
- [0070 — A run's token ceiling is enforced per attempt, and only a trusted vendor can spend it](0070-run-token-budget.md) (accepted; ratified by operator, centurion task 6601, decision:1151; `token_limit` becomes the root run's token ceiling in a seventh `tokens` budget key, with the refusal moved from policy resolution to the attempt where the vendor is known; the provider handler refuses an untrusted vendor under any ceiling or limit request (`provider.usage_untrusted`), reserves `limits.token_limit` or the concurrency share in a separate fenced `activity_attempt_token_reservations` table (`provider.budget_exhausted` when it does not fit), and settles reported usage, or the reserved maximum once the group is known gone; unconfirmed or interrupted attempts stay charged until the survivor check)
- [0071 — The supervisor redacts stdout before it keeps it, and the transcript digest covers the redacted bytes](0071-streaming-output-redaction.md) (accepted; ratified by operator, centurion task 6591, decision:1152; `launch_observer` gains `redact_output(chunk, final)`, applied after `on_output` sees the raw chunk and before retention and staging, so buffer, file and digest all describe the redacted bytes; the provider supplies a split-safe `output_redactor` for its credential and stages each attempt's transcript owner-only under `provider-transcripts/`, reported in the result; the ledger's published-artifact reference stays null until publication)
- [0072 — An unconfirmed force termination records its ending and keeps the workspace lease](0072-unconfirmed-termination-keeps-lease.md) (accepted; ratified by operator, centurion task 6940, decision:1153; amends ADR-0059: migration 0035 adds `command_executions.termination_unconfirmed`, and an ending recorded with it keeps its real class but is the one `finish` that does not release the lease, which only `release_unconfirmed` gives back after the survivor check; a flag rather than a new class because extending the CHECK needs a table rebuild the migration transaction forbids)
- [0073 — The provider process contract: how a vendor agent CLI runs as a Centurion activity](0073-provider-process-contract.md) (accepted; self-accepted, no independent ratification; consolidates what `provider.agent.<vendor>@1` promises as shipped, clause by clause, citing the tech spec decisions D1–D16 and ADR-0065 to ADR-0072 where each was decided: identity and admission, workspace and lease, closed environment, version pin, stream-derived classes, ledger and transcript evidence, token budget, and the at-most-once recovery proof rule, which is stated as pending task 6589 with the safe behaviour that holds until then)
- [0048 — Bundle admission lifecycle: publication, rollback, withdrawal, and uninstall](0048-bundle-admission-lifecycle.md) (accepted; the mutable `workflow_bundle_lifecycle` state ADR-0047 deferred — atomic single-version publication behind a partial unique index, rollback as a new selection rather than a reversal, terminal withdrawal that retains every admitted run, and set-based uninstall that drains admission without deleting anything)
- [0047 — Host-installed bundle admission for non-console starts](0047-host-installed-bundle-admission.md) (accepted; immutable host-installed workflow bundles, byte-identical refusal of an unknown and an unauthorized bundle, admitting-principal ownership of a non-console run, the reserved input namespace, and the rule that only a deterministic refusal is durable)
- [0046 — Effect-evidence admission, outcome identity, and per-attempt operation scope](0046-effect-evidence-admission-and-outcome-identity.md) (accepted; supersedes 0045, fixing what a terminal record's content is, when an unadmitted outcome parks, which record counts as proof, what makes a fence obsolete, and what an attempt's disposition covers)
- [0045 — Fenced durable extension evidence](0045-fenced-durable-extension-evidence.md) (superseded by 0046; added the durable intent/checkpoint/evidence record ADR-0044's contract references and ADR-0043's reservations both presuppose)
- [0043 — Durable run resource reservations](0043-durable-run-resource-reservations.md) (accepted)
- [0042 — Consumer boundary for library consumption](0042-consumer-boundary-for-library-consumption.md) (accepted; supersedes ADR-0041; [library-consumption status and delivery plan](../library-consumption.md))
- [0041 — Embeddable runtime and registered extensions](0041-embeddable-runtime-and-registered-extensions.md) (superseded by ADR-0042)

- [0001 — Versioned Lua durable-activity host](0001-versioned-lua-activity-host.md) (accepted)
- [0002 — libuv and libcurl runtime topology](0002-libuv-libcurl-runtime-topology.md) (accepted)
- [0003 — Containerized development-stack topology](0003-containerized-dev-stack-topology.md) (accepted)
- [0004 — Container-namespace bind for the loopback TCP listener](0004-container-namespace-bind.md) (accepted)
- [0005 — Durable authenticated request ledger](0005-durable-authenticated-request-ledger.md) (accepted)
- [0006 — Host-mapped container runtime identity](0006-container-runtime-identity.md) (accepted)
- [0007 — Installed bundle and persistent-state layout](0007-installed-bundle-and-state-layout.md) (accepted)
- [0008 — Unified dot-directory installation](0008-unified-dot-directory-installation.md) (accepted; supersedes ADR-0007's installed-root and daemon-bind decisions)
- [0009 — Dedicated CLIProxyAPI API port and ephemeral OAuth callbacks](0009-dedicated-cliproxyapi-host-ports.md) (accepted)
- [0010 — Command-owned application layers](0010-command-owned-application-layers.md) (accepted)
- [0011 — Durable console transaction boundaries](0011-durable-console-transaction-boundaries.md) (accepted)
- [0012 — Backward-compatible `centurion.v1.ConsoleService`](0012-console-service-v1-contract.md) (accepted)
- [0013 — Authority-preserving console context snapshots](0013-authority-preserving-console-context-snapshots.md) (accepted)
- [0014 — Redacted chat-agent lineage ledger](0014-redacted-chat-agent-lineage-ledger.md) (accepted)
- [0015 — Agent result checkpoint and ambiguous model recovery](0015-agent-result-checkpoint-and-ambiguous-model-recovery.md) (accepted)
- [0016 — FTXUI for the CLI full-screen terminal renderer](0016-ftxui-cli-terminal-renderer.md) (accepted)
- [0017 — SQLite model registry and discovery readiness](0017-sqlite-model-registry-and-discovery-readiness.md) (accepted)
- [0018 — Durable run control and safe quiescence](0018-durable-run-control-and-safe-quiescence.md) (accepted)
- [0019 — Durable workflow interactions](0019-durable-workflow-interactions.md) (accepted)
- [0020 — Durable read-only workspace tool boundary](0020-durable-read-only-workspace-tool-boundary.md) (accepted)
- [0021 — Console-bound workflow agent context](0021-console-bound-workflow-agent-context.md) (accepted)
- [0022 — Versioned builtin workflow evolution](0022-versioned-builtin-workflow-evolution.md) (accepted)
- [0023 — Checked deferred foreign-key rebuilds](0023-checked-deferred-foreign-key-rebuilds.md) (accepted)
- [0024 — Vendored cryptographic primitives behind one crypto module](0024-vendored-crypto-module.md) (accepted)
- [0025 — Exact multi-provider model trust and catalog states](0025-exact-multi-provider-model-trust.md) (accepted)
- [0026 — Durable console model selection and frozen turn routing](0026-durable-console-model-selection-and-frozen-routing.md) (accepted)
- [0027 — gRPC as the daemon transport](0027-grpc-daemon-transport.md) (superseded by 0032)
- [0028 — Adopt locumipsum/etc for foundation modules](0028-adopt-etc-foundation-modules.md) (accepted)
- [0029 — Declarative argument policy contributed upstream](0029-upstream-argpcli-declarative-arguments.md) (accepted; supersedes ADR-0028's argument post-parse-glue decision)
- 0030 — intentionally unused. Renumbering the epic's 0027–0030 to 0031–0034 left this number with no ADR; per the never-reuse convention above it stays vacant rather than being assigned to a future decision.
- [0031 — Generalized durable agent turns and provider-neutral handoffs](0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md) (accepted)
- [0032 — Canonical RPC semantics, artifact streams, and authenticated gRPC transports](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md) (accepted; supersedes ADR-0027's gRPC daemon-transport proposal)
- [0033 — Model-attempt pre-dispatch state boundary](0033-model-attempt-predispatch-state-boundary.md) (accepted)
- [0034 — Non-resumable oversized-item stream termination and canonical status mapping](0034-non-resumable-oversized-item-stream-termination.md) (accepted; extends ADR-0032 with the non-resumable oversized-item carve-out)
- [0035 — WatchRun/WatchConsole post-migration client-contract deltas](0035-watch-migration-client-contract-deltas.md) (proposed; extends ADR-0032 with two client-observable watch-migration deltas)
- [0036 — Thread-per-stream producer topology for bounded replay-to-live follows](0036-bounded-stream-producer-thread-topology.md) (accepted; records the bounded replay-to-live producer thread model against ADR-0032's stream contract)
- [0037 — In-process catalog-revision notifier for WatchModels live follow](0037-in-process-catalog-revision-notifier.md) (accepted; adds the in-process catalog-revision hint substrate that lets WatchModels follow live on ADR-0032's bounded adapter)
- [0038 — Completed console history as checkpoint authority](0038-checkpoint-history-authority.md) (accepted)
- [0039 — Terminal tool-authority violations](0039-terminal-tool-authority-violations.md) (accepted)
- [0040 — Capability-gated workspace mutation and contained execution](0040-capability-gated-workspace-mutation-and-contained-execution.md) (accepted; extends ADR-0020 with separately grantable mutation, process, and Git-inspection capabilities without weakening its read-only boundary)

The interactive-console architecture is the combined contract of ADR-0010
(command ownership), ADR-0011 (durability), ADR-0012 (wire service), ADR-0013
(context authority), ADR-0014/0015 (redacted agent lineage and ambiguous model
recovery), and ADR-0016 (CLI-only terminal rendering). No presentation adapter
may bypass that chain by importing the daemon engine or persisting a second
console projection.

Model-route trust and live discovery readiness are fixed by
[ADR-0017](0017-sqlite-model-registry-and-discovery-readiness.md): SQLite owns
Centurion-seeded capability metadata and qualified generations, while
CLIProxyAPI catalogs remain inventory evidence only.

Run-control intent, safe quiescence, owned-tree propagation, and cancellation
fencing are fixed by
[ADR-0018](0018-durable-run-control-and-safe-quiescence.md). The accepted
contract is implemented across migration, store, supervisor, service,
transport, and catalog-v7 console slices, which advertise the matching query
and control capabilities. The broader GAP-001/GAP-002 contracts remain open.

Durable questions, approvals, and choices are fixed by
[ADR-0019](0019-durable-workflow-interactions.md): normalized interaction rows
and ordered workflow events replace live Lua suspension, while an authorized
answer and eligible run release share one idempotent writer transaction. The
schema, producer/replay, repositories, recovery, service/transport, and
catalog-v8 console slices are implemented and advertise
`centurion.interactions`; the broader GAP-002/GAP-013 contracts remain open.

Registered workspace authority, installed read/write mapping, the first
read-only tool capability, race-resistant file access, and canonical durable
tool-call recovery are fixed by
[ADR-0020](0020-durable-read-only-workspace-tool-boundary.md). The contract is
implemented for registered workspace authority, installed mapping, the bounded
read-only filesystem primitive, durable tool admission/execution/recovery, and
exact-result continuation. Broader workspace capability and GAP-005,
GAP-007/GAP-008, and GAP-009 closure evidence remain open beyond this slice.
[ADR-0040](0040-capability-gated-workspace-mutation-and-contained-execution.md)
extends — never replaces — that boundary with separately grantable mutation,
process-execution, and Git-inspection capabilities. It is accepted but not yet
implemented: no mutation, process, or Git capability exists, and ADR-0020's
read-only surface stands unchanged until each milestone lands. No session gains
a capability it does not have today.

Workflow-started parity for the first read tool is fixed by
[ADR-0021](0021-console-bound-workflow-agent-context.md): only a run durably
linked from an owned console may derive that console's selection, and its
workflow context references immutable activity input rather than fabricating a
chat turn.

Append-only evolution of shipped builtin workflow definitions is fixed by
[ADR-0022](0022-versioned-builtin-workflow-evolution.md): interactive-chat
version 1 remains an exact zero-tool replay contract, version 2 carries the
accepted read-tool policy for new turns, and startup verifies both.

Generalized logical turns, provider-neutral checkpoints, repeated bounded tool
batches, complete attempt-adapter snapshots, safe `Auto` handoffs, one frozen
global budget, and legacy replay are fixed by
[ADR-0031](0031-generalized-durable-agent-turns-and-provider-neutral-handoffs.md).
The bounded M2/M3 slice now implements generalized persistence, interactive and
workflow admission, the shared legal-turn supervisor, ordered tool/checkpoint
continuations, safe `Auto` handoff, frozen budgets, and authorized
`GetAgentTurn` inspection. `ListAgentTurns`, `WatchAgentTurn`, protocol-client
parity, aggregate release proof, and GAP-009 closure remain pending; artifact
and authenticated gRPC transport runtime slices are implemented.

Completed assistant transcript history is valid checkpoint authority under
[ADR-0038](0038-checkpoint-history-authority.md) when it remains in the same
immutable context console and is the response of a completed source turn;
migration 0022 applies that rule in both SQLite and the store repository.

Frozen generalized tool authority is a terminal execution boundary under
[ADR-0039](0039-terminal-tool-authority-violations.md): a response that names
an unadvertised tool, or any tool without frozen authority, cannot trigger a
same-route repair request.

Canonical cross-transport RPC semantics, bounded replay-to-live and artifact
streams, artifact staging and publication, secure Unix and optional mutual-TLS
gRPC transports, completion ownership, and the pinned gRPC C++ 1.82.1
dependency are fixed by
[ADR-0032](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md).
The additive common, generalized-turn inspection, and artifact service Protobuf
schema and golden compatibility fixtures are delivered, together with the
bounded generalized-turn persistence/runtime, `GetAgentTurn`, artifact
transfer, shared stream, secure service configuration, vendored gRPC runtime,
completion ownership, and composed authenticated listener slices. The TLS
adapter carries artifact and watch streaming; the in-process and Unix adapters
retain their narrower `StartRun`/`GetRun`/`WatchRun` surface. Generalized-turn list/watch,
protocol-only clients, complete cross-adapter operation parity, transport
capabilities, and release readiness remain pending; GAP-009 and GAP-013 remain
open.

The per-attempt retry, repair, and failover ordering clarification is fixed by
[ADR-0033](0033-model-attempt-predispatch-state-boundary.md): every new model
attempt first commits a generation-fenced `model_pending` boundary, advances to
`model_streaming` only after its dispatch fact commits, and retains ADR-0031's
single terminal authority and ambiguity rules.

Transactional table rebuilds with populated foreign-key children are fixed by
[ADR-0023](0023-checked-deferred-foreign-key-rebuilds.md): the migration runner
validates the final graph before clearing SQLite's transient deferred-drop
counter, while preserving published migration bytes and checksums.

## Retroactive backlog

Phase 0 of [../roadmap.md](../roadmap.md) called for ADRs that predate this
directory. The decisions were made and are recorded informally in the
tech-spec/roadmap status prose; they should be captured here retroactively,
highest-leverage first:

1. Deterministic replay rather than Lua-stack serialization.
2. SQLite as the authoritative local state store (WAL, single daemon,
   UUIDv7 text IDs, epoch-millisecond timestamps).
3. Activities as the sole side-effect boundary, with effect classes and
   effect-aware lease recovery.
4. Frozen workflow source and engine-version compatibility keys
   (`fake-1`, `lua-5.5`).
5. Standard C++23 coroutines with project-owned structured concurrency
   (`centurion.async`) and a serialized `thread_executor`; store access
   serialized through one executor (the writer-queue decision is now recorded
   in 0002; the interim single-executor store remains until it is
   implemented — GAP-004).
6. Protobuf as the canonical service contract; gRPC as the intended socket
   transport; embedded in-process adapter first.
7. SQLx-compatible checked migration runner built into `centurion.store`.
8. CLIProxyAPI versus Centurion retry/failover responsibility split.
9. Lua release and compatibility policy (track latest stable line; frozen
   source, not bytecode, as the compatibility artifact).
