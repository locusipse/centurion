/**
 * @file
 * @brief Implements durable console sessions, commands, chat admission, and watches.
 *
 * The engine authorizes principals, mutates console state through repositories, freezes model/workspace authority for
 * new turns, and emits monotonic snapshots consumed by ConsoleService.
 * @see console_engine.hpp
 * @see chat_prerequisites.hpp
 */
#include "console_engine.hpp"

#include "console_command.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <format>
#include <limits>
#include <thread>
#include <utility>

import centurion.crypto;
import centurion.notify;
import centurion.runtime.policy;
import centurion.store;
import centurion.daemon.bounded_stream;
import etc.json;

namespace centurion::service {

struct console_engine::notification_state {
  notify::sequence_notifier notifier_;
};

namespace {

auto domain_error(store::error failure) -> console_error {
  if (failure.code() == store::error_code::invalid_state) {
    const auto message = failure.message();
    const auto split   = message.find('\n');
    if (split != std::string_view::npos) {
      const auto code = message.substr(0, split);
      const auto text = std::string(message.substr(split + 1U));
      if (code == "invalid_argument")
        return {console_error_code::invalid_argument, text};
      if (code == "not_found")
        return {console_error_code::not_found, text};
      if (code == "conflict")
        return {console_error_code::conflict, text};
      if (code == "failed_precondition")
        return {console_error_code::failed_precondition, text};
      if (code == "resource_exhausted")
        return {console_error_code::resource_exhausted, text};
    }
  }
  switch (failure.code()) {
  case store::error_code::exhausted:
    return {console_error_code::resource_exhausted, std::string(failure.message())};
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return {console_error_code::invalid_argument, std::string(failure.message())};
  case store::error_code::not_found:
    return {console_error_code::not_found, "console session does not exist"};
  case store::error_code::already_exists:
  case store::error_code::conflict:
    return {console_error_code::conflict, std::string(failure.message())};
  case store::error_code::invalid_state:
    return {console_error_code::failed_precondition, std::string(failure.message())};
  case store::error_code::closed:
    return {console_error_code::unavailable, "console service is unavailable"};
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
    return {console_error_code::internal, "console persistence failed"};
  }
  std::unreachable();
}

auto path_database_factory(std::filesystem::path path) -> std::shared_ptr<store::database_connection_factory> {
  const auto options = store::options{.path_ = std::move(path), .create_ = false};
  return std::make_shared<store::database_connection_factory>(options.path_,
                                                              [options] { return store::database::open(options); });
}

auto typed_factory(const database_factory_handle& factory) -> std::shared_ptr<store::database_connection_factory> {
  return factory.get<store::database_connection_factory>();
}

auto open_database(const database_factory_handle& factory) -> std::expected<store::database, console_error> {
  const auto typed = typed_factory(factory);
  if (!typed)
    return std::unexpected(console_error(console_error_code::internal, "console store factory is unavailable"));
  auto database = typed->open();
  if (!database) {
    return std::unexpected(domain_error(std::move(database.error())));
  }
  return std::move(*database);
}

auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

auto is_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[18] != '-' || value[23] != '-' || value[14] != '7' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b')) {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (index == 8U || index == 13U || index == 18U || index == 23U) {
      continue;
    }
    if (!is_lower_hex(value[index])) {
      return false;
    }
  }
  return true;
}

auto is_valid_utf8(std::string_view value) noexcept -> bool {
  auto index = std::size_t{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size()) {
      return false;
    }
    for (std::size_t offset = 1; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U) {
        return false;
      }
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    const auto minimum = width == 1U ? 0U : width == 2U ? 0x80U : width == 3U ? 0x800U : 0x10000U;
    if (codepoint < minimum || codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU)) {
      return false;
    }
    index += width;
  }
  return true;
}

auto canonical_component(std::string_view value) -> std::string {
  return std::format("{}:{}", value.size(), value);
}

auto nested_refresh_request_id(std::string_view request_id) -> std::string {
  const auto digest = crypto::sha256_hex(std::string("models.refresh:") + std::string(request_id));
  return std::string(request_id.substr(0, 14)) + "7" + digest.substr(0, 3) + "-8" + digest.substr(3, 3) + "-" +
         digest.substr(6, 12);
}

auto nested_control_request_id(std::string_view request_id, std::string_view command_key) -> std::string {
  const auto digest = crypto::sha256_hex(std::string(command_key) + ":" + std::string(request_id));
  return std::string(request_id.substr(0, 14)) + "7" + digest.substr(0, 3) + "-8" + digest.substr(3, 3) + "-" +
         digest.substr(6, 12);
}

auto catalog_state_name(store::model_catalog_state value) -> std::string {
  switch (value) {
  case store::model_catalog_state::qualified:
    return "qualified";
  case store::model_catalog_state::unavailable:
    return "unavailable";
  case store::model_catalog_state::inventory_only:
    return "inventory_only";
  case store::model_catalog_state::unsupported:
    return "unsupported";
  case store::model_catalog_state::retired:
    return "retired";
  }
  std::unreachable();
}

auto catalog_source_name(store::model_catalog_revision_source value) -> std::string {
  switch (value) {
  case store::model_catalog_revision_source::manifest_reconciled:
    return "manifest_reconciled";
  case store::model_catalog_revision_source::refresh_succeeded:
    return "refresh_succeeded";
  case store::model_catalog_revision_source::refresh_failed:
    return "refresh_failed";
  }
  std::unreachable();
}

auto selection_mode_name(store::console_model_selection_mode value) -> std::string {
  return value == store::console_model_selection_mode::automatic ? "auto" : "pinned";
}

auto chat_support_name(store::model_chat_support value) -> std::string {
  return value == store::model_chat_support::supported ? "supported" : "unsupported";
}

auto interaction_mode_name(store::model_interaction_mode value) -> std::string {
  return value == store::model_interaction_mode::text_chat ? "text_chat" : "image";
}

auto capability_review_name(store::model_capability_review value) -> std::string {
  return value == store::model_capability_review::supported ? "supported" : "unsupported";
}

auto qualification_status_name(store::model_qualification_status value) -> std::string {
  return value == store::model_qualification_status::qualified ? "qualified" : "unqualified";
}

auto catalog_snapshot_value_from(const store::model_catalog_snapshot& source) -> model_catalog_snapshot_value {
  return {.catalog_revision_                      = source.catalog_revision_,
          .catalog_source_                        = catalog_source_name(source.catalog_source_),
          .registry_generation_                   = source.registry_generation_,
          .catalog_discovery_snapshot_id_         = source.catalog_discovery_snapshot_id_,
          .refresh_revision_                      = source.refresh_revision_,
          .refresh_outcome_                       = catalog_source_name(source.refresh_outcome_),
          .refresh_discovery_snapshot_id_         = source.refresh_discovery_snapshot_id_,
          .last_successful_discovery_snapshot_id_ = source.last_successful_discovery_snapshot_id_,
          .readiness_state_                       = source.readiness_state_,
          .readiness_reason_                      = source.readiness_reason_,
          .availability_stale_ = source.refresh_outcome_ == store::model_catalog_revision_source::refresh_failed};
}

auto catalog_value_from(const store::model_catalog_entry& source) -> model_catalog_value {
  return {.provider_                       = source.provider_,
          .model_                          = source.model_,
          .state_                          = catalog_state_name(source.state_),
          .reason_                         = source.reason_,
          .availability_stale_             = source.availability_stale_,
          .registry_entry_id_              = source.registry_entry_id_,
          .discovery_snapshot_id_          = source.discovery_snapshot_id_,
          .model_family_                   = source.model_family_,
          .chat_support_status_            = source.chat_support_status_.transform(chat_support_name),
          .interaction_mode_               = source.interaction_mode_.transform(interaction_mode_name),
          .streaming_review_               = source.streaming_review_.transform(capability_review_name),
          .tool_calls_review_              = source.tool_calls_review_.transform(capability_review_name),
          .structured_output_review_       = source.structured_output_review_.transform(capability_review_name),
          .context_limit_                  = source.context_limit_,
          .output_limit_                   = source.output_limit_,
          .priority_                       = source.priority_,
          .selection_eligible_             = source.selection_eligible_,
          .selection_reason_               = source.selection_reason_,
          .registry_generation_            = source.registry_generation_,
          .registry_entry_version_         = source.registry_entry_version_,
          .discovery_provider_             = source.discovery_provider_,
          .discovery_model_                = source.discovery_model_,
          .discovery_qualification_status_ = source.discovery_qualification_status_.transform(qualification_status_name),
          .discovery_qualification_reason_ = source.discovery_qualification_reason_,
          .route_generation_id_            = source.route_generation_id_,
          .qualification_hash_             = source.qualification_hash_,
          .selected_in_console_            = source.selected_in_console_,
          .console_selection_mode_         = source.console_selection_mode_.transform(selection_mode_name),
          .console_selection_revision_     = source.console_selection_revision_};
}

auto selection_value_from(const store::console_model_selection& source) -> console_model_selection_value {
  return {.id_                         = source.id_,
          .console_session_id_         = source.console_session_id_,
          .revision_                   = source.revision_,
          .mode_                       = selection_mode_name(source.mode_),
          .provider_                   = source.provider_,
          .model_                      = source.model_,
          .selected_registry_entry_id_ = source.selected_registry_entry_id_,
          .created_at_                 = source.created_at_,
          .replayed_                   = source.replayed_};
}

auto refresh_result_json(const model_refresh_value& result) -> std::string {
  // The writer's sticky error is unreachable for fixed-shape bodies — all
  // structural calls are balanced and every value is typed.
  const auto completed = std::chrono::duration_cast<std::chrono::milliseconds>(result.completed_at_.time_since_epoch()).count();
  etc::json::writer out;
  out.begin_object();
  out.key("admission_ready").value(result.admission_ready_);
  out.key("completed_at_unix_ms").value(static_cast<std::int64_t>(completed));
  out.key("discovered_count").value(result.discovered_count_);
  out.key("error_category");
  if (result.error_category_) {
    out.value(*result.error_category_);
  } else {
    out.null();
  }
  out.key("error_detail");
  if (result.error_detail_) {
    out.value(*result.error_detail_);
  } else {
    out.null();
  }
  out.key("generation_id");
  if (result.generation_id_) {
    out.value(*result.generation_id_);
  } else {
    out.null();
  }
  out.key("qualified_count").value(result.qualified_count_);
  out.key("readiness_detail").value(result.readiness_detail_);
  out.key("replayed").value(result.replayed_);
  out.key("snapshot_id").value(result.snapshot_id_);
  out.key("catalog_revision").value(result.catalog_revision_);
  out.key("catalog_revision_source").value(result.catalog_revision_source_);
  out.key("availability_evidence").value(result.availability_stale_ ? "stale" : "current");
  out.key("readiness_state").value(result.readiness_state_);
  out.key("readiness_reason").value(result.readiness_reason_);
  out.key("status").value(result.succeeded_ ? "succeeded" : "failed");
  out.key("unqualified_count").value(result.unqualified_count_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto run_control_result_json(const console_run_control_value& result) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("achieved_state").value(result.achieved_state_);
  out.key("cancellation_generation").value(result.cancellation_generation_);
  out.key("control_generation").value(result.control_generation_);
  out.key("event_sequence").value(result.event_sequence_);
  out.key("intent").value(result.intent_);
  out.key("quiesced").value(result.quiesced_);
  out.key("replayed").value(result.replayed_);
  out.key("run_id").value(result.run_id_);
  out.key("run_status").value(result.run_status_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto catalog_entry_json(const model_catalog_value& value) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("provider").value(value.provider_);
  out.key("model").value(value.model_);
  out.key("state").value(value.state_);
  out.key("reason").value(value.reason_);
  out.key("availability_stale").value(value.availability_stale_);
  out.key("registry_entry_id");
  if (value.registry_entry_id_) {
    out.value(*value.registry_entry_id_);
  } else {
    out.null();
  }
  out.key("discovery_snapshot_id");
  if (value.discovery_snapshot_id_) {
    out.value(*value.discovery_snapshot_id_);
  } else {
    out.null();
  }
  out.key("model_family");
  if (value.model_family_) {
    out.value(*value.model_family_);
  } else {
    out.null();
  }
  out.key("chat_support_status");
  if (value.chat_support_status_) {
    out.value(*value.chat_support_status_);
  } else {
    out.null();
  }
  out.key("interaction_mode");
  if (value.interaction_mode_) {
    out.value(*value.interaction_mode_);
  } else {
    out.null();
  }
  out.key("streaming_review");
  if (value.streaming_review_) {
    out.value(*value.streaming_review_);
  } else {
    out.null();
  }
  out.key("tool_calls_review");
  if (value.tool_calls_review_) {
    out.value(*value.tool_calls_review_);
  } else {
    out.null();
  }
  out.key("structured_output_review");
  if (value.structured_output_review_) {
    out.value(*value.structured_output_review_);
  } else {
    out.null();
  }
  out.key("context_limit");
  if (value.context_limit_) {
    out.value(*value.context_limit_);
  } else {
    out.null();
  }
  out.key("output_limit");
  if (value.output_limit_) {
    out.value(*value.output_limit_);
  } else {
    out.null();
  }
  out.key("priority");
  if (value.priority_) {
    out.value(*value.priority_);
  } else {
    out.null();
  }
  out.key("selection_eligible").value(value.selection_eligible_);
  out.key("selection_reason").value(value.selection_reason_);
  out.key("registry_generation");
  if (value.registry_generation_) {
    out.value(*value.registry_generation_);
  } else {
    out.null();
  }
  out.key("registry_entry_version");
  if (value.registry_entry_version_) {
    out.value(*value.registry_entry_version_);
  } else {
    out.null();
  }
  out.key("discovery_provider");
  if (value.discovery_provider_) {
    out.value(*value.discovery_provider_);
  } else {
    out.null();
  }
  out.key("discovery_model");
  if (value.discovery_model_) {
    out.value(*value.discovery_model_);
  } else {
    out.null();
  }
  out.key("discovery_qualification_status");
  if (value.discovery_qualification_status_) {
    out.value(*value.discovery_qualification_status_);
  } else {
    out.null();
  }
  out.key("discovery_qualification_reason");
  if (value.discovery_qualification_reason_) {
    out.value(*value.discovery_qualification_reason_);
  } else {
    out.null();
  }
  out.key("route_generation_id");
  if (value.route_generation_id_) {
    out.value(*value.route_generation_id_);
  } else {
    out.null();
  }
  out.key("qualification_hash");
  if (value.qualification_hash_) {
    out.value(*value.qualification_hash_);
  } else {
    out.null();
  }
  out.key("selected_in_console").value(value.selected_in_console_);
  out.key("console_selection_mode");
  if (value.console_selection_mode_) {
    out.value(*value.console_selection_mode_);
  } else {
    out.null();
  }
  out.key("console_selection_revision");
  if (value.console_selection_revision_) {
    out.value(*value.console_selection_revision_);
  } else {
    out.null();
  }
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto catalog_snapshot_json(const model_catalog_snapshot_value& value) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("catalog_revision").value(value.catalog_revision_);
  out.key("catalog_source").value(value.catalog_source_);
  out.key("registry_generation").value(value.registry_generation_);
  out.key("catalog_discovery_snapshot_id");
  if (value.catalog_discovery_snapshot_id_) {
    out.value(*value.catalog_discovery_snapshot_id_);
  } else {
    out.null();
  }
  out.key("refresh_revision").value(value.refresh_revision_);
  out.key("refresh_outcome").value(value.refresh_outcome_);
  out.key("refresh_discovery_snapshot_id");
  if (value.refresh_discovery_snapshot_id_) {
    out.value(*value.refresh_discovery_snapshot_id_);
  } else {
    out.null();
  }
  out.key("last_successful_discovery_snapshot_id");
  if (value.last_successful_discovery_snapshot_id_) {
    out.value(*value.last_successful_discovery_snapshot_id_);
  } else {
    out.null();
  }
  out.key("readiness_state").value(value.readiness_state_);
  out.key("readiness_reason").value(value.readiness_reason_);
  out.key("availability_stale").value(value.availability_stale_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto model_selection_json(const console_model_selection_value& value) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("id").value(value.id_);
  out.key("console_session_id").value(value.console_session_id_);
  out.key("revision").value(value.revision_);
  out.key("mode").value(value.mode_);
  out.key("provider");
  if (value.provider_) {
    out.value(*value.provider_);
  } else {
    out.null();
  }
  out.key("model");
  if (value.model_) {
    out.value(*value.model_);
  } else {
    out.null();
  }
  out.key("selected_registry_entry_id");
  if (value.selected_registry_entry_id_) {
    out.value(*value.selected_registry_entry_id_);
  } else {
    out.null();
  }
  out.key("replayed").value(value.replayed_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto exact_model_identity(std::string_view value) -> std::optional<std::pair<std::string, std::string>> {
  const auto separator = value.find('/');
  if (separator == std::string_view::npos || separator == 0U || separator + 1U == value.size() ||
      value.find('/', separator + 1U) != std::string_view::npos)
    return std::nullopt;
  return std::pair{std::string(value.substr(0U, separator)), std::string(value.substr(separator + 1U))};
}

auto workflow_agent_prompt(std::string_view input) -> std::expected<std::string, console_error> {
  auto doc = etc::json::document::parse(input);
  if (!doc || doc->root().type() != etc::json::value_type::object)
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "builtin workflow agent input must be a JSON object"));
  auto obj = doc->root().get_object();
  if (!obj)
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "builtin workflow agent input must be a JSON object"));
  auto prompt_val = doc->at_pointer("/prompt");
  if (!prompt_val)
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "builtin workflow agent input requires a non-empty prompt"));
  auto prompt = prompt_val->get<std::string_view>();
  if (!prompt || prompt->empty() ||
      std::ranges::all_of(*prompt, [](char character) { return std::isspace(static_cast<unsigned char>(character)) != 0; }))
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "builtin workflow agent input requires a non-empty prompt"));
  if (obj->size() != 1U)
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "builtin workflow agent input accepts only the prompt field"));
  return std::string(*prompt);
}

auto routing_snapshot_json(const chat_runtime_evidence& evidence) -> std::string {
  etc::json::writer out;
  out.begin_array();
  for (const auto& route : evidence.routes_) {
    out.begin_object();
    out.key("discovery_snapshot_id").value(route.discovery_snapshot_id_);
    out.key("endpoint_adapter").value(route.endpoint_adapter_);
    out.key("model").value(route.model_);
    out.key("provider").value(route.provider_);
    out.key("qualification_hash").value(route.qualification_hash_);
    out.key("qualification_set_digest").value(route.qualification_set_digest_);
    out.key("qualification_version").value(route.qualification_version_);
    out.key("qualified_generation_id").value(route.qualified_generation_id_);
    out.key("qualified_route_ordinal").value(route.qualified_route_ordinal_);
    out.key("registry_entry_id").value(route.registry_entry_id_);
    out.key("registry_entry_version").value(route.registry_entry_version_);
    out.key("registry_generation").value(route.registry_generation_);
    out.end_object();
  }
  out.end_array();
  return out.finish().value_or(std::string{});
}

auto routing_snapshot_evidence(const store::model_route_generation&                 generation,
                               std::span<const store::console_turn_route_candidate> candidates,
                               std::string_view profile = "interactive.chat.default", std::size_t maximum_tool_calls = 8U)
    -> chat_runtime_evidence {
  chat_runtime_evidence evidence{.profile_ = std::string(profile), .routes_ = {}, .maximum_tool_calls_ = maximum_tool_calls};
  evidence.routes_.reserve(candidates.size());
  for (const auto& candidate : candidates) {
    evidence.routes_.push_back({.qualified_generation_id_      = candidate.qualified_generation_id_,
                                .qualified_route_ordinal_      = candidate.qualified_route_ordinal_,
                                .registry_entry_id_            = candidate.registry_entry_id_,
                                .provider_                     = candidate.provider_,
                                .model_                        = candidate.model_,
                                .endpoint_adapter_             = candidate.endpoint_adapter_,
                                .registry_entry_version_       = candidate.registry_entry_version_,
                                .registry_generation_          = candidate.registry_generation_,
                                .discovery_snapshot_id_        = candidate.discovery_snapshot_id_,
                                .qualification_version_        = generation.qualification_version_,
                                .qualification_hash_           = candidate.qualification_hash_,
                                .qualification_set_digest_     = generation.qualification_set_digest_,
                                .turn_routing_snapshot_id_     = std::nullopt,
                                .turn_route_candidate_ordinal_ = std::nullopt});
  }
  return evidence;
}

auto blank(std::string_view value) noexcept -> bool {
  return std::ranges::all_of(
      value, [](char character) { return character == ' ' || character == '\t' || character == '\n' || character == '\r'; });
}

auto json_array(const std::vector<std::string>& values) -> std::string {
  etc::json::writer out;
  out.begin_array();
  for (const auto& v : values)
    out.value(v);
  out.end_array();
  return out.finish().value_or(std::string{});
}

auto interaction_status_name(console_interaction_status status) -> std::string_view {
  switch (status) {
  case console_interaction_status::pending:
    return "pending";
  case console_interaction_status::answered:
    return "answered";
  case console_interaction_status::expired:
    return "expired";
  case console_interaction_status::cancelled:
    return "cancelled";
  }
  std::unreachable();
}

auto parse_interaction_status(std::string_view value) -> std::optional<console_interaction_status> {
  if (value == "pending")
    return console_interaction_status::pending;
  if (value == "answered")
    return console_interaction_status::answered;
  if (value == "expired")
    return console_interaction_status::expired;
  if (value == "cancelled")
    return console_interaction_status::cancelled;
  return std::nullopt;
}

auto interaction_json(const console_interaction_value& interaction) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("id").value(interaction.id_);
  out.key("run_id").value(interaction.run_id_);
  out.key("interaction_version").value(interaction.interaction_version_);
  out.key("interaction_type").value(interaction.type_);
  out.key("interaction_status").value(interaction_status_name(interaction.status_));
  out.key("prompt").value(interaction.prompt_);
  out.key("options").begin_array();
  for (const auto& opt : interaction.options_)
    out.value(opt);
  out.end_array();
  out.key("response");
  if (interaction.response_) {
    out.value(*interaction.response_);
  } else {
    out.null();
  }
  out.key("requested_event_sequence").value(interaction.requested_event_sequence_);
  out.key("terminal_event_sequence");
  if (interaction.terminal_event_sequence_) {
    out.value(*interaction.terminal_event_sequence_);
  } else {
    out.null();
  }
  out.key("requested_at_ms").value(interaction.requested_at_ms_);
  out.key("resolved_at_ms");
  if (interaction.resolved_at_ms_) {
    out.value(*interaction.resolved_at_ms_);
  } else {
    out.null();
  }
  out.key("expires_at_ms");
  if (interaction.expires_at_ms_) {
    out.value(*interaction.expires_at_ms_);
  } else {
    out.null();
  }
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto descriptor_json(const command_descriptor& command) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("key").value(command.key_);
  out.key("path").begin_array();
  for (const auto& p : command.path_)
    out.value(p);
  out.end_array();
  out.key("summary").value(command.summary_);
  out.key("usage").value(command.usage_);
  out.key("mutating").value(command.mutating_);
  out.key("available").value(command.available_);
  out.key("required_capability");
  if (command.required_capability_) {
    out.value(*command.required_capability_);
  } else {
    out.null();
  }
  out.key("arguments").begin_array();
  for (const auto& argument : command.arguments_) {
    out.begin_object();
    out.key("name").value(argument.name_);
    out.key("required").value(argument.required_);
    out.key("repeated").value(argument.repeated_);
    out.key("candidates").begin_array();
    for (const auto& c : argument.candidates_)
      out.value(c);
    out.end_array();
    out.end_object();
  }
  out.end_array();
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto catalog_json(const command_catalog& catalog, const std::optional<std::string_view> selected = std::nullopt) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("version").value(catalog.version_);
  out.key("commands").begin_array();
  for (const auto& command : catalog.commands_) {
    if (selected && command.key_ != *selected)
      continue;
    out.raw_fragment(descriptor_json(command));
  }
  out.end_array();
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto parse_failure(command_parse_error failure) -> console_error {
  const auto code    = failure.code_ == command_parse_error_code::resource_exhausted ? console_error_code::resource_exhausted
                                                                                     : console_error_code::invalid_argument;
  auto       message = std::move(failure.message_);
  if (!failure.candidates_.empty())
    message += std::format("; candidates={}", json_array(failure.candidates_));
  if (failure.help_key_)
    message += std::format("; help={}", *failure.help_key_);
  return {code, std::move(message)};
}

auto entry_value(const store::console_entry& entry) -> console_entry_value {
  console_entry_kind kind{};
  switch (entry.kind_) {
  case store::console_entry_kind::user_input:
    kind = console_entry_kind::user_input;
    break;
  case store::console_entry_kind::command_request:
    kind = console_entry_kind::command_request;
    break;
  case store::console_entry_kind::command_result:
    kind = console_entry_kind::command_result;
    break;
  case store::console_entry_kind::assistant_output:
    kind = console_entry_kind::assistant_output;
    break;
  case store::console_entry_kind::daemon_notice:
    kind = console_entry_kind::daemon_notice;
    break;
  }
  return {.id_                 = entry.id_,
          .console_session_id_ = entry.console_session_id_,
          .sequence_           = entry.sequence_,
          .kind_               = kind,
          .content_json_       = entry.content_json_,
          .created_at_         = entry.created_at_,
          .turn_               = std::nullopt,
          .run_links_          = {}};
}

auto turn_value(const store::console_turn& turn) -> console_turn_value {
  console_turn_status status{};
  switch (turn.status_) {
  case store::console_turn_status::accepted:
    status = console_turn_status::accepted;
    break;
  case store::console_turn_status::running:
    status = console_turn_status::running;
    break;
  case store::console_turn_status::waiting:
    status = console_turn_status::waiting;
    break;
  case store::console_turn_status::completed:
    status = console_turn_status::completed;
    break;
  case store::console_turn_status::failed:
    status = console_turn_status::failed;
    break;
  case store::console_turn_status::cancelled:
    status = console_turn_status::cancelled;
    break;
  }
  return {.id_                       = turn.id_,
          .console_session_id_       = turn.console_session_id_,
          .input_entry_id_           = turn.input_entry_id_,
          .run_id_                   = turn.run_id_,
          .response_entry_id_        = turn.response_entry_id_,
          .terminal_notice_entry_id_ = turn.terminal_notice_entry_id_,
          .status_                   = status,
          .created_at_               = turn.created_at_,
          .updated_at_               = turn.updated_at_,
          .completed_at_             = turn.completed_at_};
}

auto link_value(const store::console_run_link& link) -> console_run_link_value {
  return {.console_session_id_ = link.console_session_id_,
          .run_id_             = link.run_id_,
          .source_entry_id_    = link.source_entry_id_,
          .relationship_       = link.relationship_ == store::console_run_relationship::chat_turn
                                     ? console_run_relationship::chat_turn
                                     : console_run_relationship::workflow_command,
          .created_at_         = link.created_at_};
}

auto hydrated_entry(store::console_repository& repository, const store::console_entry& entry)
    -> std::expected<console_entry_value, console_error> {
  if (entry.content_json_.size() > console_engine::maximum_entry_bytes) {
    return std::unexpected(
        console_error(console_error_code::resource_exhausted, "stored console entry exceeds the response bound"));
  }
  auto result = entry_value(entry);
  auto turn   = repository.turn_for_entry(entry.id_);
  if (!turn)
    return std::unexpected(domain_error(std::move(turn.error())));
  if (*turn)
    result.turn_ = turn_value(**turn);
  auto links = repository.run_links_for_entry(entry.id_);
  if (!links)
    return std::unexpected(domain_error(std::move(links.error())));
  result.run_links_.reserve(links->size());
  for (const auto& link : *links)
    result.run_links_.push_back(link_value(link));
  return result;
}

auto stable_failure_code(console_error_code code) -> std::optional<std::string_view> {
  switch (code) {
  case console_error_code::unauthenticated:
    return std::nullopt;
  case console_error_code::invalid_argument:
    return "invalid_argument";
  case console_error_code::not_found:
    return "not_found";
  case console_error_code::conflict:
    return "conflict";
  case console_error_code::failed_precondition:
    return "failed_precondition";
  case console_error_code::resource_exhausted:
    return "resource_exhausted";
  case console_error_code::unavailable:
  case console_error_code::cancelled:
  case console_error_code::internal:
    return std::nullopt;
  }
  std::unreachable();
}

auto started_payload(const store::workflow_definition& definition, std::string_view input_json) -> std::string {
  std::string_view origin;
  switch (definition.origin_) {
  case store::workflow_origin::builtin:
    origin = "WORKFLOW_ORIGIN_BUILTIN";
    break;
  case store::workflow_origin::file:
    origin = "WORKFLOW_ORIGIN_FILE";
    break;
  case store::workflow_origin::generated:
    origin = "WORKFLOW_ORIGIN_GENERATED";
    break;
  case store::workflow_origin::imported:
    origin = "WORKFLOW_ORIGIN_IMPORTED";
    break;
  }
  etc::json::writer out;
  out.begin_object();
  out.key("workflow").begin_object();
  out.key("id").value(definition.id_);
  out.key("name").value(definition.name_);
  out.key("version").value(definition.version_);
  out.key("source_sha256").value(definition.source_sha256_);
  out.key("origin").value(origin);
  out.key("lua_version").value(definition.lua_version_);
  out.key("engine_version").value(definition.engine_version_);
  out.end_object();
  out.key("input").raw_fragment(input_json);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto validate_principal(const console_principal& principal) -> std::expected<void, console_error> {
  if (principal.id_.empty() || principal.id_.size() > 512U) {
    return std::unexpected(console_error(console_error_code::unauthenticated, "authenticated principal is required"));
  }
  return {};
}

auto validate_id(std::string_view value, std::string_view field) -> std::expected<void, console_error> {
  if (!is_uuid_v7(value)) {
    return std::unexpected(
        console_error(console_error_code::invalid_argument, std::format("{} must be a canonical UUIDv7", field)));
  }
  return {};
}

auto value_from(const store::console_session& session) -> console_session_value {
  return {.id_     = session.id_,
          .title_  = session.title_,
          .status_ = session.status_ == store::console_session_status::open ? console_status::open : console_status::closed,
          .last_entry_sequence_ = session.last_entry_sequence_,
          .created_at_          = session.created_at_,
          .updated_at_          = session.updated_at_,
          .closed_at_           = session.closed_at_};
}

auto parse_page_token(std::string_view token) -> std::expected<std::size_t, console_error> {
  if (token.empty())
    return 0U;
  std::size_t offset{};
  const auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), offset);
  if (ec != std::errc{} || end != token.data() + token.size()) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "page_token is invalid"));
  }
  return offset;
}

auto parse_workflow_page_token(std::string_view token) -> std::expected<std::optional<std::string>, console_error> {
  constexpr std::string_view prefix = "wf1.";
  if (token.empty())
    return std::optional<std::string>{};
  if (!token.starts_with(prefix) || !is_uuid_v7(token.substr(prefix.size()))) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "workflow page token is invalid"));
  }
  return std::optional<std::string>{std::string(token.substr(prefix.size()))};
}

auto workflow_page_token(std::string_view definition_id) -> std::string {
  return std::format("wf1.{}", definition_id);
}

auto parse_run_page_token(std::string_view token) -> std::expected<std::optional<std::string>, console_error> {
  constexpr std::string_view prefix = "run1.";
  if (token.empty())
    return std::optional<std::string>{};
  if (!token.starts_with(prefix) || !is_uuid_v7(token.substr(prefix.size()))) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "run page token is invalid"));
  }
  return std::optional<std::string>{std::string(token.substr(prefix.size()))};
}

auto run_page_token(std::string_view run_id) -> std::string {
  return std::format("run1.{}", run_id);
}

auto parse_run_event_cursor(std::string_view value) -> std::expected<std::uint64_t, console_error> {
  if (value.empty())
    return std::unexpected(console_error(console_error_code::invalid_argument, "run follow requires an explicit event cursor"));
  std::uint64_t cursor{};
  const auto [end, code] = std::from_chars(value.data(), value.data() + value.size(), cursor);
  if (code != std::errc{} || end != value.data() + value.size())
    return std::unexpected(console_error(console_error_code::invalid_argument, "run follow event cursor is invalid"));
  return cursor;
}

auto run_status_name(store::run_status status) -> std::string_view {
  switch (status) {
  case store::run_status::pending:
    return "pending";
  case store::run_status::runnable:
    return "runnable";
  case store::run_status::running:
    return "running";
  case store::run_status::waiting_activity:
    return "waiting_activity";
  case store::run_status::waiting_retry:
    return "waiting_retry";
  case store::run_status::waiting_user:
    return "waiting_user";
  case store::run_status::paused:
    return "paused";
  case store::run_status::suspended:
    return "suspended";
  case store::run_status::completed:
    return "completed";
  case store::run_status::failed:
    return "failed";
  case store::run_status::cancelled:
    return "cancelled";
  case store::run_status::nondeterministic:
    return "nondeterministic";
  }
  std::unreachable();
}

auto timestamp_milliseconds(store::timestamp value) -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(value.time_since_epoch()).count();
}

auto linked_run_json(const store::console_linked_run& run) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("id").value(run.id_);
  out.key("definition_id").value(run.definition_id_);
  out.key("parent_run_id");
  if (run.parent_run_id_) {
    out.value(*run.parent_run_id_);
  } else {
    out.null();
  }
  out.key("root_run_id").value(run.root_run_id_);
  out.key("run_status").value(run_status_name(run.status_));
  out.key("auto_resume").value(run.auto_resume_);
  out.key("last_event_sequence").value(run.last_event_sequence_);
  out.key("started_at_ms");
  if (run.started_at_) {
    out.value(timestamp_milliseconds(*run.started_at_));
  } else {
    out.null();
  }
  out.key("completed_at_ms");
  if (run.completed_at_) {
    out.value(timestamp_milliseconds(*run.completed_at_));
  } else {
    out.null();
  }
  out.key("created_at_ms").value(timestamp_milliseconds(run.created_at_));
  out.key("updated_at_ms").value(timestamp_milliseconds(run.updated_at_));
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto workflow_origin_name(store::workflow_origin origin) -> std::string_view {
  switch (origin) {
  case store::workflow_origin::builtin:
    return "WORKFLOW_ORIGIN_BUILTIN";
  case store::workflow_origin::file:
    return "WORKFLOW_ORIGIN_FILE";
  case store::workflow_origin::generated:
    return "WORKFLOW_ORIGIN_GENERATED";
  case store::workflow_origin::imported:
    return "WORKFLOW_ORIGIN_IMPORTED";
  }
  std::unreachable();
}

auto workflow_summary_json(const store::workflow_definition_summary& definition) -> std::string {
  etc::json::writer out;
  out.begin_object();
  out.key("id").value(definition.id_);
  out.key("name").value(definition.name_);
  out.key("version").value(definition.version_);
  out.key("source_sha256").value(definition.source_sha256_);
  out.key("origin").value(workflow_origin_name(definition.origin_));
  out.key("lua_version").value(definition.lua_version_);
  out.key("engine_version").value(definition.engine_version_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

auto console_notification_key(std::string_view session_id) -> std::string {
  return std::format("console:{}", session_id);
}

/**
 * @brief Bounded interval on which the follower re-reads the durable sequence.
 *
 * Every committed console entry publishes an in-process hint, so live delivery
 * is hint-driven and immediate. A commit made without that hint -- for example
 * one appended on another connection -- still advances the durable sequence, so
 * the follower additionally polls the high-water mark on this interval and never
 * strands such a commit until the connection closes.
 */
constexpr auto console_watch_recheck_interval = std::chrono::milliseconds{250};

/**
 * @brief Effectively unbounded horizon for a console follow stream.
 *
 * A per-session console stream has no server-imposed deadline: it follows until
 * the caller cancels or the transcript is refused by a saturated consumer. The
 * bounded adapter requires an absolute deadline, so this horizon stands in for
 * "no deadline" without risking the arithmetic edges of `time_point::max()`.
 */
constexpr auto console_watch_horizon = std::chrono::hours{24} * 365 * 10;

/**
 * @brief Translate an adapter stream failure into the console error contract.
 *
 * The substitution of the streaming mechanism must not change what a client
 * observes, so each typed adapter failure is mapped back onto the exact console
 * classification the hand-rolled follow loop produced:
 *   - a domain read failure surfaces the classification captured at the failing
 *     read rather than a generic stream error;
 *   - a resume cursor ahead of the durable sequence is an invalid argument;
 *   - a saturated consumer -- whether the queue ceiling was reached or the sink
 *     refused a delivery -- is `resource_exhausted` carrying the last durably
 *     accepted cursor, so the client resumes without a gap;
 *   - an item that cannot be serialized within the byte ceiling is `internal`,
 *     matching the non-resumable oversized-item mapping the listener already
 *     applies (ADR-0034);
 *   - caller cancellation is `cancelled`.
 *
 * A saturated consumer is handled by the caller before this is reached, so a
 * `cancelled` failure here is always caller cancellation.
 *
 * @param error Typed adapter failure.
 * @param captured Domain classification recorded at a failing durable read.
 * @return The equivalent console error.
 */
auto watch_stream_error(daemon::stream_error error, std::optional<console_error> captured) -> console_error {
  switch (error.code()) {
  case daemon::stream_error_code::source_failure:
  case daemon::stream_error_code::internal:
    if (captured) {
      return std::move(*captured);
    }
    return console_error(console_error_code::internal, "console watch stream failed");
  case daemon::stream_error_code::invalid_argument:
  case daemon::stream_error_code::invalid_cursor:
    return console_error(console_error_code::invalid_argument, "console cursor exceeds the committed session sequence");
  case daemon::stream_error_code::resource_exhausted:
    return console_error(
        console_error_code::resource_exhausted,
        std::format("console consumer buffer is exhausted; resume after_sequence={}", error.last_committed_cursor_));
  case daemon::stream_error_code::item_too_large:
    return console_error(console_error_code::internal, "console entry exceeds the stream serialized-byte ceiling");
  case daemon::stream_error_code::deadline_exceeded:
    return console_error(console_error_code::internal, "console watch stream exceeded its lifetime horizon");
  case daemon::stream_error_code::cancelled:
    return console_error(console_error_code::cancelled, "console watch was cancelled");
  }
  std::unreachable();
}

/**
 * @brief Process-wide notify key for the global model-catalog revision sequence.
 *
 * The model catalog has one durable revision sequence shared by every provider
 * and every follower, so -- unlike the per-session console key -- there is a
 * single fixed key. The hint space (this key) and the replay filter
 * (`catalog_revisions_after`) are congruent: both range over that one global
 * sequence, so a hint fires only when a revision the follower will replay has
 * committed and empty replay pages are structurally impossible (ADR-0032's
 * congruent-caller contract).
 */
auto catalog_notification_key() -> std::string {
  return "model-catalog:revisions";
}

/**
 * @brief Effectively unbounded horizon for a model-catalog follow stream.
 *
 * A live catalog follow has no server-imposed deadline: the catalog can always
 * be refreshed again, so the stream follows until the caller cancels or a
 * saturated consumer refuses a revision. The bounded adapter requires an
 * absolute deadline, so this horizon stands in for "no deadline" without
 * risking the arithmetic edges of `time_point::max()`.
 */
constexpr auto model_watch_horizon = std::chrono::hours{24} * 365 * 10;

/**
 * @brief Notional per-revision serialized-byte bound for the queue accounting.
 *
 * Catalog revisions are schema-bounded (short identities, a redacted state, and
 * a redacted reason), so no single revision approaches this bound. It exists
 * only to size the subscriber's serialized-byte ceiling generously enough that a
 * single revision can never trip the non-resumable `item_too_large` gate.
 */
constexpr std::size_t maximum_catalog_revision_bytes = 16U * 1024U;

/** @brief Project a durable catalog revision into its domain follow value. */
auto revision_value_from(const store::model_catalog_revision& revision) -> model_catalog_revision_value {
  return {.sequence_              = revision.sequence_,
          .source_                = catalog_source_name(revision.source_),
          .registry_generation_   = revision.registry_generation_,
          .discovery_snapshot_id_ = revision.discovery_snapshot_id_,
          .route_generation_id_   = revision.route_generation_id_,
          .readiness_state_       = revision.readiness_state_,
          .reason_                = revision.reason_,
          .created_at_            = revision.created_at_,
          .availability_stale_    = revision.source_ == store::model_catalog_revision_source::refresh_failed};
}

/**
 * @brief Exact, stable serialized-byte measure of one catalog revision value.
 *
 * The adapter measures an item once on admission and subtracts the same figure
 * on drain, so this must be deterministic for a given value. It sums the
 * variable-length text the revision carries onto the wire; the fixed scalar
 * fields contribute a constant that does not affect the ceiling comparison.
 */
auto catalog_revision_serialized_size(const model_catalog_revision_value& value) -> std::size_t {
  return value.source_.size() + value.registry_generation_.size() + value.discovery_snapshot_id_.value_or("").size() +
         value.route_generation_id_.value_or("").size() + value.readiness_state_.size() + value.reason_.size();
}

/**
 * @brief Translate an adapter stream failure into the model-catalog error contract.
 *
 * Substituting the streaming mechanism must not change what a client observes,
 * so each typed adapter failure is mapped back onto the classification the
 * hand-rolled poll loop produced: a domain read failure surfaces the
 * classification captured at the failing read; a saturated consumer is
 * `resource_exhausted` carrying the last durably accepted cursor so the client
 * resumes without a gap; an oversized item is `internal` (ADR-0034), though it
 * is unreachable for schema-bounded revisions; caller cancellation is
 * `cancelled`. A saturated consumer is handled by the caller before this is
 * reached, so a `resource_exhausted` here is a queue-ceiling overflow and a
 * `cancelled` here is always caller cancellation.
 *
 * A resume cursor ahead of the durable high-water becomes `invalid_argument`.
 * The pre-migration poll loop read forward from any cursor and silently
 * returned an empty replay for an out-of-range cursor; adopting the shared
 * adapter validates the resume cursor against the durable high-water like the
 * other two migrated watches (see ADR-0037's client-contract consequence).
 *
 * @param error Typed adapter failure.
 * @param captured Domain classification recorded at a failing durable read.
 * @return The equivalent console error.
 */
auto watch_models_stream_error(daemon::stream_error error, std::optional<console_error> captured) -> console_error {
  switch (error.code()) {
  case daemon::stream_error_code::source_failure:
  case daemon::stream_error_code::internal:
    if (captured) {
      return std::move(*captured);
    }
    return console_error(console_error_code::internal, "model catalog watch stream failed");
  case daemon::stream_error_code::invalid_argument:
  case daemon::stream_error_code::invalid_cursor:
    return console_error(console_error_code::invalid_argument, "model catalog cursor exceeds the committed revision sequence");
  case daemon::stream_error_code::resource_exhausted:
    return console_error(
        console_error_code::resource_exhausted,
        std::format("model catalog consumer buffer is exhausted; resume after_revision={}", error.last_committed_cursor_));
  case daemon::stream_error_code::item_too_large:
    return console_error(console_error_code::internal, "model catalog revision exceeds the stream serialized-byte ceiling");
  case daemon::stream_error_code::deadline_exceeded:
    return console_error(console_error_code::internal, "model catalog watch stream exceeded its lifetime horizon");
  case daemon::stream_error_code::cancelled:
    return console_error(console_error_code::cancelled, "model catalog watch was cancelled");
  }
  std::unreachable();
}

} // namespace

console_error::console_error(console_error_code code, std::string message) : _code(code), _message(std::move(message)) {
}
auto console_error::code() const noexcept -> console_error_code {
  return _code;
}
auto console_error::message() const noexcept -> std::string_view {
  return _message;
}

console_engine::console_engine(std::filesystem::path database_path, clock_source clock)
    : console_engine(std::move(database_path), std::make_shared<chat_prerequisite_gate>(), std::move(clock)) {
}

console_engine::console_engine(std::filesystem::path database_path, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                               clock_source clock)
    : console_engine(std::move(database_path), std::move(chat_gate), {}, {}, std::move(clock)) {
}

console_engine::console_engine(std::filesystem::path database_path, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                               model_refresh_operation refresh_models, model_refresh_authorizer authorize_model_admin,
                               clock_source clock, console_run_control_operation control_run,
                               console_interaction_list_operation   list_interactions,
                               console_interaction_answer_operation answer_interaction)
    : console_engine(path_database_factory(std::move(database_path)), std::move(chat_gate), std::move(refresh_models),
                     std::move(authorize_model_admin), std::move(clock), std::move(control_run), std::move(list_interactions),
                     std::move(answer_interaction)) {
}

console_engine::console_engine(database_factory_handle database_factory, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                               model_refresh_operation refresh_models, model_refresh_authorizer authorize_model_admin,
                               clock_source clock, console_run_control_operation control_run,
                               console_interaction_list_operation   list_interactions,
                               console_interaction_answer_operation answer_interaction, std::string policy_snapshot,
                               std::string budget_snapshot)
    : _database_factory(std::move(database_factory)), _policy_snapshot(std::move(policy_snapshot)),
      _budget_snapshot(std::move(budget_snapshot)), _clock(std::move(clock)), _chat_gate(std::move(chat_gate)),
      _refresh_models(std::move(refresh_models)), _authorize_model_admin(std::move(authorize_model_admin)),
      _control_run(std::move(control_run)), _list_interactions(std::move(list_interactions)),
      _answer_interaction(std::move(answer_interaction)), _notifications(std::make_unique<notification_state>()) {
  if (!_chat_gate)
    _chat_gate = std::make_shared<chat_prerequisite_gate>();
  if (!_clock)
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
}

console_engine::~console_engine() = default;

auto console_engine::effective_command_catalog() const -> command_catalog {
  auto       result        = daemon_command_catalog();
  const auto catalog_probe = list_models({.id_ = "capability-probe"}, {});
  if (catalog_probe) {
    for (const auto key : {"models.list", "models.explain", "models.select"}) {
      auto command = std::ranges::find(result.commands_, std::string{key}, &command_descriptor::key_);
      if (command != result.commands_.end()) {
        command->available_ = true;
        command->required_capability_.reset();
      }
    }
  }
  auto refresh = std::ranges::find(result.commands_, std::string{"models.refresh"}, &command_descriptor::key_);
  if (refresh != result.commands_.end() && _refresh_models) {
    refresh->available_ = true;
    refresh->required_capability_.reset();
  }
  auto workflow_list = std::ranges::find(result.commands_, std::string{"workflow.list"}, &command_descriptor::key_);
  if (workflow_list != result.commands_.end()) {
    auto database = open_database(_database_factory);
    if (database) {
      store::workflow_repository workflows(*database);
      auto                       probe = workflows.definitions_page(std::nullopt, 1U);
      if (probe) {
        workflow_list->available_ = true;
        workflow_list->required_capability_.reset();
      }
    }
  }
  auto run_list   = std::ranges::find(result.commands_, std::string{"run.list"}, &command_descriptor::key_);
  auto run_show   = std::ranges::find(result.commands_, std::string{"run.show"}, &command_descriptor::key_);
  auto run_follow = std::ranges::find(result.commands_, std::string{"run.follow"}, &command_descriptor::key_);
  if (run_list != result.commands_.end() && run_show != result.commands_.end() && run_follow != result.commands_.end()) {
    auto database = open_database(_database_factory);
    if (database) {
      store::console_repository consoles(*database);
      constexpr auto            probe_console = "00000000-0000-7000-8000-000000000000";
      auto                      list_probe    = consoles.linked_runs_page("capability-probe", probe_console, std::nullopt, 1U);
      auto                      show_probe    = consoles.linked_run("capability-probe", probe_console, probe_console);
      if (list_probe && show_probe) {
        run_list->available_ = true;
        run_list->required_capability_.reset();
        run_show->available_ = true;
        run_show->required_capability_.reset();
        run_follow->available_ = true;
        run_follow->required_capability_.reset();
      }
    }
  }
  auto run_pause  = std::ranges::find(result.commands_, std::string{"run.pause"}, &command_descriptor::key_);
  auto run_resume = std::ranges::find(result.commands_, std::string{"run.resume"}, &command_descriptor::key_);
  auto run_cancel = std::ranges::find(result.commands_, std::string{"run.cancel"}, &command_descriptor::key_);
  if (_control_run && run_pause != result.commands_.end() && run_resume != result.commands_.end() &&
      run_cancel != result.commands_.end()) {
    auto database = open_database(_database_factory);
    if (database) {
      store::run_control_repository controls(*database);
      if (auto probe = controls.probe(); probe) {
        for (auto* command : {std::addressof(*run_pause), std::addressof(*run_resume), std::addressof(*run_cancel)}) {
          command->available_ = true;
          command->required_capability_.reset();
        }
      }
    }
  }
  auto interaction_list   = std::ranges::find(result.commands_, std::string{"interaction.list"}, &command_descriptor::key_);
  auto interaction_answer = std::ranges::find(result.commands_, std::string{"interaction.answer"}, &command_descriptor::key_);
  if (_list_interactions && _answer_interaction && interaction_list != result.commands_.end() &&
      interaction_answer != result.commands_.end()) {
    interaction_list->available_ = true;
    interaction_list->required_capability_.reset();
    interaction_answer->available_ = true;
    interaction_answer->required_capability_.reset();
  }
  return result;
}

auto console_engine::advertised_capability_readiness() const -> std::shared_ptr<const capability_readiness> {
  std::lock_guard guard(_capability_cache_mutex);
  if (_capability_cache && std::chrono::steady_clock::now() < _capability_cache_expiry)
    return _capability_cache;
  // Compute the projection under the lock: the three probes each open a fresh
  // SQLite connection, so serializing a concurrent cold miss trades one blocked
  // probe for avoiding a redundant fan-out of connections. The result is cached
  // for a bounded TTL, after which the next call re-derives the current facts —
  // so a since-revoked capability is never advertised beyond one TTL window.
  auto projection                   = std::make_shared<capability_readiness>();
  projection->models_catalog_ready_ = list_models({.id_ = "capability-probe"}, {}).has_value();
  projection->chat_ready_           = chat_readiness().ready();
  projection->command_catalog_      = effective_command_catalog();
  _capability_cache                 = projection;
  // The freshness window starts when the projection is produced, not when the
  // call began: the probes can outrun the TTL (notably under sanitizers), and an
  // expiry measured from before the compute would make the entry born expired and
  // defeat the memoization.
  _capability_cache_expiry = std::chrono::steady_clock::now() + capability_readiness_ttl;
  return _capability_cache;
}

auto console_engine::refresh_models(const console_principal& principal, std::string_view request_id,
                                    std::string_view semantic_sha256) -> std::expected<model_refresh_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request_id, "request_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (semantic_sha256.size() != 64U || !std::ranges::all_of(semantic_sha256, [](char value) {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
      }))
    return std::unexpected(console_error(console_error_code::invalid_argument, "semantic request hash is invalid"));
  if (!_refresh_models)
    return std::unexpected(console_error(console_error_code::unavailable, "model refresh capability is unavailable"));
  if (!_authorize_model_admin || !_authorize_model_admin(principal.id_))
    return std::unexpected(console_error(console_error_code::not_found, "model refresh capability is unavailable"));
  return _refresh_models(
      {.principal_ = principal.id_, .request_id_ = std::string(request_id), .semantic_sha256_ = std::string(semantic_sha256)});
}

auto console_engine::list_models(const console_principal& principal, const list_models_request& request) const
    -> std::expected<model_catalog_page_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  const auto page_size = request.page_size_ == 0U ? default_page_size : request.page_size_;
  if (page_size > maximum_page_size)
    return std::unexpected(console_error(console_error_code::resource_exhausted, "page_size exceeds the maximum"));
  if ((request.provider_ &&
       (request.provider_->empty() || request.provider_->size() > 256U || !is_valid_utf8(*request.provider_))) ||
      (request.state_ && (request.state_->empty() || request.state_->size() > 64U)))
    return std::unexpected(console_error(console_error_code::invalid_argument, "model catalog filter is invalid"));
  std::optional<store::model_catalog_state> state;
  if (request.state_) {
    if (*request.state_ == "qualified")
      state = store::model_catalog_state::qualified;
    else if (*request.state_ == "unavailable")
      state = store::model_catalog_state::unavailable;
    else if (*request.state_ == "inventory_only")
      state = store::model_catalog_state::inventory_only;
    else if (*request.state_ == "unsupported")
      state = store::model_catalog_state::unsupported;
    else if (*request.state_ == "retired")
      state = store::model_catalog_state::retired;
    else
      return std::unexpected(console_error(console_error_code::invalid_argument, "model catalog state is invalid"));
  }
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::model_registry_repository repository(*database);
  auto                             page = repository.catalog(
      page_size, request.page_token_.empty() ? std::nullopt : std::optional<std::string_view>(request.page_token_),
      request.provider_ ? std::optional<std::string_view>(*request.provider_) : std::nullopt, state);
  if (!page)
    return std::unexpected(domain_error(std::move(page.error())));
  model_catalog_page_value result{
      .entries_ = {}, .next_page_token_ = page->next_page_token_, .snapshot_ = catalog_snapshot_value_from(page->snapshot_)};
  result.entries_.reserve(page->entries_.size());
  for (const auto& entry : page->entries_)
    result.entries_.push_back(catalog_value_from(entry));
  return result;
}

auto console_engine::explain_model(const console_principal& principal, const explain_model_request& request) const
    -> std::expected<model_catalog_explanation_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  const auto valid_identity = [](std::string_view value) {
    return !value.empty() && value.size() <= 256U && is_valid_utf8(value);
  };
  if (!valid_identity(request.provider_) || !valid_identity(request.model_))
    return std::unexpected(console_error(console_error_code::invalid_argument, "model identity is invalid"));
  if (request.historical_frozen_use_limit_ > 128U)
    return std::unexpected(
        console_error(console_error_code::resource_exhausted, "historical frozen-use limit exceeds the maximum"));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::model_registry_repository                                             repository(*database);
  std::expected<std::optional<store::model_catalog_explanation>, store::error> explained;
  if (request.console_session_id_) {
    if (auto valid = validate_id(*request.console_session_id_, "console_session_id"); !valid)
      return std::unexpected(std::move(valid.error()));
    explained = repository.explain_model(
        request.provider_, request.model_,
        {.console_session_id_     = *request.console_session_id_,
         .principal_              = principal.id_,
         .include_historical_use_ = request.include_historical_frozen_uses_,
         .historical_use_limit_   = request.historical_frozen_use_limit_ == 0U ? 32U : request.historical_frozen_use_limit_});
  } else {
    explained = repository.explain_model(request.provider_, request.model_);
  }
  if (!explained)
    return std::unexpected(domain_error(std::move(explained.error())));
  if (!*explained)
    return std::unexpected(console_error(console_error_code::not_found, "model does not exist"));
  model_catalog_explanation_value result{.entry_                  = catalog_value_from((*explained)->entry_),
                                         .snapshot_               = catalog_snapshot_value_from((*explained)->snapshot_),
                                         .historical_frozen_uses_ = {}};
  result.historical_frozen_uses_.reserve((*explained)->entry_.historical_frozen_uses_.size());
  for (const auto& use : (*explained)->entry_.historical_frozen_uses_) {
    result.historical_frozen_uses_.push_back({.turn_id_                = use.turn_id_,
                                              .selection_revision_     = use.selection_revision_,
                                              .selection_mode_         = selection_mode_name(use.selection_mode_),
                                              .route_generation_id_    = use.route_generation_id_,
                                              .registry_entry_id_      = use.registry_entry_id_,
                                              .registry_entry_version_ = use.registry_entry_version_,
                                              .registry_generation_    = use.registry_generation_,
                                              .discovery_snapshot_id_  = use.discovery_snapshot_id_,
                                              .qualification_hash_     = use.qualification_hash_});
  }
  return result;
}

auto console_engine::current_model_selection(const console_principal& principal, std::string_view console_session_id) const
    -> std::expected<console_model_selection_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(console_session_id, "console_session_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::model_registry_repository repository(*database);
  auto                             selection = repository.current_console_selection(principal.id_, console_session_id);
  if (!selection)
    return std::unexpected(domain_error(std::move(selection.error())));
  return selection_value_from(*selection);
}

auto console_engine::select_model(const console_principal& principal, const select_console_model_call& request)
    -> std::expected<console_model_selection_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.request_id_, "request_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.console_session_id_, "console_session_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  const auto pinned = request.mode_ == "pinned";
  if ((request.mode_ != "auto" && !pinned) || request.expected_revision_ == 0U ||
      pinned != (request.provider_.has_value() && request.model_.has_value()))
    return std::unexpected(console_error(console_error_code::invalid_argument, "model selection request is invalid"));
  if (pinned && (request.provider_->empty() || request.model_->empty() || request.provider_->size() > 256U ||
                 request.model_->size() > 256U || !is_valid_utf8(*request.provider_) || !is_valid_utf8(*request.model_)))
    return std::unexpected(console_error(console_error_code::invalid_argument, "model identity is invalid"));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  static crypto::uuid_v7_source identifiers;
  const auto canonical = canonical_component(request.console_session_id_) + canonical_component(request.mode_) +
                         std::to_string(request.expected_revision_) + canonical_component(request.provider_.value_or("")) +
                         canonical_component(request.model_.value_or(""));
  store::model_registry_repository repository(*database);
  auto                             selection = repository.select_console_model(
      {.selection_id_       = identifiers(),
       .console_session_id_ = request.console_session_id_,
       .expected_revision_  = request.expected_revision_,
       .mode_       = pinned ? store::console_model_selection_mode::pinned : store::console_model_selection_mode::automatic,
       .provider_   = request.provider_,
       .model_      = request.model_,
       .created_at_ = _clock()},
      {.principal_      = principal.id_,
       .request_id_     = request.request_id_,
       .api_version_    = "centurion.v1",
       .service_        = "centurion.v1.ConsoleService",
       .method_         = "SelectConsoleModel",
       .request_sha256_ = crypto::sha256_hex(canonical)});
  if (!selection)
    return std::unexpected(domain_error(std::move(selection.error())));
  return selection_value_from(*selection);
}

auto console_engine::publish_catalog_revision(std::uint64_t sequence) -> void {
  _notifications->notifier_.publish_key(catalog_notification_key(), sequence);
}

auto console_engine::watch_models(const console_principal& principal, const watch_models_request& request,
                                  const model_catalog_revision_sink& sink, std::stop_token stop,
                                  const stream_keepalive_sink& keepalive) const -> std::expected<void, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (!sink)
    return std::unexpected(console_error(console_error_code::invalid_argument, "model watch sink is required"));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::model_registry_repository repository(*database);

  const auto key = catalog_notification_key();

  // Bridges the domain classification of a failing durable read out of the
  // adapter's typed-failure boundary; written on the read that fails and read
  // only after the producer has joined, so no lock is required.
  std::optional<console_error> captured_domain_error;
  // A refused delivery is authoritative and resumable. It is tracked out of band
  // rather than inferred from the adapter's terminal status: a replay-only stream
  // can mark itself complete in the same window the sink refuses an item, which
  // makes the adapter swallow the refusal and report success. The last cursor the
  // sink accepted is the gap-free resume point reported to the caller.
  bool          consumer_rejected = false;
  std::uint64_t accepted_cursor   = request.after_revision_;

  using stream = daemon::bounded_replay_stream<model_catalog_revision_value>;

  const daemon::bounded_stream_limits limits{
      .maximum_queued_items_ = 256U,
      .maximum_queued_bytes_ = 4U * maximum_catalog_revision_bytes, // A schema-bounded revision never trips item_too_large.
      .replay_batch_items_   = watch_page_size,
      .keepalive_interval_   = std::chrono::milliseconds{15'000},
  };

  const bool replay_only = request.replay_only_;

  stream watcher_stream(
      limits,
      // Subscribe to the global catalog key before the first durable read so a
      // revision committing in the handoff window is observed, then follow purely
      // on in-process hints -- there is no durable poller, and delivery needs
      // none. The model catalog has a single writer, the refresh worker's
      // model_registry_repository, whose post-commit hook (ADR-0037) publishes a
      // hint on every commit once _consoles exists. The only commits that publish
      // no hint are the init-time seed reconciliation, which runs before _consoles
      // and before any follower can connect; a follower attaching later observes
      // those revisions through the subscribe-time high-water read and replay,
      // never a hint. No live commit advances the durable sequence without a hint,
      // so the poller's former no-hint window is empty. The capture gap is closed
      // by ordering: bounded_replay_stream::run registers this subscription before
      // it captures the high-water, and the store commits durably before it
      // notifies, so a revision landing between the high-water read and the first
      // hint raises hinted_high_water_ through the already-live subscription rather
      // than being stranded. (WatchConsole keeps a poller because console entries
      // have append paths that commit without publishing a hint; the catalog has
      // exactly one hinted writer, so WatchModels does not need one.) The
      // subscription's destructor fences in-flight hint callbacks.
      [this, key](stream::hint_callback hint) -> std::expected<stream::subscription, daemon::stream_error> {
        auto registration = std::make_shared<notify::registration>(
            _notifications->notifier_.subscribe_key(key, [hint](std::string_view, std::uint64_t sequence) { hint(sequence); }));
        return std::static_pointer_cast<void>(std::move(registration));
      },
      // High-water read after subscription over the one global catalog sequence.
      [&]() -> std::expected<daemon::stream_cursor, daemon::stream_error> {
        auto high_water = repository.latest_catalog_revision_sequence();
        if (!high_water) {
          captured_domain_error = domain_error(std::move(high_water.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "catalog high-water read failed"));
        }
        return *high_water;
      },
      // Replay a bounded page of revisions in (after, through]. Reads run here, on
      // the producer's connection, so the consumer never touches the store and
      // cannot race the producer's reads.
      [&](daemon::stream_cursor after, daemon::stream_cursor through,
          std::size_t maximum) -> std::expected<std::vector<model_catalog_revision_value>, daemon::stream_error> {
        auto revisions = repository.catalog_revisions_after(after, maximum);
        if (!revisions) {
          captured_domain_error = domain_error(std::move(revisions.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "catalog replay read failed"));
        }
        std::vector<model_catalog_revision_value> items;
        items.reserve(revisions->size());
        for (const auto& revision : *revisions) {
          if (revision.sequence_ > through) {
            break; // Revisions are ascending; the remainder is beyond the requested high-water.
          }
          items.push_back(revision_value_from(revision));
        }
        return items;
      },
      [](const model_catalog_revision_value& value) -> daemon::stream_cursor { return value.sequence_; },
      [](const model_catalog_revision_value& value) -> std::size_t { return catalog_revision_serialized_size(value); },
      [](const model_catalog_revision_value&) -> bool { return false; }, // The catalog stream has no terminal revision.
      [replay_only](daemon::stream_cursor) -> bool {
        // The global model-catalog stream never reaches a terminal revision: the
        // catalog can always be refreshed again, so a live follower can never
        // complete and this returns false -- the deliberate open-ended case the
        // adapter supports (it idles on hints, never to the deadline). A
        // replay-only caller wants exactly the durable tail and no live follow, so
        // once the adapter has drained through the captured high-water it
        // completes rather than idling to the horizon. The query reads no durable
        // state; it reports only the caller's follow intent.
        return replay_only;
      });

  const auto watched = watcher_stream.run(
      request.after_revision_,
      [&](const daemon::stream_record<model_catalog_revision_value>& record) -> bool {
        if (record.kind_ == daemon::stream_record_kind::keepalive) {
          if (keepalive && !keepalive(record.cursor_)) {
            consumer_rejected = true;
            return false;
          }
          return true;
        }
        if (!sink(*record.item_)) {
          consumer_rejected = true;
          return false;
        }
        accepted_cursor = record.cursor_;
        return true;
      },
      stop, std::chrono::steady_clock::now() + model_watch_horizon);

  if (consumer_rejected) {
    return std::unexpected(
        console_error(console_error_code::resource_exhausted,
                      std::format("model catalog consumer buffer is exhausted; resume after_revision={}", accepted_cursor)));
  }
  if (!watched) {
    return std::unexpected(watch_models_stream_error(std::move(watched.error()), std::move(captured_domain_error)));
  }
  return {};
}

auto console_engine::create(const console_principal& principal, const create_console_request& request)
    -> std::expected<console_session_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.request_id_, "request_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  static crypto::uuid_v7_source identifiers;
  const auto                    now = _clock();
  const auto canonical              = std::string(request.title_ ? "1" : "0") + canonical_component(request.title_.value_or(""));
  store::console_repository repository(*database);
  const auto                ledger        = store::rpc_request_identity{.principal_      = principal.id_,
                                                                        .request_id_     = request.request_id_,
                                                                        .api_version_    = "centurion.v1",
                                                                        .service_        = "centurion.v1.ConsoleService",
                                                                        .method_         = "CreateConsoleSession",
                                                                        .request_sha256_ = crypto::sha256_hex(canonical)};
  const auto                durable_error = [&](console_error failure) -> std::expected<console_session_value, console_error> {
    const auto stable_code = stable_failure_code(failure.code());
    if (!stable_code)
      return std::unexpected(std::move(failure));
    auto recorded = repository.fail_request(
        ledger, {.error_code_ = std::string(*stable_code), .error_message_ = std::string(failure.message())}, now);
    if (!recorded)
      return std::unexpected(domain_error(std::move(recorded.error())));
    std::unreachable();
  };
  if (request.title_ && (request.title_->size() > maximum_title_bytes || !is_valid_utf8(*request.title_))) {
    return durable_error(console_error(request.title_->size() > maximum_title_bytes ? console_error_code::resource_exhausted
                                                                                    : console_error_code::invalid_argument,
                                       request.title_->size() > maximum_title_bytes ? "title exceeds the maximum size"
                                                                                    : "title must be valid UTF-8"));
  }
  auto created = repository.create_session(
      {.id_ = identifiers(), .owner_principal_ = principal.id_, .title_ = request.title_, .created_at_ = now}, ledger);
  if (!created)
    return durable_error(domain_error(std::move(created.error())));
  return value_from(*created);
}

auto console_engine::get(const console_principal& principal, const get_console_request& request) const
    -> std::expected<console_session_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.console_session_id_, "console_session_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::console_repository repository(*database);
  auto                      found = repository.session(principal.id_, request.console_session_id_);
  if (!found)
    return std::unexpected(domain_error(std::move(found.error())));
  if (!*found)
    return std::unexpected(console_error(console_error_code::not_found, "console session does not exist"));
  return value_from(**found);
}

auto console_engine::list(const console_principal& principal, const list_consoles_request& request) const
    -> std::expected<console_session_page, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  const auto page_size = request.page_size_ == 0U ? default_page_size : request.page_size_;
  if (page_size > maximum_page_size) {
    return std::unexpected(console_error(console_error_code::resource_exhausted, "page_size exceeds the maximum"));
  }
  const auto has_open   = request.statuses_.empty() || std::ranges::contains(request.statuses_, console_status::open);
  const auto has_closed = request.statuses_.empty() || std::ranges::contains(request.statuses_, console_status::closed);
  if (!has_open && !has_closed) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "at least one known status is required"));
  }
  auto offset = parse_page_token(request.page_token_);
  if (!offset)
    return std::unexpected(std::move(offset.error()));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  store::console_repository repository(*database);
  auto stored = repository.sessions_page(principal.id_, has_open, has_closed, *offset, static_cast<std::size_t>(page_size) + 1U);
  if (!stored)
    return std::unexpected(domain_error(std::move(stored.error())));
  if (*offset != 0U && stored->empty()) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "page_token is beyond the visible result set"));
  }
  const auto has_more = stored->size() > page_size;
  if (has_more)
    stored->pop_back();
  console_session_page result;
  result.sessions_.reserve(stored->size());
  for (const auto& session : *stored)
    result.sessions_.push_back(value_from(session));
  if (has_more)
    result.next_page_token_ = std::to_string(*offset + stored->size());
  return result;
}

auto console_engine::close(const console_principal& principal, const close_console_request& request)
    -> std::expected<console_session_value, console_error> {
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.request_id_, "request_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  const auto                now = _clock();
  store::console_repository repository(*database);
  const auto                ledger =
      store::rpc_request_identity{.principal_      = principal.id_,
                                  .request_id_     = request.request_id_,
                                  .api_version_    = "centurion.v1",
                                  .service_        = "centurion.v1.ConsoleService",
                                  .method_         = "CloseConsoleSession",
                                  .request_sha256_ = crypto::sha256_hex(canonical_component(request.console_session_id_))};
  const auto durable_error = [&](console_error failure) -> std::expected<console_session_value, console_error> {
    const auto stable_code = stable_failure_code(failure.code());
    if (!stable_code)
      return std::unexpected(std::move(failure));
    auto recorded = repository.fail_request(
        ledger, {.error_code_ = std::string(*stable_code), .error_message_ = std::string(failure.message())}, now);
    if (!recorded)
      return std::unexpected(domain_error(std::move(recorded.error())));
    std::unreachable();
  };
  if (auto valid = validate_id(request.console_session_id_, "console_session_id"); !valid)
    return durable_error(std::move(valid.error()));
  auto authorized = repository.session(principal.id_, request.console_session_id_);
  if (!authorized)
    return std::unexpected(domain_error(std::move(authorized.error())));
  if (!*authorized)
    return durable_error(console_error(console_error_code::not_found, "console session does not exist"));
  auto closed = repository.close_session(principal.id_, request.console_session_id_, now, ledger);
  if (!closed)
    return durable_error(domain_error(std::move(closed.error())));
  if (!*closed)
    return std::unexpected(console_error(console_error_code::not_found, "console session does not exist"));
  return value_from(**closed);
}

auto console_engine::submit(const console_principal& principal, const submit_console_request& request)
    -> std::expected<submit_console_result, console_error> {
  if (_policy_snapshot.empty() != _budget_snapshot.empty())
    return std::unexpected(console_error(console_error_code::invalid_argument, "run admission configuration is incomplete"));
  std::string policy_snapshot = _policy_snapshot;
  std::string budget_snapshot = _budget_snapshot;
  if (policy_snapshot.empty()) {
    const auto configuration = runtime_policy::resolve_configuration({}, {});
    if (!configuration)
      return std::unexpected(console_error(console_error_code::invalid_argument, configuration.error()));
    policy_snapshot = runtime_policy::policy_snapshot_json(*configuration);
    budget_snapshot = runtime_policy::budget_snapshot_json(*configuration);
  }
  if (auto valid = validate_principal(principal); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.request_id_, "request_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_id(request.console_session_id_, "console_session_id"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (request.input_.size() > maximum_input_bytes) {
    return std::unexpected(console_error(console_error_code::resource_exhausted, "input exceeds the maximum size"));
  }
  if (!is_valid_utf8(request.input_)) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "input must be valid UTF-8"));
  }
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  const auto                now       = _clock();
  const auto                canonical = canonical_component(request.console_session_id_) + canonical_component(request.input_);
  const auto                ledger    = store::rpc_request_identity{.principal_      = principal.id_,
                                                                    .request_id_     = request.request_id_,
                                                                    .api_version_    = "centurion.v1",
                                                                    .service_        = "centurion.v1.ConsoleService",
                                                                    .method_         = "SubmitConsoleInput",
                                                                    .request_sha256_ = crypto::sha256_hex(canonical)};
  store::console_repository consoles(*database);
  const auto turn_result = [&](const store::console_turn& turn) -> std::expected<submit_console_result, console_error> {
    auto input = consoles.entry(principal.id_, turn.console_session_id_, turn.input_entry_id_);
    if (!input || !*input) {
      return std::unexpected(input ? console_error(console_error_code::internal, "admitted chat input is missing")
                                   : domain_error(std::move(input.error())));
    }
    auto links = consoles.run_links_for_entry(turn.input_entry_id_);
    if (!links) {
      return std::unexpected(domain_error(std::move(links.error())));
    }
    submit_console_result result{.disposition_  = console_input_disposition::conversational,
                                 .input_entry_  = entry_value(**input),
                                 .result_entry_ = std::nullopt,
                                 .turn_         = turn_value(turn),
                                 .run_links_    = {}};
    for (const auto& link : *links) {
      result.run_links_.push_back({.console_session_id_ = link.console_session_id_,
                                   .run_id_             = link.run_id_,
                                   .source_entry_id_    = link.source_entry_id_,
                                   .relationship_       = console_run_relationship::chat_turn,
                                   .created_at_         = link.created_at_});
    }
    return result;
  };
  const auto durable_error = [&](console_error failure) -> std::expected<submit_console_result, console_error> {
    const auto stable_code = stable_failure_code(failure.code());
    if (!stable_code)
      return std::unexpected(std::move(failure));
    auto recorded = consoles.fail_request(
        ledger, {.error_code_ = std::string(*stable_code), .error_message_ = std::string(failure.message())}, now);
    if (!recorded)
      return std::unexpected(domain_error(std::move(recorded.error())));
    std::unreachable();
  };
  if (!blank(request.input_) && request.input_.front() != '/') {
    auto replayed = consoles.replay_turn(ledger, request.console_session_id_);
    if (!replayed) {
      return std::unexpected(domain_error(std::move(replayed.error())));
    }
    if (*replayed) {
      return turn_result(**replayed);
    }
    const auto readiness = _chat_gate->inspect();
    if (!readiness.ready()) {
      return std::unexpected(console_error(console_error_code::unavailable, "interactive.chat.turn prerequisites unavailable: " +
                                                                                readiness.unavailable_summary()));
    }
    if (!_chat_gate->runtime_evidence()) {
      return std::unexpected(
          console_error(console_error_code::unavailable, "interactive.chat.turn executable routing evidence is unavailable"));
    }
  }
  auto authorized = consoles.session(principal.id_, request.console_session_id_);
  if (!authorized)
    return std::unexpected(domain_error(std::move(authorized.error())));
  if (!*authorized)
    return durable_error(console_error(console_error_code::not_found, "console session does not exist"));
  if (blank(request.input_)) {
    auto admitted = consoles.admit_noop(principal.id_, request.console_session_id_, now, ledger);
    if (!admitted)
      return durable_error(domain_error(std::move(admitted.error())));
    return submit_console_result{.disposition_  = console_input_disposition::no_op,
                                 .input_entry_  = std::nullopt,
                                 .result_entry_ = std::nullopt,
                                 .turn_         = std::nullopt,
                                 .run_links_    = {}};
  }

  static crypto::uuid_v7_source identifiers;
  if (request.input_.front() == '/') {
    auto parsed = parse_daemon_command(request.input_);
    if (!parsed)
      return durable_error(parse_failure(std::move(parsed.error())));
    if (parsed->descriptor_->key_ == "run.pause" || parsed->descriptor_->key_ == "run.resume" ||
        parsed->descriptor_->key_ == "run.cancel" || parsed->descriptor_->key_ == "interaction.answer") {
      auto replayed = consoles.replay_command(ledger, request.console_session_id_);
      if (!replayed)
        return std::unexpected(domain_error(std::move(replayed.error())));
      if (*replayed) {
        return submit_console_result{.disposition_  = console_input_disposition::command,
                                     .input_entry_  = entry_value((**replayed).request_entry_),
                                     .result_entry_ = entry_value((**replayed).result_entry_),
                                     .turn_         = std::nullopt,
                                     .run_links_    = {}};
      }
    }
    const auto catalog  = effective_command_catalog();
    const auto resolved = std::ranges::find(catalog.commands_, parsed->descriptor_->key_, &command_descriptor::key_);
    if (resolved == catalog.commands_.end())
      return std::unexpected(console_error(console_error_code::internal, "parsed command is absent from effective catalog"));
    const auto& command          = *resolved;
    const auto  request_entry_id = identifiers();
    const auto  result_entry_id  = identifiers();
    const auto  request_content  = [&] {
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value(command.key_);
      wr.key("arguments").begin_array();
      for (const auto& arg : parsed->arguments_)
        wr.value(arg);
      wr.end_array();
      wr.key("text").value(request.input_);
      wr.end_object();
      return wr.finish().value_or(std::string{});
    }();

    auto admit_transcript = [&](std::string result_content) -> std::expected<submit_console_result, console_error> {
      if (result_content.size() > maximum_entry_bytes) {
        return durable_error(
            console_error(console_error_code::resource_exhausted, "command result exceeds the maximum entry size"));
      }
      auto admitted = consoles.admit_command({.principal_     = principal.id_,
                                              .request_entry_ = {.id_                 = request_entry_id,
                                                                 .console_session_id_ = request.console_session_id_,
                                                                 .kind_         = store::console_entry_kind::command_request,
                                                                 .commit_key_   = std::nullopt,
                                                                 .content_json_ = request_content,
                                                                 .created_at_   = now},
                                              .result_entry_  = {.id_                 = result_entry_id,
                                                                 .console_session_id_ = request.console_session_id_,
                                                                 .kind_               = store::console_entry_kind::command_result,
                                                                 .commit_key_         = std::nullopt,
                                                                 .content_json_       = std::move(result_content),
                                                                 .created_at_         = now}},
                                             ledger);
      if (!admitted)
        return durable_error(domain_error(std::move(admitted.error())));
      _notifications->notifier_.publish_key(console_notification_key(request.console_session_id_),
                                            admitted->result_entry_.sequence_);
      return submit_console_result{.disposition_  = console_input_disposition::command,
                                   .input_entry_  = entry_value(admitted->request_entry_),
                                   .result_entry_ = entry_value(admitted->result_entry_),
                                   .turn_         = std::nullopt,
                                   .run_links_    = {}};
    };

    if (!command.available_) {
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value(command.key_);
      wr.key("status").value("unavailable");
      wr.key("summary").value("command capability is unavailable");
      wr.key("required_capability");
      if (command.required_capability_) {
        wr.value(*command.required_capability_);
      } else {
        wr.null();
      }
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "help") {
      std::optional<std::string_view> selected;
      if (!parsed->arguments_.empty()) {
        auto       key   = std::string_view(parsed->arguments_.front());
        const auto found = std::ranges::find(catalog.commands_, key, &command_descriptor::key_);
        if (found == catalog.commands_.end()) {
          auto help_command = parse_daemon_command(key.starts_with('/') ? key : std::format("/{}", key));
          if (!help_command)
            return durable_error(parse_failure(std::move(help_command.error())));
          selected = help_command->descriptor_->key_;
        } else {
          selected = found->key_;
        }
      }
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("help");
      wr.key("status").value("ok");
      wr.key("catalog").raw_fragment(catalog_json(catalog, selected));
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "session.show") {
      auto session = consoles.session(principal.id_, request.console_session_id_);
      if (!session)
        return std::unexpected(domain_error(std::move(session.error())));
      if (!*session)
        return std::unexpected(console_error(console_error_code::not_found, "console session does not exist"));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("session.show");
      wr.key("status").value("ok");
      wr.key("session").begin_object();
      wr.key("id").value((**session).id_);
      wr.key("title");
      if ((**session).title_) {
        wr.value(*(**session).title_);
      } else {
        wr.null();
      }
      wr.key("session_status").value((**session).status_ == store::console_session_status::open ? "open" : "closed");
      wr.key("last_entry_sequence").value((**session).last_entry_sequence_);
      wr.end_object();
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "session.list") {
      constexpr std::size_t command_page_size = console_engine::maximum_page_size;
      auto                  sessions          = consoles.sessions_page(principal.id_, true, true, 0U, command_page_size + 1U);
      if (!sessions)
        return std::unexpected(domain_error(std::move(sessions.error())));
      const auto has_more = sessions->size() > command_page_size;
      if (has_more)
        sessions->pop_back();
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("session.list");
      wr.key("status").value("ok");
      wr.key("sessions").begin_array();
      for (const auto& session : *sessions) {
        wr.begin_object();
        wr.key("id").value(session.id_);
        wr.key("title");
        if (session.title_) {
          wr.value(*session.title_);
        } else {
          wr.null();
        }
        wr.key("session_status").value(session.status_ == store::console_session_status::open ? "open" : "closed");
        wr.key("last_entry_sequence").value(session.last_entry_sequence_);
        wr.end_object();
      }
      wr.end_array();
      wr.key("next_page_token");
      if (has_more) {
        wr.value(std::to_string(command_page_size));
      } else {
        wr.null();
      }
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "models.list") {
      if (parsed->arguments_.size() > 3U)
        return durable_error(
            console_error(console_error_code::invalid_argument, "models.list accepts provider, state, and page token"));
      auto page = list_models(
          principal,
          {.page_size_  = default_page_size,
           .page_token_ = parsed->arguments_.size() == 3U ? parsed->arguments_[2] : std::string{},
           .provider_   = parsed->arguments_.empty() ? std::nullopt : std::optional<std::string>{parsed->arguments_[0]},
           .state_      = parsed->arguments_.size() < 2U ? std::nullopt : std::optional<std::string>{parsed->arguments_[1]}});
      if (!page)
        return durable_error(std::move(page.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("models.list");
      wr.key("status").value("ok");
      wr.key("models").begin_array();
      for (const auto& entry : page->entries_)
        wr.raw_fragment(catalog_entry_json(entry));
      wr.end_array();
      wr.key("next_page_token");
      if (page->next_page_token_) {
        wr.value(*page->next_page_token_);
      } else {
        wr.null();
      }
      wr.key("snapshot").raw_fragment(catalog_snapshot_json(page->snapshot_));
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "models.explain") {
      if (parsed->arguments_.size() != 1U)
        return durable_error(
            console_error(console_error_code::invalid_argument, "models.explain requires one exact provider/model identity"));
      const auto identity = exact_model_identity(parsed->arguments_.front());
      if (!identity)
        return durable_error(
            console_error(console_error_code::invalid_argument, "models.explain requires one exact provider/model identity"));
      auto explanation = explain_model(principal, {.provider_                       = identity->first,
                                                   .model_                          = identity->second,
                                                   .console_session_id_             = request.console_session_id_,
                                                   .include_historical_frozen_uses_ = true,
                                                   .historical_frozen_use_limit_    = 32U});
      if (!explanation)
        return durable_error(std::move(explanation.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("models.explain");
      wr.key("status").value("ok");
      wr.key("model").raw_fragment(catalog_entry_json(explanation->entry_));
      wr.key("snapshot").raw_fragment(catalog_snapshot_json(explanation->snapshot_));
      wr.key("historical_frozen_uses").begin_array();
      for (const auto& use : explanation->historical_frozen_uses_) {
        wr.begin_object();
        wr.key("turn_id").value(use.turn_id_);
        wr.key("selection_revision").value(use.selection_revision_);
        wr.key("selection_mode").value(use.selection_mode_);
        wr.key("route_generation_id").value(use.route_generation_id_);
        wr.key("registry_entry_id").value(use.registry_entry_id_);
        wr.key("registry_entry_version").value(use.registry_entry_version_);
        wr.key("registry_generation").value(use.registry_generation_);
        wr.key("discovery_snapshot_id").value(use.discovery_snapshot_id_);
        wr.key("qualification_hash").value(use.qualification_hash_);
        wr.end_object();
      }
      wr.end_array();
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "models.select") {
      if (parsed->arguments_.size() != 1U)
        return durable_error(console_error(console_error_code::invalid_argument,
                                           "models.select requires auto or one exact provider/model identity"));
      const auto current = current_model_selection(principal, request.console_session_id_);
      if (!current)
        return durable_error(std::move(current.error()));
      select_console_model_call selection{.request_id_         = nested_control_request_id(request.request_id_, command.key_),
                                          .console_session_id_ = request.console_session_id_,
                                          .expected_revision_  = current->revision_,
                                          .mode_               = "auto",
                                          .provider_           = std::nullopt,
                                          .model_              = std::nullopt};
      if (parsed->arguments_.front() != "auto") {
        const auto identity = exact_model_identity(parsed->arguments_.front());
        if (!identity)
          return durable_error(console_error(console_error_code::invalid_argument,
                                             "models.select requires auto or one exact provider/model identity"));
        selection.mode_     = "pinned";
        selection.provider_ = identity->first;
        selection.model_    = identity->second;
      }
      auto selected = select_model(principal, selection);
      if (!selected)
        return durable_error(std::move(selected.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("models.select");
      wr.key("status").value("ok");
      wr.key("selection").raw_fragment(model_selection_json(*selected));
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "models.refresh") {
      const auto operation_id = nested_refresh_request_id(request.request_id_);
      auto       refreshed    = refresh_models(principal, operation_id, crypto::sha256_hex("centurion.v1/models.refresh"));
      if (!refreshed)
        return durable_error(std::move(refreshed.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("models.refresh");
      wr.key("refresh").raw_fragment(refresh_result_json(*refreshed));
      wr.key("status").value(refreshed->succeeded_ ? "ok" : "failed");
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "interaction.list") {
      if (parsed->arguments_.size() > 2U)
        return durable_error(
            console_error(console_error_code::invalid_argument, "interaction.list accepts only a status and page token"));
      const auto status = parse_interaction_status(parsed->arguments_.empty() ? "pending" : parsed->arguments_.front());
      if (!status)
        return durable_error(console_error(console_error_code::invalid_argument, "interaction status is invalid"));
      // One maximally sized frozen specification plus one bounded answer must
      // always fit the durable console-entry envelope without truncation.
      constexpr std::uint32_t command_page_size = 1U;
      auto page = _list_interactions({.principal_          = principal.id_,
                                      .console_session_id_ = request.console_session_id_,
                                      .status_             = *status,
                                      .page_size_          = command_page_size,
                                      .page_token_ = parsed->arguments_.size() == 2U ? parsed->arguments_[1] : std::string{}});
      if (!page)
        return durable_error(std::move(page.error()));
      const auto pending_page_mode =
          *status == console_interaction_status::pending ? (parsed->arguments_.size() == 2U ? "merge" : "replace") : "none";
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("interaction.list");
      wr.key("status").value("ok");
      wr.key("interaction_status").value(interaction_status_name(*status));
      wr.key("interactions").begin_array();
      for (const auto& interaction : page->interactions_)
        wr.raw_fragment(interaction_json(interaction));
      wr.end_array();
      wr.key("next_page_token");
      if (page->next_page_token_.empty()) {
        wr.null();
      } else {
        wr.value(page->next_page_token_);
      }
      wr.key("pending_page_mode").value(pending_page_mode);
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "interaction.answer") {
      if (parsed->arguments_.size() < 2U || !is_uuid_v7(parsed->arguments_.front()))
        return durable_error(console_error(console_error_code::invalid_argument,
                                           "interaction.answer requires a canonical UUIDv7 and a non-empty answer"));
      std::string answer = parsed->arguments_[1];
      for (std::size_t index = 2U; index < parsed->arguments_.size(); ++index) {
        answer.push_back(' ');
        answer += parsed->arguments_[index];
      }
      auto result = _answer_interaction({.principal_          = principal.id_,
                                         .request_id_         = nested_control_request_id(request.request_id_, command.key_),
                                         .console_session_id_ = request.console_session_id_,
                                         .interaction_id_     = parsed->arguments_.front(),
                                         .answer_             = std::move(answer)});
      if (!result)
        return durable_error(std::move(result.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("interaction.answer");
      wr.key("status").value("ok");
      wr.key("resolved_interaction_id").value(result->interaction_.id_);
      wr.key("interaction").raw_fragment(interaction_json(result->interaction_));
      wr.key("run_event_sequence").value(result->run_event_sequence_);
      wr.key("run_released").value(result->run_released_);
      wr.key("replayed").value(result->replayed_);
      wr.key("achieved_state").value(result->achieved_state_);
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "run.list") {
      const auto token = parse_run_page_token(parsed->arguments_.empty() ? std::string_view{} : parsed->arguments_.front());
      if (!token)
        return durable_error(std::move(token.error()));
      constexpr std::size_t command_page_size = console_engine::maximum_page_size;
      auto                  runs =
          consoles.linked_runs_page(principal.id_, request.console_session_id_,
                                    *token ? std::optional<std::string_view>{**token} : std::nullopt, command_page_size + 1U);
      if (!runs) {
        if (runs.error().code() == store::error_code::invalid_data)
          return durable_error(console_error(console_error_code::invalid_argument, "run page token is invalid"));
        return std::unexpected(domain_error(std::move(runs.error())));
      }
      if (*token && runs->empty())
        return durable_error(
            console_error(console_error_code::invalid_argument, "run page token is beyond the visible result set"));
      const auto has_more = runs->size() > command_page_size;
      if (has_more)
        runs->pop_back();
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("run.list");
      wr.key("status").value("ok");
      wr.key("runs").begin_array();
      for (const auto& run : *runs)
        wr.raw_fragment(linked_run_json(run));
      wr.end_array();
      wr.key("next_page_token");
      if (has_more) {
        wr.value(run_page_token(runs->back().id_));
      } else {
        wr.null();
      }
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "run.show") {
      if (parsed->arguments_.empty() || !is_uuid_v7(parsed->arguments_.front())) {
        return durable_error(console_error(console_error_code::invalid_argument, "run.show run-id must be a canonical UUIDv7"));
      }
      auto run = consoles.linked_run(principal.id_, request.console_session_id_, parsed->arguments_.front());
      if (!run)
        return std::unexpected(domain_error(std::move(run.error())));
      if (!*run)
        return durable_error(console_error(console_error_code::not_found, "workflow run does not exist"));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("run.show");
      wr.key("status").value("ok");
      wr.key("run").raw_fragment(linked_run_json(**run));
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "run.follow") {
      if (parsed->arguments_.size() != 2U || !is_uuid_v7(parsed->arguments_.front()))
        return durable_error(console_error(console_error_code::invalid_argument,
                                           "run.follow requires a canonical UUIDv7 run-id and explicit event cursor"));
      auto cursor = parse_run_event_cursor(parsed->arguments_[1]);
      if (!cursor)
        return durable_error(std::move(cursor.error()));
      auto run = consoles.linked_run(principal.id_, request.console_session_id_, parsed->arguments_.front());
      if (!run)
        return std::unexpected(domain_error(std::move(run.error())));
      if (!*run)
        return durable_error(console_error(console_error_code::not_found, "workflow run does not exist"));
      if (*cursor > (**run).last_event_sequence_)
        return durable_error(
            console_error(console_error_code::invalid_argument, "run follow event cursor is beyond the durable run cursor"));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value("run.follow");
      wr.key("status").value("ok");
      wr.key("follow").begin_object();
      wr.key("console_session_id").value(request.console_session_id_);
      wr.key("run_id").value((**run).id_);
      wr.key("after_sequence").value(std::to_string(*cursor));
      wr.key("current_sequence").value(std::to_string((**run).last_event_sequence_));
      wr.end_object();
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "run.pause" || command.key_ == "run.resume" || command.key_ == "run.cancel") {
      if (parsed->arguments_.size() != 1U || !is_uuid_v7(parsed->arguments_.front()))
        return durable_error(
            console_error(console_error_code::invalid_argument, "run control requires one canonical UUIDv7 run-id"));
      auto run = consoles.linked_run(principal.id_, request.console_session_id_, parsed->arguments_.front());
      if (!run)
        return std::unexpected(domain_error(std::move(run.error())));
      if (!*run)
        return durable_error(console_error(console_error_code::not_found, "workflow run does not exist"));
      const auto action     = command.key_ == "run.pause"    ? console_run_control_action::pause
                              : command.key_ == "run.resume" ? console_run_control_action::resume
                                                             : console_run_control_action::cancel;
      auto       controlled = _control_run({.action_             = action,
                                            .principal_          = principal.id_,
                                            .request_id_         = nested_control_request_id(request.request_id_, command.key_),
                                            .console_session_id_ = request.console_session_id_,
                                            .run_id_             = parsed->arguments_.front(),
                                            .expected_event_sequence_ = (**run).last_event_sequence_});
      if (!controlled)
        return durable_error(std::move(controlled.error()));
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(catalog.version_);
      wr.key("command_key").value(command.key_);
      wr.key("control").raw_fragment(run_control_result_json(*controlled));
      wr.key("status").value("ok");
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "workflow.list") {
      const auto token = parse_workflow_page_token(parsed->arguments_.empty() ? std::string_view{} : parsed->arguments_.front());
      if (!token)
        return durable_error(std::move(token.error()));
      constexpr std::size_t      command_page_size = console_engine::maximum_page_size;
      store::workflow_repository workflows(*database);
      auto                       definitions =
          workflows.definitions_page(*token ? std::optional<std::string_view>{**token} : std::nullopt, command_page_size + 1U);
      if (!definitions) {
        if (definitions.error().code() == store::error_code::invalid_data)
          return durable_error(console_error(console_error_code::invalid_argument, "workflow page token is invalid"));
        return std::unexpected(domain_error(std::move(definitions.error())));
      }
      if (*token && definitions->empty())
        return durable_error(
            console_error(console_error_code::invalid_argument, "workflow page token is beyond the visible result set"));
      const auto has_more = definitions->size() > command_page_size;
      if (has_more)
        definitions->pop_back();
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("workflow.list");
      wr.key("status").value("ok");
      wr.key("workflows").begin_array();
      for (const auto& definition : *definitions)
        wr.raw_fragment(workflow_summary_json(definition));
      wr.end_array();
      wr.key("next_page_token");
      if (has_more) {
        wr.value(workflow_page_token(definitions->back().id_));
      } else {
        wr.null();
      }
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ == "workflow.show") {
      if (parsed->arguments_.empty() || !is_uuid_v7(parsed->arguments_.front())) {
        return durable_error(
            console_error(console_error_code::invalid_argument, "workflow.show definition-id must be a canonical UUIDv7"));
      }
      store::workflow_repository workflows(*database);
      auto                       definition = workflows.definition(parsed->arguments_.front());
      if (!definition)
        return std::unexpected(domain_error(std::move(definition.error())));
      if (!*definition)
        return durable_error(console_error(console_error_code::not_found, "workflow definition does not exist"));
      etc::json::writer wdef;
      wdef.begin_object();
      wdef.key("id").value((**definition).id_);
      wdef.key("name").value((**definition).name_);
      wdef.key("version").value((**definition).version_);
      wdef.key("source_sha256").value((**definition).source_sha256_);
      wdef.end_object();
      const auto        workflow = wdef.finish().value_or(std::string{});
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("workflow.show");
      wr.key("status").value("ok");
      wr.key("workflow").raw_fragment(workflow);
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }

    if (command.key_ != "workflow.run") {
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value(command.key_);
      wr.key("status").value("unavailable");
      wr.key("summary").value("command execution is not available in this daemon build");
      wr.key("required_capability").value("centurion.console.command." + std::string(command.key_));
      wr.end_object();
      return admit_transcript(wr.finish().value_or(std::string{}));
    }
    if (parsed->arguments_.empty() || !is_uuid_v7(parsed->arguments_.front())) {
      return durable_error(
          console_error(console_error_code::invalid_argument, "workflow.run definition-id must be a canonical UUIDv7"));
    }
    const auto&                definition_id = parsed->arguments_.front();
    const auto                 run_id        = identifiers();
    const auto                 event_id      = identifiers();
    store::workflow_repository workflows(*database);
    auto                       definition = workflows.definition(definition_id);
    if (!definition)
      return std::unexpected(domain_error(std::move(definition.error())));
    if (!*definition)
      return durable_error(console_error(console_error_code::not_found, "workflow definition does not exist"));
    std::string workflow_input = parsed->arguments_.size() == 2U ? parsed->arguments_[1] : "{}";
    if (definition_id == store::workflow_agent_run_definition_id) {
      auto prompt = workflow_agent_prompt(workflow_input);
      if (!prompt)
        return durable_error(std::move(prompt.error()));
      store::model_registry_repository models(*database);
      auto                             generation = models.active_generation();
      if (!generation)
        return std::unexpected(domain_error(std::move(generation.error())));
      if (!*generation)
        return durable_error(
            console_error(console_error_code::unavailable, "workflow agent has no active qualified model generation"));
      auto candidates = models.compatible_routes(
          (**generation).id_,
          {.tools_required_            = true,
           .context_tokens_            = 4U * 1024U,
           .output_tokens_             = 4U * 1024U,
           .allowed_endpoint_adapters_ = {"openai-chat-completions-v1", "anthropic-via-openai-chat-completions-v1",
                                          "antigravity-via-openai-chat-completions-v1"},
           .pinned_provider_           = std::nullopt,
           .pinned_model_              = std::nullopt});
      if (!candidates)
        return std::unexpected(domain_error(std::move(candidates.error())));
      if (candidates->empty())
        return durable_error(
            console_error(console_error_code::unavailable, "no qualified model is compatible with the workflow agent profile"));
      const auto evidence = routing_snapshot_evidence(**generation, *candidates, store::workflow_agent_run_model_profile, 1U);
      {
        etc::json::writer wr;
        wr.begin_object();
        wr.key("agent_turn_record_version").value(2);
        wr.key("budget").begin_object();
        wr.key("max_duration_ms").value(60000);
        wr.key("max_model_attempts").value(2);
        wr.key("max_model_tokens").value(4096);
        wr.key("max_tool_calls").value(1);
        wr.end_object();
        wr.key("console_session_id").value(request.console_session_id_);
        wr.key("context").begin_array();
        wr.begin_object();
        wr.key("content").begin_object();
        wr.key("text").value(*prompt);
        wr.end_object();
        wr.key("role").value("user");
        wr.end_object();
        wr.end_array();
        wr.key("context_kind").value("workflow_run");
        wr.key("model_profile").value(store::workflow_agent_run_model_profile);
        wr.key("principal").value(principal.id_);
        wr.key("routing_snapshot").raw_fragment(routing_snapshot_json(evidence));
        wr.key("schema_version").value(1);
        wr.key("tool_capabilities").begin_array();
        wr.value("filesystem.workspace.read");
        wr.end_array();
        wr.end_object();
        workflow_input = wr.finish().value_or(std::string{});
      }
    }
    const auto workflow_run_result_json = [&] {
      etc::json::writer wr;
      wr.begin_object();
      wr.key("catalog_version").value(daemon_command_catalog().version_);
      wr.key("command_key").value("workflow.run");
      wr.key("status").value("ok");
      wr.key("definition_id").value(definition_id);
      wr.key("run_id").value(run_id);
      wr.key("run_status").value("pending");
      wr.end_object();
      return wr.finish().value_or(std::string{});
    }();
    auto admitted = consoles.admit_workflow({.principal_     = principal.id_,
                                             .request_entry_ = {.id_                 = request_entry_id,
                                                                .console_session_id_ = request.console_session_id_,
                                                                .kind_               = store::console_entry_kind::command_request,
                                                                .commit_key_         = std::nullopt,
                                                                .content_json_       = request_content,
                                                                .created_at_         = now},
                                             .result_entry_  = {.id_                 = result_entry_id,
                                                                .console_session_id_ = request.console_session_id_,
                                                                .kind_               = store::console_entry_kind::command_result,
                                                                .commit_key_         = std::nullopt,
                                                                .content_json_       = workflow_run_result_json,
                                                                .created_at_         = now},
                                             .run_ = {.id_                    = run_id,
                                                      .definition_id_         = definition_id,
                                                      .parent_run_id_         = std::nullopt,
                                                      .root_run_id_           = std::nullopt,
                                                      .continued_from_run_id_ = std::nullopt,
                                                      .history_generation_    = 0,
                                                      .parent_command_key_    = std::nullopt,
                                                      .input_json_            = workflow_input,
                                                      .policy_snapshot_json_  = policy_snapshot,
                                                      .budget_snapshot_json_  = budget_snapshot,
                                                      .auto_resume_           = true,
                                                      .event_id_              = event_id,
                                                      .correlation_id_        = run_id,
                                                      .started_payload_json_  = started_payload(**definition, workflow_input),
                                                      .created_at_            = now}},
                                            ledger);
    if (!admitted)
      return durable_error(domain_error(std::move(admitted.error())));
    _notifications->notifier_.publish_key(console_notification_key(request.console_session_id_),
                                          admitted->result_entry_.sequence_);
    return submit_console_result{.disposition_  = console_input_disposition::command,
                                 .input_entry_  = entry_value(admitted->request_entry_),
                                 .result_entry_ = entry_value(admitted->result_entry_),
                                 .turn_         = std::nullopt,
                                 .run_links_    = {{.console_session_id_ = admitted->link_.console_session_id_,
                                                    .run_id_             = admitted->link_.run_id_,
                                                    .source_entry_id_    = admitted->link_.source_entry_id_,
                                                    .relationship_       = console_run_relationship::workflow_command,
                                                    .created_at_         = admitted->link_.created_at_}}};
  }

  const auto                       input_entry_id = identifiers();
  const auto                       turn_id        = identifiers();
  const auto                       run_id         = identifiers();
  const auto                       response_key   = std::format("chat-response:{}", turn_id);
  const auto                       notice_key     = std::format("chat-notice:{}", turn_id);
  store::model_registry_repository models(*database);
  auto                             selection = models.current_console_selection(principal.id_, request.console_session_id_);
  if (!selection)
    return durable_error(domain_error(std::move(selection.error())));
  auto generation = models.active_generation();
  if (!generation)
    return std::unexpected(domain_error(std::move(generation.error())));
  if (!*generation)
    return durable_error(console_error(console_error_code::unavailable, "no active qualified model generation"));
  store::model_route_requirements requirements{
      .tools_required_            = true,
      .context_tokens_            = 8U * 1024U,
      .output_tokens_             = 8U * 1024U,
      .allowed_endpoint_adapters_ = {"openai-chat-completions-v1", "anthropic-via-openai-chat-completions-v1",
                                     "antigravity-via-openai-chat-completions-v1"},
      .pinned_provider_           = selection->provider_,
      .pinned_model_              = selection->model_,
  };
  auto candidates = models.compatible_routes((**generation).id_, requirements);
  if (!candidates)
    return std::unexpected(domain_error(std::move(candidates.error())));
  if (candidates->empty()) {
    const auto reason = selection->mode_ == store::console_model_selection_mode::pinned
                            ? "selected model is not currently qualified and compatible"
                            : "no qualified model is compatible with the interactive profile";
    return durable_error(console_error(console_error_code::unavailable, reason));
  }
  const auto routing_snapshot_id = identifiers();
  const auto evidence            = routing_snapshot_evidence(**generation, *candidates);
  const auto candidate_digest    = store::console_turn_route_candidate_set_digest(*candidates);
  const auto routing_snapshot    = store::console_turn_routing_snapshot{.id_                     = routing_snapshot_id,
                                                                        .turn_id_                = turn_id,
                                                                        .selection_id_           = selection->id_,
                                                                        .selection_revision_     = selection->revision_,
                                                                        .selection_mode_         = selection->mode_,
                                                                        .route_generation_id_    = (**generation).id_,
                                                                        .routing_policy_version_ = "interactive-auto-pin-v1",
                                                                        .candidate_set_digest_   = candidate_digest,
                                                                        .created_at_             = now,
                                                                        .candidates_             = *candidates};
  const auto routing_authority   = [&] {
    etc::json::writer wr;
    wr.begin_object();
    wr.key("candidate_set_digest").value(candidate_digest);
    wr.key("qualification_set_digest").value((**generation).qualification_set_digest_);
    wr.key("qualification_version").value((**generation).qualification_version_);
    wr.key("registry_generation").value((**generation).registry_generation_);
    wr.key("route_generation_id").value((**generation).id_);
    wr.key("routing_policy_version").value(routing_snapshot.routing_policy_version_);
    wr.key("snapshot_id").value(routing_snapshot_id);
    wr.key("turn_id").value(turn_id);
    wr.end_object();
    return wr.finish().value_or(std::string{});
  }();
  const auto workflow_input = [&] {
    etc::json::writer wr;
    wr.begin_object();
    wr.key("agent_turn_record_version").value(2);
    wr.key("budget").begin_object();
    wr.key("max_duration_ms").value(120000);
    wr.key("max_model_attempts").value(3);
    wr.key("max_model_tokens").value(8192);
    wr.key("max_tool_calls").value(8);
    wr.end_object();
    wr.key("console_session_id").value(request.console_session_id_);
    wr.key("input_entry_id").value(input_entry_id);
    wr.key("model_profile").value("interactive.chat.default");
    wr.key("principal").value(principal.id_);
    wr.key("response_commit_key").value(response_key);
    wr.key("routing_authority").raw_fragment(routing_authority);
    wr.key("routing_snapshot").raw_fragment(routing_snapshot_json(evidence));
    wr.key("schema_version").value(1);
    wr.key("tool_capabilities").begin_array();
    wr.value("filesystem.workspace.read");
    wr.end_array();
    wr.key("turn_id").value(turn_id);
    wr.end_object();
    return wr.finish().value_or(std::string{});
  }();
  store::workflow_repository workflows(*database);
  auto                       definition = workflows.definition(store::interactive_chat_workflow_definition_id);
  if (!definition)
    return std::unexpected(domain_error(std::move(definition.error())));
  if (!*definition)
    return std::unexpected(
        console_error(console_error_code::failed_precondition, "interactive.chat.turn frozen definition is missing"));
  const auto input_entry_content_json = [&] {
    etc::json::writer wr;
    wr.begin_object();
    wr.key("text").value(request.input_);
    wr.end_object();
    return wr.finish().value_or(std::string{});
  }();
  auto admitted = consoles.admit_turn({.principal_                  = principal.id_,
                                       .input_entry_                = {.id_                 = input_entry_id,
                                                                       .console_session_id_ = request.console_session_id_,
                                                                       .kind_               = store::console_entry_kind::user_input,
                                                                       .commit_key_         = std::nullopt,
                                                                       .content_json_       = input_entry_content_json,
                                                                       .created_at_         = now},
                                       .turn_id_                    = turn_id,
                                       .response_commit_key_        = response_key,
                                       .terminal_notice_commit_key_ = notice_key,
                                       .run_ = {.id_            = run_id,
                                                .definition_id_ = std::string(store::interactive_chat_workflow_definition_id),
                                                .parent_run_id_ = std::nullopt,
                                                .root_run_id_   = std::nullopt,
                                                .continued_from_run_id_ = std::nullopt,
                                                .history_generation_    = 0,
                                                .parent_command_key_    = std::nullopt,
                                                .input_json_            = workflow_input,
                                                .policy_snapshot_json_  = policy_snapshot,
                                                .budget_snapshot_json_  = budget_snapshot,
                                                .auto_resume_           = true,
                                                .event_id_              = identifiers(),
                                                .correlation_id_        = run_id,
                                                .started_payload_json_  = started_payload(**definition, workflow_input),
                                                .created_at_            = now}},
                                      ledger, &routing_snapshot);
  if (!admitted)
    return durable_error(domain_error(std::move(admitted.error())));
  auto result = turn_result(*admitted);
  if (result && result->input_entry_) {
    _notifications->notifier_.publish_key(console_notification_key(admitted->console_session_id_),
                                          result->input_entry_->sequence_);
  }
  return result;
}

auto console_engine::publish_provider_readiness(std::vector<provider_readiness_view> providers) -> void {
  const std::scoped_lock lock(_provider_readiness->mutex_);
  _provider_readiness->providers_ = std::move(providers);
}

auto console_engine::provider_readiness() const -> std::vector<provider_readiness_view> {
  const std::scoped_lock lock(_provider_readiness->mutex_);
  return _provider_readiness->providers_;
}

auto console_engine::chat_readiness() const -> chat_readiness_report {
  return _chat_gate->inspect();
}

auto console_engine::prepare_agent_run_context(const console_principal&                 principal,
                                               const prepare_agent_run_context_request& request)
    -> std::expected<prepared_agent_run_context, console_error> {
  if (auto valid = validate_principal(principal); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto database = open_database(_database_factory);
  if (!database) {
    return std::unexpected(std::move(database.error()));
  }
  static crypto::uuid_v7_source identifiers;
  store::console_repository     repository(*database);
  auto                          prepared = repository.prepare_agent_context({
      .snapshot_id_ = identifiers(),
      .context_kind_ =
          request.workflow_context_ ? store::agent_context_kind::workflow_run : store::agent_context_kind::interactive_turn,
      .principal_          = principal.id_,
      .console_session_id_ = request.console_session_id_,
      .turn_id_            = request.turn_id_,
      .activity_id_        = request.activity_id_,
      .model_profile_      = request.model_profile_,
      .compiler_name_      = request.workflow_context_ ? "workflow-activity-input" : "console-history",
      .compiler_version_   = "1",
      .tokenizer_version_  = "utf8-bytes-ceil-div-4-v1",
      .limits_             = {.maximum_entries_ = request.limits_.maximum_entries_,
                              .maximum_bytes_   = request.limits_.maximum_bytes_,
                              .maximum_tokens_  = request.limits_.maximum_tokens_},
      .created_at_         = _clock(),
  });
  if (!prepared) {
    return std::unexpected(domain_error(std::move(prepared.error())));
  }
  prepared_agent_run_context result{
      .snapshot_id_           = prepared->snapshot_.id_,
      .snapshot_sha256_       = prepared->snapshot_.snapshot_sha256_,
      .compiler_version_      = prepared->snapshot_.compiler_version_,
      .tokenizer_version_     = prepared->snapshot_.tokenizer_version_,
      .rendered_context_json_ = std::move(prepared->rendered_context_json_),
      .entries_               = {},
      .selected_bytes_        = prepared->snapshot_.selected_bytes_,
      .selected_tokens_       = prepared->snapshot_.selected_tokens_,
      .truncated_             = prepared->snapshot_.truncated_,
  };
  result.entries_.reserve(prepared->snapshot_.entries_.size());
  for (const auto& reference : prepared->snapshot_.entries_) {
    console_entry_kind kind{};
    switch (reference.kind_) {
    case store::console_entry_kind::user_input:
      kind = console_entry_kind::user_input;
      break;
    case store::console_entry_kind::assistant_output:
      kind = console_entry_kind::assistant_output;
      break;
    case store::console_entry_kind::command_request:
    case store::console_entry_kind::command_result:
    case store::console_entry_kind::daemon_notice:
      return std::unexpected(console_error(console_error_code::internal, "prompt snapshot contains a forbidden entry kind"));
    }
    result.entries_.push_back({.entry_id_       = reference.entry_id_,
                               .sequence_       = reference.sequence_,
                               .kind_           = kind,
                               .content_sha256_ = reference.content_sha256_});
  }
  return result;
}

auto console_engine::commit_console_response_activity(const commit_console_response_activity_request& request)
    -> std::expected<committed_console_response_activity, console_error> {
  if (!is_uuid_v7(request.activity_id_) || !is_uuid_v7(request.run_id_) || !is_uuid_v7(request.response_entry_id_)) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "response activity identities must be UUIDv7"));
  }
  if (request.agent_result_json_.empty() || request.agent_result_json_.size() > maximum_entry_bytes) {
    return std::unexpected(
        console_error(console_error_code::invalid_argument, "response activity input is empty or exceeds the maximum size"));
  }
  auto doc = etc::json::document::parse(request.agent_result_json_);
  if (!doc || doc->root().type() != etc::json::value_type::object) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "response activity input must be a JSON object"));
  }
  const auto contract_fail = console_error(console_error_code::invalid_argument,
                                           "response activity input lacks its versioned turn/run/agent/effect contract");
  auto schema_version_r = doc->at_pointer("/schema_version").and_then([](etc::json::value v) { return v.get<std::int64_t>(); });
  if (!schema_version_r || *schema_version_r != 1)
    return std::unexpected(contract_fail);
  auto turn_id_r = doc->at_pointer("/turn_id").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  if (!turn_id_r)
    return std::unexpected(contract_fail);
  auto console_session_id_r =
      doc->at_pointer("/console_session_id").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  if (!console_session_id_r)
    return std::unexpected(contract_fail);
  auto input_run_id_r = doc->at_pointer("/run_id").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  if (!input_run_id_r)
    return std::unexpected(contract_fail);
  auto agent_activity_id_r =
      doc->at_pointer("/agent_activity_id").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  if (!agent_activity_id_r)
    return std::unexpected(contract_fail);
  auto response_commit_key_r =
      doc->at_pointer("/response_commit_key").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  if (!response_commit_key_r)
    return std::unexpected(contract_fail);
  auto model_effect_val_r = doc->at_pointer("/model_effect");
  if (!model_effect_val_r || model_effect_val_r->type() != etc::json::value_type::object)
    return std::unexpected(contract_fail);
  const auto& model_effect_val = *model_effect_val_r;
  auto        effect_record_id_r =
      model_effect_val.at_pointer("/record_id").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  auto effect_status_r =
      model_effect_val.at_pointer("/status").and_then([](etc::json::value v) { return v.get<std::string_view>(); });
  auto final_r       = model_effect_val.at_pointer("/final").and_then([](etc::json::value v) { return v.get<bool>(); });
  auto content_val_r = model_effect_val.at_pointer("/content");
  if (!effect_record_id_r || !effect_status_r || !final_r || !content_val_r ||
      content_val_r->type() != etc::json::value_type::object || !*final_r || *effect_status_r != "response_complete") {
    return std::unexpected(console_error(
        console_error_code::failed_precondition,
        "response activity requires a completed final model effect; partial, streamed, and intermediate output is forbidden"));
  }
  const auto turn_id             = *turn_id_r;
  const auto console_session_id  = *console_session_id_r;
  const auto input_run_id        = *input_run_id_r;
  const auto agent_activity_id   = *agent_activity_id_r;
  const auto response_commit_key = *response_commit_key_r;
  const auto effect_record_id    = *effect_record_id_r;
  if (!is_uuid_v7(turn_id) || !is_uuid_v7(console_session_id) || !is_uuid_v7(input_run_id) || !is_uuid_v7(agent_activity_id) ||
      !is_uuid_v7(effect_record_id) || response_commit_key.empty() || input_run_id != request.run_id_) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "response activity durable lineage is invalid"));
  }
  auto content_json_r = etc::json::minify(*content_val_r);
  if (!content_json_r) {
    return std::unexpected(console_error(console_error_code::internal, "failed to serialize model effect content"));
  }
  const auto& content_json = *content_json_r;
  auto        database     = open_database(_database_factory);
  if (!database) {
    return std::unexpected(std::move(database.error()));
  }
  store::console_repository repository(*database);
  auto                      committed = repository.commit_activity_response({
      .response_activity_id_ = request.activity_id_,
      .agent_activity_id_    = std::string(agent_activity_id),
      .model_effect_id_      = std::string(effect_record_id),
      .agent_result_json_    = request.agent_result_json_,
      .response_             = {.turn_id_      = std::string(turn_id),
                                .run_id_       = request.run_id_,
                                .response_     = {.id_                 = request.response_entry_id_,
                                                  .console_session_id_ = std::string(console_session_id),
                                                  .kind_               = store::console_entry_kind::assistant_output,
                                                  .commit_key_         = std::string(response_commit_key),
                                                  .content_json_       = content_json,
                                                  .created_at_         = _clock()},
                                .completed_at_ = _clock()},
  });
  if (!committed) {
    return std::unexpected(domain_error(std::move(committed.error())));
  }
  etc::json::writer result_wr;
  result_wr.begin_object();
  result_wr.key("console_session_id").value(committed->turn_.console_session_id_);
  result_wr.key("response_entry_id").value(committed->entry_.id_);
  result_wr.key("response_sequence").value(committed->entry_.sequence_);
  result_wr.key("run_id").value(committed->turn_.run_id_);
  result_wr.key("schema_version").value(std::int64_t{1});
  result_wr.key("turn_id").value(committed->turn_.id_);
  result_wr.end_object();
  const auto result_json = result_wr.finish().value_or(std::string{});
  _notifications->notifier_.publish_key(console_notification_key(committed->entry_.console_session_id_),
                                        committed->entry_.sequence_);
  return committed_console_response_activity{
      .turn_id_            = committed->turn_.id_,
      .console_session_id_ = committed->turn_.console_session_id_,
      .run_id_             = committed->turn_.run_id_,
      .response_entry_id_  = committed->entry_.id_,
      .response_sequence_  = committed->entry_.sequence_,
      .result_json_        = result_json,
  };
}

auto console_engine::prompt_compilation_ready() const -> std::expected<void, console_error> {
  auto database = open_database(_database_factory);
  if (!database) {
    return std::unexpected(std::move(database.error()));
  }
  store::console_repository repository(*database);
  if (auto ready = repository.agent_context_ready(); !ready) {
    return std::unexpected(domain_error(std::move(ready.error())));
  }
  return {};
}

auto console_engine::reconcile() -> std::expected<void, console_error> {
  auto database = open_database(_database_factory);
  if (!database)
    return std::unexpected(std::move(database.error()));
  static crypto::uuid_v7_source identifiers;
  const auto                    reconciled_at = _clock();
  store::console_repository     repository(*database);
  auto                          reconciled = repository.reconcile(
      reconciled_at, [&](const store::console_turn& turn, store::console_turn_status status, store::timestamp committed_at) {
        etc::json::writer wr;
        wr.begin_object();
        wr.key("code").value(status == store::console_turn_status::cancelled ? "console_turn_cancelled" : "console_turn_failed");
        wr.key("run_id").value(turn.run_id_);
        wr.key("turn_id").value(turn.id_);
        wr.end_object();
        return store::new_console_entry{
            .id_                 = identifiers(),
            .console_session_id_ = turn.console_session_id_,
            .kind_               = store::console_entry_kind::daemon_notice,
            .commit_key_         = turn.terminal_notice_commit_key_,
            .content_json_       = wr.finish().value_or(std::string{}),
            .created_at_         = committed_at,
        };
      });
  if (!reconciled)
    return std::unexpected(domain_error(std::move(reconciled.error())));
  for (const auto& notice : reconciled->notice_entries_)
    _notifications->notifier_.publish_key(console_notification_key(notice.console_session_id_), notice.sequence_);
  return {};
}

auto console_engine::watch(const console_principal& principal, const watch_console_request& request,
                           const console_entry_sink& sink, std::stop_token stop, const stream_keepalive_sink& keepalive) const
    -> std::expected<void, console_error> {
  if (auto valid = validate_principal(principal); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (auto valid = validate_id(request.console_session_id_, "console_session_id"); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (!sink) {
    return std::unexpected(console_error(console_error_code::invalid_argument, "console entry sink is required"));
  }
  if (_active_watchers.fetch_add(1U, std::memory_order_acq_rel) >= maximum_watchers) {
    _active_watchers.fetch_sub(1U, std::memory_order_acq_rel);
    return std::unexpected(console_error(console_error_code::resource_exhausted, "console watcher capacity is exhausted"));
  }
  struct watcher_scope {
    std::atomic_size_t& count_;
    ~watcher_scope() {
      count_.fetch_sub(1U, std::memory_order_acq_rel);
    }
  } watcher{_active_watchers};

  const auto key        = console_notification_key(request.console_session_id_);
  const auto session_id = request.console_session_id_;

  auto database = open_database(_database_factory);
  if (!database) {
    return std::unexpected(std::move(database.error()));
  }
  store::console_repository repository(*database);

  using stream        = daemon::bounded_replay_stream<console_entry_value>;
  const auto capacity = maximum_entry_bytes; // The hydrate guard caps one entry at this size.

  // Bridges the domain classification of a failing durable read out of the
  // adapter's typed-failure boundary; written on the read that fails and read
  // only after the producer has joined, so no lock is required.
  std::optional<console_error> captured_domain_error;
  // A refused delivery is authoritative and resumable. It is tracked out of band
  // rather than inferred from the adapter's terminal status: a replay-only stream
  // can mark itself complete in the same window the sink refuses an item, which
  // makes the adapter swallow the refusal and report success. The last cursor the
  // sink accepted is the gap-free resume point reported to the caller.
  bool          consumer_rejected = false;
  std::uint64_t accepted_cursor   = request.after_sequence_;

  const daemon::bounded_stream_limits limits{
      .maximum_queued_items_ = 256U,
      .maximum_queued_bytes_ = 4U * capacity, // A single hydrated entry never trips the item_too_large gate.
      .replay_batch_items_   = watch_page_size,
      .keepalive_interval_   = std::chrono::milliseconds{15'000},
  };

  const bool replay_only = request.replay_only_;

  stream watcher_stream(
      limits,
      // Subscribe before the first durable read so a commit landing in the
      // handoff window is observed. Immediate in-process hints feed the
      // committed sequence straight through; a private poller additionally
      // re-reads the durable high-water on a bounded interval so a commit made
      // without an in-process hint is still followed. The subscription's
      // destructor stops the poller and fences in-flight hint callbacks.
      [this, key, session_id,
       principal_id = principal.id_](stream::hint_callback hint) -> std::expected<stream::subscription, daemon::stream_error> {
        struct hint_bridge {
          notify::registration registration_;
          std::jthread         poller_;
        };
        auto bridge = std::make_shared<hint_bridge>();
        bridge->registration_ =
            _notifications->notifier_.subscribe_key(key, [hint](std::string_view, std::uint64_t sequence) { hint(sequence); });
        bridge->poller_ = std::jthread([this, hint, key, session_id, principal_id](std::stop_token poll_stop) {
          auto database = open_database(_database_factory);
          if (!database) {
            return; // In-process hints still drive delivery; only the no-hint recheck is unavailable.
          }
          store::console_repository repository(*database);
          std::uint64_t             last = 0U;
          while (!poll_stop.stop_requested()) {
            // The wake is only a bounded timer: the durable high-water is re-read
            // unconditionally below, so the returned mark is deliberately ignored.
            static_cast<void>(_notifications->notifier_.wait_key_for(key, last, poll_stop, console_watch_recheck_interval));
            if (poll_stop.stop_requested()) {
              break;
            }
            auto session = repository.session(principal_id, session_id);
            if (!session || !*session) {
              continue;
            }
            const auto high_water = (**session).last_entry_sequence_;
            if (high_water > last) {
              last = high_water;
              hint(high_water);
            }
          }
        });
        return std::static_pointer_cast<void>(bridge);
      },
      // High-water read after subscription. Doubles as the authorization and
      // existence gate: an unauthorized or unknown session yields no visible
      // row and terminates the stream with the captured classification.
      [&]() -> std::expected<daemon::stream_cursor, daemon::stream_error> {
        auto session = repository.session(principal.id_, session_id);
        if (!session) {
          captured_domain_error = domain_error(std::move(session.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "console high-water read failed"));
        }
        if (!*session) {
          captured_domain_error = console_error(console_error_code::not_found, "console session does not exist");
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "console session does not exist"));
        }
        return (**session).last_entry_sequence_;
      },
      // Replay a bounded, fully hydrated page in (after, through]. Hydration runs
      // here, on the producer's connection, so the consumer never touches the
      // store and cannot race the producer's reads.
      [&](daemon::stream_cursor after, daemon::stream_cursor through,
          std::size_t maximum) -> std::expected<std::vector<console_entry_value>, daemon::stream_error> {
        auto page = repository.watch_page(principal.id_, session_id, after, maximum);
        if (!page) {
          captured_domain_error = domain_error(std::move(page.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "console replay read failed"));
        }
        std::vector<console_entry_value> items;
        items.reserve(page->entries_.size());
        for (const auto& entry : page->entries_) {
          if (entry.sequence_ > through) {
            break; // Entries are ascending; the remainder is beyond the requested high-water.
          }
          auto value = hydrated_entry(repository, entry);
          if (!value) {
            captured_domain_error = std::move(value.error());
            return std::unexpected(
                daemon::make_stream_error(daemon::stream_error_code::source_failure, "console entry hydration failed"));
          }
          items.push_back(std::move(*value));
        }
        return items;
      },
      [](const console_entry_value& entry) -> daemon::stream_cursor { return entry.sequence_; },
      [](const console_entry_value& entry) -> std::size_t { return entry.content_json_.size(); },
      [](const console_entry_value&) -> bool { return false; }, // A session transcript has no terminal entry.
      [replay_only](daemon::stream_cursor) -> bool {
        // A per-session console stream never reaches a terminal item: the
        // transcript can always grow, so a live follower can never complete and
        // this returns false -- the deliberate open-ended case the adapter
        // supports. A replay-only caller wants exactly the durable tail and no
        // live follow, so once the adapter has drained through the captured
        // high-water it completes rather than idling to the horizon. The query
        // reads no durable state; it reports only the caller's follow intent.
        return replay_only;
      });

  const auto watched = watcher_stream.run(
      request.after_sequence_,
      [&](const daemon::stream_record<console_entry_value>& record) -> bool {
        if (record.kind_ == daemon::stream_record_kind::keepalive) {
          if (keepalive && !keepalive(record.cursor_)) {
            consumer_rejected = true;
            return false;
          }
          return true;
        }
        if (!sink(*record.item_)) {
          consumer_rejected = true;
          return false;
        }
        accepted_cursor = record.cursor_;
        return true;
      },
      stop, std::chrono::steady_clock::now() + console_watch_horizon);

  if (consumer_rejected) {
    return std::unexpected(
        console_error(console_error_code::resource_exhausted,
                      std::format("console consumer buffer is exhausted; resume after_sequence={}", accepted_cursor)));
  }
  if (!watched) {
    return std::unexpected(watch_stream_error(std::move(watched.error()), std::move(captured_domain_error)));
  }
  return {};
}

} // namespace centurion::service
