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
