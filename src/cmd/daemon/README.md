# `centuriond` — daemon internals

Orientation map for the daemon binary. This is the "where things live and how
they stack" guide; the deep architecture lives in
[docs/tech-spec.md](../../../docs/tech-spec.md) and
[docs/workflow-engine.md](../../../docs/workflow-engine.md), and mechanics live
in the code. Start here when you're new to `src/cmd/daemon/`.

## What this is

`centuriond` is the durable workflow/agent runtime process. `main.cpp` is the
only translation unit outside a module — it does process-level concerns
(argument parsing via `config.cppm`, the healthcheck probe, the run loop,
signals, exit codes) and nothing else. All runtime logic is in the three
libraries below.

## Layout

| Path | Library / unit | Owns |
|------|----------------|------|
| `main.cpp` | `centuriond` exe | Process entry: healthcheck, lifecycle loop, signals, exit policy. |
| `lifecycle.cppm`, `lifecycle.cpp` | `centurion::daemon_lifecycle` (`centurion.daemon.lifecycle`) | The composed host lifecycle (ADR-0053): the admission gate, the liveness registry, the force-deadline watchdog, the idle-retirement decision, and the bounded shutdown. **This target carries the only production link edge to `centurion::host`.** A library rather than code in `main.cpp` so tests can link it. |
| `config.cppm` | (module, owned by the exe) | Command-line schema + effective invocation resolution, including the closed runtime-policy tiers (`idle_grace`) and the `bundles_dir` key it resolves and validates before the runtime is constructed. Composition-root policy; nothing else links it. |
| `bundles.cppm`, `bundles.cpp` | `centurion::daemon_bundles` (`centurion.daemon.bundles`) | The configured bundle directory (ADR-0055): the closed `bundle.json` manifest schema, both host-computed digests, and the startup install/publish pass `main.cpp` runs after `initialize()` and before anything serves. A library rather than code in `main.cpp` so manifest validation is unit-testable without running a daemon. |
| `config/` | `centurion::daemon_workspace_tool_config` (`centurion.daemon.workspace_tool_config`) | The workspace-tool configuration entries, their GAP-011 reload classification (declared as data only — the daemon has no reload path, so nothing enforces it at runtime), the typed projection, and the redacted diagnostic. A library rather than part of `config.cppm` so a test target can link it. |
| [`../../lib/runtime/`](../../lib/runtime/) | `centurion::runtime` (`centurion.daemon`) | The reusable composition root and lifecycle API. Production injects `runtime_configuration`; tests alone inject exported `engine_test_config`. See its [README](../../lib/runtime/README.md). |
| [`../../lib/daemon_model/`](../../lib/daemon_model/) | `centurion::daemon_model` (`centurion.daemon.model`) | Model qualification, refresh, adapter profiles, catalog. Clean C++ modules. |
| [`../../lib/daemon_service/`](../../lib/daemon_service/) | `centurion::daemon_service` (`centurion::service`) | Protobuf-facing application services + the transport adapter. The modules-first exception. See its [README](../../lib/daemon_service/README.md). |

## How the layers stack

Dependencies run in one direction — `service/` is the foundation, `model/` sits
on it, the reusable runtime composes both, and the entry point sees only that runtime:

```
main.cpp ──▶ runtime (centurion::runtime) ──▶ model (daemon_model) ──▶ service (daemon_service)
        │            └───────────────────────────────────────▶ service
        └──▶ daemon_lifecycle (centurion::daemon_lifecycle) ──▶ host (centurion::host)
```

`main.cpp` sees the runtime's lifecycle API and nothing below it — never a
store, service, or transport type. Its production boundary into the runtime is
`runtime_configuration`; `engine_test_config` is an exported, test-only
injection seam and is not command policy. The terminal CLI (`src/cmd/cli/`) does
not link any of these; it reaches the daemon only through the `centurion.v1`
Protobuf contract (ADR-0010).

**ADR-0053 widened that boundary deliberately, and this is the record of it.**
Until M6, `main.cpp` linked `centurion::runtime` alone. It now also links
`centurion::daemon_lifecycle`, which links `centurion::host`. The reason is that
ADR-0051 assigns the force deadline — an immediate `_exit` — and ADR-0049
assigns the per-identity `flock` and the published pid record to the *process
host*, not to a library its consumer embedded.
[`docs/library-consumption.md`](../../../docs/library-consumption.md) states the
same boundary from the consumer's side: "Embedded consumers must supply
equivalent process supervision if they require a hard bound." So
`centurion::runtime` composes none of it and acquires no link edge to
`centurion::host` — enforced, not observed, by
`centurion_assert_link_closure_excludes` in `tests/runtime/CMakeLists.txt`, with
`tests/architecture`'s `liveness-to-host`, `client-to-host` and `cli-to-host`
cases as its positive controls.

What crosses back into the runtime is composed of `std` types only: a share of
the liveness surface (`runtime_configuration::liveness_holds_`) and two erased
probes (`admission_probe_`, `quiescence_probe_`). **An unset probe permits
everything**, which is the contract every embedded, test and CLI composition
relies on: a composition owning no host lifecycle has no transition to be gated
for. The two probes are one choice rather than two — set both or neither, a
half-wired pair being a startup failure (decision 1096). The contract, and where
it is enforced, is stated once on `runtime_configuration::admission_probe_` in
[`engine.cppm`](../../lib/runtime/engine.cppm).

## Reading order

1. This file — the layout.
2. [Runtime README](../../lib/runtime/README.md) — the composition root and lifecycle.
3. [Service README](../../lib/daemon_service/README.md) — how requests enter and services run.
4. [docs/workflow-engine.md](../../../docs/workflow-engine.md) and
   [docs/tech-spec.md](../../../docs/tech-spec.md) — the durable architecture.
