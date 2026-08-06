/**
 * @file
 * @brief Implements durable console coordination for the REPL and TUI.
 *
 * The controller serializes console operations, reduces streamed snapshots, reconnects bounded watches, and exposes
 * transport-neutral views consumed by both terminal front ends.
 * @see centurion.cli.console_controller
 * @see console_ingress.hpp
 */
module;

#include "console_ingress.hpp"

module centurion.cli.console_controller;

import centurion.cli.local_controls;
import centurion.config;
import centurion.crypto;
import std;

namespace centurion::cli {
namespace {

auto reducer_error(std::string message) -> ingress_error {
  return ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::move(message)};
}

auto conflict_error(std::string message) -> ingress_error {
  return ingress_error{.code_ = ingress_error_code::conflict, .message_ = std::move(message)};
}

auto terminal_run_status(std::string_view status) -> bool {
  return status == "RUN_STATUS_COMPLETED" || status == "RUN_STATUS_FAILED" || status == "RUN_STATUS_CANCELLED" ||
         status == "RUN_STATUS_NONDETERMINISTIC";
}

auto run_status_view(std::string run_id, std::string status, std::uint64_t sequence) -> console_run_status_view {
  const auto actionable = status == "RUN_STATUS_WAITING_USER";
  const auto terminal   = terminal_run_status(status);
  return {.run_id_     = std::move(run_id),
          .status_     = std::move(status),
          .sequence_   = sequence,
          .actionable_ = actionable,
          .terminal_   = terminal};
}

constexpr console_reconnect_policy submit_reconnect_policy{
    .maximum_attempts_ = 5,
    .initial_delay_    = std::chrono::milliseconds(20),
    .maximum_delay_    = std::chrono::milliseconds(100),
};

auto default_request_source() -> std::function<std::string()> {
  auto source = std::make_shared<crypto::uuid_v7_source>();
  return [source] { return (*source)(); };
}

} // namespace

auto console_reconnect_delay(const console_reconnect_policy& policy, std::size_t attempt) -> std::chrono::milliseconds {
  const auto maximum = std::max(policy.maximum_delay_, std::chrono::milliseconds::zero());
  auto       delay   = std::clamp(policy.initial_delay_, std::chrono::milliseconds::zero(), maximum);
  if (delay == std::chrono::milliseconds::zero()) {
    return delay;
  }
  while (attempt > 0 && delay < policy.maximum_delay_) {
    delay = delay >= maximum - delay ? maximum : delay + delay;
    --attempt;
  }
  return delay;
}

console_controller::console_controller(std::optional<std::filesystem::path> config_directory)
    : console_controller(std::move(config_directory), default_request_source()) {
}

console_controller::console_controller(std::optional<std::filesystem::path> config_directory,
                                       std::function<std::string()>         next_request_id)
    : _config_directory(std::move(config_directory)), _next_request_id(std::move(next_request_id)) {
}

auto console_controller::state() const noexcept -> const console_view_state& {
  return _state;
}

auto console_controller::pending_mutation() const noexcept -> const std::optional<console_pending_mutation_view>& {
  return _pending_mutation;
}

auto console_controller::connect() -> std::expected<void, ingress_error> {
  _state.connection_ = console_connection_state::connecting;
  // Every advertised command belongs to the daemon this controller is connected to. Drop the previous daemon's
  // catalog before the first fallible step so a failed reconnect cannot leave a command advertised by a daemon that
  // is no longer answering. The endpoint is dropped for the same reason and is the load-bearing half: it is what
  // `require_endpoint` hands to every RPC, so retaining it past a failed reconnect would keep *executing* against
  // the previous daemon rather than merely describing it. Discovery, settings, and transport-selection failures all
  // return before the endpoint is reassigned, so the reset must happen here rather than on each failure path.
  _endpoint.reset();
  _state.commands_.clear();
  _state.command_catalog_version_ = 0U;
  _state.workspace_controls_      = {};
  auto layout                     = config::resolve_paths(_config_directory);
  if (!layout) {
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = std::string(layout.error().message());
    return std::unexpected(ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = *_state.last_error_});
  }
  auto client = config::load_client_settings(*layout);
  if (!client) {
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = std::string(client.error().message());
    return std::unexpected(ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = *_state.last_error_});
  }
  if (client->transport_ != config::client_transport::loopback) {
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = "selected gRPC listener does not expose the ConsoleService unary capability required by REPL/TUI";
    return std::unexpected(ingress_error{.code_ = ingress_error_code::failed_precondition, .message_ = *_state.last_error_});
  }
  auto endpoint = resolve_tcp_endpoint(_config_directory);
  if (!endpoint) {
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = endpoint.error().message_;
    return std::unexpected(std::move(endpoint.error()));
  }
  _endpoint    = std::move(*endpoint);
  auto catalog = get_console_command_catalog_over_tcp(*_endpoint);
  if (!catalog) {
    _endpoint.reset();
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = catalog.error().message_;
    return std::unexpected(std::move(catalog.error()));
  }
  _state.command_catalog_version_ = catalog->version_;
  _state.commands_.reserve(catalog->commands_.size());
  for (auto& command : catalog->commands_) {
    console_command_view converted{.key_                 = std::move(command.key_),
                                   .path_                = std::move(command.path_),
                                   .summary_             = std::move(command.summary_),
                                   .usage_               = std::move(command.usage_),
                                   .mutating_            = command.mutating_,
                                   .available_           = command.available_,
                                   .required_capability_ = std::move(command.required_capability_),
                                   .arguments_           = {}};
    converted.arguments_.reserve(command.arguments_.size());
    for (auto& argument : command.arguments_) {
      converted.arguments_.push_back({.name_       = std::move(argument.name_),
                                      .required_   = argument.required_,
                                      .repeated_   = argument.repeated_,
                                      .candidates_ = std::move(argument.candidates_)});
    }
    _state.commands_.push_back(std::move(converted));
  }
  _state.connection_ = console_connection_state::connected;
  _state.last_error_ = std::nullopt;
  return {};
}

auto console_controller::refresh_workspace_controls() -> void {
  // Read once per connection: `connect` clears the cache, and a projection that could not be read is not cached so a
  // transient failure is retried rather than frozen into a permanent "unadvertised".
  if (_state.workspace_controls_.negotiated_ || !_endpoint) {
    return;
  }
  auto capabilities = workspace_capabilities_over_tcp(*_endpoint);
  if (!capabilities) {
    return;
  }
  // Exactly the predicate `list_workspaces` and `select_workspace` refuse on, so the rendered affordance and the
  // executed one cannot disagree about what the daemon advertises.
  _state.workspace_controls_ = {.negotiated_       = true,
                                .list_available_   = capabilities->serving_ && capabilities->registry_version_ >= 1U,
                                .select_available_ = capabilities->serving_ && capabilities->selection_version_ >= 1U};
}

auto console_controller::workspace_controls() -> console_workspace_controls_view {
  refresh_workspace_controls();
  return _state.workspace_controls_;
}

auto console_controller::refresh_model_completions() -> void {
  if (!_endpoint) {
    return;
  }
  auto catalog = list_model_completion_records_over_tcp(*_endpoint);
  if (!catalog) {
    return;
  }
  _state.model_identities_.clear();
  _state.selectable_model_identities_.clear();
  _state.model_identities_.reserve(catalog->size());
  _state.selectable_model_identities_.reserve(catalog->size());
  const auto contains_terminal_control = [](std::string_view value) {
    return std::ranges::any_of(value, [](char byte) {
      const auto code = static_cast<unsigned char>(byte);
      return code < 0x20U || code == 0x7fU;
    });
  };
  for (const auto& model : *catalog) {
    if (contains_terminal_control(model.provider_) || contains_terminal_control(model.model_)) {
      continue;
    }
    const auto identity = std::format("{}/{}", model.provider_, model.model_);
    _state.model_identities_.push_back(identity);
    if (model.selection_eligible_) {
      _state.selectable_model_identities_.push_back(identity);
    }
  }
  auto sort_unique = [](auto& values) {
    std::ranges::sort(values);
    const auto duplicates = std::ranges::unique(values);
    values.erase(duplicates.begin(), duplicates.end());
  };
  sort_unique(_state.model_identities_);
  sort_unique(_state.selectable_model_identities_);
}

auto console_completions(std::span<const console_command_view> commands, std::string_view input) -> std::vector<std::string> {
  if (!input.starts_with('/')) {
    return {};
  }
  std::vector<std::string> result;
  for (const auto& command : commands) {
    if (command.usage_.starts_with(input)) {
      result.push_back(command.usage_);
      continue;
    }
    const auto separator = input.rfind(' ');
    if (separator == std::string_view::npos || command.arguments_.empty()) {
      continue;
    }
    const auto prefix = input.substr(separator + 1);
    for (const auto& argument : command.arguments_) {
      for (const auto& candidate : argument.candidates_) {
        if (candidate.starts_with(prefix)) {
          result.push_back(candidate);
        }
      }
    }
  }
  std::ranges::sort(result);
  const auto duplicates = std::ranges::unique(result);
  result.erase(duplicates.begin(), duplicates.end());
  return result;
}

auto console_controller::completions(std::string_view input) -> std::vector<std::string> {
  if (input.starts_with("/models explain ") || input.starts_with("/models select ")) {
    refresh_model_completions();
  }
  auto       result          = console_completions(_state.commands_, input);
  const auto complete_models = [&result, input](std::string_view prefix, std::span<const std::string> identities) {
    if (!input.starts_with(prefix)) {
      return;
    }
    const auto identity_prefix = input.substr(prefix.size());
    for (const auto& identity : identities) {
      if (identity.starts_with(identity_prefix)) {
        result.push_back(identity);
      }
    }
  };
  complete_models("/models explain ", _state.model_identities_);
  complete_models("/models select ", _state.selectable_model_identities_);
  constexpr std::string_view select_prefix = "/models select ";
  if (input.starts_with(select_prefix) && std::string_view("auto").starts_with(input.substr(select_prefix.size()))) {
    result.emplace_back("auto");
  }
  auto local = local_control_completions(input);
  result.insert(result.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
  auto workspace = workspace_control_completions(input, workspace_controls());
  result.insert(result.end(), std::make_move_iterator(workspace.begin()), std::make_move_iterator(workspace.end()));
  std::ranges::sort(result);
  const auto duplicates = std::ranges::unique(result);
  result.erase(duplicates.begin(), duplicates.end());
  return result;
}

auto workspace_control_completions(std::string_view input, const console_workspace_controls_view& controls)
    -> std::vector<std::string> {
  // Offer each usage only while the connected daemon advertises the axis that
  // serves it, matching the predicates `list_workspaces` and `select_workspace`
  // refuse on below. Completing a control the daemon will refuse invites the
  // operator to type a command whose only possible outcome is a refusal.
  const std::array<std::pair<std::string_view, bool>, 2U> usages{{
      {std::string_view("/workspace list"), controls.list_available_},
      {std::string_view("/workspace select <id> <revision>"), controls.select_available_},
  }};
  std::vector<std::string>                                result;
  for (const auto& [usage, advertised] : usages) {
    if (advertised && usage.starts_with(input)) {
      result.emplace_back(usage);
    }
  }
  return result;
}

auto console_controller::require_endpoint() -> std::expected<std::reference_wrapper<const tcp_endpoint>, ingress_error> {
  if (!_endpoint) {
    if (auto connected = connect(); !connected) {
      return std::unexpected(std::move(connected.error()));
    }
  }
  return std::cref(*_endpoint);
}

auto console_controller::apply_session(const console_session_record& session, bool selecting)
    -> std::expected<void, ingress_error> {
  if (session.id_.empty()) {
    return std::unexpected(reducer_error("daemon returned a console session without an id"));
  }
  const auto changing_session = selecting || !_state.session_id_ || *_state.session_id_ != session.id_;
  if (changing_session && _pending_mutation && _pending_mutation->session_id_ != session.id_) {
    return std::unexpected(
        conflict_error("cannot change console sessions while an input mutation has an unresolved transport outcome"));
  }
  if (changing_session) {
    _state.session_id_ = session.id_;
    _state.cursor_     = 0;
    _state.transcript_.clear();
    _state.linked_runs_.clear();
    _state.active_turn_status_ = std::nullopt;
    _state.selected_workspace_.reset();
  } else if (session.last_entry_sequence_ < _state.cursor_) {
    return std::unexpected(reducer_error(
        std::format("daemon session cursor regressed from {} to {}", _state.cursor_, session.last_entry_sequence_)));
  }
  _state.title_                       = session.title_;
  _state.session_status_              = session.status_;
  _state.session_last_entry_sequence_ = session.last_entry_sequence_;
  return {};
}

auto console_controller::list_workspaces() -> std::expected<std::vector<console_workspace_view>, ingress_error> {
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto capabilities = workspace_capabilities_over_tcp(endpoint->get());
  if (!capabilities) {
    return std::unexpected(std::move(capabilities.error()));
  }
  if (!capabilities->serving_ || capabilities->registry_version_ < 1U) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::unavailable,
                                         .message_ = "daemon workspace registry capability is unavailable or degraded"});
  }
  auto listed = list_workspaces_over_tcp(endpoint->get());
  if (!listed) {
    _state.last_error_ = listed.error().message_;
    return std::unexpected(std::move(listed.error()));
  }
  std::vector<console_workspace_view> result;
  result.reserve(listed->size());
  for (auto& workspace : *listed) {
    result.push_back({.id_                = std::move(workspace.id_),
                      .revision_          = workspace.revision_,
                      .display_name_      = std::move(workspace.display_name_),
                      .status_            = std::move(workspace.status_),
                      .registration_mode_ = std::move(workspace.registration_mode_),
                      .mount_mode_        = std::move(workspace.mount_mode_)});
  }
  _state.workspaces_ = result;
  _state.last_error_.reset();
  return result;
}

auto console_controller::select_workspace(std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<void, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before selecting a workspace"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto capabilities = workspace_capabilities_over_tcp(endpoint->get());
  if (!capabilities) {
    return std::unexpected(std::move(capabilities.error()));
  }
  if (!capabilities->serving_ || capabilities->selection_version_ < 1U) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::unavailable,
                                         .message_ = "daemon workspace selection capability is unavailable or degraded"});
  }
  auto selected =
      select_workspace_over_tcp(endpoint->get(), _next_request_id(), *_state.session_id_, workspace_id, expected_revision);
  if (!selected) {
    _state.last_error_ = selected.error().message_;
    return std::unexpected(std::move(selected.error()));
  }
  if (selected->console_session_id_ != *_state.session_id_) {
    return std::unexpected(reducer_error("daemon returned a workspace selection for another console"));
  }
  auto& workspace            = selected->workspace_;
  _state.selected_workspace_ = console_workspace_view{.id_                = std::move(workspace.id_),
                                                      .revision_          = workspace.revision_,
                                                      .display_name_      = std::move(workspace.display_name_),
                                                      .status_            = std::move(workspace.status_),
                                                      .registration_mode_ = std::move(workspace.registration_mode_),
                                                      .mount_mode_        = std::move(workspace.mount_mode_)};
  _state.last_error_.reset();
  return {};
}

auto console_controller::model_catalog_page(std::string page_token)
    -> std::expected<console_model_catalog_page_view, ingress_error> {
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto page = list_models_over_tcp(endpoint->get(), std::move(page_token));
  if (!page) {
    return std::unexpected(std::move(page.error()));
  }
  console_model_catalog_page_view result{.page_token_            = std::move(page->page_token_),
                                         .next_page_token_       = std::move(page->next_page_token_),
                                         .models_                = {},
                                         .snapshot_key_          = std::move(page->snapshot_.key_),
                                         .catalog_revision_      = page->snapshot_.catalog_revision_,
                                         .availability_evidence_ = std::move(page->snapshot_.availability_evidence_)};
  result.models_.reserve(page->models_.size());
  for (auto& model : page->models_) {
    result.models_.push_back({.provider_           = std::move(model.provider_),
                              .model_              = std::move(model.model_),
                              .state_              = std::move(model.state_),
                              .reason_             = std::move(model.reason_),
                              .selection_eligible_ = model.selection_eligible_});
  }
  return result;
}

auto console_controller::current_model_selection() -> std::expected<console_model_selection_view, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before reading its model selection"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto selection = get_console_model_selection_over_tcp(endpoint->get(), *_state.session_id_);
  if (!selection) {
    return std::unexpected(std::move(selection.error()));
  }
  if (selection->console_session_id_ != *_state.session_id_) {
    return std::unexpected(reducer_error("daemon returned a model selection for another console"));
  }
  return console_model_selection_view{.revision_ = selection->revision_,
                                      .mode_     = std::move(selection->mode_),
                                      .provider_ = std::move(selection->provider_),
                                      .model_    = std::move(selection->model_)};
}

auto console_controller::select_model(std::uint64_t expected_revision, std::optional<std::string> provider,
                                      std::optional<std::string> model)
    -> std::expected<console_model_selection_view, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before selecting a model"));
  }
  if (provider.has_value() != model.has_value()) {
    return std::unexpected(reducer_error("a model pin requires an exact provider and model"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto selection = select_console_model_over_tcp(endpoint->get(), _next_request_id(), *_state.session_id_, expected_revision,
                                                 std::move(provider), std::move(model));
  if (!selection) {
    return std::unexpected(std::move(selection.error()));
  }
  if (selection->console_session_id_ != *_state.session_id_) {
    return std::unexpected(reducer_error("daemon committed a model selection for another console"));
  }
  return console_model_selection_view{.revision_ = selection->revision_,
                                      .mode_     = std::move(selection->mode_),
                                      .provider_ = std::move(selection->provider_),
                                      .model_    = std::move(selection->model_)};
}

auto console_controller::refresh_models() -> std::expected<std::uint64_t, ingress_error> {
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto refreshed = refresh_models_over_tcp(endpoint->get(), _next_request_id());
  if (!refreshed) {
    return std::unexpected(std::move(refreshed.error()));
  }
  return refreshed->catalog_revision_;
}

auto console_controller::watch_models(std::uint64_t after_revision, bool replay_only, std::stop_token stop,
                                      const std::function<void(std::uint64_t)>& observer) -> std::expected<void, ingress_error> {
  if (!observer) {
    return std::unexpected(reducer_error("model catalog watch observer is required"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return watch_models_over_tcp(
      endpoint->get(), after_revision, replay_only,
      [&observer](const model_catalog_revision_record& revision) -> std::expected<void, ingress_error> {
        observer(revision.sequence_);
        return {};
      },
      stop);
}

auto console_controller::create_session(std::optional<std::string> title) -> std::expected<void, ingress_error> {
  if (_pending_mutation) {
    return std::unexpected(
        conflict_error("cannot create a console session while an input mutation has an unresolved transport outcome"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto created = create_console_over_tcp(endpoint->get(), _next_request_id(), std::move(title));
  if (!created) {
    _state.last_error_ = created.error().message_;
    return std::unexpected(std::move(created.error()));
  }
  return apply_session(*created, true);
}

auto console_controller::list_sessions(bool include_closed) -> std::expected<std::vector<console_session_view>, ingress_error> {
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto listed = list_consoles_over_tcp(endpoint->get(), include_closed);
  if (!listed) {
    _state.last_error_ = listed.error().message_;
    return std::unexpected(std::move(listed.error()));
  }
  std::vector<console_session_view> sessions;
  sessions.reserve(listed->size());
  for (auto& session : *listed) {
    sessions.push_back({.id_                  = std::move(session.id_),
                        .title_               = std::move(session.title_),
                        .status_              = std::move(session.status_),
                        .last_entry_sequence_ = session.last_entry_sequence_});
  }
  _state.sessions_   = sessions;
  _state.last_error_ = std::nullopt;
  return sessions;
}

auto console_controller::select_session(std::string_view session_id) -> std::expected<void, ingress_error> {
  if (_pending_mutation && _pending_mutation->session_id_ != session_id) {
    return std::unexpected(
        conflict_error("cannot change console sessions while an input mutation has an unresolved transport outcome"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto selected = get_console_over_tcp(endpoint->get(), session_id);
  if (!selected) {
    _state.last_error_ = selected.error().message_;
    return std::unexpected(std::move(selected.error()));
  }
  if (auto applied = apply_session(*selected, !_state.session_id_ || *_state.session_id_ != selected->id_); !applied) {
    return applied;
  }
  auto replayed = watch_console_over_tcp(endpoint->get(), selected->id_, _state.cursor_, true,
                                         [this](const console_entry_record& entry) { return apply_record(entry); }, {});
  if (!replayed) {
    _state.last_error_ = replayed.error().message_;
    return replayed;
  }
  _state.last_error_ = std::nullopt;
  return {};
}

auto console_controller::select_linked_run(std::string_view session_id, std::string_view run_id)
    -> std::expected<void, ingress_error> {
  auto endpoint = require_endpoint();
  if (!endpoint)
    return std::unexpected(std::move(endpoint.error()));
  auto authorized = prepare_run_follow_over_tcp(
      endpoint->get(), {.console_session_id_ = std::string(session_id), .run_id_ = std::string(run_id), .after_sequence_ = 0U});
  if (!authorized)
    return std::unexpected(std::move(authorized.error()));
  if (authorized->console_session_id_ != session_id || authorized->run_id_ != run_id || authorized->after_sequence_ != 0U)
    return std::unexpected(reducer_error("daemon returned a conflicting linked-run authorization"));
  _state.session_id_ = std::string(session_id);
  _state.linked_runs_.push_back({.run_id_ = std::string(run_id), .relationship_ = {}});
  return {};
}

auto console_controller::close_session() -> std::expected<void, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before closing"));
  }
  if (_pending_mutation) {
    return std::unexpected(
        conflict_error("cannot close a console session while an input mutation has an unresolved transport outcome"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto closed = close_console_over_tcp(endpoint->get(), _next_request_id(), *_state.session_id_);
  if (!closed) {
    _state.last_error_ = closed.error().message_;
    return std::unexpected(std::move(closed.error()));
  }
  if (auto applied = apply_session(*closed, false); !applied) {
    _state.last_error_ = applied.error().message_;
    return applied;
  }
  _state.last_error_ = std::nullopt;
  return {};
}

auto console_controller::apply_record(const console_entry_record& entry) -> std::expected<void, ingress_error> {
  if (!_state.session_id_ || *_state.session_id_ != entry.console_session_id_) {
    return std::unexpected(reducer_error("committed console entry belongs to a different session"));
  }
  console_entry_view view{
      .id_           = entry.id_,
      .sequence_     = entry.sequence_,
      .kind_         = entry.kind_,
      .content_json_ = entry.content_json_,
      .turn_status_  = entry.turn_status_,
      .run_links_    = {},
      .text_         = entry.text_,
      .status_       = entry.status_,
      .summary_      = entry.summary_,
      .run_id_       = entry.run_id_,
      .follow_directive_ =
          entry.follow_directive_
              ? std::optional<console_follow_directive_view>{{.console_session_id_ = entry.follow_directive_->console_session_id_,
                                                              .run_id_             = entry.follow_directive_->run_id_,
                                                              .after_sequence_     = entry.follow_directive_->after_sequence_,
                                                              .current_sequence_   = entry.follow_directive_->current_sequence_}}
              : std::nullopt,
      .shows_command_catalog_         = entry.shows_command_catalog_,
      .pending_interaction_count_     = entry.pending_interaction_count_,
      .pending_interaction_ids_       = entry.pending_interaction_ids_,
      .replaces_pending_interactions_ = entry.replaces_pending_interactions_,
      .resolved_interaction_id_       = entry.resolved_interaction_id_,
      .structured_fields_             = entry.structured_fields_,
      .terminal_interaction_ids_      = entry.terminal_interaction_ids_};
  view.run_links_.reserve(entry.run_links_.size());
  for (const auto& link : entry.run_links_) {
    view.run_links_.push_back({.run_id_ = link.run_id_, .relationship_ = link.relationship_});
  }
  return commit_entry(std::move(view));
}

auto console_controller::commit_entry(console_entry_view entry) -> std::expected<void, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before reducing entries"));
  }
  if (entry.sequence_ == 0) {
    return std::unexpected(reducer_error("committed console entry sequence must be positive"));
  }
  if (entry.sequence_ <= _state.cursor_) {
    const auto& present = _state.transcript_.at(static_cast<std::size_t>(entry.sequence_ - 1));
    if (present.id_ != entry.id_ || present.kind_ != entry.kind_ ||
        !console_content_equal(present.content_json_, entry.content_json_)) {
      return std::unexpected(reducer_error(std::format("conflicting committed console entry at sequence {}", entry.sequence_)));
    }
    return {};
  }
  if (entry.sequence_ != _state.cursor_ + 1) {
    return std::unexpected(
        reducer_error(std::format("committed console entry gap: expected {}, received {}", _state.cursor_ + 1, entry.sequence_)));
  }
  for (const auto& linked : entry.run_links_) {
    if (std::ranges::none_of(_state.linked_runs_, [&linked](const auto& present) { return present.run_id_ == linked.run_id_; })) {
      _state.linked_runs_.push_back(linked);
    }
  }
  if (entry.follow_directive_)
    _state.follow_directives_.push_back(*entry.follow_directive_);
  if (entry.replaces_pending_interactions_) {
    for (auto& present : _state.transcript_) {
      present.pending_interaction_ids_.clear();
      if (present.pending_interaction_count_)
        present.pending_interaction_count_ = 0U;
    }
  }
  if (entry.resolved_interaction_id_) {
    for (auto& present : _state.transcript_) {
      std::erase(present.pending_interaction_ids_, *entry.resolved_interaction_id_);
      if (present.pending_interaction_count_)
        present.pending_interaction_count_ = present.pending_interaction_ids_.size();
    }
  }
  for (const auto& terminal_id : entry.terminal_interaction_ids_) {
    for (auto& present : _state.transcript_) {
      std::erase(present.pending_interaction_ids_, terminal_id);
      if (present.pending_interaction_count_)
        present.pending_interaction_count_ = present.pending_interaction_ids_.size();
    }
  }
  if (entry.pending_interaction_count_) {
    std::unordered_set<std::string> present_ids;
    for (const auto& present : _state.transcript_)
      present_ids.insert(present.pending_interaction_ids_.begin(), present.pending_interaction_ids_.end());
    std::erase_if(entry.pending_interaction_ids_, [&present_ids](const auto& id) { return !present_ids.insert(id).second; });
    entry.pending_interaction_count_ = entry.pending_interaction_ids_.size();
  }
  if (entry.turn_status_) {
    if (*entry.turn_status_ == "CONSOLE_TURN_STATUS_ACCEPTED" || *entry.turn_status_ == "CONSOLE_TURN_STATUS_RUNNING" ||
        *entry.turn_status_ == "CONSOLE_TURN_STATUS_WAITING") {
      _state.active_turn_status_ = entry.turn_status_;
    } else {
      _state.active_turn_status_ = std::nullopt;
    }
  }
  _state.transcript_.push_back(std::move(entry));
  _state.cursor_                      = _state.transcript_.back().sequence_;
  _state.session_last_entry_sequence_ = std::max(_state.session_last_entry_sequence_, _state.cursor_);
  return {};
}

auto console_controller::submit(std::string_view input) -> std::expected<void, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before submitting input"));
  }
  if (input == "/workspace list") {
    auto listed = list_workspaces();
    if (!listed) {
      return std::unexpected(std::move(listed.error()));
    }
    return {};
  }
  constexpr std::string_view select_prefix = "/workspace select ";
  if (input.starts_with(select_prefix)) {
    const auto    arguments = input.substr(select_prefix.size());
    const auto    separator = arguments.find(' ');
    std::uint64_t revision{};
    if (separator == std::string_view::npos || separator == 0 || separator + 1 == arguments.size()) {
      return std::unexpected(reducer_error("usage: /workspace select <id> <revision>"));
    }
    const auto revision_text = arguments.substr(separator + 1);
    const auto [end, code]   = std::from_chars(revision_text.data(), revision_text.data() + revision_text.size(), revision);
    if (code != std::errc{} || end != revision_text.data() + revision_text.size() || revision == 0) {
      return std::unexpected(reducer_error("workspace revision must be a positive integer"));
    }
    return select_workspace(arguments.substr(0, separator), revision);
  }
  if (_pending_mutation) {
    if (_pending_mutation->session_id_ != *_state.session_id_ || _pending_mutation->input_ != input) {
      return std::unexpected(conflict_error("a different console input cannot reuse an unresolved mutation request id"));
    }
  } else {
    _pending_mutation = console_pending_mutation_view{
        .request_id_ = _next_request_id(), .session_id_ = *_state.session_id_, .input_ = std::string(input)};
  }

  std::optional<ingress_error> last_failure;
  for (std::size_t attempt = 0; attempt <= submit_reconnect_policy.maximum_attempts_; ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(console_reconnect_delay(submit_reconnect_policy, attempt - 1));
      _endpoint.reset();
      if (auto replayed = select_session(_pending_mutation->session_id_); !replayed) {
        last_failure = std::move(replayed.error());
        if (last_failure->code_ != ingress_error_code::internal) {
          return std::unexpected(std::move(*last_failure));
        }
        continue;
      }
    }
    auto endpoint = require_endpoint();
    if (!endpoint) {
      last_failure = std::move(endpoint.error());
      if (last_failure->code_ != ingress_error_code::internal) {
        return std::unexpected(std::move(*last_failure));
      }
      continue;
    }
    auto submitted = submit_console_over_tcp(endpoint->get(), _pending_mutation->request_id_, _pending_mutation->session_id_,
                                             _pending_mutation->input_);
    if (!submitted) {
      _state.last_error_ = submitted.error().message_;
      last_failure       = std::move(submitted.error());
      if (last_failure->code_ != ingress_error_code::internal) {
        _pending_mutation.reset();
        return std::unexpected(std::move(*last_failure));
      }
      continue;
    }
    const auto replay_missing_before =
        [&](const std::optional<console_entry_record>& returned) -> std::expected<void, ingress_error> {
      if (!returned || returned->sequence_ <= _state.cursor_ + 1U) {
        return {};
      }
      return watch_console_over_tcp(endpoint->get(), *_state.session_id_, _state.cursor_, true,
                                    [this](const console_entry_record& entry) { return apply_record(entry); }, {});
    };
    if (auto replayed = replay_missing_before(submitted->input_entry_); !replayed) {
      _state.last_error_ = replayed.error().message_;
      return replayed;
    }
    if (submitted->input_entry_) {
      if (auto applied = apply_record(*submitted->input_entry_); !applied) {
        return applied;
      }
    }
    if (auto replayed = replay_missing_before(submitted->result_entry_); !replayed) {
      _state.last_error_ = replayed.error().message_;
      return replayed;
    }
    if (submitted->result_entry_) {
      if (auto applied = apply_record(*submitted->result_entry_); !applied) {
        return applied;
      }
    }
    _pending_mutation.reset();
    _state.last_error_ = std::nullopt;
    return {};
  }
  return std::unexpected(std::move(*last_failure));
}

auto console_controller::watch_once(std::stop_token stop, const std::function<void(const console_entry_view&)>& observer)
    -> std::expected<void, ingress_error> {
  if (!_state.session_id_) {
    return std::unexpected(reducer_error("select or create a console session before watching"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  _state.connection_ = console_connection_state::connected;
  auto result        = watch_console_over_tcp(
      endpoint->get(), *_state.session_id_, _state.cursor_, false,
      [this, &observer](const console_entry_record& entry) {
        const auto previous_cursor = _state.cursor_;
        auto       applied         = apply_record(entry);
        if (applied && observer && _state.cursor_ != previous_cursor) {
          observer(_state.transcript_.back());
        }
        return applied;
      },
      stop);
  if (result && !stop.stop_requested()) {
    result = std::unexpected(
        ingress_error{.code_ = ingress_error_code::internal, .message_ = "console watch ended before local stop"});
  }
  if (!result) {
    _state.connection_ = console_connection_state::disconnected;
    _state.last_error_ = result.error().message_;
  }
  return result;
}

auto console_controller::follow(const console_reconnect_policy& policy, std::stop_token stop,
                                const std::function<void(const console_entry_view&)>& observer)
    -> std::expected<void, ingress_error> {
  std::optional<ingress_error> last_failure;
  for (std::size_t attempt = 0; attempt <= policy.maximum_attempts_; ++attempt) {
    if (stop.stop_requested()) {
      this->stop();
      return {};
    }
    if (attempt > 0) {
      auto remaining = console_reconnect_delay(policy, attempt - 1);
      while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
        const auto slice = std::min(remaining, std::chrono::milliseconds(20));
        std::this_thread::sleep_for(slice);
        remaining -= slice;
      }
      if (stop.stop_requested()) {
        this->stop();
        return {};
      }
      _endpoint.reset();
      const auto selected_session = *_state.session_id_;
      const auto previous_size    = _state.transcript_.size();
      if (auto refreshed = select_session(selected_session); !refreshed) {
        last_failure = std::move(refreshed.error());
        if (last_failure->code_ != ingress_error_code::internal) {
          return std::unexpected(std::move(*last_failure));
        }
        continue;
      }
      if (observer) {
        for (std::size_t index = previous_size; index < _state.transcript_.size(); ++index) {
          observer(_state.transcript_[index]);
        }
      }
    }
    auto watched = watch_once(stop, observer);
    if (watched) {
      if (stop.stop_requested()) {
        this->stop();
      }
      return {};
    }
    last_failure = std::move(watched.error());
    if (last_failure->code_ != ingress_error_code::internal) {
      return std::unexpected(std::move(*last_failure));
    }
  }
  return std::unexpected(std::move(*last_failure));
}

auto console_controller::follow_linked_run(std::string_view run_id, const console_reconnect_policy& policy, std::stop_token stop,
                                           const std::function<void(const console_run_status_view&)>& observer)
    -> std::expected<void, ingress_error> {
  if (std::ranges::none_of(_state.linked_runs_, [run_id](const auto& linked) { return linked.run_id_ == run_id; })) {
    return std::unexpected(reducer_error("run is not linked to the selected console"));
  }
  auto endpoint = require_endpoint();
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto snapshot = get_linked_run_over_tcp(endpoint->get(), run_id);
  if (!snapshot) {
    return std::unexpected(std::move(snapshot.error()));
  }
  std::string   last_status = snapshot->status_;
  std::uint64_t cursor      = snapshot->last_event_sequence_;
  if (observer) {
    observer(run_status_view(snapshot->run_id_, snapshot->status_, snapshot->last_event_sequence_));
  }
  if (terminal_run_status(last_status)) {
    return {};
  }

  std::optional<ingress_error> last_failure;
  for (std::size_t attempt = 0; attempt <= policy.maximum_attempts_; ++attempt) {
    if (stop.stop_requested()) {
      return {};
    }
    if (attempt > 0) {
      auto remaining = console_reconnect_delay(policy, attempt - 1);
      while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
        const auto slice = std::min(remaining, std::chrono::milliseconds(20));
        std::this_thread::sleep_for(slice);
        remaining -= slice;
      }
      if (stop.stop_requested()) {
        return {};
      }
      _endpoint.reset();
      endpoint = require_endpoint();
      if (!endpoint) {
        last_failure = std::move(endpoint.error());
        continue;
      }
    }
    auto watched = watch_linked_run_over_tcp(
        endpoint->get(), run_id, cursor,
        [&](const console_run_status_record& status) -> std::expected<void, ingress_error> {
          cursor = std::max(cursor, status.sequence_);
          if (!status.status_ || *status.status_ == last_status) {
            return std::expected<void, ingress_error>{};
          }
          last_status = *status.status_;
          if (observer) {
            observer(run_status_view(status.run_id_, *status.status_, status.sequence_));
          }
          return std::expected<void, ingress_error>{};
        },
        stop);
    if (watched || stop.stop_requested() || terminal_run_status(last_status)) {
      return {};
    }
    last_failure = std::move(watched.error());
    if (last_failure->code_ != ingress_error_code::internal) {
      return std::unexpected(std::move(*last_failure));
    }
  }
  return std::unexpected(std::move(*last_failure));
}

auto console_controller::follow_linked_run(std::string_view run_id, std::uint64_t after_sequence,
                                           const console_reconnect_policy& policy, std::stop_token stop,
                                           const std::function<void(const console_run_status_view&)>& observer)
    -> std::expected<void, ingress_error> {
  if (!_state.session_id_ ||
      std::ranges::none_of(_state.linked_runs_, [run_id](const auto& linked) { return linked.run_id_ == run_id; }))
    return std::unexpected(reducer_error("run is not linked to the selected console"));
  auto endpoint = require_endpoint();
  if (!endpoint)
    return std::unexpected(std::move(endpoint.error()));
  auto directive = prepare_run_follow_over_tcp(
      endpoint->get(),
      {.console_session_id_ = *_state.session_id_, .run_id_ = std::string(run_id), .after_sequence_ = after_sequence});
  if (!directive)
    return std::unexpected(std::move(directive.error()));
  if (directive->console_session_id_ != *_state.session_id_ || directive->run_id_ != run_id ||
      directive->after_sequence_ != after_sequence || directive->after_sequence_ > directive->current_sequence_)
    return std::unexpected(reducer_error("daemon returned a conflicting run follow directive"));

  std::uint64_t                cursor = directive->after_sequence_;
  std::optional<std::string>   last_status;
  std::optional<ingress_error> last_failure;
  for (std::size_t attempt = 0; attempt <= policy.maximum_attempts_; ++attempt) {
    if (stop.stop_requested())
      return {};
    if (attempt > 0) {
      auto remaining = console_reconnect_delay(policy, attempt - 1);
      while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
        const auto slice = std::min(remaining, std::chrono::milliseconds(20));
        std::this_thread::sleep_for(slice);
        remaining -= slice;
      }
      if (stop.stop_requested())
        return {};
      _endpoint.reset();
      endpoint = require_endpoint();
      if (!endpoint) {
        last_failure = std::move(endpoint.error());
        continue;
      }
    }
    auto watched = watch_linked_run_over_tcp(
        endpoint->get(), run_id, cursor,
        [&](const console_run_status_record& status) -> std::expected<void, ingress_error> {
          if (cursor == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(reducer_error("linked run event followed the maximum durable cursor"));
          if (status.sequence_ != cursor + 1U)
            return std::unexpected(
                reducer_error(std::format("linked run event gap: expected {}, received {}", cursor + 1U, status.sequence_)));
          cursor = status.sequence_;
          if (!status.status_ || status.status_ == last_status)
            return {};
          last_status = status.status_;
          if (observer)
            observer(run_status_view(status.run_id_, *status.status_, status.sequence_));
          return {};
        },
        stop, *_state.session_id_);
    if (watched || stop.stop_requested() || (last_status && terminal_run_status(*last_status)))
      return {};
    last_failure = std::move(watched.error());
    if (last_failure->code_ != ingress_error_code::internal)
      return std::unexpected(std::move(*last_failure));
  }
  return std::unexpected(std::move(*last_failure));
}

auto console_controller::reduce_committed_entry(std::string_view session_id, std::uint64_t sequence, std::string_view id,
                                                std::string_view kind, std::string_view content_json)
    -> std::expected<void, ingress_error> {
  if (!_state.session_id_ || *_state.session_id_ != session_id) {
    return std::unexpected(reducer_error("committed console entry belongs to a different session"));
  }
  return commit_entry(console_entry_view{
      .id_                            = std::string(id),
      .sequence_                      = sequence,
      .kind_                          = std::string(kind),
      .content_json_                  = std::string(content_json),
      .turn_status_                   = std::nullopt,
      .run_links_                     = {},
      .text_                          = std::nullopt,
      .status_                        = std::nullopt,
      .summary_                       = std::nullopt,
      .run_id_                        = std::nullopt,
      .follow_directive_              = std::nullopt,
      .shows_command_catalog_         = false,
      .pending_interaction_count_     = std::nullopt,
      .pending_interaction_ids_       = {},
      .replaces_pending_interactions_ = false,
      .resolved_interaction_id_       = std::nullopt,
      .structured_fields_             = {},
      .terminal_interaction_ids_      = {},
  });
}

auto console_controller::stop() noexcept -> void {
  _state.connection_ = console_connection_state::stopped;
}

} // namespace centurion::cli
