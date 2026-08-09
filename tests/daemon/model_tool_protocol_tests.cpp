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

// The surface a caller builds is the snapshot's entries resolved to compiled definitions, in
// the snapshot's own ordinal order, so every helper below builds the two together.
auto surface(bool include_tool = true) -> std::vector<centurion::store::tool_definition> {
  if (!include_tool)
    return {};
  return {centurion::store::compiled_workspace_read_file_definition({})};
}

auto read_write_surface() -> std::vector<centurion::store::tool_definition> {
  return {centurion::store::compiled_workspace_read_file_definition({}),
          centurion::store::compiled_workspace_write_file_definition({})};
}

auto entries_for(std::span<const centurion::store::tool_definition> definitions)
    -> std::vector<centurion::store::agent_tool_snapshot_entry> {
  std::vector<centurion::store::agent_tool_snapshot_entry> entries;
  for (std::size_t index = 0; index < definitions.size(); ++index)
    entries.push_back({.ordinal_            = index + 1U,
                       .tool_definition_id_ = definitions[index].id_,
                       .definition_sha256_  = definitions[index].definition_sha256_});
  return entries;
}

auto snapshot_for(std::span<const centurion::store::tool_definition> definitions) -> centurion::store::agent_tool_snapshot {
  return centurion::store::agent_tool_snapshot{
      .id_              = "snapshot-1",
      .session_id_      = "session-1",
      .authority_       = definitions.empty() ? std::nullopt
                                              : std::optional{centurion::store::tool_snapshot_authority{
                                              .workspace_id_       = "workspace-secret-identity",
                                              .workspace_revision_ = 7U,
                                              .workspace_grant_id_ = "grant-secret-identity",
                                              .grant_revision_     = 4U,
                                        }},
      .limits_          = {},
      .snapshot_sha256_ = std::string(64U, 'a'),
      .created_at_      = {},
      .entries_         = entries_for(definitions),
  };
}

auto snapshot(bool include_tool = true) -> centurion::store::agent_tool_snapshot {
  const auto definitions = surface(include_tool);
  return snapshot_for(definitions);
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
  const auto tools    = surface();
  auto       zero =
      centurion::daemon::render_openai_chat_request("gpt-test", R"json([{"role":"user","content":{"text":"hello"}}])json");
  REQUIRE(zero.has_value());
  CHECK(
      *zero ==
      R"json({"messages":[{"content":"hello","role":"user"}],"model":"gpt-test","stream":true,"stream_options":{"include_usage":true},"tools":[]})json");

  const auto authorized = snapshot();
  auto       rendered   = centurion::daemon::render_openai_chat_request(
      "gpt-test", R"json([{"role":"user","content":{"text":"inspect"}}])json", authorized, tools);
  REQUIRE(rendered.has_value());
  const auto exact_tool =
      std::format(R"json("tools":[{{"function":{{"name":"workspace.read_file.v1","parameters":{}}},"type":"function"}}])json",
                  compiled.arguments_schema_json_);
  CHECK(rendered->contains(exact_tool));
  CHECK_FALSE(rendered->contains("workspace-secret-identity"));
  CHECK_FALSE(rendered->contains("grant-secret-identity"));

  const auto empty    = snapshot(false);
  auto       no_tools = centurion::daemon::render_openai_chat_request("gpt-test", "[]", empty, surface(false));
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

  auto normalized = centurion::daemon::normalize_openai_model_response(*response, snapshot(), surface());
  REQUIRE(normalized.has_value());
  REQUIRE(normalized->tool_calls_.size() == 1U);
  CHECK(normalized->tool_calls_.front().provider_call_id_ == "provider-call-1");
  REQUIRE(normalized->tool_calls_.front().arguments_.has_value());
  CHECK(normalized->tool_calls_.front().tool_definition_id_ == centurion::store::workspace_read_file_definition_id);
  CHECK(normalized->tool_calls_.front().arguments_->normalized_path_ == "src/main.cpp");
  CHECK(normalized->tool_calls_.front().arguments_->offset_ == 0U);
  CHECK(normalized->tool_calls_.front().arguments_->length_ == 64U);
  CHECK(normalized->tool_calls_.front().canonical_arguments_json_ == R"json({"length":64,"offset":0,"path":"src/main.cpp"})json");
}

TEST_CASE("model tool protocol fails closed for unauthorized unknown parallel mixed and malformed calls",
          "[daemon][model][tool][security][SCN-1946]") {
  const auto tools      = surface();
  const auto authorized = snapshot();

  SECTION("tool request without a frozen grant") {
    auto rejected = centurion::daemon::normalize_openai_model_response(tool_response(), snapshot(false), surface(false));
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::unauthorized_tool_call);
  }
  SECTION("unknown tool name") {
    auto rejected =
        centurion::daemon::normalize_openai_model_response(tool_response("workspace.write_file.v1"), authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::unknown_tool);
  }
  SECTION("ordered batch") {
    auto response = tool_response();
    response.tool_calls_.push_back({.index_          = 1U,
                                    .id_             = "provider-call-2",
                                    .name_           = std::string(centurion::store::workspace_read_file_tool_name),
                                    .arguments_json_ = R"json({"path":"README.md"})json"});
    auto normalized = centurion::daemon::normalize_openai_model_response(response, authorized, tools);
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
    auto rejected = centurion::daemon::normalize_openai_model_response(response, authorized, tools);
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
    auto rejected = centurion::daemon::normalize_openai_model_response(response, lowered, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::excess_tool_calls);
  }
  SECTION("mixed assistant content and tool call") {
    auto response     = tool_response();
    response.content_ = "untrusted mixed terminal content";
    auto rejected     = centurion::daemon::normalize_openai_model_response(response, authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::mixed_terminal_output);
  }
  SECTION("malformed arguments stay out of diagnostics") {
    constexpr std::string_view secret   = "super-secret/../../outside";
    auto                       rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"path":"super-secret/../../outside","credential":"do-not-log"})json"),
        authorized, tools);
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
        lowered, tools);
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
  const auto tools      = surface();
  auto       messages   = centurion::daemon::model_tool_continuation(authorized, tools, durable_call());
  REQUIRE(messages.has_value());
  CHECK((*messages)[0].role_ == centurion::daemon::model_tool_continuation_message::role::assistant_tool_call);
  CHECK((*messages)[1].role_ == centurion::daemon::model_tool_continuation_message::role::tool_result);
  CHECK((*messages)[0].call_id_ == "provider-call-1");
  CHECK((*messages)[1].canonical_payload_json_ == R"json({"content":"durable exact bytes","content_encoding":"utf8"})json");

  auto request = centurion::daemon::render_openai_chat_request(
      "gpt-test", R"json([{"role":"user","content":{"text":"inspect"}}])json", authorized, tools, *messages);
  REQUIRE(request.has_value());
  CHECK(request->contains(R"json("role":"assistant","tool_calls")json"));
  CHECK(request->contains(R"json("role":"tool","tool_call_id":"provider-call-1")json"));
  CHECK(request->contains(R"json(durable exact bytes)json"));

  auto nonterminal    = durable_call();
  nonterminal.status_ = centurion::store::tool_call_status::dispatched;
  auto rejected       = centurion::daemon::model_tool_continuation(authorized, tools, nonterminal);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_continuation);
}

TEST_CASE("tool request codec rejects snapshot and definition drift before provider rendering",
          "[daemon][model][tool][snapshot][security]") {
  auto authorized                           = snapshot();
  auto tools                                = surface();
  authorized.entries_[0].definition_sha256_ = std::string(64U, 'd');
  auto rejected = centurion::daemon::render_openai_chat_request("gpt-test", "[]", authorized, tools);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_snapshot);

  authorized                      = snapshot();
  tools[0].arguments_schema_json_ = R"json({"type":"object"})json";
  rejected                        = centurion::daemon::render_openai_chat_request("gpt-test", "[]", authorized, tools);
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
  const auto tools      = surface();

  SECTION("fractional offset never becomes a stored canonical argument") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"offset":1.5,"path":"src/main.cpp"})json"),
        authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("integer-valued float syntax for offset is still rejected") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"offset":1.0,"path":"src/main.cpp"})json"),
        authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("a float-valued out-of-schema field is rejected") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"path":"src/main.cpp","temperature":0.5})json"),
        authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }
  SECTION("a valid integer call round-trips accept -> continuation with a byte-identical canonical payload") {
    auto normalized = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name),
                      R"json({"length":64,"offset":0,"path":"src/main.cpp"})json"),
        authorized, tools);
    REQUIRE(normalized.has_value());
    REQUIRE(normalized->tool_calls_.size() == 1U);
    const auto canonical = normalized->tool_calls_.front().canonical_arguments_json_;
    CHECK(canonical == R"json({"length":64,"offset":0,"path":"src/main.cpp"})json");

    // Feed the accepted canonical back through the continuation validator, which
    // re-canonicalizes the persisted payload and compares it byte-for-byte (:414, mirroring
    // the :195/:340/:341 sites). An integer-only canonical is stable under that round-trip.
    auto call            = durable_call();
    call.arguments_json_ = canonical;
    auto messages        = centurion::daemon::model_tool_continuation(authorized, tools, call);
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
  auto normalized = centurion::daemon::normalize_openai_model_response(response, snapshot(false), surface(false));
  REQUIRE(normalized.has_value());
  CHECK(normalized->provider_request_id_ == response.provider_request_id_);
  CHECK(normalized->model_ == response.model_);
  CHECK(normalized->content_ == response.content_);
  CHECK(normalized->finish_reason_ == response.finish_reason_);
  CHECK(normalized->usage_.total_tokens_ == 7U);
  CHECK(normalized->tool_calls_.empty());
}

TEST_CASE("a frozen multi-tool surface is advertised in ordinal order and matched per call, never per position",
          "[daemon][model][tool][multi-tool][security][ADR-0039]") {
  const auto tools      = read_write_surface();
  const auto authorized = snapshot_for(tools);
  constexpr std::string_view write_arguments =
      R"json({"content":"x","expected_sha256":null,"operation":"create","path":"src/new.cpp"})json";

  SECTION("both frozen tools are advertised, in the snapshot's ordinal order") {
    auto rendered = centurion::daemon::render_openai_chat_request("gpt-test", "[]", authorized, tools);
    REQUIRE(rendered.has_value());
    const auto read_at  = rendered->find(R"json("name":"workspace.read_file.v1")json");
    const auto write_at = rendered->find(R"json("name":"workspace.write_file.v1")json");
    REQUIRE(read_at != std::string::npos);
    REQUIRE(write_at != std::string::npos);
    CHECK(read_at < write_at);

    // Reversing the frozen surface reverses the advertisement and nothing else, which is
    // what makes `ordinal_` presentation order rather than an authority key.
    auto reversed = tools;
    std::ranges::reverse(reversed);
    auto reversed_rendered = centurion::daemon::render_openai_chat_request("gpt-test", "[]", snapshot_for(reversed), reversed);
    REQUIRE(reversed_rendered.has_value());
    CHECK(reversed_rendered->find(R"json("name":"workspace.write_file.v1")json") <
          reversed_rendered->find(R"json("name":"workspace.read_file.v1")json"));
  }

  SECTION("each call is validated under the definition it names, not under ordinal one") {
    // Admitted positive controls: each tool admits its own arguments on the same surface.
    auto read_ok = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name), R"json({"path":"src/main.cpp"})json"),
        authorized, tools);
    REQUIRE(read_ok.has_value());
    CHECK(read_ok->tool_calls_.front().tool_definition_id_ == centurion::store::workspace_read_file_definition_id);
    CHECK(read_ok->tool_calls_.front().arguments_.has_value());

    auto write_ok = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_write_file_tool_name), std::string(write_arguments)), authorized,
        tools);
    REQUIRE(write_ok.has_value());
    CHECK(write_ok->tool_calls_.front().tool_definition_id_ == centurion::store::workspace_write_file_definition_id);
    // The mutation capability has no typed executor form in this build, so it is admitted
    // with canonical arguments and no typed read projection.
    CHECK_FALSE(write_ok->tool_calls_.front().arguments_.has_value());
    CHECK(write_ok->tool_calls_.front().canonical_arguments_json_ == write_arguments);

    // The discriminator: each body is valid for exactly one of the two tools. If matching
    // used ordinal one (the read entry), the write-named call carrying write arguments above
    // would have been refused, and this cross-fed pair would be misjudged in both directions.
    auto write_named_read_body = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_write_file_tool_name), R"json({"path":"src/main.cpp"})json"),
        authorized, tools);
    REQUIRE_FALSE(write_named_read_body.has_value());
    CHECK(write_named_read_body.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);

    auto read_named_write_body = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name), std::string(write_arguments)), authorized,
        tools);
    REQUIRE_FALSE(read_named_write_body.has_value());
    CHECK(read_named_write_body.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
  }

  SECTION("the same holds when the mutation tool sits at ordinal one") {
    auto reversed = tools;
    std::ranges::reverse(reversed);
    const auto reversed_snapshot = snapshot_for(reversed);
    // A read call against a write-first surface. Under the previous entries_[0] rule this
    // shape could not be expressed at all; under a naive widening it would be validated
    // against the mutation schema and refused.
    auto read_ok = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_read_file_tool_name), R"json({"path":"src/main.cpp"})json"),
        reversed_snapshot, reversed);
    REQUIRE(read_ok.has_value());
    CHECK(read_ok->tool_calls_.front().tool_definition_id_ == centurion::store::workspace_read_file_definition_id);
  }

  SECTION("a name outside the frozen surface is still the terminal unknown-tool authority violation") {
    auto rejected = centurion::daemon::normalize_openai_model_response(
        tool_response("workspace.delete_file.v1", R"json({"path":"src/main.cpp"})json"), authorized, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::unknown_tool);
  }
}

TEST_CASE("durable continuation matches a call to the entry it names and refuses one the snapshot never froze",
          "[daemon][model][tool][multi-tool][continuation][security][ADR-0039]") {
  const auto read_only  = surface();
  const auto both       = read_write_surface();
  const auto read_snapshot  = snapshot_for(read_only);
  const auto both_snapshot  = snapshot_for(both);

  auto write_call                = durable_call();
  write_call.tool_definition_id_ = std::string(centurion::store::workspace_write_file_definition_id);
  write_call.tool_name_          = std::string(centurion::store::workspace_write_file_tool_name);
  write_call.arguments_json_ = R"json({"content":"x","expected_sha256":null,"operation":"create","path":"src/new.cpp"})json";

  SECTION("a mutation call is reconstructed under the mutation entry when the snapshot froze it") {
    auto messages = centurion::daemon::model_tool_continuation(both_snapshot, both, write_call);
    REQUIRE(messages.has_value());
    CHECK((*messages)[0].tool_name_ == centurion::store::workspace_write_file_tool_name);
    CHECK((*messages)[0].canonical_payload_json_ == write_call.arguments_json_);
  }

  SECTION("the same call is refused against a snapshot that froze only the read tool") {
    // The read entry sits at ordinal one in this snapshot. A position-based match would have
    // validated this mutation call against the read tool's name and schema; a lookup finds
    // nothing and refuses, which is what keeps the violation terminal.
    auto refused = centurion::daemon::model_tool_continuation(read_snapshot, read_only, write_call);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == centurion::daemon::model_tool_protocol_error::invalid_continuation);
  }

  SECTION("a call naming one entry's definition while carrying another entry's tool name is refused") {
    // Admitted positive control first: the same call with a consistent name is accepted on
    // this surface, so the refusal below pins the name/definition agreement rule.
    REQUIRE(centurion::daemon::model_tool_continuation(both_snapshot, both, write_call).has_value());
    auto mismatched       = write_call;
    mismatched.tool_name_ = std::string(centurion::store::workspace_read_file_tool_name);
    auto refused          = centurion::daemon::model_tool_continuation(both_snapshot, both, mismatched);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == centurion::daemon::model_tool_protocol_error::invalid_continuation);
  }

  SECTION("a read call still reconstructs on the wider surface, at whatever ordinal it holds") {
    auto reversed = both;
    std::ranges::reverse(reversed);
    REQUIRE(centurion::daemon::model_tool_continuation(snapshot_for(reversed), reversed, durable_call()).has_value());
  }
}

TEST_CASE("the mutation argument codec admits the ADR-0040 surface and refuses everything else",
          "[daemon][model][tool][multi-tool][arguments][security]") {
  const auto tools      = read_write_surface();
  const auto authorized = snapshot_for(tools);
  const auto admit      = [&](std::string arguments) {
    return centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_write_file_tool_name), std::move(arguments)), authorized, tools);
  };

  // Admitted positive controls for both operations, so every refusal below is a refusal of
  // the field it names rather than of the mutation tool as such.
  auto created = admit(R"json({"content":"x","expected_sha256":null,"operation":"create","path":"./src/new.cpp"})json");
  REQUIRE(created.has_value());
  CHECK(created->tool_calls_.front().canonical_arguments_json_ ==
        R"json({"content":"x","expected_sha256":null,"operation":"create","path":"src/new.cpp"})json");
  const auto preimage = std::string(64U, 'a');
  auto       replaced = admit(std::format(
      R"json({{"content":"y","expected_sha256":"{}","operation":"replace","path":"src/main.cpp"}})json", preimage));
  REQUIRE(replaced.has_value());

  SECTION("create must assert absence and replace must assert content") {
    CHECK_FALSE(admit(std::format(R"json({{"content":"x","expected_sha256":"{}","operation":"create","path":"a.txt"}})json",
                                  preimage))
                    .has_value());
    CHECK_FALSE(admit(R"json({"content":"x","expected_sha256":null,"operation":"replace","path":"a.txt"})json").has_value());
  }
  SECTION("every member is required rather than defaulted") {
    CHECK_FALSE(admit(R"json({"content":"x","operation":"create","path":"a.txt"})json").has_value());
    CHECK_FALSE(admit(R"json({"expected_sha256":null,"operation":"create","path":"a.txt"})json").has_value());
    CHECK_FALSE(admit(R"json({"content":"x","expected_sha256":null,"path":"a.txt"})json").has_value());
    CHECK_FALSE(admit(R"json({"content":"x","expected_sha256":null,"operation":"create"})json").has_value());
  }
  SECTION("out-of-vocabulary operations, malformed digests, and extra fields are refused") {
    CHECK_FALSE(admit(R"json({"content":"x","expected_sha256":null,"operation":"append","path":"a.txt"})json").has_value());
    CHECK_FALSE(
        admit(R"json({"content":"x","expected_sha256":"not-a-digest","operation":"replace","path":"a.txt"})json").has_value());
    CHECK_FALSE(
        admit(R"json({"content":"x","expected_sha256":null,"operation":"create","path":"a.txt","sudo":true})json").has_value());
  }
  SECTION("the mutation path is normalized by the same rules a read is, so it escapes nothing") {
    CHECK_FALSE(admit(R"json({"content":"x","expected_sha256":null,"operation":"create","path":"../outside"})json").has_value());
  }
  SECTION("content is bounded by the shared payload ceiling, not by the read tool's path ceiling") {
    auto lowered                        = authorized;
    lowered.limits_.maximum_read_bytes_ = 4U;
    auto rejected                       = centurion::daemon::normalize_openai_model_response(
        tool_response(std::string(centurion::store::workspace_write_file_tool_name),
                      R"json({"content":"far too long","expected_sha256":null,"operation":"create","path":"a.txt"})json"),
        lowered, tools);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error() == centurion::daemon::model_tool_protocol_error::invalid_arguments);
    // The same body is admitted at the frozen ceiling, so the refusal is the ceiling and not
    // the body.
    CHECK(centurion::daemon::normalize_openai_model_response(
              tool_response(std::string(centurion::store::workspace_write_file_tool_name),
                            R"json({"content":"far too long","expected_sha256":null,"operation":"create","path":"a.txt"})json"),
              authorized, tools)
              .has_value());
  }
}
