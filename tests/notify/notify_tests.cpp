#include <catch2/catch_test_macros.hpp>

import centurion.notify;
import std;

// ---------------------------------------------------------------------------
// Scenario 1497 — publish with no subscribers does not crash or hang.
// ---------------------------------------------------------------------------
TEST_CASE("publish with no subscribers does not crash or hang", "[notify][publish]") {
  centurion::notify::run_notifier notifier;

  // Forward and repeated publishes should be silent no-ops.
  notifier.publish("run-aaa", 1U);
  notifier.publish("run-aaa", 2U);
  // Out-of-order hint: HWM stays at 2, no crash.
  notifier.publish("run-aaa", 1U);
  // Publish to a second run: no cross-run contamination.
  notifier.publish("run-bbb", 5U);
  // HWM for run-aaa must still be 2 (not regressed by run-bbb or the late 1).
  std::stop_source ss;
  auto             hwm = notifier.wait("run-aaa", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == 2U);
}

// ---------------------------------------------------------------------------
// Scenario 1498 — coalescing: wait() returns the high-water mark, not an
// intermediate sequence.
// ---------------------------------------------------------------------------
TEST_CASE("wait returns the coalesced high-water mark not an intermediate value", "[notify][wait][coalescing]") {
  centurion::notify::run_notifier notifier;

  // Publish 50 hints before any waiter is registered.
  for (std::uint64_t i = 1U; i <= 50U; ++i) {
    notifier.publish("run-coal", i);
  }

  // A waiter asking "after sequence 0" observes 50 directly; no intermediate
  // values are delivered.
  std::stop_source ss;
  auto             hwm = notifier.wait("run-coal", 0U, ss.get_token());
  REQUIRE(hwm.has_value());
  CHECK(*hwm == 50U);

  // A waiter asking "after sequence 50" must block (the HWM is already 50).
  // Cancel it and verify the return is nullopt.
  std::stop_source cancel;
  auto             future = std::async(std::launch::async, [&] {
    return notifier.wait("run-coal", 50U, cancel.get_token());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  cancel.request_stop();
  auto blocked = future.get();
  CHECK_FALSE(blocked.has_value());
}

// ---------------------------------------------------------------------------
// quiesce behaviour (supports scenario 1500 — hint during shutdown).
// ---------------------------------------------------------------------------
TEST_CASE("quiesce wakes blocked waiters and causes new waits to return cancelled", "[notify][quiesce]") {
  centurion::notify::run_notifier notifier;
  std::stop_source                ss;

  // Start a background thread that will block on a hint that never arrives.
  auto future = std::async(std::launch::async, [&] {
    return notifier.wait("run-q", 0U, ss.get_token());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  // Quiescing must unblock the waiter and return nullopt.
  notifier.quiesce();
  auto result = future.get();
  CHECK_FALSE(result.has_value());

  // New wait calls after quiesce must return nullopt immediately.
  auto immediate = notifier.wait("run-q", 0U, ss.get_token());
  CHECK_FALSE(immediate.has_value());

  // Publish after quiesce is a no-op and must not crash.
  notifier.publish("run-q", 1U);
  auto post_quiesce = notifier.wait("run-q", 0U, ss.get_token());
  CHECK_FALSE(post_quiesce.has_value());
}

// ---------------------------------------------------------------------------
// Scenario 1499 — unsubscribe racing with publish is sanitizer-clean and the
// callback never fires after registration destruction has completed.
// ---------------------------------------------------------------------------
TEST_CASE("unsubscribe concurrently with publish is sanitizer-clean", "[notify][unsubscribe][race]") {
  centurion::notify::run_notifier notifier;

  // destruction_complete is set to true immediately after the registration
  // destructor returns.  If a callback invocation observes it as true, that
  // invocation happened after destruction — a use-after-free hazard.
  std::atomic<bool> destruction_complete{false};
  std::atomic<bool> callback_fired_after_destruction{false};

  auto reg = notifier.subscribe([&](std::string_view, std::uint64_t) {
    if (destruction_complete.load(std::memory_order_acquire)) {
      callback_fired_after_destruction.store(true, std::memory_order_release);
    }
  });

  // Background thread publishes 500 hints while the main thread destroys the
  // registration.  Both operations are mutex-protected inside run_notifier so
  // there must be no data race; TSan/ASan must report clean.
  std::atomic<bool> start_flag{false};
  auto              publisher = std::thread([&] {
    while (!start_flag.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (std::uint64_t i = 1U; i <= 500U; ++i) {
      notifier.publish("run-race", i);
    }
  });

  start_flag.store(true, std::memory_order_release);
  // Move-assign an empty registration, destructing the live one.  The
  // in-flight guard ensures this blocks until any concurrent callback
  // invocation finishes before remove_global() returns.
  reg = centurion::notify::registration{};
  // No callback can fire for this subscription after this point.
  destruction_complete.store(true, std::memory_order_release);

  publisher.join();

  // Assert the invariant directly: no callback fired after destruction.
  CHECK_FALSE(callback_fired_after_destruction.load(std::memory_order_acquire));
}

// ---------------------------------------------------------------------------
// R2 — tracked_runs() stays zero when only a global subscriber is registered;
// exactly one run is tracked (and pruned) when subscribe_run() is active.
// ---------------------------------------------------------------------------
TEST_CASE("tracked_runs stays zero with only global subscribers", "[notify][hwm][bounded]") {
  centurion::notify::run_notifier notifier;

  // Register a global subscriber only — no per-run subscriptions, no waiters.
  std::atomic<std::size_t> call_count{0};
  auto                     global_reg = notifier.subscribe([&](std::string_view, std::uint64_t) {
    call_count.fetch_add(1, std::memory_order_relaxed);
  });

  // Publish for many distinct runs.  Under the production-path fix, none of
  // these should insert an entry into the HWM table.
  for (std::uint64_t i = 1U; i <= 100U; ++i) {
    notifier.publish(std::format("run-bounded-{}", i), i);
  }

  // The global subscriber must have received every hint.
  CHECK(call_count.load(std::memory_order_acquire) == 100U);

  // No HWM entries must have been created: the table must remain empty.
  CHECK(notifier.tracked_runs() == 0U);

  // Quiescing must also leave the table empty (nothing to clear).
  notifier.quiesce();
  CHECK(notifier.tracked_runs() == 0U);
}

TEST_CASE("tracked_runs is exactly one while subscribe_run is active and pruned on unsubscribe",
          "[notify][hwm][bounded]") {
  centurion::notify::run_notifier notifier;

  // No subscriptions initially — nothing tracked.
  CHECK(notifier.tracked_runs() == 0U);

  // A per-run subscription causes exactly that run to be tracked once a hint
  // arrives.
  {
    auto run_reg = notifier.subscribe_run("run-tracked", [](std::string_view, std::uint64_t) {});
    notifier.publish("run-tracked", 1U);
    CHECK(notifier.tracked_runs() == 1U);

    // A different run published with only global-style interest must not add
    // a second entry.
    notifier.publish("run-other", 99U);
    CHECK(notifier.tracked_runs() == 1U);

    // Destroying the per-run registration prunes the HWM entry.
  }
  CHECK(notifier.tracked_runs() == 0U);
}

// ---------------------------------------------------------------------------
// Global subscriber receives hints for all runs; per-run subscriber only sees
// its own run.
// ---------------------------------------------------------------------------
TEST_CASE("global subscribe receives all hints; subscribe_run filters by run", "[notify][subscribe]") {
  centurion::notify::run_notifier notifier;

  std::vector<std::pair<std::string, std::uint64_t>> global_calls;
  std::vector<std::pair<std::string, std::uint64_t>> per_run_calls;

  auto global_reg = notifier.subscribe([&](std::string_view run_id, std::uint64_t seq) {
    global_calls.emplace_back(std::string(run_id), seq);
  });
  auto run_reg = notifier.subscribe_run("run-x", [&](std::string_view run_id, std::uint64_t seq) {
    per_run_calls.emplace_back(std::string(run_id), seq);
  });

  notifier.publish("run-x", 1U);
  notifier.publish("run-y", 2U);

  // Global subscriber sees both.
  REQUIRE(global_calls.size() == 2U);
  CHECK(global_calls[0].first == "run-x");
  CHECK(global_calls[0].second == 1U);
  CHECK(global_calls[1].first == "run-y");
  CHECK(global_calls[1].second == 2U);

  // Per-run subscriber sees only run-x.
  REQUIRE(per_run_calls.size() == 1U);
  CHECK(per_run_calls[0].first == "run-x");
  CHECK(per_run_calls[0].second == 1U);

  // After the per-run registration is released, further publishes to run-x
  // are no longer forwarded to it.
  run_reg = centurion::notify::registration{};
  notifier.publish("run-x", 3U);
  CHECK(per_run_calls.size() == 1U); // unchanged
  CHECK(global_calls.size() == 3U);  // global still fires
}
