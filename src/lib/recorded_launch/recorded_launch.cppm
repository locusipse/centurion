/**
 * @file
 * @brief A supervised launch that leaves ledger evidence and holds the workspace lease.
 *
 * The store has the command execution ledger and the one-lease-per-workspace
 * rule (ADR-0059); the supervisor runs the child (ADR-0058). This module is
 * the one place that joins them, so every handler that launches a process,
 * the stock `command.exec` and the provider family alike, records the same
 * evidence the same way:
 *
 * 1. Take the workspace lease and record the execution row in one
 *    transaction, before anything is spawned. Contention records a
 *    `workspace_busy` row and spawns nothing (tech spec D13: no queueing).
 * 2. Run the child off the caller's executor (`async::offload`), since a run
 *    may last its whole deadline.
 * 3. Record the outcome and release the lease in one transaction, on every
 *    terminal path, spawn failure included.
 *
 * What the outcome MEANS (completed, failed, cancelled) is the caller's to
 * say through `classify`: a command's exit status and a provider's parsed
 * stream decide differently.
 */
export module centurion.recorded_launch;

import centurion.async;
import centurion.exec;
import centurion.store;
import std;

export namespace centurion::recorded_launch {

/** @brief Who is launching what, for the ledger. */
struct launch_record {
  store::options             database_;                                    /**< Opened for this launch only. */
  std::string                activity_id_;                                 /**< Owning logical activity. */
  std::string                attempt_id_;                                  /**< The attempt running it. */
  std::optional<std::string> workspace_id_;                                /**< Leased workspace, when it runs in one. */
  store::command_kind        kind_{};                                      /**< Command or provider agent. */
  std::string                policy_entry_name_;                           /**< Projected policy entry it was admitted under. */
  std::string                policy_digest_;                               /**< That revision's digest. */
  store::network_access      network_access_{store::network_access::none}; /**< Authorized network posture. */
  std::optional<std::string> model_{};                                     /**< Provider model, when named (migration 0037). */
};

/** @brief How a launch ended, before and after the ledger. */
struct recorded_outcome {
  std::string                          execution_id_;     /**< The ledger row. */
  bool                                 workspace_busy_{}; /**< The lease was held; nothing ran. */
  std::optional<exec::command_outcome> process_;          /**< What the supervisor saw, when it ran. */
  std::optional<exec::error>           spawn_error_;      /**< Why it could not start, when it could not. */
};

/** @brief The caller's reading of a finished child, for `terminal_class`. */
using classifier = std::function<store::command_terminal_class(const exec::command_outcome&)>;

/**
 * @brief What runs the child: `exec::run` unless a caller supplies another.
 *
 * A seam for outcomes no real launch can be made to produce on demand, such
 * as a force termination the supervisor could not confirm.
 */
using runner =
    std::function<std::expected<exec::command_outcome, exec::error>(const exec::command_request&, const exec::launch_observer&)>;

/**
 * @brief Launch `request` under the lease and ledger, and record how it ended.
 * @param record Who is launching what.
 * @param request The supervised command.
 * @param observer Hooks and cancellation handed to the supervisor.
 * @param classify The caller's terminal class for a child that ran.
 * @param usage_json Provider usage to record with the outcome, when any.
 * @param run What runs the child; empty means `exec::run`.
 * @return The outcome, or why the ledger itself could not be written. A
 *   ledger failure before spawn spawns nothing.
 *
 * `observer` must outlive the returned task: the supervisor calls its hooks
 * from the launch's own thread.
 */
[[nodiscard]] auto launch(launch_record record, exec::command_request request, const exec::launch_observer& observer,
                          classifier classify, std::function<std::optional<std::string>()> usage_json = {}, runner run = {})
    -> async::task<std::expected<recorded_outcome, std::string>>;

/** @brief Why a workspace could not be resolved for a run. */
enum class workspace_refusal : std::uint8_t {
  ledger_unavailable, /**< The store could not be read. */
  unowned_run,        /**< The run has no admitting principal to act as. */
  unknown_workspace,  /**< Not registered, not active, or not the owner's: indistinguishable on purpose. */
};

/** @brief A workspace refusal and a diagnostic safe to show the caller. */
struct workspace_resolution_error {
  workspace_refusal refusal_{}; /**< Which refusal. */
  std::string       message_;   /**< What happened, naming nothing another principal owns. */
};

/**
 * @brief The principal that admitted the run: its root run's bundle admission.
 * @return The principal, nothing for a run no principal admitted, or why the
 *   store could not be read.
 */
[[nodiscard]] auto run_owner(store::database& database, std::string_view run_id)
    -> std::expected<std::optional<std::string>, std::string>;

/**
 * @brief Resolve `workspace_id` as the principal that admitted the run.
 *
 * The owner is the root run's bundle admission's principal. A run no
 * principal admitted has no owner and is refused. Another principal's
 * workspace, an unregistered one, and an inactive one are all refused
 * alike, so an answer never reveals whether someone else's workspace
 * exists. Shared by every launch that runs in a workspace: the provider
 * family and `command.exec@2`.
 */
[[nodiscard]] auto resolve_owned_workspace(store::database& database, std::string_view run_id, std::string_view workspace_id)
    -> std::expected<store::workspace, workspace_resolution_error>;

/**
 * @brief The canonical digest of an argv: SHA-256 over the executable and
 *   each argument, NUL-separated, so no two argvs share a digest by
 *   concatenation.
 */
[[nodiscard]] auto argument_digest(const exec::command_request& request) -> std::string;

} // namespace centurion::recorded_launch
