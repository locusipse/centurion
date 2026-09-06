/**
 * @file
 * @brief Implements daemon recovery and structured worker supervision.
 *
 * The partition reopens recoverable workflows and activities, starts bounded child loops, observes failures, and
 * coordinates cancellation and shutdown for the engine composition root.
 * @see centurion.daemon
 * @see centurion.workflow
 */
module;

#include <console_engine.hpp>

export module centurion.daemon:supervision;

import :support;

import centurion.activity;
import centurion.async;
import centurion.crypto;
import etc.log;
import centurion.store;
import centurion.workflow;
import std;

import centurion.daemon.model;

namespace centurion::daemon {

/** @brief Counts the recovery decisions made while reopening nonterminal workflows. */
export struct recovery_summary {
  std::size_t scanned_{};     /**< Nonterminal runs examined. */
  std::size_t interrupted_{}; /**< Previously running runs moved to suspended. */
  std::size_t resumed_{};     /**< Suspended auto-resume runs made runnable. */
  std::size_t admitted_{};    /**< Pending runs admitted as runnable. */
  std::size_t runnable_{};    /**< Runs ready for workflow evaluation after recovery. */
  std::size_t deferred_{};    /**< Runs retained for an outstanding control or non-runnable state. */
};

/**
 * @brief Reopen every nonterminal workflow and derive its recoverable state.
 * @param workflows Durable workflow repository to inspect and transition.
 * @param identifiers Source for recovery event identities.
 * @return Recovery counts, or the durable-store failure that prevented recovery.
 */
export auto recover_workflows(store::workflow_repository& workflows, crypto::uuid_v7_source& identifiers)
    -> std::expected<recovery_summary, store::error> {
  auto runs = workflows.non_terminal_runs();
  if (!runs) {
    return std::unexpected(std::move(runs.error()));
  }
  recovery_summary summary{.scanned_ = runs->size()};
  for (auto& run : *runs) {
    if (run.control_intent_) {
      ++summary.deferred_;
      continue;
    }
    if (run.status_ == store::run_status::running) {
      auto suspended = workflows.transition_run(store::run_transition{
          .run_id_            = run.id_,
          .expected_status_   = store::run_status::running,
          .expected_sequence_ = run.last_event_sequence_,
          .target_status_     = store::run_status::suspended,
          .result_json_       = std::nullopt,
          .error_json_ =
              R"json({"class":"daemon_restart","message":"workflow evaluation was interrupted","schema_version":1})json",
          .event_id_           = identifiers(),
          .event_type_         = "workflow.suspended",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = R"json({"reason":"daemon_restart","schema_version":1})json",
          .created_at_         = utc_now(),
      });
      if (!suspended) {
        return std::unexpected(std::move(suspended.error()));
      }
      run = std::move(*suspended);
      ++summary.interrupted_;
    }
    if (run.status_ == store::run_status::suspended && run.auto_resume_) {
      auto resumed = workflows.transition_run(store::run_transition{
          .run_id_             = run.id_,
          .expected_status_    = store::run_status::suspended,
          .expected_sequence_  = run.last_event_sequence_,
          .target_status_      = store::run_status::runnable,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = identifiers(),
          .event_type_         = "workflow.resumed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = R"json({"reason":"daemon_restart","schema_version":1})json",
          .created_at_         = utc_now(),
      });
      if (!resumed) {
        return std::unexpected(std::move(resumed.error()));
      }
      run = std::move(*resumed);
      ++summary.resumed_;
    }
    if (run.status_ == store::run_status::pending) {
      auto admitted = workflows.transition_run(store::run_transition{
          .run_id_             = run.id_,
          .expected_status_    = store::run_status::pending,
          .expected_sequence_  = run.last_event_sequence_,
          .target_status_      = store::run_status::runnable,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = identifiers(),
          .event_type_         = "workflow.status_changed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = "{}",
          .created_at_         = utc_now(),
      });
      if (!admitted) {
        return std::unexpected(std::move(admitted.error()));
      }
      run = std::move(*admitted);
      ++summary.admitted_;
    }
    if (run.status_ == store::run_status::runnable) {
      ++summary.runnable_;
    } else {
      ++summary.deferred_;
    }
  }
  return summary;
}

/**
 * @brief Apply durable pause and cancellation controls to live workers.
 * @param controls Durable control repository to inspect and quiesce.
 * @param workflows Workflow worker receiving stop requests.
 * @param activities Activity worker receiving cancellation requests.
 * @param identifiers Source for quiescence event identities.
 * @return Success after every controlled run is reconciled, or a stable diagnostic.
 */
export auto reconcile_run_controls(store::run_control_repository& controls, workflow::workflow_worker& workflows,
                                   activity::activity_worker& activities, crypto::uuid_v7_source& identifiers)
    -> std::expected<void, std::string> {
  auto controlled = controls.controlled_runs();
  if (!controlled)
    return std::unexpected(std::string(controlled.error().message()));
  std::set<std::string>           pause_roots;
  std::unordered_set<std::string> evaluator_drained;
  for (const auto& entry : *controlled) {
    workflows.request_stop(entry.run_.id_);
    if (workflows.evaluator_drained(entry.run_.id_))
      evaluator_drained.insert(entry.run_.id_);
    if (entry.run_.control_intent_ == store::run_control_intent::cancel) {
      activities.request_stop_run(entry.run_.id_);
    } else if (entry.run_.control_origin_run_id_) {
      pause_roots.insert(*entry.run_.control_origin_run_id_);
    }
  }
  for (const auto& root : pause_roots) {
    auto quiesced = controls.quiesce(store::run_quiescence_request{
        .run_id_                    = root,
        .correlation_id_            = root,
        .quiesced_at_               = utc_now(),
        .evaluator_drained_run_ids_ = evaluator_drained,
        .event_factory_ = [&identifiers, root](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                               std::uint64_t control_generation,
                                               std::uint64_t) -> std::expected<store::run_control_event_values, store::error> {
          return store::run_control_event_values{
              .id_           = identifiers(),
              .payload_json_ = std::format(
                  R"json({{"schema_version":1,"control_generation":{},"control_origin_run_id":"{}","event_type":"{}"}})json",
                  control_generation, root, event_type)};
        }});
    if (!quiesced)
      return std::unexpected(std::string(quiesced.error().message()));
  }
  return {};
}

/**
 * @brief Drive an activity supervisor to completion and commit its terminal outcome.
 * @param supervisor Activity supervisor coroutine to run to completion.
 * @param outcome Shared terminal-outcome slot, `nullopt` until this commits it.
 * @param outcome_mutex Mutex guarding `outcome` (and its workflow counterpart).
 * @param on_terminal Optional hook invoked after the outcome commits and the lock releases;
 *                    `main.cpp` uses it to wake its shutdown condition variable (task
 *                    condvar-shutdown-wake) instead of polling `running()`.
 * @return A task that completes after the supervisor result has been committed.
 */
export auto run_supervisor(activity::activity_supervisor&                                       supervisor,
                           std::shared_ptr<std::optional<std::expected<void, activity::error>>> outcome,
                           std::shared_ptr<std::mutex> outcome_mutex, std::function<void()> on_terminal = {})
    -> async::task<void> {
  auto result = co_await supervisor.run();
  {
    std::scoped_lock lock(*outcome_mutex);
    *outcome = std::move(result);
  }
  if (on_terminal) {
    on_terminal();
  }
}

/**
 * @brief Drive a workflow supervisor to completion and commit its terminal outcome.
 * @param supervisor Workflow supervisor coroutine to run to completion.
 * @param outcome Shared terminal-outcome slot, `nullopt` until this commits it.
 * @param outcome_mutex Mutex guarding `outcome` (and its activity counterpart).
 * @param on_terminal Optional hook invoked after the outcome commits and the lock releases;
 *                    `main.cpp` uses it to wake its shutdown condition variable (task
 *                    condvar-shutdown-wake) instead of polling `running()`.
 * @return A task that completes after the supervisor result has been committed.
 */
export auto run_supervisor(workflow::workflow_supervisor&                                       supervisor,
                           std::shared_ptr<std::optional<std::expected<void, workflow::error>>> outcome,
                           std::shared_ptr<std::mutex> outcome_mutex, std::function<void()> on_terminal = {})
    -> async::task<void> {
  auto result = co_await supervisor.run();
  {
    std::scoped_lock lock(*outcome_mutex);
    *outcome = std::move(result);
  }
  if (on_terminal) {
    on_terminal();
  }
}

/**
 * @brief Reconcile console terminal projections until the runtime requests cancellation.
 * @param consoles Console engine whose terminal projections are reconciled.
 * @param poll_interval Delay between reconciliation attempts.
 * @return A task that finishes when cancellation is observed.
 */
export auto run_console_projection(service::console_engine& consoles, std::chrono::milliseconds poll_interval)
    -> async::task<void> {
  const auto cancellation = co_await async::current_stop_token();
  while (!cancellation.stop_requested()) {
    if (auto reconciled = consoles.reconcile(); !reconciled) {
      etc::log::error("continuous console terminal projection failed: {}", reconciled.error().message());
    }
    if (co_await async::sleep_for(poll_interval) == async::wait_status::cancelled)
      break;
  }
}

} // namespace centurion::daemon
