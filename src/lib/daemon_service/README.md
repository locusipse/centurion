# `service/` — application services + transport

Orientation map. This directory is the daemon's **Protobuf-facing layer**: the
`centurion.v1` application services and the transport adapter that fronts them.
Mechanics live in the code (the request flow, the `dispatch` ladder); this file
is the map, the boundary, and the invariant. The cross-cutting transport
architecture (wire protocol, framing, auth, threading, streaming) is specified
in [docs/transport.md](../../../../docs/transport.md); further runtime rationale
is in [docs/tech-spec.md](../../../../docs/tech-spec.md) (§Runtime topology,
§Engine facade) and the ADRs linked below.

## The one invariant

> **No generated Protobuf header is included outside this directory.**

This is the project's single documented exception to the modules-first rule
(see [docs/coding_style_guide.md](../../../../docs/coding_style_guide.md)). Generated Protobuf
headers do not compile inside a C++ module unit on the pinned toolchain —
protobuf declares `VarintParseSlowArm` with internal linkage, and Clang prunes
internal-linkage declarations from a module's global fragment, leaving
`VarintParse` with no viable overload. Only a plain translation unit compiles.
The full explanation is in `CMakeLists.txt`. The constraint is a property of
Protobuf, not the transport, so it **outlives the planned move to gRPC**
(ADR-0027). Consequently the Protobuf-facing code here is header + `.cpp` pairs,
consumed by the `centurion.daemon` module through Protobuf-free headers.

## Two layers live here

- **Application services** (Protobuf-native — they take `centurion::v1::*`
  messages directly): `run_service`, `console_service` / `console_engine` /
  `console_command`, `workspace_service`, `interaction_service`, the
  `*_console_bridge`s, `chat_prerequisites`, and the embedded `ingress`.
- **Capability advertisement** — `artifact_readiness`, `bundle_readiness`, and `workspace_readiness`:
  fail-closed probes that decide which keys `console_service::health()` publishes
  and which the pre-dispatch gate admits. Each is chained behind the console's own
  keys at composition time, so a key nobody in the chain owns fails closed. See
  [Capability advertisement](#capability-advertisement) below.
- **Transport** — `tcp_listener`: the loopback TCP framing that fronts those
  services (ADR-0003, "the narrowest framing first"; ADR-0004 for the
  container-only bind opt-in). gRPC will be a sibling adapter here.

Two files are **clean C++ modules** because they touch no Protobuf:
`workspace_read.cppm` (the blocking filesystem read runtime) and
`replay_follow.cppm`. They live here because they belong to this library, not
because of the exception.

## Transport shape (the durable facts)

- **Threading (ADR-0002):** all libuv socket handles are confined to the daemon
  I/O loop; each authenticated call is posted off-loop to the **writer executor**
  (mutations — serialized) or the **blocking pool** (reads — concurrent), then
  the completion is posted back to the loop to write. Each dispatch mints its
  **own** SQLite connection (WAL) from the edge-injected database factory; the
  transport never reopens the advertised database path or shares the engine's
  writer handle.
- **Wire frame:** `[1-byte method tag][4-byte length][payload]`, where
  `payload = [64-hex bearer token][serialized centurion.v1 request]`. Response
  frame kinds are `message` / `end` / `error`.
- **Streaming** (`Watch*`) uses a bounded sink: live frames are handed back under
  a `max_stream_output_frames_` backpressure gate; a client disconnect trips the
  connection stop-token and cancels the follow.

For the line-by-line request lifecycle, read `tcp_listener.cpp` — it is not
duplicated here on purpose.

## Capability advertisement

`CheckResponse.capabilities` is the daemon's honest description of what it can
serve, and the pre-dispatch gate (`authorize_rpc_capability`) admits an operation
only when the key its `rpc_semantics` entry declares resolves. Both read the same
function — `console_service::advertised_capability` — so health can never promise
something dispatch would refuse.

Resolution order is: the console's own keys, then the injected probe chain, then
`nullopt`. **`nullopt` is the answer for any key nobody owns**, which is what
makes an unknown or unmet capability a rejection rather than a default-allow.

`centurion.workflow.bundles` (ADR-0047) is the newest such key and is the clean
illustration of the rule. Its probe reads the live `workflow_bundles` schema on
the connection the dispatch already opened — and, since ADR-0048, the
`workflow_bundle_lifecycle` schema beside it, because a start consults the
lifecycle and a database migrated to 0027 but not 0028 would otherwise advertise
the surface and then fail every call with an opaque store error. Only the
owner-only Unix listener composes the probe. Every other transport therefore
resolves the key to `nullopt` and refuses `StartBundleRun` and
`ListWorkflowBundles` — which is the correct, visible
answer for a transport that never wired the surface, and is what lets a client
distinguish "this deployment does not serve it" from "the proto declares it".

Three axes decide a workspace key (`workspace_readiness.hpp`). They are
conjuncts, and the authorization axis is folded into the single helper every
branch of `advertise_workspace_capability` returns through, so no new key can be
added that skips it, and so an added axis can only ever *shrink* the advertised
set:

- **configured** — `workspace.tools.enabled`, frozen at startup. It gates only
  the model-facing tool keys (`workspace.read_file.v1`,
  `filesystem.workspace.read`); the operator-facing `centurion.workspace.registry`
  and `centurion.workspace.selection` have no configuration gate, because the tool
  opt-in governs what a *model* may call, not whether an operator may register a
  workspace.
- **operational** — live evidence that the layer's runtime slice is executable:
  `LIMIT 0` schema probes for the registry and selection layers, and a
  primary-key read of the compiled tool definition compared against its frozen
  digest for the tool layer. Evaluated on the connection the dispatch already
  opened, lazily and at most once per probe, so a call that names no workspace key
  pays nothing.
- **authorized** — the requesting principal and the ingress transport, threaded
  in per dispatch by the composition root (`tcp_listener::dispatch` derives the
  principal *before* building the probe, precisely so the probe can consume it).
  Like the configuration axis it gates only the model-facing tool keys: it admits
  them for a non-empty authenticated principal on a same-host owner transport
  (`in_process`, `loopback`, `unix_socket`) and withholds them from the remote
  `mutual_tls` surface, mirroring the service-plane rule that a certificate
  principal can never hold the owner-only `centurion.local.v1` scope. The
  operator-facing registry and selection keys are outside it — their per-request
  authorization is the console-lineage check inside `workspace_service`, and
  withholding them would deny an operator RPCs every deployment has always had.

  **Honest limit:** the loopback listener derives one principal from one shared
  bearer token, so this axis evaluates identically for every authenticated caller
  of that listener. It is enforced and it narrows an unthreaded or remote caller,
  but it cannot yet be observed to differentiate two authenticated operators.
  That is GAP-007 work. `evaluate_workspace_runtime_readiness` is deliberately
  principal-independent so the operational axis stays separable from this one.

Presence in the health map differs by key on purpose. The registry and selection
keys have been in the published contract since the registry landed and clients
index them, so they are always present and carry readiness in their value. The
two tool keys are new, and a new key is **absent** until its complete runtime
slice lands — never a zero a client could mistake for something negotiable.

## Reading order

1. This file + `CMakeLists.txt` — the boundary and why it exists.
2. `run_service.hpp` — a representative application service surface (note it
   speaks `centurion::v1::*` types directly).
3. `tcp_listener.cpp` — framing, auth, executor routing, `dispatch`, streaming.

## References

- ADR-0002 — runtime topology (executors, writer queue).
- ADR-0003 — loopback TCP transport slice.
- ADR-0004 — container-only bind opt-in.
- ADR-0027 — why the Protobuf/plain-TU constraint outlives the gRPC move.
- ADR-0047 — host-installed bundle admission and the `centurion.workflow.bundles` key.
- ADR-0048 — the bundle admission lifecycle the same capability probe now covers.
- ADR-0050 — the drain-aware `service::admission_probe` the start paths hold across their durable write.
- ADR-0051 — the `service::quiescence_probe` a listener holds for the whole of a mutating call, so a host's bounded drain waits for a durable write against existing state that took no admission lease. All four composed transports carry it and each refuses a composition carrying one probe without the other (decision 1096); which arms of which transport take a lease, and why two shapes coexist, is recorded once on `service::quiescence_probe` in [`admission.hpp`](admission.hpp).
