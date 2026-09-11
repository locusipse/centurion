# `engine/` — the daemon composition root

Orientation map. The engine's *architecture* (runs, replay, supervisors,
recovery, run control) is specified in
[docs/workflow-engine.md](../../../../docs/workflow-engine.md) and
[docs/tech-spec.md](../../../../docs/tech-spec.md) — read those for the "why."
This file is the "what's in this directory and where to start."

## What this is

Every file here is part of one C++ module, `centurion.daemon`
(`centurion::runtime`). It is the reusable **composition root**: it owns
initialization and shutdown order, constructs every subsystem (store,
repositories, executors, workers, supervisors, transport), and exposes only a
small lifecycle API to `main.cpp`. `../main.cpp` is the only daemon TU that is
*not* part of this module.

Production consumers see `engine.cppm`'s `transport_config` struct (resolved
loopback TCP listener policy), `runtime_configuration`, the `run_mode` enum,
and the `runtime` lifecycle facade (`initialize()` /
`running()` / `shutdown()` / `liveness()`), plus the edge-only
`migrate_database()` operation and the `:liveness` partition's hold surface.
The separately exported `engine_test_config` is a test-only injection seam; it
is deliberately not part of production invocation configuration or command
policy. Everything else — including the daemon-private `engine` class `runtime`
wraps — is daemon-private by the language, see the partition note below.
`runtime` owns no blocking loop and installs no signal handler; the caller
(`main.cpp`, or an embedded/test harness) drives `running()` and the
`std::stop_token` itself (tech-spec 524 §1 "Edge-owned lifecycle").

Source consumers configure Centurion with `CENTURION_BUILD_DAEMON=OFF` and
`CENTURION_BUILD_CLI=OFF`, then link `centurion::runtime`. Supply packaged SQL
resources with `runtime_configuration::migrations_path_`; the configured
`CENTURION_MIGRATIONS_PATH` is only the fallback for a host that deliberately
chooses one.

`centurion.runtime.policy` is a separate, narrower public module in this
directory. A consumer uses it before composing an engine to resolve closed
profile/invocation settings, inspect redacted provenance and a stable
fingerprint, then share frozen resource capacity among a run's activity
descendants. It does not start a runtime or own a store.

`runtime_configuration` accepts the same selected profile and explicit
invocation entries. `runtime::initialize()` resolves them before opening
admission, then forwards the same canonical, non-secret policy and resource
ceiling to the embedded, in-process, Unix, TLS, and loopback RunService
adapters as well as the console path. Every root-run insertion validates that
its policy fingerprint binds the complete policy and budget documents before
storing the resource ceiling.

## Files

| File | Role |
|------|------|
| `engine.cppm` | Public lifecycle API (`runtime`, `runtime_configuration`, `transport_config` for loopback TCP listener policy, `run_mode`) plus the exported test-only `engine_test_config` injection seam. |
| `engine-core.cppm` | `:core` partition — `engine`, `engine::state`, `engine_configuration`. |
| `engine-error.cppm` | `:error` partition — the classified engine error. |
| `engine-support.cppm` | `:support` partition — shared helpers (e.g. `utc_now`). |
| `engine-supervision.cppm` | `:supervision` partition — `recover_workflows`, `reconcile_run_controls`, supervisor drivers. |
| `engine-liveness.cppm` | `:liveness` partition — the integration liveness-hold surface. The one partition re-exported to consumers, and deliberately host-free: every hold is erased behind `std::shared_ptr<void>`, so `centurion::runtime` needs no link edge to `centurion::host` and ADR-0053's choice of composition site stays open. |
| `engine.cpp` | The single implementation unit. `engine::initialize()` / `shutdown()` and the `runtime` facade that wraps them live here — the whole wiring. |
| `policy.cppm`, `policy.cpp` | Public closed configuration resolution and in-memory shared run-budget reservations, independent of daemon composition. |

Partitions are importable **only from inside `centurion.daemon`**, so `:core`
and `:error` are unreachable to consumers by the language rules, not by
build-system convention (see `CMakeLists.txt`). `:liveness` is the deliberate
exception: `engine.cppm` re-exports it, because the liveness surface is
consumer-facing API. It stays in a partition rather than in `engine.cppm` so the
host-free rule is legible in one file -- it imports `std` and nothing else, and
`centurion_assert_link_closure_excludes` fails the build if that ever stops
being true of the integration-facing target.

## The load-bearing part

`engine::initialize()` in `engine.cpp` is where ordering *is* the architecture:
injected store connection → registry seeds → repositories → recovery →
evaluators → activities → executors → supervisors → transport. The outer
invocation edge opens and migrates the database, then closes that migration
connection before injecting a connection factory. The engine owns only the
connection minted for its own work. Repository wiring uses that minted writer
connection. Read-side service operations receive that same factory and mint
their own scoped connections, so they remain separate from the serialized
writer as required by ADR-0002. Failure at any step unwinds
via `shutdown()`. `engine::state` is the flat bag of owned subsystems; its
declaration order is the reverse of the shutdown teardown order.

`migrate_database()` is the complete migrate-only edge path: it opens,
migrates, and returns without constructing `runtime` or the private engine.

The runtime work does not happen on the caller's thread — the two supervisors
(`workflow`, `activity`) and the console projector run as coroutines on the
engine's executor; `running()` only reports whether they're still alive. See
[docs/workflow-engine.md](../../../../docs/workflow-engine.md) for the loop.

## Reading order

1. `engine.cppm` — the API surface `main.cpp` consumes.
2. `engine-core.cppm` — the `engine::state` composition bag.
3. `engine.cpp` `initialize()` — the wiring, top to bottom.
4. [docs/workflow-engine.md](../../../../docs/workflow-engine.md) — the durable
   contract the wiring serves.
