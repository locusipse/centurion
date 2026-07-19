export module centurion.daemon.error;

import centurion.error;
import std;

namespace centurion::daemon {

/** @brief Stable classification for daemon engine lifecycle failures. */
export enum class error_code {
  invalid_configuration, /**< Engine configuration (database path, supervisor policy) is invalid. */
  invalid_state,         /**< A lifecycle call violates engine state (e.g. double initialize). */
  store,                 /**< Opening, migrating, or seeding the durable store failed. */
  recovery,              /**< Durable startup recovery, timer firing, or projection reconciliation failed. */
  registration,          /**< A builtin evaluator, activity, or prerequisite failed to register. */
  execution,             /**< A worker or supervisor failed to construct, dispatch, or drain work. */
  scope_stopped,         /**< The daemon scope rejected a supervisor or projector. */
  endpoint,              /**< `~/.centurion` layout, loopback port, or bearer-token resolution failed. */
  listener,              /**< The loopback TCP listener failed to start. */
  shutdown,              /**< Engine teardown left failures behind. */
};

/** @brief Classified daemon engine lifecycle error. */
export using error = centurion::basic_error<error_code>;

} // namespace centurion::daemon
