export module centurion.daemon.model_catalog_subscription;

import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Daemon-owned durable replay-to-live catalog revision feed. */
export class model_catalog_subscription {
  std::filesystem::path   _database_path;
  mutable std::mutex      _mutex;
  std::condition_variable _changed;
  std::uint64_t           _hint_sequence{};
  std::size_t             _active_consumers{};
  std::size_t             _maximum_consumers;

public:
  /**
   * @brief Construct a feed over one daemon database.
   * @param database_path Durable SQLite authority read by every subscriber.
   * @param maximum_consumers Maximum simultaneous live consumers.
   */
  explicit model_catalog_subscription(std::filesystem::path database_path, std::size_t maximum_consumers = 8U)
      : _database_path(std::move(database_path)), _maximum_consumers(maximum_consumers) {
  }

  /**
   * @brief Publish a post-commit wake-up hint without transferring authority.
   * @param sequence Committed durable revision sequence.
   */
  auto publish_hint(std::uint64_t sequence) -> void {
    {
      std::scoped_lock lock(_mutex);
      _hint_sequence = std::max(_hint_sequence, sequence);
    }
    _changed.notify_all();
  }

  /**
   * @brief Replay revisions after a cursor and follow later committed revisions without a handoff gap.
   * @param after_sequence Last durably reduced sequence.
   * @param consume Bounded synchronous consumer; false reports slow-consumer isolation.
   * @param stop Cancellation used to detach one subscriber.
   * @param replay_only Return after the current durable tail has been delivered.
   * @return Last delivered cursor, or a stable bounded failure.
   */
  auto follow(std::uint64_t after_sequence, const std::function<bool(const store::model_catalog_revision&)>& consume,
              std::stop_token stop = {}, bool replay_only = false) -> std::expected<std::uint64_t, std::string> {
    if (!consume)
      return std::unexpected("catalog revision consumer is empty");
    {
      std::scoped_lock lock(_mutex);
      if (_active_consumers >= _maximum_consumers)
        return std::unexpected("catalog revision consumer capacity exhausted");
      ++_active_consumers;
    }
    const std::unique_ptr<void, std::function<void(void*)>> release(this, [this](void*) {
      std::scoped_lock lock(_mutex);
      --_active_consumers;
    });
    auto                                                    cursor = after_sequence;
    for (;;) {
      auto database = store::database::open({.path_ = _database_path, .create_ = false});
      if (!database)
        return std::unexpected(std::string(database.error().message()));
      store::model_registry_repository repository(*database);
      auto                             revisions = repository.catalog_revisions_after(cursor, 128U);
      if (!revisions)
        return std::unexpected(std::string(revisions.error().message()));
      for (const auto& revision : *revisions) {
        if (revision.sequence_ != cursor + 1U)
          return std::unexpected("catalog revision stream has a durable gap");
        if (!consume(revision))
          return std::unexpected(std::format("catalog revision consumer rejected sequence {}; resume after_sequence={}",
                                             revision.sequence_, cursor));
        cursor = revision.sequence_;
      }
      if (revisions->size() == 128U)
        continue;
      if (replay_only)
        return cursor;
      std::unique_lock lock(_mutex);
      _changed.wait_for(lock, std::chrono::milliseconds(100), [&] { return stop.stop_requested() || _hint_sequence > cursor; });
      if (stop.stop_requested())
        return cursor;
    }
  }
};

} // namespace centurion::daemon
