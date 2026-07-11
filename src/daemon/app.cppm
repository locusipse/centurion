export module centurion.daemon;

import std;

namespace centurion::daemon {

/** @brief Operational mode selected for one daemon invocation. */
export enum class run_mode {
  continuous,   /**< Poll and execute until a process shutdown signal arrives. */
  once,         /**< Drain currently claimable activities and then exit. */
  migrate_only, /**< Apply checked migrations and exit without starting workers. */
};

/** @brief Minimal daemon configuration used before the full configuration layer. */
export struct configuration {
  std::filesystem::path      database_path_;               /**< SQLite database path. */
  run_mode                   mode_{run_mode::continuous};  /**< Invocation lifecycle mode. */
  std::size_t                max_activity_concurrency_{4}; /**< Logical activity admission bound. */
  std::size_t                max_workflow_concurrency_{1}; /**< Workflow evaluation admission bound. */
  std::chrono::milliseconds  activity_poll_interval_{250}; /**< Durable supervisor polling interval. */
  std::stop_token            shutdown_token_{};            /**< Optional embedded-lifecycle cancellation. */
  bool                       start_run_{false};            /**< Start the builtin workflow through the embedded service. */
  std::string                start_input_json_{"{}"};      /**< Canonical JSON input for the embedded start. */
  std::optional<std::string> start_request_id_{};          /**< Optional UUIDv7 idempotency key for the embedded start. */
};

/**
 * @brief Run the configured daemon lifecycle.
 * @param configuration Store, mode, and supervisor policies.
 * @return Success or a human-readable startup/runtime failure.
 */
export auto run(configuration configuration) -> std::expected<void, std::string>;

/**
 * @brief Parse command-line arguments and run the daemon.
 * @param argc Argument count, as received by `main`.
 * @param argv Argument vector, as received by `main`.
 * @return Process exit code.
 */
export auto run(int argc, char** argv) -> int;

} // namespace centurion::daemon
