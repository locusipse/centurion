/**
 * @file
 * @brief Implements the `centuriond` composition root and durable engine lifecycle.
 *
 * The engine opens and reconciles the store, constructs evaluators, model and tool runtimes, services and listeners,
 * then supervises workflow/activity execution until bounded shutdown.
 * @see centurion.daemon
 * @see centurion.daemon:supervision
 */
module;

#include <artifact_readiness.hpp>
#include <artifact_reconcile.hpp>
#include <chat_prerequisites.hpp>
#include <console_engine.hpp>
#include <evidence_staging.hpp>
#include <ingress.hpp>
#include <inprocess_server.hpp>
#include <interaction_console_bridge.hpp>
#include <run_control_console_bridge.hpp>
#include <tcp_listener.hpp>
#include <tls_listener.hpp>
#include <unix_listener.hpp>

module centurion.daemon;

import :core;
import :error;
import :support;
import :supervision;

import centurion.activity;
import centurion.command_exec;
import centurion.exec;
import centurion.async;
import centurion.daemon.model;
import centurion.daemon.workspace_read;
import centurion.http;
import centurion.http.sse;
import centurion.crypto;
import centurion.extension;
import etc.json;
import etc.log;
import centurion.lua;
import centurion.model;
import centurion.model.openai_chat;
import centurion.notify;
import centurion.provider;
import centurion.store;
import centurion.workflow;
import centurion.workspace_activity;
import std;

namespace centurion::daemon {
namespace {

auto catalog_source_name(store::model_catalog_revision_source value) -> std::string_view {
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

auto refresh_readiness_detail(const model_refresh_result& result) -> std::string {
  if (result.readiness_state_ == "executable_generation")
    return "qualified bounded streaming chat routes are executable";
  if (result.readiness_state_ == "no_qualified_routes")
    return "model discovery returned no exact trusted registry match";
  return result.readiness_reason_;
}

struct chat_activity_input {
  struct routing_authority {
    std::string snapshot_id_;
    std::string turn_id_;
    std::string route_generation_id_;
    std::string routing_policy_version_;
    std::string candidate_set_digest_;
    std::string registry_generation_;
    std::string qualification_version_;
    std::string qualification_set_digest_;
  };

  std::string                            principal_;
  std::string                            console_session_id_;
  store::agent_context_kind              context_kind_{store::agent_context_kind::interactive_turn};
  std::optional<std::string>             turn_id_;
  std::string                            model_profile_;
  std::optional<std::string>             response_commit_key_;
  std::size_t                            maximum_attempts_{};
  std::size_t                            maximum_tokens_{};
  std::size_t                            maximum_tool_calls_{};
  std::chrono::milliseconds              maximum_duration_{};
  std::optional<routing_authority>       routing_authority_;
  std::vector<service::chat_model_route> routes_;
  bool                                   generalized_{};
};

enum class agent_definition_contract {
  interactive_chat_v1,
  interactive_chat_v2,
  interactive_chat_v3,
  workflow_agent_v1,
  workflow_agent_v2,
};

auto owning_agent_contract(const store::agent_execution_state& execution)
    -> std::expected<agent_definition_contract, std::string> {
  if (execution.workflow_definition_id_ == store::interactive_chat_workflow_v1_definition_id &&
      execution.workflow_definition_version_ == store::interactive_chat_workflow_v1_version &&
      execution.workflow_policy_json_ == store::interactive_chat_workflow_v1_default_policy)
    return agent_definition_contract::interactive_chat_v1;
  if (execution.workflow_definition_id_ == store::interactive_chat_workflow_definition_id &&
      execution.workflow_definition_version_ == store::interactive_chat_workflow_version &&
      execution.workflow_policy_json_ == store::interactive_chat_workflow_default_policy)
    return agent_definition_contract::interactive_chat_v3;
  if (execution.workflow_definition_id_ == store::interactive_chat_workflow_v2_definition_id &&
      execution.workflow_definition_version_ == store::interactive_chat_workflow_v2_version &&
      execution.workflow_policy_json_ == store::interactive_chat_workflow_v2_default_policy)
    return agent_definition_contract::interactive_chat_v2;
  if (execution.workflow_definition_id_ == store::workflow_agent_run_v1_definition_id &&
      execution.workflow_definition_version_ == store::workflow_agent_run_v1_version &&
      execution.workflow_policy_json_ == store::workflow_agent_run_v1_default_policy)
    return agent_definition_contract::workflow_agent_v1;
  if (execution.workflow_definition_id_ == store::workflow_agent_run_definition_id &&
      execution.workflow_definition_version_ == store::workflow_agent_run_version &&
      execution.workflow_policy_json_ == store::workflow_agent_run_default_policy)
    return agent_definition_contract::workflow_agent_v2;
  return std::unexpected("agent.run owning definition policy is not executable");
}

auto json_string(std::string_view value) -> std::string {
  std::string result{"\""};
  for (const char raw_character : value) {
    const auto character = static_cast<unsigned char>(raw_character);
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (character < 0x20U)
        result += std::format("\\u{:04x}", character);
      else
        result.push_back(static_cast<char>(character));
    }
  }
  result.push_back('"');
  return result;
}

struct executable_adapter_snapshot {
  std::string adapter_version_;
  std::string adapter_manifest_json_;
  std::string adapter_sha256_;
  std::string capabilities_json_;
  std::string capabilities_sha256_;
  std::string tool_presentation_json_;
  std::string tool_presentation_sha256_;
  std::string response_schema_json_;
  std::string response_schema_sha256_;
  std::string identity_rules_json_;
  std::string identity_rules_sha256_;
};

auto json_boolean(bool value) -> std::string_view {
  return value ? "true" : "false";
}

auto compile_executable_adapter_snapshot(const service::chat_model_route&           route,
                                         const service::prepared_agent_run_context& prepared,
                                         const store::agent_tool_snapshot& tools, const store::tool_definition& definition)
    -> std::expected<executable_adapter_snapshot, std::string> {
  const auto profile = compiled_adapter_profile_for(route.endpoint_adapter_);
  if (!profile || profile->provider_ != route.provider_)
    return std::unexpected("selected route has no exact compiled adapter profile");
  const auto fixture = std::ranges::find_if(model_compatibility_fixtures, [&](const auto& candidate) {
    return candidate.provider_ == route.provider_ && candidate.model_ == route.model_ &&
           candidate.adapter_profile_ == route.endpoint_adapter_;
  });
  if (fixture == model_compatibility_fixtures.end())
    return std::unexpected("selected route has no executable compatibility fixture");
  if (prepared.compiler_version_.empty() || prepared.tokenizer_version_.empty())
    return std::unexpected("prepared context omitted compiler or tokenizer provenance");
  if (tools.entries_.size() > 1U ||
      (!tools.entries_.empty() &&
       (tools.entries_.front().ordinal_ != 1U || tools.entries_.front().tool_definition_id_ != definition.id_ ||
        tools.entries_.front().definition_sha256_ != definition.definition_sha256_)))
    return std::unexpected("tool snapshot cannot be rendered by the selected adapter");

  constexpr std::string_view adapter_version  = "1";
  const auto                 adapter_manifest = std::format(
      R"json({{"name":{},"openai_compatible_transport":{},"provider":{},"streaming_chat":{},"structured_output":{},"tool_calls":{},"version":{}}})json",
      json_string(profile->name_), json_boolean(profile->openai_compatible_transport_), json_string(profile->provider_),
      json_boolean(profile->streaming_chat_), json_boolean(profile->structured_output_), json_boolean(profile->tool_calls_),
      json_string(adapter_version));
  const auto tool_capability =
      tools.entries_.empty() ? std::string{"[]"} : std::format("[{}]", json_string(definition.capability_));
  const auto capabilities = std::format(
      R"json({{"compatibility_fixture":{},"streaming_chat":{},"structured_output":{},"tool_calls":{},"tool_capabilities":{},"tool_snapshot_sha256":{}}})json",
      json_string(fixture->fixture_set_), json_boolean(profile->streaming_chat_), json_boolean(profile->structured_output_),
      json_boolean(profile->tool_calls_), tool_capability, json_string(tools.snapshot_sha256_));
  const auto entries =
      tools.entries_.empty()
          ? std::string{"[]"}
          : std::format(
                R"json([{{"arguments_schema":{},"capability":{},"definition_sha256":{},"implementation_version":{},"name":{},"ordinal":1,"result_schema":{},"version":{}}}])json",
                definition.arguments_schema_json_, json_string(definition.capability_),
                json_string(definition.definition_sha256_), json_string(definition.implementation_version_),
                json_string(definition.name_), definition.result_schema_json_, definition.version_);
  const auto  tool_presentation = std::format(R"json({{"entries":{},"snapshot_id":{},"snapshot_sha256":{}}})json", entries,
                                              json_string(tools.id_), json_string(tools.snapshot_sha256_));
  std::string accepted_models{"["};
  accepted_models += json_string(route.model_);
  for (std::size_t index = 0; index < fixture->immutable_response_identity_count_; ++index)
    accepted_models += std::format(",{}", json_string(fixture->immutable_response_identities_[index]));
  accepted_models.push_back(']');
  const auto identity_rules =
      std::format(R"json({{"accepted_reported_models":{},"rule_version":"exact-or-fixture-immutable-v1"}})json", accepted_models);
  constexpr std::string_view response_schema = R"json({"type":"string"})json";
  return executable_adapter_snapshot{
      .adapter_version_          = std::string(adapter_version),
      .adapter_manifest_json_    = adapter_manifest,
      .adapter_sha256_           = crypto::sha256_hex(adapter_manifest),
      .capabilities_json_        = capabilities,
      .capabilities_sha256_      = crypto::sha256_hex(capabilities),
      .tool_presentation_json_   = tool_presentation,
      .tool_presentation_sha256_ = crypto::sha256_hex(tool_presentation),
      .response_schema_json_     = std::string(response_schema),
      .response_schema_sha256_   = crypto::sha256_hex(response_schema),
      .identity_rules_json_      = identity_rules,
      .identity_rules_sha256_    = crypto::sha256_hex(identity_rules),
  };
}

auto generalized_routing_authority_json(std::span<const service::chat_model_route> routes, std::string_view profile,
                                        std::string_view                                             mode,
                                        const std::optional<chat_activity_input::routing_authority>& authority) -> std::string {
  std::string candidates{"["};
  for (std::size_t index = 0; index < routes.size(); ++index) {
    if (index != 0U)
      candidates.push_back(',');
    const auto& route = routes[index];
    candidates += std::format(
        R"json({{"discovery_snapshot_id":{},"endpoint_adapter":{},"model":{},"provider":{},"qualification_hash":{},"qualification_set_digest":{},"qualification_version":{},"qualified_generation_id":{},"qualified_route_ordinal":{},"registry_entry_id":{},"registry_entry_version":{},"registry_generation":{}}})json",
        json_string(route.discovery_snapshot_id_), json_string(route.endpoint_adapter_), json_string(route.model_),
        json_string(route.provider_), json_string(route.qualification_hash_), json_string(route.qualification_set_digest_),
        json_string(route.qualification_version_), json_string(route.qualified_generation_id_), route.qualified_route_ordinal_,
        json_string(route.registry_entry_id_), json_string(route.registry_entry_version_),
        json_string(route.registry_generation_));
  }
  candidates.push_back(']');
  const auto snapshot = authority ? json_string(authority->snapshot_id_) : std::string{"null"};
  return std::format(R"json({{"candidates":{},"mode":{},"profile":{},"snapshot_id":{}}})json", candidates, json_string(mode),
                     json_string(profile), snapshot);
}

auto fake_echo(activity::activity_context context) -> async::task<activity::execution_result> {
  co_await async::reschedule();
  co_return activity::execution_result{
      .status_        = activity::execution_status::succeeded,
      .result_json_   = context.claim_.activity_.input_json_,
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

auto console_error_class(service::console_error_code code) -> std::string_view {
  switch (code) {
  case service::console_error_code::unauthenticated:
    return "unauthenticated";
  case service::console_error_code::invalid_argument:
    return "invalid_argument";
  case service::console_error_code::not_found:
    return "not_found";
  case service::console_error_code::conflict:
    return "conflict";
  case service::console_error_code::failed_precondition:
    return "failed_precondition";
  case service::console_error_code::resource_exhausted:
    return "resource_exhausted";
  case service::console_error_code::unavailable:
    return "unavailable";
  case service::console_error_code::cancelled:
    return "cancelled";
  case service::console_error_code::internal:
    return "internal";
  }
  std::unreachable();
}

auto response_failure(const service::console_error& failure) -> activity::execution_result {
  const auto error_class = console_error_class(failure.code());
  // Fixed-shape body; the writer's sticky error is unreachable.
  etc::json::writer out;
  out.begin_object();
  out.key("code").value(error_class);
  out.key("retryable").value(false);
  out.end_object();
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::string(error_class),
      .error_message_ = std::string(failure.message()),
      .error_json_    = out.finish().value_or(std::string{}),
      .retry_after_   = std::nullopt,
  };
}

auto agent_failure(std::string code, std::string message = "agent.run failed") -> activity::execution_result {
  // Fixed-shape body; the writer's sticky error is unreachable.
  etc::json::writer out;
  out.begin_object();
  out.key("code").value(std::string_view{code});
  out.key("retryable").value(false);
  out.end_object();
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = code,
      .error_message_ = std::move(message),
      .error_json_    = out.finish().value_or(std::string{}),
      .retry_after_   = std::nullopt,
  };
}

class generalized_turn_supervisor {
  store::agent_turn_repository _repository;
  store::agent_turn            _turn;

public:
  generalized_turn_supervisor(store::database& database, store::agent_turn turn) : _repository(database), _turn(std::move(turn)) {
  }

  [[nodiscard]] auto turn() const noexcept -> const store::agent_turn& {
    return _turn;
  }

  void replace(store::agent_turn turn) {
    _turn = std::move(turn);
  }

  auto transition(store::agent_turn_status target) -> std::expected<void, std::string> {
    auto transitioned = _repository.transition({.turn_id_                          = _turn.id_,
                                                .expected_status_                  = _turn.status_,
                                                .target_status_                    = target,
                                                .expected_generation_              = _turn.generation_,
                                                .expected_run_control_generation_  = _turn.run_control_generation_,
                                                .expected_cancellation_generation_ = _turn.cancellation_generation_,
                                                .transitioned_at_                  = utc_now()});
    if (!transitioned)
      return std::unexpected(std::string(transitioned.error().message()));
    _turn = std::move(*transitioned);
    return {};
  }

  auto terminal(store::agent_turn_status status, std::string failure_class) -> std::expected<void, std::string> {
    auto committed = _repository.commit_terminal({.turn_id_                          = _turn.id_,
                                                  .expected_status_                  = _turn.status_,
                                                  .status_                           = status,
                                                  .expected_generation_              = _turn.generation_,
                                                  .expected_run_control_generation_  = _turn.run_control_generation_,
                                                  .expected_cancellation_generation_ = _turn.cancellation_generation_,
                                                  .accepted_response_sha256_         = std::nullopt,
                                                  .accepted_response_ref_            = std::nullopt,
                                                  .failure_class_                    = std::move(failure_class),
                                                  .completed_at_                     = utc_now()});
    if (!committed)
      return std::unexpected(std::string(committed.error().message()));
    _turn = std::move(*committed);
    return {};
  }

  auto complete(std::string_view activity_id, std::string_view result_json) -> std::expected<void, std::string> {
    auto committed = _repository.commit_terminal({
        .turn_id_                          = _turn.id_,
        .expected_status_                  = _turn.status_,
        .status_                           = store::agent_turn_status::response_complete,
        .expected_generation_              = _turn.generation_,
        .expected_run_control_generation_  = _turn.run_control_generation_,
        .expected_cancellation_generation_ = _turn.cancellation_generation_,
        .accepted_response_sha256_         = crypto::sha256_hex(result_json),
        .accepted_response_ref_            = std::format("activity-result:{}", activity_id),
        .failure_class_                    = std::nullopt,
        .completed_at_                     = utc_now(),
    });
    if (!committed)
      return std::unexpected(std::string(committed.error().message()));
    _turn = std::move(*committed);
    return {};
  }
};

auto failure_name(model::failure_class value) -> std::string_view {
  using enum model::failure_class;
  switch (value) {
  case authentication:
    return "authentication";
  case permission_denied:
    return "permission_denied";
  case rate_limited:
    return "rate_limited";
  case quota_exhausted:
    return "quota_exhausted";
  case unavailable:
    return "unavailable";
  case model_not_found:
    return "model_not_found";
  case context_exceeded:
    return "context_exceeded";
  case safety_refusal:
    return "safety_refusal";
  case invalid_request:
    return "invalid_request";
  case invalid_response:
    return "invalid_response";
  case transport:
    return "transport";
  case cancelled:
    return "cancelled";
  case deadline_exceeded:
    return "deadline_exceeded";
  }
  std::unreachable();
}

auto same_route_repair_allowed(std::string_view failure_class) noexcept -> bool {
  return failure_class == "multiple_tool_calls" || failure_class == "excess_tool_calls" ||
         failure_class == "duplicate_tool_call" || failure_class == "mixed_terminal_output" ||
         failure_class == "invalid_arguments" || failure_class == "invalid_continuation";
}

// Resolve a JSON pointer from any container that exposes at_pointer (document or value),
// then extract the value as T.  Returns not_found when the key is absent and wrong_type
// when the key exists but holds an incompatible type — exactly the two distinctions the
// callers need for optional-field handling.
template <typename T, typename JsonNode>
auto json_get(const JsonNode& node, std::string_view ptr) -> std::expected<T, etc::json::error> {
  auto v = node.at_pointer(ptr);
  if (!v)
    return std::unexpected(v.error());
  return v->template get<T>();
}

auto parse_chat_activity_input(std::string_view json, agent_definition_contract contract)
    -> std::expected<chat_activity_input, std::string> {
  auto doc_result = etc::json::document::parse(json);
  if (!doc_result || !doc_result->root().get_object())
    return std::unexpected("agent.run input must be a JSON object");
  const auto& doc      = *doc_result;
  auto        budget_v = doc.at_pointer("/budget");
  if (!budget_v || !budget_v->get_object())
    return std::unexpected("agent.run input violates the frozen daemon-owned contract");
  std::uint64_t    version{};
  std::string_view principal;
  std::string_view session;
  std::string_view turn;
  std::string_view context_kind;
  std::string_view profile;
  std::string_view response_key;
  std::uint64_t    attempts{};
  std::uint64_t    tokens{};
  std::uint64_t    tools{};
  std::uint64_t    duration{};
  std::uint64_t    turn_record_version{};
  // The generalized contracts (interactive_chat_v3, workflow_agent_v2) carry a durable
  // agent-turn record version; the earlier contracts must not present one at all.
  const auto generalized =
      contract == agent_definition_contract::interactive_chat_v3 || contract == agent_definition_contract::workflow_agent_v2;
  const auto expected_workflow_context =
      contract == agent_definition_contract::workflow_agent_v1 || contract == agent_definition_contract::workflow_agent_v2;
  const auto expected_profile  = contract == agent_definition_contract::workflow_agent_v2
                                     ? store::workflow_agent_run_model_profile
                                     : std::string_view{"interactive.chat.default"};
  const auto expected_attempts = expected_workflow_context ? 2U : 3U;
  const auto expected_tokens   = expected_workflow_context ? 4096U : 8192U;
  const auto expected_tools    = contract == agent_definition_contract::interactive_chat_v1 ? 0U
                                 : expected_workflow_context                                ? 1U
                                                                                            : 8U;
  const auto expected_duration = expected_workflow_context ? 60000U : 120000U;
  // Absent-vs-invalid tri-state helpers: a missing field (not_found) is tolerated
  // where the contract makes it optional; any other failure is a real error.
  const auto is_absent     = [](const auto& r) { return !r && r.error().code() == etc::json::error_code::not_found; };
  const auto is_real_error = [](const auto& r) { return !r && r.error().code() != etc::json::error_code::not_found; };
  // Optional fields whose absent/present distinction drives contract checks.
  auto kind_r         = json_get<std::string_view>(doc, "/context_kind");
  auto turn_r         = json_get<std::string_view>(doc, "/turn_id");
  auto response_r     = json_get<std::string_view>(doc, "/response_commit_key");
  auto authority_r    = doc.at_pointer("/routing_authority");
  auto duration_r     = json_get<std::uint64_t>(*budget_v, "/max_duration_ms");
  auto turn_version_r = json_get<std::uint64_t>(doc, "/agent_turn_record_version");
  if (kind_r)
    context_kind = *kind_r;
  if (turn_r)
    turn = *turn_r;
  if (response_r)
    response_key = *response_r;
  if (duration_r)
    duration = *duration_r;
  if (turn_version_r)
    turn_record_version = *turn_version_r;
  const auto workflow_context     = kind_r.has_value() && context_kind == "workflow_run";
  const auto retained_v1_duration = contract == agent_definition_contract::interactive_chat_v1 && is_absent(duration_r);
  // Required fields.
  auto version_r   = json_get<std::uint64_t>(doc, "/schema_version");
  auto principal_r = json_get<std::string_view>(doc, "/principal");
  auto session_r   = json_get<std::string_view>(doc, "/console_session_id");
  auto profile_r   = json_get<std::string_view>(doc, "/model_profile");
  auto snapshot_r  = doc.at_pointer("/routing_snapshot");
  auto tool_cap_r  = doc.at_pointer("/tool_capabilities");
  auto attempts_r  = json_get<std::uint64_t>(*budget_v, "/max_model_attempts");
  auto tokens_r    = json_get<std::uint64_t>(*budget_v, "/max_model_tokens");
  auto tools_r     = json_get<std::uint64_t>(*budget_v, "/max_tool_calls");
  if (version_r)
    version = *version_r;
  if (principal_r)
    principal = *principal_r;
  if (session_r)
    session = *session_r;
  if (profile_r)
    profile = *profile_r;
  if (attempts_r)
    attempts = *attempts_r;
  if (tokens_r)
    tokens = *tokens_r;
  if (tools_r)
    tools = *tools_r;
  if (is_real_error(kind_r) || workflow_context != expected_workflow_context || !version_r || version != 1U || !principal_r ||
      !session_r || !profile_r || !snapshot_r || !snapshot_r->get_array() || !tool_cap_r || !tool_cap_r->get_array() ||
      !attempts_r || !tokens_r || !tools_r || (!retained_v1_duration && !duration_r) || principal.empty() || session.empty() ||
      profile != expected_profile || attempts != expected_attempts || tokens != expected_tokens || tools != expected_tools ||
      (!retained_v1_duration && duration != expected_duration) ||
      (generalized ? (!turn_version_r || turn_record_version != 2U) : !is_absent(turn_version_r)) ||
      (!workflow_context && (!turn_r || !response_r || turn.empty() || response_key.empty())) ||
      (workflow_context && (!is_absent(turn_r) || !is_absent(response_r))))
    return std::unexpected("agent.run input violates the frozen daemon-owned contract");
  if (retained_v1_duration)
    duration = expected_duration;
  std::optional<chat_activity_input::routing_authority> parsed_authority;
  if (contract == agent_definition_contract::interactive_chat_v2 || contract == agent_definition_contract::interactive_chat_v3) {
    if (!authority_r || !authority_r->get_object())
      return std::unexpected("agent.run interactive routing authority is invalid");
    auto snapshot_id_r              = json_get<std::string_view>(*authority_r, "/snapshot_id");
    auto authority_turn_r           = json_get<std::string_view>(*authority_r, "/turn_id");
    auto route_generation_id_r      = json_get<std::string_view>(*authority_r, "/route_generation_id");
    auto routing_policy_version_r   = json_get<std::string_view>(*authority_r, "/routing_policy_version");
    auto candidate_set_digest_r     = json_get<std::string_view>(*authority_r, "/candidate_set_digest");
    auto registry_generation_r      = json_get<std::string_view>(*authority_r, "/registry_generation");
    auto qualification_version_r    = json_get<std::string_view>(*authority_r, "/qualification_version");
    auto qualification_set_digest_r = json_get<std::string_view>(*authority_r, "/qualification_set_digest");
    if (!snapshot_id_r || !authority_turn_r || !route_generation_id_r || !routing_policy_version_r || !candidate_set_digest_r ||
        !registry_generation_r || !qualification_version_r || !qualification_set_digest_r || snapshot_id_r->empty() ||
        *authority_turn_r != turn || route_generation_id_r->empty() || routing_policy_version_r->empty() ||
        candidate_set_digest_r->size() != 64U || registry_generation_r->empty() || qualification_version_r->empty() ||
        qualification_set_digest_r->size() != 64U)
      return std::unexpected("agent.run interactive routing authority is invalid");
    parsed_authority = chat_activity_input::routing_authority{
        .snapshot_id_              = std::string(*snapshot_id_r),
        .turn_id_                  = std::string(*authority_turn_r),
        .route_generation_id_      = std::string(*route_generation_id_r),
        .routing_policy_version_   = std::string(*routing_policy_version_r),
        .candidate_set_digest_     = std::string(*candidate_set_digest_r),
        .registry_generation_      = std::string(*registry_generation_r),
        .qualification_version_    = std::string(*qualification_version_r),
        .qualification_set_digest_ = std::string(*qualification_set_digest_r),
    };
  } else if (!is_absent(authority_r)) {
    return std::unexpected("agent.run routing authority is reserved for admitted interactive v2 turns");
  }
  auto capabilities = *tool_cap_r->get_array();
  if (tools == 0U) {
    if (capabilities.begin() != capabilities.end())
      return std::unexpected("zero-tool agent.run input cannot grant a tool capability");
  } else {
    auto iterator = capabilities.begin();
    if (iterator == capabilities.end())
      return std::unexpected("tool-enabled agent.run input must grant only filesystem.workspace.read");
    auto capability_r = (*iterator).get<std::string_view>();
    if (!capability_r || *capability_r != store::workspace_read_file_capability || ++iterator != capabilities.end())
      return std::unexpected("tool-enabled agent.run input must grant only filesystem.workspace.read");
  }
  std::vector<service::chat_model_route> routes;
  for (const auto route_v : *snapshot_r->get_array()) {
    if (!route_v.get_object())
      return std::unexpected("agent.run routing snapshot is invalid");
    std::string_view qualified_generation_id;
    std::uint64_t    qualified_route_ordinal{};
    std::string_view registry_entry_id;
    std::string_view provider;
    std::string_view model;
    std::string_view endpoint_adapter;
    std::string_view registry_entry_version;
    std::string_view registry_generation;
    std::string_view discovery_snapshot_id;
    std::string_view qualification_version;
    std::string_view qualification_hash;
    std::string_view qualification_set_digest;
    auto             qual_gen_r  = json_get<std::string_view>(route_v, "/qualified_generation_id");
    auto             qual_ord_r  = json_get<std::uint64_t>(route_v, "/qualified_route_ordinal");
    auto             reg_entry_r = json_get<std::string_view>(route_v, "/registry_entry_id");
    auto             provider_r  = json_get<std::string_view>(route_v, "/provider");
    auto             model_r     = json_get<std::string_view>(route_v, "/model");
    auto             endpoint_r  = json_get<std::string_view>(route_v, "/endpoint_adapter");
    auto             rev_r       = json_get<std::string_view>(route_v, "/registry_entry_version");
    auto             rg_r        = json_get<std::string_view>(route_v, "/registry_generation");
    auto             snap_r      = json_get<std::string_view>(route_v, "/discovery_snapshot_id");
    auto             qv_r        = json_get<std::string_view>(route_v, "/qualification_version");
    auto             qh_r        = json_get<std::string_view>(route_v, "/qualification_hash");
    auto             qsd_r       = json_get<std::string_view>(route_v, "/qualification_set_digest");
    // The frozen-candidate identity travels with interactive v2 and both generalized
    // contracts; earlier contracts must not present it.
    const auto requires_frozen_candidate = contract == agent_definition_contract::interactive_chat_v2 ||
                                           contract == agent_definition_contract::interactive_chat_v3 ||
                                           contract == agent_definition_contract::workflow_agent_v2;
    if (qual_gen_r)
      qualified_generation_id = *qual_gen_r;
    if (qual_ord_r)
      qualified_route_ordinal = *qual_ord_r;
    if (reg_entry_r)
      registry_entry_id = *reg_entry_r;
    if (provider_r)
      provider = *provider_r;
    if (model_r)
      model = *model_r;
    if (endpoint_r)
      endpoint_adapter = *endpoint_r;
    if (rev_r)
      registry_entry_version = *rev_r;
    if (rg_r)
      registry_generation = *rg_r;
    if (snap_r)
      discovery_snapshot_id = *snap_r;
    if (qv_r)
      qualification_version = *qv_r;
    if (qh_r)
      qualification_hash = *qh_r;
    if (qsd_r)
      qualification_set_digest = *qsd_r;
    if (!provider_r || !model_r || !endpoint_r || !rev_r || !rg_r || !snap_r || !qv_r || !qh_r || !qsd_r || provider.empty() ||
        model.empty() || !compiled_model_adapter(endpoint_adapter) || registry_entry_version.empty() ||
        registry_generation.empty() || discovery_snapshot_id.empty() || qualification_version.empty() ||
        qualification_hash.size() != 64U || qualification_set_digest.size() != 64U ||
        (requires_frozen_candidate && (!qual_gen_r || !qual_ord_r || !reg_entry_r || qualified_generation_id.empty() ||
                                       qualified_route_ordinal == 0U || registry_entry_id.empty())) ||
        (!requires_frozen_candidate && (is_real_error(qual_gen_r) || is_real_error(qual_ord_r) || is_real_error(reg_entry_r))))
      return std::unexpected("agent.run routing snapshot is invalid");
    routes.push_back({.qualified_generation_id_      = std::string(qualified_generation_id),
                      .qualified_route_ordinal_      = static_cast<std::size_t>(qualified_route_ordinal),
                      .registry_entry_id_            = std::string(registry_entry_id),
                      .provider_                     = std::string(provider),
                      .model_                        = std::string(model),
                      .endpoint_adapter_             = std::string(endpoint_adapter),
                      .registry_entry_version_       = std::string(registry_entry_version),
                      .registry_generation_          = std::string(registry_generation),
                      .discovery_snapshot_id_        = std::string(discovery_snapshot_id),
                      .qualification_version_        = std::string(qualification_version),
                      .qualification_hash_           = std::string(qualification_hash),
                      .qualification_set_digest_     = std::string(qualification_set_digest),
                      .turn_routing_snapshot_id_     = std::nullopt,
                      .turn_route_candidate_ordinal_ = std::nullopt});
  }
  auto identities = routes;
  std::ranges::sort(identities, {}, [](const auto& route) { return std::tie(route.provider_, route.model_); });
  if (routes.empty() || std::ranges::adjacent_find(identities, {}, [](const auto& route) {
                          return std::tie(route.provider_, route.model_);
                        }) != identities.end()) {
    return std::unexpected("agent.run routing snapshot is empty or contains duplicate identities");
  }
  return chat_activity_input{.principal_           = std::string(principal),
                             .console_session_id_  = std::string(session),
                             .context_kind_        = workflow_context ? store::agent_context_kind::workflow_run
                                                                      : store::agent_context_kind::interactive_turn,
                             .turn_id_             = workflow_context ? std::nullopt : std::optional<std::string>(turn),
                             .model_profile_       = std::string(profile),
                             .response_commit_key_ = workflow_context ? std::nullopt : std::optional<std::string>(response_key),
                             .maximum_attempts_    = static_cast<std::size_t>(attempts),
                             .maximum_tokens_      = static_cast<std::size_t>(tokens),
                             .maximum_tool_calls_  = static_cast<std::size_t>(tools),
                             .maximum_duration_    = std::chrono::milliseconds(duration),
                             .routing_authority_   = std::move(parsed_authority),
                             .routes_              = std::move(routes),
                             .generalized_         = generalized};
}

auto parse_durable_workspace_read(std::string_view json) -> std::expected<workspace_read_request, std::string> {
  auto doc_result = etc::json::document::parse(json);
  if (!doc_result || !doc_result->root().get_object())
    return std::unexpected("durable_tool_arguments_invalid");
  const auto& doc      = *doc_result;
  auto        path_r   = json_get<std::string_view>(doc, "/path");
  auto        offset_r = json_get<std::uint64_t>(doc, "/offset");
  if (!path_r || !offset_r)
    return std::unexpected("durable_tool_arguments_invalid");
  std::optional<std::uint64_t> length;
  auto                         length_r = json_get<std::uint64_t>(doc, "/length");
  if (length_r)
    length = *length_r;
  else if (length_r.error().code() != etc::json::error_code::not_found)
    return std::unexpected("durable_tool_arguments_invalid");
  return workspace_read_request{.path_ = std::string(*path_r), .offset_ = *offset_r, .length_ = length};
}

auto fetch_model(http::client& client, const model_http_fetch& scripted_fetch, std::string url,
                 std::optional<std::string> api_key, std::string request_id, std::string body, std::chrono::milliseconds timeout,
                 std::optional<std::expected<http::response, http::error>>& outcome) -> async::task<void> {
  std::vector<http::header> headers{{.name_ = "Content-Type", .value_ = "application/json"},
                                    {.name_ = "X-Request-ID", .value_ = std::move(request_id)}};
  if (api_key && !api_key->empty())
    headers.push_back({.name_ = "Authorization", .value_ = std::format("Bearer {}", *api_key)});
  auto request =
      http::request{.method_  = http::method::post,
                    .url_     = std::format("{}/chat/completions", url.ends_with('/') ? url.substr(0, url.size() - 1U) : url),
                    .headers_ = std::move(headers),
                    .body_    = std::move(body),
                    .timeout_ = timeout,
                    .max_response_bytes_ = 4U * 1024U * 1024U,
                    .max_header_bytes_   = 64U * 1024U};
  outcome = scripted_fetch ? co_await scripted_fetch(client, std::move(request)) : co_await client.fetch(std::move(request));
}

auto decode_model_response(std::string_view body) -> std::expected<model::openai_chat::response, std::string> {
  http::sse::parser           framing;
  model::openai_chat::decoder decoder;
  auto                        events = framing.push(body);
  if (!events)
    return std::unexpected("invalid_sse");
  auto trailing = framing.finish();
  if (!trailing)
    return std::unexpected("invalid_sse");
  events->insert(events->end(), std::make_move_iterator(trailing->begin()), std::make_move_iterator(trailing->end()));
  for (const auto& event : *events) {
    if (auto accepted = decoder.push(event); !accepted)
      return std::unexpected("invalid_model_stream");
  }
  auto result = decoder.finish();
  if (!result)
    return std::unexpected("incomplete_model_stream");
  return std::move(*result);
}

auto fake_workflow(workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
  co_await async::reschedule();
  std::vector<workflow::activity_command> replayed_commands;
  if (context.definition_.source_ == "fake.echo(input)") {
    auto command = workflow::activity_command{
        .command_key_                = "fake.echo",
        .activity_type_              = "fake.echo",
        .effect_                     = store::activity_effect::pure,
        .idempotency_key_            = std::nullopt,
        .reconciliation_policy_json_ = "{}",
        .late_result_policy_json_    = "{}",
        .input_json_                 = context.run_.input_json_,
        .input_sha256_               = std::string(64, 'f'),
        .retry_policy_json_          = R"json({"max_attempts":1})json",
        .timeout_at_                 = std::nullopt,
    };
    const auto completed = std::ranges::find_if(context.history_, [](const store::workflow_event& event) {
      return event.event_type_ == "activity.completed" && event.command_key_ == "fake.echo";
    });
    if (completed == context.history_.end()) {
      co_return workflow::evaluation_result{
          .status_            = workflow::evaluation_status::schedule_activity,
          .result_json_       = std::nullopt,
          .error_json_        = std::nullopt,
          .replayed_commands_ = {},
          .activity_          = std::move(command),
      };
    }
    replayed_commands.push_back(std::move(command));
  }
  co_return workflow::evaluation_result{
      .status_            = workflow::evaluation_status::completed,
      .result_json_       = context.run_.input_json_,
      .error_json_        = std::nullopt,
      .replayed_commands_ = std::move(replayed_commands),
      .activity_          = std::nullopt,
  };
}

auto discover_models(http::client& client, std::string url, std::optional<std::string> api_key,
                     std::optional<std::expected<http::response, http::error>>& outcome) -> async::task<void> {
  std::vector<http::header> headers;
  if (api_key && !api_key->empty()) {
    headers.push_back(http::header{.name_ = "Authorization", .value_ = std::format("Bearer {}", *api_key)});
  }
  outcome = co_await client.fetch(http::request{
      .method_  = http::method::get,
      .url_     = std::format("{}/models", url.ends_with('/') ? url.substr(0, url.size() - 1U) : url),
      .headers_ = std::move(headers),
      .body_    = "",
  });
}

auto throw_model_child() -> async::task<void> {
  co_await async::reschedule();
  throw std::runtime_error("injected model child exception");
}

auto omit_model_child_outcome() -> async::task<void> {
  co_await async::reschedule();
  co_return;
}

auto execute_agent_run(activity::activity_context context, const std::shared_ptr<database_connection_factory>& database_factory,
                       service::console_engine& consoles, http::client* client, async::io_executor* io_executor,
                       workspace_read_runtime* workspace_reads, std::optional<std::string> base_url,
                       std::optional<std::string> api_key, engine_model_child_fault fault, const model_http_fetch& scripted_fetch,
                       const tool_turn_fault_hook& tool_fault, const agent_turn_clock& configured_clock,
                       const store::workspace_read_tool_limits& configured_tool_limits, crypto::uuid_v7_source& identifiers)
    -> async::task<activity::execution_result> {
  co_await async::reschedule();
  const auto cancellation = context.cancellation_;
  if (!database_factory)
    co_return agent_failure("store_unavailable", "agent store factory is unavailable");
  auto database = database_factory->open();
  if (!database)
    co_return agent_failure("store_unavailable", std::string(database.error().message()));
  store::console_repository       repository(*database);
  store::tool_registry_repository tools(*database);
  auto                            execution = repository.inspect_agent_execution(context.claim_.activity_.id_);
  if (!execution || !*execution)
    co_return agent_failure("lineage_unavailable",
                            execution ? "agent execution lineage is unavailable" : std::string(execution.error().message()));
  auto contract = owning_agent_contract(**execution);
  if (!contract)
    co_return agent_failure("lineage_unavailable", contract.error());
  auto input = parse_chat_activity_input(context.claim_.activity_.input_json_, *contract);
  if (!input)
    co_return agent_failure("invalid_agent_input", input.error());
  const auto monotonic_now = configured_clock ? configured_clock : [] { return std::chrono::steady_clock::now(); };
  const auto loop_deadline = monotonic_now() + input->maximum_duration_;
  std::optional<store::timestamp> durable_deadline;
  const auto                      duration_exceeded = [&] {
    return monotonic_now() >= loop_deadline || (durable_deadline && utc_now() >= *durable_deadline);
  };
  const auto remaining_duration = [&]() -> std::optional<std::chrono::milliseconds> {
    const auto now = monotonic_now();
    if (now >= loop_deadline || (durable_deadline && utc_now() >= *durable_deadline))
      return std::nullopt;
    auto remaining = std::chrono::ceil<std::chrono::milliseconds>(loop_deadline - now);
    if (durable_deadline)
      remaining = std::min(remaining, std::chrono::ceil<std::chrono::milliseconds>(*durable_deadline - utc_now()));
    return remaining;
  };
  auto routes              = input->routes_;
  auto cross_identity_auto = *contract == agent_definition_contract::workflow_agent_v2;
  if (input->context_kind_ == store::agent_context_kind::interactive_turn) {
    store::model_registry_repository models(*database);
    auto                             frozen = models.turn_routing_snapshot(*input->turn_id_);
    if (!frozen)
      co_return agent_failure("turn_routing_snapshot_unavailable", std::string(frozen.error().message()));
    if (!*frozen) {
      if (*contract != agent_definition_contract::interactive_chat_v1)
        co_return agent_failure("turn_routing_snapshot_unavailable", "interactive turn has no frozen routing snapshot");
      cross_identity_auto = true;
    } else {
      if ((*contract != agent_definition_contract::interactive_chat_v2 &&
           *contract != agent_definition_contract::interactive_chat_v3) ||
          !input->routing_authority_)
        co_return agent_failure("turn_routing_snapshot_mismatch", "interactive routing authority is incomplete");
      const auto& authority = *input->routing_authority_;
      if (authority.snapshot_id_ != (**frozen).id_ || authority.turn_id_ != (**frozen).turn_id_ ||
          authority.turn_id_ != *input->turn_id_ || authority.route_generation_id_ != (**frozen).route_generation_id_ ||
          authority.routing_policy_version_ != (**frozen).routing_policy_version_ ||
          authority.candidate_set_digest_ != (**frozen).candidate_set_digest_ ||
          (**frozen).candidate_set_digest_ != store::console_turn_route_candidate_set_digest((**frozen).candidates_) ||
          (**frozen).candidates_.size() != routes.size())
        co_return agent_failure("turn_routing_snapshot_mismatch", "workflow input and frozen candidate counts disagree");
      auto generation = models.generation_for_snapshot((**frozen).candidates_.front().discovery_snapshot_id_);
      if (!generation)
        co_return agent_failure("turn_routing_snapshot_unavailable", std::string(generation.error().message()));
      if (!*generation || (**generation).id_ != authority.route_generation_id_ ||
          (**generation).registry_generation_ != authority.registry_generation_ ||
          (**generation).qualification_version_ != authority.qualification_version_ ||
          (**generation).qualification_set_digest_ != authority.qualification_set_digest_)
        co_return agent_failure("turn_routing_snapshot_mismatch", "workflow input disagrees with frozen generation authority");
      cross_identity_auto = (**frozen).selection_mode_ == store::console_model_selection_mode::automatic;
      for (std::size_t index = 0; index < routes.size(); ++index) {
        const auto& candidate = (**frozen).candidates_[index];
        auto&       route     = routes[index];
        if (candidate.ordinal_ != index + 1U || candidate.qualified_generation_id_ != route.qualified_generation_id_ ||
            candidate.qualified_route_ordinal_ != route.qualified_route_ordinal_ ||
            candidate.registry_entry_id_ != route.registry_entry_id_ || candidate.provider_ != route.provider_ ||
            candidate.model_ != route.model_ || candidate.endpoint_adapter_ != route.endpoint_adapter_ ||
            candidate.registry_entry_version_ != route.registry_entry_version_ ||
            candidate.registry_generation_ != route.registry_generation_ ||
            candidate.discovery_snapshot_id_ != route.discovery_snapshot_id_ ||
            candidate.qualification_hash_ != route.qualification_hash_ ||
            route.qualification_version_ != authority.qualification_version_ ||
            route.qualification_set_digest_ != authority.qualification_set_digest_ ||
            route.registry_generation_ != authority.registry_generation_ ||
            route.discovery_snapshot_id_ != (**generation).snapshot_id_)
          co_return agent_failure("turn_routing_snapshot_mismatch", "workflow input disagrees with frozen candidate provenance");
        route.turn_routing_snapshot_id_     = (**frozen).id_;
        route.turn_route_candidate_ordinal_ = candidate.ordinal_;
      }
    }
  }

  auto prepared = consoles.prepare_agent_run_context(
      {.id_ = input->principal_},
      {.console_session_id_ = input->console_session_id_,
       .workflow_context_   = input->context_kind_ == store::agent_context_kind::workflow_run,
       .turn_id_            = input->turn_id_,
       .activity_id_        = context.claim_.activity_.id_,
       .model_profile_      = input->model_profile_,
       .limits_ = {.maximum_entries_ = 64U, .maximum_bytes_ = 256U * 1024U, .maximum_tokens_ = input->maximum_tokens_}});
  if (!prepared)
    co_return agent_failure("prompt_compilation_failed", std::string(prepared.error().message()));

  auto definition = tools.definition(store::workspace_read_file_definition_id);
  if (!definition || !*definition)
    co_return agent_failure("tool_definition_unavailable", definition ? "compiled workspace-read definition is unavailable"
                                                                      : std::string(definition.error().message()));
  store::agent_session             session;
  store::agent_tool_snapshot       snapshot;
  std::optional<store::agent_turn> generalized_turn = (**execution).generalized_turn_;
  if ((**execution).session_) {
    session = *(**execution).session_;
    if (session.context_snapshot_id_ != prepared->snapshot_id_)
      co_return agent_failure("context_snapshot_lineage_changed");
    auto loaded = tools.snapshot_for_session(session.id_);
    if (!loaded || !*loaded)
      co_return agent_failure("tool_snapshot_unavailable",
                              loaded ? "agent session has no immutable tool snapshot" : std::string(loaded.error().message()));
    snapshot = std::move(**loaded);
  } else {
    const auto                                                 admitted_at = utc_now();
    const auto                                                 session_id  = identifiers();
    std::optional<store::new_generalized_agent_turn_admission> generalized_admission;
    if (input->generalized_) {
      const auto fallback_count = cross_identity_auto && routes.size() > 1U ? routes.size() - 1U : 0U;
      const auto budget_json    = std::format(
          R"json({{"maximum_attempts":{},"maximum_fallbacks":{},"maximum_tokens":{},"maximum_tool_calls":{},"maximum_wall_time_ms":{}}})json",
          input->maximum_attempts_, fallback_count, input->maximum_tokens_, input->maximum_tool_calls_,
          input->maximum_duration_.count());
      const auto mode       = input->context_kind_ == store::agent_context_kind::workflow_run ? std::string_view{"workflow"}
                              : cross_identity_auto                                           ? std::string_view{"automatic"}
                                                                                              : std::string_view{"pinned"};
      generalized_admission = store::new_generalized_agent_turn_admission{
          .turn_id_               = identifiers(),
          .initial_checkpoint_id_ = identifiers(),
          .console_turn_id_       = input->turn_id_,
          .routing_authority_json_ =
              generalized_routing_authority_json(routes, input->model_profile_, mode, input->routing_authority_),
          .budget_json_   = budget_json,
          .budget_sha256_ = crypto::sha256_hex(budget_json),
          .deadline_at_   = admitted_at + input->maximum_duration_,
      };
    }
    auto admitted = repository.admit_agent_session({
        .session_          = {.id_                     = session_id,
                              .activity_id_            = context.claim_.activity_.id_,
                              .context_snapshot_id_    = prepared->snapshot_id_,
                              .model_profile_          = input->model_profile_,
                              .maximum_model_attempts_ = input->maximum_attempts_,
                              .maximum_model_tokens_   = input->maximum_tokens_,
                              .started_at_             = admitted_at},
        .principal_        = input->principal_,
        .tool_snapshot_id_ = identifiers(),
        .tool_limits_      = configured_tool_limits,
        .generalized_turn_ = std::move(generalized_admission),
    });
    if (!admitted)
      co_return agent_failure("agent_tool_admission_failed", std::string(admitted.error().message()));
    session          = std::move(admitted->session_);
    snapshot         = std::move(admitted->tool_snapshot_);
    generalized_turn = std::move(admitted->generalized_turn_);
    execution        = repository.inspect_agent_execution(context.claim_.activity_.id_);
    if (!execution || !*execution)
      co_return agent_failure("lineage_unavailable", "agent session lineage cannot be reloaded");
  }

  std::optional<generalized_turn_supervisor> turn_supervisor;
  if (input->generalized_) {
    if (!generalized_turn)
      co_return agent_failure("agent_turn_unavailable", "generalized interactive execution has no durable turn");
    turn_supervisor.emplace(*database, *generalized_turn);
    durable_deadline = turn_supervisor->turn().deadline_at_;
    if (turn_supervisor->turn().status_ == store::agent_turn_status::prepared) {
      if (auto pending = turn_supervisor->transition(store::agent_turn_status::model_pending); !pending)
        co_return agent_failure("agent_turn_transition_failed", pending.error());
    }
    generalized_turn = turn_supervisor->turn();
    if (input->context_kind_ == store::agent_context_kind::workflow_run) {
      for (std::size_t index = 0; index < routes.size(); ++index) {
        routes[index].turn_routing_snapshot_id_     = generalized_turn->id_;
        routes[index].turn_route_candidate_ordinal_ = index + 1U;
      }
    }
  }

  const auto finish_terminal = [&](store::agent_turn_status turn_status, store::agent_session_status session_status,
                                   std::string code, std::string message = "agent.run failed") {
    if (turn_supervisor) {
      if (auto terminal = turn_supervisor->terminal(turn_status, code); !terminal)
        return agent_failure("agent_turn_terminal_commit_failed", terminal.error());
      generalized_turn = turn_supervisor->turn();
    }
    auto finished = repository.finish_agent_session(session.id_, session_status, code, utc_now());
    if (!finished)
      return agent_failure("agent_session_finish_failed", std::string(finished.error().message()));
    return agent_failure(std::move(code), std::move(message));
  };
  const auto fail = [&](std::string code, std::string message = "agent.run failed") {
    return finish_terminal(store::agent_turn_status::failed, store::agent_session_status::failed, std::move(code),
                           std::move(message));
  };
  const auto cancel = [&] {
    return finish_terminal(store::agent_turn_status::cancelled, store::agent_session_status::cancelled, "cancelled");
  };
  const auto deadline = [&] {
    return finish_terminal(store::agent_turn_status::deadline_exceeded, store::agent_session_status::failed,
                           "agent_duration_budget_exceeded");
  };
  const auto ambiguous = [&] {
    return finish_terminal(store::agent_turn_status::response_ambiguous, store::agent_session_status::failed,
                           "ambiguous_external_effect");
  };

  if (turn_supervisor && turn_supervisor->turn().status_ != store::agent_turn_status::prepared &&
      turn_supervisor->turn().status_ != store::agent_turn_status::model_pending &&
      turn_supervisor->turn().status_ != store::agent_turn_status::model_streaming &&
      turn_supervisor->turn().status_ != store::agent_turn_status::tool_calls_pending &&
      turn_supervisor->turn().status_ != store::agent_turn_status::tool_results_recorded &&
      turn_supervisor->turn().status_ != store::agent_turn_status::response_complete) {
    const auto code     = turn_supervisor->turn().failure_class_.value_or("agent_turn_terminal");
    const auto status   = turn_supervisor->turn().status_ == store::agent_turn_status::cancelled
                              ? store::agent_session_status::cancelled
                              : store::agent_session_status::failed;
    auto       finished = repository.finish_agent_session(session.id_, status, code, utc_now());
    if (!finished)
      co_return agent_failure("agent_session_finish_failed", std::string(finished.error().message()));
    co_return agent_failure(code);
  }

  auto exact_checkpoint = [&]() -> std::optional<std::string> { return (**execution).activity_result_json_; };
  if (session.status_ == store::agent_session_status::completed) {
    if (auto checkpoint = exact_checkpoint()) {
      if (turn_supervisor && turn_supervisor->turn().status_ != store::agent_turn_status::response_complete) {
        if (auto completed = turn_supervisor->complete(context.claim_.activity_.id_, *checkpoint); !completed)
          co_return agent_failure("agent_turn_terminal_commit_failed", completed.error());
      }
      co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                           .result_json_   = std::move(checkpoint),
                                           .error_class_   = {},
                                           .error_message_ = {},
                                           .error_json_    = std::nullopt,
                                           .retry_after_   = std::nullopt};
    }
    co_return agent_failure("completed_result_missing");
  }
  if (session.status_ == store::agent_session_status::failed || session.status_ == store::agent_session_status::cancelled)
    co_return agent_failure(session.terminal_code_.value_or("agent_session_terminal"));

  auto                                       attempts = (**execution).model_attempts_;
  std::optional<store::frozen_model_attempt> recovered_frozen_attempt;
  if (!attempts.empty() && attempts.back().attempt_.status_ == store::model_attempt_status::running) {
    const auto& running = attempts.back().attempt_;
    if (turn_supervisor) {
      store::agent_turn_repository turns(*database);
      auto                         aggregate = turns.inspect(input->principal_, turn_supervisor->turn().id_);
      if (!aggregate || !*aggregate)
        co_return agent_failure("agent_turn_recovery_failed", aggregate ? "generalized turn authority is unavailable"
                                                                        : std::string(aggregate.error().message()));
      turn_supervisor->replace((**aggregate).turn_);
      generalized_turn = turn_supervisor->turn();
      const auto frozen =
          std::ranges::find((**aggregate).attempts_, running.id_, [](const auto& attempt) { return attempt.attempt_.id_; });
      if (frozen == (**aggregate).attempts_.end())
        co_return fail("agent_turn_recovery_failed", "running attempt lacks frozen adapter authority");
      if (frozen->dispatch_authority_ == store::model_attempt_dispatch_authority::pending) {
        if (turn_supervisor->turn().status_ != store::agent_turn_status::model_pending)
          co_return fail("agent_turn_recovery_failed", "undispatched frozen attempt is not at the pending boundary");
        recovered_frozen_attempt = *frozen;
      } else {
        if (turn_supervisor->turn().status_ == store::agent_turn_status::model_pending) {
          if (auto streaming = turn_supervisor->transition(store::agent_turn_status::model_streaming); !streaming)
            co_return agent_failure("agent_turn_recovery_failed", streaming.error());
          generalized_turn = turn_supervisor->turn();
        } else if (turn_supervisor->turn().status_ != store::agent_turn_status::model_streaming) {
          co_return fail("agent_turn_recovery_failed", "dispatched frozen attempt has inconsistent turn state");
        }
      }
    }
    if (!recovered_frozen_attempt) {
      const auto now       = utc_now();
      const auto effect_id = identifiers();
      auto       finished_ambiguous =
          repository.finish_model_attempt({.effect_ = {.id_                  = effect_id,
                                                       .attempt_id_          = running.id_,
                                                       .ordinal_             = 2U,
                                                       .kind_                = store::model_effect_kind::response_ambiguous,
                                                       .provider_request_id_ = running.provider_request_id_,
                                                       .content_sha256_      = std::nullopt,
                                                       .finish_reason_       = std::nullopt,
                                                       .failure_class_       = "daemon_restart_after_dispatch",
                                                       .created_at_          = now},
                                           .usage_  = {.id_            = identifiers(),
                                                       .attempt_id_    = running.id_,
                                                       .effect_id_     = effect_id,
                                                       .input_tokens_  = 0U,
                                                       .output_tokens_ = 0U,
                                                       .cached_tokens_ = 0U,
                                                       .latency_ms_    = 0U,
                                                       .created_at_    = now}});
      if (!finished_ambiguous)
        co_return agent_failure("ambiguous_reconciliation_failed", std::string(finished_ambiguous.error().message()));
      co_return ambiguous();
    }
  }

  if (!attempts.empty() && attempts.back().attempt_.status_ == store::model_attempt_status::ambiguous) {
    co_return ambiguous();
  }

  if (auto checkpoint = exact_checkpoint()) {
    if (turn_supervisor && turn_supervisor->turn().status_ != store::agent_turn_status::response_complete) {
      if (auto committed = turn_supervisor->complete(context.claim_.activity_.id_, *checkpoint); !committed)
        co_return agent_failure("agent_turn_terminal_commit_failed", committed.error());
    }
    auto finished = repository.finish_agent_session(session.id_, store::agent_session_status::completed, std::nullopt, utc_now());
    if (!finished)
      co_return agent_failure("agent_session_finish_failed", std::string(finished.error().message()));
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = std::move(checkpoint),
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = std::nullopt,
                                         .retry_after_   = std::nullopt};
  }

  store::tool_call_repository tool_calls(*database);
  auto                        loaded_calls = tool_calls.for_session(session.id_);
  if (!loaded_calls)
    co_return fail("tool_history_unavailable", std::string(loaded_calls.error().message()));
  auto durable_calls = std::move(*loaded_calls);
  // Fixed-shape body; the writer's sticky error is unreachable.
  const auto tool_error_json = [](std::string_view classification) {
    etc::json::writer out;
    out.begin_object();
    out.key("error");
    out.begin_object();
    out.key("class").value(classification);
    out.end_object();
    out.end_object();
    return out.finish().value_or(std::string{});
  };
  auto dispatch_tool = [&](store::tool_call call) -> async::task<std::expected<store::tool_call, std::string>> {
    if (call.status_ == store::tool_call_status::succeeded || call.status_ == store::tool_call_status::failed)
      co_return call;
    if (call.status_ == store::tool_call_status::dispatched)
      co_return std::unexpected(std::string{"ambiguous_tool_dispatch"});
    if (cancellation.stop_requested()) {
      auto failed = tool_calls.fail(call.id_, std::nullopt, call.generation_, tool_error_json("cancelled"),
                                    store::tool_call_attempt_outcome::cancelled, "cancelled", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (duration_exceeded()) {
      auto failed = tool_calls.fail(call.id_, std::nullopt, call.generation_, tool_error_json("agent_duration_budget_exceeded"),
                                    store::tool_call_attempt_outcome::failed, "agent_duration_budget_exceeded", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (call.status_ == store::tool_call_status::accepted) {
      auto pending = tool_calls.mark_pending(call.id_, call.generation_);
      if (!pending)
        co_return std::unexpected(std::string(pending.error().message()));
      call = std::move(*pending);
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_pending_transition);
    }
    if (cancellation.stop_requested()) {
      auto failed = tool_calls.fail(call.id_, std::nullopt, call.generation_, tool_error_json("cancelled"),
                                    store::tool_call_attempt_outcome::cancelled, "cancelled", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (duration_exceeded()) {
      auto failed = tool_calls.fail(call.id_, std::nullopt, call.generation_, tool_error_json("agent_duration_budget_exceeded"),
                                    store::tool_call_attempt_outcome::failed, "agent_duration_budget_exceeded", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (!workspace_reads)
      co_return std::unexpected(std::string{"workspace_read_runtime_unavailable"});
    const auto attempt_id = identifiers();
    auto       attempt    = tool_calls.record_dispatch({.id_                     = attempt_id,
                                                        .tool_call_id_           = call.id_,
                                                        .expected_generation_    = call.generation_,
                                                        .worker_id_              = "centuriond-workspace-read",
                                                        .evidence_json_          = "{}",
                                                        .dispatch_evidence_json_ = "{}",
                                                        .started_at_             = utc_now()});
    if (!attempt && attempt.error().code() == store::error_code::invalid_state) {
      auto failed = tool_calls.fail(call.id_, std::nullopt, call.generation_, tool_error_json("workspace_authority_changed"),
                                    store::tool_call_attempt_outcome::failed, "workspace_authority_changed", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (!attempt)
      co_return std::unexpected(std::string(attempt.error().message()));
    if (tool_fault)
      tool_fault(tool_turn_fault_point::after_dispatch_transition);
    if (cancellation.stop_requested()) {
      auto fenced = tool_calls.fence_generation(call.id_, call.generation_, utc_now());
      if (!fenced)
        co_return std::unexpected(std::string(fenced.error().message()));
      auto failed = tool_calls.fail(call.id_, std::nullopt, fenced->generation_, tool_error_json("cancelled"),
                                    store::tool_call_attempt_outcome::cancelled, "cancelled", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    if (duration_exceeded()) {
      auto failed = tool_calls.fail(call.id_, attempt_id, call.generation_, tool_error_json("agent_duration_budget_exceeded"),
                                    store::tool_call_attempt_outcome::failed, "agent_duration_budget_exceeded", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    store::workspace_repository workspaces(*database);
    auto                        authorized = workspaces.get(input->principal_, call.workspace_id_);
    if (!authorized || !*authorized || (**authorized).revision_ != call.workspace_revision_ ||
        (**authorized).status_ != store::workspace_status::active) {
      auto failed = tool_calls.fail(call.id_, attempt_id, call.generation_, tool_error_json("workspace_unavailable"),
                                    store::tool_call_attempt_outcome::failed, "workspace_unavailable", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    auto reader = workspace_file_reader::open_root((**authorized).canonical_daemon_path_);
    if (!reader) {
      const auto classification = workspace_read_failure_name(reader.error().classification_);
      auto       failed         = tool_calls.fail(call.id_, attempt_id, call.generation_, tool_error_json(classification),
                                                  store::tool_call_attempt_outcome::failed, classification, utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    auto read = parse_durable_workspace_read(call.arguments_json_);
    if (!read)
      co_return std::unexpected(read.error());
    const auto remaining = remaining_duration();
    if (!remaining) {
      auto failed = tool_calls.fail(call.id_, attempt_id, call.generation_, tool_error_json("agent_duration_budget_exceeded"),
                                    store::tool_call_attempt_outcome::failed, "agent_duration_budget_exceeded", utc_now());
      if (!failed)
        co_return std::unexpected(std::string(failed.error().message()));
      co_return *failed;
    }
    auto read_limits           = snapshot.limits_;
    read_limits.read_deadline_ = std::min(read_limits.read_deadline_, *remaining);
    auto fence                 = std::make_shared<workspace_read_fence>(attempt_id, call.generation_);
    auto result = co_await workspace_reads->execute({.logical_call_id_ = call.id_,
                                                     .attempt_id_      = attempt_id,
                                                     .workspace_id_    = call.workspace_id_,
                                                     .generation_      = call.generation_,
                                                     .reader_ = std::make_shared<const workspace_file_reader>(std::move(*reader)),
                                                     .read_   = std::move(*read),
                                                     .limits_ = read_limits,
                                                     .fence_  = std::move(fence)});
    if (tool_fault)
      tool_fault(tool_turn_fault_point::after_filesystem_result_received);
    if (cancellation.stop_requested() && result.status_ == workspace_read_execution_status::succeeded)
      result.status_ = workspace_read_execution_status::cancelled;
    else if (duration_exceeded() && result.status_ == workspace_read_execution_status::succeeded)
      result.status_ = workspace_read_execution_status::deadline_exceeded;
    if (result.status_ == workspace_read_execution_status::succeeded && result.result_) {
      auto succeeded = tool_calls.succeed(call.id_, attempt_id, call.generation_, result.result_->canonical_json_, utc_now());
      if (!succeeded)
        co_return std::unexpected(std::string(succeeded.error().message()));
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_terminal_result_commit);
      co_return *succeeded;
    }
    std::string_view classification = "workspace_read_failed";
    auto             outcome        = store::tool_call_attempt_outcome::failed;
    if (result.failure_)
      classification = workspace_read_failure_name(result.failure_->classification_);
    else if (result.status_ == workspace_read_execution_status::cancelled) {
      classification = "cancelled";
      outcome        = store::tool_call_attempt_outcome::cancelled;
    } else if (result.status_ == workspace_read_execution_status::deadline_exceeded)
      classification = "deadline_exceeded";
    else if (result.status_ == workspace_read_execution_status::saturated)
      classification = "blocking_queue_saturated";
    else if (result.status_ == workspace_read_execution_status::stopped)
      classification = "blocking_executor_stopped";
    else if (result.status_ == workspace_read_execution_status::stale) {
      classification = "stale_generation";
      outcome        = store::tool_call_attempt_outcome::ambiguous;
    }
    std::optional<std::string_view> terminal_attempt    = attempt_id;
    auto                            terminal_generation = call.generation_;
    if (result.status_ == workspace_read_execution_status::cancelled ||
        result.status_ == workspace_read_execution_status::stale) {
      auto fenced = tool_calls.fence_generation(call.id_, call.generation_, utc_now());
      if (!fenced)
        co_return std::unexpected(std::string(fenced.error().message()));
      terminal_generation = fenced->generation_;
      terminal_attempt.reset();
    }
    auto failed = tool_calls.fail(call.id_, terminal_attempt, terminal_generation, tool_error_json(classification), outcome,
                                  classification, utc_now());
    if (!failed)
      co_return std::unexpected(std::string(failed.error().message()));
    co_return *failed;
  };

  for (auto& call : durable_calls) {
    if (call.status_ == store::tool_call_status::succeeded || call.status_ == store::tool_call_status::failed)
      continue;
    auto resumed = co_await dispatch_tool(call);
    if (!resumed)
      co_return fail(resumed.error());
    call = std::move(*resumed);
  }

  const auto checkpoint_terminal_tools = [&]() -> std::expected<void, std::string> {
    if (!turn_supervisor)
      return {};
    if (turn_supervisor->turn().status_ == store::agent_turn_status::tool_calls_pending) {
      if (auto recorded = turn_supervisor->transition(store::agent_turn_status::tool_results_recorded); !recorded)
        return std::unexpected(std::format("transition tool results: {}", recorded.error()));
    }
    if (durable_calls.empty()) {
      generalized_turn = turn_supervisor->turn();
      return {};
    }
    store::agent_turn_repository turns(*database);
    auto                         aggregate = turns.inspect(input->principal_, turn_supervisor->turn().id_);
    if (!aggregate || !*aggregate)
      return std::unexpected(aggregate ? "generalized turn authority is unavailable" : std::string(aggregate.error().message()));
    const auto& current = (**aggregate).checkpoints_.back();
    if (turn_supervisor->turn().status_ == store::agent_turn_status::tool_results_recorded &&
        current.tool_call_references_.size() < durable_calls.size()) {
      const auto checkpoint_id = identifiers();
      auto       compiled      = turns.compile_tool_results({.principal_           = input->principal_,
                                                             .turn_id_             = turn_supervisor->turn().id_,
                                                             .checkpoint_id_       = checkpoint_id,
                                                             .expected_generation_ = turn_supervisor->turn().generation_,
                                                             .created_at_          = utc_now()});
      if (!compiled)
        return std::unexpected(std::string(compiled.error().message()));
      auto appended =
          turns.append_checkpoint({.turn_id_                          = turn_supervisor->turn().id_,
                                   .expected_generation_              = turn_supervisor->turn().generation_,
                                   .expected_run_control_generation_  = turn_supervisor->turn().run_control_generation_,
                                   .expected_cancellation_generation_ = turn_supervisor->turn().cancellation_generation_,
                                   .checkpoint_                       = std::move(*compiled)});
      if (!appended)
        return std::unexpected(std::string(appended.error().message()));
      aggregate = turns.inspect(input->principal_, turn_supervisor->turn().id_);
      if (!aggregate || !*aggregate)
        return std::unexpected(aggregate ? "checkpointed turn authority is unavailable"
                                         : std::string(aggregate.error().message()));
      turn_supervisor->replace((**aggregate).turn_);
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_continuation_checkpoint_commit);
    } else if (current.tool_call_references_.size() != durable_calls.size()) {
      return std::unexpected("current checkpoint and durable tool execution history disagree");
    } else if (turn_supervisor->turn().status_ != store::agent_turn_status::tool_results_recorded &&
               turn_supervisor->turn().status_ != store::agent_turn_status::model_pending) {
      return std::unexpected("generalized tool results are not at a resumable checkpoint boundary");
    }

    const auto&                   checkpoint = (**aggregate).checkpoints_.back();
    std::vector<store::tool_call> checkpoint_calls;
    checkpoint_calls.reserve(checkpoint.tool_call_references_.size());
    for (const auto& id : checkpoint.tool_call_references_) {
      auto found = std::ranges::find(durable_calls, id, &store::tool_call::id_);
      if (found == durable_calls.end() ||
          (found->status_ != store::tool_call_status::succeeded && found->status_ != store::tool_call_status::failed))
        return std::unexpected("current checkpoint references missing or nonterminal tool authority");
      checkpoint_calls.push_back(*found);
    }
    durable_calls    = std::move(checkpoint_calls);
    generalized_turn = turn_supervisor->turn();
    return {};
  };

  // Recovered execution first converges admitted calls, then creates or reuses
  // the same accepted checkpoint that a live continuation would consume.
  if (auto checkpointed = checkpoint_terminal_tools(); !checkpointed)
    co_return fail("tool_results_checkpoint_failed", checkpointed.error());

  if (!client || !io_executor || !base_url)
    co_return fail("model_transport_unavailable");

  const auto maximum_attempts   = input->maximum_attempts_;
  const auto maximum_tokens     = input->maximum_tokens_;
  const auto maximum_tool_calls = input->maximum_tool_calls_;
  const auto maximum_fallbacks  = cross_identity_auto && routes.size() > 1U ? routes.size() - 1U : 0U;
  const auto fallback_count     = [&] {
    return static_cast<std::size_t>(std::ranges::count_if(
        attempts, [](const auto& item) { return item.attempt_.routing_reason_ == store::model_routing_reason::failover; }));
  };
  auto append_fallback_handoff = [&]() -> std::expected<std::string, std::string> {
    if (!turn_supervisor)
      return std::string{};
    store::agent_turn_repository turns(*database);
    auto                         aggregate = turns.inspect(input->principal_, turn_supervisor->turn().id_);
    if (!aggregate || !*aggregate)
      return std::unexpected(aggregate ? "generalized turn authority is unavailable" : std::string(aggregate.error().message()));
    turn_supervisor->replace((**aggregate).turn_);
    const auto& current = (**aggregate).checkpoints_.back();
    if (current.kind_ == store::agent_turn_checkpoint_kind::handoff)
      return current.checkpoint_json_;
    auto compiled = turns.compile_handoff({.principal_           = input->principal_,
                                           .turn_id_             = turn_supervisor->turn().id_,
                                           .input_checkpoint_id_ = current.id_,
                                           .checkpoint_id_       = identifiers(),
                                           .expected_generation_ = turn_supervisor->turn().generation_,
                                           .created_at_          = utc_now()});
    if (!compiled)
      return std::unexpected(std::string(compiled.error().message()));
    auto appended =
        turns.append_checkpoint({.turn_id_                          = turn_supervisor->turn().id_,
                                 .expected_generation_              = turn_supervisor->turn().generation_,
                                 .expected_run_control_generation_  = turn_supervisor->turn().run_control_generation_,
                                 .expected_cancellation_generation_ = turn_supervisor->turn().cancellation_generation_,
                                 .checkpoint_                       = std::move(*compiled)});
    if (!appended)
      return std::unexpected(std::string(appended.error().message()));
    aggregate = turns.inspect(input->principal_, turn_supervisor->turn().id_);
    if (!aggregate || !*aggregate)
      return std::unexpected(aggregate ? "fallback checkpoint authority is unavailable"
                                       : std::string(aggregate.error().message()));
    turn_supervisor->replace((**aggregate).turn_);
    if (tool_fault)
      tool_fault(tool_turn_fault_point::after_fallback_checkpoint_commit);
    return (**aggregate).checkpoints_.back().checkpoint_json_;
  };

  std::size_t                                route_index{};
  std::optional<store::model_routing_reason> next_routing_reason;
  if (!attempts.empty()) {
    const auto& previous = attempts.back().attempt_;
    const auto  found    = std::ranges::find_if(
        routes, [&](const auto& route) { return route.provider_ == previous.provider_ && route.model_ == previous.model_; });
    route_index = found == routes.end() ? 0U : static_cast<std::size_t>(std::distance(routes.begin(), found));
    if (previous.failure_class_ &&
        (*previous.failure_class_ == "quota_exhausted" || *previous.failure_class_ == "unavailable" ||
         *previous.failure_class_ == "rate_limited_long" || *previous.failure_class_ == "transport_unreachable_pre_effect"))
      route_index = std::min(route_index + 1U, routes.size());
    else if (previous.failure_class_ && same_route_repair_allowed(*previous.failure_class_) &&
             std::ranges::count_if(attempts, [&](const auto& item) {
               return item.attempt_.provider_ == previous.provider_ && item.attempt_.model_ == previous.model_ &&
                      item.attempt_.routing_reason_ == store::model_routing_reason::repair;
             }) == 0)
      next_routing_reason = store::model_routing_reason::repair;
  }

  while ((recovered_frozen_attempt || attempts.size() < maximum_attempts) && route_index < routes.size()) {
    if (cancellation.stop_requested())
      co_return cancel();
    if (duration_exceeded())
      co_return deadline();
    const auto consumed_tokens =
        std::accumulate(attempts.begin(), attempts.end(), std::size_t{}, [](std::size_t total, const auto& item) {
          return total + std::accumulate(item.usage_.begin(), item.usage_.end(), std::size_t{},
                                         [](std::size_t usage_total, const auto& usage) {
                                           return usage_total + usage.input_tokens_ + usage.output_tokens_;
                                         });
        });
    if (consumed_tokens >= maximum_tokens)
      co_return fail("model_token_budget_exceeded");
    if (!durable_calls.empty() && tool_fault)
      tool_fault(tool_turn_fault_point::before_continuation_provider_retry);
    if (turn_supervisor && (turn_supervisor->turn().status_ == store::agent_turn_status::tool_results_recorded ||
                            turn_supervisor->turn().status_ == store::agent_turn_status::model_streaming)) {
      if (auto pending = turn_supervisor->transition(store::agent_turn_status::model_pending); !pending)
        co_return agent_failure("agent_turn_transition_failed", pending.error());
      generalized_turn = turn_supervisor->turn();
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_model_pending_commit);
    }
    const auto& route = routes[route_index];
    const auto reason = recovered_frozen_attempt ? recovered_frozen_attempt->attempt_.routing_reason_
                        : attempts.empty()       ? store::model_routing_reason::initial
                        : next_routing_reason    ? *std::exchange(next_routing_reason, std::nullopt)
                        : route.model_ == attempts.back().attempt_.model_ && route.provider_ == attempts.back().attempt_.provider_
                            ? store::model_routing_reason::retry
                            : store::model_routing_reason::failover;
    if (reason == store::model_routing_reason::failover && (!cross_identity_auto || fallback_count() >= maximum_fallbacks))
      co_return fail("model_fallback_budget_exceeded");
    std::optional<std::string> portable_handoff;
    if (reason == store::model_routing_reason::failover) {
      auto handoff = append_fallback_handoff();
      if (!handoff)
        co_return fail("fallback_checkpoint_failed", handoff.error());
      if (turn_supervisor)
        portable_handoff = std::move(*handoff);
    }
    const auto attempt_id                 = recovered_frozen_attempt ? recovered_frozen_attempt->attempt_.id_ : identifiers();
    const auto request_id                 = identifiers();
    const auto dispatch_effect_id         = identifiers();
    const auto started_at                 = recovered_frozen_attempt ? recovered_frozen_attempt->attempt_.started_at_ : utc_now();
    const auto dispatched_at              = utc_now();
    const auto close_undispatched_attempt = [&](std::string_view code) {
      const auto effect_id = identifiers();
      static_cast<void>(repository.finish_model_attempt({.effect_ = {.id_         = effect_id,
                                                                     .attempt_id_ = attempt_id,
                                                                     .ordinal_    = 1U,
                                                                     .kind_       = store::model_effect_kind::request_failed,
                                                                     .provider_request_id_ = std::nullopt,
                                                                     .content_sha256_      = std::nullopt,
                                                                     .finish_reason_       = std::nullopt,
                                                                     .failure_class_       = std::string(code),
                                                                     .created_at_          = utc_now()},
                                                         .usage_  = {.id_            = identifiers(),
                                                                     .attempt_id_    = attempt_id,
                                                                     .effect_id_     = effect_id,
                                                                     .input_tokens_  = 0U,
                                                                     .output_tokens_ = 0U,
                                                                     .cached_tokens_ = 0U,
                                                                     .latency_ms_    = 0U,
                                                                     .created_at_    = utc_now()}}));
    };
    std::expected<store::model_attempt, store::error> started =
        std::unexpected(store::error(store::error_code::invalid_state, "model attempt was not initialized"));
    if (input->generalized_) {
      if (!generalized_turn || !route.turn_routing_snapshot_id_ || !route.turn_route_candidate_ordinal_)
        co_return fail("adapter_snapshot_validation_failed", "generalized attempt route authority is incomplete");
      store::agent_turn_repository turns(*database);
      auto                         aggregate = turns.inspect(input->principal_, generalized_turn->id_);
      if (!aggregate || !*aggregate)
        co_return fail("adapter_snapshot_validation_failed",
                       aggregate ? "generalized turn authority is unavailable" : std::string(aggregate.error().message()));
      generalized_turn       = (**aggregate).turn_;
      const auto& checkpoint = (**aggregate).checkpoints_.back();
      std::string adapter_snapshot_id;
      if (recovered_frozen_attempt) {
        if (recovered_frozen_attempt->attempt_.provider_ != route.provider_ ||
            recovered_frozen_attempt->attempt_.model_ != route.model_ ||
            recovered_frozen_attempt->input_checkpoint_id_ != checkpoint.id_ ||
            recovered_frozen_attempt->adapter_snapshot_.turn_id_ != generalized_turn->id_ ||
            recovered_frozen_attempt->dispatch_authority_ != store::model_attempt_dispatch_authority::pending)
          co_return fail("adapter_snapshot_validation_failed", "recovered frozen attempt authority changed");
        adapter_snapshot_id = recovered_frozen_attempt->adapter_snapshot_.id_;
      } else {
        auto adapter = compile_executable_adapter_snapshot(route, *prepared, snapshot, **definition);
        if (!adapter)
          co_return fail("adapter_snapshot_validation_failed", adapter.error());
        adapter_snapshot_id = identifiers();
        auto frozen         = turns.freeze_model_attempt(
            {.attempt_id_                       = attempt_id,
             .snapshot_id_                      = adapter_snapshot_id,
             .turn_id_                          = generalized_turn->id_,
             .expected_generation_              = generalized_turn->generation_,
             .expected_run_control_generation_  = generalized_turn->run_control_generation_,
             .expected_cancellation_generation_ = generalized_turn->cancellation_generation_,
             .continuation_ordinal_             = (**aggregate).attempts_.size() + 1U,
             .provider_                         = route.provider_,
             .model_                            = route.model_,
             .endpoint_adapter_                 = route.endpoint_adapter_,
             .routing_reason_                   = reason,
             .provenance_              = store::model_route_provenance{.registry_entry_version_ = route.registry_entry_version_,
                                                                       .registry_generation_    = route.registry_generation_,
                                                                       .discovery_snapshot_id_  = route.discovery_snapshot_id_,
                                                                       .qualification_hash_     = route.qualification_hash_},
             .routing_snapshot_id_     = *route.turn_routing_snapshot_id_,
             .route_candidate_ordinal_ = *route.turn_route_candidate_ordinal_,
             .routing_authority_kind_ =
                 input->context_kind_ == store::agent_context_kind::workflow_run ? "workflow_profile" : "console_turn",
             .input_checkpoint_id_      = checkpoint.id_,
             .adapter_profile_          = route.endpoint_adapter_,
             .adapter_version_          = adapter->adapter_version_,
             .adapter_manifest_json_    = adapter->adapter_manifest_json_,
             .adapter_sha256_           = adapter->adapter_sha256_,
             .capabilities_json_        = adapter->capabilities_json_,
             .capabilities_sha256_      = adapter->capabilities_sha256_,
             .prompt_compiler_version_  = prepared->compiler_version_,
             .tokenizer_version_        = prepared->tokenizer_version_,
             .tool_presentation_json_   = adapter->tool_presentation_json_,
             .tool_presentation_sha256_ = adapter->tool_presentation_sha256_,
             .response_schema_json_     = adapter->response_schema_json_,
             .response_schema_sha256_   = adapter->response_schema_sha256_,
             .identity_rules_json_      = adapter->identity_rules_json_,
             .identity_rules_sha256_    = adapter->identity_rules_sha256_,
             .input_checkpoint_sha256_  = checkpoint.content_sha256_,
             .created_at_               = started_at});
        if (!frozen) {
          close_undispatched_attempt("adapter_snapshot_validation_failed");
          co_return fail("adapter_snapshot_validation_failed", std::string(frozen.error().message()));
        }
        if (tool_fault)
          tool_fault(tool_turn_fault_point::after_model_attempt_freeze);
      }
      started =
          turns.dispatch_frozen_model_attempt({.attempt_id_                       = attempt_id,
                                               .adapter_snapshot_id_              = adapter_snapshot_id,
                                               .dispatch_effect_id_               = dispatch_effect_id,
                                               .provider_request_id_              = request_id,
                                               .expected_generation_              = generalized_turn->generation_,
                                               .expected_run_control_generation_  = generalized_turn->run_control_generation_,
                                               .expected_cancellation_generation_ = generalized_turn->cancellation_generation_,
                                               .dispatched_at_                    = dispatched_at});
      if (started && tool_fault)
        tool_fault(tool_turn_fault_point::after_model_dispatch_fact_commit);
    } else {
      started = repository.start_model_attempt(
          {.attempt_id_               = attempt_id,
           .dispatch_effect_id_       = dispatch_effect_id,
           .session_id_               = session.id_,
           .provider_                 = route.provider_,
           .model_                    = route.model_,
           .endpoint_adapter_         = route.endpoint_adapter_,
           .routing_reason_           = reason,
           .provider_request_id_      = request_id,
           .started_at_               = started_at,
           .provenance_               = store::model_route_provenance{.registry_entry_version_ = route.registry_entry_version_,
                                                                      .registry_generation_    = route.registry_generation_,
                                                                      .discovery_snapshot_id_  = route.discovery_snapshot_id_,
                                                                      .qualification_hash_     = route.qualification_hash_},
           .turn_routing_snapshot_id_ = route.turn_routing_snapshot_id_,
           .turn_route_candidate_ordinal_ = route.turn_route_candidate_ordinal_});
    }
    if (!started) {
      if (recovered_frozen_attempt)
        co_return agent_failure("model_attempt_start_failed", std::string(started.error().message()));
      close_undispatched_attempt(input->generalized_ ? "adapter_snapshot_validation_failed" : "model_attempt_start_failed");
      co_return fail(input->generalized_ ? "adapter_snapshot_validation_failed" : "model_attempt_start_failed",
                     std::string(started.error().message()));
    }
    if (turn_supervisor && turn_supervisor->turn().status_ == store::agent_turn_status::model_pending) {
      if (auto streaming = turn_supervisor->transition(store::agent_turn_status::model_streaming); !streaming)
        co_return agent_failure("agent_turn_transition_failed", streaming.error());
      generalized_turn = turn_supervisor->turn();
    }
    if (tool_fault)
      tool_fault(tool_turn_fault_point::after_model_dispatch_commit);
    if (recovered_frozen_attempt) {
      attempts.back().attempt_ = *started;
      recovered_frozen_attempt.reset();
    } else {
      attempts.push_back({.attempt_ = *started, .effects_ = {}, .usage_ = {}});
    }
    std::vector<model_tool_continuation_message> continuation;
    continuation.reserve(durable_calls.size() * 2U);
    for (const auto& call : durable_calls) {
      auto messages = model_tool_continuation(snapshot, call);
      if (!messages)
        co_return fail("tool_continuation_invalid", std::string(model_tool_protocol_error_name(messages.error())));
      continuation.insert(continuation.end(), std::make_move_iterator(messages->begin()),
                          std::make_move_iterator(messages->end()));
    }
    auto body = portable_handoff
                    ? render_openai_chat_handoff_request(route.model_, *portable_handoff, snapshot, **definition, continuation)
                : snapshot.entries_.empty() ? render_openai_chat_request(route.model_, prepared->rendered_context_json_)
                                            : render_openai_chat_request(route.model_, prepared->rendered_context_json_, snapshot,
                                                                         **definition, continuation);
    if (!body)
      co_return fail("prompt_render_failed", std::string(model_tool_protocol_error_name(body.error())));
    const auto                                                began = std::chrono::steady_clock::now();
    std::optional<std::expected<http::response, http::error>> response;
    async::task_scope                                         model_scope(*io_executor);
    std::stop_callback linked_model_stop(cancellation, [&model_scope] { model_scope.request_stop(); });
    const auto         terminal_effect_id = identifiers();
    const auto         usage_id           = identifiers();
    const auto         finish_failure     = [&](std::string code, store::model_effect_kind kind,
                                                std::size_t latency) -> std::expected<void, std::string> {
      auto finished = repository.finish_model_attempt({.effect_ = {.id_                  = terminal_effect_id,
                                                                   .attempt_id_          = attempt_id,
                                                                   .ordinal_             = 2U,
                                                                   .kind_                = kind,
                                                                   .provider_request_id_ = request_id,
                                                                   .content_sha256_      = std::nullopt,
                                                                   .finish_reason_       = std::nullopt,
                                                                   .failure_class_       = code,
                                                                   .created_at_          = utc_now()},
                                                       .usage_  = {.id_            = usage_id,
                                                                   .attempt_id_    = attempt_id,
                                                                   .effect_id_     = terminal_effect_id,
                                                                   .input_tokens_  = 0U,
                                                                   .output_tokens_ = 0U,
                                                                   .cached_tokens_ = 0U,
                                                                   .latency_ms_    = latency,
                                                                   .created_at_    = utc_now()}});
      if (!finished)
        return std::unexpected(std::string(finished.error().message()));
      return {};
    };
    const auto finish_dispatch_failure = [&](std::string code, store::model_effect_kind kind,
                                             std::size_t latency) -> std::expected<void, std::string> {
      return finish_failure(std::move(code), kind, latency);
    };
    if (fault == engine_model_child_fault::rejected)
      static_cast<void>(model_scope.request_stop());
    const auto provider_budget = remaining_duration();
    if (!provider_budget) {
      if (auto reconciled =
              finish_dispatch_failure("agent_duration_budget_exceeded", store::model_effect_kind::request_failed, 0U);
          !reconciled)
        co_return agent_failure("model_dispatch_reconciliation_failed", reconciled.error());
      co_return deadline();
    }
    auto child = [&]() -> async::task<void> {
      switch (fault) {
      case engine_model_child_fault::none:
      case engine_model_child_fault::rejected:
        return fetch_model(*client, scripted_fetch, *base_url, api_key, request_id, std::move(*body),
                           std::min(*provider_budget, std::chrono::milliseconds(std::chrono::seconds(30))), response);
      case engine_model_child_fault::exception:
        return throw_model_child();
      case engine_model_child_fault::no_outcome:
        return omit_model_child_outcome();
      }
      std::unreachable();
    }();
    const auto spawned = model_scope.spawn(std::move(child));
    const auto joined  = spawned ? model_scope.join() : async::scope_result{};
    const auto latency = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
    if (!spawned) {
      if (auto reconciled = finish_dispatch_failure("model_dispatch_rejected", store::model_effect_kind::request_failed, latency);
          !reconciled)
        co_return agent_failure("model_dispatch_reconciliation_failed", reconciled.error());
      co_return fail("model_dispatch_rejected");
    }
    if (response && tool_fault)
      tool_fault(tool_turn_fault_point::after_provider_response_received);
    if (cancellation.stop_requested()) {
      if (auto reconciled = finish_failure("cancelled", store::model_effect_kind::request_failed, latency); !reconciled)
        co_return agent_failure("model_effect_finish_failed", reconciled.error());
      co_return cancel();
    }
    if (duration_exceeded()) {
      if (auto reconciled = finish_failure("agent_duration_budget_exceeded", store::model_effect_kind::request_failed, latency);
          !reconciled)
        co_return agent_failure("model_effect_finish_failed", reconciled.error());
      co_return deadline();
    }
    if (!joined.failures_.empty() || !response) {
      const auto code = joined.failures_.empty() ? "model_dispatch_no_outcome" : "model_dispatch_exception";
      if (auto reconciled = finish_dispatch_failure(code, store::model_effect_kind::response_ambiguous, latency); !reconciled)
        co_return agent_failure("model_dispatch_reconciliation_failed", reconciled.error());
      co_return ambiguous();
    }
    if (!*response) {
      auto       classified        = model::classify_transport(response->error());
      const auto proven_pre_effect = classified.class_ == model::failure_class::transport &&
                                     response->error().effect_ == http::external_effect::not_dispatched;
      if (proven_pre_effect) {
        constexpr auto code = std::string_view{"transport_unreachable_pre_effect"};
        if (auto finished = finish_failure(std::string(code), store::model_effect_kind::request_failed, latency); !finished)
          co_return agent_failure("model_effect_finish_failed", finished.error());
        if (tool_fault)
          tool_fault(tool_turn_fault_point::after_provider_failure_commit);
        const auto may_fallback = cross_identity_fallback_allowed(cross_identity_auto, model::failure_class::transport,
                                                                  model::recovery_hint::failover, true);
        if (!may_fallback || attempts.size() >= maximum_attempts || fallback_count() >= maximum_fallbacks ||
            route_index + 1U >= routes.size()) {
          co_return fail(std::string(code));
        }
        ++route_index;
        continue;
      }
      auto finished =
          finish_failure(std::string(failure_name(classified.class_)), store::model_effect_kind::response_ambiguous, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_provider_failure_commit);
      co_return ambiguous();
    }
    if (response->value().status_ < 200L || response->value().status_ >= 300L) {
      auto classified =
          model::classify_provider_error(response->value().status_, response->value().headers_, response->value().body_);
      const auto code     = classified.class_ == model::failure_class::rate_limited
                                ? std::string(!classified.retry_after_                              ? "rate_limited"
                                              : *classified.retry_after_ > std::chrono::seconds(30) ? "rate_limited_long"
                                                                                                    : "rate_limited_short")
                                : std::string(failure_name(classified.class_));
      auto       finished = finish_failure(code, store::model_effect_kind::request_failed, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_provider_failure_commit);
      const auto long_rate_limit = classified.class_ == model::failure_class::rate_limited && classified.retry_after_ &&
                                   *classified.retry_after_ > std::chrono::seconds(30);
      const auto may_fallback    = cross_identity_fallback_allowed(
          cross_identity_auto, classified.class_,
          long_rate_limit ? model::recovery_hint::policy_rate_limit : model::recovery_hint::retry_then_failover, false);
      const auto may_retry_same =
          classified.class_ == model::failure_class::rate_limited && classified.retry_after_ && !long_rate_limit;
      if (code == "rate_limited_short" && classified.retry_after_ && attempts.size() < maximum_attempts) {
        co_return activity::execution_result{.status_        = activity::execution_status::failed,
                                             .result_json_   = {},
                                             .error_class_   = code,
                                             .error_message_ = "agent.run is durably waiting for a short provider rate limit",
                                             .error_json_    = std::string{"{}"},
                                             .retry_after_   = *classified.retry_after_};
      }
      if ((!may_fallback && !may_retry_same) || attempts.size() >= maximum_attempts ||
          (may_fallback && (fallback_count() >= maximum_fallbacks || route_index + 1U >= routes.size()))) {
        co_return fail(code);
      }
      if (may_fallback)
        ++route_index;
      continue;
    }
    auto decoded = decode_model_response(response->value().body_);
    if (!decoded) {
      auto finished = finish_failure(decoded.error(), store::model_effect_kind::response_ambiguous, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      co_return ambiguous();
    }
    if (!validate_reported_model_identity(route.endpoint_adapter_, route.provider_, route.model_, decoded->model_)) {
      auto finished = finish_failure("model_identity_mismatch", store::model_effect_kind::request_failed, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      co_return fail("unsupported_model_capability");
    }
    auto normalized = normalize_openai_model_response(*decoded, snapshot, **definition);
    if (!normalized) {
      const auto code     = std::string(model_tool_protocol_error_name(normalized.error()));
      auto       finished = finish_failure(code, store::model_effect_kind::request_failed, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      const auto repairs = static_cast<std::size_t>(std::ranges::count_if(attempts, [&](const auto& item) {
        return item.attempt_.provider_ == route.provider_ && item.attempt_.model_ == route.model_ &&
               item.attempt_.routing_reason_ == store::model_routing_reason::repair;
      }));
      if (same_route_repair_allowed(code) && repairs == 0U && attempts.size() < maximum_attempts) {
        next_routing_reason = store::model_routing_reason::repair;
        continue;
      }
      co_return fail(code);
    }
    const auto provider_id  = normalized->provider_request_id_.empty() ? request_id : normalized->provider_request_id_;
    const auto input_tokens = static_cast<std::size_t>(normalized->usage_.input_tokens_.value_or(prepared->selected_tokens_));
    const auto output_tokens =
        static_cast<std::size_t>(normalized->usage_.output_tokens_.value_or((normalized->content_.size() + 3U) / 4U));
    const auto prior_tokens =
        std::accumulate(attempts.begin(), attempts.end(), std::size_t{}, [](std::size_t total, const auto& item) {
          return total + std::accumulate(item.usage_.begin(), item.usage_.end(), std::size_t{},
                                         [](std::size_t usage_total, const auto& usage) {
                                           return usage_total + usage.input_tokens_ + usage.output_tokens_;
                                         });
        });
    if (prior_tokens + input_tokens + output_tokens > maximum_tokens) {
      auto finished = finish_failure("model_token_budget_exceeded", store::model_effect_kind::request_failed, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      co_return fail("model_token_budget_exceeded");
    }
    if (!normalized->tool_calls_.empty()) {
      if (!turn_supervisor && normalized->tool_calls_.size() != 1U) {
        auto finished = finish_failure("multiple_tool_calls", store::model_effect_kind::request_failed, latency);
        if (!finished)
          co_return agent_failure("model_effect_finish_failed", finished.error());
        co_return fail("multiple_tool_calls");
      }
      const auto call_budget = std::min<std::size_t>(maximum_tool_calls, snapshot.limits_.maximum_sequential_calls_per_turn_);
      const auto completed_batches = static_cast<std::size_t>(std::ranges::count_if(
          durable_calls, [](const auto& call) { return !call.batch_position_ || *call.batch_position_ == 1U; }));
      if (snapshot.entries_.empty() ||
          normalized->tool_calls_.size() > call_budget - std::min(call_budget, durable_calls.size()) ||
          completed_batches >= snapshot.limits_.maximum_continuations_per_turn_) {
        auto finished = finish_failure("tool_budget_exceeded", store::model_effect_kind::request_failed, latency);
        if (!finished)
          co_return agent_failure("model_effect_finish_failed", finished.error());
        co_return fail("tool_budget_exceeded");
      }
      std::string batch_arguments{"["};
      for (std::size_t index = 0; index < normalized->tool_calls_.size(); ++index) {
        if (index != 0U)
          batch_arguments.push_back(',');
        batch_arguments += std::format("{{\"arguments\":{},\"call_key\":{},\"name\":{}}}",
                                       normalized->tool_calls_[index].canonical_arguments_json_,
                                       json_string(normalized->tool_calls_[index].provider_call_id_),
                                       json_string(normalized->tool_calls_[index].tool_name_));
      }
      batch_arguments.push_back(']');
      const auto arguments_digest = crypto::sha256_hex(batch_arguments);
      auto       finished         = repository.finish_model_attempt(
          {.effect_ = {.id_                  = terminal_effect_id,
                       .attempt_id_          = attempt_id,
                       .ordinal_             = 2U,
                       .kind_                = store::model_effect_kind::response_complete,
                       .provider_request_id_ = provider_id,
                       .content_sha256_      = arguments_digest,
                       .finish_reason_       = "tool_calls",
                       .failure_class_       = std::nullopt,
                       .created_at_          = utc_now()},
           .usage_  = {.id_            = usage_id,
                       .attempt_id_    = attempt_id,
                       .effect_id_     = terminal_effect_id,
                       .input_tokens_  = input_tokens,
                       .output_tokens_ = output_tokens,
                       .cached_tokens_ = static_cast<std::size_t>(normalized->usage_.cached_tokens_.value_or(0U)),
                       .latency_ms_    = latency,
                       .created_at_    = utc_now()}});
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", std::string(finished.error().message()));
      if (turn_supervisor) {
        if (auto pending = turn_supervisor->transition(store::agent_turn_status::tool_calls_pending); !pending)
          co_return agent_failure("agent_turn_transition_failed", pending.error());
        generalized_turn = turn_supervisor->turn();
      }
      if (tool_fault)
        tool_fault(tool_turn_fault_point::before_call_admission);
      if (cancellation.stop_requested())
        co_return cancel();
      if (duration_exceeded())
        co_return deadline();
      const auto                        batch_ordinal = completed_batches + 1U;
      std::vector<store::new_tool_call> batch;
      batch.reserve(normalized->tool_calls_.size());
      for (std::size_t index = 0; index < normalized->tool_calls_.size(); ++index) {
        auto& call = normalized->tool_calls_[index];
        batch.push_back(
            {.id_                 = identifiers(),
             .session_id_         = session.id_,
             .model_attempt_id_   = attempt_id,
             .call_key_           = call.provider_call_id_,
             .tool_snapshot_id_   = snapshot.id_,
             .arguments_          = call.arguments_,
             .provider_call_id_   = call.provider_call_id_,
             .authorization_json_ = std::format("{{\"allowed\":true,\"batch\":{},\"capability\":{},\"position\":{}}}",
                                                batch_ordinal, json_string(store::workspace_read_file_capability), index + 1U),
             .reconciliation_policy_json_ =
                 "{\"ambiguous_dispatch\":\"fail_closed\",\"effect\":\"idempotent_read\",\"max_concurrency\":1}",
             .started_at_ = utc_now(),
             .turn_id_    = turn_supervisor ? std::optional{turn_supervisor->turn().id_} : std::nullopt,
             .input_checkpoint_id_ =
                 turn_supervisor ? std::optional{turn_supervisor->turn().current_checkpoint_id_} : std::nullopt,
             .batch_ordinal_  = turn_supervisor ? std::optional{batch_ordinal} : std::nullopt,
             .batch_position_ = turn_supervisor ? std::optional{index + 1U} : std::nullopt});
      }
      std::expected<std::vector<store::tool_call>, store::error> admitted_batch =
          turn_supervisor ? tool_calls.admit_batch(batch) : [&]() -> std::expected<std::vector<store::tool_call>, store::error> {
        auto admitted = tool_calls.admit(batch.front());
        if (!admitted)
          return std::unexpected(std::move(admitted.error()));
        return std::vector<store::tool_call>{std::move(*admitted)};
      }();
      if (!admitted_batch)
        co_return fail("tool_call_admission_failed", std::string(admitted_batch.error().message()));
      if (tool_fault)
        tool_fault(tool_turn_fault_point::after_call_admission);
      for (auto& admitted : *admitted_batch) {
        auto terminal = co_await dispatch_tool(std::move(admitted));
        if (!terminal)
          co_return fail(terminal.error());
        auto existing = std::ranges::find(durable_calls, terminal->id_, &store::tool_call::id_);
        if (existing == durable_calls.end())
          durable_calls.push_back(std::move(*terminal));
        else
          *existing = std::move(*terminal);
      }
      std::ranges::sort(durable_calls, [](const auto& left, const auto& right) {
        return std::tuple{left.batch_ordinal_.value_or(0U), left.batch_position_.value_or(0U), left.started_at_, left.id_} <
               std::tuple{right.batch_ordinal_.value_or(0U), right.batch_position_.value_or(0U), right.started_at_, right.id_};
      });
      if (auto checkpointed = checkpoint_terminal_tools(); !checkpointed)
        co_return fail("tool_results_checkpoint_failed", checkpointed.error());
      execution = repository.inspect_agent_execution(context.claim_.activity_.id_);
      if (!execution || !*execution)
        co_return fail("lineage_unavailable", "agent session lineage cannot be reloaded after tool call");
      attempts = (**execution).model_attempts_;
      continue;
    }
    if (normalized->finish_reason_ != model::openai_chat::finish_reason::stop) {
      const auto code = normalized->finish_reason_ == model::openai_chat::finish_reason::length ? "truncated_model_response"
                        : normalized->finish_reason_ == model::openai_chat::finish_reason::safety_refusal ? "safety_refusal"
                                                                                                          : "non_terminal_finish";
      auto       finished = finish_failure(code, store::model_effect_kind::request_failed, latency);
      if (!finished)
        co_return agent_failure("model_effect_finish_failed", finished.error());
      if (normalized->finish_reason_ == model::openai_chat::finish_reason::length)
        co_return finish_terminal(store::agent_turn_status::response_partial, store::agent_session_status::failed, code);
      co_return fail(code);
    }
    // Fixed-shape bodies; the writer's sticky error is unreachable.
    etc::json::writer content_out;
    content_out.begin_object();
    content_out.key("text").value(normalized->content_);
    content_out.end_object();
    const auto        assistant_content = content_out.finish().value_or(std::string{});
    const auto        assistant_digest  = crypto::sha256_hex(assistant_content);
    const bool        workflow_run      = input->context_kind_ == store::agent_context_kind::workflow_run;
    etc::json::writer result_out;
    result_out.begin_object();
    result_out.key("agent_activity_id").value(context.claim_.activity_.id_);
    result_out.key("agent_session_id").value(session.id_);
    result_out.key("console_session_id").value(input->console_session_id_);
    if (workflow_run)
      result_out.key("context_kind").value("workflow_run");
    result_out.key("model_effect");
    result_out.begin_object();
    result_out.key("attempt_id").value(attempt_id);
    result_out.key("content");
    result_out.begin_object();
    result_out.key("text").value(normalized->content_);
    result_out.end_object();
    result_out.key("content_sha256").value(assistant_digest);
    result_out.key("final").value(true);
    result_out.key("record_id").value(terminal_effect_id);
    result_out.key("status").value("response_complete");
    result_out.end_object();
    if (!workflow_run)
      result_out.key("response_commit_key").value(*input->response_commit_key_);
    result_out.key("run_id").value(context.claim_.activity_.run_id_);
    result_out.key("schema_version").value(std::int64_t{1});
    if (!workflow_run)
      result_out.key("turn_id").value(*input->turn_id_);
    result_out.end_object();
    const auto result_json = result_out.finish().value_or(std::string{});
    if (cancellation.stop_requested()) {
      if (auto reconciled = finish_failure("cancelled", store::model_effect_kind::request_failed, latency); !reconciled)
        co_return agent_failure("model_effect_finish_failed", reconciled.error());
      co_return cancel();
    }
    if (duration_exceeded()) {
      if (auto reconciled = finish_failure("agent_duration_budget_exceeded", store::model_effect_kind::request_failed, latency);
          !reconciled)
        co_return agent_failure("model_effect_finish_failed", reconciled.error());
      co_return deadline();
    }
    auto finished = repository.finish_model_attempt(
        {.effect_ = {.id_                  = terminal_effect_id,
                     .attempt_id_          = attempt_id,
                     .ordinal_             = 2U,
                     .kind_                = store::model_effect_kind::response_complete,
                     .provider_request_id_ = provider_id,
                     .content_sha256_      = assistant_digest,
                     .finish_reason_       = "stop",
                     .failure_class_       = std::nullopt,
                     .created_at_          = utc_now()},
         .usage_  = {.id_            = usage_id,
                     .attempt_id_    = attempt_id,
                     .effect_id_     = terminal_effect_id,
                     .input_tokens_  = input_tokens,
                     .output_tokens_ = output_tokens,
                     .cached_tokens_ = static_cast<std::size_t>(normalized->usage_.cached_tokens_.value_or(0U)),
                     .latency_ms_    = latency,
                     .created_at_    = utc_now()}},
        result_json);
    if (!finished)
      co_return agent_failure("model_effect_finish_failed", std::string(finished.error().message()));
    if (turn_supervisor) {
      if (auto terminal = turn_supervisor->complete(context.claim_.activity_.id_, result_json); !terminal)
        co_return agent_failure("agent_turn_terminal_commit_failed", terminal.error());
      generalized_turn = turn_supervisor->turn();
    }
    auto completed =
        repository.finish_agent_session(session.id_, store::agent_session_status::completed, std::nullopt, utc_now());
    if (!completed)
      co_return agent_failure("agent_session_finish_failed", std::string(completed.error().message()));
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = result_json,
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = std::nullopt,
                                         .retry_after_   = std::nullopt};
  }
  co_return fail("model_routes_exhausted");
}

} // namespace

class engine::state {
  friend class engine;

  engine_configuration                                                 _configuration;
  std::unique_ptr<store::database>                                     _database;
  std::unique_ptr<notify::run_notifier>                                _notifier;
  std::unique_ptr<store::workflow_repository>                          _workflows;
  std::unique_ptr<store::run_control_repository>                       _run_controls;
  std::unique_ptr<store::interaction_repository>                       _interactions;
  std::unique_ptr<store::activity_repository>                          _activities;
  std::unique_ptr<service::console_engine>                             _consoles;
  std::shared_ptr<service::chat_prerequisite_gate>                     _chat_prerequisites;
  crypto::uuid_v7_source                                               _identifiers;
  std::unique_ptr<workflow::evaluator_registry>                        _evaluators;
  std::unique_ptr<activity::activity_registry>                         _registry;
  std::unique_ptr<async::thread_executor>                              _executor;
  std::unique_ptr<async::io_executor>                                  _io_executor;
  std::unique_ptr<async::blocking_executor>                            _blocking_executor;
  std::unique_ptr<workspace_read_runtime>                              _workspace_reads;
  std::unique_ptr<http::client>                                        _model_client;
  std::unique_ptr<store::model_registry_repository>                    _model_registry;
  std::unique_ptr<store::tool_registry_repository>                     _tool_registry;
  std::unique_ptr<model_refresh_service>                               _model_refresh;
  std::unique_ptr<workflow::workflow_worker>                           _workflow_worker;
  std::unique_ptr<activity::activity_worker>                           _activity_worker;
  std::unique_ptr<activity::activity_supervisor>                       _activity_supervisor;
  std::unique_ptr<workflow::workflow_supervisor>                       _workflow_supervisor;
  std::shared_ptr<std::optional<std::expected<void, activity::error>>> _activity_outcome;
  std::shared_ptr<std::optional<std::expected<void, workflow::error>>> _workflow_outcome;
  std::shared_ptr<std::mutex>                                          _outcome_mutex;
  std::unique_ptr<async::task_scope>                                   _daemon_scope;
  std::unique_ptr<service::tcp_listener>                               _listener;
  // ADR-0032 adapters share the engine's application authority and executors.
  // Their declaration after the compatibility listener makes their explicit
  // listener-first shutdown visible at the composition boundary.
  std::unique_ptr<inprocess_server> _inprocess_server;
  std::unique_ptr<unix_listener>    _unix_listener;
  std::unique_ptr<tls_listener>     _remote_listener;
  bool                              _initialized{false};
  bool                              _shutdown{false};

public:
  explicit state(engine_configuration configuration) : _configuration(std::move(configuration)) {
  }
};

engine::engine(engine_configuration configuration) : _state(std::make_unique<state>(std::move(configuration))) {
}

engine::~engine() {
  if (_state) {
    static_cast<void>(shutdown());
  }
}

auto engine::open_store(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("open_store");
  }
  const auto& configuration = runtime._configuration;
  if (!configuration.database_factory_ || configuration.database_factory_->database_path().empty() ||
      configuration.activity_supervisor_.max_concurrency_ == 0 || configuration.workflow_supervisor_.max_concurrency_ == 0 ||
      configuration.activity_supervisor_.poll_interval_ <= std::chrono::milliseconds::zero() ||
      configuration.workflow_supervisor_.poll_interval_ <= std::chrono::milliseconds::zero() ||
      configuration.console_projection_poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(
        error(error_code::invalid_configuration, "daemon configuration has an invalid database path or supervisor policy"));
  }

  auto database = configuration.database_factory_->open();
  if (!database) {
    return std::unexpected(error(error_code::store, std::string(database.error().message())));
  }
  runtime._database = std::make_unique<store::database>(std::move(*database));
  etc::log::info("SQLite connection ready at {}", configuration.database_factory_->database_path().string());
  return {};
}

auto engine::seed_registries(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("seed_registries");
  }
  // The model catalog's single writer is the refresh worker's repository. Its
  // post-commit hook is the sole publisher of the process-wide catalog-revision
  // hint (ADR-0037): it wakes any live WatchModels follower through the console
  // engine's shared in-process notifier. The console engine is constructed in a
  // later phase, and the seed reconciliation below commits on this same
  // repository before it exists, so the hook is guarded -- a hint dropped before
  // any follower can exist is harmless, since a follower re-reads the durable
  // high-water on subscribe.
  runtime._model_registry =
      std::make_unique<store::model_registry_repository>(*runtime._database, [&runtime](std::uint64_t sequence) {
        if (runtime._consoles) {
          runtime._consoles->publish_catalog_revision(sequence);
        }
      });
  if (auto reconciled = reconcile_interactive_chat_seeds(*runtime._model_registry, utc_now()); !reconciled) {
    return std::unexpected(
        error(error_code::recovery, std::format("reconcile trusted model registry: {}", reconciled.error().message())));
  }
  runtime._tool_registry = std::make_unique<store::tool_registry_repository>(*runtime._database);
  if (auto reconciled = runtime._tool_registry->reconcile(store::compiled_workspace_read_file_definition(utc_now()));
      !reconciled) {
    return std::unexpected(
        error(error_code::recovery, std::format("reconcile compiled tool registry: {}", reconciled.error().message())));
  }
  return {};
}

auto engine::build_repositories(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("build_repositories");
  }
  const auto& configuration   = runtime._configuration;
  runtime._notifier           = std::make_unique<notify::run_notifier>();
  runtime._chat_prerequisites = std::make_shared<service::chat_prerequisite_gate>();
  runtime._model_refresh      = std::make_unique<model_refresh_service>(
      *runtime._model_registry, *runtime._chat_prerequisites, [&runtime] { return runtime._identifiers(); }, utc_now);
  service::model_refresh_operation refresh_models;
  if (configuration.model_.model_base_url_) {
    refresh_models =
        [&runtime](
            const service::model_refresh_call& call) -> std::expected<service::model_refresh_value, service::console_error> {
      const auto& config = runtime._configuration;
      if (!runtime._io_executor) {
        return std::unexpected(
            service::console_error(service::console_error_code::unavailable, "model discovery transport is not configured"));
      }
      auto refreshed = runtime._model_refresh->refresh(
          {.source_         = store::model_discovery_source::manual,
           .principal_      = call.principal_,
           .request_id_     = call.request_id_,
           .request_sha256_ = call.semantic_sha256_},
          [&runtime, &config]() -> std::expected<std::string, model_discovery_failure> {
            if (!runtime._model_client) {
              runtime._model_client = std::make_unique<http::client>(
                  *runtime._io_executor, http::trusted_hostname_profile{.hostnames_ = config.model_.trusted_http_hostnames_});
            }
            async::task_scope                                         model_scope(*runtime._io_executor);
            std::optional<std::expected<http::response, http::error>> discovery;
            if (!model_scope.spawn(discover_models(*runtime._model_client, *config.model_.model_base_url_,
                                                   config.model_.model_api_key_, discovery))) {
              return std::unexpected(model_discovery_failure{.failure_class_ = "transport_failure",
                                                             .detail_ = "model discovery was rejected by the I/O executor"});
            }
            const auto joined = model_scope.join();
            if (!joined.failures_.empty() || !discovery) {
              return std::unexpected(
                  model_discovery_failure{.failure_class_ = "transport_failure", .detail_ = "model discovery did not complete"});
            }
            if (!*discovery) {
              return std::unexpected(
                  model_discovery_failure{.failure_class_ = "transport_failure", .detail_ = "model discovery transport failed"});
            }
            if ((*discovery)->status_ < 200L || (*discovery)->status_ >= 300L) {
              return std::unexpected(
                  model_discovery_failure{.failure_class_ = "http_failure",
                                          .detail_ = std::format("model discovery returned HTTP {}", (*discovery)->status_)});
            }
            return std::move((*discovery)->body_);
          });
      if (!refreshed) {
        if (refreshed.error().contains("different operation")) {
          return std::unexpected(service::console_error(service::console_error_code::conflict,
                                                        "request_id was already used for a different operation"));
        }
        return std::unexpected(
            service::console_error(service::console_error_code::internal, "model refresh could not be completed"));
      }
      return service::model_refresh_value{.snapshot_id_       = refreshed->snapshot_id_,
                                          .generation_id_     = refreshed->generation_id_,
                                          .succeeded_         = refreshed->status_ == store::model_discovery_status::succeeded,
                                          .discovered_count_  = refreshed->discovered_count_,
                                          .qualified_count_   = refreshed->qualified_count_,
                                          .unqualified_count_ = refreshed->unqualified_count_,
                                          .completed_at_      = refreshed->completed_at_,
                                          .replayed_          = refreshed->replayed_,
                                          .admission_ready_   = refreshed->readiness_state_ == "executable_generation",
                                          .readiness_detail_  = refresh_readiness_detail(*refreshed),
                                          .error_category_    = refreshed->failure_class_,
                                          .error_detail_      = refreshed->failure_class_,
                                          .catalog_revision_  = refreshed->catalog_revision_,
                                          .catalog_revision_source_ =
                                              std::string(catalog_source_name(refreshed->catalog_revision_source_)),
                                          .availability_stale_ = refreshed->availability_stale_,
                                          .readiness_state_    = refreshed->readiness_state_,
                                          .readiness_reason_   = refreshed->readiness_reason_};
    };
  }
  auto control_run = service::make_console_run_control_operation(
      configuration.database_factory_, configuration.activity_supervisor_.poll_interval_,
      [notifier = runtime._notifier.get()](std::string_view run_id, std::uint64_t sequence) {
        notifier->publish(run_id, sequence);
      },
      [&runtime](std::string_view run_id, bool stop_activities) {
        if (runtime._workflow_worker)
          runtime._workflow_worker->request_stop(run_id);
        if (stop_activities && runtime._activity_worker)
          runtime._activity_worker->request_stop_run(run_id);
      });
  auto interaction_operations = service::make_console_interaction_operations(
      configuration.database_factory_, [notifier = runtime._notifier.get()](std::string_view run_id, std::uint64_t sequence) {
        notifier->publish(run_id, sequence);
      });
  runtime._consoles = std::make_unique<service::console_engine>(
      configuration.database_factory_, runtime._chat_prerequisites, std::move(refresh_models),
      [](std::string_view principal) { return !principal.empty(); }, service::console_engine::clock_source{},
      std::move(control_run), std::move(interaction_operations.list_), std::move(interaction_operations.answer_),
      configuration.run_policy_snapshot_, configuration.run_budget_snapshot_);
  auto make_hook = [notifier = runtime._notifier.get(), consoles = runtime._consoles.get()](std::string_view run_id,
                                                                                            std::uint64_t    sequence) {
    notifier->publish(run_id, sequence);
    if (auto reconciled = consoles->reconcile(); !reconciled) {
      etc::log::error("continuous console terminal projection failed after run {} event {}: {}", run_id, sequence,
                      reconciled.error().message());
    }
  };
  runtime._workflows    = std::make_unique<store::workflow_repository>(*runtime._database, make_hook);
  runtime._run_controls = std::make_unique<store::run_control_repository>(*runtime._database, make_hook);
  runtime._interactions = std::make_unique<store::interaction_repository>(*runtime._database, make_hook);
  if (auto ensured = store::ensure_builtin_workflow_definition(*runtime._workflows, utc_now()); !ensured) {
    return std::unexpected(
        error(error_code::store, std::format("ensure builtin workflow definition: {}", ensured.error().message())));
  }
  if (auto ensured = store::ensure_interactive_chat_workflow_definition(*runtime._workflows, utc_now()); !ensured) {
    return std::unexpected(
        error(error_code::store, std::format("ensure builtin interactive.chat.turn definition: {}", ensured.error().message())));
  }
  if (auto ensured = store::ensure_workflow_agent_run_definition(*runtime._workflows, utc_now()); !ensured) {
    return std::unexpected(
        error(error_code::store, std::format("ensure builtin workflow agent.run definition: {}", ensured.error().message())));
  }
  return {};
}

auto engine::recover_and_reconcile(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("recover_and_reconcile");
  }
  const auto& configuration = runtime._configuration;
  if (configuration.start_run_) {
    const auto request_id = configuration.start_request_id_.value_or(runtime._identifiers());
    auto       started    = start_run_embedded(start_run_input{
        .database_factory = service::database_factory_handle{configuration.database_factory_},
        .request_id       = request_id,
        .definition_id    = std::string(store::builtin_workflow_definition_id),
        .input_json       = configuration.start_input_json_,
        .policy_snapshot  = configuration.run_policy_snapshot_,
        .budget_snapshot  = configuration.run_budget_snapshot_,
        .auto_resume      = true,
    });
    if (!started) {
      return std::unexpected(error(error_code::execution, std::format("embedded start request failed: {}", started.error())));
    }
    etc::log::info("Embedded service started run {} ({}) at event sequence {}", started->run_id, started->status,
                   started->last_event_sequence);
  }

  auto recovery = recover_workflows(*runtime._workflows, runtime._identifiers);
  if (!recovery) {
    return std::unexpected(error(error_code::recovery, std::string(recovery.error().message())));
  }
  etc::log::info("Workflow recovery scanned {} run(s): {} interrupted, {} resumed, {} admitted, {} runnable, {} deferred",
                 recovery->scanned_, recovery->interrupted_, recovery->resumed_, recovery->admitted_, recovery->runnable_,
                 recovery->deferred_);
  if (auto reconciled = runtime._consoles->reconcile(); !reconciled) {
    return std::unexpected(
        error(error_code::recovery, std::format("reconcile console projections: {}", reconciled.error().message())));
  }
  etc::log::info("Console projections reconciled before service readiness");

  // Close the artifact-upload rename/transaction crash window and truncate
  // uncommitted trailing staging bytes before the daemon accepts traffic
  // (ADR-0032). The confined staging/published roots live beside the durable
  // database; the upload-serving composition reuses this same layout. The path
  // comes from the edge-injected factory, which owns the canonical location --
  // this phase opens no database of its own.
  {
    const auto artifact_root = runtime._configuration.database_factory_->database_path().parent_path() / "artifacts";
    // Create the confined roots owner-only (0700) BEFORE verifying them, so a first
    // boot under a permissive umask cannot mint a group/world-writable root that only
    // the next boot would catch (ADR-0032). A missing component is created 0700; an
    // already-present component is left untouched for the verify below to gate.
    for (const auto* leaf : {"staging", "published"}) {
      if (auto failed = service::ensure_artifact_root(artifact_root / leaf)) {
        return std::unexpected(error(error_code::recovery, std::format("artifact root preparation failed: {}", *failed)));
      }
    }
    // Fail the artifact-transfer capabilities closed before readiness when their
    // confined roots are unsafe (a symlinked, non-directory, or group/world-writable
    // staging or published root). ADR-0032: unsafe permissions, replacement, or path
    // shape fails before readiness rather than serving over an unsafe root. This runs
    // AFTER creation so a freshly created root is verified 0700 and a pre-existing
    // unsafe root still fails closed on the very first boot.
    if (auto safe = service::verify_artifact_roots(artifact_root / "staging", artifact_root / "published"); !safe.ok_) {
      return std::unexpected(
          error(error_code::recovery, std::format("artifact capability precondition failed: {}", safe.reason_)));
    }
    const auto& limits = runtime._configuration.service_plane_.limits_;
    auto        reconciled =
        service::reconcile_staged_artifacts(*runtime._database, artifact_root / "staging", artifact_root / "published",
                                            limits.artifact_chunk_bytes_, limits.artifact_total_bytes_);
    if (!reconciled) {
      return std::unexpected(error(error_code::recovery, std::format("reconcile artifact uploads: {}", reconciled.error())));
    }
    etc::log::info("Artifact uploads reconciled before service readiness: {} scanned, {} published, {} truncated, "
                   "{} already-consistent, {} failed-closed",
                   reconciled->scanned_, reconciled->published_, reconciled->truncated_, reconciled->consistent_,
                   reconciled->failed_closed_);
  }
  {
    // Extension evidence staging is reclaimed by reference, never by age: an object a committed
    // effect record names must stay readable long after the attempt that wrote it ended, because
    // that record may be the only proof of what an effect did (ADR-0045). The root is prepared with
    // the same 0700 discipline as the artifact roots so a permissive umask cannot widen it.
    const auto evidence_root = runtime._configuration.database_factory_->database_path().parent_path() / "evidence";
    if (auto failed = service::ensure_artifact_root(evidence_root)) {
      return std::unexpected(error(error_code::recovery, std::format("evidence staging root preparation failed: {}", *failed)));
    }
    auto swept = service::reclaim_evidence_staging(*runtime._activities, evidence_root);
    if (!swept) {
      return std::unexpected(error(error_code::recovery, std::format("reclaim evidence staging: {}", swept.error())));
    }
    if (swept->scanned_ != 0U || swept->skipped_ != 0U) {
      etc::log::info("Evidence staging reclaimed by reference: {} scanned, {} reclaimed, {} retained by a committed "
                     "record, {} skipped as unconfinable",
                     swept->scanned_, swept->reclaimed_, swept->retained_, swept->skipped_);
    }
  }
  return {};
}

auto engine::register_activities(state& runtime) -> std::expected<void, error> {
  // Created FIRST: registrations below bind handlers to these executors by
  // reference, and a reference to a not-yet-created executor is a reference
  // to null, which segfaulted the first command.exec launch (task 6937).
  runtime._executor    = std::make_unique<async::thread_executor>();
  runtime._io_executor = std::make_unique<async::io_executor>();
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("register_activities");
  }
  const auto& configuration = runtime._configuration;
  // Same continuous console-terminal projection hook the repositories were built
  // with in build_repositories; rebuilt here (byte-for-byte identical: it captures
  // only the notifier and console-engine pointers) because engine::state carries no
  // slot to thread the closure across phase boundaries.
  auto make_hook = [notifier = runtime._notifier.get(), consoles = runtime._consoles.get()](std::string_view run_id,
                                                                                            std::uint64_t    sequence) {
    notifier->publish(run_id, sequence);
    if (auto reconciled = consoles->reconcile(); !reconciled) {
      etc::log::error("continuous console terminal projection failed after run {} event {}: {}", run_id, sequence,
                      reconciled.error().message());
    }
  };
  runtime._activities = std::make_unique<store::activity_repository>(*runtime._database, make_hook);
  runtime._evaluators = std::make_unique<workflow::evaluator_registry>();
  auto registered     = runtime._evaluators->register_evaluator(workflow::evaluator_registration{
      .engine_version_ = "fake-1",
      .handler_        = fake_workflow,
  });
  if (!registered) {
    return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
  }
  for (const auto api : {lua::host_api::completion_v0, lua::host_api::durable_v1, lua::host_api::durable_v2}) {
    auto evaluator = lua::make_evaluator(api);
    if (!evaluator) {
      return std::unexpected(error(error_code::registration, evaluator.error()));
    }
    registered = runtime._evaluators->register_evaluator(workflow::evaluator_registration{
        .engine_version_ = std::string(lua::engine_version(api)),
        .handler_        = std::move(*evaluator),
    });
    if (!registered) {
      return std::unexpected(error(error_code::registration, std::string(registered.error().message())));
    }
  }
  auto chat_workflow_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::builtin_chat_workflow, [&runtime]() -> std::expected<void, std::string> {
        if (!runtime._workflows) {
          return std::unexpected("workflow repository is not registered");
        }
        auto definition = runtime._workflows->definition(store::interactive_chat_workflow_definition_id);
        if (!definition) {
          return std::unexpected(std::string(definition.error().message()));
        }
        if (!*definition) {
          return std::unexpected("frozen workflow definition is missing");
        }
        const auto& frozen = **definition;
        if (frozen.name_ != store::interactive_chat_workflow_name ||
            frozen.version_ != store::interactive_chat_workflow_version ||
            frozen.source_ != store::interactive_chat_workflow_source ||
            frozen.source_sha256_ != store::interactive_chat_workflow_source_sha256 || frozen.lua_version_ != "5.5" ||
            frozen.engine_version_ != lua::engine_version(lua::host_api::durable_v1) ||
            frozen.capabilities_json_ != store::interactive_chat_workflow_capabilities ||
            frozen.default_policy_json_ != store::interactive_chat_workflow_default_policy ||
            frozen.origin_ != store::workflow_origin::builtin || frozen.created_by_session_id_) {
          return std::unexpected("frozen workflow definition contract does not match selected version 3");
        }
        return {};
      });
  if (!chat_workflow_probe) {
    return std::unexpected(error(error_code::registration,
                                 std::format("register builtin chat workflow prerequisite: {}", chat_workflow_probe.error())));
  }
  auto prompt_compilation_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::prompt_compilation, [&runtime]() -> std::expected<void, std::string> {
        if (!runtime._consoles) {
          return std::unexpected("console context compiler is not registered");
        }
        auto ready = runtime._consoles->prompt_compilation_ready();
        if (!ready) {
          return std::unexpected(std::string(ready.error().message()));
        }
        return {};
      });
  if (!prompt_compilation_probe) {
    return std::unexpected(error(error_code::registration,
                                 std::format("register prompt compilation prerequisite: {}", prompt_compilation_probe.error())));
  }
  auto workflow_worker = workflow::workflow_worker::create(
      *runtime._workflows, *runtime._activities, *runtime._evaluators, utc_now, [&runtime] { return runtime._identifiers(); },
      runtime._interactions.get());
  if (!workflow_worker) {
    return std::unexpected(error(error_code::execution, std::string(workflow_worker.error().message())));
  }
  runtime._workflow_worker = std::make_unique<workflow::workflow_worker>(std::move(*workflow_worker));

  runtime._registry = std::make_unique<activity::activity_registry>();

  // The stock `command.exec` descriptors, gated on a configured policy for the
  // same reason the extension registry is gated on `bundles_dir` (ADR-0052,
  // ADR-0056): a daemon that grants no commands keeps exactly its previous
  // composition rather than advertising an activity it can dispatch nothing
  // through.
  //
  // ORDER IS LOAD-BEARING. The policy is validated, then projected, then the
  // descriptors are registered. Migration 0031 refuses an execution naming a
  // revision nobody projected, so projecting before serving is the only way
  // that ordering can hold; and a malformed policy fails startup BY NAME
  // rather than leaving a silently smaller allowlist (ADR-0055's posture for
  // a malformed bundle).
  if (!configuration.command_policy_path_.empty()) {
    std::ifstream      source(configuration.command_policy_path_, std::ios::binary);
    std::ostringstream buffer;
    buffer << source.rdbuf();
    if (!source.good() && !source.eof()) {
      return std::unexpected(error(error_code::registration,
                                   std::format("cannot read command policy {}", configuration.command_policy_path_.string())));
    }

    auto policy = exec::parse_command_policy(buffer.str());
    if (!policy) {
      // Named entry first, because that is what the author can act on.
      return std::unexpected(
          error(error_code::registration,
                policy.error().entry_name_.empty()
                    ? std::format("command policy {}: {}", configuration.command_policy_path_.string(), policy.error().message_)
                    : std::format("command policy {} entry '{}': {}", configuration.command_policy_path_.string(),
                                  policy.error().entry_name_, policy.error().message_)));
    }

    const auto daemon_directory = configuration.command_policy_path_.parent_path();
    // Every entry's binary is resolved now, so an entry that grants nothing
    // is a startup failure rather than a puzzle at the call site.
    for (const auto& entry : policy->entries_) {
      if (auto resolved = exec::resolve_binary(entry, daemon_directory); !resolved) {
        return std::unexpected(
            error(error_code::registration,
                  std::format("command policy entry '{}': {}", resolved.error().entry_name_, resolved.error().message_)));
      }
    }

    store::command_policy_repository policies(*runtime._database);
    auto                             projected =
        policies.project(runtime._identifiers(), "command.exec", policy->canonical_json_, policy->digest_, utc_now());
    if (!projected) {
      return std::unexpected(
          error(error_code::registration, std::format("project command policy: {}", projected.error().message())));
    }
    etc::log::info("Command policy revision {} projected from {} ({} entr{}, digest {})", projected->policy_.revision_,
                   configuration.command_policy_path_.string(), policy->entries_.size(),
                   policy->entries_.size() == 1U ? "y" : "ies", policy->digest_);

    // Registered in the EXTENSION registry, not straight into the activity
    // registry. The contract-resolving Lua surface looks descriptors up there
    // (`lua::make_contract_resolver` -> `registry::find_descriptor`), so a
    // descriptor present only in the activity registry is dispatchable but
    // invisible to a workflow — refused as an unknown contract when a resolver
    // is composed, and scheduled with the placeholder `pure` when none is,
    // which is exactly the caller-chosen effect the two descriptors prevent.
    //
    // Everything downstream then happens on the existing path below: contract
    // rows are recorded, each descriptor is adapted into an activity
    // registration, and the resolver is built over the same registry.
    if (!runtime._configuration.extensions_) {
      // Composed here for the same reason ADR-0056 composes one for bundles:
      // the contract-resolving evaluators are gated on the registry EXISTING,
      // so a daemon that grants commands must have one.
      runtime._configuration.extensions_ = std::make_shared<extension::registry>();
    }
    // Both contract versions stay registered (decision 1155): v1 for
    // workflows pinned to it, v2 for a leased, owner-resolved workspace.
    for (const auto& [kind, version] : {std::pair{command_exec::descriptor_kind::read, std::uint32_t{1}},
                                        std::pair{command_exec::descriptor_kind::write, std::uint32_t{1}},
                                        std::pair{command_exec::descriptor_kind::read, command_exec::latest_contract_version},
                                        std::pair{command_exec::descriptor_kind::write, command_exec::latest_contract_version}}) {
      auto       stock_descriptor = command_exec::descriptor(kind, version);
      const auto qualified        = stock_descriptor.qualified_name();
      // Named for what it is rather than `registered`, which an enclosing
      // evaluator registration already holds in this function.
      auto stock_registered = runtime._configuration.extensions_->register_extension(
          stock_descriptor,
          command_exec::extension_factory(
              kind,
              command_exec::handler_settings{.policy_           = *policy,
                                             .daemon_directory_ = daemon_directory,
                                             .deadline_         = std::chrono::seconds{120},
                                             .output_limit_     = 1U << 20U,
                                             // Every launch leaves a ledger row naming the
                                             // revision projected just above (task 6937).
                                             .ledger_        = store::options{.path_ = runtime._database->path()},
                                             .policy_digest_ = policy->digest_},
              version),
          *runtime._executor);
      if (!stock_registered) {
        return std::unexpected(
            error(error_code::registration, std::format("register {}: {}", qualified, stock_registered.error().message())));
      }
      // The allowlist IS the grant, so the descriptor requires no capability
      // and the authorized set is empty — which `authorize` requires to equal
      // the declared set exactly.
      if (auto authorized = runtime._configuration.extensions_->authorize(qualified, {}); !authorized) {
        return std::unexpected(
            error(error_code::registration, std::format("authorize {}: {}", qualified, authorized.error().message())));
      }
    }
  }

  // The provider family (plan 1045 M2), gated on configured providers for the
  // same reason `command.exec` is gated on a policy: a daemon that names no
  // vendor keeps exactly its previous composition.
  //
  // Per vendor, ORDER IS LOAD-BEARING, as above: probe, project, register.
  // The probe runs once, here (tech spec D15). An unavailable vendor (missing
  // CLI, version outside its range) is logged and still registered, carrying
  // the verdict, so a workflow naming it gets a classified refusal
  // (`version_unsupported` or `spawn_failed`) with no ledger row, rather than
  // an unknown contract. Each vendor's secret-free configuration is projected
  // as the policy its ledger rows name (ADR-0065) before anything can launch
  // it.
  if (configuration.providers_ && !configuration.providers_->providers_.empty()) {
    if (!runtime._configuration.extensions_) {
      runtime._configuration.extensions_ = std::make_shared<extension::registry>();
    }
    // Daemon-owned scratch, one directory per attempt. Emptied at startup: an
    // attempt directory that outlived its daemon holds only a dead launch's
    // HOME and temp files.
    const auto      attempts_root = runtime._database->path().parent_path() / "provider-attempts";
    std::error_code prepared;
    std::filesystem::remove_all(attempts_root, prepared);
    std::filesystem::create_directories(attempts_root, prepared);
    // Transcripts are evidence, so unlike attempt scratch they survive a
    // restart. Owner-only: they are scrubbed of credentials, not of what the
    // agent read in the workspace.
    const auto transcripts_root = runtime._database->path().parent_path() / "provider-transcripts";
    if (!prepared) {
      std::filesystem::create_directories(transcripts_root, prepared);
    }
    if (!prepared) {
      std::filesystem::permissions(transcripts_root, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                                   prepared);
    }
    if (prepared) {
      return std::unexpected(error(error_code::registration, std::format("prepare provider attempt directory {}: {}",
                                                                         attempts_root.string(), prepared.message())));
    }
    store::command_policy_repository              policies(*runtime._database);
    std::vector<service::provider_readiness_view> readiness_views;
    for (const auto& settings : configuration.providers_->providers_) {
      auto vendor_descriptor = provider::descriptor(settings.vendor_);
      if (!vendor_descriptor) {
        return std::unexpected(error(error_code::registration, vendor_descriptor.error()));
      }
      const auto qualified = vendor_descriptor->qualified_name();
      // Containerised (tech spec D3, ADR-0040's rule for git.local.read):
      // registered so the contract is KNOWN, never authorized, so it is not
      // advertised and a workflow naming it is refused as unauthorized, a
      // terminal authority violation. Nothing is probed or projected; the
      // image has no vendor CLIs to run.
      if (configuration.containerised_) {
        auto refused = runtime._configuration.extensions_->register_extension(
            std::move(*vendor_descriptor),
            provider::extension_factory(provider::host_settings{
                .settings_         = settings,
                .database_         = store::options{.path_ = runtime._database->path()},
                .attempts_root_    = attempts_root,
                .transcripts_root_ = {},
                .policy_digest_    = {},
                .readiness_        = provider::vendor_readiness{.available_  = false,
                                                                .version_    = std::nullopt,
                                                                .diagnostic_ = "not available in the containerised topology"}}),
            *runtime._executor);
        if (!refused) {
          return std::unexpected(
              error(error_code::registration, std::format("register {}: {}", qualified, refused.error().message())));
        }
        etc::log::info("Provider {} is not advertised: the containerised topology admits no provider activities", qualified);
        continue;
      }
      const auto readiness = provider::probe_vendor(settings);
      if (!readiness.available_) {
        etc::log::warn("Provider {} is unavailable; its activities will be refused: {}", qualified, readiness.diagnostic_);
      }
      // Published for Health once the loop ends (decision 1158).
      readiness_views.push_back(service::provider_readiness_view{
          .vendor_        = settings.vendor_,
          .available_     = readiness.available_,
          .version_       = readiness.version_,
          .version_range_ = std::format("[{}, {})", settings.version_range_.at_least_, settings.version_range_.below_),
          .diagnostic_    = readiness.available_ ? std::string{} : readiness.diagnostic_});
      const auto policy_json   = provider::provider_policy_json(settings);
      const auto policy_digest = crypto::sha256_hex(policy_json);
      auto projected = policies.project(runtime._identifiers(), provider::provider_policy_entry(settings.vendor_), policy_json,
                                        policy_digest, utc_now());
      if (!projected) {
        return std::unexpected(
            error(error_code::registration, std::format("project {} policy: {}", qualified, projected.error().message())));
      }
      auto vendor_registered = runtime._configuration.extensions_->register_extension(
          std::move(*vendor_descriptor),
          provider::extension_factory(
              provider::host_settings{.settings_         = settings,
                                      .database_         = store::options{.path_ = runtime._database->path()},
                                      .attempts_root_    = attempts_root,
                                      .transcripts_root_ = transcripts_root,
                                      .policy_digest_    = policy_digest,
                                      .readiness_        = readiness,
                                      // ADR-0070: configured, or what the probe admitted.
                                      .usage_trusted_ = settings.usage_trusted_.value_or(readiness.available_)}),
          *runtime._executor);
      if (!vendor_registered) {
        return std::unexpected(
            error(error_code::registration, std::format("register {}: {}", qualified, vendor_registered.error().message())));
      }
      // The capability a workflow must ALSO be granted (ADR-0068): the
      // registry authorizes the host, the definition's grants authorize the
      // workflow.
      if (auto authorized = runtime._configuration.extensions_->authorize(qualified, {std::string(provider::capability)});
          !authorized) {
        return std::unexpected(
            error(error_code::registration, std::format("authorize {}: {}", qualified, authorized.error().message())));
      }
      etc::log::info("Provider {} registered ({} {}, policy digest {})", qualified, settings.command_.string(),
                     readiness.version_.value_or("?"), policy_digest);
    }
    if (runtime._consoles) {
      runtime._consoles->publish_provider_readiness(std::move(readiness_views));
    }
  }

  // `filesystem.workspace.read` (tech spec D11), wherever an extension
  // registry is composed. Only a bundle can be GRANTED its capability
  // (ADR-0068), and bundles are what compose a registry, so a daemon without
  // one could never let a workflow call it and keeps its composition as is.
  if (runtime._configuration.extensions_) {
    auto       read_descriptor = workspace_activity::descriptor();
    const auto qualified       = read_descriptor.qualified_name();
    auto       read_registered = runtime._configuration.extensions_->register_extension(
        std::move(read_descriptor),
        workspace_activity::extension_factory(
            workspace_activity::handler_settings{.database_ = store::options{.path_ = runtime._database->path()},
                                                 .limits_   = configuration.workspace_read_tool_limits_}),
        *runtime._executor);
    if (!read_registered) {
      return std::unexpected(
          error(error_code::registration, std::format("register {}: {}", qualified, read_registered.error().message())));
    }
    if (auto authorized = runtime._configuration.extensions_->authorize(qualified, {std::string(workspace_activity::capability)});
        !authorized) {
      return std::unexpected(
          error(error_code::registration, std::format("authorize {}: {}", qualified, authorized.error().message())));
    }

    // workspace.register / workspace.unregister (task 6704), gated on their
    // own capability (decision 1156): a bundle must be granted the power to
    // create or disable its owner's workspace roots.
    const auto registry = workspace_activity::registry_settings{.database_ = store::options{.path_ = runtime._database->path()}};
    for (auto [registry_descriptor, factory] :
         {std::pair{workspace_activity::register_descriptor(), workspace_activity::register_factory(registry)},
          std::pair{workspace_activity::unregister_descriptor(), workspace_activity::unregister_factory(registry)}}) {
      const auto registry_qualified = registry_descriptor.qualified_name();
      auto registry_registered = runtime._configuration.extensions_->register_extension(std::move(registry_descriptor),
                                                                                        std::move(factory), *runtime._executor);
      if (!registry_registered) {
        return std::unexpected(error(error_code::registration,
                                     std::format("register {}: {}", registry_qualified, registry_registered.error().message())));
      }
      if (auto authorized = runtime._configuration.extensions_->authorize(registry_qualified,
                                                                          {std::string(workspace_activity::register_capability)});
          !authorized) {
        return std::unexpected(
            error(error_code::registration, std::format("authorize {}: {}", registry_qualified, authorized.error().message())));
      }
    }
  }

  auto activity_registered = runtime._registry->register_activity(activity::activity_registration{
      .activity_type_ = "fake.echo",
      .effect_        = store::activity_effect::pure,
      .handler_       = fake_echo,
  });
  if (!activity_registered) {
    return std::unexpected(error(error_code::registration, std::string(activity_registered.error().message())));
  }
  activity_registered = runtime._registry->register_activity(activity::activity_registration{
      .activity_type_ = std::string(store::interactive_chat_response_activity_type),
      .effect_        = store::activity_effect::pure,
      .handler_       = [&runtime](activity::activity_context context) -> async::task<activity::execution_result> {
        co_await async::reschedule();
        if (!runtime._consoles) {
          co_return response_failure(
              service::console_error(service::console_error_code::unavailable, "console response engine is unavailable"));
        }
        auto committed = runtime._consoles->commit_console_response_activity({
            .activity_id_       = context.claim_.activity_.id_,
            .run_id_            = context.claim_.activity_.run_id_,
            .agent_result_json_ = context.claim_.activity_.input_json_,
            .response_entry_id_ = runtime._identifiers(),
        });
        if (!committed) {
          co_return response_failure(committed.error());
        }
        co_return activity::execution_result{
            .status_        = activity::execution_status::succeeded,
            .result_json_   = std::move(committed->result_json_),
            .error_class_   = {},
            .error_message_ = {},
            .error_json_    = std::nullopt,
            .retry_after_   = std::nullopt,
        };
      },
  });
  if (!activity_registered) {
    return std::unexpected(error(error_code::registration, std::string(activity_registered.error().message())));
  }
  auto response_activity_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::console_response_activity, [&runtime]() -> std::expected<void, std::string> {
        if (!runtime._registry) {
          return std::unexpected("activity registry is not registered");
        }
        auto registration = runtime._registry->find(store::interactive_chat_response_activity_type);
        if (!registration || registration->effect_ != store::activity_effect::pure || !registration->handler_) {
          return std::unexpected("console response activity contract is not executable");
        }
        return {};
      });
  if (!response_activity_probe) {
    return std::unexpected(error(error_code::registration, std::format("register console response activity prerequisite: {}",
                                                                       response_activity_probe.error())));
  }
  auto refreshed = runtime._model_refresh->refresh(
      {.source_         = store::model_discovery_source::startup,
       .principal_      = std::nullopt,
       .request_id_     = std::nullopt,
       .request_sha256_ = std::nullopt},
      [&runtime, &configuration]() -> std::expected<std::string, model_discovery_failure> {
        if (!configuration.model_.model_base_url_) {
          return std::unexpected(model_discovery_failure{.failure_class_ = "transport_unconfigured",
                                                         .detail_        = "model discovery transport is not configured"});
        }
        if (!runtime._model_client) {
          runtime._model_client = std::make_unique<http::client>(
              *runtime._io_executor, http::trusted_hostname_profile{.hostnames_ = configuration.model_.trusted_http_hostnames_});
        }
        async::task_scope                                         model_scope(*runtime._io_executor);
        std::optional<std::expected<http::response, http::error>> discovery;
        if (!model_scope.spawn(discover_models(*runtime._model_client, *configuration.model_.model_base_url_,
                                               configuration.model_.model_api_key_, discovery)))
          return std::unexpected(model_discovery_failure{.failure_class_ = "transport_failure",
                                                         .detail_        = "model discovery was rejected by the I/O executor"});
        const auto joined = model_scope.join();
        if (!joined.failures_.empty() || !discovery)
          return std::unexpected(
              model_discovery_failure{.failure_class_ = "transport_failure", .detail_ = "model discovery did not complete"});
        if (!*discovery)
          return std::unexpected(
              model_discovery_failure{.failure_class_ = "transport_failure", .detail_ = "model discovery transport failed"});
        if ((*discovery)->status_ < 200L || (*discovery)->status_ >= 300L)
          return std::unexpected(
              model_discovery_failure{.failure_class_ = "http_failure",
                                      .detail_        = std::format("model discovery returned HTTP {}", (*discovery)->status_)});
        return std::move((*discovery)->body_);
      });
  if (!refreshed)
    etc::log::warn("{}; daemon continuing without conversational chat", refreshed.error());
  else if (refreshed->qualified_count_ == 0U)
    etc::log::warn("{}; daemon continuing without conversational chat", runtime._model_refresh->health().detail_);
  else
    etc::log::info("CLIProxyAPI qualified {} zero-tool conversational route(s)", refreshed->qualified_count_);
  activity_registered = runtime._registry->register_activity(activity::activity_registration{
      .activity_type_ = std::string(store::interactive_chat_agent_activity_type),
      .effect_        = store::activity_effect::pure,
      .handler_       = [&runtime](activity::activity_context context) -> async::task<activity::execution_result> {
        if (!runtime._consoles) {
          co_return agent_failure("console_engine_unavailable");
        }
        co_return co_await execute_agent_run(
            std::move(context), runtime._configuration.database_factory_, *runtime._consoles, runtime._model_client.get(),
            runtime._io_executor.get(), runtime._workspace_reads.get(), runtime._configuration.model_.model_base_url_,
            runtime._configuration.model_.model_api_key_, runtime._configuration.test_.model_child_fault_,
            runtime._configuration.test_.model_http_fetch_, runtime._configuration.test_.tool_turn_fault_hook_,
            runtime._configuration.test_.agent_turn_clock_, runtime._configuration.workspace_read_tool_limits_,
            runtime._identifiers);
      },
  });
  if (!activity_registered) {
    return std::unexpected(error(error_code::registration, std::string(activity_registered.error().message())));
  }
  auto routing_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::durable_model_routing, [&runtime]() -> std::expected<void, std::string> {
        const auto evidence = runtime._chat_prerequisites->runtime_evidence();
        const auto health   = runtime._model_refresh->health();
        if (!runtime._model_client || !evidence || evidence->profile_ != "interactive.chat.default" ||
            evidence->routes_.empty()) {
          return std::unexpected(health.detail_);
        }
        return {};
      });
  if (!routing_probe)
    return std::unexpected(
        error(error_code::registration, std::format("register model routing prerequisite: {}", routing_probe.error())));
  auto session_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::agent_sessions, [&runtime]() -> std::expected<void, std::string> {
        if (!runtime._registry || !runtime._registry->find(store::interactive_chat_agent_activity_type)) {
          return std::unexpected("durable agent.run activity is not registered");
        }
        return {};
      });
  if (!session_probe)
    return std::unexpected(
        error(error_code::registration, std::format("register agent session prerequisite: {}", session_probe.error())));
  auto loop_probe = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::model_tool_loop, [&runtime]() -> std::expected<void, std::string> {
        const auto evidence = runtime._chat_prerequisites->runtime_evidence();
        if (!runtime._registry || !runtime._registry->find(store::interactive_chat_agent_activity_type) || !evidence ||
            evidence->maximum_tool_calls_ != 8U || !runtime._workspace_reads) {
          return std::unexpected("qualified bounded model/tool loop is unavailable");
        }
        return {};
      });
  if (!loop_probe)
    return std::unexpected(
        error(error_code::registration, std::format("register model loop prerequisite: {}", loop_probe.error())));
  runtime._blocking_executor = std::make_unique<async::blocking_executor>(async::blocking_executor_config{
      .worker_count_   = std::max<std::size_t>(2U, configuration.activity_supervisor_.max_concurrency_),
      .queue_capacity_ = std::max<std::size_t>(8U, configuration.activity_supervisor_.max_concurrency_ * 4U),
  });
  runtime._workspace_reads =
      std::make_unique<workspace_read_runtime>(*runtime._blocking_executor, [](const workspace_read_telemetry& event) {
        etc::log::info("workspace_read {}", workspace_read_telemetry_json(event));
      });
  // Consumer-registered extension contracts (ADR-0052). This is the whole of the runtime's part in
  // library consumption's extension story: adapt what the *host* registered into the activity registry
  // this runtime already owns, persist each frozen contract tuple, register the contract-resolving Lua
  // surface, and narrow the worker's claim filter to what this host can actually resolve.
  //
  // Every step is gated on the host having supplied a registry. With none supplied the stock daemon's
  // composition is unchanged: no adapted registration, no `lua-5.5-v3` evaluator, and an unset claim
  // filter that claims every contract exactly as before.
  std::optional<std::vector<std::string>> resolvable_contracts;
  if (configuration.extensions_) {
    const auto& extensions = *configuration.extensions_;
    // Record before adapting: a claim filter and a `durable_v3` scheduling decision both name durable
    // contract *row ids*, so the rows must exist before either can refer to them.
    auto contract_ids = extension::record_contract_ids(
        extensions, *runtime._activities, [&runtime] { return runtime._identifiers(); }, utc_now());
    if (!contract_ids) {
      return std::unexpected(
          error(error_code::registration, std::format("record extension contracts: {}", contract_ids.error().message())));
    }
    resolvable_contracts.emplace();
    resolvable_contracts->reserve(contract_ids->size());
    for (const auto& [qualified_name, contract_id] : *contract_ids) {
      auto adapted = extensions.adapt(qualified_name);
      if (!adapted) {
        return std::unexpected(
            error(error_code::registration, std::format("adapt extension {}: {}", qualified_name, adapted.error().message())));
      }
      if (auto extension_registered = runtime._registry->register_activity(std::move(*adapted)); !extension_registered) {
        return std::unexpected(error(error_code::registration, std::format("register extension {}: {}", qualified_name,
                                                                           extension_registered.error().message())));
      }
      resolvable_contracts->push_back(contract_id);
    }
    // The resolver holds a reference to the registry, and the evaluator holds the resolver, so the
    // registry must outlive both. `runtime._configuration` owns a share of it for the engine's lifetime.
    //
    // Both contract-resolving surfaces are registered on the same gate, and `lua-5.5-v4` is gated with
    // `lua-5.5-v3` rather than on the liveness surface for the reason ADR-0052 fixed for v3: a host that
    // advertises a contract-resolving version it can dispatch nothing through turns "this host does not
    // speak that version" into "this host speaks it and refuses everything". v4 *is* v3 plus the
    // journaled hold pair, so it inherits that requirement whole. Each is a separate evaluator over its
    // own frozen `host_api`, so a definition committed against v3 keeps meeting exactly the surface it
    // was admitted with (ADR-0054).
    for (const auto api : {lua::host_api::durable_v3, lua::host_api::durable_v4}) {
      auto contract_evaluator = lua::make_evaluator(api, lua::make_contract_resolver(extensions, *contract_ids));
      if (!contract_evaluator) {
        return std::unexpected(error(error_code::registration,
                                     std::format("register contract-resolving Lua evaluator: {}", contract_evaluator.error())));
      }
      if (auto evaluator_registered = runtime._evaluators->register_evaluator(workflow::evaluator_registration{
              .engine_version_ = std::string(lua::engine_version(api)),
              .handler_        = std::move(*contract_evaluator),
          });
          !evaluator_registered) {
        return std::unexpected(error(error_code::registration, std::string(evaluator_registered.error().message())));
      }
    }
    etc::log::info("Composed {} registered extension contract(s) and the lua-5.5-v3/lua-5.5-v4 host surfaces",
                   resolvable_contracts->size());
  }

  auto activity_worker = activity::activity_worker::create(
      *runtime._activities, *runtime._registry,
      activity::worker_config{
          .worker_id_          = "centuriond-local",
          .lease_duration_     = std::chrono::seconds(30),
          .heartbeat_interval_ = std::chrono::seconds(10),
          // A host that registered extensions claims only the pinned contracts it can resolve, so an
          // activity pinned to a contract this host does not implement is never claimed, leased,
          // dispatched, or failed (ADR-0044). A legacy activity that pinned no contract stays claimable
          // either way -- the durable filter is `contract_id IS NULL OR contract_id IN (...)`.
          .resolvable_contracts_ =
              resolvable_contracts
                  ? std::function<std::vector<std::string>()>{[contracts = *resolvable_contracts] { return contracts; }}
                  : std::function<std::vector<std::string>()>{},
      },
      utc_now, [&runtime] { return runtime._identifiers(); });
  if (!activity_worker) {
    return std::unexpected(error(error_code::execution, std::string(activity_worker.error().message())));
  }
  runtime._activity_worker = std::make_unique<activity::activity_worker>(std::move(*activity_worker));
  auto lua_probe           = runtime._chat_prerequisites->register_probe(
      service::chat_prerequisite::deterministic_lua_activities, [&runtime]() -> std::expected<void, std::string> {
        if (!runtime._activities || !runtime._evaluators || !runtime._workflow_worker || !runtime._activity_worker ||
            !runtime._evaluators->find("lua-5.5-v1")) {
          return std::unexpected("durable Lua evaluator/activity runtime is not registered");
        }
        return {};
      });
  if (!lua_probe) {
    return std::unexpected(
        error(error_code::registration, std::format("register conversational Lua prerequisite: {}", lua_probe.error())));
  }
  return {};
}

namespace {

/**
 * Report what a recovery scan found and settle anything its evidence already proves.
 *
 * Recovery can only park work whose external effect it cannot classify; deciding what the durable
 * evidence proves about that work is ADR-0045's reconciliation, and it belongs above
 * `centurion.activity`. A reconciliation failure is logged rather than propagated: parked work
 * staying parked is the safe outcome, and failing the supervisor would stop unrelated healthy work.
 */
auto settle_recovered_activities(store::activity_repository& activities, const std::function<std::string()>& identifiers,
                                 const store::activity_recovery& recovered) -> void {
  if (recovered.retryable_ != 0U || recovered.reconciliation_required_ != 0U) {
    etc::log::info("Activity recovery: {} returned to pending, {} awaiting reconciliation ({} with proven outcomes, "
                   "{} with an admitted effect of unknown outcome)",
                   recovered.retryable_, recovered.reconciliation_required_, recovered.proven_, recovered.admitted_effects_);
  }
  auto settled = extension::reconcile_recovered_activities(activities, identifiers, utc_now(), 64U);
  if (!settled) {
    etc::log::warn("Extension reconciliation could not read parked activities: {}", settled.error().message());
    return;
  }
  if (settled->inspected_ != 0U) {
    etc::log::info("Extension reconciliation inspected {} parked activities: {} proven outcomes accepted, "
                   "{} still awaiting resolution",
                   settled->inspected_, settled->accepted_, settled->awaiting_);
  }
}

} // namespace

auto engine::drain_once(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("drain_once");
  }
  auto recovered = runtime._activities->recover_expired(utc_now());
  auto fired     = runtime._activities->fire_due_timers(utc_now());
  if (!recovered || !fired) {
    return std::unexpected(error(error_code::recovery,
                                 !recovered ? std::string(recovered.error().message()) : std::string(fired.error().message())));
  }
  settle_recovered_activities(*runtime._activities, [&runtime] { return runtime._identifiers(); }, *recovered);
  async::task_scope work(*runtime._executor);
  while (true) {
    auto workflow_dispatched = runtime._workflow_worker->dispatch_one(work);
    if (!workflow_dispatched) {
      return std::unexpected(error(error_code::execution, std::string(workflow_dispatched.error().message())));
    }
    if (auto joined = work.join(); !joined.failures_.empty()) {
      return std::unexpected(error(error_code::execution, "workflow worker failed during one-pass execution"));
    }
    auto activity_dispatched = runtime._activity_worker->dispatch_one(work);
    if (!activity_dispatched) {
      return std::unexpected(error(error_code::execution, std::string(activity_dispatched.error().message())));
    }
    if (auto joined = work.join(); !joined.failures_.empty()) {
      return std::unexpected(error(error_code::execution, "activity worker failed during one-pass execution"));
    }
    if (!*workflow_dispatched && !*activity_dispatched) {
      break;
    }
  }
  return {};
}

auto engine::wire_supervisors(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("wire_supervisors");
  }
  const auto& configuration = runtime._configuration;
  // Every recovery scan is immediately followed by the reconciliation that reads what the parked
  // work's durable evidence proves, so a proven outcome is accepted rather than parked forever.
  auto activity_supervision            = configuration.activity_supervisor_;
  activity_supervision.after_recovery_ = [&runtime](store::activity_recovery recovered) {
    settle_recovered_activities(*runtime._activities, [&runtime] { return runtime._identifiers(); }, recovered);
  };
  auto activity_supervisor = activity::activity_supervisor::create(*runtime._activities, *runtime._activity_worker,
                                                                   std::move(activity_supervision), utc_now, *runtime._executor);
  if (!activity_supervisor) {
    return std::unexpected(error(error_code::execution, std::string(activity_supervisor.error().message())));
  }
  runtime._activity_supervisor              = std::make_unique<activity::activity_supervisor>(std::move(*activity_supervisor));
  auto workflow_configuration               = configuration.workflow_supervisor_;
  workflow_configuration.notifier_          = runtime._notifier.get();
  workflow_configuration.control_reconcile_ = [&runtime]() -> std::expected<void, std::string> {
    auto controlled = reconcile_run_controls(*runtime._run_controls, *runtime._workflow_worker, *runtime._activity_worker,
                                             runtime._identifiers);
    if (!controlled)
      return controlled;
    auto recovered = runtime._interactions->pending_for_recovery(100);
    if (!recovered)
      return std::unexpected(std::string(recovered.error().message()));
    auto expired = runtime._interactions->expire_due(utc_now(), 100, [&runtime](const store::interaction&, std::string_view) {
      return std::expected<std::string, store::error>{runtime._identifiers()};
    });
    if (!expired)
      return std::unexpected(std::string(expired.error().message()));
    return {};
  };
  auto workflow_supervisor =
      workflow::workflow_supervisor::create(*runtime._workflow_worker, std::move(workflow_configuration), *runtime._executor);
  if (!workflow_supervisor) {
    return std::unexpected(error(error_code::execution, std::string(workflow_supervisor.error().message())));
  }
  runtime._workflow_supervisor = std::make_unique<workflow::workflow_supervisor>(std::move(*workflow_supervisor));
  runtime._activity_outcome    = std::make_shared<std::optional<std::expected<void, activity::error>>>();
  runtime._workflow_outcome    = std::make_shared<std::optional<std::expected<void, workflow::error>>>();
  runtime._outcome_mutex       = std::make_shared<std::mutex>();
  runtime._daemon_scope        = std::make_unique<async::task_scope>(*runtime._executor);
  if (!runtime._daemon_scope->spawn(run_supervisor(*runtime._activity_supervisor, runtime._activity_outcome,
                                                   runtime._outcome_mutex, configuration.on_supervisor_terminal_))) {
    return std::unexpected(error(error_code::scope_stopped, "daemon scope rejected the activity supervisor"));
  }
  if (!runtime._daemon_scope->spawn(run_supervisor(*runtime._workflow_supervisor, runtime._workflow_outcome,
                                                   runtime._outcome_mutex, configuration.on_supervisor_terminal_))) {
    return std::unexpected(error(error_code::scope_stopped, "daemon scope rejected the workflow supervisor"));
  }
  if (!runtime._daemon_scope->spawn(
          run_console_projection(*runtime._consoles, configuration.console_projection_poll_interval_))) {
    return std::unexpected(error(error_code::scope_stopped, "daemon scope rejected the continuous console terminal projector"));
  }
  return {};
}

// The composition seam `runtime_configuration` publishes and the seam the listeners consume are
// required to be *one* type, not two that happen to be convertible. `centurion::runtime` cannot
// name `service::admission_probe` in a public module interface -- `admission.hpp` belongs to a
// privately linked library -- so the public alias is spelled in `std` terms, and this is what keeps
// the two spellings honest. A change to either shape fails the build here, at the only place that
// converts between them, rather than leaving the daemon quietly composing a probe the listeners no
// longer read (ADR-0053).
static_assert(std::is_same_v<admission_probe, service::admission_probe>,
              "runtime_configuration::admission_probe_ must be the same type the listeners take");
static_assert(std::is_same_v<quiescence_probe, service::quiescence_probe>,
              "runtime_configuration::quiescence_probe_ must be the same type the listeners take");

// The liveness label charset is spelled twice, once in `centurion.daemon`'s `:liveness` partition and
// once in `centurion.workflow`, because neither may import the other: the partition imports `std`
// alone so that carrying it costs `centurion::runtime` no link edge, and `centurion.workflow` sits
// below `centurion.daemon` entirely. This translation unit is the only one that can see both, so the
// agreement is asserted here over all 256 byte values rather than left to two comments to remember.
// A divergence would let `centurion.workflow` journal a label that `liveness_hold_key` then refuses
// -- a hold recorded in durable history that recovery can never re-establish.
static_assert(
    [] {
      for (int byte = 0; byte < 256; ++byte) {
        const auto value = static_cast<char>(static_cast<unsigned char>(byte));
        if (is_permitted_liveness_byte(value) != workflow::is_permitted_liveness_byte(value)) {
          return false;
        }
      }
      return true;
    }(),
    "the liveness label charset must be identical in centurion.daemon and centurion.workflow");
static_assert(max_liveness_label_bytes == workflow::max_liveness_label_bytes,
              "the liveness label byte bound must be identical in centurion.daemon and centurion.workflow");

auto reconcile_liveness_from_history(const store::workflow_repository& workflows, liveness_hold_table& table,
                                     liveness_journal_cursors& cursors) -> std::expected<std::size_t, std::string> {
  const auto redacted = [](std::string text) {
    constexpr std::size_t max_detail_bytes = 240U;
    if (text.size() > max_detail_bytes) {
      text.resize(max_detail_bytes);
    }
    return std::unexpected(std::move(text));
  };
  auto runs = workflows.non_terminal_runs();
  if (!runs) {
    return redacted(std::string(runs.error().message()));
  }
  // Retained first. A run that has reached any terminal status is simply absent from this set, so
  // dropping everything outside it is what releases a hold at run termination by every path at once.
  // This is the same query `host::observe_retirement_evidence` reads, so the two cannot disagree
  // about which runs are live.
  std::set<std::string, std::less<>> live;
  for (const auto& run : *runs) {
    live.insert(run.id_);
  }
  table.retain_only(live);
  for (auto cursor = cursors.begin(); cursor != cursors.end();) {
    cursor = live.contains(cursor->first) ? std::next(cursor) : cursors.erase(cursor);
  }

  for (const auto& run : *runs) {
    const auto cursor = cursors.find(run.id_);
    if (cursor != cursors.end() && cursor->second == run.last_event_sequence_) {
      continue;
    }
    auto history = workflows.events(run.id_);
    if (!history) {
      return redacted(std::string(history.error().message()));
    }
    auto journal = workflow::parse_liveness_journal(*history);
    if (!journal) {
      return redacted(std::string(journal.error().message()));
    }
    std::vector<liveness_journal_entry> entries;
    entries.reserve(journal->size());
    for (const auto& decision : *journal) {
      entries.push_back(liveness_journal_entry{.label_ = decision.label_, .acquire_ = decision.acquire_});
    }
    auto applied = table.reconcile(run.id_, derive_liveness_labels(entries));
    if (!applied) {
      return redacted(std::move(applied.error()));
    }
    if (*applied != 0U) {
      etc::log::info("Derived {} Lua liveness hold(s) for run {} from durable history", *applied, run.id_);
    }
    cursors.insert_or_assign(run.id_, run.last_event_sequence_);
  }
  return table.size();
}

auto engine::start_transport(state& runtime) -> std::expected<void, error> {
  if (runtime._configuration.test_.on_phase_enter_) {
    runtime._configuration.test_.on_phase_enter_("start_transport");
  }
  const auto& configuration = runtime._configuration;
  if (configuration.transport_.enabled_) {
    if (configuration.transport_.poll_interval_ <= std::chrono::milliseconds::zero()) {
      return std::unexpected(
          error(error_code::invalid_configuration, "enabled transport requires a positive follow poll interval"));
    }
    if (configuration.transport_.port_ == 0 || configuration.transport_.token_.empty()) {
      return std::unexpected(
          error(error_code::invalid_configuration, "enabled listener requires a resolved port and bearer token"));
    }
    auto listener = service::tcp_listener::create(service::tcp_listener::config{
        .database_path_        = configuration.database_factory_->database_path(),
        .database_factory_     = service::database_factory_handle{configuration.database_factory_},
        .port_                 = configuration.transport_.port_,
        .notifier_             = runtime._notifier.get(),
        .poll_interval_        = configuration.transport_.poll_interval_,
        .artifact_chunk_bytes_ = configuration.service_plane_.limits_.artifact_chunk_bytes_,
        .artifact_total_bytes_ = configuration.service_plane_.limits_.artifact_total_bytes_,
        .expected_token_       = configuration.transport_.token_,
        .io_executor_          = runtime._io_executor.get(),
        .blocking_executor_    = runtime._blocking_executor.get(),
        .writer_executor_      = runtime._executor.get(),
        .console_engine_       = runtime._consoles.get(),
        // The advertisement opt-in, carried to the one place that composes the
        // workspace capability probe. Nothing else in the listener reads it.
        .workspace_tools_enabled_ = configuration.workspace_tools_enabled_,
        .run_policy_snapshot_     = configuration.run_policy_snapshot_,
        .run_budget_snapshot_     = configuration.run_budget_snapshot_,
        .control_signal_ =
            [&runtime](std::string_view run_id, bool stop_workflow, bool stop_activities) {
              if (stop_workflow && runtime._workflow_worker)
                runtime._workflow_worker->request_stop(run_id);
              if (stop_activities && runtime._activity_worker)
                runtime._activity_worker->request_stop_run(run_id);
            },
        .bind_all_interfaces_ = configuration.transport_.bind_all_interfaces_,
        // The composition root's gate, now reaching the transport that serves
        // PauseRun, ResumeRun and AnswerInteraction — durable writes reachable by
        // no other transport, and covered by no lease anywhere before task 6742.
        // Both probes are forwarded or neither is; `tcp_listener::create` refuses
        // the half-wired pair rather than draining against half a boundary.
        .admission_  = configuration.admission_probe_,
        .quiescence_ = configuration.quiescence_probe_,
    });
    if (!listener) {
      return std::unexpected(error(error_code::listener, std::format("start loopback TCP listener: {}", listener.error())));
    }
    runtime._listener = std::move(*listener);
    etc::log::info("Loopback TCP transport listening on {}:{} (loopback_only={})",
                   runtime._listener->loopback_only() ? "127.0.0.1" : "0.0.0.0", runtime._listener->port(),
                   runtime._listener->loopback_only());
  }

  // A populated local socket proves the invocation edge loaded and validated
  // the restart-bound service-plane snapshot. Embedded callers that leave the
  // default snapshot untouched therefore retain the historical no-listener
  // behavior even when constructing the runtime directly.
  const auto& service_plane = configuration.service_plane_;
  if (configuration.transport_.enabled_ && !service_plane.local_.socket_.empty()) {
    const auto& limits        = service_plane.limits_;
    const auto  database_path = configuration.database_factory_->database_path();

    auto inprocess = inprocess_server::create(inprocess_server::config{
        .database_path_     = database_path,
        .policy_snapshot_   = configuration.run_policy_snapshot_,
        .budget_snapshot_   = configuration.run_budget_snapshot_,
        .io_executor_       = runtime._io_executor.get(),
        .blocking_executor_ = runtime._blocking_executor.get(),
        .writer_executor_   = runtime._executor.get(),
        .max_inflight_      = limits.concurrent_rpcs_,
        .drain_deadline_    = limits.shutdown_drain_,
        // The composition root's gate. StartRun is the only durable mutation this adapter
        // serves, and it takes both lease classes: the admission decision inside `run_service`
        // and the quiescence wait at this arm (task 6743).
        .admission_  = configuration.admission_probe_,
        .quiescence_ = configuration.quiescence_probe_,
    });
    if (!inprocess) {
      return std::unexpected(error(error_code::listener, std::format("start in-process gRPC listener: {}", inprocess.error())));
    }
    runtime._inprocess_server = std::move(*inprocess);
    etc::log::info("In-process gRPC transport ready");

    if (service_plane.local_.enabled_) {
      auto local = unix_listener::create(unix_listener::config{
          .socket_            = service_plane.local_.socket_,
          .principal_         = service_plane.local_.principal_,
          .scopes_            = service_plane.local_.scopes_,
          .database_path_     = database_path,
          .policy_snapshot_   = configuration.run_policy_snapshot_,
          .budget_snapshot_   = configuration.run_budget_snapshot_,
          .io_executor_       = runtime._io_executor.get(),
          .blocking_executor_ = runtime._blocking_executor.get(),
          .writer_executor_   = runtime._executor.get(),
          // The daemon-shared console engine/notifier: the Unix console follow
          // needs the same notifier the TLS follow uses, or it degrades to a
          // call-local replay-only fallback that never sees a live entry.
          .console_engine_   = runtime._consoles.get(),
          .subscriber_items_ = limits.subscriber_items_,
          .subscriber_bytes_ = limits.subscriber_bytes_,
          .max_inflight_     = limits.concurrent_rpcs_,
          .drain_deadline_   = limits.shutdown_drain_,
          // The composition root's gate. Both probes are forwarded or neither is: a listener that
          // took only one would drain against half a boundary. Copies rather than moves because
          // `start_transport` composes four listeners from the same configuration — the loopback
          // TCP listener above (task 6742) and the in-process adapter and TLS listener below (task
          // 6743) all take the same pair.
          .admission_  = configuration.admission_probe_,
          .quiescence_ = configuration.quiescence_probe_,
      });
      if (!local) {
        return std::unexpected(
            error(error_code::listener, std::format("start owner-only Unix gRPC listener: {}", local.error())));
      }
      runtime._unix_listener = std::move(*local);
      etc::log::info("Owner-only Unix gRPC transport listening on {}", runtime._unix_listener->socket_path().string());
    }

    if (tls_listener::remote_admission_enabled(service_plane)) {
      auto remote = tls_listener::create(tls_listener::config{
          .snapshot_          = &service_plane,
          .database_path_     = database_path,
          .policy_snapshot_   = configuration.run_policy_snapshot_,
          .budget_snapshot_   = configuration.run_budget_snapshot_,
          .io_executor_       = runtime._io_executor.get(),
          .blocking_executor_ = runtime._blocking_executor.get(),
          .writer_executor_   = runtime._executor.get(),
          .console_engine_    = runtime._consoles.get(),
          .max_inflight_      = limits.concurrent_rpcs_,
          .drain_deadline_    = limits.shutdown_drain_,
          // The composition root's gate, reaching the last of the four transports. The remote
          // plane serves the artifact upload lifecycle, whose chunks are durable writes against
          // existing state that no admission lease covers (task 6743).
          .admission_  = configuration.admission_probe_,
          .quiescence_ = configuration.quiescence_probe_,
      });
      if (!remote) {
        return std::unexpected(error(error_code::listener, std::format("start remote TLS gRPC listener: {}", remote.error())));
      }
      runtime._remote_listener = std::move(*remote);
      etc::log::info("Remote TLS gRPC transport listening on {} (port {})", runtime._remote_listener->bind_endpoint(),
                     runtime._remote_listener->bound_port());
    }
  }
  return {};
}

auto engine::initialize() -> std::expected<void, error> {
  auto& runtime = *_state;
  if (runtime._initialized) {
    return std::unexpected(error(error_code::invalid_state, "daemon engine is already initialized"));
  }
  // Both host-lifecycle probes or neither (decision 1096), validated before any phase runs and
  // before either probe is forwarded to a transport. Each of the four listeners refuses a
  // half-wired pair at its own construction, but only the transports a composition actually
  // enables ever reach that refusal -- and `run_mode::once` composes no transport at all. Without
  // this the "hard startup failure, not a degraded mode" contract would hold only by accident of
  // which transports happened to be on.
  // @see centurion::runtime::runtime_configuration::admission_probe_ for the joint contract.
  if (static_cast<bool>(runtime._configuration.admission_probe_) != static_cast<bool>(runtime._configuration.quiescence_probe_)) {
    return std::unexpected(
        error(error_code::invalid_configuration, "host lifecycle requires both the admission and quiescence probes or neither"));
  }
  runtime._shutdown = false;
  // Ordered phases (tech-spec 524 §2). Each acquires state in engine::state's
  // declaration order; on any phase failure the composed shutdown() below
  // releases exactly the state acquired so far, in reverse-construction order.
  // Once mode drains and stops after register_activities, before continuous
  // supervision. Migrate-only is a process-edge path and never reaches engine.
  const auto initialized = [this, &runtime]() -> std::expected<void, error> {
    if (auto phase = open_store(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    if (auto phase = seed_registries(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    if (auto phase = build_repositories(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    if (auto phase = recover_and_reconcile(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    if (auto phase = register_activities(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    if (runtime._configuration.mode_ == engine_mode::once) {
      return drain_once(runtime);
    }
    if (auto phase = wire_supervisors(runtime); !phase) {
      return std::unexpected(std::move(phase.error()));
    }
    return start_transport(runtime);
  }();

  if (!initialized) {
    auto startup_error = std::string(initialized.error().message());
    if (auto cleaned = shutdown(); !cleaned) {
      startup_error = std::format("{}; startup cleanup failed: {}", startup_error, cleaned.error().message());
    }
    return std::unexpected(error(initialized.error().code(), std::move(startup_error)));
  }
  runtime._initialized = true;
  return {};
}

auto engine::running() const -> bool {
  const auto& runtime = *_state;
  if (!runtime._daemon_scope || !runtime._outcome_mutex) {
    return false;
  }
  std::scoped_lock lock(*runtime._outcome_mutex);
  return !runtime._activity_outcome->has_value() && !runtime._workflow_outcome->has_value();
}

auto engine::shutdown() -> std::expected<void, error> {
  auto& runtime = *_state;
  if (runtime._shutdown && !runtime._database && !runtime._daemon_scope && !runtime._listener && !runtime._inprocess_server &&
      !runtime._unix_listener && !runtime._remote_listener) {
    return {};
  }
  const bool validate_supervisor_outcomes = runtime._initialized && runtime._daemon_scope != nullptr;
  runtime._shutdown                       = true;
  std::optional<std::string> shutdown_error;
  // ADR-0032 listener-first shutdown: stop admission, drain, fence late
  // completions, and join gRPC pollers before application state or executors.
  if (runtime._remote_listener) {
    runtime._remote_listener->shutdown();
    runtime._remote_listener.reset();
  }
  if (runtime._unix_listener) {
    runtime._unix_listener->shutdown();
    runtime._unix_listener.reset();
  }
  if (runtime._inprocess_server) {
    runtime._inprocess_server->shutdown();
    runtime._inprocess_server.reset();
  }
  if (runtime._listener) {
    runtime._listener->shutdown();
    runtime._listener.reset();
  }
  if (runtime._workflows) {
    runtime._workflows->clear_event_hook();
  }
  if (runtime._run_controls) {
    runtime._run_controls->clear_event_hook();
  }
  if (runtime._activities) {
    runtime._activities->clear_event_hook();
  }
  if (runtime._interactions) {
    runtime._interactions->clear_event_hook();
  }
  if (runtime._notifier) {
    runtime._notifier->quiesce();
  }
  if (runtime._daemon_scope) {
    runtime._daemon_scope->request_stop();
    auto joined = runtime._daemon_scope->join();
    if (!joined.failures_.empty()) {
      shutdown_error = "a daemon supervisor terminated with an exception";
    } else if (validate_supervisor_outcomes) {
      std::scoped_lock lock(*runtime._outcome_mutex);
      if (!runtime._activity_outcome->has_value() || !runtime._workflow_outcome->has_value()) {
        shutdown_error = "a daemon supervisor exited without an outcome";
      } else if (!runtime._activity_outcome->value().has_value()) {
        shutdown_error = std::string(runtime._activity_outcome->value().error().message());
      } else if (!runtime._workflow_outcome->value().has_value()) {
        shutdown_error = std::string(runtime._workflow_outcome->value().error().message());
      }
    }
  }

  runtime._daemon_scope.reset();
  runtime._workflow_supervisor.reset();
  runtime._activity_supervisor.reset();
  runtime._workflow_worker.reset();
  runtime._activity_worker.reset();
  runtime._model_client.reset();
  runtime._workspace_reads.reset();
  runtime._blocking_executor.reset();
  runtime._io_executor.reset();
  runtime._executor.reset();
  runtime._registry.reset();
  runtime._evaluators.reset();
  runtime._activities.reset();
  runtime._interactions.reset();
  runtime._run_controls.reset();
  runtime._workflows.reset();
  runtime._notifier.reset();
  runtime._consoles.reset();
  runtime._chat_prerequisites.reset();
  runtime._database.reset();
  runtime._activity_outcome.reset();
  runtime._workflow_outcome.reset();
  runtime._outcome_mutex.reset();
  runtime._initialized = false;

  if (shutdown_error) {
    return std::unexpected(error(error_code::shutdown, std::move(*shutdown_error)));
  }
  return {};
}

namespace {

auto to_engine_mode(run_mode mode) -> engine_mode {
  switch (mode) {
  case run_mode::continuous:
    return engine_mode::continuous;
  case run_mode::once:
    return engine_mode::once;
  case run_mode::migrate_only:
    std::unreachable();
  }
  std::unreachable();
}

auto to_engine_model_child_fault(model_child_fault fault) -> engine_model_child_fault {
  switch (fault) {
  case model_child_fault::none:
    return engine_model_child_fault::none;
  case model_child_fault::rejected:
    return engine_model_child_fault::rejected;
  case model_child_fault::exception:
    return engine_model_child_fault::exception;
  case model_child_fault::no_outcome:
    return engine_model_child_fault::no_outcome;
  }
  std::unreachable();
}

auto to_engine_configuration(runtime_configuration configuration, engine_test_config test_configuration,
                             const runtime_policy::effective_configuration& policy) -> engine_configuration {
  return engine_configuration{
      .database_factory_                 = std::move(configuration.database_factory_),
      .extensions_                       = std::move(configuration.extensions_),
      .admission_probe_                  = std::move(configuration.admission_probe_),
      .quiescence_probe_                 = std::move(configuration.quiescence_probe_),
      .mode_                             = to_engine_mode(configuration.mode_),
      .activity_supervisor_              = {.max_concurrency_ = configuration.max_activity_concurrency_,
                                            .poll_interval_   = configuration.activity_poll_interval_},
      .workflow_supervisor_              = {.max_concurrency_   = configuration.max_workflow_concurrency_,
                                            .poll_interval_     = configuration.workflow_poll_interval_,
                                            .notifier_          = nullptr,
                                            .control_reconcile_ = {}},
      .console_projection_poll_interval_ = configuration.console_projection_poll_interval_,
      .start_run_                        = configuration.start_run_,
      .start_input_json_                 = std::move(configuration.start_input_json_),
      .start_request_id_                 = std::move(configuration.start_request_id_),
      .transport_                        = std::move(configuration.transport_),
      .service_plane_                    = std::move(configuration.service_plane_),
      .model_                            = {.model_base_url_         = std::move(configuration.model_base_url_),
                                            .trusted_http_hostnames_ = std::move(configuration.trusted_http_hostnames_),
                                            .model_api_key_          = std::move(configuration.model_api_key_)},
      .test_                       = {.model_child_fault_    = to_engine_model_child_fault(test_configuration.model_child_fault_),
                                      .model_http_fetch_     = std::move(test_configuration.model_http_fetch_),
                                      .tool_turn_fault_hook_ = std::move(test_configuration.tool_turn_fault_hook_),
                                      .agent_turn_clock_     = std::move(test_configuration.agent_turn_clock_),
                                      .on_phase_enter_       = std::move(test_configuration.on_phase_enter_)},
      .command_policy_path_        = std::move(configuration.command_policy_path_),
      .providers_                  = std::move(configuration.providers_),
      .containerised_              = configuration.containerised_,
      .workspace_tools_enabled_    = configuration.workspace_tools_enabled_,
      .workspace_read_tool_limits_ = configuration.workspace_read_tool_limits_,
      .run_policy_snapshot_        = runtime_policy::policy_snapshot_json(policy),
      .run_budget_snapshot_        = runtime_policy::budget_snapshot_json(policy),
      .on_supervisor_terminal_     = std::move(configuration.on_supervisor_terminal_),
  };
}

} // namespace

auto migrate_database(std::filesystem::path database_path, std::filesystem::path migrations_path)
    -> std::expected<void, std::string> {
  if (database_path.empty()) {
    return std::unexpected("daemon configuration has an invalid database path");
  }
  if (migrations_path.empty()) {
    migrations_path = CENTURION_MIGRATIONS;
  }
  auto migration_connection = store::database::open(store::options{.path_ = database_path});
  if (!migration_connection) {
    return std::unexpected(std::string(migration_connection.error().message()));
  }
  auto migrations = store::migrator::load(migrations_path);
  if (!migrations) {
    return std::unexpected(std::string(migrations.error().message()));
  }
  auto migrated = migrations->run(*migration_connection);
  if (!migrated) {
    return std::unexpected(std::string(migrated.error().message()));
  }
  etc::log::info("SQLite ready at {} ({} migration(s) applied)", database_path.string(), *migrated);
  return {};
}

auto engine::workflows() const -> const store::workflow_repository* {
  return _state->_workflows.get();
}

auto engine::activities() const -> const store::activity_repository* {
  return _state->_activities.get();
}

// `runtime::state` is a daemon-private pimpl that owns exactly one `engine`
// (the `:core` partition's composition root). It exists so `runtime`'s own
// declaration in engine.cppm can stay free of `engine`/`engine_configuration`
// (both unexported), matching the same pattern `engine::state` uses one
// partition down. Process-lifetime concerns (the loop, signals) are the
// caller's job (src/cmd/daemon/main.cpp) — this facade owns none of them.
class runtime::state {
  friend class runtime;

  runtime_configuration   _configuration;
  engine_test_config      _test_configuration;
  std::unique_ptr<engine> _engine;
  // The liveness share is copied out of the configuration rather than read back from it:
  // `initialize()` moves the configuration into `engine_configuration`, so anything left behind is
  // a moved-from husk. Holding the share here is also what decision 1094 asks for -- the runtime
  // consumes a share of the registry the composition root owns, for the runtime's whole lifetime.
  std::shared_ptr<liveness_holds> _liveness;

public:
  state(runtime_configuration configuration, engine_test_config test_configuration)
      : _configuration(std::move(configuration)), _test_configuration(std::move(test_configuration)),
        _liveness(_configuration.liveness_holds_) {
  }
};

runtime::runtime(runtime_configuration configuration, engine_test_config test_configuration)
    : _state(std::make_unique<state>(std::move(configuration), std::move(test_configuration))) {
}

runtime::~runtime() = default;

auto runtime::initialize() -> std::expected<void, std::string> {
  if (_state->_configuration.mode_ == run_mode::migrate_only) {
    return std::unexpected("migrate-only must run through migrate_database at the invocation edge");
  }
  if (!_state->_engine) {
    auto&      configuration = _state->_configuration;
    const auto policy =
        runtime_policy::resolve_configuration(configuration.profile_configuration_, configuration.invocation_configuration_);
    if (!policy)
      return std::unexpected(std::format("runtime configuration is invalid: {}", policy.error()));
    if (!configuration.database_factory_) {
      if (auto migrated = migrate_database(configuration.database_path_, configuration.migrations_path_); !migrated) {
        return std::unexpected(std::move(migrated.error()));
      }
      const auto options              = store::options{.path_ = configuration.database_path_};
      configuration.database_factory_ = std::make_shared<database_connection_factory>(
          configuration.database_path_, [options] { return store::database::open(options); });
    }
    _state->_engine = std::make_unique<engine>(
        to_engine_configuration(std::move(configuration), std::move(_state->_test_configuration), *policy));
  }
  if (auto initialized = _state->_engine->initialize(); !initialized) {
    return std::unexpected(std::string(initialized.error().message()));
  }
  return {};
}

auto runtime::running() const -> bool {
  return _state->_engine && _state->_engine->running();
}

auto runtime::liveness() const -> const std::shared_ptr<liveness_holds>& {
  return _state->_liveness;
}

auto runtime::observe_durable(const durable_evidence_visitor& visitor) const -> bool {
  if (!visitor || !_state->_engine) {
    return false;
  }
  const auto* workflows  = _state->_engine->workflows();
  const auto* activities = _state->_engine->activities();
  // Checked, not assumed. The two repositories are built in different initialization phases --
  // `build_repositories` and `register_activities` -- so a runtime observed between them has one
  // and not the other, and a visitor invoked with `*activities` there would bind a reference to
  // null. Refusing reports *unknown*, which every caller of this already distinguishes from *none*:
  // `host::observe_retirement_evidence` is simply not called, so no retirement decision is taken,
  // and `host::shutdown_host` records `unresolved_.observed_ == false`.
  if (workflows == nullptr || activities == nullptr) {
    return false;
  }
  visitor(*workflows, *activities);
  return true;
}

auto runtime::shutdown() -> std::expected<void, std::string> {
  if (!_state->_engine) {
    return {};
  }
  if (auto stopped = _state->_engine->shutdown(); !stopped) {
    return std::unexpected(std::string(stopped.error().message()));
  }
  return {};
}

} // namespace centurion::daemon
