# Assessment: PR #21, process supervision and `command.exec`

## Status and scope

Point-in-time assessment, 2026-12-05. It covers
[pull request #21](https://github.com/locumipsum/centurion/pull/21),
branch `task/1047-process-supervision` at `ac982a3f` (last commit 2026-09-27):
93 commits, 207 files, about 24,400 lines added. The branch was cut from
`b98cb4aa`, the commit centurion-engine was extracted from.

It is assessed against [direction.md](../direction.md) and
[substrate-roadmap.md](../substrate-roadmap.md) on `main` at `6e3d3af3`, and
against centurion-engine `master` at `ace3534`: its `CLAUDE.md` (the engine
boundary), [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md)
and [use cases](https://github.com/locumipsum/centurion-engine/blob/master/docs/use-cases.md).

**Method.** The branch was read with `git show`, `git grep` and `git diff`; it
was not checked out, built or run. Each claim below is marked as **verified**
(read in code, migrations, tests or ADR text on the branch) or as taken from
the **description** (the pull request body or commit messages). No test was
run, so "tests" means the test cases that exist, not that they pass.

## Summary

The branch holds four kinds of work, mixed in one history:

- A **process supervisor** (`centurion.exec`). It is sound, well tested
  Centurion work that the new direction needs for both the headless backends
  and the build loop's exec tool.
- **Engine changes** made in Centurion's copy of the engine modules. These
  include two bug fixes the engine repository still lacks, and three
  migrations that alter engine-owned tables.
- **Daemon-era plumbing:** config keys, an RPC, Health fields, a second
  ledger.
- **Provider adapters** that run a whole vendor agent in a workspace. They
  conflict with the decision that one model-call activity is exactly one model
  call.

It cannot merge as it stands. **Recommendation:** close it and re-land the
pieces against the engine, in the order given at the
[end](#recommendation).

## Corrections to the pull request description (verified)

- **Task 6935 is done, not an open decision.** Workflow capability grants are
  decided in ADR-0068 (`07947cfa`) and built (`d12a657c`, migration 0033).
- **Task 6591 is registered in the daemon.** `3def2f51` "Register configured
  provider vendors in the daemon" calls `provider::descriptor` and
  `provider::extension_factory` from `src/lib/runtime/engine.cpp`.
- **A `command.exec@2` contract exists** alongside @1. It resolves the
  workspace by owner and takes the per-workspace lease. The description
  mentions only @1.
- **The per-attempt HOME/TMPDIR is not wired into `command.exec`.** It sets
  `scratch_` and `transcript_` to `nullopt`; only the provider path uses
  them.
- **The branch carries ADRs 0058 to 0073**, 16 in all. The description covers
  0059 to 0067.
- **ADR-0058 collides with a reserved number.** The engine's extraction plan
  (P5 row) reserves Centurion ADR-0058 for "depending on the engine and moving
  Centurion to C++26". On this branch 0058 is the workspace execution
  supervisor.
- **Every branch ADR is self-ratified**, dated 2026-09-23 to 09-26. None cites
  ADR-0040 or ADR-0020, the accepted decisions on contained execution and
  tool authority.
- **The merge is textually clean.** `git merge-tree` against `main` reports
  no conflicts. The conflicts are in meaning: the branch adds present-tense
  contract text to docs that `main` marks superseded (see
  [group 4](#4-superseded-or-conflicting)).

## 1. Fits the new direction as it stands

| Item | Commits and paths | ADRs | Tests | Serves |
|---|---|---|---|---|
| **Workspace execution supervisor**: a process group per command, a deadline, SIGTERM then SIGKILL kept armed until the whole group is gone, manual fork/exec with rlimits applied after closing inherited descriptors, a closed environment, bounded and encoded output, redacted telemetry, launch evidence, run classification (only ESRCH proves termination), transcript staging, per-attempt HOME/TMPDIR, a closed policy format, cancellation | `0a8e70fd`, `86f2beac`, `1d4bf9b0`/`a6cfc91e`, `9fbfc104`/`822d8321` (child signal reset), `1ec2802a`, `ea588597`/`45e00f32`/`fcf3eba9`, `1122b64b`, `45f18f9f`, `dcad7f09`, `3b686edb`, `04f63dc5`, `39b46697`, `2b81274c`/`ce95ecc1`, `1f4ba7c3`/`34cbd7d6`/`30edf29a`; `src/lib/exec/` | 0058, 0060, 0061 (superseded by 0066), 0063, 0064, 0066, 0069, 0071, 0072 | Strong. `tests/exec/` has 9 files: exec 19 cases, limits 8, policy 11, scratch 9, telemetry 6, transcript 9, encoding 12, classification 7, launch evidence 8 (verified by reading). Linux results (ctest 1339/1339) are from the description. | [§Decisions](../direction.md#decisions) "Effects … the sandbox are native C++ activities". It is the base the `claude -p` backend ([§Backends](../direction.md#backends)) and the build loop's exec tool ([§Build loop](../direction.md#build-loop)) both launch through. Not an engine piece: the engine runs no processes. |
| **Provider parsing and launch pieces, without the agent shape**: the stream parsers' usage, cost, session and last-result handling; blocked detection on the first 401/403/429 retry; the version probe | `7c8c0798` (Claude), `b0612271` (Codex), `ddf2b95d`; `src/lib/provider/{claude,codex,stream,readiness}.cpp` | 0073 (for these clauses only) | `claude_tests.cpp` 9 cases and `codex_tests.cpp` 5, each with 2 cases on recorded captures; `readiness_tests.cpp` 5 (verified) | §Backends: headless Claude Code and Codex. To fit, the parsers must also keep content blocks and `stop_reason`. The captures contain both, but the parsers drop them (verified). |
| **Credentials by reference and redaction**: `none`, `env:NAME`, owner-only `file:PATH`; an unprintable secret type; redaction across stream chunks; a fingerprint that carries a credential's name, never its value | `5d237b61`, `3483e15c`, `30edf29a`; `src/lib/config/providers.*`, `src/lib/provider/environment.cpp` | 0067 (this part), 0071 | `tests/config/provider_tests.cpp` 13 cases; `environment_tests.cpp` covers the allowlist, the file re-check and a credential split across chunks (verified) | §Backends and [§Gaps](../direction.md#gaps) "Secrets and sensitive data" |
| **Child environment allowlist** for vendor CLIs | `ddf2b95d`; `src/lib/provider/environment.cpp` | 0067 | `environment_tests.cpp` (verified) | §Backends. Two parts don't fit: attaching the operator's `CLAUDE_CONFIG_DIR` (it brings in MCP servers, plugins and skills), and running in the workspace instead of an empty directory. See [group 4](#4-superseded-or-conflicting). |
| **Fixture vendor**: a stand-in `claude`/`codex` with scripted behaviours (succeed, blocked, hang, echo-env) | `07d96afc`, `9c0a9c48`, `10eda138`; `tests/fixture_vendor/` | — | 15 cases tagged `[6595]`, including conformance to the captures (verified) | §Backends: a test double for the headless backends once its behaviours are reshaped to one call |
| **Recorded vendor captures** as parser fixtures: Claude Code 2.1.282 and codex-cli 0.157.0, success and auth failure | `10eda138`; `tests/provider/captures/` | — | Read by the adapter tests and the fixture conformance case (verified). Capture provenance is from the description. | §Backends, as golden inputs for parser tests only. They are not replay material: see [Provider adapters and the model-call activity](#provider-adapters-and-the-model-call-activity). They need re-recording with the stripped-down flags. |
| **`command.exec` refusals reach the activity row with their own class** (the handler set no `error_json`, so refusals arrived as `internal`) | `b8d47ce3` red, `c4c718ae` fix; `src/lib/command_exec/command_exec.cpp` | — | `tests/workflow/lua_contract_admission_tests.cpp`, 4 cases tagged `[6933]` (verified) | [§Tool calls](../direction.md#tool-calls): tools as engine activities. The engine's `validate_result` is already correct by design; the bug was in Centurion's handler. |
| **Run token budget, as a concept**: reserve per attempt, settle once, charge overruns, stay uncertain until reconciled | `98ac937d`, `7421a8d1`, `dd35727d`, `ad06a4fe`; `src/lib/runtime/policy.cpp`, `src/lib/store/`, `src/lib/provider/{host,launch}.cpp` | 0070 (amends 0043) | `runtime_policy_tests.cpp` 2 cases; `activity_repository_tests.cpp` "token reservations share one ceiling, settle once, and charge overruns in full"; 6 provider cases (verified by name) | [§Model-call activity](../direction.md#model-call-activity) (token usage) and [§Archived runs](../direction.md#archived-runs-as-benchmarks) ("caps the re-run with a budget"). **As written it conflicts with the engine boundary**: it adds token columns to the engine table `run_resource_budgets` (group 4). It belongs in a Centurion-owned table layered on engine ADR-0012's run budgets. |
| **Child signal reset before `execve`** (every disposition to default, an empty mask) | `9fbfc104`, `822d8321`; `src/lib/exec/exec.cpp` | — | `exec_tests.cpp` "a child starts with default signal dispositions and an empty mask" (verified) | Part of the supervisor; needed by any exec tool |
| **Test hygiene and the container gate**: derived migration counts and revert ladders (6928), gate migration checks derived from the tree, an apt.llvm.org pin with a libc++ version guard | `73ad88b4`, `bbe3a290`, `d9c3119e`; `tests/support/migration_ladder.cppm`, `tests/architecture/verify_installed_migrations.cmake`, `docker/centuriond.Dockerfile` | — | Test infrastructure itself. "609 tests pass with a throwaway migration" is from the description. | Repository health; still useful after P5 |

## 2. Belongs in centurion-engine

The engine was extracted at the branch's base, so none of these are in the
engine repository. Engine equivalents were checked at `ace3534`.

| Item | Commits and paths | ADRs | Tests | Engine today |
|---|---|---|---|---|
| **Refuse a completion larger than its reservation** (6941) | `31753dbd`, `48bf5b73`; `src/lib/store/` `complete` | 0043 | `tests/activity/activity_worker_tests.cpp` (verified by name) | **Bug present** (verified): `src/store/activity.cpp:1371-1404` commits a completion whose reservation settle matched no rows, leaving the reservation `reserved`. Port it; no ADR needed. |
| **Settle a proven overrun** (6942), migration 0036 on `activity_attempt_resource_reservations` | `cdd7bd4c`, `f35f03bc`; `migrations/0036_*` | decision 1154 (description) | `tests/extension/extension_recovery_tests.cpp` 1 case | **Bug present** (verified): `activity.cpp:2385-2451` refuses a proven over-reservation as `conflict`, so the row stays `uncertain`. Port it with an engine ADR amending ADR-0012, because it changes an engine table. |
| **Skip a run whose budget refuses a claim** (6938) | `d9f34780`, `c610eb67` | 0043 | Activity worker cases (by name) | **Covered differently** by engine ADR-0012: a terminal refusal fails the activity with `resource_exhausted`. A refusal that waiting would fix returns no row from a `LIMIT 1` oldest-pending query (`activity.cpp:666-667`, `:950-954`). That probably lets one run at its ceiling block claims for every other run. This was inferred from reading, not tested, and is worth an engine issue. |
| **Workflow capability grants**: a definition may use only the capabilities its installed bundle grants | `07947cfa` (ADR), `d12a657c`; migration 0033 on `workflow_definitions`; `src/lib/lua/lua.cpp` (`ungranted_capability`); `src/lib/store/`; `src/cmd/daemon/bundles.cpp` | 0068 (on 0040, 0047, 0055) | 11 cases across `tests/lua/lua_tests.cpp`, `tests/store/workflow_bundle_tests.cpp` and `tests/daemon/bundle_loading_tests.cpp` (verified) | **Missing.** Authorization is host-wide only (`src/extension/extension.cpp` `authorize`). A non-AI consumer could use it: media-vault could let only `MetadataExport` hold a library-write capability. It belongs in an engine ADR with a vocabulary the host registers; Centurion keeps its capability names. |
| **`async::offload`**: run blocking work off the executor thread | `60616240` red, `31d705f9`; `src/lib/async/async.cppm` | — | `tests/async/async_tests.cpp` 2 cases | **Missing.** The engine's `src/libs/async` has only the bounded `blocking_executor`. impulsor and media-vault workers block too. |
| **Per-workspace exclusive lease** | `cf884fe2`, `08ac8426`; migration 0029 `workspace_execution_leases` | 0059 (lease half), 0072 | `tests/store/workspace_execution_lease_tests.cpp`, `tests/recorded_launch/` (busy workspace, an unconfirmed kill keeps the lease) | **Accepted, not built** as engine exclusive keys ([ADR-0023](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0023-deduplicated-starts-and-exclusive-keys.md)). The lease should become a consumer of that, not a separate table. |
| **SIGPIPE in a serving process** | `edbf64c8`, `822d8321`; `src/cmd/{daemon,cli}/main.cpp` | — | `tests/daemon/process_tests.cpp` "a serving daemon survives SIGPIPE" (verified) | **Not handled.** `centurion-workflow serve` installs only SIGINT and SIGTERM. It writes only to stderr today, so the exposure starts when ADR-0014's transport is built. That ADR should require it, and the engine's consumer guide should tell embedders, as the branch's guide does. |
| **Derived migration counts and revert ladders** | `73ad88b4` | — | — | **Not derived:** `src/store/store.t.cpp:95,147-165` hardcodes the count and the ladder. A low-priority port. |
| **Leftover `token_limit` policy key** (found while checking, not on the branch) | — | — | — | The engine fingerprints `token_limit=none` (`src/store/store.cpp:35`, `src/store/detail.cppm:1134,1159`), a word the boundary rule forbids. It should be removed in the engine. |

## 3. Daemon-era work

Each item depends on the open question in direction.md
[§Open questions](../direction.md#open-questions): how much of `centuriond`,
its gRPC transport and console stays. Engine ADR-0014 (a shared engine daemon)
is accepted with no code. It says Centurion "keeps its own transports".

| Item | Commits and paths | ADRs | Tests | To keep it if the daemon stays |
|---|---|---|---|---|
| **Daemon config keys**: `command_policy`, `providers`, `deployment`; their validation and projection at startup; folding them into the effective fingerprint | `6bb00df1`, `54320432`, `642419da`; `src/cmd/daemon/config.cppm`, `main.cpp`, `src/lib/runtime/engine.cpp:2538-2600, 2676-2727` | 0065, 0067 | `daemon_tests.cpp` 4 cases on `command_policy`; `process_tests.cpp` 4 on providers and deployment (verified by name) | Re-home the registration onto the engine's extension registry after P5 (roadmap step 1). The keys can stay as Centurion config. |
| **Command execution ledger, policies and observations** | `cf884fe2`, `24c28255`, `815f0993`, `03a20170`, `fe9b0fd7`; migrations 0029–0032, 0035 | 0059, 0062, 0065, 0072 | `tests/store/command_*_tests.cpp` | Re-justify the ledger against direction.md §Tool calls, "the engine's history is the tool ledger", and ADR-0040's "No second tool ledger". Keep only what engine history and activity results can't carry: the policy digest and network posture. Its foreign keys to the daemon's `workspaces` and `artifacts` tie it to the daemon. |
| **`recorded_launch`**: joins a launch to the ledger, the lease and workspace ownership | `75891d28`, `af0e7b41`, `003852bf`/`d8501e7e`, `c0fc9910`; `src/lib/recorded_launch/` | 0059, 0064, 0072 | `recorded_launch_tests.cpp` 10 cases (verified by name) | It moves with the ledger decision. |
| **`RunService.ListRunExecutions`**, `client::list_run_executions` and CLI `run executions`; migration 0037 | `c0fc9910`, `da9d5c35`; `protos/centurion/v1/run.proto`, `src/lib/daemon_service/`, `src/lib/client/`, `src/cmd/cli/` | 0059, 0071, 0072 | `run_service_tests.cpp` 1 case; protocol, gRPC and TCP mapping checks. **The CLI path has no test** (verified). | If `centuriond` stays, it stays as a Centurion RPC. If it goes, launch rows belong on the run-event stream ([§Live view](../direction.md#live-view)), wherever that is served. |
| **Health `ProviderReadiness`** | `3bdf9c15`; `health.proto`, `src/lib/daemon_service/console_*` | 0067, decision 1158 | `daemon_tests.cpp` 1 case | The same as above. Its subject, vendor agents, is in group 4. |
| **`workspace.register@1` / `workspace.unregister@1`** as activities | `5a391a2c`; `src/lib/workspace_activity/` | 0068 | `provider_host_tests.cpp` 2 cases tagged `[6704]` | They wrap the daemon's RegisterWorkspace path and depend on the daemon's workspace tables. |
| **`filesystem.workspace.read@1`** as an extension-registry activity: it takes a workspace id, never a path, and reuses `main`'s handle-relative, no-follow reader | `23a4ac31`; `src/lib/workspace_activity/` | 0068, 0020 | `provider_host_tests.cpp` 2 cases tagged `[6602]` and a registration check. **No Lua end-to-end test** (verified). | This is roadmap step 3 (a tool as an engine activity), so it fits the direction. But it resolves through the daemon's `workspaces` table and the run-owner principal. One string now names both an activity and a capability. |
| **Daemon end-to-end harness** | `4d13f6a4`, `3def2f51`, `53804053`, `ad06a4fe`, `30edf29a`, `d8501e7e`, `b86b1c7b`, `23a4ac31`, `5a391a2c`; `tests/daemon/provider_host_tests.cpp` (931 lines) | 0068–0073 | More than 20 cases (verified by name) | Port to a harness hosted on the engine after P5. |
| **SIGPIPE ignored in `centuriond` and the CLI** | `822d8321` | — | `process_tests.cpp` | Keep it as long as the daemon exists. The engine-side lesson is in group 2. |
| **Test hygiene tied to the daemon or the embedded runtime**: gRPC fixture under a deep TMPDIR (6921), daemon database leaking into the build tree (6934), overlapping source-consumer builds (6924) | `8dacd1cc`/`1f934d9c`, `937299dd`/`0e943eee`, `769e44fb` | — | The fixes are tests | 6921 and 6934 matter while the daemon exists. 6924 is superseded once the embedded runtime moves to the engine (P5). |

## 4. Superseded or conflicting

| Item | Commits and paths | ADRs | Tests | Conflict |
|---|---|---|---|---|
| **`provider.agent.<vendor>@1`**: a whole vendor agent session in a workspace, `at_most_once`, capability `process.provider.agent`, `tool_access` read-only or edit, the vendor's own tools on, registered in the daemon | `a1e09587`, `4d13f6a4`, `3def2f51`; `src/lib/provider/{provider,host,launch}.cpp` | 0073, 0067, 0068, 0070, 0072 | `provider_tests.cpp` 10, `launch_tests.cpp` 13, `provider_host_tests.cpp` (verified by name) | Conflicts with [§Decisions](../direction.md#decisions) ("one activity is exactly one model call"), [§Model-call activity](../direction.md#model-call-activity) and [§Invariants](../direction.md#invariants). See the next section. |
| **Claude argv**: `-p --output-format stream-json --verbose --permission-mode dontAsk --allowedTools=Read,Grep,Glob[,Edit,Write] -- <brief>`, run in the workspace with the operator's `CLAUDE_CONFIG_DIR` | `7c8c0798`; `src/lib/provider/claude.cpp:158` | 0073 | `claude_tests.cpp` | §Backends asks for its own system prompt, tools and MCP servers off, one turn, run from an empty directory. None of those is done (verified: no system-prompt, max-turns or MCP flag). |
| **Codex argv**: `exec --json --sandbox read-only|workspace-write -- <brief>` | `b0612271`; `src/lib/provider/codex.cpp` | 0073 | `codex_tests.cpp` | The same: the full sandboxed agent, not one call. |
| **`command.exec` as the exec tool** | `6c95d705`, `98a14d60`, `60616240`, `75891d28`, `af0e7b41`, `b86b1c7b`; `src/lib/command_exec/` | 0059, 0062, 0065 | `command_exec_tests.cpp` 11 cases; 4 Lua cases `[6933]`; 6 daemon cases `[6931]`. **Every end-to-end test uses @1; @2's leased path is tested only for parsing and naming** (verified). | Conflicts with ADR-0040 on capabilities, handles and effect class. See [`command.exec` against ADR-0040](#commandexec-against-adr-0040). |
| **Engine-table migrations decided by Centurion ADRs**: 0033 (`workflow_definitions`), 0034 (`run_resource_budgets` plus `activity_attempt_token_reservations`), 0036 (`activity_attempt_resource_reservations`) | `d12a657c`, `dd35727d`, `f35f03bc` | 0068, 0070, decision 1154 | Store tests | Engine ADR-0005: writes to engine tables go through engine operations, and these tables move to the engine schema at P5. 0034 also puts the word token into an engine table. |
| **ADR-0058's number** | `docs/adr/0058-workspace-execution-supervisor.md` | — | — | Reserved by the engine extraction plan for Centurion's P5 ADR |
| **Docs written as the current contract inside superseded docs** | `docs/consumer-integration.md` (+177 lines: `command.exec` @1/@2, the `providers` key, `deployment`, Health, the token budget); `docs/tech-spec.md` (a new "Provider-process activities" section citing a provider spec's D1–D16, which isn't in this repository); `docs/gap-analysis.md` (new capabilities); `docs/data-model.md` (migrations 0029–0037) | — | — | `main` marks these "Superseded 2026-12-05 … not authoritative". On the branch they read as present-tense contract. `docs/transport.md` and `docs/library-consumption.md` are not updated, and are now stale in the other direction. |
| **Planar as the consumer** of `command.exec` and `provider.agent` | PR body ("Planar, under its decision 1075"); ADR-0068 lines 31 and 95 ("Planar reaches it through bundles") | 0055, 0068 | — | [§Loop authoring skills and agent](../direction.md#loop-authoring-skills-and-agent): Planar's job ends at the spec bundle, and Centurion's skills write the loop. The consumer is a Centurion-authored loop. Planar's `master` references none of this (verified). |

## Provider adapters and the model-call activity

**They are two different activity types, and on this branch the adapter
conflicts with the direction.**

- **`provider.agent.<vendor>` delegates a task to a vendor's agent.** Its
  input is a free-text brief, a workspace and `tool_access`. The vendor's own
  loop decides how many turns to run and which tools to use. Its output is a
  reduced verdict: final text, session id, usage with cost, and a transcript
  artifact. It is `at_most_once` and holds a workspace lease (verified in
  `claude.cpp`, `codex.cpp`, `host.cpp:310`).
- **The model-call activity in direction.md is exactly one model call.** It
  is shaped like a direct API call: system prompt, messages in Centurion's
  content-block format and tool definitions in; content blocks, stop reason,
  usage, latency, cost and the raw response out. It is recorded, replayable
  and cacheable. The headless backends exist to implement that shape cheaply,
  stripped to one turn with tools and MCP off.

**An agent-delegation activity could still exist**, as a tool-like or
subagent activity that a loop calls. direction.md doesn't name one. Adding it
would be a new decision, not an implementation of the model-call activity.
ADR-0073 defines it, so ADR-0073 should be superseded, not carried over.

**Reusable for the headless backends:**
- the parsers' usage, cost and session handling, and their blocked detection;
- the `--` before the brief;
- the closed environment and per-attempt HOME/TMPDIR;
- credential references and redaction;
- the version probe;
- the fixture vendor.

**What must change:**
- the flags: an explicit system prompt, tools and MCP off, one turn;
- the working directory: empty;
- the operator's config directory: not attached;
- the parsers: they must keep content blocks and `stop_reason`;
- the effect class: retryable, not `at_most_once`.

**The captures are not replay material.** The replay backend returns recorded
model-call results from a run's history, in Centurion's format, keyed by the
activity's input. The captures are raw vendor stdout pinned to two CLI
versions. They are parser fixtures.

## `command.exec` against ADR-0040

`command.exec` is a sound, host-native command runner. It is not the
contained exec tool ADR-0040 and direction.md ask for.

**What it meets** (verified):
- no shell, an absolute binary, a fixed argv prefix;
- an empty environment;
- process-group kill with a deadline (120 s by default);
- rlimits;
- bounded, encoded output;
- supervision off the executor thread;
- an exclusive lease per workspace (@2 only);
- terminal refusals, and an unconfirmed kill that keeps the lease (ADR-0072).

**What is missing:**
- **Capabilities.** `required_capabilities_ = {}` (`command_exec.cpp:312`);
  the comment says the allowlist is the grant. ADR-0040 requires separately
  granted `process.build`, `process.test` and `process.project_script`, frozen
  in the snapshot and checked again before each effect.
- **Handles.** @1 takes a caller-supplied `workspace_root` path and no lease.
  @2 takes a caller-supplied workspace id. ADR-0040 says the workspace comes
  from the frozen snapshot, never from arguments, and containment rests on
  retained handles. The working directory is a canonical path, not an open
  root handle.
- **Effect class.** ADR-0040 classes a process run as `opaque_effect`, never
  repeated automatically. The branch maps it to `idempotent` (read) or
  `reconcilable` (write), refuses `at_most_once` under both descriptors, and
  registers no reconciler for `command.exec.write`. An ambiguous `idempotent`
  run can be retried.
- **Containment.** No filesystem containment: ADR-0058 says the working
  directory is not a boundary. No network containment: ADR-0062 records
  posture as authorization, not containment.
- **Build-loop needs.** No worktree and no commit per step
  ([§Build loop](../direction.md#build-loop)). No closed git inspection set.
- **An operator-facing statement.** ADR-0040 requires a statement that
  approving a policy is an act of trust. There is none.
- **The per-attempt HOME/TMPDIR** is not used by `command.exec`.
- **A second ledger**, which ADR-0040 rules out.

## Proposed wording for direction.md

Not applied. The last bullet of [§Tool calls](../direction.md#tool-calls)
would read:

> - **A decision without code on `main`:**
>   [ADR-0040](../adr/0040-capability-gated-workspace-mutation-and-contained-execution.md)
>   (accepted 2026-08-03) covers workspace mutation and contained execution.
>   No write tool exists anywhere. Unmerged pull request #21 adds a host-native
>   command runner, `command.exec` (contracts @1 and @2), as extension-registry
>   activities allowlisted by the daemon's `command_policy`. It is not
>   ADR-0040's contained exec tool: it requires no capability grant, takes its
>   workspace from arguments, contains neither filesystem nor network access
>   (network posture is recorded, not enforced), and classes process runs as
>   `idempotent` or `reconcilable` rather than `opaque_effect`.

The [§Implementation status](../direction.md#implementation-status) row would
read: "Write and exec tools in a sandbox | Planned | ADR-0040 (accepted; no
code on `main`). An uncontained command runner exists on unmerged PR #21."

## Branch ADRs

| ADR | Title | Verdict | Reason |
|---|---|---|---|
| 0058 | Workspace execution supervisor | Centurion, renumbered | Process supervision belongs in Centurion. The number is reserved for P5. |
| 0059 | Command execution ledger and workspace lease | Split: the lease becomes a use of engine ADR-0023; the ledger is moot unless re-justified | The engine's history is the tool ledger |
| 0060 | Command output encoding | Centurion | A detail of activity results |
| 0061 | Per-child resource ceilings | Moot | Superseded by 0066 on the branch |
| 0062 | Command network posture | Centurion | Consistent with ADR-0040: posture, not containment |
| 0063 | Command telemetry redaction | Centurion | Serves §Gaps, secrets |
| 0064 | Launch evidence binding | Centurion | Uses the engine evidence API without changing it |
| 0065 | Projected command policy | Centurion, daemon-era | The policy comes from daemon config |
| 0066 | CPU ceiling, soft under hard | Centurion | |
| 0067 | Provider configuration | Centurion, revised | Credential references carry over; the daemon `providers` key depends on the daemon question. Never an engine ADR. |
| 0068 | Workflow capability grants | **Engine ADR** | A generic rule on an engine table, enforced in the engine's Lua resolver, with a vocabulary the host registers |
| 0069 | Supervisor cancellation | Centurion | |
| 0070 | Run token budget | Centurion, rewritten | Tokens in a Centurion table over engine ADR-0012's run budgets, not on `run_resource_budgets`. It amends ADR-0043, which engine ADR-0012 replaced. |
| 0071 | Streaming output redaction | Centurion | |
| 0072 | Unconfirmed termination keeps the lease | Centurion | Follows the lease; it must be restated against ADR-0023 if the lease moves |
| 0073 | Provider process contract | **Moot, or superseded** | It defines agent delegation, which contradicts the model-call activity. A new Centurion ADR for the headless backend replaces it and can keep two of its clauses: blocked detection from the first retry, and scrubbing the credential from the transcript. |

Two further engine ADRs are needed for work on the branch that has no ADR:
- the overrun settlement in 6942, amending engine ADR-0012;
- `async::offload`, if the engine's guide counts it as a concurrency-topology
  change.

## Open and blocked tasks

| Task | What it is | Under the new direction |
|---|---|---|
| 6935 | Capability admission per workflow | Done on the branch (verified). **Changes:** the decision moves to an engine ADR. |
| 6589 | Recovery proof rule for at-most-once provider attempts | **Changes.** It matters less when a headless model call can be retried; it is needed again only if an agent-delegation activity is kept. |
| 5817 (draft plan 984) | Adopt or reap an orphaned child after a crash | **Still needed** for anything that supervises processes, including ADR-0040's exec tool. The likely home is the exec layer, using engine effect evidence. |
| 6591 | Provider descriptor family | Done and registered (verified). **Superseded** in this shape. |
| 6938, 6941, 6942 | Budget claim skip, oversized-completion refusal, overrun settlement | Done on the branch. **They move:** these are engine semantics, and 6941 and 6942 are open bugs in the engine. |
| 6799 | Poll interval compiled, not configurable (`docs/roadmap.md` on the branch) | Daemon-era; it depends on the daemon question |
| Plan 1045 M2 / plan 1048 | Provider adapters | **Changes** into [substrate-roadmap.md](../substrate-roadmap.md) step 2: the stripped `claude -p` backend and a replay backend |
| 6921, 6924, 6928, 6934 | Test hygiene | Done. 6928 stays useful. 6921 and 6934 last only as long as the daemon. 6924 ends at P5. |

## What was verified

**Verified on the branch:**
- every commit-to-path mapping above;
- the migration SQL for 0029–0037, and which tables each alters;
- ADR texts 0058–0073, their self-ratification, and that none cites ADR-0040;
- the two argv builders, and that neither passes a system-prompt, max-turns or
  MCP flag;
- the provider result shape;
- the provider registration in the daemon (`3def2f51`);
- `command.exec`'s empty `required_capabilities_` and its effect mapping;
- the Lua capability check, and the policy snapshot's token key;
- that the merge has no textual conflicts;
- the test case names cited;
- the engine-side bugs and absences at `ace3534`;
- the reserved ADR-0058 number;
- that Planar's `master` uses none of this.

**Taken from the description, commit messages or ADR text only:**
- that any test passes, including the Linux results (ctest 1339/1339) and
  "609 tests with a throwaway migration";
- the break-probe kill counts;
- the provenance and sanitizing of the captures;
- what decisions 1075 and 1149–1158 and plans 984, 1045 and 1048 say;
- the store-side bodies of `reserve_tokens`, `settle_tokens`, `c610eb67` and
  `f35f03bc`;
- that GitHub Actions has not run since 2026-09-23.

**Inferred, not tested:** that the engine's claim query lets one run at its
concurrency ceiling block other runs.

## Recommendation

**Close PR #21 and re-land its pieces against the engine.** Keep the branch
as the source to cherry-pick from.

**Why not merge as it stands:**
- It would put three engine-table migrations and two engine-shaped ADRs into
  Centurion just before P5 moves those tables to the engine. That makes the
  P5 backfill larger.
- It takes the ADR number P5 needs.
- It ships an agent-delegation activity that contradicts a recorded decision.
- It writes current-contract text into docs `main` has just retired.

**Why not merge after changes:** the changes needed touch every group:
renumbering, moving engine work out, reshaping the provider activity, and
rewriting the docs. They amount to re-landing anyway.

**Why not split into PRs by group against this repository:** the base has
moved. Most pieces should land on top of P5 or in the engine repository, not
on `main` as it is.

**Order:**

1. **Engine fixes, independent and small.** Port 6941, and 6942 with an
   engine ADR amending ADR-0012. Add `async::offload`. Open an engine issue
   for the possible claim blocking. Remove the leftover `token_limit` key. Add
   the SIGPIPE requirement to ADR-0014's transport and to the consumer guide.
2. **Engine ADR and feature for workflow capability grants**, generalizing
   ADR-0068 with a vocabulary the host registers. Separately, build engine
   ADR-0023's exclusive keys, which the workspace lease will use.
3. **Substrate roadmap step 1 (P5):** Centurion consumes the engine, taking
   ADR-0058 as reserved.
4. **The supervisor** (`centurion.exec`) as a Centurion module on the engine,
   with its tests and ADRs 0060, 0063, 0064, 0066, 0069, 0071 and 0072. The
   supervisor ADR gets a new number. No daemon wiring.
5. **Roadmap step 2:** the headless `claude -p` and Codex backends for the
   model-call activity, reusing the parsers, the environment allowlist,
   credential references, redaction, the version probe and the fixture
   vendor. Write a new ADR replacing 0073, revise 0067, and re-record the
   captures with the stripped flags. Put the run token budget (a rewritten
   ADR-0070) here, in a Centurion table.
6. **Roadmap step 3:** `filesystem.workspace.read` as a tool activity, with a
   Lua end-to-end test, without the daemon's workspace tables if the daemon
   question allows it.
7. **Before the build loop and roadmap step 9:** an exec tool designed
   against ADR-0040, built on the supervisor, with these changes from
   `command.exec`:
   - granted `process.*` capabilities;
   - the workspace taken from a snapshot handle;
   - `opaque_effect`;
   - a worktree.
   Task 5817 (orphan adoption) lands with it.
8. **Daemon-era items** wait for the daemon decision: the config keys,
   `ListRunExecutions`, Health readiness, `workspace.register`, the command
   ledger, and the daemon end-to-end harness.

Before closing #21, rewrite its description to state its true state: 6935
and 6591 are done, and a @2 contract exists. Then link this assessment, so
the record is accurate.
