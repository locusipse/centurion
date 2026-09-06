/**
 * @file
 * @brief Implements coroutine-safe ownership of gRPC completion operations.
 *
 * Completion tags resolve exactly once into cancellation-aware awaitables and are drained through an executor so gRPC
 * threads never unexpectedly run application continuations inline.
 * @see centurion.daemon.grpc_runtime
 * @see grpc_cq_pump.hpp
 */
module centurion.daemon.grpc_runtime;

import std;
import centurion.async;

// Implementation notes. The single-terminal-result invariant is one atomic
// compare-exchange on `completion_record::terminal_`: gRPC delivery, the
// per-operation deadline timer, structured cancellation, and the shutdown
// fence all publish through it and exactly one wins; a losing gRPC delivery is
// the classified late-completion path. Continuations resume only through the
// record's executor (`maybe_post_resume` posts once), mirroring the
// `sleep_awaitable` state machine in `centurion.async`: admission against the
// bounded registry is the structured reservation that makes the resume `post`
// legitimate, so overload is classified at admission — never mid-completion on
// a drain thread.

namespace centurion::daemon {

namespace {

constexpr auto encode(completion_outcome outcome) noexcept -> std::uint8_t {
  return static_cast<std::uint8_t>(static_cast<std::uint8_t>(outcome) + 1U);
}

constexpr auto decode(std::uint8_t terminal) noexcept -> completion_outcome {
  return static_cast<completion_outcome>(static_cast<std::uint8_t>(terminal - 1U));
}

} // namespace

/** @brief Shared state of one admitted completion operation; internal to the adapter. */
class completion_record : public std::enable_shared_from_this<completion_record> {
public:
  using callback_type = std::stop_callback<std::function<void()>>;

  std::atomic<std::uint8_t>                terminal_{0};     /**< 0 while pending; `encode(outcome)` once published. */
  std::atomic_bool                         arm_claimed_{};   /**< Guards the one-await-per-operation contract. */
  std::atomic_bool                         armed_{};         /**< Release-set after executor/continuation are written. */
  std::atomic_bool                         resume_posted_{}; /**< Guarantees the continuation is posted exactly once. */
  async::executor*                         executor_{};      /**< Awaiting coroutine's executor; written at arm. */
  std::coroutine_handle<>                  continuation_{};  /**< Suspended continuation; written at arm. */
  std::optional<async::timer_registration> timer_;           /**< Optional per-operation deadline; written at arm. */
  std::optional<callback_type>             cancellation_;    /**< Structured cancellation registration; written at arm. */

  /**
   * @brief Return the stable completion-queue tag for this record.
   * @return `this`, valid while the adapter registry or an awaiter owns the record.
   */
  auto tag() noexcept -> void* {
    return this;
  }

  /**
   * @brief Attempt to publish the single terminal outcome.
   * @param outcome Candidate terminal result.
   * @return `true` only for the race winner.
   */
  auto finish(completion_outcome outcome) noexcept -> bool {
    auto expected = std::uint8_t{0};
    return terminal_.compare_exchange_strong(expected, encode(outcome), std::memory_order_acq_rel);
  }

  /** @brief Post the continuation once the record is both armed and terminal. */
  auto maybe_post_resume() -> void {
    if (!armed_.load(std::memory_order_acquire) || terminal_.load(std::memory_order_acquire) == 0) {
      return;
    }
    if (resume_posted_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    auto self = shared_from_this();
    executor_->post([self] {
      if (self->timer_) {
        self->timer_->cancel();
      }
      self->cancellation_.reset();
      self->continuation_.resume();
    });
  }

  /**
   * @brief Publish a terminal outcome and resume the waiter when it won.
   * @param outcome Candidate terminal result.
   */
  auto finish_and_resume(completion_outcome outcome) -> void {
    if (finish(outcome)) {
      maybe_post_resume();
    }
  }
};

completion_awaitable::completion_awaitable(std::shared_ptr<completion_record>                   record,
                                           std::optional<std::chrono::steady_clock::time_point> deadline,
                                           std::optional<std::stop_token>                       token) noexcept
    : _record(std::move(record)), _deadline(deadline), _stop_token(std::move(token)) {
}

auto completion_awaitable::arm(async::executor& target, std::stop_token token, std::coroutine_handle<> continuation) -> void {
  auto& record = *_record;
  if (record.arm_claimed_.exchange(true, std::memory_order_acq_rel)) {
    // A second await on one operation would race two continuations for one
    // terminal result; that is a programming error, not a recoverable state.
    std::terminate();
  }
  record.executor_     = std::addressof(target);
  record.continuation_ = continuation;
  if (_deadline && record.terminal_.load(std::memory_order_acquire) == 0) {
    auto shared   = _record;
    record.timer_ = target.post_at(*_deadline, [shared] { shared->finish_and_resume(completion_outcome::deadline_expired); });
  }
  if (record.terminal_.load(std::memory_order_acquire) == 0) {
    auto* raw = std::addressof(record);
    record.cancellation_.emplace(std::move(token),
                                 std::function<void()>([raw] { raw->finish_and_resume(completion_outcome::cancelled); }));
  }
  record.armed_.store(true, std::memory_order_release);
  record.maybe_post_resume();
}

auto completion_awaitable::await_resume() -> completion_outcome {
  const auto terminal = _record->terminal_.load(std::memory_order_acquire);
  if (terminal == 0) {
    std::terminate();
  }
  return decode(terminal);
}

completion_operation::completion_operation(std::shared_ptr<completion_record> record) noexcept : _record(std::move(record)) {
}

completion_operation::~completion_operation() = default;

completion_operation::completion_operation(completion_operation&& other) noexcept = default;

auto completion_operation::operator=(completion_operation&& other) noexcept -> completion_operation& = default;

auto completion_operation::tag() const noexcept -> void* {
  return _record->tag();
}

auto completion_operation::wait() -> completion_awaitable {
  return completion_awaitable(_record, std::nullopt, std::nullopt);
}

auto completion_operation::wait(std::stop_token token) -> completion_awaitable {
  return completion_awaitable(_record, std::nullopt, std::move(token));
}

auto completion_operation::wait_until(std::chrono::steady_clock::time_point deadline) -> completion_awaitable {
  return completion_awaitable(_record, deadline, std::nullopt);
}

auto completion_operation::wait_until(std::chrono::steady_clock::time_point deadline, std::stop_token token)
    -> completion_awaitable {
  return completion_awaitable(_record, deadline, std::move(token));
}

completion_adapter::completion_adapter(const completion_adapter_config& configuration)
    : _io_executor(configuration.io_executor_), _max_inflight(configuration.max_inflight_), _scope(*configuration.io_executor_) {
}

auto completion_adapter::create(completion_adapter_config configuration)
    -> std::expected<std::unique_ptr<completion_adapter>, std::string> {
  if (configuration.io_executor_ == nullptr) {
    return std::unexpected(std::string("completion_adapter requires the daemon's I/O executor"));
  }
  if (configuration.max_inflight_ == 0) {
    return std::unexpected(std::string("completion_adapter requires a non-zero in-flight record capacity"));
  }
  return std::unique_ptr<completion_adapter>(new completion_adapter(configuration));
}

completion_adapter::~completion_adapter() {
  shutdown(std::chrono::steady_clock::duration::zero());
}

auto completion_adapter::begin_operation() -> std::expected<completion_operation, admission_error> {
  std::scoped_lock lock(_mutex);
  if (!_admission_open) {
    return std::unexpected(admission_error::stopped);
  }
  if (_inflight.size() >= _max_inflight) {
    _overload_rejections.fetch_add(1, std::memory_order_acq_rel);
    return std::unexpected(admission_error::saturated);
  }
  auto record = std::make_shared<completion_record>();
  _inflight.emplace(record->tag(), record);
  return completion_operation(std::move(record));
}

auto completion_adapter::spawn_rpc(async::task<void> rpc) -> bool {
  {
    std::scoped_lock lock(_mutex);
    if (!_admission_open) {
      return false;
    }
  }
  return _scope.spawn(std::move(rpc));
}

auto completion_adapter::deliver(void* tag, bool delivered_ok) noexcept -> void {
  std::shared_ptr<completion_record> record;
  {
    std::scoped_lock lock(_mutex);
    const auto       found = _inflight.find(tag);
    if (found == _inflight.end()) {
      return;
    }
    record = found->second;
    _inflight.erase(found);
  }
  if (record->finish(delivered_ok ? completion_outcome::succeeded : completion_outcome::failed)) {
    record->maybe_post_resume();
    return;
  }
  _late_completions.fetch_add(1, std::memory_order_acq_rel);
}

auto completion_adapter::attach_poller_join(std::function<void()> join) -> void {
  std::scoped_lock lock(_mutex);
  _poller_join = std::move(join);
}

auto completion_adapter::shutdown(std::chrono::steady_clock::duration drain_deadline) -> shutdown_report {
  std::scoped_lock shutdown_lock(_shutdown_mutex);
  if (_shutdown_complete) {
    return _report;
  }
  if (_io_executor->on_loop_thread()) {
    // Draining the scope and joining pollers from the loop thread would
    // deadlock the executor against itself; this is a topology violation.
    std::terminate();
  }
  {
    std::scoped_lock lock(_mutex);
    _admission_open = false;
  }
  _scope.request_stop();
  const auto deadline = std::chrono::steady_clock::now() + std::max(drain_deadline, std::chrono::steady_clock::duration::zero());
  while (_scope.active() > 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  _report.drained_within_deadline_ = _scope.active() == 0;
  {
    std::scoped_lock lock(_mutex);
    for (auto& [tag, record] : _inflight) {
      if (record->finish(completion_outcome::fenced)) {
        ++_report.fenced_records_;
        record->maybe_post_resume();
      }
    }
  }
  const auto joined       = _scope.join();
  _report.completed_rpcs_ = joined.completed_;
  _report.failed_rpcs_    = joined.failures_.size();
  if (_poller_join) {
    _poller_join();
  }
  {
    std::scoped_lock lock(_mutex);
    _inflight.clear();
  }
  _report.late_completions_    = _late_completions.load(std::memory_order_acquire);
  _report.overload_rejections_ = _overload_rejections.load(std::memory_order_acquire);
  _shutdown_complete           = true;
  return _report;
}

auto completion_adapter::inflight() const -> std::size_t {
  std::scoped_lock lock(_mutex);
  return _inflight.size();
}

auto completion_adapter::overload_rejections() const noexcept -> std::size_t {
  return _overload_rejections.load(std::memory_order_acquire);
}

auto completion_adapter::late_completions() const noexcept -> std::size_t {
  return _late_completions.load(std::memory_order_acquire);
}

} // namespace centurion::daemon
