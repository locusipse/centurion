/**
 * @file
 * @brief Verifies bounded daemon stream ordering and completion semantics.
 *
 * The suite drives producer, consumer, cancellation, overflow, and terminal races against
 * `centurion.daemon.bounded_stream`, which underpins watches and artifact downloads.
 */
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

// Detection idiom for the stream_error encapsulation invariant. A name that is
// private (or absent) makes the requires-expression ill-formed, so the concept
// is false; a public name makes it true. This lets the pairing test assert the
// negative -- that no write path to the classification or its evidence exists --
// which a runtime check cannot express.
template <class Error>
concept writable_member_code = requires(Error& error) { error.code_; };

template <class Error>
concept writable_member_overflow = requires(Error& error) { error.overflow_; };

template <class Error>
concept writable_member_last_committed_cursor = requires(Error& error) { error.last_committed_cursor_ = stream_cursor{}; };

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

  mutable std::mutex                                   mutex_;
  std::condition_variable                              subscribed_condition_;
  std::condition_variable                              progress_condition_;
  std::vector<test_item>                               items_;
  bounded_replay_stream<test_item>::hint_callback      callback_;
  std::function<void()>                                capture_hook_;
  std::function<void(stream_cursor)>                   before_replay_;
  std::vector<std::pair<stream_cursor, stream_cursor>> served_ranges_;
  std::size_t                                          completion_queries_{};
  bool                                                 replay_only_{};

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

  /**
   * Mark this source as replay-only: once the producer has drained through the
   * captured high-water it is complete, exactly as WatchConsole's replay-only
   * follow intent reports (console_engine.cpp ~:2463-2471). The transcript has
   * no terminal item, so `complete` reports completion from this flag rather than
   * from a terminal record — the mechanism by which a Console replay-only stream
   * sets `producer_complete_`.
   */
  auto set_replay_only(bool replay_only) -> void {
    std::scoped_lock lock(mutex_);
    replay_only_ = replay_only;
  }

  /**
   * Serialized-size callback wired into every stream built by `make_stream`.
   *
   * This deliberately carries no sequencing hook. The adapter measures an item
   * *before* it takes the shared-state lock, so measurement is not a usable
   * fence for the admit-or-reject decision: a consumer released here can drain
   * the queue and erase the very overflow the test is trying to observe. Tests
   * that need to sequence against a ceiling decision use the adapter's
   * post-decision `admission_observer` instead.
   */
  auto measure(const test_item& item) const -> std::size_t {
    return item.payload_.size();
  }

  /**
   * Block until the adapter has queried the durable completion projection at
   * least `at_least` times. The adapter issues that query only once it has
   * drained through its scan cursor and is about to wait, so this is a causal
   * proxy for "the producer has caught up and gone idle".
   */
  auto wait_until_completion_queried(std::size_t at_least) -> void {
    std::unique_lock lock(mutex_);
    progress_condition_.wait(lock, [&] { return completion_queries_ >= at_least; });
  }

  /**
   * Block until a replay over the exact range `(after, through]` has been
   * served. Waiting on a range that has already returned proves the adapter has
   * consumed that page rather than merely requested it.
   */
  auto wait_until_replayed(stream_cursor after, stream_cursor through) -> void {
    std::unique_lock lock(mutex_);
    progress_condition_.wait(
        lock, [&] { return std::ranges::find(served_ranges_, std::pair{after, through}) != served_ranges_.end(); });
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
    progress_condition_.notify_all();
    if (replay_only_) {
      return true;
    }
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
    served_ranges_.emplace_back(after, through);
    progress_condition_.notify_all();
    return result;
  }
};

auto make_stream(fake_source& source, bounded_stream_limits limits = {},
                 bounded_replay_stream<test_item>::admission_observer on_admission = {}) -> bounded_replay_stream<test_item> {
  return bounded_replay_stream<test_item>(
      limits, [&](auto callback) { return source.subscribe(std::move(callback)); }, [&] { return source.high_water(); },
      [&](auto after, auto through, auto maximum) { return source.replay(after, through, maximum); },
      [](const test_item& item) { return item.cursor_; }, [&](const test_item& item) { return source.measure(item); },
      [](const test_item& item) { return item.terminal_; }, [&](stream_cursor delivered) { return source.complete(delivered); },
      std::move(on_admission));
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
    // The adapter queries the completion projection only after it has drained
    // through the resume cursor and is about to wait. Waiting for that query is
    // a causal proof that the "source not yet complete" branch ran while no
    // terminal item existed -- the property under test -- with no dependence on
    // how fast the producer got there.
    source.wait_until_completion_queried(1U);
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
  CHECK(result.error().code() == stream_error_code::deadline_exceeded);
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
  //
  // Neither section infers anything from elapsed wall time. Asserting a keepalive
  // *count* against a wall-clock deadline is a real-time assumption a sanitizer
  // build under load does not honour: with a 5ms interval and a 60ms deadline a
  // single overshooting `wait_until` consumes the whole budget and no keepalive
  // is emitted at all, because `run` only emits one when the wait timed out and
  // the deadline is still ahead. The repetition invariant is therefore driven by
  // the consumer, which ends the run itself once it has seen enough keepalives to
  // prove repetition -- the run cannot terminate before they exist, however
  // slowly they arrive. The deadline section keeps its short budget but asserts
  // only what holds for however many keepalives the scheduler delivered.
  fake_source source;
  source.append({.cursor_ = 7U, .payload_ = "seven"});
  auto stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 5ms});

  std::vector<stream_cursor> item_cursors;
  std::vector<stream_cursor> keepalive_cursors;
  std::stop_source           stop;

  SECTION("successive keepalives repeat the delivered cursor without advancing it") {
    // Two keepalives is the smallest number that can show repetition. The
    // deadline here is a hang backstop, not a budget: reaching it is a failure of
    // the stream, never of the scheduler, so no assertion below depends on it.
    constexpr std::size_t required_keepalives = 2U;

    auto result = stream.run(
        0U,
        [&](const auto& record) {
          if (record.kind_ == stream_record_kind::item) {
            CHECK(record.item_.has_value());
            item_cursors.push_back(record.cursor_);
            return true;
          }
          CHECK_FALSE(record.item_.has_value());
          keepalive_cursors.push_back(record.cursor_);
          return keepalive_cursors.size() < required_keepalives;
        },
        stop.get_token(), std::chrono::steady_clock::now() + 30s);

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == stream_error_code::cancelled);
    CHECK(item_cursors == std::vector<stream_cursor>{7U});
    REQUIRE(keepalive_cursors.size() == required_keepalives);
    CHECK(std::ranges::all_of(keepalive_cursors, [](stream_cursor cursor) { return cursor == 7U; }));
    CHECK(result.error().last_committed_cursor_ == 7U);
  }

  SECTION("the deadline leaves its last-safe cursor on the delivered item") {
    auto result = stream.run(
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
    CHECK(result.error().code() == stream_error_code::deadline_exceeded);
    CHECK(item_cursors == std::vector<stream_cursor>{7U});
    // Deliberately no count assertion: how many keepalives fit in the budget is a
    // scheduling outcome. That none of them advances past the delivered cursor is
    // not, and that is what this section is for.
    CHECK(std::ranges::all_of(keepalive_cursors, [](stream_cursor cursor) { return cursor == 7U; }));
    CHECK(result.error().last_committed_cursor_ == 7U);
  }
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
  // Deterministic hand-back, replacing a wall-clock pause. The overflow requires
  // item 2 to still be queued when the producer tests item 3 against the item
  // ceiling, so the consumer must not resume draining until that decision has
  // been made. Releasing from the serialized-size measurement is too early: the
  // adapter measures an item *before* it takes the shared-state lock, so a
  // consumer woken there can drain item 2 and leave room for item 3, and no
  // overflow fires. Release from the post-decision hook instead, which the
  // adapter reaches only once the rejection is recorded.
  auto constrained = make_stream(
      source, {.maximum_queued_items_ = 1U, .maximum_queued_bytes_ = 64U, .replay_batch_items_ = 1U, .keepalive_interval_ = 1s},
      [&](stream_cursor cursor, bool admitted) {
        if (cursor == 3U) {
          CHECK_FALSE(admitted);
          release_first_delivery.release();
        }
      });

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
  first.join();

  REQUIRE(first_result.has_value());
  REQUIRE_FALSE(first_result->has_value());
  const auto& overflow = first_result->error();
  CHECK(overflow.code() == stream_error_code::resource_exhausted);
  CHECK(overflow.last_committed_cursor_ == 1U);
  REQUIRE(overflow.overflow().has_value());
  CHECK(overflow.overflow()->kind_ == stream_overflow_kind::items);
  CHECK(overflow.overflow()->limit_ == 1U);
  // The item ceiling is 1 and item 2 was still queued, so item 3 projected a
  // two-item queue. Asserting the magnitude and not just the ceiling is what
  // distinguishes a real ceiling breach from an unrelated rejection.
  CHECK(overflow.overflow()->attempted_ == 2U);
  CHECK(overflow.overflow()->last_committed_cursor_ == 1U);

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
  CHECK(result.error().code() == stream_error_code::item_too_large);
  CHECK(result.error().code() != stream_error_code::resource_exhausted);
  REQUIRE(result.error().overflow().has_value());
  CHECK(result.error().overflow()->kind_ == stream_overflow_kind::item_too_large);
  CHECK(result.error().overflow()->limit_ == 4U);
  // The item's own serialized size. On an empty queue that coincides with the
  // projected queue total; the next test drives the same rejection with a
  // non-empty queue, where the two diverge and only this value is reported.
  CHECK(result.error().overflow()->attempted_ == 9U);

  // Demonstrate why the classification has to be terminal: reconnecting from the
  // reported cursor reproduces the identical failure at the identical cursor.
  auto reconnected = stream.run(
      result.error().last_committed_cursor_, [](const auto&) { return true; }, stop.get_token(),
      std::chrono::steady_clock::now() + 2s);
  REQUIRE_FALSE(reconnected.has_value());
  CHECK(reconnected.error().code() == stream_error_code::item_too_large);
  CHECK(reconnected.error().last_committed_cursor_ == result.error().last_committed_cursor_);
}

TEST_CASE("an oversized item reports its own size regardless of queue occupancy", "[daemon][stream][overflow][bytes]") {
  using namespace std::chrono_literals;

  // `item_too_large` is a verdict on the item alone, so its evidence must not
  // vary with transient queue state. Here the rejection happens while four bytes
  // are still queued behind a stalled consumer: the projected queue total would
  // be 13, but the reported magnitude is the item's own 9 -- the same value the
  // empty-queue case reports for the same item. A client that cannot drain its
  // way out of this failure gets one stable number to compare against the
  // ceiling instead of one that moves with occupancy it cannot observe.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "a"});
  source.append({.cursor_ = 2U, .payload_ = "bbbb"});
  source.append({.cursor_ = 3U, .payload_ = "oversized", .terminal_ = true});

  std::latch            first_delivery_started(1);
  std::binary_semaphore producer_gate(0);
  std::binary_semaphore release_first_delivery(0);
  source.set_before_replay([&](stream_cursor after) {
    if (after == 1U) {
      producer_gate.acquire();
    }
  });
  // The point of this test is that the reported magnitude ignores queue
  // occupancy, so item 2's four bytes must still be queued when item 3 is
  // rejected. Releasing the consumer from the pre-lock serialized-size
  // measurement would let it drain item 2 first and quietly reduce this to the
  // empty-queue case, which asserts the same number for a weaker reason. The
  // post-decision hook cannot be reached before the rejection it reports.
  auto constrained = make_stream(
      source, {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 5U, .replay_batch_items_ = 1U, .keepalive_interval_ = 1s},
      [&](stream_cursor cursor, bool admitted) {
        if (cursor == 3U) {
          CHECK_FALSE(admitted);
          release_first_delivery.release();
        }
      });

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
  first.join();

  REQUIRE(first_result.has_value());
  REQUIRE_FALSE(first_result->has_value());
  const auto& failure = first_result->error();
  CHECK(failure.code() == stream_error_code::item_too_large);
  CHECK(failure.code() != stream_error_code::resource_exhausted);
  REQUIRE(failure.overflow().has_value());
  CHECK(failure.overflow()->kind_ == stream_overflow_kind::item_too_large);
  CHECK(failure.overflow()->limit_ == 5U);
  // Not 13: the four bytes queued behind the stalled consumer are excluded.
  CHECK(failure.overflow()->attempted_ == 9U);
  // The consumer accepted item 1 before the failure surfaced, so the terminal
  // report still carries the last cursor the caller durably saw.
  CHECK(failure.last_committed_cursor_ == 1U);
  CHECK(failure.overflow()->last_committed_cursor_ == 1U);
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
  // Same deterministic hand-back as the item-ceiling case, and for the same
  // reason: item 2's four bytes must still be queued when item 3 is tested
  // against the byte ceiling, so the consumer is released from the post-decision
  // hook rather than from the earlier, pre-lock serialized-size measurement.
  auto constrained = make_stream(
      source, {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 5U, .replay_batch_items_ = 1U, .keepalive_interval_ = 1s},
      [&](stream_cursor cursor, bool admitted) {
        if (cursor == 3U) {
          CHECK_FALSE(admitted);
          release_first_delivery.release();
        }
      });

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
  first.join();

  REQUIRE(first_result.has_value());
  REQUIRE_FALSE(first_result->has_value());
  const auto& overflow = first_result->error();
  CHECK(overflow.code() == stream_error_code::resource_exhausted);
  CHECK(overflow.last_committed_cursor_ == 1U);
  REQUIRE(overflow.overflow().has_value());
  CHECK(overflow.overflow()->kind_ == stream_overflow_kind::bytes);
  CHECK(overflow.overflow()->limit_ == 5U);
  // Four queued bytes plus item 3's two: a resumable overflow reports the queue
  // total, because the queue is exactly what the client drains to recover.
  CHECK(overflow.overflow()->attempted_ == 6U);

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

TEST_CASE("a consumer refusal after producer completion drops no queued cursor past the refused one",
          "[daemon][stream][cancel][resume][adr-0032]") {
  using namespace std::chrono_literals;

  // The committed-event-loss regression (ADR-0032). The terminal item is admitted
  // and `producer_complete_` set *before* the consumer has accepted it; a consumer
  // that then refuses an earlier, still-queued cursor must terminate the stream at
  // that cursor rather than let the loop keep delivering the queued cursors past
  // it. Before the fix, the completion guard swallowed the refusal and the loop
  // shipped the remaining queue, skipping the refused event permanently. WatchRun
  // is the production repro; this is the isolated adapter proof.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.append({.cursor_ = 2U, .payload_ = "two"});
  source.append({.cursor_ = 3U, .payload_ = "three", .terminal_ = true});

  // Gate the consumer's first delivery until the terminal item (cursor 3) has been
  // admitted -- the exact point `producer_complete_` is set. Releasing from the
  // post-decision admission observer, not a wall-clock pause, makes the "producer
  // already complete when the consumer refuses" ordering deterministic: the
  // consumer physically cannot pop cursor 2 until cursor 3 is queued and the
  // completion flag is set.
  // The observation is recorded into an atomic rather than asserted here: the
  // admission observer runs on the producer thread, and Catch2's assertion macros
  // are not thread-safe against the consumer thread's own assertions. The flag is
  // read back on the main thread after the join, where the assertion is safe.
  std::binary_semaphore release_first_delivery(0);
  std::atomic<bool>     terminal_admitted{false};
  auto                  constrained = make_stream(
      source, {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 1s},
      [&](stream_cursor cursor, bool admitted) {
        if (cursor == 3U) {
          terminal_admitted.store(admitted, std::memory_order_relaxed);
          release_first_delivery.release();
        }
      });

  std::vector<stream_cursor>                       delivered;
  std::optional<std::expected<void, stream_error>> result;
  std::jthread                                     worker([&](std::stop_token) {
    std::stop_source stop;
    result = constrained.run(
        0U,
        [&](const auto& record) {
          if (record.kind_ != stream_record_kind::item) {
            return true; // ignore keepalives; only item deliveries are under test
          }
          delivered.push_back(record.cursor_);
          if (record.cursor_ == 1U) {
            release_first_delivery.acquire(); // wait until the terminal item is queued
            return true;                      // accept cursor 1
          }
          // Refuse cursor 2. Cursor 3 is queued behind it; post-fix it must be
          // dropped, never delivered around the refusal. A delivery of cursor 3
          // here is the regression, recorded in `delivered`.
          return record.cursor_ != 2U;
        },
        stop.get_token(), std::chrono::steady_clock::now() + 2s);
  });

  worker.join();

  CHECK(terminal_admitted.load(std::memory_order_relaxed)); // the terminal item was queued, setting producer_complete_
  REQUIRE(result.has_value());
  REQUIRE_FALSE(result->has_value());
  const auto& failure = result->error();
  CHECK(failure.code() == stream_error_code::cancelled);
  // The resume cursor is the last cursor the sink accepted (1), never past the
  // refused cursor 2, so a durable re-read re-delivers 2 and 3 gap-free.
  CHECK(failure.last_committed_cursor_ == 1U);
  // Cursor 3 was queued (producer_complete_ was set) but must be dropped, not
  // delivered around the refusal.
  CHECK(delivered == std::vector<stream_cursor>{1U, 2U});

  // Resume from the reported cursor and prove the durable re-read is gap-free:
  // the refused cursor 2 and everything after it are re-delivered exactly once.
  auto                       resumed = make_stream(source);
  std::vector<stream_cursor> replayed;
  std::stop_source           stop;
  auto                       second = resumed.run(
      failure.last_committed_cursor_,
      [&](const auto& record) {
        replayed.push_back(record.cursor_);
        return true;
      },
      stop.get_token(), std::chrono::steady_clock::now() + 2s);
  REQUIRE(second.has_value());
  CHECK(replayed == std::vector<stream_cursor>{2U, 3U});
}

TEST_CASE("a replay-only consumer refusal after completion-source completion drops no queued cursor",
          "[daemon][stream][cancel][resume][console][adr-0032]") {
  using namespace std::chrono_literals;

  // The WatchConsole replay-only exposure (console_engine.cpp ~:2463-2471). A
  // console transcript has no terminal item; a replay-only follow instead sets
  // `producer_complete_` through the completion source once the producer drains
  // the captured tail. The consumer-refusal override must engage for that path
  // exactly as it does for a terminal item -- the mechanism is identical, only the
  // way `producer_complete_` is set differs.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.append({.cursor_ = 2U, .payload_ = "two"});
  source.append({.cursor_ = 3U, .payload_ = "three"}); // no terminal item, as a transcript has none

  // Deterministic ordering without a terminal admission to observe. The producer
  // begins with completion reporting false, so it drains cursors 1-3 into the
  // queue and then parks in its wait (observed as the first completion query).
  // Only then does the driver flip the source to replay-only and wake the
  // producer, which re-queries completion, this time true, and sets
  // `producer_complete_`. The consumer's first delivery is held until that second
  // query has been issued, so the refusal of cursor 2 happens strictly after the
  // completion-source path has set the flag -- the state the override must handle.
  std::binary_semaphore release_first_delivery(0);
  auto                  constrained = make_stream(source, {.maximum_queued_items_ = 8U,
                                                           .maximum_queued_bytes_ = 1024U,
                                                           .replay_batch_items_   = 8U,
                                                           .keepalive_interval_   = 1s});

  std::jthread driver([&](std::stop_token) {
    source.wait_until_subscribed();
    // The producer parks only after draining cursors 1-3 and querying completion
    // once (false). Waiting for that query proves the queue is fully populated and
    // the producer is idle before completion is enabled.
    source.wait_until_completion_queried(1U);
    source.set_replay_only(true);
    source.fire_hint(4U); // wake the parked producer so it re-queries completion
    // The second query returns true and the producer sets producer_complete_ and
    // exits. Releasing the consumer only after that query orders the refusal after
    // the completion-source flag is set.
    source.wait_until_completion_queried(2U);
    release_first_delivery.release();
  });

  std::vector<stream_cursor>                       delivered;
  std::optional<std::expected<void, stream_error>> result;
  std::jthread                                     worker([&](std::stop_token) {
    std::stop_source stop;
    result = constrained.run(
        0U,
        [&](const auto& record) {
          if (record.kind_ != stream_record_kind::item) {
            return true;
          }
          delivered.push_back(record.cursor_);
          if (record.cursor_ == 1U) {
            release_first_delivery.acquire(); // wait until producer_complete_ is set
            return true;                      // accept cursor 1
          }
          // Refuse cursor 2; cursor 3 is queued behind it and must be dropped.
          return record.cursor_ != 2U;
        },
        stop.get_token(), std::chrono::steady_clock::now() + 2s);
  });

  worker.join();
  driver.join();

  REQUIRE(result.has_value());
  REQUIRE_FALSE(result->has_value());
  const auto& failure = result->error();
  CHECK(failure.code() == stream_error_code::cancelled);
  CHECK(failure.last_committed_cursor_ == 1U);
  CHECK(delivered == std::vector<stream_cursor>{1U, 2U});
}

TEST_CASE("an accepted terminal item ignores a late producer-side failure after producer completion",
          "[daemon][stream][terminal][complete][adr-0032]") {
  using namespace std::chrono_literals;

  // The producer-side guard-preservation half of the task-5373 boundary. The
  // consumer-refusal override (`cancel_by_consumer_locked`) that the two ADR-0032
  // refusal cases above cover is deliberately *not* symmetric: once the terminal
  // item is admitted and `producer_complete_` is set, `fail_locked` must swallow
  // a late producer-side or lifecycle failure -- a stop, deadline, or teardown
  // that races the genuine completion -- rather than turn the completed stream
  // into a terminal error. This case exercises that guard with a real injection:
  // nothing here refuses a delivery, so the only thing that could corrupt the
  // clean success is a late failure the guard fails to ignore.
  //
  // The race is made deterministic through the post-decision admission observer.
  // The terminal item (cursor 2) is admitted -- the exact point `producer_complete_`
  // is set -- on the producer thread before the consumer accepts cursor 1: the
  // consumer gates its first return on that admission and only then requests a
  // stop. The run loop's stop branch calls `fail_locked` while `producer_complete_`
  // is already set, so the guard makes it a no-op, the queued terminal item is
  // still delivered, and the stream completes successfully. With the guard
  // removed the stop would publish a `cancelled` failure, drop the queued terminal
  // item, and both assertions below would fail -- so the assertions, not just the
  // name, now witness the guard.
  fake_source source;
  source.append({.cursor_ = 1U, .payload_ = "one"});
  source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true});

  // The observer runs on the producer thread; the admission outcome is recorded
  // into an atomic and asserted on the main thread after the run returns, because
  // Catch2's assertion macros are not thread-safe against the consumer thread's
  // own assertions (the same discipline the ADR-0032 refusal cases above use).
  std::binary_semaphore terminal_admitted(0);
  std::atomic<bool>     terminal_admitted_flag{false};
  auto                  stream = make_stream(
      source,
      {.maximum_queued_items_ = 8U, .maximum_queued_bytes_ = 1024U, .replay_batch_items_ = 8U, .keepalive_interval_ = 1s},
      [&](stream_cursor cursor, bool admitted) {
        if (cursor == 2U) {
          terminal_admitted_flag.store(admitted, std::memory_order_relaxed);
          terminal_admitted.release();
        }
      });

  std::vector<stream_cursor> delivered;
  std::stop_source           stop;
  auto                       result = stream.run(
      0U,
      [&](const auto& record) {
        REQUIRE(record.kind_ == stream_record_kind::item);
        if (record.cursor_ == 1U) {
          // Block until the terminal item is queued and `producer_complete_` is
          // set, then inject the late producer-side/lifecycle failure. Requesting
          // the stop here guarantees the run loop's next iteration takes its stop
          // branch -- `fail_locked` with `producer_complete_` already true.
          terminal_admitted.acquire();
          stop.request_stop();
        }
        delivered.push_back(record.cursor_);
        return true; // accept every item, including the terminal one
      },
      stop.get_token(), std::chrono::steady_clock::now() + 2s);

  CHECK(terminal_admitted_flag.load(std::memory_order_relaxed)); // producer_complete_ was set before the stop
  REQUIRE(result.has_value());                                   // the late failure was ignored, not turned into an error
  CHECK(delivered == std::vector<stream_cursor>{1U, 2U});        // the terminal item survived the racing stop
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
  CHECK(result->error().code() == stream_error_code::cancelled);
  CHECK(std::chrono::steady_clock::now() - cancelled_at < 250ms);
}

TEST_CASE("repeated cancellation races never strand an idle producer", "[daemon][stream][cancel][race]") {
  using namespace std::chrono_literals;

  // The prompt-cancellation window is narrow: a stop request that lands between
  // a waiter reading `stop_requested()` under the shared mutex and that waiter
  // blocking on the condition variable is exactly the case a bare `notify_all`
  // loses. One cancellation rarely lands there, so drive the subscribe/cancel
  // path repeatedly and vary when the stop arrives relative to subscription.
  //
  // The graduated sleep below is deliberate jitter, not sequencing: it exists to
  // sweep the stop request across the window rather than to order two steps, so
  // unlike the overflow tests there is no event to gate on and nothing here to
  // make deterministic. A slow machine widens the sweep; it cannot invert an
  // ordering the assertions depend on.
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
    CHECK(result->error().code() == stream_error_code::cancelled);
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
    // Wait until that empty page has actually been served. Once the source has
    // returned an empty vector for (0, 3] the adapter's empty-page branch is
    // committed to run, so appending now cannot fold the terminal item into the
    // same replay and quietly skip the branch under test.
    source.wait_until_replayed(0U, 3U);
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

  // Blocking construction is only half the invariant. Public mutable members
  // would still let a caller build a legal value and then forge a mismatched
  // pair afterwards:
  //
  //     auto e = make_stream_error(stream_error_code::cancelled, "x");
  //     e.overflow_ = stream_overflow{.kind_ = stream_overflow_kind::item_too_large, ...};
  //
  // Neither name is reachable for writing, so that forgery does not compile.
  // These traits are the detection idiom the module asserts on; they are
  // restated here so the test fails loudly if the encapsulation is reopened.
  static_assert(!writable_member_code<stream_error>,
                "stream_error's classification must not be publicly writable: a mismatched code/kind pair "
                "could be forged after the factory established a legal one");
  static_assert(!writable_member_overflow<stream_error>,
                "stream_error's overflow evidence must not be publicly writable: a mismatched code/kind pair "
                "could be forged after the factory established a legal one");
  static_assert(std::is_same_v<decltype(std::declval<stream_error&>().overflow()), const std::optional<stream_overflow>&>,
                "overflow() must hand back a const reference so the evidence cannot be written through the accessor");

  // The cursor fields stay open by design: the safe resume point is stamped
  // post-construction, and stamping a cursor cannot produce a mismatched pair.
  static_assert(writable_member_last_committed_cursor<stream_error>,
                "last_committed_cursor_ must remain publicly stampable: post-construction cursor stamping is "
                "the documented reason stream_error is not fully sealed");

  // Runtime: verify that each factory produces the correct and only legal pairing.

  const auto no_overflow = make_stream_error(stream_error_code::cancelled, "cancelled");
  CHECK(no_overflow.code() == stream_error_code::cancelled);
  CHECK_FALSE(no_overflow.overflow().has_value());

  const auto no_overflow_with_cursor = make_stream_error(stream_error_code::invalid_cursor, "bad cursor", stream_cursor{42U});
  CHECK(no_overflow_with_cursor.code() == stream_error_code::invalid_cursor);
  CHECK(no_overflow_with_cursor.last_committed_cursor_ == stream_cursor{42U});
  CHECK_FALSE(no_overflow_with_cursor.overflow().has_value());

  const auto items_overflow = make_stream_overflow_error(stream_overflow_kind::items, "item queue exhausted", 8U, 9U);
  CHECK(items_overflow.code() == stream_error_code::resource_exhausted);
  REQUIRE(items_overflow.overflow().has_value());
  CHECK(items_overflow.overflow()->kind_ == stream_overflow_kind::items);
  CHECK(items_overflow.overflow()->limit_ == 8U);
  CHECK(items_overflow.overflow()->attempted_ == 9U);

  const auto bytes_overflow = make_stream_overflow_error(stream_overflow_kind::bytes, "byte queue exhausted", 256U, 300U);
  CHECK(bytes_overflow.code() == stream_error_code::resource_exhausted);
  REQUIRE(bytes_overflow.overflow().has_value());
  CHECK(bytes_overflow.overflow()->kind_ == stream_overflow_kind::bytes);

  const auto too_large = make_stream_overflow_error(stream_overflow_kind::item_too_large, "item too large", 256U, 512U);
  CHECK(too_large.code() == stream_error_code::item_too_large);
  CHECK(too_large.code() != stream_error_code::resource_exhausted);
  REQUIRE(too_large.overflow().has_value());
  CHECK(too_large.overflow()->kind_ == stream_overflow_kind::item_too_large);
}

TEST_CASE("bounded stream rejects ahead and non-monotonic durable cursors", "[daemon][stream][cursor][validation]") {
  fake_source source;
  source.append({.cursor_ = 2U, .payload_ = "two", .terminal_ = true});
  auto stream = make_stream(source);

  std::stop_source stop;
  auto             ahead = stream.run(
      3U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + std::chrono::seconds(1));
  REQUIRE_FALSE(ahead.has_value());
  CHECK(ahead.error().code() == stream_error_code::invalid_cursor);

  fake_source malformed;
  malformed.append({.cursor_ = 1U, .payload_ = "one"});
  malformed.append({.cursor_ = 1U, .payload_ = "duplicate", .terminal_ = true});
  auto malformed_stream = make_stream(malformed);
  auto duplicate        = malformed_stream.run(
      0U, [](const auto&) { return true; }, stop.get_token(), std::chrono::steady_clock::now() + std::chrono::seconds(1));
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == stream_error_code::invalid_cursor);
}
