#include "console_service.hpp"

#include "console_command.hpp"

#include <cstdint>
#include <google/protobuf/util/json_util.h>
#include <utility>

namespace centurion::service {
namespace {

auto adapter_error(console_error failure) -> error {
  switch (failure.code()) {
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
      stop);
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
  (*response.mutable_capabilities())["centurion.workspace.registry"]  = 1U;
  (*response.mutable_capabilities())["centurion.workspace.selection"] = 1U;
  (*response.mutable_capabilities())["centurion.console.chat"]        = readiness.ready() ? 1U : 0U;
  for (const auto& capability : readiness.capabilities_) {
    (*response.mutable_capabilities())[std::string("centurion.console.chat.") +
                                       std::string(chat_prerequisite_key(capability.capability_))] = capability.ready_ ? 1U : 0U;
  }
  return response;
}

} // namespace centurion::service
