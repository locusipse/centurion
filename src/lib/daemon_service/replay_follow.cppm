/**
 * @file
 * @brief Defines the reusable replay-to-live watch transition algorithm.
 *
 * Run and console watches page durable events from a cursor, close the replay/live race, then consume notifications
 * while preserving monotonic progress, cancellation, and bounded retry behavior.
 * @see centurion.notify
 * @see centurion.daemon.bounded_stream
 */
export module centurion.daemon.replay_follow;

import std;

namespace centurion::daemon {

/**
 * @brief One bounded durable page of replay data in cursor order.
 * @tparam Item Durable item projected to the stream callback.
 */
export template <typename Item>
struct replay_page {
  std::vector<Item> items{};    /**< Ordered page payload. */
  bool              has_more{}; /**< True when another read should happen immediately. */
};

/**
 * @brief Deterministic replay-to-live helper with bounded page reads and a bounded
 *        consumer gate.
 *
 * The caller provides:
 * - `read(cursor)` for one bounded page of items after `cursor`,
 * - `consume(cursor, item)` to emit one item and report consumer exhaustion,
 * - `advance(item)` to compute the next cursor,
 * - `can_continue(item, cursor)` to indicate whether tail replay should continue,
 *   and
 * - `wait(cursor, token)` which returns `true` to continue waiting/reading.
 *
 * @tparam Read     Callable returning `std::expected<replay_page<Item>, Failure>`.
 * @tparam Consume  Callable returning `std::expected<void, Failure>`.
 * @tparam Advance  Callable returning the next cursor.
 * @tparam Continue Callable returning whether the stream remains active after
 *                  delivering this item.
 * @tparam Await    Callable returning `std::expected<bool, Failure>`; `true`
 *                  means continue the loop, `false` means clean exit.
 * @param initial_cursor First durable cursor to read after.
 * @param read          Bounded page producer.
 * @param consume       One-item durable-synchronous consumer.
 * @param advance       Cursor transition function.
 * @param can_continue  Returns false to end immediately after this item.
 * @param await         Wait/poll hook called when no immediate page data exists.
 * @param replay_only   Returns immediately after an initial replay tail.
 * @param stop          Cancellation token.
 * @return Last cursor on success, or failure carried from `read`/`consume`/
 *         `wait`.
 */
export template <typename Read, typename Consume, typename Advance, typename Continue, typename Await>
auto replay_to_live(std::uint64_t initial_cursor, Read&& read, Consume&& consume, Advance&& advance, Continue&& can_continue,
                    Await&& await, bool replay_only, std::stop_token stop)
    -> std::expected<std::uint64_t, typename std::invoke_result_t<Read&, std::uint64_t>::error_type> {
  using read_result_t = std::invoke_result_t<Read&, std::uint64_t>;
  using failure_t     = typename read_result_t::error_type;

  auto cursor = initial_cursor;
  while (true) {
    if (stop.stop_requested()) {
      return std::expected<std::uint64_t, failure_t>{cursor};
    }

    auto page = read(cursor);
    if (!page) {
      return std::unexpected(std::move(page.error()));
    }

    for (const auto& item : page->items) {
      if (stop.stop_requested()) {
        return std::expected<std::uint64_t, failure_t>{cursor};
      }
      if (auto delivered = consume(cursor, item); !delivered) {
        return std::unexpected(std::move(delivered.error()));
      }
      cursor = advance(item);
      if (!can_continue(item, cursor)) {
        return std::expected<std::uint64_t, failure_t>{cursor};
      }
    }

    if (page->has_more) {
      continue;
    }
    if (replay_only) {
      return std::expected<std::uint64_t, failure_t>{cursor};
    }

    auto proceed = await(cursor, stop);
    if (!proceed) {
      return std::unexpected(std::move(proceed.error()));
    }
    if (!*proceed) {
      return std::expected<std::uint64_t, failure_t>{cursor};
    }
  }
}

} // namespace centurion::daemon
