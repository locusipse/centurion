/**
 * @file
 * @brief Verifies Centurion's structured coroutine and executor primitives.
 *
 * The suite covers scheduling, timers, cancellation, task/stream completion, executor affinity, destruction while
 * suspended, and libuv-backed progress for `centurion.async`.
 */
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

import centurion.async;
import std;

namespace {

auto deferred_value() -> centurion::async::task<int> {
  co_await centurion::async::reschedule();
  co_return 42;
}

auto consume_value(int& result) -> centurion::async::task<void> {
  result = co_await deferred_value();
}

auto observe_cancellation(bool& observed, int& live_locals) -> centurion::async::task<void> {
  struct lifetime {
    int* count_;

    explicit lifetime(int& count) : count_(std::addressof(count)) {
      ++*count_;
    }

    ~lifetime() {
      --*count_;
    }
  } local(live_locals);

  co_await centurion::async::reschedule();
  const auto token = co_await centurion::async::current_stop_token();
  observed         = token.stop_requested();
}

auto fail_child() -> centurion::async::task<int> {
  co_await centurion::async::reschedule();
  throw std::runtime_error("child failed");
}

auto propagate_failure() -> centurion::async::task<void> {
  static_cast<void>(co_await fail_child());
}

auto retain_parameter(std::shared_ptr<int> retained) -> centurion::async::task<void> {
  static_cast<void>(retained);
  co_return;
}

auto wait_for_timer(std::optional<centurion::async::wait_status>& result) -> centurion::async::task<void> {
  result = co_await centurion::async::sleep_for(std::chrono::milliseconds(10));
}

auto wait_until_timer(std::chrono::steady_clock::time_point deadline, std::optional<centurion::async::wait_status>& result)
    -> centurion::async::task<void> {
  result = co_await centurion::async::sleep_until(deadline);
}

auto record_threaded_timer(std::array<std::thread::id, 2>& threads, centurion::async::wait_status& status)
    -> centurion::async::task<void> {
  threads[0] = std::this_thread::get_id();
  status     = co_await centurion::async::sleep_for(std::chrono::milliseconds(5));
  threads[1] = std::this_thread::get_id();
}

auto wait_for_cancellation(centurion::async::wait_status& status) -> centurion::async::task<void> {
  status = co_await centurion::async::sleep_for(std::chrono::hours(1));
}

} // namespace

TEST_CASE("typed tasks and continuations are always deferred", "[async][task][executor]") {
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);
  int                               result = 0;

  REQUIRE(scope.spawn(consume_value(result)));
  CHECK(result == 0);
  CHECK(executor.pending() == 1U);

  REQUIRE(executor.run_one());
  CHECK(result == 0);
  CHECK(executor.pending() == 1U);

  auto joined = scope.join();
  CHECK(result == 42);
  CHECK(joined.completed_ == 1U);
  CHECK(joined.failures_.empty());
  CHECK(executor.pending() == 0U);
}

TEST_CASE("scope cancellation reaches children and destruction drains suspended frames", "[async][scope][cancellation]") {
  centurion::async::manual_executor executor;
  bool                              observed    = false;
  int                               live_locals = 0;

  {
    centurion::async::task_scope scope(executor);
    REQUIRE(scope.spawn(observe_cancellation(observed, live_locals)));
    CHECK(scope.active() == 1U);
    REQUIRE(scope.request_stop());
  }

  CHECK(observed);
  CHECK(live_locals == 0);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("child exceptions are observed by the owning scope", "[async][task][error]") {
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);

  REQUIRE(scope.spawn(propagate_failure()));
  auto joined = scope.join();
  REQUIRE(joined.failures_.size() == 1U);
  CHECK_THROWS_WITH(std::rethrow_exception(joined.failures_.front()), "child failed");
}

TEST_CASE("destroying an unstarted task releases its coroutine frame", "[async][task][lifetime]") {
  auto retained = std::make_shared<int>(42);
  auto weak     = std::weak_ptr<int>(retained);
  {
    auto unstarted = retain_parameter(retained);
    retained.reset();
    CHECK_FALSE(weak.expired());
  }
  CHECK(weak.expired());
}

TEST_CASE("manual time releases a timer only after its deadline", "[async][timer][deadline]") {
  centurion::async::manual_executor            executor;
  centurion::async::task_scope                 scope(executor);
  std::optional<centurion::async::wait_status> result;

  REQUIRE(scope.spawn(wait_for_timer(result)));
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  CHECK(executor.pending() == 1U);
  CHECK(executor.advance_by(std::chrono::milliseconds(9)) == 0U);
  CHECK_FALSE(result.has_value());
  CHECK(executor.advance_by(std::chrono::milliseconds(1)) > 0U);
  REQUIRE(result.has_value());
  CHECK(*result == centurion::async::wait_status::elapsed);
  CHECK(scope.join().completed_ == 1U);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("timer cancellation wins once and suppresses future deadline work", "[async][timer][cancellation]") {
  centurion::async::manual_executor            executor;
  centurion::async::task_scope                 scope(executor);
  std::optional<centurion::async::wait_status> result;

  REQUIRE(scope.spawn(wait_for_timer(result)));
  REQUIRE(executor.run_one());
  REQUIRE(scope.request_stop());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_until_idle() > 0U);
  REQUIRE(result.has_value());
  CHECK(*result == centurion::async::wait_status::cancelled);
  auto joined = scope.join();
  CHECK(joined.completed_ == 1U);
  CHECK(joined.failures_.empty());
  CHECK(executor.pending() == 0U);
  CHECK(executor.advance_by(std::chrono::hours(1)) == 0U);
  CHECK(joined.completed_ == 1U);
}

TEST_CASE("an already due timer still resumes through queued executor turns", "[async][timer][executor]") {
  centurion::async::manual_executor            executor;
  centurion::async::task_scope                 scope(executor);
  std::optional<centurion::async::wait_status> result;

  REQUIRE(scope.spawn(wait_until_timer(executor.now(), result)));
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_one());
  CHECK_FALSE(result.has_value());
  REQUIRE(executor.run_one());
  REQUIRE(result.has_value());
  CHECK(*result == centurion::async::wait_status::elapsed);
  CHECK(scope.join().completed_ == 1U);
}

TEST_CASE("scope destruction cancels and drains a sleeping child", "[async][timer][scope][lifetime]") {
  centurion::async::manual_executor            executor;
  std::optional<centurion::async::wait_status> result;

  {
    centurion::async::task_scope scope(executor);
    REQUIRE(scope.spawn(wait_for_timer(result)));
    REQUIRE(executor.run_one());
    CHECK_FALSE(result.has_value());
    CHECK(executor.pending() == 1U);
  }

  REQUIRE(result.has_value());
  CHECK(*result == centurion::async::wait_status::cancelled);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("thread executor keeps callbacks serialized on one event-loop thread", "[async][executor][thread]") {
  centurion::async::thread_executor executor;
  constexpr auto                    work_count = 16;
  std::latch                        completed(work_count);
  std::atomic_int                   active{};
  std::atomic_int                   maximum{};
  std::mutex                        threads_mutex;
  std::vector<std::thread::id>      threads;

  for (auto index = 0; index < work_count; ++index) {
    executor.post([&] {
      const auto current = active.fetch_add(1, std::memory_order_acq_rel) + 1;
      maximum.store(std::max(maximum.load(std::memory_order_acquire), current), std::memory_order_release);
      {
        std::scoped_lock lock(threads_mutex);
        threads.push_back(std::this_thread::get_id());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      active.fetch_sub(1, std::memory_order_acq_rel);
      completed.count_down();
    });
  }
  completed.wait();

  CHECK(maximum.load() == 1);
  REQUIRE(threads.size() == static_cast<std::size_t>(work_count));
  CHECK(std::ranges::all_of(threads, [&threads](std::thread::id thread) { return thread == threads.front(); }));
  CHECK(threads.front() != std::this_thread::get_id());
}

TEST_CASE("thread executor resumes timed tasks on its event-loop thread", "[async][executor][thread][timer]") {
  centurion::async::thread_executor executor;
  centurion::async::task_scope      scope(executor);
  std::array<std::thread::id, 2>    threads;
  auto                              status = centurion::async::wait_status::cancelled;

  REQUIRE(scope.spawn(record_threaded_timer(threads, status)));
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(status == centurion::async::wait_status::elapsed);
  CHECK(threads[0] == threads[1]);
  CHECK(threads[0] != std::this_thread::get_id());
}

TEST_CASE("thread executor wakes a cancelled long timer for scope drain", "[async][executor][thread][cancellation]") {
  centurion::async::thread_executor executor;
  centurion::async::task_scope      scope(executor);
  auto                              status = centurion::async::wait_status::elapsed;

  REQUIRE(scope.spawn(wait_for_cancellation(status)));
  REQUIRE(scope.request_stop());
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(status == centurion::async::wait_status::cancelled);
  CHECK(executor.pending() == 0U);
}

TEST_CASE("libuv executor serializes callbacks on its loop thread", "[async][executor][libuv][thread]") {
  centurion::async::io_executor executor;
  constexpr auto                work_count = 16;
  std::latch                    completed(work_count);
  std::atomic_int               active{};
  std::atomic_int               maximum{};
  std::atomic_bool              all_on_loop{true};
  std::mutex                    threads_mutex;
  std::vector<std::thread::id>  threads;

  for (auto index = 0; index < work_count; ++index) {
    REQUIRE(executor.try_post([&] {
      all_on_loop.store(all_on_loop.load(std::memory_order_acquire) && executor.on_loop_thread(), std::memory_order_release);
      const auto current = active.fetch_add(1, std::memory_order_acq_rel) + 1;
      maximum.store(std::max(maximum.load(std::memory_order_acquire), current), std::memory_order_release);
      {
        std::scoped_lock lock(threads_mutex);
        threads.push_back(std::this_thread::get_id());
      }
      active.fetch_sub(1, std::memory_order_acq_rel);
      completed.count_down();
    }) == centurion::async::schedule_status::accepted);
  }
  completed.wait();

  CHECK(maximum.load() == 1);
  CHECK(all_on_loop.load());
  REQUIRE(threads.size() == static_cast<std::size_t>(work_count));
  CHECK(std::ranges::all_of(threads, [&threads](std::thread::id thread) { return thread == threads.front(); }));
  CHECK(threads.front() != std::this_thread::get_id());
}

TEST_CASE("libuv executor reports saturation without leaking rejected tasks", "[async][executor][libuv][saturation]") {
  centurion::async::io_executor executor(centurion::async::io_executor_config{
      .queue_capacity_ = 1,
      .max_batch_      = 1,
  });
  std::latch                    entered(1);
  std::latch                    release(1);
  std::latch                    queued_completed(1);
  REQUIRE(executor.try_post([&] {
    entered.count_down();
    release.wait();
  }) == centurion::async::schedule_status::accepted);
  entered.wait();
  REQUIRE(executor.try_post([&] { queued_completed.count_down(); }) == centurion::async::schedule_status::accepted);
  CHECK(executor.try_post([] {}) == centurion::async::schedule_status::saturated);

  auto retained = std::make_shared<int>(42);
  auto weak     = std::weak_ptr<int>(retained);
  {
    centurion::async::task_scope scope(executor);
    auto                         rejected = retain_parameter(retained);
    retained.reset();
    CHECK_FALSE(scope.spawn(std::move(rejected)));
    CHECK(scope.active() == 0U);
  }
  CHECK(weak.expired());
  release.count_down();
  queued_completed.wait();
}

TEST_CASE("blocking executor bounds admission and drains accepted work", "[async][executor][blocking][saturation]") {
  std::latch entered(1);
  std::latch release(1);
  std::latch drained(1);
  {
    centurion::async::blocking_executor executor(centurion::async::blocking_executor_config{
        .worker_count_   = 1,
        .queue_capacity_ = 1,
    });
    REQUIRE(executor.try_post([&] {
      entered.count_down();
      release.wait();
    }) == centurion::async::schedule_status::accepted);
    entered.wait();
    REQUIRE(executor.try_post([&] { drained.count_down(); }) == centurion::async::schedule_status::accepted);
    CHECK(executor.try_post([] {}) == centurion::async::schedule_status::saturated);
    CHECK(executor.pending() == 1U);
    release.count_down();
  }
  CHECK(drained.try_wait());
}

TEST_CASE("blocking executor preserves FIFO admission on a fixed worker", "[async][executor][blocking][fifo]") {
  std::latch                   entered(1);
  std::latch                   release(1);
  std::latch                   completed(3);
  std::mutex                   observations_mutex;
  std::vector<int>             order;
  std::vector<std::thread::id> threads;

  {
    centurion::async::blocking_executor executor(centurion::async::blocking_executor_config{
        .worker_count_   = 1,
        .queue_capacity_ = 3,
    });
    REQUIRE(executor.try_post([&] {
      entered.count_down();
      release.wait();
      std::scoped_lock lock(observations_mutex);
      order.push_back(1);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::async::schedule_status::accepted);
    entered.wait();
    REQUIRE(executor.try_post([&] {
      std::scoped_lock lock(observations_mutex);
      order.push_back(2);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::async::schedule_status::accepted);
    REQUIRE(executor.try_post([&] {
      std::scoped_lock lock(observations_mutex);
      order.push_back(3);
      threads.push_back(std::this_thread::get_id());
      completed.count_down();
    }) == centurion::async::schedule_status::accepted);
    release.count_down();
  }

  REQUIRE(completed.try_wait());
  CHECK(order == std::vector{1, 2, 3});
  REQUIRE(threads.size() == 3U);
  CHECK(std::ranges::all_of(threads, [&threads](std::thread::id thread) { return thread == threads.front(); }));
}

TEST_CASE("libuv executor resumes and cancels timers through structured scopes", "[async][executor][libuv][timer]") {
  SECTION("elapsed") {
    centurion::async::io_executor  executor;
    centurion::async::task_scope   scope(executor);
    std::array<std::thread::id, 2> threads;
    auto                           status = centurion::async::wait_status::cancelled;
    REQUIRE(scope.spawn(record_threaded_timer(threads, status)));
    CHECK(scope.join().failures_.empty());
    CHECK(status == centurion::async::wait_status::elapsed);
    CHECK(threads[0] == threads[1]);
  }

  SECTION("cancelled") {
    centurion::async::io_executor executor;
    centurion::async::task_scope  scope(executor);
    auto                          status = centurion::async::wait_status::elapsed;
    REQUIRE(scope.spawn(wait_for_cancellation(status)));
    REQUIRE(scope.request_stop());
    CHECK(scope.join().failures_.empty());
    CHECK(status == centurion::async::wait_status::cancelled);
    CHECK(executor.pending() == 0U);
  }
}

namespace {

auto offload_value(std::optional<int>& result, std::thread::id& resumed_on, std::thread::id& worked_on)
    -> centurion::async::task<void> {
  result     = co_await centurion::async::offload([&worked_on] {
    worked_on = std::this_thread::get_id();
    return 42;
  });
  resumed_on = std::this_thread::get_id();
}

auto offload_failure(bool& caught) -> centurion::async::task<void> {
  try {
    static_cast<void>(co_await centurion::async::offload([]() -> int { throw std::runtime_error("work failed"); }));
  } catch (const std::runtime_error&) {
    caught = true;
  }
}

} // namespace

TEST_CASE("offloaded work runs on its own thread and resumes on the caller's executor", "[async][offload]") {
  centurion::async::thread_executor executor;
  std::thread::id                   executor_thread;
  std::latch                        known(1);
  executor.post([&] {
    executor_thread = std::this_thread::get_id();
    known.count_down();
  });
  known.wait();

  centurion::async::task_scope scope(executor);
  std::optional<int>           result;
  std::thread::id              resumed_on;
  std::thread::id              worked_on;
  REQUIRE(scope.spawn(offload_value(result, resumed_on, worked_on)));
  CHECK(scope.join().failures_.empty());
  CHECK(result == std::optional{42});
  // The work left the executor's single thread, and the continuation came back to it.
  CHECK(worked_on != executor_thread);
  CHECK(resumed_on == executor_thread);
}

TEST_CASE("an offloaded exception reaches the awaiting coroutine", "[async][offload]") {
  centurion::async::thread_executor executor;
  centurion::async::task_scope      scope(executor);
  bool                              caught = false;
  REQUIRE(scope.spawn(offload_failure(caught)));
  CHECK(scope.join().failures_.empty());
  CHECK(caught);
}
