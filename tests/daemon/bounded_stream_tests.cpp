#include <catch2/catch_test_macros.hpp>

import centurion.daemon.bounded_stream;
import std;

namespace {

using centurion::daemon::bounded_replay_stream;
using centurion::daemon::bounded_stream_limits;
using centurion::daemon::make_stream_error;
using centurion::daemon::make_stream_overflow_error;
using centurion::daemon::stream_cursor;
using centurion::daemon::stream_error;
using centurion::daemon::stream_error_code;
using centurion::daemon::stream_overflow;
using centurion::daemon::stream_overflow_kind;
using centurion::daemon::stream_record_kind;

struct test_item {
  stream_cursor cursor_{};
  std::string   payload_;
  bool          terminal_{};
};

class fake_source {
  struct lease {
    fake_source* source_;

    ~lease() {
      std::scoped_lock lock(source_->mutex_);
      source_->callback_ = {};
    }
  };

  mutable std::mutex                              mutex_;
  std::condition_variable                         subscribed_condition_;
  std::vector<test_item>                          items_;
  bounded_replay_stream<test_item>::hint_callback callback_;
  std::function<void()>                           capture_hook_;
  std::function<void(stream_cursor)>              before_replay_;
  std::size_t                                     completion_queries_{};

public:
  auto append(test_item item) -> void {
    bounded_replay_stream<test_item>::hint_callback callback;
    stream_cursor                                   cursor{};
    {
      std::scoped_lock lock(mutex_);
      cursor = item.cursor_;
      items_.push_back(std::move(item));
      callback = callback_;
    }
    if (callback) {
      callback(cursor);
    }
  }

  /**
   * Fire a hint for the given cursor without appending an item. Used to
   * simulate a hint cursor space coarser than the replay filter (e.g. a global
   * sequence domain hint for a commit that contains no entry relevant to this
   * subscriber).
   */
  auto fire_hint(stream_cursor cursor) -> void {
    bounded_replay_stream<test_item>::hint_callback callback;
    {
      std::scoped_lock lock(mutex_);
      callback = callback_;
    }
    if (callback) {
      callback(cursor);
    }
  }

  auto set_capture_hook(std::function<void()> hook) -> void {
    std::scoped_lock lock(mutex_);
    capture_hook_ = std::move(hook);
  }

  auto set_before_replay(std::function<void(stream_cursor)> hook) -> void {
    std::scoped_lock lock(mutex_);
    before_replay_ = std::move(hook);
  }

  auto subscribe(bounded_replay_stream<test_item>::hint_callback callback)
      -> std::expected<bounded_replay_stream<test_item>::subscription, stream_error> {
    std::scoped_lock lock(mutex_);
    callback_ = std::move(callback);
    subscribed_condition_.notify_all();
    return std::static_pointer_cast<void>(std::make_shared<lease>(this));
  }

  auto wait_until_subscribed() -> void {
    std::unique_lock lock(mutex_);
    subscribed_condition_.wait(lock, [&] { return static_cast<bool>(callback_); });
  }

  auto high_water() -> std::expected<stream_cursor, stream_error> {
    std::function<void()> hook;
    stream_cursor         captured{};
    {
      std::scoped_lock lock(mutex_);
      if (!callback_) {
        return std::unexpected(make_stream_error(stream_error_code::source_failure, "capture occurred before subscription"));
      }
      captured = items_.empty() ? 0U : items_.back().cursor_;
      hook     = capture_hook_;
    }
    if (hook) {
      hook();
    }
    return captured;
  }

  /**
   * Mirrors the daemon's terminal projection read: the source can never advance
   * past `delivered` once a terminal item at or before it has committed.
   */
  auto complete(stream_cursor delivered) -> bool {
    std::scoped_lock lock(mutex_);
    ++completion_queries_;
    return std::ranges::any_of(items_, [&](const test_item& item) { return item.terminal_ && item.cursor_ <= delivered; });
  }

  [[nodiscard]] auto completion_queries() const -> std::size_t {
    std::scoped_lock lock(mutex_);
    return completion_queries_;
  }

  auto replay(stream_cursor after, stream_cursor through, std::size_t maximum_items)
      -> std::expected<std::vector<test_item>, stream_error> {
    std::function<void(stream_cursor)> hook;
    {
      std::scoped_lock lock(mutex_);
      hook = before_replay_;
    }
    if (hook) {
      hook(after);
    }

    std::vector<test_item> result;
    std::scoped_lock       lock(mutex_);
    for (const auto& item : items_) {
      if (item.cursor_ > after && item.cursor_ <= through) {
        result.push_back(item);
        if (result.size() == maximum_items) {
          break;
        }
      }
    }
    return result;
  }
};

auto make_stream(fake_source& source, bounded_stream_limits limits = {}) -> bounded_replay_stream<test_item> {
  return bounded_replay_stream<test_item>(
      limits, [&](auto callback) { return source.subscribe(std::move(callback)); }, [&] { return source.high_water(); },
      [&](auto after, auto through, auto maximum) { return source.replay(after, through, maximum); },
      [](const test_item& item) { return item.cursor_; }, [](const test_item& item) { return item.payload_.size(); },
      [](const test_item& item) { return item.terminal_; }, [&](stream_cursor delivered) { return source.complete(delivered); });
}

} // namespace

TEST_CASE("bounded stream subscribes before replay and closes the captured high-water race", "[daemon][stream][replay][race]") {
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.set_capture_hook([&] { source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true}); });
  auto stream = make_stream(source);

  std::vector<stream_cursor> delivered;
  std::stop_source           stop;
  auto                       result = stream.run(
      0U,
      [&](const auto& record) {
        REQUIRE(record.kind_ == stream_record_kind::item);
        delivered.push_back(record.cursor_);
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + std::chrono::seconds(2));

  REQUIRE(result.has_value());
  REQUIRE(delivered.size() == 2U);
  CHECK(delivered == std::vector<stream_cursor>{1U, 2U});
}

TEST_CASE("bounded stream closes immediately when resumed at an already-terminal source", "[daemon][stream][terminal][resume]") {
  using namespace std::chrono_literals;

  // A caller that resumes at the terminal item's cursor has nothing left to
  // receive, and no future commit will ever raise the hinted high-water mark or
  // wake the subscription. Without an already-complete signal the stream idles
  // to its deadline and reports `deadline_exceeded` for a clean close, so the
  // deadline here is far longer than the assertion window: a regression shows up
  // as a multi-second run plus the wrong status, never as a flake.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true});
  auto stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 30s});

  std::size_t      records{};
  std::stop_source stop;
  const auto       started_at = std::chrono::steady_clock::now();
  auto             result     = stream.run(
      2U,
      [&](const auto&) {
        ++records;
        return true;
      },
      stop.get_token(), started_at + 30s);
  const auto elapsed = std::chrono::steady_clock::now() - started_at;

  REQUIRE(result.has_value());
  CHECK(records == 0U);
  CHECK(elapsed < 2s);
  CHECK(source.completion_queries() >= 1U);
}

TEST_CASE("bounded stream keeps following a source that is not yet complete", "[daemon][stream][terminal][resume]") {
  using namespace std::chrono_literals;

  // The completion query must not short-circuit a live stream: with no terminal
  // item committed the adapter has to keep waiting and then deliver the item
  // that arrives after the resume cursor.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  auto stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 5ms});

  std::vector<stream_cursor> item_cursors;
  std::stop_source           stop;
  std::jthread               committer([&](std::stop_token) {
    source.wait_until_subscribed();
    std::this_thread::sleep_for(20ms);
    source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true});
  });

  auto result = stream.run(
      1U,
      [&](const auto& record) {
        if (record.kind_ == stream_record_kind::item) {
          item_cursors.push_back(record.cursor_);
        }
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 5s);
  committer.join();

  REQUIRE(result.has_value());
  CHECK(item_cursors == std::vector<stream_cursor>{2U});
}

TEST_CASE("bounded stream emits cursor-stable keepalives until its deadline", "[daemon][stream][keepalive][deadline]") {
  using namespace std::chrono_literals;
  fake_source source;
  auto        stream = make_stream(
      source, {.maximum_queued_items_ = 2U, .maximum_queued_bytes_ = 16U, .replay_batch_items_ = 2U, .keepalive_interval_ = 5ms});

  std::size_t      keepalives{};
  std::stop_source stop;
  auto             result = stream.run(
      0U,
      [&](const auto& record) {
        REQUIRE(record.kind_ == stream_record_kind::keepalive);
        CHECK(record.cursor_ == 0U);
        CHECK_FALSE(record.item_.has_value());
        ++keepalives;
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 35ms);

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == stream_error_code::deadline_exceeded);
  CHECK(result.error().last_committed_cursor_ == 0U);
  CHECK(keepalives >= 2U);
}

TEST_CASE("keepalives carry the last durable cursor without advancing it", "[daemon][stream][keepalive][cursor]") {
  using namespace std::chrono_literals;

  // The zero-cursor keepalive case cannot distinguish "carries the last durable
  // cursor" from "carries a default-constructed cursor", and it cannot observe an
  // advance at all. Deliver a durable item first, then go idle: every subsequent
  // keepalive must repeat that item's cursor, carry no domain item, and leave the
  // terminating failure's last-safe cursor on the item -- not past it.
  fake_source source;
  source.append({.cursor_ = 7U, .payload_ = "seven"});
  auto stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 5ms});

  std::vector<stream_cursor> item_cursors;
  std::vector<stream_cursor> keepalive_cursors;
  std::stop_source           stop;
  auto                       result = stream.run(
      0U,
      [&](const auto& record) {
        if (record.kind_ == stream_record_kind::item) {
          CHECK(record.item_.has_value());
          item_cursors.push_back(record.cursor_);
        } else {
          CHECK_FALSE(record.item_.has_value());
          keepalive_cursors.push_back(record.cursor_);
        }
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 60ms);

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == stream_error_code::deadline_exceeded);
  CHECK(item_cursors == std::vector<stream_cursor>{7U});
  REQUIRE(keepalive_cursors.size() >= 2U);
  CHECK(std::ranges::all_of(keepalive_cursors, [](stream_cursor cursor) { return cursor == 7U; }));
  CHECK(result.error().last_committed_cursor_ == 7U);
}

TEST_CASE("slow consumer item overflow returns its last safe cursor and reconnects exactly once",
          "[daemon][stream][overflow][reconnect]") {
  using namespace std::chrono_literals;
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.append({.cursor_ = 2U, .payload_ = "two"});
  source.append({.cursor_ = 3U, .payload_ = "three", .terminal_ = true});

  std::latch            first_delivery_started(1);
  std::binary_semaphore producer_gate(0);
  std::binary_semaphore release_first_delivery(0);
  source.set_before_replay([&](stream_cursor after) {
    if (after == 1U) {
      producer_gate.acquire();
    }
  });
  auto constrained = make_stream(
      source, {.maximum_queued_items_ = 1U, .maximum_queued_bytes_ = 64U, .replay_batch_items_ = 1U, .keepalive_interval_ = 1s});

  std::optional<std::expected<void, stream_error>> first_result;
  std::jthread                                     first([&](std::stop_token) {
    std::stop_source stop;
    first_result = constrained.run(
        0U,
        [&](const auto& record) {
          REQUIRE(record.kind_ == stream_record_kind::item);
          REQUIRE(record.cursor_ == 1U);
          first_delivery_started.count_down();
          release_first_delivery.acquire();
          return true;
        },
        stop.get_token(), std::chrono::steady_clock::now() + 2s);
  });

  first_delivery_started.wait();
  producer_gate.release();
  std::this_thread::sleep_for(10ms);
  release_first_delivery.release();
  first.join();

  REQUIRE(first_result.has_value());
  REQUIRE_FALSE(first_result->has_value());
  const auto& overflow = first_result->error();
  CHECK(overflow.code_ == stream_error_code::resource_exhausted);
  CHECK(overflow.last_committed_cursor_ == 1U);
  REQUIRE(overflow.overflow_.has_value());
  CHECK(overflow.overflow_->kind_ == stream_overflow_kind::items);
  CHECK(overflow.overflow_->limit_ == 1U);
  CHECK(overflow.overflow_->last_committed_cursor_ == 1U);

  source.set_before_replay({});
  auto                       resumed = make_stream(source);
  std::vector<stream_cursor> replayed;
  std::stop_source           stop;
  auto                       second_result = resumed.run(
      overflow.last_committed_cursor_,
      [&](const auto& record) {
        replayed.push_back(record.cursor_);
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 2s);

  REQUIRE(second_result.has_value());
  CHECK(replayed == std::vector<stream_cursor>{2U, 3U});
}

TEST_CASE("an item larger than the byte ceiling is terminal, not resumable", "[daemon][stream][overflow][bytes]") {
  using namespace std::chrono_literals;

  // An item that exceeds the ceiling on its own cannot be queued from any queue
  // state. Reporting it as `resource_exhausted` would tell the client to
  // reconnect from the last safe cursor, where the producer re-reads the same
  // item and overflows identically -- an unbounded reconnect loop with zero
  // forward progress. It must carry its own terminal classification.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "oversized", .terminal_ = true});
  auto stream = make_stream(
      source, {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 4U, .replay_batch_items_ = 8U, .keepalive_interval_ = 1s});

  bool             delivered{};
  std::stop_source stop;
  auto             result = stream.run(
      0U,
      [&](const auto&) {
        delivered = true;
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 2s);

  REQUIRE_FALSE(result.has_value());
  CHECK_FALSE(delivered);
  CHECK(result.error().code_ == stream_error_code::item_too_large);
  CHECK(result.error().code_ != stream_error_code::resource_exhausted);
  REQUIRE(result.error().overflow_.has_value());
  CHECK(result.error().overflow_->kind_ == stream_overflow_kind::item_too_large);
  CHECK(result.error().overflow_->limit_ == 4U);
  CHECK(result.error().overflow_->attempted_ == 9U);

  // Demonstrate why the classification has to be terminal: reconnecting from the
  // reported cursor reproduces the identical failure at the identical cursor.
  auto reconnected = stream.run(
      result.error().last_committed_cursor_, [](const auto&) { return true; }, stop.get_token(),
      std::chrono::steady_clock::now() + 2s);
  REQUIRE_FALSE(reconnected.has_value());
  CHECK(reconnected.error().code_ == stream_error_code::item_too_large);
  CHECK(reconnected.error().last_committed_cursor_ == result.error().last_committed_cursor_);
}

TEST_CASE("a byte-ceiling overflow of queued items stays resumable", "[daemon][stream][overflow][bytes][reconnect]") {
  using namespace std::chrono_literals;

  // The resumable case: every individual item fits under the ceiling, and only
  // their sum while a slow consumer holds the queue exceeds it. Draining frees
  // room, so reconnecting from the reported cursor must make forward progress.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "a"});
  source.append({.cursor_ = 2U, .payload_ = "bbbb"});
  source.append({.cursor_ = 3U, .payload_ = "cc", .terminal_ = true});

  std::latch            first_delivery_started(1);
  std::binary_semaphore producer_gate(0);
  std::binary_semaphore release_first_delivery(0);
  source.set_before_replay([&](stream_cursor after) {
    if (after == 1U) {
      producer_gate.acquire();
    }
  });
  auto constrained = make_stream(
      source, {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 5U, .replay_batch_items_ = 1U, .keepalive_interval_ = 1s});

  std::optional<std::expected<void, stream_error>> first_result;
  std::jthread                                     first([&](std::stop_token) {
    std::stop_source stop;
    first_result = constrained.run(
        0U,
        [&](const auto& record) {
          REQUIRE(record.kind_ == stream_record_kind::item);
          REQUIRE(record.cursor_ == 1U);
          first_delivery_started.count_down();
          release_first_delivery.acquire();
          return true;
        },
        stop.get_token(), std::chrono::steady_clock::now() + 2s);
  });

  first_delivery_started.wait();
  producer_gate.release();
  std::this_thread::sleep_for(10ms);
  release_first_delivery.release();
  first.join();

  REQUIRE(first_result.has_value());
  REQUIRE_FALSE(first_result->has_value());
  const auto& overflow = first_result->error();
  CHECK(overflow.code_ == stream_error_code::resource_exhausted);
  CHECK(overflow.last_committed_cursor_ == 1U);
  REQUIRE(overflow.overflow_.has_value());
  CHECK(overflow.overflow_->kind_ == stream_overflow_kind::bytes);
  CHECK(overflow.overflow_->limit_ == 5U);
  CHECK(overflow.overflow_->attempted_ == 6U);

  source.set_before_replay({});
  auto                       resumed = make_stream(source);
  std::vector<stream_cursor> replayed;
  std::stop_source           stop;
  auto                       second_result = resumed.run(
      overflow.last_committed_cursor_,
      [&](const auto& record) {
        replayed.push_back(record.cursor_);
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 2s);

  REQUIRE(second_result.has_value());
  CHECK(replayed == std::vector<stream_cursor>{2U, 3U});
}

TEST_CASE("bounded stream cancellation wakes an idle producer promptly", "[daemon][stream][cancel]") {
  using namespace std::chrono_literals;
  fake_source source;
  auto        stream = make_stream(source, {.keepalive_interval_ = 5s});

  std::stop_source                                 stop;
  std::optional<std::expected<void, stream_error>> result;
  std::jthread                                     worker([&](std::stop_token) {
    result = stream.run(0U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + 5s);
  });

  source.wait_until_subscribed();
  stop.request_stop();
  const auto cancelled_at = std::chrono::steady_clock::now();
  worker.join();

  REQUIRE(result.has_value());
  REQUIRE_FALSE(result->has_value());
  CHECK(result->error().code_ == stream_error_code::cancelled);
  CHECK(std::chrono::steady_clock::now() - cancelled_at < 250ms);
}

TEST_CASE("repeated cancellation races never strand an idle producer", "[daemon][stream][cancel][race]") {
  using namespace std::chrono_literals;

  // The prompt-cancellation window is narrow: a stop request that lands between
  // a waiter reading `stop_requested()` under the shared mutex and that waiter
  // blocking on the condition variable is exactly the case a bare `notify_all`
  // loses. One cancellation rarely lands there, so drive the subscribe/cancel
  // path repeatedly and vary when the stop arrives relative to subscription.
  for (std::size_t attempt = 0; attempt < 64U; ++attempt) {
    fake_source source;
    auto        stream = make_stream(
        source,
        {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 30s});

    std::stop_source                                 stop;
    std::optional<std::expected<void, stream_error>> result;
    std::jthread                                     worker([&](std::stop_token) {
      result = stream.run(0U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + 30s);
    });

    source.wait_until_subscribed();
    if ((attempt % 2U) == 0U) {
      std::this_thread::sleep_for(std::chrono::microseconds(attempt));
    }
    stop.request_stop();
    const auto cancelled_at = std::chrono::steady_clock::now();
    worker.join();

    // Both the keepalive interval and the deadline are 30s, so a lost wakeup
    // shows up unambiguously as a multi-second join rather than a flake.
    CHECK(std::chrono::steady_clock::now() - cancelled_at < 2s);
    REQUIRE(result.has_value());
    REQUIRE_FALSE(result->has_value());
    CHECK(result->error().code_ == stream_error_code::cancelled);
    CHECK(result->error().last_committed_cursor_ == 0U);
  }
}

TEST_CASE("bounded stream tolerates empty replay pages from a coarser hint source", "[daemon][stream][replay][empty-page]") {
  using namespace std::chrono_literals;

  // Simulate a hint cursor space coarser than the replay filter: the hint fires
  // at cursor 3 (as if a commit to an unrelated entity raised the shared sequence
  // domain), but this subscriber's replay view has no item in (0, 3].  The
  // adapter must NOT terminate with invalid_cursor; it must advance its scan
  // cursor to 3, wait for the next hint, and then deliver the terminal item that
  // arrives at cursor 5.
  fake_source source;
  auto        stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 5ms});

  std::vector<stream_cursor> delivered;
  std::stop_source           stop;
  std::jthread               driver([&](std::stop_token) {
    source.wait_until_subscribed();
    // Fire a hint without adding an item — replay over (0, 3] returns empty.
    source.fire_hint(3U);
    // Brief pause so the producer has time to process the empty page.
    std::this_thread::sleep_for(20ms);
    // Now append a terminal item.  The hint fires at cursor 5 and replay over
    // (3, 5] returns the item.
    source.append({.cursor_ = 5U, .payload_ = "five", .terminal_ = true});
  });

  auto result = stream.run(
      0U,
      [&](const auto& record) {
        if (record.kind_ == stream_record_kind::item) {
          delivered.push_back(record.cursor_);
        }
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 5s);
  driver.join();

  REQUIRE(result.has_value());
  CHECK(delivered == std::vector<stream_cursor>{5U});
}

TEST_CASE("stream_error code/kind pairing is enforced by construction", "[daemon][stream][error][pairing]") {
  // Compile-time guarantee: stream_error is not an aggregate, so aggregate
  // initialization syntax (e.g. stream_error{.code_ = ..., .overflow_ = ...})
  // is a compile error.  Illegal code/kind combinations are therefore not
  // constructible by any caller — including a caller that tries to pair
  // resource_exhausted with an item_too_large overflow or vice versa.
  static_assert(!std::is_aggregate_v<stream_error>,
                "stream_error must not be an aggregate: aggregate init is rejected at compile time, "
                "preventing code/kind pairings that bypass the factory invariant");

  // The private constructor is inaccessible: no external code can call it
  // directly with an arbitrary code/kind combination.
  static_assert(
      !std::is_constructible_v<stream_error, stream_error_code, std::string, stream_cursor, std::optional<stream_overflow>>,
      "stream_error's constructor is private; no public construction path takes those four arguments");

  // Runtime: verify that each factory produces the correct and only legal pairing.

  const auto no_overflow = make_stream_error(stream_error_code::cancelled, "cancelled");
  CHECK(no_overflow.code_ == stream_error_code::cancelled);
  CHECK_FALSE(no_overflow.overflow_.has_value());

  const auto no_overflow_with_cursor = make_stream_error(stream_error_code::invalid_cursor, "bad cursor", stream_cursor{42U});
  CHECK(no_overflow_with_cursor.code_ == stream_error_code::invalid_cursor);
  CHECK(no_overflow_with_cursor.last_committed_cursor_ == stream_cursor{42U});
  CHECK_FALSE(no_overflow_with_cursor.overflow_.has_value());

  const auto items_overflow = make_stream_overflow_error(stream_overflow_kind::items, "item queue exhausted", 8U, 9U);
  CHECK(items_overflow.code_ == stream_error_code::resource_exhausted);
  REQUIRE(items_overflow.overflow_.has_value());
  CHECK(items_overflow.overflow_->kind_ == stream_overflow_kind::items);
  CHECK(items_overflow.overflow_->limit_ == 8U);
  CHECK(items_overflow.overflow_->attempted_ == 9U);

  const auto bytes_overflow = make_stream_overflow_error(stream_overflow_kind::bytes, "byte queue exhausted", 256U, 300U);
  CHECK(bytes_overflow.code_ == stream_error_code::resource_exhausted);
  REQUIRE(bytes_overflow.overflow_.has_value());
  CHECK(bytes_overflow.overflow_->kind_ == stream_overflow_kind::bytes);

  const auto too_large = make_stream_overflow_error(stream_overflow_kind::item_too_large, "item too large", 256U, 512U);
  CHECK(too_large.code_ == stream_error_code::item_too_large);
  CHECK(too_large.code_ != stream_error_code::resource_exhausted);
  REQUIRE(too_large.overflow_.has_value());
  CHECK(too_large.overflow_->kind_ == stream_overflow_kind::item_too_large);
}

TEST_CASE("bounded stream rejects ahead and non-monotonic durable cursors", "[daemon][stream][cursor][validation]") {
  fake_source source;
  source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true});
  auto stream = make_stream(source);

  std::stop_source stop;
  auto             ahead = stream.run(
      3U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + std::chrono::seconds(1));
  REQUIRE_FALSE(ahead.has_value());
  CHECK(ahead.error().code_ == stream_error_code::invalid_cursor);

  fake_source malformed;
  malformed.append({.cursor_ = 1U, .payload_ = "one"});
  malformed.append({.cursor_ = 1U, .payload_ = "duplicate", .terminal_ = true});
  auto malformed_stream = make_stream(malformed);
  auto duplicate        = malformed_stream.run(
      0U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + std::chrono::seconds(1));
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code_ == stream_error_code::invalid_cursor);
}
