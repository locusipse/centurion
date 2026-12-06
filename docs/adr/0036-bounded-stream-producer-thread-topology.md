# 0036 — Thread-per-stream producer topology for bounded replay-to-live follows

- Status: accepted
- Date: 2026-07-22

## Context

The daemon-private bounded replay-to-live adapter
(`src/cmd/daemon/service/bounded_stream.cppm`) is the single mechanism behind
the `WatchRun`, `WatchConsole`, and `WatchModels` server streams fixed by
[ADR-0032](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
(§ Bounded replay-to-live streams). For a **live** follow the adapter spawns a
dedicated `std::jthread` producer per active stream (`bounded_stream.cppm`,
`std::jthread producer(...)` in the subscribe/consume path). That producer runs
an inherently **blocking** loop: it waits on a condition variable for
post-commit notifier hints and, when the hinted high-water mark advances, reads
durable history pages from SQLite (`produce()` — `condition_.wait_until(...)`
followed by `_replay(cursor, target, ...)`). The consumer half runs in the
caller's context and joins the producer before returning. The **replay-only**
path is fully synchronous and spawns no thread.

CLAUDE.md and [the ADR conventions](README.md) name the
coroutine/executor/store concurrency topology as an ADR trigger, so the choice
of thread model for this producer requires a recorded decision either way.

Two facts frame the choice:

- **The producer is inherently blocking.** `centurion::async::executor`
  (`src/lib/async/async.cppm`) is a bounded, non-overlapping work-item scheduler
  for **short, non-blocking** tasks: `try_post` returns `saturated` under load,
  and a work item cannot begin before its submission returns. Parking a
  long-lived blocking wait on such an executor either pins its fixed workers on
  idle waits (starving unrelated work) or forces the producer to be rewritten as
  an event-driven state machine that re-posts a drain work item on each hint.
- **The adapter was just stabilized.** Decision 819 (plan 895) recorded a real
  P0 in this adapter: a consumer-refused committed event was silently dropped
  under output backpressure, violating ADR-0032's "no committed domain event
  discarded or duplicated within a replay" invariant. That defect was fixed
  (task 5373). An event-driven rewrite of the producer, undertaken immediately
  after that fix, would reintroduce exactly the subtle ordering-and-loss
  surface that was just closed.

## Decision

Accept **thread-per-stream** as the producer topology for the bounded
replay-to-live adapter: each active live follow owns one dedicated `std::jthread`
producer for the stream's lifetime. The executor is not used to drive the
blocking producer loop.

## Concurrent-stream bound

Thread-per-stream is safe only if the number of concurrent live follows is
bounded; otherwise it is an unbounded-thread resource-exhaustion vector. **The
bound exists**, and it is the daemon's fixed blocking-worker pool:

- Every watch RPC is non-mutating, so `tcp_listener` routes its `dispatch` onto
  the `blocking_executor` via `try_post`
  (`tcp_listener.cpp` — `executor = mutating ? writer_executor_ :
  blocking_executor_`). A live follow runs its consumer loop **inside** that
  `dispatch` call, pinning one blocking worker for the follow's entire lifetime,
  and spawns exactly one producer `jthread` that is joined before `dispatch`
  returns.
- The `blocking_executor` is a fixed-size pool
  (`blocking_executor_config::worker_count_`, `queue_capacity_` in
  `async.cppm`), constructed by the engine with
  `worker_count_ = max(2, max_activity_concurrency_)` and
  `queue_capacity_ = max(8, max_activity_concurrency_ * 4)`
  (`engine.cpp`, blocking-executor construction).
- Therefore concurrent producer threads are bounded by `worker_count_`: at most
  `worker_count_` follows execute at once, each holding one worker plus one
  transiently-joined producer thread. Follows beyond that queue up to
  `queue_capacity_` and are then refused at admission — `try_post` returns a
  non-`accepted` disposition and the connection receives the canonical
  "loopback service admission saturated" error. Client connections themselves
  are not capped in `on_accept`, but an accepted connection cannot materialize a
  producer thread without first winning a blocking-worker admission, so the
  thread count stays bounded regardless of connection count.

This same pinning is the honest cost of the decision: a live follow occupies a
worker from the fixed pool that also serves unary store reads, so the ceiling on
concurrent live watches equals `worker_count_`, and the pool is shared with
other blocking work. This bound is documented here and related to GAP-004
(coroutine/thread/SQLite topology) and GAP-012 (quantitative concurrency
budgets) in [../gap-analysis.md](../legacy/gap-analysis.md); this ADR does not by itself
close either gap.

## Alternatives considered

- **Route the blocking producer through `centurion::async`.** Rejected: the
  executor is a non-overlapping scheduler for short non-blocking tasks. A
  long-lived blocking wait either starves the fixed executor workers or demands
  the event-driven rewrite below. It does not drop in.
- **Rewrite the producer as an event-driven, non-blocking state machine** that
  re-posts a drain work item on each notifier hint (no dedicated thread).
  Rejected **for now**: undertaken immediately after the decision-819 P0 fix, it
  carries an unjustified risk of reintroducing the ordering/loss defects just
  closed. This is recorded below as the deferred scalability path, not a
  rejection on the merits.

## Consequences

- Thread growth is bounded by the daemon's fixed blocking-worker pool, not by
  connection count. The already-stabilized producer/consumer logic is preserved
  unchanged, so the ADR-0032 no-loss/no-duplication invariant carries forward
  without a rewrite.
- The concurrent-live-watch ceiling equals `worker_count_
  = max(2, max_activity_concurrency_)`, and long-lived follows share that pool
  with unary blocking store work. Raising the watch ceiling requires raising
  `max_activity_concurrency_` (and thus the pool), which trades against blocking
  memory and SQLite handle pressure. Operators tune the ceiling through that one
  knob.
- The producer `jthread` is not individually accounted by executor sizing, but
  its lifetime is strictly nested inside a blocking-worker `dispatch` call that
  **is** drained at shutdown: cancelling the follow's stop token unblocks the
  producer, the consumer joins it, and `dispatch` returns so the worker drains.
- **Deferred future scalability path (explicitly not now):** an executor-based,
  event-driven producer that re-posts a bounded drain work item on each hint —
  freeing the blocking worker between hints instead of pinning it — is the path
  to decouple the concurrent-watch ceiling from the fixed blocking-worker pool.
  It is deferred until the adapter has more soak time past the decision-819 fix
  and a concrete scale target (GAP-012) justifies the reintroduction risk.
