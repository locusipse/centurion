/**
 * @file
 * @brief Defines the daemon's structured gRPC completion-runtime primitives.
 *
 * Unix, in-process, and TLS listeners use these adapters to bind completion queues to Centurion executors with bounded
 * admission, cancellation, shutdown, and single-completion guarantees.
 * @see centurion.async
 * @see grpc_cq_pump.hpp
 */
export module centurion.daemon.grpc_runtime;

import std;
import centurion.async;

// gRPC completion-op runtime adapter (ADR-0032 "gRPC completion and shutdown
// ownership", task 5290). Asynchronous accept/read/write/finish/cancellation
// completion records cross from gRPC's completion queue into bounded
// `centurion.async` adapters through the daemon's existing libuv I/O executor:
// each admitted operation is one bounded `completion_record`, each RPC
// coroutine belongs to the adapter's structured `task_scope`, and shutdown
// stops admission, requests cancellation, drains active calls within a
// configured deadline, fences late completion producers, and joins the
// completion-queue drain thread before the libuv loop and application
// repositories are destroyed. This module deliberately never names a gRPC
// type: gRPC headers cannot compile inside a module unit on the pinned
// toolchain (see src/lib/daemon_service/CMakeLists.txt), so the completion
// queue and its drain thread live behind the plain `grpc_cq_pump`
// header-boundary pair and deliver opaque `void*` tags into
// `completion_adapter::deliver`.

namespace centurion::daemon {

class completion_record;
export class completion_adapter;
export class completion_operation;

/** @brief Single published terminal result of one admitted completion operation. */
export enum class completion_outcome {
  succeeded,        /**< gRPC delivered the operation's tag with `ok == true`. */
  failed,           /**< gRPC delivered the operation's tag with `ok == false`. */
  cancelled,        /**< Structured cancellation won before gRPC delivery. */
  deadline_expired, /**< The per-operation deadline won before gRPC delivery. */
  fenced,           /**< The shutdown fence finalized the record before gRPC delivery. */
};

/** @brief Classified reason a completion operation was refused admission. */
export enum class admission_error {
  saturated, /**< The bounded in-flight record capacity is exhausted (completion overload). */
  stopped,   /**< Adapter shutdown has begun; admission is closed. */
};

/**
 * @brief Awaiter racing gRPC delivery against structured cancellation and an optional deadline.
 *
 * Exactly one terminal outcome is ever published for the underlying record;
 * losers of the race are absorbed (a losing gRPC delivery is counted as a
 * classified late completion by the owning adapter). The continuation always
 * resumes through the coroutine's executor — the daemon's libuv I/O executor
 * for RPC coroutines spawned into the adapter's scope — never inline on a
 * completion-queue drain thread.
 */
export class completion_awaitable {
  friend class completion_operation;

  std::shared_ptr<completion_record>                   _record;
  std::optional<std::chrono::steady_clock::time_point> _deadline;
  std::optional<std::stop_token>                       _stop_token;

  completion_awaitable(std::shared_ptr<completion_record> record, std::optional<std::chrono::steady_clock::time_point> deadline,
                       std::optional<std::stop_token> token) noexcept;

  auto arm(async::executor& target, std::stop_token token, std::coroutine_handle<> continuation) -> void;

public:
  /**
   * @brief Report that resumption always defers through the executor.
   * @return Always `false`.
   */
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /**
   * @brief Register the delivery/cancellation/deadline race for the suspended coroutine.
   * @tparam Promise Coroutine promise exposing executor and cancellation context.
   * @param continuation Suspended task continuation.
   */
  template <typename Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    arm(continuation.promise().current_executor(), _stop_token.value_or(continuation.promise().stop_token()), continuation);
  }

  /**
   * @brief Observe the single published terminal outcome.
   * @return The winning outcome of the delivery/cancellation/deadline race.
   */
  auto await_resume() -> completion_outcome;
};

/**
 * @brief Move-only handle for one admitted completion operation.
 *
 * The caller starts a gRPC asynchronous operation with `tag()` and awaits the
 * result with exactly one `wait*` call. The record stays owned by the adapter's
 * bounded registry until gRPC delivers the tag or shutdown drains the
 * completion queue, so the tag pointer remains valid for gRPC even when
 * cancellation, a deadline, or the shutdown fence resumes the awaiting
 * coroutine first.
 */
export class completion_operation {
  friend class completion_adapter;

  std::shared_ptr<completion_record> _record;

  explicit completion_operation(std::shared_ptr<completion_record> record) noexcept;

public:
  /** @brief Release this handle; the adapter registry keeps the record alive for gRPC. */
  ~completion_operation();

  /**
   * @brief Move an operation handle.
   * @param other Operation whose record reference transfers.
   */
  completion_operation(completion_operation&& other) noexcept;

  /**
   * @brief Replace this handle with another operation's record reference.
   * @param other Operation whose record reference transfers.
   * @return This operation after replacement.
   */
  auto operator=(completion_operation&& other) noexcept -> completion_operation&;

  /** @brief Operations cannot be copied. */
  completion_operation(const completion_operation&) = delete;

  /** @brief Operations cannot be copy-assigned. */
  auto operator=(const completion_operation&) -> completion_operation& = delete;

  /**
   * @brief Return the opaque tag to hand to one gRPC asynchronous operation.
   * @return Stable pointer identifying this operation on the completion queue.
   */
  [[nodiscard]] auto tag() const noexcept -> void*;

  /**
   * @brief Await gRPC delivery raced against the coroutine's structured stop token.
   * @return Awaiter producing the single terminal outcome.
   * @pre At most one `wait*` call is ever made per operation.
   */
  [[nodiscard]] auto wait() -> completion_awaitable;

  /**
   * @brief Await gRPC delivery raced against an explicit cancellation token.
   * @param token Cancellation token governing only this wait; a default-constructed token disables cancellation.
   * @return Awaiter producing the single terminal outcome.
   * @pre At most one `wait*` call is ever made per operation.
   */
  [[nodiscard]] auto wait(std::stop_token token) -> completion_awaitable;

  /**
   * @brief Await gRPC delivery raced against structured cancellation and a monotonic deadline.
   * @param deadline Executor deadline after which the operation resolves `deadline_expired`.
   * @return Awaiter producing the single terminal outcome.
   * @pre At most one `wait*` call is ever made per operation.
   */
  [[nodiscard]] auto wait_until(std::chrono::steady_clock::time_point deadline) -> completion_awaitable;

  /**
   * @brief Await gRPC delivery raced against an explicit token and a monotonic deadline.
   * @param deadline Executor deadline after which the operation resolves `deadline_expired`.
   * @param token Cancellation token governing only this wait.
   * @return Awaiter producing the single terminal outcome.
   * @pre At most one `wait*` call is ever made per operation.
   */
  [[nodiscard]] auto wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token token) -> completion_awaitable;
};

/** @brief Construction limits for one completion adapter. */
export struct completion_adapter_config {
  async::io_executor* io_executor_{};     /**< Daemon-owned libuv I/O executor; must outlive the adapter. */
  std::size_t         max_inflight_{256}; /**< Bounded concurrently admitted completion records. Budget the
                                               I/O executor queue for up to two slots (deadline timer plus
                                               resume) per admitted record on top of other loop traffic. */
};

/** @brief Terminal accounting of one adapter shutdown drainage. */
export struct shutdown_report {
  bool        drained_within_deadline_{}; /**< Every RPC coroutine finished inside the drain deadline. */
  std::size_t completed_rpcs_{};          /**< RPC coroutines joined by the structured scope. */
  std::size_t failed_rpcs_{};             /**< RPC coroutines that completed with a captured exception. */
  std::size_t fenced_records_{};          /**< Records finalized by the shutdown fence before gRPC delivery. */
  std::size_t late_completions_{};        /**< Classified gRPC deliveries that lost the terminal race. */
  std::size_t overload_rejections_{};     /**< Classified admissions refused at the bounded capacity. */
};

/**
 * @brief Bounded bridge from gRPC completion-queue events into the daemon's structured concurrency.
 *
 * Ownership rules (ADR-0032): completion-queue drain threads own no Centurion
 * application state and never block on database work — `deliver` only resolves
 * an atomic race and posts the continuation onto the libuv I/O executor. RPC
 * coroutines belong to this adapter's structured scope on that executor;
 * filesystem work and SQLite mutations stay on the daemon's existing bounded
 * blocking workers and serialized writer queue, to which this adapter holds no
 * reference at all. `shutdown` performs the fixed drainage ordering: stop
 * admission, request cancellation, drain active calls within the deadline,
 * fence late completion producers, then join the completion-queue drain thread
 * via the attached poller-join hook — all before the caller destroys the I/O
 * executor or any application repository.
 */
export class completion_adapter {
  mutable std::mutex                                            _mutex;
  std::unordered_map<void*, std::shared_ptr<completion_record>> _inflight;
  async::io_executor*                                           _io_executor{};
  std::size_t                                                   _max_inflight{};
  bool                                                          _admission_open{true};
  std::atomic<std::size_t>                                      _overload_rejections{};
  std::atomic<std::size_t>                                      _late_completions{};
  std::function<void()>                                         _poller_join;
  async::task_scope                                             _scope;
  std::mutex                                                    _shutdown_mutex;
  bool                                                          _shutdown_complete{false};
  shutdown_report                                               _report{};

  explicit completion_adapter(const completion_adapter_config& configuration);

public:
  /**
   * @brief Create a bounded completion adapter over the daemon's I/O executor.
   * @param configuration Executor and in-flight capacity limits.
   * @return A ready adapter, or a human-readable configuration failure.
   */
  [[nodiscard]] static auto create(completion_adapter_config configuration)
      -> std::expected<std::unique_ptr<completion_adapter>, std::string>;

  /** @brief Run `shutdown` with a zero drain deadline when it has not run yet. */
  ~completion_adapter();

  /** @brief Adapters cannot be copied. */
  completion_adapter(const completion_adapter&) = delete;

  /** @brief Adapters cannot be copy-assigned. */
  auto operator=(const completion_adapter&) -> completion_adapter& = delete;

  /** @brief Adapters cannot move while drain threads and records hold `this`. */
  completion_adapter(completion_adapter&&) = delete;

  /** @brief Adapters cannot be move-assigned while drain threads and records hold `this`. */
  auto operator=(completion_adapter&&) -> completion_adapter& = delete;

  /**
   * @brief Admit one completion operation against the bounded in-flight capacity.
   * @return An operation handle, or the classified `saturated`/`stopped` refusal.
   * @note A `saturated` refusal is the completion-overload failure path: it is
   *       counted, bounded, and never blocks or queues unboundedly.
   */
  [[nodiscard]] auto begin_operation() -> std::expected<completion_operation, admission_error>;

  /**
   * @brief Spawn one RPC coroutine into the adapter's structured scope.
   * @param rpc Lazy void task whose ownership transfers to the scope.
   * @return `true` when the coroutine was accepted; `false` after shutdown began.
   */
  auto spawn_rpc(async::task<void> rpc) -> bool;

  /**
   * @brief Resolve one completion-queue delivery for an admitted record.
   * @param tag Opaque tag previously returned by `completion_operation::tag`.
   * @param delivered_ok gRPC's `ok` flag for the delivered event.
   * @note Safe to call from a completion-queue drain thread: it publishes the
   *       terminal outcome (or counts a classified late completion when the
   *       terminal race was already won) and defers the continuation through
   *       the I/O executor. Unknown tags are ignored.
   */
  auto deliver(void* tag, bool delivered_ok) noexcept -> void;

  /**
   * @brief Attach the hook that shuts down and joins the completion-queue drain thread.
   * @param join Idempotent callable invoked exactly once during `shutdown`, after
   *        the fence, and required to have joined all queue-owned threads on return.
   * @pre Called before `shutdown`; the hook's target must outlive the adapter.
   */
  auto attach_poller_join(std::function<void()> join) -> void;

  /**
   * @brief Perform the ADR-0032 shutdown drainage ordering.
   * @param drain_deadline Time allowed for active RPC coroutines to finish after cancellation.
   * @return Terminal accounting for the drainage; cached on repeated calls.
   * @pre Not called from the I/O executor's loop thread.
   * @note Ordering: stop admission, request cancellation, drain active calls
   *       within the deadline, fence late completion producers, join the scope,
   *       then join completion-queue pollers via the attached hook — all before
   *       the caller may destroy the I/O executor or application repositories.
   */
  auto shutdown(std::chrono::steady_clock::duration drain_deadline) -> shutdown_report;

  /**
   * @brief Return the number of admitted records not yet delivered or drained.
   * @return Snapshot of the bounded in-flight registry size.
   */
  [[nodiscard]] auto inflight() const -> std::size_t;

  /**
   * @brief Return the classified completion-overload admission refusals so far.
   * @return Monotonic overload counter.
   */
  [[nodiscard]] auto overload_rejections() const noexcept -> std::size_t;

  /**
   * @brief Return the classified late completion-queue deliveries so far.
   * @return Monotonic late-completion counter.
   */
  [[nodiscard]] auto late_completions() const noexcept -> std::size_t;
};

} // namespace centurion::daemon
