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
| `main.cpp` | `centuriond` exe | Process entry: healthcheck, lifecycle loop, signals. |
| `config.cppm` | (module, owned by the exe) | Command-line schema + effective invocation resolution. Composition-root policy; nothing else links it. |
| `config/` | `centurion::daemon_workspace_tool_config` (`centurion.daemon.workspace_tool_config`) | The workspace-tool configuration entries, their GAP-011 reload classification (declared as data only — the daemon has no reload path, so nothing enforces it at runtime), the typed projection, and the redacted diagnostic. A library rather than part of `config.cppm` so a test target can link it. |
| [`../../lib/runtime/`](../../lib/runtime/) | `centurion::runtime` (`centurion.daemon`) | The reusable composition root and lifecycle API. Production injects `runtime_configuration`; tests alone inject exported `engine_test_config`. See its [README](../../lib/runtime/README.md). |
| [`../../lib/daemon_model/`](../../lib/daemon_model/) | `centurion::daemon_model` (`centurion.daemon.model`) | Model qualification, refresh, adapter profiles, catalog. Clean C++ modules. |
| [`../../lib/daemon_service/`](../../lib/daemon_service/) | `centurion::daemon_service` (`centurion::service`) | Protobuf-facing application services + the transport adapter. The modules-first exception. See its [README](../../lib/daemon_service/README.md). |

## How the layers stack

Dependencies run in one direction — `service/` is the foundation, `model/` sits
on it, the reusable runtime composes both, and the entry point sees only that runtime:

```
main.cpp ──▶ runtime (centurion::runtime) ──▶ model (daemon_model) ──▶ service (daemon_service)
                     └───────────────────────────────────────▶ service
```

`main.cpp` links **only** `centurion::runtime`, so it sees just the runtime's
lifecycle API — never a store, service, or transport type. Its production
boundary is `runtime_configuration`; `engine_test_config` is an exported,
test-only injection seam and is not command policy. The terminal CLI
(`src/cmd/cli/`) does not link any of these; it reaches the daemon only through
the `centurion.v1` Protobuf contract (ADR-0010).

## Reading order

1. This file — the layout.
2. [Runtime README](../../lib/runtime/README.md) — the composition root and lifecycle.
3. [Service README](../../lib/daemon_service/README.md) — how requests enter and services run.
4. [docs/workflow-engine.md](../../../docs/workflow-engine.md) and
   [docs/tech-spec.md](../../../docs/tech-spec.md) — the durable architecture.
