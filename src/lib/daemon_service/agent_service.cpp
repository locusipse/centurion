/**
 * @file
 * @brief Implements bounded generalized-agent-turn inspection RPCs.
 *
 * Requests are authorized against run ownership and projected from durable turn and tool-call repositories into the
 * versioned `centurion.v1` agent contract.
 * @see agent_service.hpp
 * @see run_service.hpp
 */
#include "agent_service.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>

import centurion.store;
import centurion.crypto;
import etc.json;

namespace centurion::service {
namespace {

constexpr std::size_t maximum_projection_items = 256U;

auto service_error(store::error failure) -> error {
  switch (failure.code()) {
  case store::error_code::exhausted:
    return {error_code::resource_exhausted, std::string(failure.message())};
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return {error_code::invalid_argument, std::string(failure.message())};
  case store::error_code::not_found:
    return {error_code::not_found, std::string(failure.message())};
  case store::error_code::already_exists:
    return {error_code::already_exists, std::string(failure.message())};
  case store::error_code::conflict:
  case store::error_code::invalid_state:
    return {error_code::failed_precondition, std::string(failure.message())};
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
  case store::error_code::closed:
    return {error_code::internal, "generalized turn inspection is unavailable"};
  }
  std::unreachable();
}

auto protobuf_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds = std::chrono::floor<std::chrono::seconds>(value);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds).count()));
  return result;
}

auto turn_status(store::agent_turn_status value) noexcept -> ::centurion::v1::AgentTurnStatus {
  using enum store::agent_turn_status;
  switch (value) {
  case prepared:
    return ::centurion::v1::AGENT_TURN_STATUS_PREPARED;
  case model_pending:
    return ::centurion::v1::AGENT_TURN_STATUS_MODEL_PENDING;
  case model_streaming:
    return ::centurion::v1::AGENT_TURN_STATUS_MODEL_STREAMING;
  case tool_calls_pending:
    return ::centurion::v1::AGENT_TURN_STATUS_TOOL_CALLS_PENDING;
  case tool_results_recorded:
    return ::centurion::v1::AGENT_TURN_STATUS_TOOL_RESULTS_RECORDED;
  case response_complete:
    return ::centurion::v1::AGENT_TURN_STATUS_RESPONSE_COMPLETE;
  case response_partial:
    return ::centurion::v1::AGENT_TURN_STATUS_RESPONSE_PARTIAL;
  case response_ambiguous:
    return ::centurion::v1::AGENT_TURN_STATUS_RESPONSE_AMBIGUOUS;
  case failed:
    return ::centurion::v1::AGENT_TURN_STATUS_FAILED;
  case cancelled:
    return ::centurion::v1::AGENT_TURN_STATUS_CANCELLED;
  case deadline_exceeded:
    return ::centurion::v1::AGENT_TURN_STATUS_DEADLINE_EXCEEDED;
  }
  std::unreachable();
}

auto checkpoint_kind(store::agent_turn_checkpoint_kind value) noexcept -> ::centurion::v1::AgentCheckpointKind {
  using enum store::agent_turn_checkpoint_kind;
  switch (value) {
  case input:
    return ::centurion::v1::AGENT_CHECKPOINT_KIND_INPUT;
  case tool_results:
    return ::centurion::v1::AGENT_CHECKPOINT_KIND_TOOL_RESULTS;
  case handoff:
    return ::centurion::v1::AGENT_CHECKPOINT_KIND_HANDOFF;
  case response:
    return ::centurion::v1::AGENT_CHECKPOINT_KIND_RESPONSE;
  }
  std::unreachable();
}

auto attempt_status(const store::model_attempt& attempt) noexcept -> ::centurion::v1::AgentAttemptStatus {
  using enum store::model_attempt_status;
  switch (attempt.status_) {
  case running:
    return attempt.provider_request_id_ ? ::centurion::v1::AGENT_ATTEMPT_STATUS_DISPATCHED
                                        : ::centurion::v1::AGENT_ATTEMPT_STATUS_PREPARED;
  case completed:
    return ::centurion::v1::AGENT_ATTEMPT_STATUS_SUCCEEDED;
  case failed:
    return ::centurion::v1::AGENT_ATTEMPT_STATUS_FAILED;
  case cancelled:
    return ::centurion::v1::AGENT_ATTEMPT_STATUS_CANCELLED;
  case ambiguous:
    return ::centurion::v1::AGENT_ATTEMPT_STATUS_AMBIGUOUS;
  }
  std::unreachable();
}

auto tool_status(store::tool_call_status value) noexcept -> ::centurion::v1::AgentToolCallStatus {
  using enum store::tool_call_status;
  switch (value) {
  case accepted:
  case pending:
    return ::centurion::v1::AGENT_TOOL_CALL_STATUS_ADMITTED;
  case dispatched:
    return ::centurion::v1::AGENT_TOOL_CALL_STATUS_DISPATCHED;
  case succeeded:
    return ::centurion::v1::AGENT_TOOL_CALL_STATUS_SUCCEEDED;
  case failed:
    return ::centurion::v1::AGENT_TOOL_CALL_STATUS_FAILED;
  }
  std::unreachable();
}

auto budget(std::string_view json) -> std::expected<::centurion::v1::AgentBudget, error> {
  auto document = etc::json::document::parse(json);
  if (!document)
    return std::unexpected(error(error_code::failed_precondition, "generalized turn budget authority is corrupt"));
  const auto read = [&](std::string_view pointer) -> std::optional<std::uint64_t> {
    auto value = document->at_pointer(pointer);
    if (!value)
      return std::nullopt;
    auto number = value->get<std::uint64_t>();
    if (!number)
      return std::nullopt;
    return *number;
  };
  const auto attempts  = read("/maximum_attempts");
  const auto tokens    = read("/maximum_tokens");
  const auto calls     = read("/maximum_tool_calls");
  const auto fallbacks = read("/maximum_fallbacks");
  const auto wall      = read("/maximum_wall_time_ms");
  if (!attempts || !tokens || !calls || !fallbacks || !wall || *attempts > UINT32_MAX || *calls > UINT32_MAX ||
      *fallbacks > UINT32_MAX)
    return std::unexpected(error(error_code::failed_precondition, "generalized turn budget authority is corrupt"));
  ::centurion::v1::AgentBudget result;
  result.set_attempts(static_cast<std::uint32_t>(*attempts));
  result.set_output_tokens(*tokens);
  result.set_tool_calls(static_cast<std::uint32_t>(*calls));
  result.set_fallbacks(static_cast<std::uint32_t>(*fallbacks));
  result.set_wall_time_milliseconds(*wall);
  return result;
}

struct view_selection {
  bool turn{true};
  bool checkpoints{true};
  bool attempts{true};
  bool tools{true};
  bool fallbacks{true};
  bool usage{true};
};

auto selected_view(const ::google::protobuf::FieldMask& mask) -> std::expected<view_selection, error> {
  if (mask.paths().empty())
    return view_selection{};
  view_selection        result{false, false, false, false, false, false};
  std::set<std::string> seen;
  for (const auto& path : mask.paths()) {
    if (!seen.insert(path).second)
      return std::unexpected(error(error_code::invalid_argument, "agent turn view contains a duplicate path"));
    if (path == "turn")
      result.turn = true;
    else if (path == "checkpoints")
      result.checkpoints = true;
    else if (path == "attempts")
      result.attempts = true;
    else if (path == "tool_calls")
      result.tools = true;
    else if (path == "fallbacks")
      result.fallbacks = true;
    else if (path == "aggregate_usage")
      result.usage = true;
    else
      return std::unexpected(error(error_code::invalid_argument, "agent turn view contains an unsupported path"));
  }
  return result;
}

} // namespace

agent_service::agent_service(store::agent_turn_repository& turns, store::tool_call_repository& tools,
                             store::workflow_repository& runs) noexcept
    : _turns(&turns), _tools(&tools), _runs(&runs) {
}

auto agent_service::get(const ::centurion::v1::GetAgentTurnRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::GetAgentTurnResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  auto view = selected_view(request.view());
  if (!view)
    return std::unexpected(std::move(view.error()));
  auto aggregate = _turns->inspect(principal, request.turn_id(), request.console_session_id());
  if (!aggregate)
    return std::unexpected(service_error(std::move(aggregate.error())));
  if (!*aggregate)
    return std::unexpected(error(error_code::not_found, "agent turn was not found"));

  std::optional<store::workflow_run> run;
  if (view->turn) {
    auto loaded = _runs->run((**aggregate).turn_.run_id_);
    if (!loaded)
      return std::unexpected(service_error(std::move(loaded.error())));
    if (!*loaded)
      return std::unexpected(error(error_code::failed_precondition, "agent turn run authority is missing"));
    run = std::move(**loaded);
  }

  std::vector<store::tool_call> calls;
  if (view->tools) {
    auto loaded = _tools->for_session((**aggregate).turn_.session_id_);
    if (!loaded)
      return std::unexpected(service_error(std::move(loaded.error())));
    calls = std::move(*loaded);
    std::erase_if(calls, [&](const auto& call) { return call.turn_id_ != std::optional{request.turn_id()}; });
    std::ranges::sort(calls, {}, [](const auto& call) { return std::tie(call.batch_ordinal_, call.batch_position_, call.id_); });
  }
  std::size_t prior_batch{};
  std::size_t prior_position{};
  for (const auto& call : calls) {
    if (!call.input_checkpoint_id_ || !call.batch_ordinal_ || !call.batch_position_ ||
        (prior_batch == 0U && (*call.batch_ordinal_ != 1U || *call.batch_position_ != 1U)) ||
        (prior_batch != 0U &&
         ((*call.batch_ordinal_ == prior_batch && *call.batch_position_ != prior_position + 1U) ||
          (*call.batch_ordinal_ > prior_batch && (*call.batch_ordinal_ != prior_batch + 1U || *call.batch_position_ != 1U)) ||
          *call.batch_ordinal_ < prior_batch)))
      return std::unexpected(error(error_code::failed_precondition, "generalized tool lineage is incomplete"));
    prior_batch    = *call.batch_ordinal_;
    prior_position = *call.batch_position_;
  }

  const auto fallback_count =
      static_cast<std::size_t>(std::ranges::count((**aggregate).attempts_, store::model_routing_reason::failover,
                                                  [](const auto& attempt) { return attempt.attempt_.routing_reason_; }));
  std::size_t selected_items{};
  const auto  select_items = [&](std::size_t count) {
    if (count > maximum_projection_items - selected_items)
      return false;
    selected_items += count;
    return true;
  };
  if ((view->checkpoints && !select_items((**aggregate).checkpoints_.size())) ||
      (view->attempts && !select_items((**aggregate).attempts_.size())) ||
      (view->attempts &&
       std::ranges::any_of((**aggregate).attempts_, [&](const auto& attempt) { return !select_items(attempt.usage_.size()); })) ||
      (view->tools && !select_items(calls.size())) || (view->fallbacks && !select_items(fallback_count)))
    return std::unexpected(error(error_code::resource_exhausted, "agent turn inspection exceeds the bounded projection"));
  if (view->usage) {
    std::size_t aggregate_usage_rows{};
    for (const auto& attempt : (**aggregate).attempts_) {
      if (attempt.usage_overflow_ || attempt.usage_.size() > maximum_projection_items - aggregate_usage_rows)
        return std::unexpected(error(error_code::resource_exhausted, "agent usage aggregate exceeds the bounded projection"));
      aggregate_usage_rows += attempt.usage_.size();
    }
  }

  const auto admitted  = budget((**aggregate).turn_.budget_json_);
  const auto remaining = budget((**aggregate).checkpoints_.back().remaining_budget_json_);
  if (!admitted)
    return std::unexpected(admitted.error());
  if (!remaining)
    return std::unexpected(remaining.error());

  ::centurion::v1::GetAgentTurnResponse response;
  auto*                                 snapshot = response.mutable_snapshot();
  if (view->turn) {
    const auto& source = (**aggregate).turn_;
    auto*       target = snapshot->mutable_turn();
    target->set_id(source.id_);
    target->set_agent_session_id(source.session_id_);
    target->set_ordinal(source.ordinal_);
    target->set_run_id(source.run_id_);
    if (source.console_turn_id_)
      target->set_console_turn_id(*source.console_turn_id_);
    target->set_status(turn_status(source.status_));
    target->set_generation(source.generation_);
    target->set_initial_checkpoint_id(source.initial_checkpoint_id_);
    target->set_current_checkpoint_id(source.current_checkpoint_id_);
    *target->mutable_admitted_budget()  = *admitted;
    *target->mutable_remaining_budget() = *remaining;
    if (source.accepted_response_sha256_)
      target->set_accepted_response_digest(*source.accepted_response_sha256_);
    if (source.failure_class_)
      target->set_failure_class(*source.failure_class_);
    target->set_last_event_sequence(run->last_event_sequence_);
    *target->mutable_created_at() = protobuf_timestamp(source.created_at_);
    *target->mutable_updated_at() = protobuf_timestamp(source.updated_at_);
    if (source.completed_at_)
      *target->mutable_completed_at() = protobuf_timestamp(*source.completed_at_);
  }
  if (view->checkpoints) {
    for (const auto& source : (**aggregate).checkpoints_) {
      auto* target = snapshot->add_checkpoints();
      target->set_id(source.id_);
      target->set_turn_id(source.turn_id_);
      target->set_ordinal(source.ordinal_);
      target->set_kind(checkpoint_kind(source.kind_));
      target->set_content_digest(source.content_sha256_);
      target->set_source_reference_digest(source.source_reference_sha256_);
      auto projected_budget = budget(source.remaining_budget_json_);
      if (!projected_budget)
        return std::unexpected(projected_budget.error());
      *target->mutable_remaining_budget() = *projected_budget;
      for (const auto& artifact : source.artifact_references_)
        target->add_artifact_ids(artifact);
      *target->mutable_created_at() = protobuf_timestamp(source.created_at_);
    }
  }
  if (view->attempts) {
    for (const auto& source : (**aggregate).attempts_) {
      const auto& adapter = source.adapter_snapshot_;
      auto*       target  = snapshot->add_attempts();
      target->set_id(source.attempt_.id_);
      target->set_turn_id(adapter.turn_id_);
      target->set_ordinal(source.continuation_ordinal_);
      target->set_status(attempt_status(source.attempt_));
      target->set_provider(adapter.provider_);
      target->set_model(adapter.model_);
      target->set_adapter_profile(adapter.adapter_profile_);
      target->set_adapter_version(adapter.adapter_version_);
      target->set_adapter_digest(adapter.adapter_sha256_);
      target->set_capability_digest(adapter.capabilities_sha256_);
      target->set_prompt_compiler_version(adapter.prompt_compiler_version_);
      target->set_tokenizer_version(adapter.tokenizer_version_);
      target->set_tool_presentation_digest(adapter.tool_presentation_sha256_);
      target->set_response_schema_digest(adapter.response_schema_sha256_);
      target->set_identity_rules_digest(adapter.identity_rules_sha256_);
      target->set_route_id(adapter.routing_snapshot_id_);
      target->set_route_candidate_ordinal(static_cast<std::uint32_t>(adapter.route_candidate_ordinal_));
      target->set_input_checkpoint_id(source.input_checkpoint_id_);
      target->set_input_checkpoint_digest(adapter.input_checkpoint_sha256_);
      *target->mutable_created_at() = protobuf_timestamp(adapter.created_at_);
      if (source.attempt_.completed_at_)
        *target->mutable_completed_at() = protobuf_timestamp(*source.attempt_.completed_at_);
      for (std::size_t index = 0; index < source.usage_.size(); ++index) {
        const auto& usage        = source.usage_[index];
        auto*       usage_target = target->add_usage();
        usage_target->set_request_ordinal(index + 1U);
        usage_target->set_input_tokens(usage.input_tokens_);
        usage_target->set_output_tokens(usage.output_tokens_);
        usage_target->set_cached_tokens(usage.cached_tokens_);
        usage_target->set_latency_milliseconds(usage.latency_ms_);
        *usage_target->mutable_recorded_at() = protobuf_timestamp(usage.created_at_);
      }
    }
  }
  if (view->usage) {
    std::uint64_t aggregate_input{};
    std::uint64_t aggregate_output{};
    std::uint64_t aggregate_cached{};
    std::uint64_t aggregate_latency{};
    const auto    add = [](std::uint64_t& target, std::size_t value) {
      if (value > std::numeric_limits<std::uint64_t>::max() - target)
        return false;
      target += value;
      return true;
    };
    for (const auto& attempt : (**aggregate).attempts_) {
      for (const auto& usage : attempt.usage_)
        if (!add(aggregate_input, usage.input_tokens_) || !add(aggregate_output, usage.output_tokens_) ||
            !add(aggregate_cached, usage.cached_tokens_) || !add(aggregate_latency, usage.latency_ms_))
          return std::unexpected(error(error_code::failed_precondition, "agent usage aggregate overflowed"));
    }
    auto* aggregate_target = snapshot->mutable_aggregate_usage();
    aggregate_target->set_input_tokens(aggregate_input);
    aggregate_target->set_output_tokens(aggregate_output);
    aggregate_target->set_cached_tokens(aggregate_cached);
    aggregate_target->set_latency_milliseconds(aggregate_latency);
  }
  if (view->tools) {
    for (const auto& source : calls) {
      auto* target = snapshot->add_tool_calls();
      target->set_id(source.id_);
      target->set_turn_id(*source.turn_id_);
      target->set_checkpoint_id(*source.input_checkpoint_id_);
      target->set_batch_ordinal(*source.batch_ordinal_);
      target->set_batch_position(static_cast<std::uint32_t>(*source.batch_position_));
      target->set_stable_call_key(source.call_key_);
      target->set_tool_name(source.tool_name_);
      target->set_status(tool_status(source.status_));
      target->set_arguments_digest(source.arguments_sha256_);
      if (source.result_sha256_)
        target->set_result_digest(*source.result_sha256_);
      if (source.status_ == store::tool_call_status::failed)
        target->set_failure_class("tool_failed");
      *target->mutable_created_at() = protobuf_timestamp(source.started_at_);
      if (source.completed_at_)
        *target->mutable_completed_at() = protobuf_timestamp(*source.completed_at_);
    }
  }
  if (view->fallbacks) {
    const auto& attempts = (**aggregate).attempts_;
    for (std::size_t index = 1; index < attempts.size(); ++index) {
      const auto& target_attempt = attempts[index];
      if (target_attempt.attempt_.routing_reason_ != store::model_routing_reason::failover)
        continue;
      const auto& source_attempt = attempts[index - 1U];
      auto*       fallback       = snapshot->add_fallbacks();
      fallback->set_id(target_attempt.attempt_.id_);
      fallback->set_turn_id((**aggregate).turn_.id_);
      fallback->set_source_attempt_id(source_attempt.attempt_.id_);
      fallback->set_target_attempt_id(target_attempt.attempt_.id_);
      fallback->set_disposition(::centurion::v1::AGENT_FALLBACK_DISPOSITION_SELECTED);
      fallback->set_reason(source_attempt.attempt_.failure_class_.value_or("eligible_checkpoint_handoff"));
      fallback->set_checkpoint_id(target_attempt.input_checkpoint_id_);
      fallback->set_source_candidate_ordinal(
          static_cast<std::uint32_t>(source_attempt.adapter_snapshot_.route_candidate_ordinal_));
      fallback->set_target_candidate_ordinal(
          static_cast<std::uint32_t>(target_attempt.adapter_snapshot_.route_candidate_ordinal_));
      *fallback->mutable_created_at() = protobuf_timestamp(target_attempt.adapter_snapshot_.created_at_);
    }
  }
  return response;
}

} // namespace centurion::service
