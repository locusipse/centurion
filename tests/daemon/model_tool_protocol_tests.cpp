/**
 * @file
 * @brief Verifies durable generalized model turns and workspace-tool continuations.
 *
 * The suite covers snapshot validation, request rendering, ordered tool admission, budgets, provider responses, fallback,
 * checkpoint reconstruction, fault boundaries, and restart-safe result reuse.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.daemon.model;
import centurion.http.sse;
import centurion.model.openai_chat;
import centurion.store;
import std;

namespace {

auto event(std::string data) -> centurion::http::sse::event {
  return centurion::http::sse::event{.type_ = "message", .data_ = std::move(data), .last_event_id_ = {}};
}

auto definition() -> centurion::store::tool_definition {
  return centurion::store::compiled_workspace_read_file_definition({});
}

auto snapshot(bool include_tool = true) -> centurion::store::agent_tool_snapshot {
  return centurion::store::agent_tool_snapshot{
      .id_              = "snapshot-1",
      .session_id_      = "session-1",
      .authority_       = include_tool ? std::optional{centurion::store::tool_snapshot_authority{
                                             .workspace_id_       = "workspace-secret-identity",
                                             .workspace_revision_ = 7U,
                                             .workspace_grant_id_ = "grant-secret-identity",
                                             .grant_revision_     = 4U,
                                         }}
                                       : std::nullopt,
      .limits_          = {},
      .snapshot_sha256_ = std::string(64U, 'a'),
      .created_at_      = {},
      .entries_ = include_tool ? std::vector{centurion::store::agent_tool_snapshot_entry{
                                     .ordinal_            = 1U,
                                     .tool_definition_id_ = std::string(centurion::store::workspace_read_file_definition_id),
                                     .definition_sha256_  = std::string(centurion::store::workspace_read_file_definition_sha256),
                                 }}
                               : std::vector<centurion::store::agent_tool_snapshot_entry>{},
  };
}

auto tool_response(std::string name      = std::string(centurion::store::workspace_read_file_tool_name),
                   std::string arguments = R"json({"path":"src/./main.cpp"})json") -> centurion::model::openai_chat::response {
  return centurion::model::openai_chat::response{
      .provider_request_id_ = "request-1",
      .model_               = "gpt-test",
      .content_             = {},
      .reasoning_summary_   = {},
      .tool_calls_ =
          {{.index_ = 0U, .id_ = "provider-call-1", .name_ = std::move(name), .arguments_json_ = std::move(arguments)}},
      .finish_reason_ = centurion::model::openai_chat::finish_reason::tool_calls,
      .usage_         = {},
  };
}

auto durable_call() -> centurion::store::tool_call {
  return centurion::store::tool_call{
      .id_                         = "logical-call-1",
      .session_id_                 = "session-1",
      .model_attempt_id_           = "attempt-1",
      .call_key_                   = "call-key-1",
      .tool_definition_id_         = std::string(centurion::store::workspace_read_file_definition_id),
      .tool_snapshot_id_           = "snapshot-1",
      .tool_name_                  = std::string(centurion::store::workspace_read_file_tool_name),
      .workspace_id_               = "workspace-secret-identity",
      .workspace_revision_         = 7U,
      .workspace_grant_id_         = "grant-secret-identity",
      .grant_revision_             = 4U,
      .effect_class_               = centurion::store::tool_effect_class::idempotent_read,
      .capability_                 = std::string(centurion::store::workspace_read_file_capability),
      .status_                     = centurion::store::tool_call_status::succeeded,
      .arguments_json_             = R"json({"offset":0,"path":"src/main.cpp"})json",
      .arguments_sha256_           = std::string(64U, 'b'),
      .generation_                 = 0U,
      .provider_call_id_           = "provider-call-1",
      .dispatch_evidence_json_     = R"json({"worker":"redacted"})json",
      .result_json_                = R"json({"content":"durable exact bytes","content_encoding":"utf8"})json",
      .result_sha256_              = std::string(64U, 'c'),
      .error_json_                 = std::nullopt,
      .authorization_json_         = R"json({"authorized":true})json",
      .reconciliation_policy_json_ = R"json({"version":1})json",
      .retention_                  = centurion::store::tool_call_retention::retained,
      .audit_hold_                 = false,
      .started_at_                 = {},
      .completed_at_               = centurion::store::timestamp{},
  };
}

} // namespace

TEST_CASE("OpenAI tool request rendering preserves zero-tool sessions and advertises one exact frozen schema",
          "[daemon][model][tool][request]") {
  const auto compiled = definition();
  auto       zero =
      centurion::daemon::render_openai_chat_request("gpt-test", R"json([{"role":"user","content":{"text":"hello"}}])json");
  REQUIRE(zero.has_value());
  CHECK(
      *zero ==
      R"json({"messages":[{"content":"hello","role":"user"}],"model":"gpt-test","stream":true,"stream_options":{"include_usage":true},"tools":[]})json");

  const auto authorized = snapshot();
  auto       rendered   = centurion::daemon::render_openai_chat_request(
      "gpt-test", R"json([{"role":"user","content":{"text":"inspect"}}])json", authorized, compiled);
  REQUIRE(rendered.has_value());
  const auto exact_tool =
      std::format(R"json("tools":[{{"function":{{"name":"workspace.read_file.v1","parameters":{}}},"type":"function"}}])json",
                  compiled.arguments_schema_json_);
  CHECK(rendered->contains(exact_tool));
  CHECK_FALSE(rendered->contains("workspace-secret-identity"));
  CHECK_FALSE(rendered->contains("grant-secret-identity"));

  const auto empty    = snapshot(false);
  auto       no_tools = centurion::daemon::render_openai_chat_request("gpt-test", "[]", empty, compiled);
  REQUIRE(no_tools.has_value());
  CHECK(no_tools->ends_with(R"json("tools":[]})json"));
}

TEST_CASE("fragmented OpenAI workspace tool call normalizes once into bounded canonical arguments",
          "[daemon][model][tool][stream]") {
  centurion::model::openai_chat::decoder decoder(
      {.max_content_bytes_ = 1024U, .max_reasoning_bytes_ = 1024U, .max_tool_argument_bytes_ = 4096U, .max_tool_calls_ = 1U});
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"request-1","model":"gpt-test","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"provider-call-1","type":"function","function":{"name":"workspace.read_file.v1","arguments":"{\"path\":\"src/."}}]},"finish_reason":null}]})json"))
          .has_value());
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"request-1","model":"gpt-test","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"/main.cpp\",\"length\":64}"}}]},"finish_reason":"tool_calls"}]})json"))
          .has_value());
  REQUIRE(decoder.push(event("[DONE]")).has_value());
  auto response = decoder.finish();
  REQUIRE(response.has_value());

  auto normalized = centurion::daemon::normalize_openai_model_response(*response, snapshot(), definition());
  REQUIRE(normalized.has_value());
  REQUIRE(normalized->tool_calls_.size() == 1U);
  CHECK(normalized->tool_calls_.front().provider_call_id_ == "provider-call-1");
  CHECK(normalized->tool_calls_.front().arguments_.normalized_path_ == "src/main.cpp");
  CHECK(normalized->tool_calls_.front().arguments_.offset_ == 0U);
  CHECK(normalized->tool_calls_.front().arguments_.length_ == 64U);
  CHECK(normalized->tool_calls_.front().canonical_arguments_json_ == R"json({"length":64,"offset":0,"path":"src/main.cpp"})json");
}

TEST_CASE("model tool protocol fails closed for unauthorized unknown parallel mixed and malformed calls",
          "[daemon][model][tool][security][SCN-1946]") {
  const auto compiled   = definition();
  const auto authorized = snapshot();

  SECTION("tool request without a frozen grant") {
    auto rejected = centurion::daemon::normalize_openai_model_response(tool_response(), snapshot(false), compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::unauthorized_tool_call);
  }
  SECTION("unknown tool name") {
    auto rejected =
        centurion::daemon::normalize_openai_model_response(tool_response("workspace.write_file.v1"), authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::unknown_tool);
  }
  SECTION("ordered batch") {
    auto response = tool_response();
    response.tool_calls_.push_back({.index_          = 1U,
                                    .id_             = "provider-call-2",
                                    .name_           = std::string(centurion::store::workspace_read_file_tool_name),
                                    .arguments_json_ = R"json({"path":"README.md"})json"});
    auto normalized = centurion::daemon::normalize_openai_model_response(response, authorized, compiled);
    REQUIRE(normalized.has_value());
    REQUIRE(normalized->tool_calls_.size() == 2U);
    CHECK(normalized->tool_calls_[0].provider_call_id_ == "provider-call-1");
    CHECK(normalized->tool_calls_[1].provider_call_id_ == "provider-call-2");
  }
  SECTION("duplicate provider call identity at another index") {
    auto response = tool_response();
    response.tool_calls_.push_back({.index_          = 1U,
                                    .id_             = "provider-call-1",
                                    .name_           = std::string(centurion::store::workspace_read_file_tool_name),
                                    .arguments_json_ = R"json({"path":"README.md"})json"});
    auto rejected = centurion::daemon::normalize_openai_model_response(response, authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::duplicate_tool_call);
  }
  SECTION("batch exceeds the frozen ceiling") {
    auto lowered                                       = authorized;
    lowered.limits_.maximum_sequential_calls_per_turn_ = 1U;
    auto response                                      = tool_response();
    response.tool_calls_.push_back({.index_          = 1U,
                                    .id_             = "provider-call-2",
                                    .name_           = std::string(centurion::store::workspace_read_file_tool_name),
                                    .arguments_json_ = R"json({"path":"README.md"})json"});
    auto rejected = centurion::daemon::normalize_openai_model_response(response, lowered, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::excess_tool_calls);
  }
  SECTION("mixed assistant content and tool call") {
    auto response     = tool_response();
    response.content_ = "untrusted mixed terminal content";
    auto rejected     = centurion::daemon::normalize_openai_model_response(response, authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::mixed_terminal_output);
  }
  SECTION("malformed arguments stay out of diagnostics") {
    constexpr std::string_view secret   = "super-secret/../../outside";
    auto                       rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"path":"super-secret/../../outside","credential":"do-not-log"})json"),
        authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
    const auto diagnostic = centurion::daemon::model_tool_protocol_error_name(rejected.error());
    CHECK(diagnostic == "invalid_arguments");
    CHECK_FALSE(diagnostic.contains(secret));
    CHECK_FALSE(diagnostic.contains("credential"));
  }
  SECTION("lowered frozen argument bounds") {
    auto lowered                        = authorized;
    lowered.limits_.maximum_path_bytes_ = 8U;
    lowered.limits_.maximum_read_bytes_ = 16U;
    auto rejected                       = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"path":"src/main.cpp","length":17})json"),
        lowered, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
}

TEST_CASE("partial and conflicting fragmented tool streams fail before daemon tool normalization",
          "[daemon][model][tool][stream][security]") {
  SECTION("partial call") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(
        decoder
            .push(event(
                R"json({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call","function":{"name":"workspace.read_file.v1","arguments":"{\"path\":"}}]},"finish_reason":"tool_calls"}]})json"))
            .has_value());
    REQUIRE(decoder.push(event("[DONE]")).has_value());
    auto rejected = decoder.finish();
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code_ == centurion::model::openai_chat::decode_error_code::invalid_shape);
  }
  SECTION("conflicting call identity") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(
        decoder
            .push(event(
                R"json({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"first","function":{"name":"workspace.read_file.v1","arguments":""}}]},"finish_reason":null}]})json"))
            .has_value());
    auto rejected = decoder.push(event(
        R"json({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"second","function":{"arguments":"{}"}}]},"finish_reason":"tool_calls"}]})json"));
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code_ == centurion::model::openai_chat::decode_error_code::invalid_shape);
  }
}

TEST_CASE("durable terminal tool result renders exact provider-neutral continuation messages",
          "[daemon][model][tool][continuation]") {
  const auto authorized = snapshot();
  const auto compiled   = definition();
  auto       messages   = centurion::daemon::model_tool_continuation(authorized, durable_call());
  REQUIRE(messages.has_value());
  CHECK((*messages)[0].role_ == centurion::daemon::model_tool_continuation_message::role::assistant_tool_call);
  CHECK((*messages)[1].role_ == centurion::daemon::model_tool_continuation_message::role::tool_result);
  CHECK((*messages)[0].call_id_ == "provider-call-1");
  CHECK((*messages)[1].canonical_payload_json_ == R"json({"content":"durable exact bytes","content_encoding":"utf8"})json");

  auto request = centurion::daemon::render_openai_chat_request(
      "gpt-test", R"json([{"role":"user","content":{"text":"inspect"}}])json", authorized, compiled, *messages);
  REQUIRE(request.has_value());
  CHECK(request->contains(R"json("role":"assistant","tool_calls")json"));
  CHECK(request->contains(R"json("role":"tool","tool_call_id":"provider-call-1")json"));
  CHECK(request->contains(R"json(durable exact bytes)json"));

  auto nonterminal    = durable_call();
  nonterminal.status_ = centurion::store::tool_call_status::dispatched;
  auto rejected       = centurion::daemon::model_tool_continuation(authorized, nonterminal);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_continuation);
}

TEST_CASE("tool request codec rejects snapshot and definition drift before provider rendering",
          "[daemon][model][tool][snapshot][security]") {
  auto authorized                           = snapshot();
  auto compiled                             = definition();
  authorized.entries_[0].definition_sha256_ = std::string(64U, 'd');
  auto rejected = centurion::daemon::render_openai_chat_request("gpt-test", "[]", authorized, compiled);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_snapshot);

  authorized                      = snapshot();
  compiled.arguments_schema_json_ = R"json({"type":"object"})json";
  rejected                        = centurion::daemon::render_openai_chat_request("gpt-test", "[]", authorized, compiled);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_snapshot);
}

TEST_CASE("float-bearing tool arguments are rejected at accept and never reach the canonical byte comparison",
          "[daemon][model][tool][security][replay]") {
  // etc::json::minify re-serializes doubles through std::format("{}") (normalizing 1.0 -> 1),
  // which disagrees byte-for-byte with the std::uint64_t std::format canonical that
  // parse_arguments emits. That divergence can only cause a spurious invalid_continuation if a
  // float ever reaches one side of the :195/:340/:341 comparisons. It cannot: the sole tool
  // schema (workspace.read_file.v1) admits only a string path and uint64 offset/length, and
  // parse_arguments rejects every float before any canonical payload is produced or persisted.
  const auto authorized = snapshot();
  const auto compiled   = definition();

  SECTION("fractional offset never becomes a stored canonical argument") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"offset":1.5,"path":"src/main.cpp"})json"),
        authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("integer-valued float syntax for offset is still rejected") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"offset":1.0,"path":"src/main.cpp"})json"),
        authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("a float-valued out-of-schema field is rejected") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"path":"src/main.cpp","temperature":0.5})json"),
        authorized, compiled);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("a valid integer call round-trips accept -> continuation with a byte-identical canonical payload") {
    auto normalized = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"length":64,"offset":0,"path":"src/main.cpp"})json"),
        authorized, compiled);
    REQUIRE(normalized.has_value());
    REQUIRE(normalized->tool_calls_.size() == 1U);
    const auto canonical = normalized->tool_calls_.front().canonical_arguments_json_;
    CHECK(canonical == R"json({"length":64,"offset":0,"path":"src/main.cpp"})json");

    // Feed the accepted canonical back through the continuation validator, which
    // re-canonicalizes the persisted payload and compares it byte-for-byte (:414, mirroring
    // the :195/:340/:341 sites). An integer-only canonical is stable under that round-trip.
    auto call            = durable_call();
    call.arguments_json_ = canonical;
    auto messages        = centurion::daemon::model_tool_continuation(authorized, call);
    REQUIRE(messages.has_value());
    CHECK((*messages)[0].canonical_payload_json_ == canonical);
  }
}

TEST_CASE("non-tool normalized responses preserve existing text stream behavior", "[daemon][model][tool][text]") {
  const centurion::model::openai_chat::response response{
      .provider_request_id_ = "request-text",
      .model_               = "gpt-test",
      .content_             = "unchanged assistant text",
      .reasoning_summary_   = "not portable",
      .tool_calls_          = {},
      .finish_reason_       = centurion::model::openai_chat::finish_reason::stop,
      .usage_               = {.input_tokens_ = 4U, .output_tokens_ = 3U, .cached_tokens_ = 1U, .total_tokens_ = 7U},
  };
  auto normalized = centurion::daemon::normalize_openai_model_response(response, snapshot(false), definition());
  REQUIRE(normalized.has_value());
  CHECK(normalized->provider_request_id_ == response.provider_request_id_);
  CHECK(normalized->model_ == response.model_);
  CHECK(normalized->content_ == response.content_);
  CHECK(normalized->finish_reason_ == response.finish_reason_);
  CHECK(normalized->usage_.total_tokens_ == 7U);
  CHECK(normalized->tool_calls_.empty());
}
