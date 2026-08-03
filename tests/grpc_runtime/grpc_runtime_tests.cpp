/**
 * @file
 * @brief Verifies structured ownership of gRPC completion operations.
 *
 * The scenario exercises admission, executor resumption, cancellation, duplicate completions, queue shutdown, and
 * destruction races in `centurion.daemon.grpc_runtime`.
 */

// Scenario 1963 — "Happy path: gRPC runtime obeys existing structured
// concurrency" (task 5290, ADR-0032 "gRPC completion and shutdown ownership").
//
// The harness drives the completion adapter with real gRPC completion-queue
// events produced by grpc::Alarm — no listener, no service handler — and
// proves the adapter's contract:
//
//   * completion records cross into the bounded adapter and resume RPC
//     coroutines only through the libuv I/O executor, never inline on the
//     completion-queue drain thread;
//   * every RPC coroutine is owned by the adapter's one structured scope and
//     is drained at shutdown;
//   * shutdown performs stop-admission -> request-cancellation -> drain within
//     the deadline -> fence late producers -> join the queue drain thread,
//     all before the I/O executor is destroyed (destruction order below);
//   * completion overload and late completion are classified, bounded failure
//     paths, and exactly one terminal outcome is ever published per record.
//
// The adapter holds no store, writer-queue, or filesystem dependency — its
// configuration accepts only the I/O executor — so it cannot create a second
// store writer by construction (SQLite mutations stay on the daemon's
// serialized writer queue, which this harness never touches).

#include "grpc_cq_pump.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <functional>
#include <grpcpp/alarm.h>
#include <grpcpp/completion_queue.h>
#include <memory>
#include <stop_token>
#include <thread>
#include <utility>

import centurion.async;
import centurion.daemon.grpc_runtime;

namespace {

namespace casync = centurion::async;
namespace grt    = centurion::daemon;

auto eventually(const std::function<bool()>& predicate) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

// The full runtime topology under test. Destruction order (reverse of
// declaration) is the ADR-0032 ordering: the pump (queue + drain thread) and
// the adapter go down before the I/O executor, and the destructor runs the
// adapter's shutdown first so the poller-join hook still has a live pump.
struct runtime_stack {
  casync::io_executor                      io_;
  std::unique_ptr<grt::completion_adapter> adapter_;
  std::unique_ptr<grt::grpc_cq_pump>       pump_;

  explicit runtime_stack(std::size_t max_inflight = 64) {
    auto adapter = grt::completion_adapter::create({.io_executor_ = &io_, .max_inflight_ = max_inflight});
    REQUIRE(adapter.has_value());
    adapter_  = std::move(*adapter);
    auto pump = grt::grpc_cq_pump::create([this](void* tag, bool delivered_ok) { adapter_->deliver(tag, delivered_ok); });
    REQUIRE(pump.has_value());
    pump_ = std::move(*pump);
    adapter_->attach_poller_join([this] { pump_->shutdown_and_join(); });
  }

  ~runtime_stack() {
    adapter_->shutdown(std::chrono::steady_clock::duration::zero());
  }

  runtime_stack(const runtime_stack&)                    = delete;
  auto operator=(const runtime_stack&) -> runtime_stack& = delete;

  auto queue() noexcept -> ::grpc::CompletionQueue* {
    return static_cast<::grpc::CompletionQueue*>(pump_->native_queue_handle());
  }
};

// One RPC coroutine driving `op_count` sequential completion operations, each
// backed by an immediately expiring alarm. Records whether any resumption ever
// happened off the I/O loop thread.
auto run_operations(grt::completion_adapter& adapter, ::grpc::CompletionQueue* queue, casync::io_executor& io,
                    std::size_t op_count, std::atomic<std::size_t>& succeeded, std::atomic<bool>& resumed_off_loop)
    -> casync::task<void> {
  for (std::size_t index = 0; index < op_count; ++index) {
    auto operation = adapter.begin_operation();
    if (!operation) {
      co_return;
    }
    ::grpc::Alarm alarm;
    alarm.Set(queue, std::chrono::system_clock::now(), operation->tag());
    const auto outcome = co_await operation->wait();
    if (!io.on_loop_thread()) {
      resumed_off_loop.store(true);
    }
    if (outcome == grt::completion_outcome::succeeded) {
      succeeded.fetch_add(1);
    }
  }
}

// One RPC coroutine whose operation has a short deadline racing a far-future
// alarm; the alarm is then cancelled so gRPC delivers the tag late.
auto deadline_operation(grt::completion_adapter& adapter, ::grpc::CompletionQueue* queue, std::atomic<int>& observed)
    -> casync::task<void> {
  auto operation = adapter.begin_operation();
  if (!operation) {
    co_return;
  }
  ::grpc::Alarm alarm;
  alarm.Set(queue, std::chrono::system_clock::now() + std::chrono::seconds(30), operation->tag());
  const auto outcome = co_await operation->wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(20));
  observed.store(static_cast<int>(outcome));
  alarm.Cancel();
}

// One RPC coroutine blocked on a far-future alarm; only structured
// cancellation (requested by shutdown) can resume it within the drain window.
auto blocked_operation(grt::completion_adapter& adapter, ::grpc::CompletionQueue* queue, std::atomic<int>& observed)
    -> casync::task<void> {
  auto operation = adapter.begin_operation();
  if (!operation) {
    co_return;
  }
  ::grpc::Alarm alarm;
  alarm.Set(queue, std::chrono::system_clock::now() + std::chrono::seconds(30), operation->tag());
  observed.store(static_cast<int>(co_await operation->wait()));
}

// One RPC coroutine awaiting an operation whose tag is never handed to gRPC,
// with cancellation explicitly disabled: only the shutdown fence can finish it.
auto unfenceable_operation(grt::completion_adapter& adapter, std::atomic<int>& observed) -> casync::task<void> {
  auto operation = adapter.begin_operation();
  if (!operation) {
    co_return;
  }
  observed.store(static_cast<int>(co_await operation->wait(std::stop_token{})));
}

} // namespace

TEST_CASE("completion operations resume through the structured io-executor scope", "[grpc][runtime]") {
  runtime_stack            runtime;
  std::atomic<std::size_t> succeeded{0};
  std::atomic<bool>        resumed_off_loop{false};
  constexpr std::size_t    rpc_count   = 4;
  constexpr std::size_t    ops_per_rpc = 3;

  for (std::size_t index = 0; index < rpc_count; ++index) {
    REQUIRE(runtime.adapter_->spawn_rpc(
        run_operations(*runtime.adapter_, runtime.queue(), runtime.io_, ops_per_rpc, succeeded, resumed_off_loop)));
  }
  REQUIRE(eventually([&] { return succeeded.load() == rpc_count * ops_per_rpc; }));

  const auto report = runtime.adapter_->shutdown(std::chrono::seconds(1));
  REQUIRE_FALSE(resumed_off_loop.load());
  REQUIRE(report.drained_within_deadline_);
  REQUIRE(report.completed_rpcs_ == rpc_count);
  REQUIRE(report.failed_rpcs_ == 0);
  REQUIRE(report.fenced_records_ == 0);
  REQUIRE(report.late_completions_ == 0);
  REQUIRE(report.overload_rejections_ == 0);
  REQUIRE(runtime.adapter_->inflight() == 0);
}

TEST_CASE("bounded admission classifies completion overload and the fence covers unstarted records", "[grpc][runtime]") {
  runtime_stack runtime(2);

  auto first = runtime.adapter_->begin_operation();
  REQUIRE(first.has_value());
  auto second = runtime.adapter_->begin_operation();
  REQUIRE(second.has_value());

  auto third = runtime.adapter_->begin_operation();
  REQUIRE_FALSE(third.has_value());
  REQUIRE(third.error() == grt::admission_error::saturated);
  REQUIRE(runtime.adapter_->overload_rejections() == 1);

  // Delivering the admitted records frees bounded capacity again.
  ::grpc::Alarm first_alarm;
  ::grpc::Alarm second_alarm;
  first_alarm.Set(runtime.queue(), std::chrono::system_clock::now(), first->tag());
  second_alarm.Set(runtime.queue(), std::chrono::system_clock::now(), second->tag());
  REQUIRE(eventually([&] { return runtime.adapter_->inflight() == 0; }));

  // A record admitted but never started with gRPC is finalized by the fence.
  auto unstarted = runtime.adapter_->begin_operation();
  REQUIRE(unstarted.has_value());

  const auto report = runtime.adapter_->shutdown(std::chrono::milliseconds(100));
  REQUIRE(report.overload_rejections_ == 1);
  REQUIRE(report.fenced_records_ == 1);
  REQUIRE(report.late_completions_ == 0);
}

TEST_CASE("per-operation deadlines win the race and gRPC delivery is classified late", "[grpc][runtime]") {
  runtime_stack    runtime;
  std::atomic<int> observed{-1};

  REQUIRE(runtime.adapter_->spawn_rpc(deadline_operation(*runtime.adapter_, runtime.queue(), observed)));
  REQUIRE(eventually([&] { return observed.load() == static_cast<int>(grt::completion_outcome::deadline_expired); }));
  REQUIRE(eventually([&] { return runtime.adapter_->late_completions() == 1; }));

  const auto report = runtime.adapter_->shutdown(std::chrono::seconds(1));
  REQUIRE(report.drained_within_deadline_);
  REQUIRE(report.completed_rpcs_ == 1);
  REQUIRE(report.late_completions_ == 1);
  REQUIRE(report.fenced_records_ == 0);
}

TEST_CASE("shutdown stops admission, cancels, drains, fences, and joins the queue drain thread", "[grpc][runtime]") {
  runtime_stack    runtime;
  std::atomic<int> observed{-1};

  REQUIRE(runtime.adapter_->spawn_rpc(blocked_operation(*runtime.adapter_, runtime.queue(), observed)));
  REQUIRE(eventually([&] { return runtime.adapter_->inflight() == 1; }));

  const auto report = runtime.adapter_->shutdown(std::chrono::milliseconds(500));
  REQUIRE(observed.load() == static_cast<int>(grt::completion_outcome::cancelled));
  REQUIRE(report.drained_within_deadline_);
  REQUIRE(report.completed_rpcs_ == 1);
  REQUIRE(report.failed_rpcs_ == 0);
  // The far-future alarm was cancelled when the coroutine frame was destroyed;
  // the queue drained its tag during the poller join, after the terminal
  // `cancelled` result had been published, so exactly one late completion is
  // classified and no second terminal result exists.
  REQUIRE(report.late_completions_ == 1);

  auto refused = runtime.adapter_->begin_operation();
  REQUIRE_FALSE(refused.has_value());
  REQUIRE(refused.error() == grt::admission_error::stopped);
  REQUIRE_FALSE(runtime.adapter_->spawn_rpc(unfenceable_operation(*runtime.adapter_, observed)));
}

TEST_CASE("the shutdown fence finalizes producers the drain deadline could not reach", "[grpc][runtime]") {
  runtime_stack    runtime;
  std::atomic<int> observed{-1};

  REQUIRE(runtime.adapter_->spawn_rpc(unfenceable_operation(*runtime.adapter_, observed)));
  REQUIRE(eventually([&] { return runtime.adapter_->inflight() == 1; }));

  const auto report = runtime.adapter_->shutdown(std::chrono::milliseconds(50));
  REQUIRE_FALSE(report.drained_within_deadline_);
  REQUIRE(report.fenced_records_ == 1);
  REQUIRE(observed.load() == static_cast<int>(grt::completion_outcome::fenced));
  // The fenced coroutine still completed inside the structured scope.
  REQUIRE(report.completed_rpcs_ == 1);
  REQUIRE(report.failed_rpcs_ == 0);
}
