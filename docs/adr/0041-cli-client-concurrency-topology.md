# 0041 — CLI client concurrency topology

- Status: accepted
- Date: 2026-08-07

## Context

The CLI's client-side concurrency is hand-rolled, duplicated across its two
front ends, and is the only part of Centurion outside the project's established
executor topology.

- **Thread-safety is an undocumented caller obligation.** `console_controller`
  contains no synchronization; every method mutates `_state` unguarded. The TUI
  supplies the missing lock externally (`tui_runtime.cpp` `selection_mutex`),
  so the rule is discoverable only by reading the TUI. The REPL's follow
  workers rely on a separate mechanism — `repl_terminal_renderer`'s own mutex —
  to avoid corrupting the prompt.
- **Three concurrency implementations exist for one problem.**
  `linked_run_observers` runs up to sixteen `std::jthread` workers behind three
  mutexes (`_mutex`, `_selection_mutex`, `_delivery_mutex`), each re-discovering
  its own endpoint from the configuration directory. `tui_runtime` runs a
  mutex-guarded `controller_event_queue` plus two follower threads. The REPL
  runs its own follow workers.
- **The CLI links the project's async library but never uses it.**
  `src/cmd/cli/CMakeLists.txt` links `centurion::async`, yet no CLI source
  imports it; only `tests/cli/cli_tests.cpp` does. Retroactive-backlog item 5
  in the ADR index records standard C++23 coroutines with project-owned
  structured concurrency (`centurion.async`) and a serialized `thread_executor`
  as the decided topology. The daemon follows it throughout — engine, service,
  and all three gRPC runtimes. The CLI opted out.
- **Timing behavior is untestable.** The controller's only injection point is
  `next_request_id`. `console_reconnect_delay`'s capped exponential backoff can
  only be exercised by sleeping for real, and the CLI's tests drive a PTY
  against a live daemon.

**Scope.** This ADR decides the concurrency topology *inside* `src/cmd/cli`
only. It does not extract a client library, does not define a cross-language
boundary, and does not alter
[ADR-0010](0010-command-owned-application-layers.md)'s command-owned layering —
the controller stays a CLI-private application module. Front-end state shape,
any future extraction, and remote console transport are deliberately out of
scope and decided elsewhere.

## Decision

**1. The console controller owns no threads; an executor is injected.**
`console_controller` is constructed with a `centurion::async::executor&` and
creates no threads of its own.

**2. Single-executor affinity replaces locking.** All controller state
mutation and all observer callbacks occur on the injected executor. The
controller acquires no internal locks; the affinity *is* the contract and is
documented on the type. Front ends may therefore read controller state
synchronously, without copying, from the same executor.

**3. Operations become coroutines.** Controller operations return
`centurion::async::task<std::expected<T, ingress_error>>`. Streaming follows
keep their existing sink shape, with sinks posted to the injected executor
rather than invoked on a transport thread.

**4. Child work is structured.** Per-run observers become `task<void>`
children of a `task_scope`, inheriting its stop token; the scope cancels and
joins them on destruction. `linked_run_observers`' bespoke worker pool, its
reaping logic, and its three mutexes are removed. Reconnect backoff uses
`centurion::async::sleep_for` with the scope's stop token instead of a sleeping
thread.

**5. Synchronous transport is offloaded, not rewritten.** Blocking socket and
gRPC calls are posted to a `blocking_executor` and `reschedule()`d back onto
the controller executor before touching state. This ADR does not rewrite
`tcp_ingress.cpp`, `console_ingress.cpp`, or `grpc_ingress.cpp`; migrating them
onto `io_executor` later is an internal change no caller observes.

**6. Each host chooses its executor.** The REPL and TUI own a
`thread_executor`; the TUI drains it in step with its FTXUI loop, and its
`controller_event_queue`, follower threads, and `selection_mutex` are removed.
Tests own a `manual_executor` and use `advance_by` to exercise reconnect
backoff deterministically, without sleeping and without a PTY.

**7. Client admission limits are chosen, not inherited.** `centurion::async`'s
bounded-admission defaults (`blocking_executor` at four workers and sixty-four
queued items) were sized for daemon load. The CLI sets its own limits
explicitly, and a saturated client executor surfaces as a classified
`ingress_error` rather than a silently dropped operation.

## Alternatives considered

- **Add internal mutexes to the controller.** Rejected: it delivers
  thread-safety without coherence — a front end reading two fields across two
  calls still observes a torn composite — and it leaves the delivery thread for
  observer callbacks unspecified, which is the half that actually bites.
- **Keep the `jthread` workers and simply document the locking rule.**
  Rejected: it preserves three separate concurrency implementations, leaves
  timing behavior untestable, and keeps the CLI outside the topology the rest
  of the project follows.
- **Rewrite the transport onto `io_executor` as part of this change.**
  Rejected for this ADR: the async surface can land without touching roughly
  sixteen hundred lines of blocking socket and gRPC code, and coupling the two
  would make a mechanical change into a risky one. The offload path leaves the
  door open.
- **Add an `async_generator` to `centurion.async` for streaming follows.**
  Rejected: a new concurrency primitive for the whole project to maintain, in
  service of one caller shape. Sinks posted to the controller executor are
  sufficient and change no existing call site's structure.
- **Adopt a third-party coroutine or executor library.** Rejected:
  `centurion.async` is the established project topology, already vendored,
  already exercised by the daemon, and already linked by the CLI.

## Consequences

Becomes easier:

- Roughly five hundred lines of hand-rolled concurrency are deleted —
  `linked_run_observers`' pool, reaping, and three mutexes, plus
  `tui_runtime`'s event queue, follower threads, and selection mutex.
- Controller tests run on a `manual_executor`: deterministic ordering, and
  backoff exercised by advancing logical time rather than sleeping, with no PTY
  and no live daemon.
- The thread on which observer callbacks arrive becomes a stated contract
  rather than an emergent property.
- The CLI rejoins the project's executor topology, so one set of concurrency
  idioms covers both commands.

Becomes harder, and is now a commitment:

- Single-executor affinity is an API contract enforced by documentation, not by
  the type system. Violating it is a data race with no diagnostic — the same
  hazard that exists today, but now named.
- The controller's public surface becomes coroutine-shaped, so every REPL and
  TUI call site changes. This is a large mechanical diff across
  `repl.cpp`, `tui_runtime.cpp`, and `app.cpp`.
- A front end that stops driving its executor stalls its own reconnect and
  follow work.
- Transport remains blocking behind `blocking_executor`. Thread count drops
  substantially but does not reach zero, and the offload boundary is a place
  where a future `io_executor` migration must be re-verified.

Left open, decided elsewhere:

- Extraction of any client library for a non-CLI consumer, and the state
  ownership and projection shape such a consumer would need.
- Remote console, workspace, and model transport — extends
  [ADR-0032](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md),
  whose "protocol-only clients" and cross-adapter parity items remain pending.
