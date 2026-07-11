# 0002 — libuv and libcurl runtime topology

- Status: accepted
- Date: 2026-07-11

## Context

Centurion's current `thread_executor` serializes coroutine work and timers, but
it has no readiness backend for model streams, RPC integration, signals, or
subprocess pipes. GAP-004 requires one selected event backend, explicit thread
affinity, bounded queues, and defined shutdown ordering before the first
CLIProxyAPI client is added.

The model transport must support concurrent HTTP transfers, incremental SSE
delivery, cancellation, deadlines, and backpressure without blocking the I/O
thread. The same runtime must work on the current macOS development target and
the later Linux container without creating separate coroutine models.

## Decision

Use libuv 1.x as the first platform event backend. The initial dependency pin
will be the latest stable release when implementation begins; at this decision,
that is 1.52.1. Use libcurl's multi-socket API as the HTTP transport, initially
pinned to the latest stable release, 8.21.0. Both dependencies follow the
project's release-archive, SHA-256, CPM, and committed-`vendor/` convention.

Centurion retains its project-owned C++23 coroutine types. Neither libuv
callbacks nor libcurl callbacks are exposed as application APIs. They complete
owned awaiter state and queue coroutine resumption through
`centurion.async::io_executor`.

### Thread topology

The daemon owns these explicit execution domains:

1. One dedicated I/O thread owns one `uv_loop_t`. Every libuv handle, libcurl
   multi handle, and libcurl easy handle is created, mutated, and destroyed on
   that thread.
2. One serialized SQLite writer queue owns mutating transactions. Database
   connections and transactions never cross a suspension point or executor.
3. A separate bounded blocking/CPU pool owns work without a native asynchronous
   integration. It is not implemented with libuv's global worker pool because
   that pool is also used internally for operations such as filesystem and DNS
   work and does not provide Centurion's per-class admission policy.
4. Read-only SQLite operations use scoped read connections and never run on the
   I/O thread when they can block.

`executor::try_post` accepts work through a bounded queue and returns
`accepted`, `saturated`, or `stopped`. Rejected work is destroyed by the caller;
task scheduling therefore retains the coroutine handle until acceptance and
destroys it on rejection. `executor::post` is the fail-fast wrapper for
continuations belonging to already-admitted structured work. External and root
task admission use `try_post` and propagate resource exhaustion. An internal
continuation rejection is an invariant violation because abandoning a suspended
frame cannot be recovered safely.

`io_executor` protects its cross-thread queue with a mutex and wakes the loop
with `uv_async_send`. Because libuv may coalesce wakeups, the callback drains the
queue rather than assuming one wakeup per item. Work submitted from the I/O
thread is still queued and never runs inline. The queue capacity must be at
least the configured maximum admitted root tasks plus reserved control-plane
capacity. Saturation never silently drops coroutine work.

Timed work uses the same admission distinction. The I/O executor keeps a
monotonic min-heap of logical timers and arms one loop-owned `uv_timer_t` for the
earliest deadline. Cancellation retires the logical registration; it does not
create one libuv handle per sleep. Manual, thread, and I/O executors share a
conformance suite for deferral, ordering, cancellation, rejection, and stopped
behavior.

The deterministic `manual_executor` remains the test clock and scheduling
backend. Application state machines depend on the executor abstraction and
injected clocks, not directly on libuv.

### HTTP and streaming

One libcurl multi handle is attached to the libuv loop through
`CURLMOPT_SOCKETFUNCTION` and `CURLMOPT_TIMERFUNCTION`. Socket interests map to
loop-owned `uv_poll_t` handles and curl deadlines map to one loop-owned
`uv_timer_t`. Readiness and timer callbacks call `curl_multi_socket_action`, and
completion is collected with `curl_multi_info_read`.

Each transfer owns a bounded response-byte queue and a cancellation source.
The libcurl write callback copies accepted bytes into that queue; it never runs
model parsing or user code and never throws across the C boundary. A callback
chunk is accepted atomically. Queue capacity is at least libcurl's maximum
delivered write chunk; insufficient remaining capacity returns
`CURL_WRITEFUNC_PAUSE` without copying, so libcurl can redeliver the complete
chunk. Unpausing uses low/high watermarks and occurs only on a later I/O-loop
turn after the consumer creates capacity. Removal, cleanup, pause, and unpause
never mutate a curl handle recursively from a completion callback.

Per-transfer body, header, line, buffered-byte, redirect, and deadline limits
are mandatory because libcurl can retain already-received data while a transfer
is paused. Redirects are disabled for provider requests in the first slice.
Only HTTP is compiled initially; unused protocols, automatic proxy environment
discovery, compression libraries, and cookies are disabled. Requests explicitly
set `CURLOPT_NOPROXY` for loopback test targets.

The first transport slice accepts numeric loopback HTTP endpoints only and
therefore performs no DNS resolution. A later local-container profile may allow
an explicitly configured trusted Compose hostname or private address; it is
never inferred merely because an address is private. Remote/public endpoints
require HTTPS. Redirect targets are always revalidated before credentials can
be forwarded, even when redirects are enabled by a later profile.

TLS is delegated to a libcurl-supported backend when remote CLIProxyAPI
connectivity is introduced; Centurion will not implement TLS. DNS backend, TLS
backend, trust roots, proxy policy, and the exact minimal curl feature matrix
must be recorded before enabling real or non-loopback endpoints. The real local
CLIProxyAPI container remains a later opt-in smoke-test target. All default tests
use the scripted fake server and no provider credentials.

The HTTP layer returns transport facts—status, normalized headers, response
chunks, timing, and a classified transport error. Model semantics such as rate
limits, quota, safety refusal, or failover belong to `centurion.model`, not the
generic transport.

### Cancellation and shutdown

Cancellation is idempotent and posted to the I/O thread. Once cancellation
wins, the transfer is removed from the multi handle, its socket interests are
retired, and its awaiting coroutine receives one cancelled result. Late libuv
or libcurl callbacks may release ownership but cannot publish a second result.

Shutdown proceeds in this order:

1. stop external admission;
2. request cancellation of root structured scopes;
3. stop new SQLite-writer and blocking-pool admission;
4. drain accepted writer and blocking work while the I/O loop remains available
   for their completion notifications;
5. cancel and drain HTTP transfers, RPC adapters, timers, process streams, and
   root coroutine scopes;
6. fence cross-thread producers so no caller can reach the async wakeup handle;
7. close all libuv handles and drain close callbacks until `uv_loop_close`
   succeeds;
8. stop and join the I/O thread;
9. destroy repositories, database state, pools, and logging.

Destroying the loop while a handle or transfer remains owned is a runtime
failure, not an ignored cleanup condition.

gRPC does not use libuv internals. Its future callback or completion-queue
adapter owns whatever poller threads gRPC requires and submits bounded
completion records through `io_executor::try_post`. Selecting that adapter and
its admission budget requires a focused decision before the gRPC server is
enabled; “one I/O thread” means one Centurion/libuv readiness thread, not a claim
that third-party runtimes create no internal threads.

## Alternatives considered

- **Native kqueue followed by a separate epoll backend.** Rejected because the
  first container would immediately require a second readiness implementation,
  while libuv already supplies consistent socket, timer, signal, and process
  primitives over both platforms.
- **Boost.Asio and Beast.** Rejected because it introduces a large Boost source
  footprint and a second coroutine/executor vocabulary at the public seam. It
  also does not remove the need to make TLS and blocking-work policy explicit.
- **Blocking libcurl easy handles on a worker pool.** Rejected because long
  model streams would consume worker threads, cancellation would be less
  precise, and bounded incremental delivery would be harder to enforce.
- **A project-owned HTTP parser and client.** Rejected because HTTP framing,
  redirects, proxy behavior, and TLS are not Centurion's product domain.
- **Reuse Imperium's HTTP implementation directly.** Rejected because that
  implementation is coupled to Imperium's event loop and error/task types and
  does not define Centurion's bounded streaming and durable cancellation
  contracts. Its patterns remain useful prior art.
- **Use libuv's global worker pool for all blocking work.** Rejected because it
  is shared with libuv internals and cannot express Centurion's bounded queues,
  work classes, or overload policy.

## Consequences

Implementation extends the executor contract, vendors libuv, and builds the
`io_executor` queue, wakeup, timer, affinity, saturation, and shutdown tests
before integrating libcurl. The next layer vendors a minimal HTTP-only libcurl,
implements aggregate and bounded streaming APIs, and runs model discovery,
fragmentation, pause/resume, cancellation, and disconnect tests against the
scripted CLIProxyAPI fake.

The daemon gains two additional explicit queues—the SQLite writer and blocking
pool—rather than treating the I/O loop as a general work executor. Debug builds
assert loop and writer affinity. Queue depth, rejection count, wait time, active
transfers, paused transfers, and shutdown drain time become required telemetry.

The libuv and libcurl callbacks are internal adaptation points. Workflow,
activity, model, and RPC code continues to use Centurion-owned typed coroutine
APIs, so a later backend can replace either library without changing durable
state or Lua replay contracts.

## References

- [libuv design overview](https://docs.libuv.org/en/v1.x/design.html)
- [libuv asynchronous wakeups](https://docs.libuv.org/en/stable/async.html)
- [libcurl multi interface](https://curl.se/libcurl/c/libcurl-multi.html)
- [libcurl socket callback](https://curl.se/libcurl/c/CURLMOPT_SOCKETFUNCTION.html)
- [libcurl pause behavior](https://curl.se/libcurl/c/curl_easy_pause.html)
- [WHATWG server-sent event parsing](https://html.spec.whatwg.org/multipage/server-sent-events.html#parsing-an-event-stream)
