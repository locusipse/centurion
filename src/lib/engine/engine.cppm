export module centurion.engine;

import centurion.error;

import std;

namespace centurion {

/** @brief A single agent session tracked by the engine. */
export class session {
  std::string _id;

public:
  /** @brief Construct an empty session with no id. */
  session() = default;

  /**
   * @brief Construct a session with the given id.
   * @param id Unique identifier for the session.
   */
  explicit session(std::string id) : _id(std::move(id)) {
  }

  /**
   * @brief The session's unique identifier.
   * @return A view of the id, valid for the session's lifetime.
   */
  [[nodiscard]] auto id() const -> std::string_view {
    return _id;
  }
};

/**
 * @brief Core engine: owns and drives agent sessions.
 *
 * A pure module, consumed by the daemon and CLI.
 */
export class engine {
public:
  /** @brief Construct an engine with no active sessions. */
  engine() = default;

  /**
   * @brief Initialize the engine for session operations.
   * @return Success, or an initialization error.
   */
  auto initialize() -> std::expected<void, error>;

  /**
   * @brief Shut down the engine and release owned runtime state.
   * @return Success, or a shutdown error.
   */
  auto shutdown() -> std::expected<void, error>;
};

} // namespace centurion
