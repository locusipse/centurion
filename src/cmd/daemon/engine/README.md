# `engine/` — the daemon composition root

Orientation map. The engine's *architecture* (runs, replay, supervisors,
recovery, run control) is specified in
[docs/workflow-engine.md](../../../../docs/workflow-engine.md) and
[docs/tech-spec.md](../../../../docs/tech-spec.md) — read those for the "why."
This file is the "what's in this directory and where to start."

## What this is

Every file here is part of one C++ module, `centurion.daemon`
(`centurion::daemon_app`). It is the **composition root**: it owns
initialization and shutdown order, constructs every subsystem (store,
repositories, executors, workers, supervisors, transport), and exposes only a
small lifecycle API to `main.cpp`. `../main.cpp` is the only daemon TU that is
*not* part of this module.

Production consumers see `engine.cppm`'s `runtime_configuration` struct, the
`run_mode` enum, and the `runtime` lifecycle facade (`initialize()` /
`running()` / `shutdown()`). The separately exported `engine_test_config` is a
test-only injection seam; it is deliberately not part of production invocation
configuration or command policy. Everything else — including the daemon-private
`engine` class `runtime` wraps — is daemon-private by the language, see the
partition note below. `runtime` owns no blocking loop and installs no signal handler; the
caller (`main.cpp`, or an embedded/test harness) drives `running()` and the
`std::stop_token` itself (tech-spec 524 §1 "Edge-owned lifecycle").

## Files

| File | Role |
|------|------|
| `engine.cppm` | Public lifecycle API (`runtime`, `runtime_configuration`, `run_mode`) plus the exported test-only `engine_test_config` injection seam. |
| `engine-core.cppm` | `:core` partition — `engine`, `engine::state`, `engine_configuration`. |
| `engine-error.cppm` | `:error` partition — the classified engine error. |
| `engine-support.cppm` | `:support` partition — shared helpers (e.g. `utc_now`). |
| `engine-supervision.cppm` | `:supervision` partition — `recover_workflows`, `reconcile_run_controls`, supervisor drivers. |
| `engine-endpoint.{cppm,cpp}` | `:endpoint` partition — embedded start + endpoint plumbing. |
| `engine.cpp` | The single implementation unit. `engine::initialize()` / `shutdown()` and the `runtime` facade that wraps them live here — the whole wiring. |

Partitions are importable **only from inside `centurion.daemon`**, so `:core`
and `:error` are unreachable to consumers by the language rules, not by
build-system convention (see `CMakeLists.txt`).

## The load-bearing part

`engine::initialize()` in `engine.cpp` is where ordering *is* the architecture:
store → migrations → registry seeds → repositories → recovery → evaluators →
activities → executors → supervisors → transport. Failure at any step unwinds
via `shutdown()`. `engine::state` is the flat bag of owned subsystems; its
declaration order is the reverse of the shutdown teardown order.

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
