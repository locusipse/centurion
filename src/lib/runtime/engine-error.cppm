/**
 * @file
 * @brief Defines errors emitted by daemon composition and lifecycle operations.
 *
 * Engine startup, migration, listener, and supervision failures use this partition to report one stable error type to
 * the process entry point without exposing subsystem-specific exceptions.
 * @see centurion.daemon
 */
export module centurion.daemon:error;

import etc.error;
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
  listener,              /**< The loopback TCP listener failed to start. */
  shutdown,              /**< Engine teardown left failures behind. */
};

/** @brief Classified daemon engine lifecycle error. */
export using error = etc::basic_error<error_code>;

} // namespace centurion::daemon
