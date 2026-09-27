# Integrating Centurion as a library

How an external application builds Centurion into its own process, implements an
activity contract, installs a workflow it can start, and survives an upgrade or a
crash. This is the **procedure**; the boundaries, invariants, and delivery status
it rests on belong to
[library-consumption.md](library-consumption.md) and are not restated here.

Every command below was executed end to end from an empty directory before this
document was committed; the sequence is reproduced in
[The verified journey](#the-verified-journey).

## Status and scope

This document owns the consumer-facing procedure: prerequisites, source
consumption, extension authoring, bundle installation, runtime configuration,
upgrade, and recovery. It is **descriptive** — it describes what a consumer can
do today, and it moves when that changes.

It defers:

| For | Read |
|---|---|
| Which boundaries are public, what is built, what is open | [library-consumption.md](library-consumption.md) |
| Replay semantics, activities, determinism | [workflow-engine.md](workflow-engine.md) |
| Wire contract, framing, auth, streaming | [transport.md](transport.md) |
| Whole-system architecture | [tech-spec.md](tech-spec.md) |
| Schema, state machines, transaction rules | [data-model.md](data-model.md) |
| Toolchain pins and container parity | [toolchain-parity.md](toolchain-parity.md) |

**There is no installable Centurion library package.** Centurion defines no
export set, and its only `install()` rules are the reversible migrations and the
two stock command binaries. Consumption is `add_subdirectory()` against
namespaced ALIAS targets. A separately installed CMake package and a prebuilt ABI
are deferred behind proving source consumption first — see
[library-consumption.md § Source consumption](library-consumption.md#source-consumption).
Do not go looking for `find_package(centurion)`; it does not exist, and its
absence is a decision rather than an omission.

The reference implementation of everything below is the acceptance fixture, which
runs in CI as `centurion.source-consumer.independent-acceptance`:

- [`tests/source_consumer/extension_fixture/host_main.cpp`](../tests/source_consumer/extension_fixture/host_main.cpp)
  — the host: migrate, install and publish a bundle, register and authorize an
  extension, serve the runtime. Given a vendor CLI path it also configures that
  vendor through `runtime_configuration::providers_`, registers a workspace for
  its listener principal, and publishes a second bundle granted
  `process.provider.agent` and `filesystem.workspace.read` (task 6603).
- [`tests/source_consumer/extension_fixture/client_main.cpp`](../tests/source_consumer/extension_fixture/client_main.cpp)
  — the caller: a separate process linking only `centurion::client`. It runs
  the extension bundle, then the provider bundle: the fixture vendor writes a
  file in the registered workspace, `filesystem.workspace.read@1` returns it as
  the run's result, and `list_run_executions` must report exactly one completed
  `provider_agent` launch.
- [`tests/source_consumer/extension_fixture/CMakeLists.txt`](../tests/source_consumer/extension_fixture/CMakeLists.txt)
  — the superproject: foundation stack, both stock command targets off, link
  closures asserted.
- [`tests/source_consumer/run_extension_consumer.cmake`](../tests/source_consumer/run_extension_consumer.cmake)
  — the driver, which deletes the staged Centurion checkout before either
  process runs, so nothing here can succeed by reaching back into the source
  tree.

## Prerequisites

Centurion is not portable to an arbitrary compiler and does not try to be. A
consumer's toolchain must match the pins in the root `CMakeLists.txt` and
`CMakePresets.json`:

- **CMake 4.3.x or 4.4.x** and the **Ninja** generator. Module dependency scanning
  does not work with the Makefiles generator. The range has an upper bound
  because the `import std` gate below is a per-release UUID: Centurion's root
  `CMakeLists.txt` knows 4.3 and 4.4 and hard-errors on anything newer until the
  UUID for that release is added.
- **Homebrew LLVM clang and its libc++** (`/opt/homebrew/opt/llvm` on macOS).
  The macOS SDK libc++ ships no `std` module.
- **C++23 or later.** The consumer selects `CMAKE_CXX_STANDARD` *before*
  `add_subdirectory()`, and Centurion builds its whole module graph at that
  standard. The reference fixture selects 26.
- **The `import std` experimental gate**, set before the consumer's `project()`
  call, because Centurion's public module file sets require the same gate as the
  shipped sources:

```cmake
if(CMAKE_VERSION VERSION_LESS 4.4)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "451f2fe2-a8a2-47c3-bc32-94786d8fc91b") # CMake 4.3.x
elseif(CMAKE_VERSION VERSION_LESS 4.5)
  set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD
      "f35a9ac6-8463-4d38-8eec-5d6008153e7d") # CMake 4.4.x
else()
  message(
    FATAL_ERROR
      "Unsupported CMake ${CMAKE_VERSION}: update the CxxImportStd experimental UUID")
endif()
```

Match the root file's three branches, including the `FATAL_ERROR` arm. A
two-branch copy that falls through to the 4.4 UUID on CMake 4.5 does not avoid
the problem — Centurion's own root then raises that same fatal error, after the
consumer has already configured past the point the mismatch was detectable.

Each target the consumer writes that imports a Centurion module sets
`CXX_MODULE_STD ON`.

## Step 1 — consume the source

Take a **pinned** checkout (a release archive with a hash, or a pinned commit).
Centurion vendors its dependencies under `vendor/` and commits them, so
configuring touches no network — but only if the checkout is complete. A sparse
checkout, or a source archive assembled without `vendor/`, will fail to
configure: the missing dependency is not fetched, it is simply absent.

The consuming superproject owns the shared foundation stack, disables both stock
command applications, and then adds Centurion:

```cmake
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_PIC ON CACHE BOOL "" FORCE)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/spdlog/f415" consumer-spdlog EXCLUDE_FROM_ALL)
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/simdjson/e2e5" consumer-simdjson EXCLUDE_FROM_ALL)
add_subdirectory("${CENTURION_SOURCE_DIR}/vendor/etc/v0.2.0" consumer-etc EXCLUDE_FROM_ALL)

set(CENTURION_BUILD_DAEMON OFF CACHE BOOL "" FORCE)
set(CENTURION_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CENTURION_MIGRATIONS_PATH "${CENTURION_MIGRATIONS_PATH}" CACHE PATH "" FORCE)

add_subdirectory("${CENTURION_SOURCE_DIR}" centurion)
```

Four targets are the consumer-facing set:

| Target | Module | What the consumer uses it for |
|---|---|---|
| `centurion::runtime` | `centurion.daemon` | `runtime_configuration`, `runtime`, `migrate_database` |
| `centurion::extension` | `centurion.extension` | `activity_descriptor`, `activity_handler`, `registry`, evidence |
| `centurion::store` | `centurion.store` | `bundle_repository` — bundle install/publish/retire/uninstall |
| `centurion::client` | `centurion.client` | the out-of-process caller |

`centurion::store` is in that list because bundle installation is a host-process
capability with **no** RPC ([ADR-0047](adr/0047-host-installed-bundle-admission.md)),
and today the only way to reach it is the store target. That the consumer-facing
set therefore includes an execution component is an open question about where
bundle installation sits relative to the runtime boundary, tracked as **task
6723** — see [Known limitations](#known-limitations). Name it explicitly in
`target_link_libraries` rather than relying on `centurion::runtime`'s transitive
closure, so the day that gap closes your build says so.

A host links `centurion::runtime centurion::extension centurion::store`. A caller
links `centurion::client` and **nothing else**: the client target is structurally
forbidden to depend on any execution component, enforced at configure time by
`cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule. Assert that
property on your own executables too — the fixture walks its own link closure
rather than assuming it, using its own CMake function so that a Centurion
boundary is not checked with a Centurion-private helper.

Nothing under `src/cmd/` is reachable. The module `centurion.daemon.config` is
command-application private; a consumer that imports it fails to compile, and the
fixture builds a target that proves exactly that.

## Step 2 — author an extension

An extension is the consumer's own implementation of an activity contract,
reached through nothing but the abstract interface `centurion.extension` exports.

1. **Describe the contract.** `extension::activity_descriptor` is a frozen tuple:
   namespace, name, contract version, input and result schema digests, result
   nullability, effect class, required capabilities, and a per-descriptor ceiling
   on live handler instances. The qualified name a workflow schedules is
   `namespace.name@version`.

   **`effect_` is the field most easily got wrong, because it has a default.**
   It is a `store::activity_effect` and it defaults to `unsafe`
   ([`src/lib/extension/extension.cppm`](../src/lib/extension/extension.cppm)),
   which is the safe default but not a free one: an `unsafe` activity never
   retries automatically after ambiguous worker loss and waits for an operator.
   The five classes, what each means, and which of them recover automatically
   are specified once, in [tech-spec § Activity scheduler](tech-spec.md#activity-scheduler)
   and in the retry table under
   [gap-analysis GAP-001](gap-analysis.md#gap-001--activity-effects-and-reconciliation);
   read them rather than guessing from the enumerator names. `reconcilable` in
   particular is an obligation on the **consumer**: it is dispatchable again only
   after a *type-specific reconciler you supply* proves the effect absent, so
   declaring it without writing one parks the activity indefinitely.

   The reference fixture declares `.effect_ = pure` because its handler has no
   external effect. Copying the fixture and then making the handler effectful —
   which the evidence note at the end of this step describes how to do — means
   changing `effect_` in the same edit.
   A handler with an effect declared `pure` is retried automatically on the same
   evidence, which is how a consumer duplicates an irreversible side effect.
2. **Implement the handler.** Derive from `extension::activity_handler` and
   override `execute`. It is a **coroutine**, not a plain function: the override
   must return `async::task<activity::execution_result>` and `co_return` the
   outcome. This declaration is the one
   [`tests/source_consumer/extension_fixture/host_main.cpp`](../tests/source_consumer/extension_fixture/host_main.cpp)
   compiles against the shipped pure virtual in
   [`src/lib/extension/extension.cppm`](../src/lib/extension/extension.cppm),
   reproduced verbatim:

   ```cpp
   auto execute(centurion::async::task_scope& owned_work, centurion::activity::activity_context context)
       -> centurion::async::task<centurion::activity::execution_result> override {
   ```

   Writing `-> activity::execution_result` instead does not compile; clang
   rejects it with *"virtual function 'execute' has a different return type"*.
   One handler instance serves one attempt.
3. **Register a factory against an executor you own.** `registry::register_extension`
   binds the factory to an executor the **host** supplies. Ownership is the
   host's, not the runtime's, because a bounded shutdown must not destroy the
   dependencies of a handler that has not drained
   ([ADR-0052](adr/0052-host-composed-extension-runtime.md),
   [ADR-0051](adr/0051-bounded-shutdown-and-the-independent-force-deadline.md)).
   The registry, its executor, and everything a factory captures must outlive the
   runtime.
4. **Authorize it separately.** `registry::authorize(qualified_name, granted_capabilities)`
   is a distinct step, and it is the one that permits invocation. Registration
   only says an implementation exists. A registered-but-unauthorized contract is
   refused at scheduling, durably, rather than dispatched.
5. **Hand the registry to the runtime** as a shared pointer in
   `runtime_configuration::extensions_`. Leaving that field unset is byte-for-byte
   the stock daemon composition: no contract is adapted and the `lua-5.5-v3`
   evaluator is not registered at all.

If the activity has an external effect, the handler publishes durable evidence
through `extension::evidence_publisher` and **must commit an intent before the
effect starts**. That ordering is the only negative knowledge recovery has: a
missing intent is the sole proof that nothing ran. See
[ADR-0046](adr/0046-effect-evidence-admission-and-outcome-identity.md) and
[library-consumption.md § Extension contract](library-consumption.md#extension-contract)
before writing an effectful handler; the reference fixture's contract is `pure`
and exercises none of it. Such a handler also needs an `effect_` other than
`pure` — see the note under item 1.

## Step 3 — install a workflow bundle

A bundle is how a caller starts a workflow without a console session. Installing,
publishing, retiring, and uninstalling one are host-process capabilities reached
through `store::bundle_repository`; no RPC installs a bundle.

1. `centurion::daemon::migrate_database(database_path, migrations_path)` first.
2. `bundle_repository::install(...)` with an immutable identity — name, version,
   the declared input contract and its digest, and the authorized principals —
   plus the workflow definition. A definition that schedules a consumer contract
   by qualified name must declare `engine_version = "lua-5.5-v3"`: that is the
   contract-resolving Lua surface, and it is registered **only** when the runtime
   was given a registry.
3. `bundle_repository::publish(name, version, at)` selects the version new runs
   admit. At most one version of a name is published, structurally.

### …or let the stock daemon install it for you

A consumer that ships **no C++ at all** — no embedding host, only a client —
reaches the same place through the stock `centuriond` (ADR-0055). Point its
`bundles_dir` configuration key at a directory whose immediate subdirectories
each hold a `bundle.json` manifest beside the Lua the manifest names:

```json
{
  "schema_version": 1,
  "name": "acme.supervision",
  "version": 1,
  "entry": "workflow.lua",
  "lua_version": "5.5",
  "engine_version": "lua-5.5-v4",
  "input_contract": {"schema_version": 1, "required": {"subject": "string"}},
  "authorized_principals": ["acme-client"],
  "capabilities": ["process.provider.agent"]
}
```

`capabilities` is optional and absent means none. It lists what this bundle's
runs are **granted** (ADR-0068): a contract that requires a capability, such as
the `provider.agent.<vendor>` family requiring `process.provider.agent`, is
refused to a workflow whose installed definition does not grant it, as a
terminal authority violation before any activity exists. Host authorization
still applies too; a grant does not authorize a contract the host has not.
Each entry must be in the gap register's vocabulary (docs/gap-analysis.md,
GAP-005), listed once. Changing a bundle's grants is a new bundle version,
never an edit of an installed one.

A daemon that composes an extension registry also registers
`filesystem.workspace.read@1` (tech spec D11), which reads one file of a
registered workspace:

- **Input:** `{"workspace", "path", "offset"?, "length"?}`. The workspace is
  a registered id, resolved as the run's admitting principal, never a path.
- **How it reads:** beneath a retained descriptor on the workspace root,
  with the daemon's no-follow, handle-relative reader.
- **Refused:** absolute paths, `..`, and symlinks (`workspace_read.invalid_path`,
  `workspace_read.symlink_rejected`). Another principal's workspace reads as
  missing (`workspace_read.unknown_workspace`).
- **Ceiling:** the configured `workspace.tools` read ceiling applies, and a
  capped read says `truncated`.
- **Content:** returned as UTF-8, or losslessly as base64 when it isn't valid
  UTF-8, with `content_encoding` saying which, plus its SHA-256.

It is `idempotent` and requires `filesystem.workspace.read`, so a bundle
must list that capability to call it.

A client inspects what a run launched with
`RunService.ListRunExecutions` (decision 1157), from the public client
(`client::list_run_executions`) or from `centurion run executions <run-id>`.
It returns the run's supervised launches from the command-execution ledger,
oldest first, in pages. Each launch reports:
- kind and policy entry;
- vendor and model, for a provider;
- workspace, and process group from the identity checkpoint;
- start and end, and how it ended: class, exit status or signal, and whether
  termination was unconfirmed;
- byte counts, reported usage, and the transcript reference.

It is authorized exactly like `GetRun`: a run the caller may not observe
returns the same not-found as one that does not exist. No argv or executable
path is returned; the ledger holds only their digest.

A workflow can also register workspaces for its run's owner, with
`workspace.register@1` and `workspace.unregister@1` (task 6704). Both require
`filesystem.workspace.register` (decision 1156). That is a separate grant
from reading or writing files, because it creates or disables a workspace
root.

- **`workspace.register@1`** takes `{"root", "display_name"?, "read_only"?}`.
  It registers a host-native directory through the same path as the
  RegisterWorkspace RPC, idempotent by canonical root. It returns
  `{"workspace", "revision", "replayed"}`. The activity's id is the request
  id, so a retried attempt replays rather than registering twice.
- **`workspace.unregister@1`** takes `{"workspace"}` and disables it at its
  current revision. Another principal's workspace reads as missing.

The returned id is what `filesystem.workspace.read`, `command.exec@2` and the
provider family take.

The stock daemon also runs allowlisted commands. When its `command_policy`
configuration names a policy document (ADR-0065), it registers
`command.exec.read` and `command.exec.write` at two contract versions:

- **`@1`** takes `{"entry", "arguments", "workspace_root"}`, where
  `workspace_root` is a path. It takes no workspace lease.
- **`@2`** takes `{"entry", "arguments", "workspace"}`, where `workspace` is a
  registered workspace id (decision 1155). The id is resolved as the
  principal that admitted the run, so another principal's workspace is
  refused as `command_exec.unknown_workspace`, the same answer as a missing
  one. A run no principal admitted is refused as `command_exec.unowned_run`.
  The launch holds the workspace's execution lease: a held lease fails at
  once as `command_exec.workspace_busy`, and an entry with `workspace_cwd`
  starts in that workspace.

Both versions stay registered, so a workflow pinned to `@1` keeps resolving
the same contract.

What a provider activity promises, from admission to recovery, is stated in
one place: [ADR-0073](adr/0073-provider-process-contract.md). The paragraphs
below are the parts a consumer configures and calls.

The stock daemon provides host authorization for vendor agents through
its `providers` configuration key. At startup, for each configured vendor, the
daemon runs its CLI's `--version` and compares the result with the
configured `version_range`:

- **Unavailable** (missing, unreadable, or out of range): the daemon logs a
  warning and does not register the vendor. A workflow that names it is
  refused as an unknown contract, and startup continues.
- **Available**: the daemon projects the vendor's secret-free configuration
  as the `provider.agent.<vendor>` policy. It then registers
  `provider.agent.<vendor>@1` and authorizes it for `process.provider.agent`.

All of this is host-native. Under `deployment: containerised`, which the
installed image sets through `CENTURION_DEPLOYMENT`, the provider descriptors
are known but never authorized (tech spec D3):
- they are not advertised;
- nothing is probed;
- a workflow requesting one fails as an authority violation
  (`unauthorized_contract`), never as a missing executable.

Health's `Check` response lists each configured vendor's check
(decision 1158) in `providers`:
- `available`;
- the version it reported;
- the accepted range;
- for an unavailable vendor, a diagnostic naming the executable.

It never includes a credential. In the containerised topology no vendor is
listed.

A workflow calls it like any other contract:

```lua
local answer = workflow.activity("review", "provider.agent.claude@1",
  '{"vendor":"claude","brief":"…","workspace":"<workspace id>","tool_access":"read-only"}')
```

The workspace is resolved as the principal that admitted the run, so a
workflow reaches only its owner's registered, active workspaces. Another
principal's workspace is refused as `provider.unknown_workspace`, the same
answer as for an id that does not exist.

Each launch holds the workspace's execution lease. A held lease fails at
once as `provider.workspace_busy` and is never queued. Each launch leaves a
`provider_agent` row in the command execution ledger, naming the projected
policy digest.

A run's `token_limit` (runtime policy) is its token ceiling, and only a
vendor whose usage is trusted may spend it. `usage_trusted` in the provider
configuration sets trust, and it defaults to whether the version check
admitted the vendor. Under a ceiling, or when a request sets
`limits.token_limit`, an untrusted vendor is refused as
`provider.usage_untrusted`. A trusted vendor reserves its limit, or the
ceiling divided by the activity concurrency, before it starts, and is refused
as `provider.budget_exhausted` when that doesn't fit.

The reservation then settles in one of three ways:
- **Usage reported:** the run is charged the vendor's own total. A total
  above the reservation is charged in full and marked as an overrun.
- **No usage, process gone:** the run is charged the full reservation.
- **Never started:** the run is charged nothing.

See ADR-0070.

A vendor's credential reaches only its child, under the vendor's own
variable. Vendor output is not trusted to keep it private: every string the
vendor produces is scrubbed of the whole value before anything is returned or
persisted. That covers the answer, the session id, the captured output and
the diagnostics. The masked `first8***last4` form a vendor may echo for a
rejected key is scrubbed too, and so is the first-8 prefix on its own.

Each attempt's stdout transcript is staged owner-only under the daemon's
`provider-transcripts/` directory as `<attempt id>.jsonl`. It is scrubbed
while it streams (ADR-0071), so the file and its digest never hold the
credential. The digest covers the scrubbed bytes. The result's
`transcript_artifact` gives its key, size, digest, encoding and truncation.

The daemon installs and publishes each bundle after it migrates and before it
serves, so a caller that reaches a ready daemon reaches a populated catalog. The
manifest is closed — an unknown key is refused — and both digests are computed
by the daemon from the bytes it installs, so no manifest states one. Installation
is idempotent on the frozen tuple, so a restart over an unchanged directory
installs nothing; editing the Lua without bumping `version` is refused as the
redefinition it is, and any malformed bundle fails startup naming its directory
rather than leaving a partially-installed catalog.

This is the same `bundle_repository::install` path — it is not an RPC, and
nothing a caller sends can reach it. What it changes is *who* is the host: the
shipped daemon reading host-side configuration, rather than a program the
consumer wrote.

The bundle's declared input contract is what a caller's input is checked against.
Caller input may not carry a `centurion.`-prefixed or `console_session_id` key at
any depth, at any nesting level — that namespace is reserved so a workflow reading
under it knows no caller supplied it.

## Step 4 — configure and serve the runtime

`daemon::runtime_configuration` is the whole surface. The fields a consumer
normally sets:

| Field | Note |
|---|---|
| `database_path_` | SQLite database. |
| `migrations_path_` | Empty selects the build-time `CENTURION_MIGRATIONS_PATH` default. |
| `extensions_` | The host-owned `extension::registry`. |
| `mode_`, `max_activity_concurrency_`, `*_poll_interval_` | Supervisor policy. |
| `shutdown_token_` | The caller's cancellation token. This library installs **no** signal handler and owns **no** blocking loop; driving `running()` and deciding when to stop is the host's job. That includes **ignoring `SIGPIPE`** before serving: libuv leaves it to the application outside Apple's `SO_NOSIGPIPE`, so on Linux a client that closes before reading its response would otherwise kill the host. `centuriond` does this in `main`; the supervisor restores the default disposition in every child it spawns. |
| `transport_` | Loopback TCP policy: enable flag, port, bearer token. |
| `service_plane_` | The owner-only Unix listener: enable flag, socket path, principal, scopes. |
| `profile_configuration_`, `invocation_configuration_` | Closed profile settings and the explicit overrides that beat them; precedence and redacted provenance are resolved by `centurion::runtime_policy` (module `centurion.runtime.policy`). |

Two operational constraints bite in practice:

- **The owner-only Unix listener cannot be started alone.** All transport hangs
  off `transport_.enabled_`, and setting it hard-requires a positive
  `transport_.poll_interval_`, a resolved `transport_.port_`, and a non-empty
  bearer token — each of those is a startup error, not a default — and it starts
  the loopback TCP adapter. The Unix listener is then started only when
  `service_plane_.local_.enabled_` is also set and its socket path is non-empty.
  So a consumer that wants only the local socket must still supply a poll
  interval, a token, and a port. The fixture reserves an ephemeral port rather
  than working around the coupling.
- **The socket path must fit `sun_path`** (about 104 bytes) and must sit in an
  owner-only `0700` directory. A socket under a deep build tree fails this; use a
  short private root such as `/tmp/<something-short>/`.

Resolve migrations through `CENTURION_MIGRATIONS_PATH` or
`runtime_configuration::migrations_path_` — never by requiring the original
source checkout at runtime. The reversible migration directory is the one thing
Centurion installs:

```sh
cmake --install <your-build-dir> --prefix <prefix>
# -> <prefix>/share/centurion/migrations   (28 up/down pairs)
```

That works from the consumer's own build tree, because the install rule comes in
with `add_subdirectory()`. Centurion's own install rules add nothing else beyond
the two stock command applications, which the snippet in Step 1 disables — and
**given that snippet's vendor cache settings**, no library, header, or CMake
package is installed alongside the migrations either. That last part is a
property of the snippet, not of Centurion: the vendored foundation libraries
have install rules of their own, gated on cache variables Step 1 sets
(`SPDLOG_INSTALL OFF`, and `BUILD_SHARED_LIBS OFF`, which is what
`SIMDJSON_INSTALL` defaults to when simdjson is not the top-level project). Drop
those lines and the prefix gains simdjson's headers and package config.

## Step 5 — call it

A caller links `centurion::client` only, and constructs its endpoint directly:

```cpp
const centurion::client::endpoint target{.target_   = std::format("unix:{}", socket_path),
                                         .deadline_ = std::chrono::seconds{20}};
```

`resolve_endpoint` exists for callers that share Centurion's own `client.json`
layout; a library consumer must not need it.

Then: `probe_bundle_capability` (a bounded `ListWorkflowBundles`, because the
Unix listener routes no `Health.Check` at all), `start_bundle_run`, and
`get_run` or `watch_run`. **Probe rather than assume** — a method being declared
in the proto does not mean this deployment armed it.

`watch_run` keeps a client-local durable cursor and reconnects on a transient
transport failure, resuming strictly after the last accepted sequence; an empty
history is a normal stream, not an error. A consumer that has accepted sequence
*N* will never be handed *N* again and will never skip *N+1*, including across a
listener destroyed mid-stream and re-created on the same socket path — which is
the only reconnect shape
[ADR-0049](adr/0049-on-demand-shared-host-ownership.md) permits.

## Upgrade

- **A workflow changes** → install a new bundle version and `publish` it. The
  demote-and-promote is atomic; an invalid publication leaves the previous
  selection intact. **Rollback is publication of an older version**, not a
  reversal: nothing rewrites an installed row, a definition, an admission, a run,
  or its events ([ADR-0048](adr/0048-bundle-admission-lifecycle.md)).
- **A bundle is withdrawn** → `retire` is terminal and is never a deletion. New
  admissions naming that version are refused with the byte-identical `not_found`
  an unknown bundle gives, and every run it already admitted keeps its frozen
  source, contract, and owner and stays readable. `uninstall` retires every
  version of a name.
- **An extension contract changes** → bump `contract_version_` and register the
  new qualified name. The old contract identity is persisted per activity
  ([ADR-0044](adr/0044-persisted-activity-contract-references.md)), and a replayed
  command reuses the recorded row rather than re-resolving, so an extension
  uninstalled or redefined since scheduling never changes what an
  already-committed run meant. Keep the old handler registered as long as runs
  pinned to it may still be replayed.
- **Widening who may start a bundle** is not an upgrade in place: the authorized
  principal set is part of the frozen immutable tuple, so it requires a new
  bundle version.
- **Schema** → migrations are reversible pairs and run at startup via
  `migrate_database`. Re-run `cmake --install` after upgrading the checkout so
  the resource prefix matches the binary.

## Recovery: what a consumer may conclude

This is the part most likely to be got wrong, because some of the honest answers
are negative.

### Blocked compatibility

A contract a host cannot resolve is **never claimed, leased, dispatched, or
failed**. A missing implementation blocks only its own pinned activities;
unrelated runs proceed. `extension::missing_contracts` and `registry::diagnose`
classify a blocked contract as unregistered, incompatible, or unauthorized
*without dispatching it*, so the operator-facing answer to "why is this run
sitting there" is available from the registry rather than inferred from a
timeout. A run blocked this way is waiting, not failed; installing the missing
extension and restarting the host resumes it.

### Integration liveness holds

An integration that needs the host to stay alive takes a `host::liveness_hold`.
Retirement is a conjunction: runnable work, unresolved reconciliation, an armed
retry timer, and any liveness hold each defer it, and the configured idle grace
is checked **last**, so a zero grace still retires only after safe idle. An
explicit shutdown proceeds through every hold. Destruction of the hold alone
releases it. `admission_gate::open` refuses to leave `starting` until every
required hold is re-established, so a restarted host cannot admit work before it
is equipped to run it.

Client disconnection is **not** cancellation, and a passive watcher retains
nothing.

### Uncertain effects

After a host dies with an attempt claimed and no result accepted, a consumer sees
a run that is **neither completed nor failed nor cancelled**, with both terminal
payload fields empty and no terminal event invented. That silence is
*information*, and it is the correct answer.

A consumer **may** conclude:

- the run is not terminal, so no terminal outcome has been committed;
- a retry carrying the same request identity replays the same run rather than
  creating a second one — scoped to `(principal, request_id)` with a
  `request_sha256` over the payload
  ([`migrations/0004_rpc_requests.up.sql`](../migrations/0004_rpc_requests.up.sql)),
  so the same `request_id` retried under a *different* principal is a different
  identity and does start a second run;
- the same surface will report a terminal decision once one is genuinely
  committed;
- a missing durable *intent* for an operation proves that operation's effect
  never started.

A consumer **may not** conclude:

- that the work failed, or that it succeeded;
- that no external effect occurred — a crash in the window between creating a
  process and recording its identity is classified `ambiguous_start`, never as
  absence;
- that a process the host started is gone. Forced exit records no outcome for any
  run in that host, and recovery reconciles surviving descendants rather than
  assuming a killed host killed its subprocess tree;
- that a bare pid match means the recorded process is still yours
  (`classify_process_ownership` reports `reused`), or that an unattested claim
  means ownership (it reports `unknown`).

Repetition is decided by the frozen effect class, not by the consumer. Of the
five classes, `pure` and `idempotent` are retried automatically on the same
evidence; `reconcilable` is retried only after the consumer's type-specific
reconciler reports `effect_absent`; `at_most_once` and `unsafe` never retry
automatically and park for an operator. The full table is in
[gap-analysis GAP-001](gap-analysis.md#gap-001--activity-effects-and-reconciliation).
An activity whose handler admitted an effect and then failed is parked as
unresolved wherever repeating it would be unsafe.

### The failure classification a consumer cannot currently read

**The structured `code` on a terminal failure reaches no client surface today —
but the human-readable `message` usually does.** The store spells the code its
own way in the durable terminal payload (`"unknown_contract"`, `"internal"`,
`"failed_precondition"`), and `run_service` parses that payload under
`ignore_unknown_fields`. That drops only the unrecognized *enum*, resetting
`ErrorDetail.code` to `ERROR_CODE_UNSPECIFIED`; the sibling fields are ordinary
scalars (`message` is a string, `retryable` a bool) and parse normally. Both
surfaces go through that one parser — the `failed` watch event and `GetRun`'s
`ErrorDetail` alike — so what a consumer gets does not depend on which it reads.
It depends on whether the producer wrote a message:

- **`workflow.nondeterministic` loses nothing.** It bypasses the tolerant parser
  entirely: `run_service` synthesizes `ERROR_CODE_INTERNAL` with the message
  `"nondeterministic: workflow command history mismatch"`.
- **Lua-sourced workflow failures keep their message**, including the two this
  guide's readers hit most — `"No extension is registered for this contract"`
  and `"Extension is registered but not authorized to invoke"` — and the generic
  `"workflow evaluator failed"`.
- **A bare `failed: { error: {} }` is real but confined** to failures sourced
  from the activity worker and the extension adapter. Those write
  `{"code":...,"retryable":false}` with no `message` key at all, so there is
  nothing for the wire to carry.

The durable classification is recorded on both the event and the attempt row in
every case. This is why `tests/consumer/consumer_recovery_tests.cpp` asserts on
the durable payload rather than on the wire. Restoring the structured `code`
across the boundary is tracked as **task 6728**; until it closes, treat
`ErrorDetail.code` as unreliable, read `message` where the producer set one, and
read durable state in the host process when the machine-readable classification
is what a recovery procedure branches on.

### Results are values, not bytes

Every JSON result a consumer can read is re-serialized from a
`google.protobuf.Struct` on the way out, and a Protobuf map has no defined JSON
key order. Two reads of one unchanged durable value can differ in key order.
"Replays it exactly" holds for the **value**, not for the bytes: never hash,
diff, or byte-compare a result projection. Tracked as **task 6729**.

### Cancellation

`CancelRun`, `PauseRun` and `ResumeRun` now accept a request with **no**
console session, authorized by the run's admission row
([ADR-0057](adr/0057-bundle-admitted-run-control.md)): the principal that
started a bundle run may control it. Leave `console_session_id_` empty and pass
the run id. A caller that did not admit the run is refused with the same
non-leaking `not_found` an absent run gives, and a request that DOES name a
console session is authorized exactly as before — the two bases are chosen by
what the request declares and are never tried in turn.

`AnswerInteraction` still requires a selected console session, so a
bundle-admitted run cannot be answered through any transport.

Stopping a `watch_run` follow ends the observation, not the run: the run keeps
exactly the status and durable head it had.

## What remains the consumer's own work

Centurion deliberately does not supply these, and this task does not implement
them ([ADR-0042](adr/0042-consumer-boundary-for-library-consumption.md)):

- **Workflow conversion.** Turning whatever the consumer's existing process
  description is — a job graph, a state machine, a script — into a durable Lua
  workflow definition is consumer-specific design work. Centurion's contract is
  the *definition* it is handed plus the engine version that definition names; it
  offers no importer, no translator, and no schema for a foreign process format.
  The consumer owns that mapping, its versioning, and the decision about which of
  its steps are durable activities at all. The one rule Centurion imposes is
  determinism: a workflow body is replayed, so every effect must be an activity
  and every activity must be scheduled the same way on replay
  ([workflow-engine.md](workflow-engine.md)).
- **External coordination.** Which runs exist, what triggers them, how they map
  to the consumer's own domain objects, how two of the consumer's subsystems
  agree on who starts what, and any cross-system state — none of that is
  Centurion state. Centurion owns a run's durable execution and nothing about the
  business relationship the run stands for. A consumer that needs a foreign
  identifier to survive with the run passes it as *input*, under its own keys,
  and reads it back from the run — the reserved `centurion.` namespace exists so
  those two key spaces never collide.
- **Startup and coordination policy** — whether a host is on demand or
  long-lived, who owns the database path, how a fleet is addressed. `centurion::host`
  supplies the mechanism (exclusive startup, readiness, retirement, bounded
  shutdown); the policy is the consumer's.

## The verified journey

Executed from an empty directory against a fresh clone, with the resulting host
and client run to a consumer-produced result. Substitute a pinned release ref for
`<ref>`.

```sh
# 0. An empty working directory.
mkdir centurion-journey && cd centurion-journey

# 1. A fresh, complete, pinned checkout (vendor/ is committed; do not shallow it
#    past the vendor tree).
git clone --branch <ref> <centurion-repo> centurion

# 2. Start from the reference host and caller.
cp -R centurion/tests/source_consumer/extension_fixture my-integration

# 3. Configure the superproject against that checkout, on the pinned toolchain.
cmake -G Ninja -S my-integration -B build \
  -DCENTURION_SOURCE_DIR="$PWD/centurion" \
  -DCENTURION_MIGRATIONS_PATH="$PWD/centurion/migrations" \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang \
  -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++ \
  -DCMAKE_CXX_FLAGS="-stdlib=libc++ -nostdinc++ -isystem /opt/homebrew/opt/llvm/include/c++/v1" \
  -DCMAKE_EXE_LINKER_FLAGS="-stdlib=libc++ -L/opt/homebrew/opt/llvm/lib/c++ -Wl,-rpath,/opt/homebrew/opt/llvm/lib/c++" \
  -DCMAKE_CXX_STDLIB_MODULES_JSON=/opt/homebrew/opt/llvm/lib/c++/libc++.modules.json

# 4. Build the host and the caller. Neither stock command binary is produced.
cmake --build build --target centurion-consumer-host --target centurion-consumer-client

# 5. Install the runtime resources the host needs at run time: migrations, and
#    nothing else.
cmake --install build --prefix "$PWD/prefix"

# 6. A short, owner-only run root, because the socket path must fit sun_path.
run_root=/tmp/cx-journey && mkdir -p "$run_root" && chmod 700 "$run_root"

# 7. Run: the host serves the runtime and spawns the caller as a separate process.
./build/centurion-consumer-host \
  "$PWD/prefix/share/centurion/migrations" \
  "$run_root/consumer.db" \
  "$run_root/centuriond-v1.sock" \
  "$PWD/build/centurion-consumer-client"
```

The host prints `consumer host: consumer-implemented contract executed 1 time(s)`
and exits 0; the caller prints the run id and the result its own handler
produced. A completion without that line would be a fixture that proved nothing,
which is why the CI driver asserts the line rather than the exit code alone.

## Known limitations

Each is open, each is honest, and none of them is worked around by this guide.

| Gap | Consequence for a consumer | Task |
|---|---|---|
| Bundle installation needs a fourth target | The consumer-facing set includes `centurion::store`, an execution component | 6723 |
| Terminal failure reason reaches no client surface | A consumer cannot learn why a run failed | 6728 |
| Result JSON is not byte-stable across reads | Never hash, diff, or byte-compare a result | 6729 |
| Extension/activity dispatchers busy-wait on a parked handler | A parked handler pegs a core | 6730 |
| No cancellation path for a console-less run | A bundle run cannot be cancelled through any transport | — |
| Unix listener cannot be started without the TCP adapter | A local-socket-only consumer still reserves a port | — |
| No installable CMake package or prebuilt ABI | Source consumption only | — |

## Cross-references

- [Library consumption boundaries and status](library-consumption.md)
- [ADR-0042 — consumer boundary](adr/0042-consumer-boundary-for-library-consumption.md)
- [ADR-0047 — host-installed bundle admission](adr/0047-host-installed-bundle-admission.md)
- [ADR-0048 — bundle admission lifecycle](adr/0048-bundle-admission-lifecycle.md)
- [ADR-0052 — host-composed extension runtime](adr/0052-host-composed-extension-runtime.md)
- [ADR index](adr/README.md)
- [Migration authoring](../migrations/README.md)
