/**
 * @file
 * @brief Implements the recorded launch: lease and ledger around a supervised run.
 * @see centurion.recorded_launch
 */
module centurion.recorded_launch;

import centurion.async;
import centurion.crypto;
import centurion.exec;
import centurion.store;
import std;

namespace centurion::recorded_launch {
namespace {

auto now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

auto outcome_for(store::command_terminal_class terminal, const exec::command_outcome* process, std::optional<std::string> usage)
    -> store::command_execution_outcome {
  store::command_execution_outcome outcome;
  outcome.terminal_class_ = terminal;
  outcome.usage_json_     = std::move(usage);
  outcome.completed_at_   = now();
  if (process != nullptr) {
    // What wait() returned, not what the disposition implies: a child the
    // supervisor stopped or timed out may still have exited with a status.
    if (process->termination_signal_ != 0) {
      outcome.termination_signal_ = process->termination_signal_;
    } else {
      outcome.exit_status_ = process->exit_status_;
    }
    // ADR-0072: a group the supervisor could not confirm gone keeps the
    // workspace lease until the survivor check releases it.
    outcome.termination_unconfirmed_ = process->termination_ == exec::termination_confirmation::unconfirmed;
    outcome.standard_output_bytes_   = process->standard_output_.size();
    outcome.standard_error_bytes_    = process->standard_error_.size();
    outcome.output_truncated_        = process->output_truncated_;
    outcome.error_truncated_         = process->error_truncated_;
    // The staged key is recorded for inspection (migration 0037).
    if (process->transcript_) {
      outcome.transcript_staged_key_ = process->transcript_->object_key_;
    }
    // `transcript_artifact_id` references a PUBLISHED artifact (migration
    // 0029). A staged transcript is not one yet, so its key stays with the
    // caller's result until publication writes an artifact row.
  }
  return outcome;
}

} // namespace

auto run_owner(store::database& database, std::string_view run_id) -> std::expected<std::optional<std::string>, std::string> {
  store::workflow_repository workflows(database);
  auto                       run = workflows.run(run_id);
  if (!run) {
    return std::unexpected(std::string(run.error().message()));
  }
  if (!*run) {
    return std::optional<std::string>{};
  }
  store::bundle_repository bundles(database);
  auto                     admission = bundles.admission((*run)->root_run_id_);
  if (!admission) {
    return std::unexpected(std::string(admission.error().message()));
  }
  return *admission ? std::optional<std::string>{(*admission)->principal_} : std::optional<std::string>{};
}

auto resolve_owned_workspace(store::database& database, std::string_view run_id, std::string_view workspace_id)
    -> std::expected<store::workspace, workspace_resolution_error> {
  auto found = run_owner(database, run_id);
  if (!found) {
    return std::unexpected(
        workspace_resolution_error{.refusal_ = workspace_refusal::ledger_unavailable, .message_ = found.error()});
  }
  const auto& owner = *found;
  if (!owner) {
    return std::unexpected(workspace_resolution_error{.refusal_ = workspace_refusal::unowned_run,
                                                      .message_ = "a workspace can be named only in a run a principal admitted"});
  }
  store::workspace_repository workspaces(database);
  auto                        workspace = workspaces.get(*owner, workspace_id);
  if (!workspace || !*workspace || (*workspace)->status_ != store::workspace_status::active) {
    return std::unexpected(
        workspace_resolution_error{.refusal_ = workspace_refusal::unknown_workspace,
                                   .message_ = "the workspace is not registered, active, and owned by this run's principal"});
  }
  return std::move(**workspace);
}

auto argument_digest(const exec::command_request& request) -> std::string {
  std::string canonical = request.executable_.string();
  for (const auto& argument : request.arguments_) {
    canonical.push_back('\0');
    canonical += argument;
  }
  return crypto::sha256_hex(canonical);
}

auto launch(launch_record record, exec::command_request request, const exec::launch_observer& observer, classifier classify,
            std::function<std::optional<std::string>()> usage_json, runner run)
    -> async::task<std::expected<recorded_outcome, std::string>> {
  auto database = store::database::open(record.database_);
  if (!database) {
    co_return std::unexpected(std::format("open the ledger: {}", database.error().message()));
  }
  store::command_execution_repository ledger(*database);

  recorded_outcome       result;
  crypto::uuid_v7_source identities;
  result.execution_id_ = identities();

  const auto started = now();
  // The lease is advisory past this point (a waiter may not steal it), so its
  // bound is generous: the whole deadline, the grace, and a margin.
  const auto lease_expires = started + std::chrono::duration_cast<std::chrono::milliseconds>(
                                           request.deadline_ + request.termination_grace_ + std::chrono::minutes{1});
  auto       admission     = ledger.begin(
      store::command_execution_request{
          .id_                   = result.execution_id_,
          .activity_id_          = record.activity_id_,
          .attempt_id_           = record.attempt_id_,
          .workspace_id_         = record.workspace_id_,
          .kind_                 = record.kind_,
          .policy_entry_name_    = record.policy_entry_name_,
          .policy_digest_        = record.policy_digest_,
          .executable_path_      = request.executable_.string(),
          .argument_digest_      = argument_digest(request),
          .intent_operation_key_ = std::format("launch:{}", record.attempt_id_),
          .network_access_       = record.network_access_,
          .started_at_           = started,
          .model_                = record.model_,
      },
      lease_expires);
  if (!admission) {
    co_return std::unexpected(std::format("record the launch: {}", admission.error().message()));
  }
  if (!admission->admitted_) {
    // begin() recorded the workspace_busy row itself; nothing is spawned.
    result.workspace_busy_ = true;
    co_return result;
  }

  auto process = co_await async::offload(
      [&request, &observer, &run] { return run ? run(request, observer) : exec::run(request, observer); });

  store::command_execution_outcome outcome;
  if (!process) {
    result.spawn_error_ = process.error();
    outcome             = outcome_for(store::command_terminal_class::spawn_failed, nullptr, std::nullopt);
  } else {
    outcome         = outcome_for(classify(*process), &*process, usage_json ? usage_json() : std::nullopt);
    result.process_ = std::move(*process);
  }
  if (auto finished = ledger.finish(result.execution_id_, outcome); !finished) {
    co_return std::unexpected(std::format("record the outcome: {}", finished.error().message()));
  }
  co_return result;
}

} // namespace centurion::recorded_launch
