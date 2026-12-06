# 0041 — Embeddable runtime and registered extensions

- Status: superseded by 0042
- Date: 2026-09-06

## Context

Centurion must expose its Lua workflow execution and durable activity runtime
to independent consumers. Integrations need to implement additional activities
without reimplementing Centurion's scheduling, persistence, recovery, or
shutdown.

The existing `centurion.daemon` lifecycle facade and `centurion.activity`
registry provide a starting point. The registry accepts coroutine callbacks,
but the runtime does not expose an integration registration boundary. Its
implementation and service composition remain command-owned under ADR-0010.

## Decision

Provide a supported runtime library, extension module, and protocol client
library. A thin host executable composes the runtime with statically linked
extensions; the stock `centuriond` uses the same runtime. Reusable composition
moves under `src/lib/`; process arguments, signals, and exit policy remain in
the host. This revises ADR-0010's command ownership for reusable runtime/client
components while retaining its prohibition on client-side execution.

An extension implements an exported abstract activity interface and registers
a per-attempt factory before recovery can dispatch effects. A host imports both
the interface and implementation. The runtime imports only its own interface.
The existing callback registry may remain the internal adapter; this decision
does not require replacing worker machinery with inheritance.

Registration freezes a namespaced contract identity, version, input/result
schema identity, effect class, required capabilities, concurrency policy, and
recovery behavior. Duplicate or incompatible registration fails before work
admission. Persisted work resolves its recorded contract exactly; installing a
new implementation never silently changes an old run's meaning. Missing
implementations prevent affected dispatch and produce inspectable diagnostics.

Centurion owns activity leases, heartbeat, budgets, cancellation generations,
validation, and durable terminal transitions. An extension receives bounded
execution/recovery context and returns evidence and outcomes. It receives no
raw scheduler database handle. Each factory result has serialized invocation
on the runtime executor. Handler lifetime extends through cancellation,
reconciliation, and draining of all owned asynchronous work. Exceptions become
classified outcomes at the extension boundary.

Native extensions are trusted host code, not an isolation boundary. Declared
capabilities constrain admission but cannot sandbox arbitrary in-process C++.
Agent subprocess containment is a separate execution contract. Extension
registration alone does not grant a workflow or caller permission to invoke it.

The client communicates across the service protocol; C++ instances never cross
process boundaries. Planar starts or connects to one host per execution profile
and state directory. The host survives client disconnection. Centurion owns
readiness and idle/drain decisions; the launcher coordinates exclusive startup.
Acknowledged submissions are durable and retries preserve request identity.

First delivery consumes a pinned source release with compatible toolchain and
module settings. It does not promise a stable binary plugin ABI, dynamic loading,
or compatibility between independently compiled module interfaces.

## Alternatives considered

- Subclass the daemon: exposes composition internals and duplicates lifecycle
  policy; use activity interfaces and host composition instead.
- Spawn one embedded engine per CLI call: does not provide shared admission or
  independence from the caller's lifetime.
- Dynamic libraries: defer loader, ABI, and unload contracts until required.
- External worker protocol: viable later, but adds another distributed effect
  boundary before the linked-extension contract has been proven.

## Consequences

Centurion becomes the sole Lua engine for an integration. Consumers retain
their planning and coordination state; Centurion keeps its execution database.
No cross-database transaction is assumed. Consumer workflow conversion,
planning-state wiring, and provider policy remain outside this decision and
this delivery.

This decision requires public API, build, registration, compatibility, and
admission work. On-demand startup and effectful headless-agent execution remain
explicit milestones, not consequences of linking a library. No existing plan or
accepted authority contract is cancelled by this decision.

See the [library-consumption status and delivery plan](../legacy/library-consumption.md).
