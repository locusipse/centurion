/**
 * @file
 * @brief Defines the shared bounded producer-to-consumer stream adapter.
 *
 * Daemon watch and artifact operations use this module to preserve ordering, cursor progress, cancellation, overflow
 * classification, and single terminal completion across transport implementations.
 * @see rpc_dispatch.hpp
 * @see centurion.async
 */
export module centurion.daemon.bounded_stream;

import std;

namespace centurion::daemon {

/** @brief Durable cursor type used by daemon replay-to-live streams. */
export using stream_cursor = std::uint64_t;

/** @brief Stable termination classifications produced by the bounded adapter. */
export enum class stream_error_code {
  invalid_argument,   /**< The adapter configuration or resume cursor is invalid. */
  invalid_cursor,     /**< The durable source returned a non-monotonic or incomplete cursor range. */
  source_failure,     /**< The durable replay source could not be read. */
  resource_exhausted, /**< The subscriber exceeded an item or serialized-byte queue ceiling; resumable. */
  item_too_large,     /**< One item exceeds the serialized-byte ceiling outright; not resumable. */
  cancelled,          /**< The caller cancelled the stream or rejected a delivery. */
  deadline_exceeded,  /**< The stream deadline expired. */
  internal,           /**< A source or consumer callback violated its exception boundary. */
};

/** @brief Ceiling that rejected an item, and whether reconnecting can progress. */
export enum class stream_overflow_kind {
  items,          /**< The queued-item ceiling was exceeded; draining frees room. */
  bytes,          /**< The queued serialized-byte ceiling was exceeded; draining frees room. */
  item_too_large, /**< The item alone exceeds the byte ceiling; no queue state can admit it. */
};

/**
 * @brief Typed overflow evidence for a bounded subscriber.
 *
 * `items` and `bytes` are resumable: the rejected item did not fit alongside
 * what was already queued, so a client that reconnects from
 * `last_committed_cursor_` with an empty queue makes forward progress.
 * `item_too_large` is not: the item exceeds the byte ceiling on its own, so
 * every reconnect re-reads it and overflows identically. It is reported with
 * `stream_error_code::item_too_large` so a caller cannot mistake an
 * unbounded reconnect loop for a resumable one.
 */
export struct stream_overflow {
  stream_overflow_kind kind_;  /**< Ceiling that rejected the next item. */
  std::size_t          limit_; /**< Configured ceiling. */

  /**
   * Magnitude the rejection was measured against, in the units of `kind_`.
   *
   * For `items` and `bytes` this is the queue size the rejected item would have
   * produced: what was already queued plus the item. Those rejections are a
   * property of the queue state, so the diagnostic reports that state.
   *
   * For `item_too_large` it is the item's own serialized size. That rejection is
   * a property of the item alone — it holds on an empty queue and every other —
   * so the reported value deliberately does not vary with whatever happened to be
   * queued when the producer reached the item. A client can compare it directly
   * against `limit_` to size the gap it must close.
   */
  std::size_t   attempted_;
  stream_cursor last_committed_cursor_; /**< Last item durably accepted by the consumer. */
};

/**
 * @brief Typed failure returned when a bounded stream cannot continue.
 *
 * `stream_error` is not constructible via aggregate initialization. The only
 * valid construction paths are `make_stream_error` (no overflow evidence) and
 * `make_stream_overflow_error` (overflow evidence with a derived code). Both
 * factories enforce the code/kind pairing required by ADR-0032 and ADR-0034:
 * `resource_exhausted` only for resumable queue-ceiling overflow (`items` or
 * `bytes` kind), and `item_too_large` only for the non-resumable oversized-item
 * case. Direct construction that bypasses the factories is a compile error.
 *
 * A private constructor alone does not close the invariant: it blocks aggregate
 * initialization, but public mutable members would still let a caller forge a
 * mismatched pair after the fact
 * (`e.overflow_ = {.kind_ = item_too_large}` on a `resource_exhausted` value).
 * The classification and its evidence are therefore private and exposed only
 * through the read-only `code()` and `overflow()` accessors, so the pairing the
 * factories establish holds for the value's whole lifetime.
 *
 * The durable cursors are the deliberate exception. `last_committed_cursor_` is
 * public and `stamp_last_committed_cursor` writes both it and the copy inside
 * the overflow evidence, because the safe resume point is only known after the
 * last delivery the consumer accepted has been recorded, under the shared-state
 * lock. Stamping a cursor cannot produce a mismatched code/kind pair, which is
 * why it stays open while the classification does not.
 */
export class stream_error {
public:
  std::string   message_{};               /**< Bounded daemon-private diagnostic. */
  stream_cursor last_committed_cursor_{}; /**< Safe durable cursor for inspection or resumption. */

  /**
   * @brief Return the stable failure classification established by the factories.
   * @return Immutable stream failure classification.
   */
  [[nodiscard]] auto code() const noexcept -> stream_error_code {
    return _code;
  }

  /**
   * @brief Return overflow evidence for `resource_exhausted` and `item_too_large`.
   * @return Overflow evidence, or empty for failures without an overflow.
   */
  [[nodiscard]] auto overflow() const noexcept -> const std::optional<stream_overflow>& {
    return _overflow;
  }

  /**
   * @brief Record the last durable cursor the consumer accepted.
   *
   * Writes the failure's cursor and the copy carried in the overflow evidence
   * together, so the two can never disagree about the safe resume point. Callers
   * must hold the shared-state lock.
   *
   * @param cursor Last item durably accepted by the consumer.
   */
  auto stamp_last_committed_cursor(stream_cursor cursor) noexcept -> void {
    last_committed_cursor_ = cursor;
    if (_overflow) {
      _overflow->last_committed_cursor_ = cursor;
    }
  }

private:
  stream_error_code              _code{};
  std::optional<stream_overflow> _overflow{};

  // Only the named factory functions may construct stream_error values. The
  // private constructor prevents aggregate initialization; the private _code and
  // _overflow prevent any ad-hoc repairing of the classification afterwards.
  stream_error(stream_error_code code, std::string message, stream_cursor cursor, std::optional<stream_overflow> overflow)
      : message_(std::move(message)), last_committed_cursor_(cursor), _code(code), _overflow(std::move(overflow)) {
  }

  friend auto make_stream_error(stream_error_code, std::string, stream_cursor) -> stream_error;
  friend auto make_stream_overflow_error(stream_overflow_kind, std::string, std::size_t, std::size_t) -> stream_error;
};

namespace detail {

// The probes below must name the actual classification members `_code` and
// `_overflow`. An earlier revision probed the pre-rename names `.code_`/
// `.overflow_`; after the rename those names denoted nothing, so the detection
// specialization was ill-formed for *every* type and the traits collapsed to an
// unconditional `false` — the negative asserts passed no matter what the class
// exposed, and would have kept passing even if `_code` were made public again.
// Access checking participates in SFINAE, so probing the private member yields
// `false` for the sealed class and `true` the instant it is made public, which
// is exactly the invariant these traits are meant to hold.

/** @brief Detects whether the classification member `_code` is reachable (i.e. public) from outside the class. */
template <class Error, class = void>
struct exposes_mutable_code : std::false_type {};
template <class Error>
struct exposes_mutable_code<Error, std::void_t<decltype(std::declval<Error&>()._code)>> : std::true_type {};

/** @brief Detects whether the evidence member `_overflow` is reachable (i.e. public) from outside the class. */
template <class Error, class = void>
struct exposes_mutable_overflow : std::false_type {};
template <class Error>
struct exposes_mutable_overflow<Error, std::void_t<decltype(std::declval<Error&>()._overflow)>> : std::true_type {};

/**
 * @brief Positive control for the reachability idiom above.
 *
 * Probes a member that is deliberately public (`message_`). A `true` here proves
 * the detection idiom actually observes a reachable member rather than reporting
 * `false` for an unrelated reason (a mistyped name, a compiler that does not
 * SFINAE on access). Without this control a future rename could quietly send the
 * negative probes back to an unconditional `false`, re-vacuuming the two
 * assertions below; the control fails loudly if the idiom stops detecting.
 */
template <class Error, class = void>
struct exposes_public_member : std::false_type {};
template <class Error>
struct exposes_public_member<Error, std::void_t<decltype(std::declval<Error&>().message_)>> : std::true_type {};

} // namespace detail

// The construction invariant is only as strong as its weakest write path, so it
// is asserted rather than documented. Aggregate initialization cannot forge a
// pair, no name reaches the classification or its evidence for writing, and the
// accessors hand back const references so a mismatched pair is unrepresentable
// anywhere outside make_stream_error and make_stream_overflow_error.
static_assert(!std::is_aggregate_v<stream_error>,
              "stream_error must not be an aggregate: aggregate initialization would bypass the factories");
static_assert(detail::exposes_public_member<stream_error>::value,
              "reachability probe is broken: it cannot see the public message_ member, so the negative _code/_overflow "
              "asserts below would pass vacuously and prove nothing");
static_assert(!detail::exposes_mutable_code<stream_error>::value,
              "stream_error::_code must not be publicly writable: it would allow a forged code/kind pair");
static_assert(!detail::exposes_mutable_overflow<stream_error>::value,
              "stream_error::_overflow must not be publicly writable: it would allow a forged code/kind pair");
static_assert(std::is_same_v<decltype(std::declval<stream_error&>().code()), stream_error_code>,
              "stream_error::code() must return by value so the classification cannot be written through it");
static_assert(std::is_same_v<decltype(std::declval<stream_error&>().overflow()), const std::optional<stream_overflow>&>,
              "stream_error::overflow() must return a const reference so the evidence cannot be written through it");

/**
 * @brief Build a typed failure with no overflow evidence.
 *
 * The adapter's callers supply the classification and a bounded diagnostic.
 * `last_cursor` defaults to the zero cursor; callers that know the safe resume
 * point at construction time may pass it directly. The cursor can also be
 * stamped later, under the shared-state lock, via the public
 * `last_committed_cursor_` field.
 *
 * @param code Stable failure classification.
 * @param message Bounded daemon-private diagnostic.
 * @param last_cursor Last durable cursor safely delivered to the consumer.
 * @return A fully initialized failure.
 */
export [[nodiscard]] inline auto make_stream_error(stream_error_code code, std::string message, stream_cursor last_cursor = {})
    -> stream_error {
  return stream_error(code, std::move(message), last_cursor, std::nullopt);
}

/**
 * @brief Build a typed overflow failure for one exceeded ceiling.
 *
 * The classification is derived from `kind` rather than supplied by the caller,
 * so a non-resumable oversized item can never be reported as
 * `resource_exhausted` and send a client into an unbounded reconnect loop.
 * `items` and `bytes` kinds produce `resource_exhausted`; `item_too_large`
 * produces `item_too_large`. This pairing is the construction invariant.
 *
 * @param kind Ceiling that rejected the next item.
 * @param message Bounded daemon-private diagnostic.
 * @param limit Configured ceiling.
 * @param attempted Magnitude measured against `limit`: the queue size the
 *        rejected item would have produced for `items` and `bytes`, or the
 *        item's own serialized size for `item_too_large`.
 * @return A resumable `resource_exhausted` or terminal `item_too_large`
 *         failure awaiting its durable cursor.
 */
export [[nodiscard]] inline auto make_stream_overflow_error(stream_overflow_kind kind, std::string message, std::size_t limit,
                                                            std::size_t attempted) -> stream_error {
  const auto code =
      kind == stream_overflow_kind::item_too_large ? stream_error_code::item_too_large : stream_error_code::resource_exhausted;
  return stream_error(code, std::move(message), {},
                      stream_overflow{.kind_ = kind, .limit_ = limit, .attempted_ = attempted, .last_committed_cursor_ = {}});
}

/** @brief Item and serialized-byte budgets for one connection-local subscriber. */
export struct bounded_stream_limits {
  std::size_t               maximum_queued_items_{64U};          /**< Maximum queued domain records. */
  std::size_t               maximum_queued_bytes_{256U * 1024U}; /**< Maximum queued serialized bytes. */
  std::size_t               replay_batch_items_{64U};            /**< Maximum records requested in one durable read. */
  std::chrono::milliseconds keepalive_interval_{15'000};         /**< Maximum idle time between keepalives. */
};

/** @brief Kind of one delivery produced by the replay-to-live adapter. */
export enum class stream_record_kind {
  item,      /**< A durable domain record that advances the cursor. */
  keepalive, /**< A connection-local observation that does not advance the cursor. */
};

/**
 * @brief One durable item or non-mutating keepalive delivered to a subscriber.
 * @tparam Item Durable domain projection type.
 */
export template <class Item>
struct stream_record {
  stream_record_kind  kind_;   /**< Delivery kind. */
  stream_cursor       cursor_; /**< Durable cursor, unchanged for keepalives. */
  std::optional<Item> item_;   /**< Domain item for item records; empty for keepalives. */
};

/**
 * @brief Daemon-private bounded subscribe-before-replay stream adapter.
 *
 * The adapter subscribes before capturing the durable high-water mark, drains
 * strictly monotonic replay pages through that mark, and then follows
 * coalesced post-commit hints. A stream closes successfully when it observes a
 * terminal item, or when the source reports that it is already complete through
 * the delivered cursor -- the case a caller resuming past a terminal item hits,
 * where no future commit would ever wake the subscription.
 *
 * A producer reads the durable source while the caller consumes a
 * connection-local queue, so slow consumers terminate with typed resumable
 * overflow instead of applying backpressure to commit hooks or growing memory
 * without bound. An item that exceeds the byte ceiling on its own is not
 * resumable and terminates with `item_too_large` instead.
 *
 * Source callbacks must be bounded, must not suspend with a store transaction
 * open, and must honor their requested replay page size. The subscription
 * lifetime must synchronously fence in-flight hint callbacks when destroyed.
 *
 * @tparam Item Durable domain projection type.
 */
export template <class Item>
class bounded_replay_stream {
public:
  /** @brief Non-blocking post-commit high-water hint callback. */
  using hint_callback = std::function<void(stream_cursor)>;

  /** @brief Type-erased RAII subscription lifetime retained for the stream. */
  using subscription = std::shared_ptr<void>;

  /** @brief Subscribe to post-commit hints before any durable read. */
  using subscribe_source = std::function<std::expected<subscription, stream_error>(hint_callback)>;

  /** @brief Read the current durable high-water mark after subscribing. */
  using high_water_source = std::function<std::expected<stream_cursor, stream_error>()>;

  /**
   * @brief Read at most `maximum_items` items whose durable cursor falls in `(after, through]`.
   *
   * The result must contain no more than `maximum_items` entries; exceeding that
   * bound terminates the stream with `invalid_cursor`.
   *
   * An empty result is permitted: it signals that no item deliverable to this
   * subscriber exists in `(after, through]`.  This is the expected outcome when
   * the hint subscription covers a coarser cursor space than the replay filter —
   * for example, a global sequence domain advancing on every commit while this
   * subscriber is interested only in one console session or one run.  The adapter
   * advances its internal scan cursor to `through` and waits for a strictly later
   * hint; the no-progress bound is the stream deadline.
   *
   * Callers wiring this adapter to Console or Model watch paths must pair the hint
   * subscription with a congruent replay filter so that a hint fires only when at
   * least one item within the filter's view has committed:
   *   - Console watch: per-session-id notify key, per-session-id replay filter.
   *   - Model catalog watch: global notify key, global catalog revision replay.
   * Both are confirmed congruent; empty pages are structurally impossible for
   * those callers but are tolerated by the adapter for defensive correctness and
   * to accommodate future callers where the hint and filter spaces may diverge.
   */
  using replay_source = std::function<std::expected<std::vector<Item>, stream_error>(stream_cursor after, stream_cursor through,
                                                                                     std::size_t maximum_items)>;

  /** @brief Extract the durable cursor from one replayed item. */
  using cursor_source = std::function<stream_cursor(const Item&)>;

  /**
   * @brief Measure the exact serialized queue contribution of one item.
   *
   * The ceiling this feeds (`bounded_stream_limits::maximum_queued_bytes_`) is a
   * **wire-budget** bound, not a memory bound. The queue holds unserialized
   * `Item` values, whose in-memory footprint this callback never observes; what
   * it projects is the byte count the item will occupy once serialized onto the
   * stream. A subscriber's resident memory can therefore exceed the configured
   * byte ceiling — sometimes by a wide margin, since an item's object graph and
   * its encoded form are unrelated sizes. The bound exists to cap the outbound
   * frame budget one slow subscriber can commit the daemon to, and callers must
   * not read it as a per-subscriber heap limit.
   *
   * The measurement must be exact and stable for a given item: an item is
   * measured once as it is admitted and the recorded size is subtracted when it
   * is drained, so a callback that returns different values for the same item
   * corrupts the queue's byte accounting.
   */
  using serialized_size_source = std::function<std::size_t(const Item&)>;

  /** @brief Identify an item after which no later domain item can exist. */
  using terminal_source = std::function<bool(const Item&)>;

  /**
   * @brief Report whether the source is already complete through a cursor.
   *
   * A caller may resume from a cursor that already covers the source's terminal
   * item. Nothing remains to deliver and no future commit will ever wake the
   * hint subscription, so the adapter cannot learn about completion from the
   * item flow; it must ask the durable projection instead. The callback returns
   * true when no domain item after `delivered` can ever exist, which closes the
   * stream successfully and promptly instead of idling to the deadline.
   *
   * The callback is invoked only when the adapter has drained through
   * `delivered` and is about to wait, so a false answer is always re-asked
   * after the next hint.
   */
  using completion_source = std::function<bool(stream_cursor delivered)>;

  /** @brief Consume one item or keepalive; false requests cancellation. */
  using sink = std::function<bool(const stream_record<Item>&)>;

  /**
   * @brief Test-only observation point fired after each admit-or-reject decision.
   *
   * Invoked on the producer thread, off the shared-state lock, once the queue
   * ceilings have been evaluated for one item and the outcome is durably
   * recorded in the shared state: either the item is queued, or the terminal
   * overflow failure has been published and the queue drained. `admitted` is
   * false in the rejection case.
   *
   * This exists because the ceiling tests are a race the adapter's other
   * observation points cannot fence. The serialized-size callback runs *before*
   * the producer takes the lock, so a test that releases its consumer there
   * lets the consumer drain the queue first and the ceiling is never breached.
   * That failure mode is closed rather than open -- the test asserts an overflow
   * that did not happen -- but it is a load-bearing flake under contention. A
   * consumer released from this hook cannot run ahead of the decision under test.
   *
   * The observer is unset in production and the adapter never calls it. It reads
   * state and must not mutate the adapter, block the producer indefinitely, or
   * throw; an escaping exception is caught by the producer's boundary and
   * terminates the stream with `internal`.
   */
  using admission_observer = std::function<void(stream_cursor cursor, bool admitted)>;

private:
  struct queued_item {
    Item          item_;
    stream_cursor cursor_;
    std::size_t   bytes_;
  };

  struct shared_state {
    std::mutex                  mutex_;
    std::condition_variable     condition_;
    std::deque<queued_item>     queue_;
    std::size_t                 queued_bytes_{};
    stream_cursor               delivered_cursor_{};
    stream_cursor               hinted_high_water_{};
    bool                        producer_complete_{};
    std::optional<stream_error> failure_;
  };

  bounded_stream_limits  _limits;
  subscribe_source       _subscribe;
  high_water_source      _high_water;
  replay_source          _replay;
  cursor_source          _cursor;
  serialized_size_source _serialized_size;
  terminal_source        _terminal;
  completion_source      _complete;
  admission_observer     _on_admission;

  [[nodiscard]] auto valid() const noexcept -> bool {
    return _limits.maximum_queued_items_ > 0U && _limits.maximum_queued_bytes_ > 0U && _limits.replay_batch_items_ > 0U &&
           _limits.keepalive_interval_ > std::chrono::milliseconds::zero() && static_cast<bool>(_subscribe) &&
           static_cast<bool>(_high_water) && static_cast<bool>(_replay) && static_cast<bool>(_cursor) &&
           static_cast<bool>(_serialized_size) && static_cast<bool>(_terminal) && static_cast<bool>(_complete);
  }

  // Record `failure` as the terminal outcome and drop every undelivered item.
  // The caller has already decided that this failure wins; this only stamps the
  // last-safe cursor, publishes the failure, and wakes waiters. The undelivered
  // queue is cleared so no cursor past the failure point can still be delivered.
  // Callers hold `state.mutex_`.
  static auto publish_failure_locked(shared_state& state, stream_error failure) -> void {
    failure.stamp_last_committed_cursor(state.delivered_cursor_);
    state.failure_ = std::move(failure);
    state.queue_.clear();
    state.queued_bytes_ = 0U;
    state.condition_.notify_all();
  }

  // Producer-side and lifecycle failure. A genuine completion wins: once the
  // producer has observed the terminal item or an already-complete source
  // (`producer_complete_`), a late producer stop, deadline, or teardown must not
  // overwrite that clean close with a failure. The first failure also wins.
  // Callers hold `state.mutex_`.
  static auto fail_locked(shared_state& state, stream_error failure) -> void {
    if (state.producer_complete_ || state.failure_) {
      return;
    }
    publish_failure_locked(state, std::move(failure));
  }

  // Consumer-side cancellation: the consumer refused or threw on a delivery, so
  // it will accept nothing more and no later cursor may ship. This is
  // authoritative even after `producer_complete_`. The terminal item is queued
  // and the completion flag set (see `produce`, line ~564) *before* the consumer
  // has accepted it, so the plain completion guard would swallow the refusal and
  // let the consumer loop keep delivering the queued cursors past the refused
  // one -- the silent committed-event loss ADR-0032 forbids. Overriding the
  // guard clears the queue and stops delivery at the refused cursor; because a
  // refused item never advanced `delivered_cursor_`, the stamped last-safe cursor
  // is the last cursor the sink actually accepted, so the durable re-read is
  // gap-free. The first failure still wins, so a producer failure already
  // recorded keeps its own cursor. Callers hold `state.mutex_`.
  static auto cancel_by_consumer_locked(shared_state& state, stream_error failure) -> void {
    if (state.failure_) {
      return;
    }
    publish_failure_locked(state, std::move(failure));
  }

  auto produce(const std::shared_ptr<shared_state>& state, stream_cursor start_cursor,
               std::chrono::steady_clock::time_point deadline, std::stop_token thread_stop, std::stop_token caller_stop) const
      -> void {
    auto fail = [&](stream_error failure) {
      std::scoped_lock lock(state->mutex_);
      fail_locked(*state, std::move(failure));
    };

    try {
      auto cursor = start_cursor;
      while (true) {
        if (thread_stop.stop_requested() || caller_stop.stop_requested()) {
          fail(make_stream_error(stream_error_code::cancelled, "stream cancelled"));
          return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          fail(make_stream_error(stream_error_code::deadline_exceeded, "stream deadline exceeded"));
          return;
        }

        stream_cursor target{};
        {
          std::scoped_lock lock(state->mutex_);
          if (state->failure_ || state->producer_complete_) {
            return;
          }
          target = state->hinted_high_water_;
        }

        if (target <= cursor) {
          // Nothing durable remains to read. Ask the projection whether the
          // source is already complete through `cursor` before waiting: a
          // caller can resume from a cursor that already covers the terminal
          // item, and in that case no future commit will ever raise the hinted
          // high-water mark. Without this the wait below would idle to the
          // deadline and report `deadline_exceeded` for what is a clean close.
          // The query runs off-lock because it reads the durable source.
          if (_complete(cursor)) {
            std::scoped_lock lock(state->mutex_);
            if (!state->failure_ && !state->producer_complete_) {
              state->producer_complete_ = true;
              state->condition_.notify_all();
            }
            return;
          }

          // A hint may have landed while the projection was queried; the
          // predicate re-reads the high-water mark under the lock, so the
          // off-lock window cannot strand this wait. Hints are deliberately
          // lossy, so an idle interval also re-reads the durable high-water
          // before waiting again. This catches a coalesced or missed hint
          // without turning the commit callback into a delivery guarantee.
          const auto recheck_at = std::min(deadline, std::chrono::steady_clock::now() + _limits.keepalive_interval_);
          bool       hinted{};
          {
            std::unique_lock lock(state->mutex_);
            hinted = state->condition_.wait_until(lock, recheck_at, [&] {
              return state->failure_.has_value() || state->producer_complete_ || thread_stop.stop_requested() ||
                     caller_stop.stop_requested() || state->hinted_high_water_ > cursor;
            });
          }
          if (!hinted && !thread_stop.stop_requested() && !caller_stop.stop_requested()) {
            auto refreshed = _high_water();
            if (!refreshed) {
              fail(std::move(refreshed.error()));
              return;
            }
            std::scoped_lock lock(state->mutex_);
            state->hinted_high_water_ = std::max(state->hinted_high_water_, *refreshed);
          }
          continue;
        }

        auto page = _replay(cursor, target, _limits.replay_batch_items_);
        if (!page) {
          fail(std::move(page.error()));
          return;
        }
        if (page->size() > _limits.replay_batch_items_) {
          fail(make_stream_error(stream_error_code::invalid_cursor, "durable replay exceeded the requested page bound"));
          return;
        }
        if (page->empty()) {
          // No item deliverable to this subscriber exists in (cursor, target].
          // This is legitimate when the hint subscription covers a coarser cursor
          // space than the replay filter (e.g. a global sequence domain fires a
          // hint for a commit that contains no entry matching this subscriber's
          // view). Advance the scan cursor to target so the next loop iteration
          // waits for a strictly later hint instead of immediately re-reading the
          // same empty range. The no-progress bound is the stream deadline.
          cursor = target;
          continue;
        }

        for (auto& item : *page) {
          if (thread_stop.stop_requested() || caller_stop.stop_requested()) {
            fail(make_stream_error(stream_error_code::cancelled, "stream cancelled"));
            return;
          }
          if (std::chrono::steady_clock::now() >= deadline) {
            fail(make_stream_error(stream_error_code::deadline_exceeded, "stream deadline exceeded"));
            return;
          }

          const auto item_cursor = _cursor(item);
          if (item_cursor <= cursor || item_cursor > target) {
            fail(make_stream_error(stream_error_code::invalid_cursor,
                                   "durable replay returned a non-monotonic or out-of-range cursor"));
            return;
          }
          const auto bytes       = _serialized_size(item);
          const auto is_terminal = _terminal(item);

          // The admit-or-reject decision is evaluated under the lock and its
          // outcome reported afterwards, so the observation point below is
          // reached only once the decision is durably recorded in the shared
          // state. Firing it from inside the lock, or before the ceilings are
          // tested, would hand an observer a decision that has not happened yet.
          enum class admission { stopped, rejected, admitted };
          const auto outcome = [&]() -> admission {
            std::scoped_lock lock(state->mutex_);
            if (state->failure_ || state->producer_complete_) {
              return admission::stopped;
            }
            const auto attempted_items = state->queue_.size() + 1U;
            if (attempted_items > _limits.maximum_queued_items_) {
              fail_locked(*state,
                          make_stream_overflow_error(stream_overflow_kind::items, "stream subscriber item queue is exhausted",
                                                     _limits.maximum_queued_items_, attempted_items));
              return admission::rejected;
            }
            // An item larger than the ceiling itself can never be queued, on an
            // empty queue or any other. Reporting it as a resumable overflow
            // would send the client back to the same cursor to re-read the same
            // item and overflow identically, forever. Classify it separately so
            // the failure is terminal, matching how the listener already treats
            // an item that exceeds its serialization bound.
            //
            // The reported magnitude is the item's own size rather than the
            // projected queue total. The verdict does not depend on the queue, so
            // neither should the evidence: reporting `queued + bytes` would make
            // the same oversized item describe itself differently depending on
            // transient queue occupancy the client cannot see, act on, or drain
            // its way out of. `bytes` against `limit_` is the one actionable
            // number for the case a client can only fix at the source.
            if (bytes > _limits.maximum_queued_bytes_) {
              fail_locked(*state, make_stream_overflow_error(stream_overflow_kind::item_too_large,
                                                             "stream item exceeds the subscriber serialized-byte ceiling",
                                                             _limits.maximum_queued_bytes_, bytes));
              return admission::rejected;
            }
            // Past the oversized-item gate both operands are bounded by the
            // ceiling, so the sum cannot wrap; the saturating form is retained
            // defensively against a future reordering of these two checks.
            const auto attempted_bytes = bytes > std::numeric_limits<std::size_t>::max() - state->queued_bytes_
                                             ? std::numeric_limits<std::size_t>::max()
                                             : state->queued_bytes_ + bytes;
            if (bytes > _limits.maximum_queued_bytes_ - std::min(state->queued_bytes_, _limits.maximum_queued_bytes_)) {
              fail_locked(*state, make_stream_overflow_error(stream_overflow_kind::bytes,
                                                             "stream subscriber serialized-byte queue is exhausted",
                                                             _limits.maximum_queued_bytes_, attempted_bytes));
              return admission::rejected;
            }
            state->queue_.push_back(queued_item{.item_ = std::move(item), .cursor_ = item_cursor, .bytes_ = bytes});
            state->queued_bytes_ += bytes;
            cursor = item_cursor;
            if (is_terminal) {
              state->producer_complete_ = true;
            }
            state->condition_.notify_all();
            return admission::admitted;
          }();

          // `stopped` means another thread already terminated the stream, so no
          // decision was made about this item and there is nothing to report.
          if (_on_admission && outcome != admission::stopped) {
            _on_admission(item_cursor, outcome == admission::admitted);
          }
          if (outcome != admission::admitted) {
            return;
          }
          if (is_terminal) {
            return;
          }
        }
      }
    } catch (...) {
      fail(make_stream_error(stream_error_code::internal, "stream source callback threw"));
    }
  }

public:
  /**
   * @brief Construct a bounded adapter over one durable replay source.
   * @param limits Per-subscriber queue, replay-page, and keepalive bounds.
   * @param subscribe Establishes a hint subscription and returns its lifetime.
   * @param high_water Captures the durable high-water mark after subscription.
   * @param replay Reads a bounded page in an exclusive/inclusive cursor range.
   * @param cursor Extracts the durable cursor from an item.
   * @param serialized_size Measures the item's exact serialized queue bytes.
   * @param terminal Identifies the final possible domain item.
   * @param complete Reports that the source can never advance past a cursor.
   * @param on_admission Test-only post-decision observation point. Defaults to
   *        unset, in which case the adapter never calls it and the parameter has
   *        no effect on production behavior.
   */
  bounded_replay_stream(bounded_stream_limits limits, subscribe_source subscribe, high_water_source high_water,
                        replay_source replay, cursor_source cursor, serialized_size_source serialized_size,
                        terminal_source terminal, completion_source complete, admission_observer on_admission = {})
      : _limits(limits), _subscribe(std::move(subscribe)), _high_water(std::move(high_water)), _replay(std::move(replay)),
        _cursor(std::move(cursor)), _serialized_size(std::move(serialized_size)), _terminal(std::move(terminal)),
        _complete(std::move(complete)), _on_admission(std::move(on_admission)) {
  }

  /**
   * @brief Deliver replay and live records until terminal completion or failure.
   * @param after_cursor Exclusive durable resume cursor supplied by the caller.
   * @param consumer Receives durable items and non-mutating keepalives.
   * @param stop Caller cancellation token.
   * @param deadline Absolute steady-clock deadline for the stream.
   * @return Success after a terminal item or an already-complete source, or a
   *         typed failure.
   */
  [[nodiscard]] auto run(stream_cursor after_cursor, const sink& consumer, std::stop_token stop,
                         std::chrono::steady_clock::time_point deadline) const -> std::expected<void, stream_error> {
    if (!valid() || !consumer || deadline <= std::chrono::steady_clock::now()) {
      return std::unexpected(
          make_stream_error(stream_error_code::invalid_argument, "bounded stream configuration is invalid", after_cursor));
    }
    if (stop.stop_requested()) {
      return std::unexpected(make_stream_error(stream_error_code::cancelled, "stream cancelled", after_cursor));
    }

    auto state                                           = std::make_shared<shared_state>();
    state->delivered_cursor_                             = after_cursor;
    state->hinted_high_water_                            = after_cursor;
    std::weak_ptr                             weak_state = state;
    std::expected<subscription, stream_error> subscribed;
    try {
      subscribed = _subscribe([weak_state](stream_cursor cursor) {
        if (auto active = weak_state.lock()) {
          std::scoped_lock lock(active->mutex_);
          if (cursor > active->hinted_high_water_) {
            active->hinted_high_water_ = cursor;
            active->condition_.notify_all();
          }
        }
      });
    } catch (...) {
      return std::unexpected(make_stream_error(stream_error_code::internal, "stream subscription callback threw", after_cursor));
    }
    if (!subscribed) {
      auto failure = std::move(subscribed.error());
      failure.stamp_last_committed_cursor(after_cursor);
      return std::unexpected(std::move(failure));
    }
    if (!*subscribed) {
      return std::unexpected(
          make_stream_error(stream_error_code::source_failure, "stream source returned an empty subscription", after_cursor));
    }

    std::expected<stream_cursor, stream_error> captured;
    try {
      captured = _high_water();
    } catch (...) {
      return std::unexpected(make_stream_error(stream_error_code::internal, "stream high-water callback threw", after_cursor));
    }
    if (!captured) {
      auto failure = std::move(captured.error());
      failure.stamp_last_committed_cursor(after_cursor);
      return std::unexpected(std::move(failure));
    }
    if (*captured < after_cursor) {
      return std::unexpected(make_stream_error(stream_error_code::invalid_cursor,
                                               "resume cursor is ahead of the durable high-water mark", after_cursor));
    }
    {
      std::scoped_lock lock(state->mutex_);
      state->hinted_high_water_ = std::max(state->hinted_high_water_, *captured);
    }

    // The stop callback must serialize against the shared-state mutex before it
    // notifies. Both the producer and the consumer evaluate `stop_requested()`
    // as part of a wait predicate under that mutex; a bare `notify_all` can land
    // in the window after a waiter reads the not-yet-requested token but before
    // it blocks, stranding that waiter until its deadline instead of cancelling
    // promptly. Taking and releasing the lock closes the window.
    std::stop_callback wake_on_stop(stop, [state] {
      {
        std::scoped_lock lock(state->mutex_);
      }
      state->condition_.notify_all();
    });
    std::jthread       producer([this, state, after_cursor, deadline, stop](std::stop_token thread_stop) {
      produce(state, after_cursor, deadline, thread_stop, stop);
    });

    auto stop_producer = [&] {
      {
        std::scoped_lock lock(state->mutex_);
        if (!state->producer_complete_ && !state->failure_) {
          fail_locked(*state, make_stream_error(stream_error_code::cancelled, "stream cancelled"));
        }
      }
      producer.request_stop();
      state->condition_.notify_all();
      producer.join();
    };

    while (true) {
      std::optional<queued_item>  delivery;
      std::optional<stream_error> finished;
      bool                        emit_keepalive = false;
      {
        std::unique_lock lock(state->mutex_);
        if (stop.stop_requested()) {
          fail_locked(*state, make_stream_error(stream_error_code::cancelled, "stream cancelled"));
        } else if (std::chrono::steady_clock::now() >= deadline) {
          fail_locked(*state, make_stream_error(stream_error_code::deadline_exceeded, "stream deadline exceeded"));
        }

        if (!state->queue_.empty() && !state->failure_) {
          delivery = std::move(state->queue_.front());
          state->queue_.pop_front();
          state->queued_bytes_ -= delivery->bytes_;
        } else if (state->failure_) {
          finished = state->failure_;
        } else if (state->producer_complete_) {
          break;
        } else {
          const auto keepalive_at = std::min(deadline, std::chrono::steady_clock::now() + _limits.keepalive_interval_);
          const auto woke         = state->condition_.wait_until(lock, keepalive_at, [&] {
            return !state->queue_.empty() || state->failure_.has_value() || state->producer_complete_ || stop.stop_requested();
          });
          emit_keepalive          = !woke && std::chrono::steady_clock::now() < deadline;
        }
      }

      if (finished) {
        stop_producer();
        return std::unexpected(std::move(*finished));
      }
      if (delivery) {
        bool accepted{};
        try {
          accepted = consumer(stream_record<Item>{
              .kind_ = stream_record_kind::item, .cursor_ = delivery->cursor_, .item_ = std::move(delivery->item_)});
        } catch (...) {
          std::scoped_lock lock(state->mutex_);
          cancel_by_consumer_locked(*state, make_stream_error(stream_error_code::internal, "stream consumer callback threw"));
          continue;
        }
        {
          std::scoped_lock lock(state->mutex_);
          if (accepted) {
            state->delivered_cursor_ = delivery->cursor_;
            if (state->failure_) {
              state->failure_->stamp_last_committed_cursor(delivery->cursor_);
            }
          } else {
            cancel_by_consumer_locked(*state,
                                      make_stream_error(stream_error_code::cancelled, "stream consumer cancelled delivery"));
          }
        }
        continue;
      }
      if (emit_keepalive) {
        stream_cursor cursor{};
        {
          std::scoped_lock lock(state->mutex_);
          cursor = state->delivered_cursor_;
        }
        bool accepted{};
        try {
          accepted =
              consumer(stream_record<Item>{.kind_ = stream_record_kind::keepalive, .cursor_ = cursor, .item_ = std::nullopt});
        } catch (...) {
          std::scoped_lock lock(state->mutex_);
          cancel_by_consumer_locked(*state, make_stream_error(stream_error_code::internal, "stream consumer callback threw"));
          continue;
        }
        if (!accepted) {
          std::scoped_lock lock(state->mutex_);
          cancel_by_consumer_locked(*state,
                                    make_stream_error(stream_error_code::cancelled, "stream consumer cancelled delivery"));
        }
      }
    }

    stop_producer();
    return {};
  }
};

} // namespace centurion::daemon
