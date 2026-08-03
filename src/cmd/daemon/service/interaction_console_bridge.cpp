/**
 * @file
 * @brief Implements console operations backed by the durable interaction service.
 *
 * The bridge adapts console list and answer commands to interaction repositories and signals newly released workflow
 * work without duplicating interaction authorization or transition policy.
 * @see interaction_console_bridge.hpp
 * @see interaction_service.hpp
 */
#include "interaction_console_bridge.hpp"

#include "interaction_service.hpp"

import centurion.store;

namespace centurion::service {
namespace {

auto bridge_error(error failure) -> console_error {
  const auto code = failure.code() == error_code::invalid_argument      ? console_error_code::invalid_argument
                    : failure.code() == error_code::not_found           ? console_error_code::not_found
                    : failure.code() == error_code::conflict            ? console_error_code::conflict
                    : failure.code() == error_code::failed_precondition ? console_error_code::failed_precondition
                    : failure.code() == error_code::resource_exhausted  ? console_error_code::resource_exhausted
                    : failure.code() == error_code::unavailable         ? console_error_code::unavailable
                    : failure.code() == error_code::cancelled           ? console_error_code::cancelled
                                                                        : console_error_code::internal;
  return console_error(code, std::string(failure.message()));
}

auto milliseconds(const ::google::protobuf::Timestamp& value) -> std::int64_t {
  return value.seconds() * 1000 + value.nanos() / 1'000'000;
}

auto status_value(::centurion::v1::InteractionStatus status) -> console_interaction_status {
  switch (status) {
  case ::centurion::v1::INTERACTION_STATUS_ANSWERED:
    return console_interaction_status::answered;
  case ::centurion::v1::INTERACTION_STATUS_EXPIRED:
    return console_interaction_status::expired;
  case ::centurion::v1::INTERACTION_STATUS_CANCELLED:
    return console_interaction_status::cancelled;
  case ::centurion::v1::INTERACTION_STATUS_PENDING:
  case ::centurion::v1::INTERACTION_STATUS_UNSPECIFIED:
  default:
    return console_interaction_status::pending;
  }
}

auto proto_status(console_interaction_status status) -> ::centurion::v1::InteractionStatus {
  switch (status) {
  case console_interaction_status::pending:
    return ::centurion::v1::INTERACTION_STATUS_PENDING;
  case console_interaction_status::answered:
    return ::centurion::v1::INTERACTION_STATUS_ANSWERED;
  case console_interaction_status::expired:
    return ::centurion::v1::INTERACTION_STATUS_EXPIRED;
  case console_interaction_status::cancelled:
    return ::centurion::v1::INTERACTION_STATUS_CANCELLED;
  }
  std::unreachable();
}

auto interaction_value(const ::centurion::v1::Interaction& interaction) -> console_interaction_value {
  console_interaction_value result{
      .id_                       = interaction.id(),
      .run_id_                   = interaction.run_id(),
      .interaction_version_      = interaction.interaction_version(),
      .type_                     = ::centurion::v1::InteractionType_Name(interaction.type()),
      .status_                   = status_value(interaction.status()),
      .prompt_                   = interaction.prompt(),
      .options_                  = {},
      .response_                 = interaction.has_response() ? std::optional{interaction.response()} : std::nullopt,
      .requested_event_sequence_ = interaction.requested_event_sequence(),
      .terminal_event_sequence_ =
          interaction.has_terminal_event_sequence() ? std::optional{interaction.terminal_event_sequence()} : std::nullopt,
      .requested_at_ms_ = milliseconds(interaction.requested_at()),
      .resolved_at_ms_  = interaction.has_resolved_at() ? std::optional{milliseconds(interaction.resolved_at())} : std::nullopt,
      .expires_at_ms_   = interaction.has_expires_at() ? std::optional{milliseconds(interaction.expires_at())} : std::nullopt};
  result.options_.assign(interaction.options().begin(), interaction.options().end());
  return result;
}

auto open_service(const database_factory_handle& database_factory, interaction_release_signal release, const auto& operation)
    -> decltype(operation(std::declval<interaction_service&>())) {
  const auto typed_factory = database_factory.get<store::database_connection_factory>();
  if (!typed_factory)
    return std::unexpected(console_error(console_error_code::internal, "interaction store factory is unavailable"));
  auto database = typed_factory->open();
  if (!database)
    return std::unexpected(console_error(console_error_code::internal, "interaction store is unavailable"));
  store::interaction_repository interactions(*database);
  store::console_repository     consoles(*database);
  interaction_service           service(interactions, consoles, {}, std::move(release));
  return operation(service);
}

} // namespace

auto make_console_interaction_operations(std::filesystem::path                                database_path,
                                         std::function<void(std::string_view, std::uint64_t)> release_signal)
    -> console_interaction_operations {
  const auto options = store::options{.path_ = std::move(database_path), .create_ = false};
  return make_console_interaction_operations(
      std::make_shared<store::database_connection_factory>(options.path_, [options] { return store::database::open(options); }),
      std::move(release_signal));
}

auto make_console_interaction_operations(database_factory_handle                              database_factory,
                                         std::function<void(std::string_view, std::uint64_t)> release_signal)
    -> console_interaction_operations {
  auto list =
      [database_factory](const console_interaction_list_call& call) -> std::expected<console_interaction_page, console_error> {
    return open_service(
        database_factory, {}, [&call](interaction_service& service) -> std::expected<console_interaction_page, console_error> {
          list_interactions_request request;
          request.set_console_session_id(call.console_session_id_);
          request.mutable_page()->set_page_size(call.page_size_);
          request.mutable_page()->set_page_token(call.page_token_);
          request.add_statuses(proto_status(call.status_));
          auto response = service.list(request, call.principal_);
          if (!response)
            return std::unexpected(bridge_error(std::move(response.error())));
          console_interaction_page page{.interactions_ = {}, .next_page_token_ = response->page().next_page_token()};
          page.interactions_.reserve(static_cast<std::size_t>(response->interactions_size()));
          for (const auto& interaction : response->interactions())
            page.interactions_.push_back(interaction_value(interaction));
          return page;
        });
  };
  auto answer =
      [database_factory, release_signal](
          const console_interaction_answer_call& call) -> std::expected<console_interaction_answer_value, console_error> {
    return open_service(database_factory, release_signal,
                        [&call](interaction_service& service) -> std::expected<console_interaction_answer_value, console_error> {
                          answer_interaction_request request;
                          request.set_request_id(call.request_id_);
                          request.set_console_session_id(call.console_session_id_);
                          request.set_interaction_id(call.interaction_id_);
                          request.set_answer(call.answer_);
                          auto response = service.answer(request, call.principal_);
                          if (!response)
                            return std::unexpected(bridge_error(std::move(response.error())));
                          const auto& result = response->result();
                          return console_interaction_answer_value{.interaction_        = interaction_value(result.interaction()),
                                                                  .run_event_sequence_ = result.run_event_sequence(),
                                                                  .run_released_       = result.run_released(),
                                                                  .replayed_           = result.replayed(),
                                                                  .achieved_state_     = result.achieved_state()};
                        });
  };
  return {.list_ = std::move(list), .answer_ = std::move(answer)};
}

} // namespace centurion::service
