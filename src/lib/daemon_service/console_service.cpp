/**
 * @file
 * @brief Implements Protobuf ConsoleService and health projections.
 *
 * The adapter validates RPC semantics, translates generated messages to console-engine operations, and streams bounded
 * console/model updates without owning durable business rules.
 * @see console_service.hpp
 * @see console_engine.hpp
 */
#include "console_service.hpp"

#include "artifact_readiness.hpp"
#include "console_command.hpp"
#include "workspace_readiness.hpp"

#include <cstdint>
#include <google/protobuf/util/json_util.h>
#include <utility>

namespace centurion::service {
namespace {

auto adapter_error(console_error failure) -> error {
  switch (failure.code()) {
  case console_error_code::unauthenticated:
    return {error_code::unauthenticated, std::string(failure.message())};
  case console_error_code::invalid_argument:
    return {error_code::invalid_argument, std::string(failure.message())};
  case console_error_code::not_found:
    return {error_code::not_found, std::string(failure.message())};
  case console_error_code::conflict:
    return {error_code::conflict, std::string(failure.message())};
  case console_error_code::failed_precondition:
    return {error_code::failed_precondition, std::string(failure.message())};
  case console_error_code::resource_exhausted:
    return {error_code::resource_exhausted, std::string(failure.message())};
  case console_error_code::unavailable:
    return {error_code::unavailable, std::string(failure.message())};
  case console_error_code::cancelled:
    return {error_code::cancelled, std::string(failure.message())};
  case console_error_code::internal:
    return {error_code::internal, std::string(failure.message())};
  }
  std::unreachable();
}

auto protobuf_timestamp(console_engine::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds     = std::chrono::floor<std::chrono::seconds>(value);
  const auto                    nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(nanoseconds.count()));
  return result;
}

auto protobuf_catalog_source(std::string_view value) -> ::centurion::v1::ModelCatalogRevisionSource;
auto protobuf_evidence(bool stale) -> ::centurion::v1::ModelAvailabilityEvidence;

auto protobuf_refresh(const model_refresh_value& value) -> ::centurion::v1::ModelRefreshResult {
  ::centurion::v1::ModelRefreshResult result;
  result.set_snapshot_id(value.snapshot_id_);
  result.set_status(value.succeeded_ ? ::centurion::v1::MODEL_REFRESH_STATUS_SUCCEEDED
                                     : ::centurion::v1::MODEL_REFRESH_STATUS_FAILED);
  result.set_discovered_count(value.discovered_count_);
  result.set_qualified_count(value.qualified_count_);
  result.set_unqualified_count(value.unqualified_count_);
  *result.mutable_completed_at() = protobuf_timestamp(value.completed_at_);
  result.set_replayed(value.replayed_);
  result.set_admission_ready(value.admission_ready_);
  result.set_readiness_detail(value.readiness_detail_);
  if (value.error_category_)
    result.set_error_category(*value.error_category_);
  if (value.error_detail_)
    result.set_error_detail(*value.error_detail_);
  if (value.generation_id_)
    result.set_generation_id(*value.generation_id_);
  result.set_catalog_revision(value.catalog_revision_);
  result.set_catalog_revision_source(protobuf_catalog_source(value.catalog_revision_source_));
  result.set_availability_evidence(protobuf_evidence(value.availability_stale_));
  result.set_readiness_state(value.readiness_state_);
  result.set_readiness_reason(value.readiness_reason_);
  return result;
}

auto protobuf_catalog_state(std::string_view value) -> ::centurion::v1::ModelCatalogState {
  if (value == "qualified")
    return ::centurion::v1::MODEL_CATALOG_STATE_QUALIFIED;
  if (value == "unavailable")
    return ::centurion::v1::MODEL_CATALOG_STATE_UNAVAILABLE;
  if (value == "inventory_only")
    return ::centurion::v1::MODEL_CATALOG_STATE_INVENTORY_ONLY;
  if (value == "unsupported")
    return ::centurion::v1::MODEL_CATALOG_STATE_UNSUPPORTED;
  return ::centurion::v1::MODEL_CATALOG_STATE_RETIRED;
}

auto protobuf_catalog_source(std::string_view value) -> ::centurion::v1::ModelCatalogRevisionSource {
  if (value == "manifest_reconciled")
    return ::centurion::v1::MODEL_CATALOG_REVISION_SOURCE_MANIFEST_RECONCILED;
  if (value == "refresh_succeeded")
    return ::centurion::v1::MODEL_CATALOG_REVISION_SOURCE_REFRESH_SUCCEEDED;
  return ::centurion::v1::MODEL_CATALOG_REVISION_SOURCE_REFRESH_FAILED;
}

auto protobuf_selection_mode(std::string_view value) -> ::centurion::v1::ConsoleModelSelectionMode {
  return value == "auto" ? ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_AUTO
                         : ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED;
}

auto protobuf_evidence(bool stale) -> ::centurion::v1::ModelAvailabilityEvidence {
  return stale ? ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_STALE : ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_CURRENT;
}

auto protobuf_catalog_entry(const model_catalog_value& value) -> ::centurion::v1::ModelCatalogEntry {
  ::centurion::v1::ModelCatalogEntry result;
  result.set_provider(value.provider_);
  result.set_model(value.model_);
  result.set_state(protobuf_catalog_state(value.state_));
  result.set_reason(value.reason_);
  result.set_availability_evidence(protobuf_evidence(value.availability_stale_));
  if (value.registry_entry_id_)
    result.set_registry_entry_id(*value.registry_entry_id_);
  if (value.discovery_snapshot_id_)
    result.set_discovery_snapshot_id(*value.discovery_snapshot_id_);
  if (value.model_family_)
    result.set_model_family(*value.model_family_);
  if (value.chat_support_status_)
    result.set_chat_support_status(*value.chat_support_status_ == "supported"
                                       ? ::centurion::v1::MODEL_CHAT_SUPPORT_STATUS_SUPPORTED
                                       : ::centurion::v1::MODEL_CHAT_SUPPORT_STATUS_UNSUPPORTED);
  if (value.interaction_mode_)
    result.set_interaction_mode(*value.interaction_mode_ == "text_chat" ? ::centurion::v1::MODEL_INTERACTION_MODE_TEXT_CHAT
                                                                        : ::centurion::v1::MODEL_INTERACTION_MODE_IMAGE);
  const auto review = [](std::string_view state) {
    return state == "supported" ? ::centurion::v1::MODEL_CAPABILITY_REVIEW_SUPPORTED
                                : ::centurion::v1::MODEL_CAPABILITY_REVIEW_UNSUPPORTED;
  };
  if (value.streaming_review_)
    result.set_streaming_review(review(*value.streaming_review_));
  if (value.tool_calls_review_)
    result.set_tool_calls_review(review(*value.tool_calls_review_));
  if (value.structured_output_review_)
    result.set_structured_output_review(review(*value.structured_output_review_));
  if (value.context_limit_)
    result.set_context_limit(*value.context_limit_);
  if (value.output_limit_)
    result.set_output_limit(*value.output_limit_);
  if (value.priority_)
    result.set_priority(*value.priority_);
  result.set_selection_eligible(value.selection_eligible_);
  result.set_selection_reason(value.selection_reason_);
  if (value.registry_generation_)
    result.set_registry_generation(*value.registry_generation_);
  if (value.registry_entry_version_)
    result.set_registry_entry_version(*value.registry_entry_version_);
  if (value.discovery_provider_)
    result.set_discovery_provider(*value.discovery_provider_);
  if (value.discovery_model_)
    result.set_discovery_model(*value.discovery_model_);
  if (value.discovery_qualification_status_)
    result.set_discovery_qualification_status(*value.discovery_qualification_status_ == "qualified"
                                                  ? ::centurion::v1::MODEL_QUALIFICATION_STATUS_QUALIFIED
                                                  : ::centurion::v1::MODEL_QUALIFICATION_STATUS_UNQUALIFIED);
  if (value.discovery_qualification_reason_)
    result.set_discovery_qualification_reason(*value.discovery_qualification_reason_);
  if (value.route_generation_id_)
    result.set_route_generation_id(*value.route_generation_id_);
  if (value.qualification_hash_)
    result.set_qualification_hash(*value.qualification_hash_);
  result.set_selected_in_console(value.selected_in_console_);
  if (value.console_selection_mode_)
    result.set_console_selection_mode(protobuf_selection_mode(*value.console_selection_mode_));
  if (value.console_selection_revision_)
    result.set_console_selection_revision(*value.console_selection_revision_);
  return result;
}

auto protobuf_catalog_snapshot(const model_catalog_snapshot_value& value) -> ::centurion::v1::ModelCatalogSnapshot {
  ::centurion::v1::ModelCatalogSnapshot result;
  result.set_catalog_revision(value.catalog_revision_);
  result.set_catalog_revision_source(protobuf_catalog_source(value.catalog_source_));
  result.set_registry_generation(value.registry_generation_);
  if (value.catalog_discovery_snapshot_id_)
    result.set_catalog_discovery_snapshot_id(*value.catalog_discovery_snapshot_id_);
  result.set_refresh_revision(value.refresh_revision_);
  result.set_refresh_outcome(protobuf_catalog_source(value.refresh_outcome_));
  if (value.refresh_discovery_snapshot_id_)
    result.set_refresh_discovery_snapshot_id(*value.refresh_discovery_snapshot_id_);
  if (value.last_successful_discovery_snapshot_id_)
    result.set_last_successful_discovery_snapshot_id(*value.last_successful_discovery_snapshot_id_);
  result.set_readiness_state(value.readiness_state_);
  result.set_readiness_reason(value.readiness_reason_);
  result.set_availability_evidence(protobuf_evidence(value.availability_stale_));
  return result;
}

auto protobuf_selection(const console_model_selection_value& value) -> ::centurion::v1::ConsoleModelSelection {
  ::centurion::v1::ConsoleModelSelection result;
  result.set_id(value.id_);
  result.set_console_session_id(value.console_session_id_);
  result.set_revision(value.revision_);
  result.set_mode(protobuf_selection_mode(value.mode_));
  if (value.provider_)
    result.set_provider(*value.provider_);
  if (value.model_)
    result.set_model(*value.model_);
  if (value.selected_registry_entry_id_)
    result.set_selected_registry_entry_id(*value.selected_registry_entry_id_);
  *result.mutable_created_at() = protobuf_timestamp(value.created_at_);
  return result;
}

auto protobuf_session(const console_session_value& session) -> ::centurion::v1::ConsoleSession {
  ::centurion::v1::ConsoleSession result;
  result.set_id(session.id_);
  if (session.title_)
    result.set_title(*session.title_);
  result.set_status(session.status_ == console_status::open ? ::centurion::v1::CONSOLE_SESSION_STATUS_OPEN
                                                            : ::centurion::v1::CONSOLE_SESSION_STATUS_CLOSED);
  result.set_last_entry_sequence(session.last_entry_sequence_);
  *result.mutable_created_at() = protobuf_timestamp(session.created_at_);
  *result.mutable_updated_at() = protobuf_timestamp(session.updated_at_);
  if (session.closed_at_)
    *result.mutable_closed_at() = protobuf_timestamp(*session.closed_at_);
  return result;
}

auto domain_statuses(const ::google::protobuf::RepeatedField<int>& statuses)
    -> std::expected<std::vector<console_status>, error> {
  std::vector<console_status> result;
  result.reserve(static_cast<std::size_t>(statuses.size()));
  for (const auto value : statuses) {
    if (value == ::centurion::v1::CONSOLE_SESSION_STATUS_OPEN)
      result.push_back(console_status::open);
    else if (value == ::centurion::v1::CONSOLE_SESSION_STATUS_CLOSED)
      result.push_back(console_status::closed);
    else
      return std::unexpected(error(error_code::invalid_argument, "statuses contains an unspecified or unknown value"));
  }
  return result;
}

auto protobuf_turn(const console_turn_value& turn) -> ::centurion::v1::ConsoleTurn;
auto protobuf_link(const console_run_link_value& link) -> ::centurion::v1::ConsoleRunLink;

auto protobuf_entry(const console_entry_value& entry) -> std::expected<::centurion::v1::ConsoleEntry, error> {
  ::centurion::v1::ConsoleEntry result;
  result.set_id(entry.id_);
  result.set_console_session_id(entry.console_session_id_);
  result.set_sequence(entry.sequence_);
  switch (entry.kind_) {
  case console_entry_kind::user_input:
    result.set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_USER_INPUT);
    break;
  case console_entry_kind::assistant_output:
    result.set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_ASSISTANT_OUTPUT);
    break;
  case console_entry_kind::command_request:
    result.set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_COMMAND_REQUEST);
    break;
  case console_entry_kind::command_result:
    result.set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_COMMAND_RESULT);
    break;
  case console_entry_kind::daemon_notice:
    result.set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_DAEMON_NOTICE);
    break;
  }
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(entry.content_json_, result.mutable_content());
      !parsed.ok()) {
    return std::unexpected(error(error_code::internal, "stored console entry content is invalid"));
  }
  *result.mutable_created_at() = protobuf_timestamp(entry.created_at_);
  if (entry.turn_)
    *result.mutable_turn() = protobuf_turn(*entry.turn_);
  for (const auto& link : entry.run_links_)
    *result.add_run_links() = protobuf_link(link);
  return result;
}

auto protobuf_turn(const console_turn_value& turn) -> ::centurion::v1::ConsoleTurn {
  ::centurion::v1::ConsoleTurn result;
  result.set_id(turn.id_);
  result.set_console_session_id(turn.console_session_id_);
  result.set_input_entry_id(turn.input_entry_id_);
  result.set_run_id(turn.run_id_);
  if (turn.response_entry_id_)
    result.set_response_entry_id(*turn.response_entry_id_);
  if (turn.terminal_notice_entry_id_)
    result.set_terminal_notice_entry_id(*turn.terminal_notice_entry_id_);
  switch (turn.status_) {
  case console_turn_status::accepted:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_ACCEPTED);
    break;
  case console_turn_status::running:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_RUNNING);
    break;
  case console_turn_status::waiting:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_WAITING);
    break;
  case console_turn_status::completed:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_COMPLETED);
    break;
  case console_turn_status::failed:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_FAILED);
    break;
  case console_turn_status::cancelled:
    result.set_status(::centurion::v1::CONSOLE_TURN_STATUS_CANCELLED);
    break;
  }
  *result.mutable_created_at() = protobuf_timestamp(turn.created_at_);
  *result.mutable_updated_at() = protobuf_timestamp(turn.updated_at_);
  if (turn.completed_at_)
    *result.mutable_completed_at() = protobuf_timestamp(*turn.completed_at_);
  return result;
}

auto protobuf_link(const console_run_link_value& link) -> ::centurion::v1::ConsoleRunLink {
  ::centurion::v1::ConsoleRunLink result;
  result.set_console_session_id(link.console_session_id_);
  result.set_run_id(link.run_id_);
  result.set_source_entry_id(link.source_entry_id_);
  result.set_relationship(link.relationship_ == console_run_relationship::chat_turn
                              ? ::centurion::v1::CONSOLE_RUN_RELATIONSHIP_CHAT_TURN
                              : ::centurion::v1::CONSOLE_RUN_RELATIONSHIP_WORKFLOW_COMMAND);
  *result.mutable_created_at() = protobuf_timestamp(link.created_at_);
  return result;
}

} // namespace

console_service::console_service(console_engine& engine) noexcept : _engine(std::addressof(engine)) {
}

console_service::console_service(console_engine& engine, rpc_capability_probe capability_extension) noexcept
    : _engine(std::addressof(engine)), _capability_extension(std::move(capability_extension)) {
}

auto console_service::create(const ::centurion::v1::CreateConsoleSessionRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::CreateConsoleSessionResponse, error> {
  auto created = _engine->create({.id_ = std::string(principal)},
                                 {.request_id_ = request.request_id(),
                                  .title_ = request.has_title() ? std::optional<std::string>{request.title()} : std::nullopt});
  if (!created)
    return std::unexpected(adapter_error(std::move(created.error())));
  ::centurion::v1::CreateConsoleSessionResponse response;
  *response.mutable_session() = protobuf_session(*created);
  return response;
}

auto console_service::get(const ::centurion::v1::GetConsoleSessionRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::GetConsoleSessionResponse, error> {
  auto found = _engine->get({.id_ = std::string(principal)}, {.console_session_id_ = request.console_session_id()});
  if (!found)
    return std::unexpected(adapter_error(std::move(found.error())));
  ::centurion::v1::GetConsoleSessionResponse response;
  *response.mutable_session() = protobuf_session(*found);
  return response;
}

auto console_service::list(const ::centurion::v1::ListConsoleSessionsRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ListConsoleSessionsResponse, error> {
  auto statuses = domain_statuses(request.statuses());
  if (!statuses)
    return std::unexpected(std::move(statuses.error()));
  auto page = _engine->list(
      {.id_ = std::string(principal)},
      {.statuses_ = std::move(*statuses), .page_size_ = request.page().page_size(), .page_token_ = request.page().page_token()});
  if (!page)
    return std::unexpected(adapter_error(std::move(page.error())));
  ::centurion::v1::ListConsoleSessionsResponse response;
  for (const auto& session : page->sessions_)
    *response.add_sessions() = protobuf_session(session);
  response.mutable_page()->set_next_page_token(page->next_page_token_);
  return response;
}

auto console_service::close(const ::centurion::v1::CloseConsoleSessionRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::CloseConsoleSessionResponse, error> {
  auto closed = _engine->close({.id_ = std::string(principal)},
                               {.request_id_ = request.request_id(), .console_session_id_ = request.console_session_id()});
  if (!closed)
    return std::unexpected(adapter_error(std::move(closed.error())));
  ::centurion::v1::CloseConsoleSessionResponse response;
  *response.mutable_session() = protobuf_session(*closed);
  return response;
}

auto console_service::submit(const ::centurion::v1::SubmitConsoleInputRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::SubmitConsoleInputResponse, error> {
  auto admitted = _engine->submit(
      {.id_ = std::string(principal)},
      {.request_id_ = request.request_id(), .console_session_id_ = request.console_session_id(), .input_ = request.input()});
  if (!admitted)
    return std::unexpected(adapter_error(std::move(admitted.error())));
  ::centurion::v1::SubmitConsoleInputResponse response;
  auto*                                       result = response.mutable_result();
  switch (admitted->disposition_) {
  case console_input_disposition::no_op:
    result->set_disposition(::centurion::v1::CONSOLE_INPUT_DISPOSITION_NO_OP);
    break;
  case console_input_disposition::conversational:
    result->set_disposition(::centurion::v1::CONSOLE_INPUT_DISPOSITION_CONVERSATIONAL);
    break;
  case console_input_disposition::command:
    result->set_disposition(::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND);
    break;
  }
  if (admitted->input_entry_) {
    auto entry = protobuf_entry(*admitted->input_entry_);
    if (!entry)
      return std::unexpected(std::move(entry.error()));
    *result->mutable_input_entry() = std::move(*entry);
    if (admitted->turn_)
      *result->mutable_input_entry()->mutable_turn() = protobuf_turn(*admitted->turn_);
    for (const auto& link : admitted->run_links_)
      *result->mutable_input_entry()->add_run_links() = protobuf_link(link);
  }
  if (admitted->result_entry_) {
    auto entry = protobuf_entry(*admitted->result_entry_);
    if (!entry)
      return std::unexpected(std::move(entry.error()));
    *result->mutable_result_entry() = std::move(*entry);
  }
  return response;
}

auto console_service::refresh_models(const ::centurion::v1::RefreshModelsRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::RefreshModelsResponse, error> {
  constexpr std::string_view semantic_sha256 = "d6116a63ae8c59fd665a2eab3fdd4391a5489df2adc33007ec8e273fa5ff2b25";
  auto result = _engine->refresh_models({.id_ = std::string(principal)}, request.request_id(), semantic_sha256);
  if (!result)
    return std::unexpected(adapter_error(std::move(result.error())));
  ::centurion::v1::RefreshModelsResponse response;
  *response.mutable_result() = protobuf_refresh(*result);
  return response;
}

auto console_service::list_models(const ::centurion::v1::ListModelsRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ListModelsResponse, error> {
  std::optional<std::string> provider;
  if (request.has_provider())
    provider = request.provider();
  std::optional<std::string> state;
  if (request.has_state()) {
    switch (request.state()) {
    case ::centurion::v1::MODEL_CATALOG_STATE_QUALIFIED:
      state = "qualified";
      break;
    case ::centurion::v1::MODEL_CATALOG_STATE_UNAVAILABLE:
      state = "unavailable";
      break;
    case ::centurion::v1::MODEL_CATALOG_STATE_INVENTORY_ONLY:
      state = "inventory_only";
      break;
    case ::centurion::v1::MODEL_CATALOG_STATE_UNSUPPORTED:
      state = "unsupported";
      break;
    case ::centurion::v1::MODEL_CATALOG_STATE_RETIRED:
      state = "retired";
      break;
    default:
      return std::unexpected(error(error_code::invalid_argument, "model catalog state is invalid"));
    }
  }
  auto page = _engine->list_models({.id_ = std::string(principal)}, {.page_size_  = request.page().page_size(),
                                                                     .page_token_ = request.page().page_token(),
                                                                     .provider_   = std::move(provider),
                                                                     .state_      = std::move(state)});
  if (!page)
    return std::unexpected(adapter_error(std::move(page.error())));
  ::centurion::v1::ListModelsResponse response;
  for (const auto& entry : page->entries_)
    *response.add_models() = protobuf_catalog_entry(entry);
  if (page->next_page_token_)
    response.mutable_page()->set_next_page_token(*page->next_page_token_);
  *response.mutable_snapshot() = protobuf_catalog_snapshot(page->snapshot_);
  return response;
}

auto console_service::explain_model(const ::centurion::v1::ExplainModelRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ExplainModelResponse, error> {
  std::optional<std::string> console;
  if (request.has_console_session_id())
    console = request.console_session_id();
  auto explained = _engine->explain_model({.id_ = std::string(principal)},
                                          {.provider_                       = request.provider(),
                                           .model_                          = request.model(),
                                           .console_session_id_             = std::move(console),
                                           .include_historical_frozen_uses_ = request.include_historical_frozen_uses(),
                                           .historical_frozen_use_limit_    = request.historical_frozen_use_limit()});
  if (!explained)
    return std::unexpected(adapter_error(std::move(explained.error())));
  ::centurion::v1::ExplainModelResponse response;
  auto*                                 target = response.mutable_explanation();
  *target->mutable_entry()                     = protobuf_catalog_entry(explained->entry_);
  *target->mutable_snapshot()                  = protobuf_catalog_snapshot(explained->snapshot_);
  for (const auto& use : explained->historical_frozen_uses_) {
    auto* converted = target->add_historical_frozen_uses();
    converted->set_turn_id(use.turn_id_);
    converted->set_selection_revision(use.selection_revision_);
    converted->set_selection_mode(protobuf_selection_mode(use.selection_mode_));
    converted->set_route_generation_id(use.route_generation_id_);
    converted->set_registry_entry_id(use.registry_entry_id_);
    converted->set_registry_entry_version(use.registry_entry_version_);
    converted->set_registry_generation(use.registry_generation_);
    converted->set_discovery_snapshot_id(use.discovery_snapshot_id_);
    converted->set_qualification_hash(use.qualification_hash_);
  }
  return response;
}

auto console_service::current_model_selection(const ::centurion::v1::GetConsoleModelSelectionRequest& request,
                                              std::string_view                                        principal) const
    -> std::expected<::centurion::v1::GetConsoleModelSelectionResponse, error> {
  auto selection = _engine->current_model_selection({.id_ = std::string(principal)}, request.console_session_id());
  if (!selection)
    return std::unexpected(adapter_error(std::move(selection.error())));
  ::centurion::v1::GetConsoleModelSelectionResponse response;
  *response.mutable_selection() = protobuf_selection(*selection);
  return response;
}

auto console_service::select_model(const ::centurion::v1::SelectConsoleModelRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::SelectConsoleModelResponse, error> {
  std::optional<std::string> provider;
  std::optional<std::string> model;
  if (request.has_provider())
    provider = request.provider();
  if (request.has_model())
    model = request.model();
  const auto mode = request.mode() == ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_AUTO     ? "auto"
                    : request.mode() == ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED ? "pinned"
                                                                                             : "";
  auto selection  = _engine->select_model({.id_ = std::string(principal)}, {.request_id_         = request.request_id(),
                                                                            .console_session_id_ = request.console_session_id(),
                                                                            .expected_revision_  = request.expected_revision(),
                                                                            .mode_               = mode,
                                                                            .provider_           = std::move(provider),
                                                                            .model_              = std::move(model)});
  if (!selection)
    return std::unexpected(adapter_error(std::move(selection.error())));
  ::centurion::v1::SelectConsoleModelResponse response;
  *response.mutable_selection() = protobuf_selection(*selection);
  response.set_replayed(selection->replayed_);
  return response;
}

auto console_service::watch_models(const ::centurion::v1::WatchModelsRequest& request, std::string_view principal,
                                   const model_watch_sink& sink, std::stop_token stop) const -> std::expected<void, error> {
  if (!sink)
    return std::unexpected(error(error_code::invalid_argument, "model watch sink is required"));
  auto watched = _engine->watch_models(
      {.id_ = std::string(principal)}, {.after_revision_ = request.after_revision(), .replay_only_ = request.replay_only()},
      [&sink](const model_catalog_revision_value& revision) {
        ::centurion::v1::WatchModelsResponse response;
        auto*                                target = response.mutable_revision();
        target->set_sequence(revision.sequence_);
        target->set_source(protobuf_catalog_source(revision.source_));
        target->set_registry_generation(revision.registry_generation_);
        if (revision.discovery_snapshot_id_)
          target->set_discovery_snapshot_id(*revision.discovery_snapshot_id_);
        if (revision.route_generation_id_)
          target->set_route_generation_id(*revision.route_generation_id_);
        target->set_readiness_state(revision.readiness_state_);
        target->set_reason(revision.reason_);
        *target->mutable_created_at() = protobuf_timestamp(revision.created_at_);
        target->set_availability_evidence(protobuf_evidence(revision.availability_stale_));
        return sink(response);
      },
      stop,
      [&sink, include = request.include_keepalives()](std::uint64_t cursor) {
        if (!include) {
          return true;
        }
        ::centurion::v1::WatchModelsResponse response;
        response.mutable_keepalive()->set_last_sequence(cursor);
        return sink(response);
      });
  if (!watched)
    return std::unexpected(adapter_error(std::move(watched.error())));
  return {};
}

auto console_service::watch(const ::centurion::v1::WatchConsoleRequest& request, std::string_view principal,
                            const watch_sink& sink, std::stop_token stop) const -> std::expected<void, error> {
  if (!sink) {
    return std::unexpected(error(error_code::invalid_argument, "console watch sink is required"));
  }
  auto watched = _engine->watch(
      {.id_ = std::string(principal)},
      {.console_session_id_ = request.console_session_id(),
       .after_sequence_     = request.after_sequence(),
       .replay_only_        = request.replay_only()},
      [&sink](const console_entry_value& entry) {
        auto converted = protobuf_entry(entry);
        if (!converted) {
          return false;
        }
        ::centurion::v1::WatchConsoleResponse response;
        *response.mutable_entry() = std::move(*converted);
        return sink(response);
      },
      stop,
      [&sink, include = request.include_keepalives()](std::uint64_t cursor) {
        if (!include) {
          return true;
        }
        ::centurion::v1::WatchConsoleResponse response;
        response.mutable_keepalive()->set_last_sequence(cursor);
        return sink(response);
      });
  if (!watched) {
    return std::unexpected(adapter_error(std::move(watched.error())));
  }
  return {};
}

auto console_service::command_catalog(const ::centurion::v1::GetConsoleCommandCatalogRequest&) const
    -> std::expected<::centurion::v1::GetConsoleCommandCatalogResponse, error> {
  ::centurion::v1::GetConsoleCommandCatalogResponse response;
  const auto                                        source = _engine->effective_command_catalog();
  response.mutable_catalog()->set_version(source.version_);
  for (const auto& command : source.commands_) {
    auto* target = response.mutable_catalog()->add_commands();
    target->set_key(command.key_);
    for (const auto& component : command.path_)
      target->add_path(component);
    target->set_summary(command.summary_);
    target->set_usage(command.usage_);
    target->set_mutating(command.mutating_);
    target->set_available(command.available_);
    if (command.required_capability_)
      target->set_required_capability(*command.required_capability_);
    for (const auto& argument : command.arguments_) {
      auto* converted = target->add_arguments();
      converted->set_name(argument.name_);
      converted->set_required(argument.required_);
      converted->set_repeated(argument.repeated_);
      for (const auto& candidate : argument.candidates_)
        converted->add_candidates(candidate);
    }
  }
  return response;
}

auto console_service::health() const -> ::centurion::v1::CheckResponse {
  ::centurion::v1::CheckResponse response;
  response.set_status(::centurion::v1::HEALTH_STATUS_SERVING);
  response.set_version("centurion.v1");
  const auto readiness        = _engine->chat_readiness();
  const auto catalog          = _engine->effective_command_catalog();
  const auto refresh          = std::ranges::find(catalog.commands_, std::string{"models.refresh"}, &command_descriptor::key_);
  const auto workflow_list    = std::ranges::find(catalog.commands_, std::string{"workflow.list"}, &command_descriptor::key_);
  const auto run_list         = std::ranges::find(catalog.commands_, std::string{"run.list"}, &command_descriptor::key_);
  const auto run_show         = std::ranges::find(catalog.commands_, std::string{"run.show"}, &command_descriptor::key_);
  const auto run_follow       = std::ranges::find(catalog.commands_, std::string{"run.follow"}, &command_descriptor::key_);
  const auto run_pause        = std::ranges::find(catalog.commands_, std::string{"run.pause"}, &command_descriptor::key_);
  const auto run_resume       = std::ranges::find(catalog.commands_, std::string{"run.resume"}, &command_descriptor::key_);
  const auto run_cancel       = std::ranges::find(catalog.commands_, std::string{"run.cancel"}, &command_descriptor::key_);
  const auto interaction_list = std::ranges::find(catalog.commands_, std::string{"interaction.list"}, &command_descriptor::key_);
  const auto interaction_answer =
      std::ranges::find(catalog.commands_, std::string{"interaction.answer"}, &command_descriptor::key_);
  response.set_message(readiness.ready()
                           ? "serving; conversational submission path is executable"
                           : "serving; conversational prerequisites unavailable: " + readiness.unavailable_summary());
  (*response.mutable_capabilities())["centurion.console"]                 = 1U;
  (*response.mutable_capabilities())["centurion.console.command_catalog"] = catalog.version_;
  (*response.mutable_capabilities())["centurion.console.models_refresh"] =
      refresh != catalog.commands_.end() && refresh->available_ ? 1U : 0U;
  const auto catalog_probe                                               = _engine->list_models({.id_ = "capability-probe"}, {});
  const auto model_catalog_ready                                         = catalog_probe.has_value();
  (*response.mutable_capabilities())["centurion.console.models_catalog"] = model_catalog_ready ? 1U : 0U;
  (*response.mutable_capabilities())["centurion.console.models_watch"]   = model_catalog_ready ? 1U : 0U;
  (*response.mutable_capabilities())["centurion.console.models_selection"] = model_catalog_ready ? 1U : 0U;
  (*response.mutable_capabilities())["centurion.console.workflow_list"] =
      workflow_list != catalog.commands_.end() && workflow_list->available_ ? 1U : 0U;
  (*response.mutable_capabilities())["centurion.console.run_query"] =
      run_list != catalog.commands_.end() && run_list->available_ && run_show != catalog.commands_.end() &&
              run_show->available_ && run_follow != catalog.commands_.end() && run_follow->available_
          ? 1U
          : 0U;
  (*response.mutable_capabilities())["centurion.console.run_control"] =
      run_pause != catalog.commands_.end() && run_pause->available_ && run_resume != catalog.commands_.end() &&
              run_resume->available_ && run_cancel != catalog.commands_.end() && run_cancel->available_
          ? 1U
          : 0U;
  (*response.mutable_capabilities())["centurion.interactions"] =
      interaction_list != catalog.commands_.end() && interaction_list->available_ &&
              interaction_answer != catalog.commands_.end() && interaction_answer->available_
          ? 1U
          : 0U;
  // Each configured vendor's startup version check (decision 1158): never a
  // credential, only what `--version` said and why a vendor is unavailable.
  for (const auto& provider : _engine->provider_readiness()) {
    auto* entry = response.add_providers();
    entry->set_vendor(provider.vendor_);
    entry->set_available(provider.available_);
    if (provider.version_)
      entry->set_version(*provider.version_);
    entry->set_version_range(provider.version_range_);
    entry->set_diagnostic(provider.diagnostic_);
  }
  (*response.mutable_capabilities())["centurion.console.chat"]            = readiness.ready() ? 1U : 0U;
  (*response.mutable_capabilities())["centurion.agent.generalized_turns"] = readiness.ready() ? 1U : 0U;
  for (const auto& capability : readiness.capabilities_) {
    (*response.mutable_capabilities())[std::string("centurion.console.chat.") +
                                       std::string(chat_prerequisite_key(capability.capability_))] = capability.ready_ ? 1U : 0U;
  }
  // Every new artifact-transfer capability advertises its readiness: 1 when its
  // startup precondition holds, 0 when degraded (the same evidence the dispatch
  // gate consults through advertised_capability, which fails an unmet key closed).
  for (const auto key : {artifact_metadata_capability, artifact_download_capability, artifact_upload_capability})
    (*response.mutable_capabilities())[std::string(key)] = advertised_capability(key).value_or(0U);
  // Every workspace key is emitted from the one canonical list, and its presence
  // class is decided by `is_workspace_tool_capability` — the same predicate the
  // advertisement policy in workspace_readiness.cpp classifies by. Two hardcoded
  // key lists used to make that decision here independently, so a fifth key added
  // to the predicate inherited whichever loop its author reached for rather than
  // the class the predicate had just assigned it.
  //
  //   - A console-plane key (registry, selection) has been part of the published
  //     health contract since the registry landed and clients index it directly,
  //     so it keeps guaranteed presence and carries its readiness in the value —
  //     exactly the artifact treatment above.
  //   - A model-facing tool key is absent until its complete runtime slice lands
  //     (protos/README.md health negotiation). An unconfigured or non-operational
  //     daemon carries no entry at all rather than a zero a client might mistake
  //     for a key it can negotiate down to.
  //
  // Both values still come from the same fail-closed probe the dispatch gate
  // consults, so this classification changes rendering only, never admission.
  for (const auto key : workspace_capability_keys) {
    const auto advertised = advertised_capability(key);
    if (!is_workspace_tool_capability(key))
      (*response.mutable_capabilities())[std::string(key)] = advertised.value_or(0U);
    else if (advertised)
      (*response.mutable_capabilities())[std::string(key)] = *advertised;
  }
  return response;
}

auto console_service::advertised_capability(std::string_view capability) const -> std::optional<std::uint32_t> {
  // The one baseline surface the daemon always serves once the listener is ready;
  // it needs no store evidence, so it never touches the memoized projection.
  // `centurion.workspace.registry` and `centurion.workspace.selection` used to sit
  // here as unconditional `1`s. They no longer do: they are resolved by the
  // injected workspace probe below, so a daemon whose registry schema is not
  // queryable stops claiming a registry it cannot serve.
  if (capability == "centurion.console")
    return 1U;
  // The remaining console-owned keys are all derived from three probes (model
  // catalog, chat readiness, command catalog) that each open a fresh SQLite
  // connection. The engine memoizes them behind a short TTL, so the pre-dispatch
  // gate pays a bounded projection cost rather than re-querying the store on every
  // gated call — critically on the serialized writer executor. The projection is
  // fetched lazily and only for keys that need it, so keys the console does not
  // own (for example the artifact-transfer capabilities) never build it.
  if (capability == "centurion.console.models_catalog" || capability == "centurion.console.models_watch" ||
      capability == "centurion.console.models_selection")
    return _engine->advertised_capability_readiness()->models_catalog_ready_ ? 1U : 0U;
  if (capability == "centurion.agent.generalized_turns" || capability == "centurion.console.chat")
    return _engine->advertised_capability_readiness()->chat_ready_ ? 1U : 0U;
  if (capability == "centurion.console.command_catalog" || capability == "centurion.console.models_refresh" ||
      capability == "centurion.console.workflow_list" || capability == "centurion.console.run_query" ||
      capability == "centurion.console.run_control" || capability == "centurion.interactions" ||
      // `centurion.console.session_close_command` is the one key resolved here that
      // `health()` never emits, and that asymmetry is deliberate: no `rpc_operation`
      // binds it, so there is nothing for a client to negotiate over Health.Check.
      // It is still discoverable — `console_command.cpp` publishes it as a command
      // descriptor's `required_capability_`, which is how a client learns about it.
      // Resolving it here anyway keeps the gate correct in advance of any binding.
      // See the guard in console_service_tests.cpp (task 5891): the moment an
      // operation does declare this key, that case fails and forces health to emit
      // it in the same change, so the key can never be reachable-but-unnegotiable.
      capability == "centurion.console.session_close_command") {
    const auto  readiness = _engine->advertised_capability_readiness();
    const auto& catalog   = readiness->command_catalog_;
    if (capability == "centurion.console.command_catalog")
      return catalog.version_;
    const auto available = [&catalog](std::string_view key) {
      const auto entry = std::ranges::find(catalog.commands_, std::string(key), &command_descriptor::key_);
      return entry != catalog.commands_.end() && entry->available_;
    };
    if (capability == "centurion.console.models_refresh")
      return available("models.refresh") ? 1U : 0U;
    if (capability == "centurion.console.workflow_list")
      return available("workflow.list") ? 1U : 0U;
    if (capability == "centurion.console.run_query")
      return available("run.list") && available("run.show") && available("run.follow") ? 1U : 0U;
    if (capability == "centurion.console.run_control")
      return available("run.pause") && available("run.resume") && available("run.cancel") ? 1U : 0U;
    if (capability == "centurion.interactions")
      return available("interaction.list") && available("interaction.answer") ? 1U : 0U;
    return available("session.close") ? 1U : 0U;
  }
  // Keys the console does not own (for example the artifact-transfer capabilities)
  // are resolved by the injected extension probe, which fails closed by returning
  // nullopt for anything it does not advertise.
  return _capability_extension ? _capability_extension(capability) : std::nullopt;
}

} // namespace centurion::service
